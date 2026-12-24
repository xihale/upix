package io.upix.ui.scanner

import android.util.Size
import androidx.camera.core.CameraSelector
import androidx.camera.core.ImageAnalysis
import androidx.camera.core.Preview
import androidx.camera.core.UseCase
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.LifecycleRegistry
import com.google.common.util.concurrent.ListenableFuture
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import java.util.concurrent.ExecutionException
import java.util.concurrent.Executor
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

@RunWith(RobolectricTestRunner::class)
class QRScannerLifecycleTest {
    private class TestLifecycleOwner : LifecycleOwner {
        private val registry = LifecycleRegistry(this).apply {
            currentState = Lifecycle.State.RESUMED
        }

        override val lifecycle: Lifecycle
            get() = registry
    }

    private class FakeCameraProvider : CameraProviderHandle<String> {
        val boundUseCases = linkedSetOf<UseCase>()
        var bindCalls = 0
        val unbindCalls = mutableListOf<List<UseCase>>()

        override fun bindToLifecycle(
            lifecycleOwner: LifecycleOwner,
            cameraSelector: CameraSelector,
            vararg useCases: UseCase
        ): String {
            bindCalls++
            boundUseCases.addAll(useCases)
            return "fake-camera"
        }

        override fun unbind(vararg useCases: UseCase) {
            unbindCalls.add(useCases.toList())
            boundUseCases.removeAll(useCases.toSet())
        }
    }

    private class ManualListenableFuture<T> : ListenableFuture<T> {
        private var resolved = false
        private var value: T? = null
        private var error: Throwable? = null
        private val listeners = mutableListOf<Pair<Runnable, Executor>>()

        fun complete(result: T) {
            value = result
            resolved = true
            val pending = listeners.toList()
            listeners.clear()
            pending.forEach { (runnable, executor) -> executor.execute(runnable) }
        }

        fun fail(throwable: Throwable) {
            error = throwable
            resolved = true
            val pending = listeners.toList()
            listeners.clear()
            pending.forEach { (runnable, executor) -> executor.execute(runnable) }
        }

        override fun addListener(listener: Runnable, executor: Executor) {
            if (resolved) {
                executor.execute(listener)
            } else {
                listeners.add(listener to executor)
            }
        }

        override fun cancel(mayInterruptIfRunning: Boolean): Boolean = false

        override fun isCancelled(): Boolean = false

        override fun isDone(): Boolean = resolved

        override fun get(): T {
            error?.let { throw ExecutionException(it) }
            @Suppress("UNCHECKED_CAST")
            return value as T
        }

        override fun get(timeout: Long, unit: TimeUnit): T = get()
    }

    private val directExecutor = Executor { runnable -> runnable.run() }

    @Test
    fun resolvingCameraProviderAfterDispose_neverBindsPreviewOrAnalysis() {
        val lifecycleOwner = TestLifecycleOwner()
        val preview = Preview.Builder().build()
        val analysis = ImageAnalysis.Builder()
            .setResolutionSelector(createAnalysisResolutionSelector())
            .build()
        val disposed = AtomicBoolean(false)
        val future = ManualListenableFuture<FakeCameraProvider>()
        val provider = FakeCameraProvider()
        var clearedAnalyzer = false
        var focusTriggered = false
        var errorReported = false

        val binder = ScannerCameraBinder<String>(
            disposed = disposed,
            lifecycleOwner = lifecycleOwner,
            cameraSelector = CameraSelector.DEFAULT_BACK_CAMERA,
            useCases = listOf(preview, analysis),
            onClearAnalyzer = { clearedAnalyzer = true }
        )

        binder.attach(
            providerFuture = future,
            adapter = { it },
            executor = directExecutor,
            onBound = { focusTriggered = true },
            onError = { errorReported = true }
        )

        // User dismisses QRScannerScreen while ProcessCameraProvider is still initializing.
        binder.dispose()
        assertTrue(disposed.get())
        assertTrue(clearedAnalyzer)

        // ProcessCameraProvider finishes initializing after disposal while parent lifecycleOwner
        // remains RESUMED.
        future.complete(provider)

        assertEquals(0, provider.bindCalls)
        assertTrue(provider.boundUseCases.isEmpty())
        assertFalse(focusTriggered)
        assertFalse(errorReported)
        assertEquals(1, provider.unbindCalls.size)
        assertEquals(listOf(preview, analysis), provider.unbindCalls.single())
    }

    @Test
    fun disposeAfterBind_unbindsOnlyTrackedUseCases() {
        val lifecycleOwner = TestLifecycleOwner()
        val preview = Preview.Builder().build()
        val analysis = ImageAnalysis.Builder()
            .setResolutionSelector(createAnalysisResolutionSelector())
            .build()
        val unrelatedUseCase = Preview.Builder().build()
        val disposed = AtomicBoolean(false)
        val future = ManualListenableFuture<FakeCameraProvider>()
        val provider = FakeCameraProvider().apply {
            boundUseCases.add(unrelatedUseCase)
        }
        var boundCount = 0

        val binder = ScannerCameraBinder<String>(
            disposed = disposed,
            lifecycleOwner = lifecycleOwner,
            cameraSelector = CameraSelector.DEFAULT_BACK_CAMERA,
            useCases = listOf(preview, analysis)
        )

        binder.attach(
            providerFuture = future,
            adapter = { it },
            executor = directExecutor,
            onBound = { boundCount++ },
            onError = { throw AssertionError("Unexpected error: $it") }
        )

        future.complete(provider)
        assertEquals(1, provider.bindCalls)
        assertEquals(1, boundCount)
        assertTrue(provider.boundUseCases.containsAll(listOf(preview, analysis, unrelatedUseCase)))

        binder.dispose()

        assertFalse(provider.boundUseCases.contains(preview))
        assertFalse(provider.boundUseCases.contains(analysis))
        assertTrue(provider.boundUseCases.contains(unrelatedUseCase))
    }

    @Test
    fun providerErrorAfterDispose_doesNotReportScanError() {
        val lifecycleOwner = TestLifecycleOwner()
        val preview = Preview.Builder().build()
        val analysis = ImageAnalysis.Builder().build()
        val disposed = AtomicBoolean(false)
        val future = ManualListenableFuture<FakeCameraProvider>()
        var errorReported = false

        val binder = ScannerCameraBinder<String>(
            disposed = disposed,
            lifecycleOwner = lifecycleOwner,
            cameraSelector = CameraSelector.DEFAULT_BACK_CAMERA,
            useCases = listOf(preview, analysis)
        )
        binder.attach(
            providerFuture = future,
            adapter = { it },
            executor = directExecutor,
            onBound = { throw AssertionError("Should not bind after dispose") },
            onError = { errorReported = true }
        )

        binder.dispose()
        future.fail(IllegalStateException("camera init failed"))

        assertFalse(errorReported)
    }

    @Test
    fun analysisResolutionSelector_targets1280x720() {
        val selector = createAnalysisResolutionSelector()
        val strategy = selector.resolutionStrategy
        assertEquals(Size(1280, 720), strategy?.boundSize)
    }

    @Test
    fun frameThrottle_enforcesMonotonicCooldownOfAtLeast100Ms() {
        assertTrue(
            "Minimum decode cooldown must be at least 100 ms",
            MIN_DECODE_INTERVAL_NS >= 100_000_000L
        )

        var nowNs = 1_000_000_000L
        val throttle = FrameThrottle(
            minIntervalNs = MIN_DECODE_INTERVAL_NS,
            clockNs = { nowNs }
        )

        assertTrue(throttle.shouldProcess())

        nowNs += MIN_DECODE_INTERVAL_NS - 1L
        assertFalse(throttle.shouldProcess())

        nowNs += 1L
        assertTrue(throttle.shouldProcess())

        nowNs += 50_000_000L
        assertFalse(throttle.shouldProcess())
    }

    @Test
    fun scannerErrorHelpers_returnLocalizedCopyWithoutLeakingRawExceptions() {
        val decodeError = resolveScannerDecodeError(
            throwable = IllegalArgumentException("com.google.zxing.ChecksumException: bad parity"),
            localizedMessage = "Scan failed, please try again."
        )
        assertEquals("Scan failed, please try again.", decodeError)
        assertFalse(decodeError.contains("zxing"))
        assertFalse(decodeError.contains("ChecksumException"))

        val cameraError = resolveScannerCameraError(
            throwable = IllegalStateException("androidx.camera.core.CameraUnavailableException: CAMERA_IN_USE"),
            localizedMessage = "Failed to start camera."
        )
        assertEquals("Failed to start camera.", cameraError)
        assertFalse(cameraError.contains("androidx.camera"))
        assertFalse(cameraError.contains("CAMERA_IN_USE"))
    }
}
