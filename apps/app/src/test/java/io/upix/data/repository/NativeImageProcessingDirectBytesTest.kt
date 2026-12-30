package io.upix.data.repository

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Color
import android.net.Uri
import io.upix.nativelib.NCNNEngine
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.CancellationException
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@RunWith(RobolectricTestRunner::class)
class NativeImageProcessingDirectBytesTest {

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
    fun processToBytesReturnsValidatedBytesWithoutStagingWriteOrPathStateLogs() {
        val modelBasePath = createModelFiles("direct_bytes_model")
        val expectedPng = createRichSignalPng(32, 32)
        val backend = FakeBackend(
            probeOutputProvider = { createRichSignalPng(192, 192) },
            inferenceOutputProvider = { expectedPng }
        )
        val repo = createRepository(backend)
        val session = repo.openSession("direct_bytes_model", modelBasePath, preferGpu = false)
        assertNotNull(session)

        val tempRoot = File(context.cacheDir, "outputs_temp")
        tempRoot.deleteRecursively()

        val inputFile = writeInputPng("input.png", 16, 16)
        val logicalOutputFile = File(File(tempRoot, "batch_test"), "input.png")
        val input = ResolvedImageInput(uri = Uri.fromFile(inputFile), displayName = "input.png")

        val result = session!!.processToBytes(input, logicalOutputFile)
        session.close()

        assertTrue("Expected processToBytes to succeed: ${result.exceptionOrNull()}", result.isSuccess)
        val processResult = result.getOrThrow()
        assertEquals(16, processResult.inputWidth)
        assertEquals(16, processResult.inputHeight)
        assertEquals(32, processResult.outputWidth)
        assertEquals(32, processResult.outputHeight)
        assertNotNull("encodedBytes must be populated in memory", processResult.encodedBytes)
        assertArrayEquals(expectedPng, processResult.encodedBytes)

        assertFalse("processToBytes must not create staging file", logicalOutputFile.exists())
        assertFalse("processToBytes must not create tempOutputRootDir", tempRoot.exists())

        val pathStateLogs = logRepository.logs.value.filter { it.message.contains("Output state[") }
        assertTrue(
            "processToBytes must not invoke logOutputPathState (found ${pathStateLogs.size} logs)",
            pathStateLogs.isEmpty()
        )
    }

    @Test
    fun processToBytesStillValidatesOutputDimensionsAndRejectsMismatch() {
        val modelBasePath = createModelFiles("direct_bytes_invalid_dims")
        val wrongSizePng = createRichSignalPng(24, 24)
        val backend = FakeBackend(
            probeOutputProvider = { createRichSignalPng(192, 192) },
            inferenceOutputProvider = { wrongSizePng }
        )
        val repo = createRepository(backend)
        val session = repo.openSession("direct_bytes_invalid_dims", modelBasePath, preferGpu = false)
        assertNotNull(session)

        val inputFile = writeInputPng("input.png", 16, 16)
        val logicalOutputFile = File(tempFolder.root, "output.png")
        val input = ResolvedImageInput(uri = Uri.fromFile(inputFile), displayName = "input.png")

        val result = session!!.processToBytes(input, logicalOutputFile)
        session.close()

        assertTrue("Mismatched output dimensions must fail validation", result.isFailure)
        assertFalse(logicalOutputFile.exists())
    }

    @Test
    fun processToBytesRespectsCancellationWithoutWritingFiles() {
        val modelBasePath = createModelFiles("direct_bytes_cancel")
        val backend = FakeBackend(
            probeOutputProvider = { createRichSignalPng(192, 192) },
            inferenceOutputProvider = { createRichSignalPng(32, 32) }
        )
        val repo = createRepository(backend)
        val session = repo.openSession("direct_bytes_cancel", modelBasePath, preferGpu = false)
        assertNotNull(session)

        val inputFile = writeInputPng("input.png", 16, 16)
        val logicalOutputFile = File(tempFolder.root, "canceled.png")
        val input = ResolvedImageInput(uri = Uri.fromFile(inputFile), displayName = "input.png")

        session!!.cancel()
        val result = session.processToBytes(input, logicalOutputFile)
        session.close()

        assertTrue(result.isFailure)
        assertTrue(result.exceptionOrNull() is CancellationException)
        assertFalse(logicalOutputFile.exists())
    }

    @Test
    fun legacyFileBasedProcessStillWritesOutputFileForDirectCallers() {
        val modelBasePath = createModelFiles("legacy_file_process")
        val expectedPng = createRichSignalPng(32, 32)
        val backend = FakeBackend(
            probeOutputProvider = { createRichSignalPng(192, 192) },
            inferenceOutputProvider = { expectedPng }
        )
        val repo = createRepository(backend)
        val session = repo.openSession("legacy_file_process", modelBasePath, preferGpu = false)
        assertNotNull(session)

        val inputFile = writeInputPng("input.png", 16, 16)
        val outputFile = File(tempFolder.root, "legacy_output.png")
        val input = ResolvedImageInput(uri = Uri.fromFile(inputFile), displayName = "input.png")

        val result = session!!.process(input, outputFile)
        session.close()

        assertTrue(result.isSuccess)
        assertTrue(outputFile.exists())
        assertArrayEquals(expectedPng, outputFile.readBytes())
    }

    private fun createRepository(backend: NativeEngineBackend): NativeImageProcessingRepository {
        return NativeImageProcessingRepository(
            context = context,
            logRepository = logRepository,
            engineBackend = backend,
            validationCache = GpuValidationCache(context, logRepository),
            appVersionCodeProvider = { 1L }
        )
    }

    private fun deleteCacheFiles() {
        cacheFile.delete()
        File(cacheFile.parentFile, "${cacheFile.name}.tmp").delete()
    }

    private fun createModelFiles(modelName: String): String {
        val base = File(tempFolder.root, modelName)
        File("${base.absolutePath}.param").writeText("param-data-$modelName")
        File("${base.absolutePath}.bin").writeText("bin-data-$modelName")
        return base.absolutePath
    }

    private fun writeInputPng(name: String, width: Int, height: Int): File {
        val file = File(tempFolder.root, name)
        file.writeBytes(createRichSignalPng(width, height))
        return file
    }

    private fun createRichSignalPng(width: Int, height: Int): ByteArray {
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        for (y in 0 until height) {
            for (x in 0 until width) {
                val r = (x * 255) / (width - 1).coerceAtLeast(1)
                val g = (y * 255) / (height - 1).coerceAtLeast(1)
                val b = ((x + y) * 127) / (width + height).coerceAtLeast(1)
                bitmap.setPixel(x, y, Color.rgb(r, g, b))
            }
        }
        val out = ByteArrayOutputStream()
        bitmap.compress(Bitmap.CompressFormat.PNG, 100, out)
        bitmap.recycle()
        return out.toByteArray()
    }

    private class FakeBackend(
        private val probeOutputProvider: () -> ByteArray?,
        private val inferenceOutputProvider: () -> ByteArray?
    ) : NativeEngineBackend {
        private val nextHandle = AtomicLong(100L)
        private val processCalls = AtomicInteger(0)

        override fun init(deviceType: Int): Long = nextHandle.incrementAndGet()
        override fun loadModel(enginePtr: Long, modelBasePath: String): Boolean = true
        override fun getScaleFactor(enginePtr: Long): Int = 2
        override fun getCurrentDevice(enginePtr: Long): Int = 0
        override fun getHardwareId(enginePtr: Long): String = "test-cpu"
        override fun getLastError(): String? = null
        override fun release(enginePtr: Long) = Unit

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
            processCalls.incrementAndGet()
            return if (width == 96 && height == 96) {
                probeOutputProvider()
            } else {
                inferenceOutputProvider()
            }
        }
    }
}
