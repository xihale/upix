package io.upix

import android.content.ComponentCallbacks2
import io.upix.data.thumbnails.ThumbnailMemoryCache
import io.upix.nativelib.NCNNEngine
import io.upix.nativelib.NativeEngineState
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job

/**
 * Coordinates Android lifecycle memory trims (`onTrimMemory`):
 * - Trims or evicts [ThumbnailMemoryCache] entries synchronously.
 * - Cancels any pending foreground idle GPU timer and dispatches native Vulkan
 *   GPU stack teardown and Bionic heap purging off the main thread via
 *   [gpuIdleReleaseScheduler] so main-thread lifecycle callbacks never block.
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
    private val releaseNativeGpuMemory: () -> Boolean = { NCNNEngine.nativeReleaseGpuMemory() },
    private val gpuIdleReleaseScheduler: GpuIdleReleaseScheduler = GpuIdleReleaseScheduler(
        scope = scope,
        ioDispatcher = ioDispatcher,
        isLocalEngineInitialized = isLocalEngineInitialized,
        releaseNativeGpuMemory = releaseNativeGpuMemory
    )
) {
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
            else -> null
        }
    }

    private fun trimCachesByDivisor(divisor: Int) {
        val targetThumbKb = currentThumbnailSizeKb() / divisor
        val targetCandidates = currentSourceCandidateSize() / divisor
        trimThumbnailCache(targetThumbKb, targetCandidates)
    }

    private fun dispatchNativeGpuReleaseIfInitialized(reason: String): Job? {
        return gpuIdleReleaseScheduler.releaseNow(reason)
    }
}
