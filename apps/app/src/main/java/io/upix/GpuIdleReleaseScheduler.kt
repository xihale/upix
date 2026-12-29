package io.upix

import android.util.Log
import io.upix.nativelib.NCNNEngine
import io.upix.nativelib.NativeEngineState
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

/**
 * Coordinates foreground idle and immediate off-main-thread native GPU memory
 * releases (`NCNNEngine.nativeReleaseGpuMemory()`):
 * - Debounces idle release requests so only a single delayed timer is pending.
 * - Cancels any pending idle timer when a new local session opens or an
 *   immediate release (memory trim or thermal cooldown) is requested.
 * - Deduplicates concurrent in-flight releases while still allowing subsequent
 *   sequential releases after the active release completes.
 * - Guards all native calls with [isLocalEngineInitialized] so `libupix-native.so`
 *   is never eagerly loaded before local processing starts.
 */
class GpuIdleReleaseScheduler internal constructor(
    private val scope: CoroutineScope,
    private val ioDispatcher: CoroutineDispatcher,
    private val idleTimeoutMs: Long = DEFAULT_IDLE_TIMEOUT_MS,
    private val isLocalEngineInitialized: () -> Boolean = { NativeEngineState.isLocalEngineInitialized },
    private val releaseNativeGpuMemory: () -> Boolean = { NCNNEngine.nativeReleaseGpuMemory() }
) {
    init {
        require(idleTimeoutMs >= 0L) { "idleTimeoutMs must be non-negative: $idleTimeoutMs" }
    }

    private val lock = Any()
    private var pendingIdleJob: Job? = null
    private var inFlightReleaseJob: Job? = null

    /**
     * Schedules a single debounced off-main-thread GPU release after [idleTimeoutMs].
     * Returns `null` without touching native code if no local engine has been initialized.
     */
    fun scheduleIdleRelease(reason: String = "session_closed"): Job? {
        if (!isLocalEngineInitialized()) {
            return null
        }
        val previousJob: Job?
        val createdJob: Job
        synchronized(lock) {
            previousJob = pendingIdleJob
            var timerJob: Job? = null
            timerJob = scope.launch(ioDispatcher, start = CoroutineStart.LAZY) {
                delay(idleTimeoutMs)
                val shouldRelease = synchronized(lock) {
                    if (pendingIdleJob === timerJob) {
                        pendingIdleJob = null
                        true
                    } else {
                        false
                    }
                }
                if (shouldRelease) {
                    launchOrReuseRelease("idle_timeout($reason)")?.join()
                }
            }
            timerJob.invokeOnCompletion {
                synchronized(lock) {
                    if (pendingIdleJob === timerJob) {
                        pendingIdleJob = null
                    }
                }
            }
            pendingIdleJob = timerJob
            createdJob = timerJob
        }
        previousJob?.cancel()
        createdJob.start()
        return createdJob
    }

    /**
     * Cancels any pending foreground idle release timer so back-to-back local
     * sessions reuse the warm Vulkan stack.
     */
    fun cancelPendingIdleRelease() {
        val jobToCancel = synchronized(lock) {
            val current = pendingIdleJob
            pendingIdleJob = null
            current
        }
        jobToCancel?.cancel()
    }

    /**
     * Cancels any pending idle release timer and dispatches a single immediate
     * off-main-thread GPU release if a local engine has been initialized.
     * Concurrent callers share the active in-flight job without triggering
     * duplicate native teardown calls.
     */
    fun releaseNow(reason: String): Job? {
        cancelPendingIdleRelease()
        return launchOrReuseRelease(reason)
    }

    private fun launchOrReuseRelease(reason: String): Job? {
        if (!isLocalEngineInitialized()) {
            return null
        }
        var newJob: Job? = null
        val targetJob = synchronized(lock) {
            val existing = inFlightReleaseJob
            if (existing != null && !existing.isCompleted) {
                existing
            } else {
                var releaseJob: Job? = null
                releaseJob = scope.launch(ioDispatcher, start = CoroutineStart.LAZY) {
                    try {
                        runCatching {
                            releaseNativeGpuMemory()
                        }.onFailure { throwable ->
                            Log.w(TAG, "Native GPU memory release failed ($reason): ${throwable.message}")
                        }
                    } finally {
                        synchronized(lock) {
                            if (inFlightReleaseJob === releaseJob) {
                                inFlightReleaseJob = null
                            }
                        }
                    }
                }
                releaseJob.invokeOnCompletion {
                    synchronized(lock) {
                        if (inFlightReleaseJob === releaseJob) {
                            inFlightReleaseJob = null
                        }
                    }
                }
                inFlightReleaseJob = releaseJob
                newJob = releaseJob
                releaseJob
            }
        }
        newJob?.start()
        return targetJob
    }

    companion object {
        private const val TAG = "Upix"
        internal const val DEFAULT_IDLE_TIMEOUT_MS = 45_000L
    }
}
