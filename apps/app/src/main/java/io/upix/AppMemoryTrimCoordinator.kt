package io.upix

import android.content.ComponentCallbacks2
import android.util.Log
import io.upix.data.thumbnails.ThumbnailMemoryCache
import io.upix.nativelib.NCNNEngine
import io.upix.nativelib.NativeEngineState
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch

/**
 * Coordinates Android lifecycle memory trims (`onTrimMemory` / `onLowMemory`):
 * - Trims or evicts [ThumbnailMemoryCache] entries synchronously.
 * - Dispatches native Vulkan GPU stack teardown and Bionic heap purging on
 *   [ioDispatcher] so main-thread lifecycle callbacks never block.
 * - Skips touching [NCNNEngine] if no local native engine has been initialized
 *   in the current process.
 */
class AppMemoryTrimCoordinator internal constructor(
    private val scope: CoroutineScope,
    private val ioDispatcher: CoroutineDispatcher,
    private val trimThumbnailCache: (maxThumbnailKb: Int, maxSourceCandidates: Int) -> Unit = { maxKb, maxCandidates ->
        ThumbnailMemoryCache.trimToSize(maxKb, maxCandidates)
    },
    private val evictAllThumbnailCaches: () -> Unit = {
        ThumbnailMemoryCache.evictAll()
    },
    private val currentThumbnailSizeKb: () -> Int = { ThumbnailMemoryCache.thumbnailSizeKb() },
    private val currentSourceCandidateSize: () -> Int = { ThumbnailMemoryCache.sourceCandidateSize() },
    private val isLocalEngineInitialized: () -> Boolean = { NativeEngineState.isLocalEngineInitialized },
    private val releaseNativeGpuMemory: () -> Boolean = { NCNNEngine.nativeReleaseGpuMemory() }
) {
    @Suppress("DEPRECATION")
    fun onTrimMemory(level: Int): Job? {
        return when {
            level >= ComponentCallbacks2.TRIM_MEMORY_BACKGROUND -> {
                evictAllThumbnailCaches()
                dispatchNativeGpuReleaseIfInitialized("onTrimMemory($level)")
            }
            level >= ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN -> {
                trimCachesByDivisor(2)
                dispatchNativeGpuReleaseIfInitialized("onTrimMemory(UI_HIDDEN)")
            }
            level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL -> {
                evictAllThumbnailCaches()
                dispatchNativeGpuReleaseIfInitialized("onTrimMemory(RUNNING_CRITICAL)")
            }
            level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW -> {
                trimCachesByDivisor(4)
                null
            }
            level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE -> {
                trimCachesByDivisor(2)
                null
            }
            else -> null
        }
    }

    fun onLowMemory(): Job? {
        evictAllThumbnailCaches()
        return dispatchNativeGpuReleaseIfInitialized("onLowMemory")
    }

    private fun trimCachesByDivisor(divisor: Int) {
        val targetThumbKb = currentThumbnailSizeKb() / divisor
        val targetCandidates = currentSourceCandidateSize() / divisor
        trimThumbnailCache(targetThumbKb, targetCandidates)
    }

    private fun dispatchNativeGpuReleaseIfInitialized(reason: String): Job? {
        if (!isLocalEngineInitialized()) {
            return null
        }
        return scope.launch(ioDispatcher) {
            runCatching {
                releaseNativeGpuMemory()
            }.onFailure { throwable ->
                Log.w(TAG, "Native GPU memory release failed ($reason): ${throwable.message}")
            }
        }
    }

    private companion object {
        private const val TAG = "Upix"
    }
}
