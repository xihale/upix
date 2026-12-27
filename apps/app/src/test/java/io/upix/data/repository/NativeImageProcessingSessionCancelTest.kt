package io.upix.data.repository

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Color
import android.net.Uri
import io.upix.nativelib.NCNNEngine
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CancellationException
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@RunWith(RobolectricTestRunner::class)
class NativeImageProcessingSessionCancelTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private lateinit var context: Context
    private lateinit var logRepository: LogRepository
    private lateinit var cacheFile: File

    @Before
    fun setUp() {
        context = RuntimeEnvironment.getApplication()
        logRepository = LogRepository()
        cacheFile = File(context.filesDir, GpuValidationCache.CACHE_FILE_NAME)
        deleteCacheFiles()
    }

    @After
    fun tearDown() {
        deleteCacheFiles()
    }

    @Test
    fun cancelBeforeProcessSkipsNativeInferenceAndOutputWrite() {
        val modelBasePath = createModelFiles("cancel_before_process")
        val backend = FakeCancelableEngineBackend(
            probeOutputProvider = { createRichSignalPng(192, 192) },
            inferenceOutputProvider = { _, _ -> createRichSignalPng(32, 32) }
        )
        val repo = createRepository(backend)
        val session = repo.openSession("cancel_before_process", modelBasePath, preferGpu = false)
        assertNotNull(session)

        val inputFile = writeInputPng("input.png", 16, 16)
        val outputFile = File(tempFolder.root, "output.png")
        val input = ResolvedImageInput(
            uri = Uri.fromFile(inputFile),
            displayName = "input.png"
        )

        session!!.cancel()
        assertEquals(1, backend.cancelCalls.get())

        val result = session.process(input, outputFile)
        assertTrue(result.isFailure)
        assertTrue(result.exceptionOrNull() is CancellationException)
        assertEquals(0, backend.inferenceCalls.get())
        assertFalse("Output file must not be written after cancellation", outputFile.exists())

        session.close()
        assertEquals(1, backend.releaseCalls.get())
    }

    @Test
    fun cancelDuringInferenceSkipsValidationWriteProgressAndGpuCacheEviction() {
        val modelBasePath = createModelFiles("cancel_mid_inference")
        val progressEvents = mutableListOf<Triple<Int, Int, Int>>()
        val sessionRef = AtomicReference<ImageProcessingSession?>()
        val backend = FakeCancelableEngineBackend(
            probeOutputProvider = { createRichSignalPng(192, 192) },
            inferenceOutputProvider = { _, listener ->
                // Emit one progress event before cancel, then cancel and emit a stale event,
                // then return valid PNG bytes (simulating a race where cancel hits right before return).
                listener?.onProgress(0, 25, 12)
                sessionRef.get()?.cancel()
                listener?.onProgress(0, 50, 6)
                listener?.onProgress(1, 100, 0)
                createRichSignalPng(32, 32)
            }
        )
        val repo = createRepository(backend)
        val session = repo.openSession("cancel_mid_inference", modelBasePath, preferGpu = true)
        assertNotNull(session)
        sessionRef.set(session)
        assertEquals("Initial GPU open should run 2 probes", 2, backend.probeCalls.get())

        val inputFile = writeInputPng("input_mid.png", 16, 16)
        val outputFile = File(tempFolder.root, "output_mid.png")
        val input = ResolvedImageInput(
            uri = Uri.fromFile(inputFile),
            displayName = "input_mid.png"
        )

        val result = session!!.process(input, outputFile) { stage, percent, eta ->
            progressEvents += Triple(stage, percent, eta)
        }

        assertTrue(result.isFailure)
        assertTrue(result.exceptionOrNull() is CancellationException)
        assertEquals(1, backend.cancelCalls.get())
        assertFalse("Output file must not be written when canceled during inference", outputFile.exists())
        assertEquals(
            "Only pre-cancel progress callback should be delivered",
            listOf(Triple(0, 25, 12)),
            progressEvents
        )
        session.close()

        // GPU validation cache must NOT have been evicted by cancellation.
        val nextSession = repo.openSession("cancel_mid_inference", modelBasePath, preferGpu = true)
        assertNotNull(nextSession)
        assertEquals("Cached GPU verdict should remain intact after cancel", 2, backend.probeCalls.get())
        nextSession?.close()
    }

    @Test
    fun concurrentCancelAndCloseNeverCallsCancelAfterRelease() {
        val modelBasePath = createModelFiles("concurrent_cancel_close")
        val backend = FakeCancelableEngineBackend(
            probeOutputProvider = { createRichSignalPng(192, 192) },
            inferenceOutputProvider = { _, _ -> null }
        )
        val repo = createRepository(backend)
        val executor = Executors.newFixedThreadPool(4)
        try {
            repeat(200) {
                val session = repo.openSession("concurrent_cancel_close", modelBasePath, preferGpu = false)
                assertNotNull(session)
                val startGate = CountDownLatch(1)
                val doneGate = CountDownLatch(4)
                val failure = AtomicReference<Throwable?>(null)

                repeat(2) {
                    executor.execute {
                        try {
                            startGate.await(5, TimeUnit.SECONDS)
                            session!!.cancel()
                        } catch (t: Throwable) {
                            failure.compareAndSet(null, t)
                        } finally {
                            doneGate.countDown()
                        }
                    }
                }
                repeat(2) {
                    executor.execute {
                        try {
                            startGate.await(5, TimeUnit.SECONDS)
                            session!!.close()
                        } catch (t: Throwable) {
                            failure.compareAndSet(null, t)
                        } finally {
                            doneGate.countDown()
                        }
                    }
                }

                startGate.countDown()
                assertTrue("Concurrent cancel/close timed out", doneGate.await(5, TimeUnit.SECONDS))
                assertNull("Unexpected exception during concurrent cancel/close", failure.get())
                assertFalse(
                    "cancelLocalTask must never observe a released enginePtr",
                    backend.cancelAfterReleaseObserved.get()
                )
            }
        } finally {
            executor.shutdownNow()
        }
    }

    private fun createRepository(backend: FakeCancelableEngineBackend): NativeImageProcessingRepository {
        return NativeImageProcessingRepository(
            context = context,
            logRepository = logRepository,
            engineBackend = backend,
            validationCache = GpuValidationCache(context, logRepository),
            appVersionCodeProvider = { 1L }
        )
    }

    private fun createModelFiles(name: String): String {
        val paramFile = File(tempFolder.root, "$name.param")
        val binFile = File(tempFolder.root, "$name.bin")
        paramFile.writeText("param:$name")
        binFile.writeText("bin:$name")
        return File(tempFolder.root, name).absolutePath
    }

    private fun writeInputPng(fileName: String, width: Int, height: Int): File {
        val file = File(tempFolder.root, fileName)
        file.writeBytes(createRichSignalPng(width, height))
        return file
    }

    private fun deleteCacheFiles() {
        cacheFile.delete()
        File(context.filesDir, "${GpuValidationCache.CACHE_FILE_NAME}.tmp").delete()
    }

    private fun createRichSignalPng(width: Int, height: Int): ByteArray {
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        for (y in 0 until height) {
            for (x in 0 until width) {
                val r = (x * 255) / (width - 1).coerceAtLeast(1)
                val g = (y * 255) / (height - 1).coerceAtLeast(1)
                val b = ((r + g) / 2) and 0xFF
                bitmap.setPixel(x, y, Color.rgb(r, g, b))
            }
        }
        return ByteArrayOutputStream().use { out ->
            bitmap.compress(Bitmap.CompressFormat.PNG, 100, out)
            bitmap.recycle()
            out.toByteArray()
        }
    }

    private class FakeCancelableEngineBackend(
        private val probeOutputProvider: () -> ByteArray?,
        private val inferenceOutputProvider: (Long, NCNNEngine.LocalProgressListener?) -> ByteArray?
    ) : NativeEngineBackend {
        private val nextHandle = AtomicLong(1L)
        private val liveHandles = java.util.concurrent.ConcurrentHashMap.newKeySet<Long>()
        private val handleDevices = java.util.concurrent.ConcurrentHashMap<Long, Int>()

        val probeCalls = AtomicInteger(0)
        val inferenceCalls = AtomicInteger(0)
        val cancelCalls = AtomicInteger(0)
        val releaseCalls = AtomicInteger(0)
        val cancelAfterReleaseObserved = AtomicBoolean(false)

        override fun init(deviceType: Int): Long {
            val handle = nextHandle.getAndIncrement()
            liveHandles.add(handle)
            handleDevices[handle] = deviceType
            return handle
        }

        override fun loadModel(enginePtr: Long, modelBasePath: String): Boolean = true

        override fun getScaleFactor(enginePtr: Long): Int = 2

        override fun getCurrentDevice(enginePtr: Long): Int = handleDevices[enginePtr] ?: 0

        override fun getHardwareId(enginePtr: Long): String = "vulkan|TestGPU|driver-1"

        override fun getLastError(): String = "Local processing canceled"

        override fun processImage(
            enginePtr: Long,
            inputImage: ByteArray,
            width: Int,
            height: Int,
            channels: Int,
            outputFormat: String,
            outputQuality: Int,
            encoderSettings: EncoderSettings,
            outputScale: Double,
            outputWidth: Int,
            outputHeight: Int,
            resizeFilter: String,
            metadataBytes: ByteArray?,
            progressListener: NCNNEngine.LocalProgressListener?,
            ttaMode: Boolean,
            doubleUpscale: Boolean
        ): ByteArray? {
            if (width == 96 && height == 96) {
                probeCalls.incrementAndGet()
                return probeOutputProvider()
            }
            inferenceCalls.incrementAndGet()
            return inferenceOutputProvider(enginePtr, progressListener)
        }

        override fun cancelLocalTask(enginePtr: Long) {
            cancelCalls.incrementAndGet()
            if (!liveHandles.contains(enginePtr)) {
                cancelAfterReleaseObserved.set(true)
            }
        }

        override fun release(enginePtr: Long) {
            releaseCalls.incrementAndGet()
            liveHandles.remove(enginePtr)
        }
    }
}
