package io.upix

import android.content.ComponentCallbacks2
import android.graphics.Bitmap
import android.os.Looper
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import io.upix.data.thumbnails.ThumbnailMemoryCache
import io.upix.nativelib.NativeEngineState
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.asCoroutineDispatcher
import kotlinx.coroutines.cancel
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@RunWith(RobolectricTestRunner::class)
class UpixApplicationMemoryTrimTest {

    private lateinit var app: UpixApplication

    @Before
    fun setUp() {
        app = RuntimeEnvironment.getApplication() as UpixApplication
        app.container.setMemoryTrimCoordinatorForTesting(null)
        ThumbnailMemoryCache.evictAll()
        NativeEngineState.resetForTesting()
    }

    @After
    fun tearDown() {
        app.container.setMemoryTrimCoordinatorForTesting(null)
        ThumbnailMemoryCache.evictAll()
        NativeEngineState.resetForTesting()
    }

    private fun createTestBitmap(): ImageBitmap =
        Bitmap.createBitmap(64, 64, Bitmap.Config.ARGB_8888).asImageBitmap()

    private fun seedCaches(count: Int = 4) {
        for (i in 1..count) {
            ThumbnailMemoryCache.putThumbnail("thumb-$i", createTestBitmap())
            ThumbnailMemoryCache.putSourceCandidates("src-$i", listOf("cand-$i"))
        }
    }

    @Test
    fun onTrimMemory_beforeLocalEngineInit_trimsCachesWithoutLoadingNativeLib() {
        seedCaches(4)
        assertFalse(NativeEngineState.isLocalEngineInitialized)

        // Default coordinator would throw UnsatisfiedLinkError if it touched NCNNEngine.
        app.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN)

        assertEquals(32, ThumbnailMemoryCache.thumbnailSizeKb())
        assertEquals(2, ThumbnailMemoryCache.sourceCandidateSize())

        app.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND)

        assertEquals(0, ThumbnailMemoryCache.thumbnailSizeKb())
        assertEquals(0, ThumbnailMemoryCache.sourceCandidateSize())
    }

    @Test
    fun onLowMemory_beforeLocalEngineInit_evictsAllCachesWithoutCrashing() {
        seedCaches(3)
        assertFalse(NativeEngineState.isLocalEngineInitialized)

        app.onLowMemory()

        assertEquals(0, ThumbnailMemoryCache.thumbnailSizeKb())
        assertEquals(0, ThumbnailMemoryCache.sourceCandidateSize())
    }

    @Test
    fun onTrimMemory_uiHidden_dispatchesOffMainThreadGpuReleaseWhenInitialized() {
        seedCaches(4)
        val executor = Executors.newSingleThreadExecutor { runnable ->
            Thread(runnable, "test-io-trim")
        }
        val dispatcher = executor.asCoroutineDispatcher()
        val scope = CoroutineScope(SupervisorJob() + dispatcher)
        try {
            val releaseCalls = AtomicInteger(0)
            val ranOffMainThread = AtomicBoolean(false)
            val threadName = AtomicReference<String>()
            val latch = CountDownLatch(1)

            app.container.setMemoryTrimCoordinatorForTesting(
                AppMemoryTrimCoordinator(
                    scope = scope,
                    ioDispatcher = dispatcher,
                    isLocalEngineInitialized = { true },
                    releaseNativeGpuMemory = {
                        threadName.set(Thread.currentThread().name)
                        ranOffMainThread.set(Looper.myLooper() != Looper.getMainLooper())
                        releaseCalls.incrementAndGet()
                        latch.countDown()
                        true
                    }
                )
            )

            app.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN)

            assertTrue("Expected native GPU release on IO dispatcher", latch.await(5, TimeUnit.SECONDS))
            assertEquals(1, releaseCalls.get())
            assertTrue("Native release must run off main thread", ranOffMainThread.get())
            assertTrue(
                "Expected IO dispatcher thread, got ${threadName.get()}",
                threadName.get()?.startsWith("test-io-trim") == true
            )
            assertEquals(32, ThumbnailMemoryCache.thumbnailSizeKb())
            assertEquals(2, ThumbnailMemoryCache.sourceCandidateSize())
        } finally {
            scope.cancel()
            executor.shutdownNow()
        }
    }

    @Test
    fun onTrimMemory_backgroundAndLowMemory_evictAllAndReleaseNativeGpu() {
        val executor = Executors.newSingleThreadExecutor { runnable ->
            Thread(runnable, "test-io-bg")
        }
        val dispatcher = executor.asCoroutineDispatcher()
        val scope = CoroutineScope(SupervisorJob() + dispatcher)
        try {
            val releaseCalls = AtomicInteger(0)
            val coordinator = AppMemoryTrimCoordinator(
                scope = scope,
                ioDispatcher = dispatcher,
                isLocalEngineInitialized = { true },
                releaseNativeGpuMemory = {
                    releaseCalls.incrementAndGet()
                    true
                }
            )
            app.container.setMemoryTrimCoordinatorForTesting(coordinator)

            seedCaches(4)
            runBlocking {
                coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND)?.join()
            }
            assertEquals(0, ThumbnailMemoryCache.thumbnailSizeKb())
            assertEquals(0, ThumbnailMemoryCache.sourceCandidateSize())
            assertEquals(1, releaseCalls.get())

            seedCaches(2)
            runBlocking {
                coordinator.onLowMemory()?.join()
            }
            assertEquals(0, ThumbnailMemoryCache.thumbnailSizeKb())
            assertEquals(0, ThumbnailMemoryCache.sourceCandidateSize())
            assertEquals(2, releaseCalls.get())
        } finally {
            scope.cancel()
            executor.shutdownNow()
        }
    }

    @Suppress("DEPRECATION")
    @Test
    fun legacyTrimLevels_handleRunningModerateLowCriticalAndComplete() {
        val executor = Executors.newSingleThreadExecutor()
        val dispatcher = executor.asCoroutineDispatcher()
        val scope = CoroutineScope(SupervisorJob() + dispatcher)
        try {
            val releaseCalls = AtomicInteger(0)
            val coordinator = AppMemoryTrimCoordinator(
                scope = scope,
                ioDispatcher = dispatcher,
                isLocalEngineInitialized = { true },
                releaseNativeGpuMemory = {
                    releaseCalls.incrementAndGet()
                    true
                }
            )

            // RUNNING_MODERATE: trims to half without tearing down warm foreground GPU.
            seedCaches(4)
            assertNull(coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE))
            assertEquals(32, ThumbnailMemoryCache.thumbnailSizeKb())
            assertEquals(2, ThumbnailMemoryCache.sourceCandidateSize())
            assertEquals(0, releaseCalls.get())

            // RUNNING_LOW: trims to a quarter without tearing down warm foreground GPU.
            seedCaches(4)
            assertNull(coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW))
            assertEquals(16, ThumbnailMemoryCache.thumbnailSizeKb())
            assertEquals(1, ThumbnailMemoryCache.sourceCandidateSize())
            assertEquals(0, releaseCalls.get())

            // RUNNING_CRITICAL: evicts all caches and dispatches native release (guarded by live engines).
            seedCaches(4)
            runBlocking {
                coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL)?.join()
            }
            assertEquals(0, ThumbnailMemoryCache.thumbnailSizeKb())
            assertEquals(0, ThumbnailMemoryCache.sourceCandidateSize())
            assertEquals(1, releaseCalls.get())

            // TRIM_MEMORY_COMPLETE (legacy >= BACKGROUND): evicts all caches and dispatches native release.
            seedCaches(4)
            runBlocking {
                coordinator.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_COMPLETE)?.join()
            }
            assertEquals(0, ThumbnailMemoryCache.thumbnailSizeKb())
            assertEquals(0, ThumbnailMemoryCache.sourceCandidateSize())
            assertEquals(2, releaseCalls.get())
        } finally {
            scope.cancel()
            executor.shutdownNow()
        }
    }
}
