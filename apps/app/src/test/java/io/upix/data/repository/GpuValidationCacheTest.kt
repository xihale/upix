package io.upix.data.repository

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Color
import android.net.Uri
import io.upix.nativelib.NCNNEngine
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.concurrent.atomic.AtomicLong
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
class GpuValidationCacheTest {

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
    fun cachedPassSkipsValidationOnRepeatRunsAndAcrossProcessRestart() {
        val modelBasePath = createModelFiles("span_x2")
        val backend = FakeNativeEngineBackend(
            hardwareId = "vulkan|Adreno (TM) 740|driver-512000",
            probeOutputProvider = { createRichSignalPng(192, 192) }
        )

        val repo1 = createRepository(backend, appVersionCode = 2L)
        val firstSession = repo1.openSession("span_x2", modelBasePath, preferGpu = true)
        assertNotNull(firstSession)
        assertEquals(2, backend.probeCalls)
        assertEquals(1, backend.gpuLoadModelCalls)
        firstSession?.close()

        val secondSession = repo1.openSession("span_x2", modelBasePath, preferGpu = true)
        assertNotNull(secondSession)
        assertEquals("Second run on same repo should skip GPU probes", 2, backend.probeCalls)
        assertEquals(2, backend.gpuLoadModelCalls)
        secondSession?.close()

        // Simulate app process restart by constructing a brand-new repository and cache.
        val repo2 = createRepository(backend, appVersionCode = 2L)
        val thirdSession = repo2.openSession("span_x2", modelBasePath, preferGpu = true)
        assertNotNull(thirdSession)
        assertEquals("Run after restart should hit persisted cache and skip GPU probes", 2, backend.probeCalls)
        assertEquals(3, backend.gpuLoadModelCalls)
        thirdSession?.close()
    }

    @Test
    fun cachedFailSkipsGpuModelLoadAndProbesAndOpensCpuSessionDirectly() {
        val modelBasePath = createModelFiles("unstable_model")
        val backend = FakeNativeEngineBackend(
            hardwareId = "vulkan|Mali-G710|driver-100",
            probeOutputProvider = { createFlatPng(192, 192) }
        )

        val repo1 = createRepository(backend, appVersionCode = 2L)
        val firstSession = repo1.openSession("unstable_model", modelBasePath, preferGpu = true)
        assertNotNull(firstSession)
        assertEquals(2, backend.probeCalls)
        assertEquals(1, backend.gpuLoadModelCalls)
        assertEquals(1, backend.cpuLoadModelCalls)
        firstSession?.close()

        // Fresh repository instance simulating restart: should hit cached FAIL,
        // skip GPU model loading and probes, and open CPU directly.
        val repo2 = createRepository(backend, appVersionCode = 2L)
        val secondSession = repo2.openSession("unstable_model", modelBasePath, preferGpu = true)
        assertNotNull(secondSession)
        assertEquals("Cached fail must not run GPU probes", 2, backend.probeCalls)
        assertEquals("Cached fail must not load model onto GPU", 1, backend.gpuLoadModelCalls)
        assertEquals("Cached fail should open CPU session directly", 2, backend.cpuLoadModelCalls)
        secondSession?.close()
    }

    @Test
    fun nativeCpuFallbackDuringInitSkipsValidationWithoutCaching() {
        val modelBasePath = createModelFiles("cpu_fallback_model")
        val backend = FakeNativeEngineBackend(
            hardwareId = "cpu|cores-8",
            gpuInitFallsBackToCpu = true,
            probeOutputProvider = { createRichSignalPng(192, 192) }
        )

        val repo = createRepository(backend, appVersionCode = 2L)
        val session = repo.openSession("cpu_fallback_model", modelBasePath, preferGpu = true)
        assertNotNull(session)
        assertEquals("Native CPU fallback must skip GPU validation", 0, backend.probeCalls)
        assertEquals(0, backend.gpuLoadModelCalls)
        assertEquals(1, backend.cpuLoadModelCalls)
        assertFalse("CPU fallback must not create a GPU validation cache file", cacheFile.exists())
        session?.close()
    }

    @Test
    fun metadataOrEnvironmentChangesInvalidateCacheAndRerunValidation() {
        val modelBasePath = createModelFiles("changing_model")
        var currentVersionCode = 2L
        val backend = FakeNativeEngineBackend(
            hardwareId = "vulkan|Adreno 740|driver-100",
            probeOutputProvider = { createRichSignalPng(192, 192) }
        )
        val repo = NativeImageProcessingRepository(
            context = context,
            logRepository = logRepository,
            engineBackend = backend,
            validationCache = GpuValidationCache(context, logRepository),
            appVersionCodeProvider = { currentVersionCode }
        )

        // Initial run -> 2 probes
        repo.openSession("changing_model", modelBasePath, preferGpu = true)?.close()
        assertEquals(2, backend.probeCalls)

        // 1. Hardware ID (driver version) changes -> miss (+2 probes)
        backend.hardwareId = "vulkan|Adreno 740|driver-200"
        repo.openSession("changing_model", modelBasePath, preferGpu = true)?.close()
        assertEquals(4, backend.probeCalls)

        // 2. App version code changes -> miss (+2 probes)
        currentVersionCode = 3L
        repo.openSession("changing_model", modelBasePath, preferGpu = true)?.close()
        assertEquals(6, backend.probeCalls)

        // 3. .param file size changes -> miss (+2 probes)
        File("$modelBasePath.param").writeText("updated param content with extra bytes")
        repo.openSession("changing_model", modelBasePath, preferGpu = true)?.close()
        assertEquals(8, backend.probeCalls)

        // 4. .bin file lastModified timestamp changes -> miss (+2 probes)
        val binFile = File("$modelBasePath.bin")
        assertTrue(binFile.setLastModified(binFile.lastModified() + 5_000L))
        repo.openSession("changing_model", modelBasePath, preferGpu = true)?.close()
        assertEquals(10, backend.probeCalls)

        // 5. Repeat with no changes -> cache hit (+0 probes)
        repo.openSession("changing_model", modelBasePath, preferGpu = true)?.close()
        assertEquals(10, backend.probeCalls)
    }

    @Test
    fun emptyHardwareIdRunsValidationAndDoesNotPersist() {
        val modelBasePath = createModelFiles("unknown_hw_model")
        val backend = FakeNativeEngineBackend(
            hardwareId = "",
            probeOutputProvider = { createRichSignalPng(192, 192) }
        )
        val repo = createRepository(backend, appVersionCode = 2L)

        repo.openSession("unknown_hw_model", modelBasePath, preferGpu = true)?.close()
        assertEquals(2, backend.probeCalls)
        assertFalse("Empty hardware_id must not persist cache entries", cacheFile.exists())

        repo.openSession("unknown_hw_model", modelBasePath, preferGpu = true)?.close()
        assertEquals("Empty hardware_id must always re-run validation", 4, backend.probeCalls)
        assertFalse(cacheFile.exists())
    }

    @Test
    fun corruptedOrMismatchedSchemaCacheFallsBackToValidation() {
        val modelBasePath = createModelFiles("corrupt_cache_model")
        val backend = FakeNativeEngineBackend(
            hardwareId = "vulkan|Adreno 750|driver-42",
            probeOutputProvider = { createRichSignalPng(192, 192) }
        )

        // Corrupt JSON on disk
        cacheFile.writeText("{not valid json")
        val repo1 = createRepository(backend, appVersionCode = 2L)
        repo1.openSession("corrupt_cache_model", modelBasePath, preferGpu = true)?.close()
        assertEquals("Corrupted cache must fall back to running validation", 2, backend.probeCalls)

        // Subsequent open on a fresh repo should now hit the healed cache
        val repo2 = createRepository(backend, appVersionCode = 2L)
        repo2.openSession("corrupt_cache_model", modelBasePath, preferGpu = true)?.close()
        assertEquals(2, backend.probeCalls)

        // Mismatched schema version on disk -> treated as miss
        cacheFile.writeText("""{"schemaVersion":999,"entries":{}}""")
        val repo3 = createRepository(backend, appVersionCode = 2L)
        repo3.openSession("corrupt_cache_model", modelBasePath, preferGpu = true)?.close()
        assertEquals("Schema version mismatch must re-run validation", 4, backend.probeCalls)
    }

    @Test
    fun runtimeNativeGpuFailureEvictsCachedPassVerdict() {
        val modelBasePath = createModelFiles("runtime_fail_model")
        val inputPngFile = tempFolder.newFile("input.png").apply {
            writeBytes(createRichSignalPng(16, 16))
        }
        val outputFile = File(tempFolder.root, "output.png")

        val backend = FakeNativeEngineBackend(
            hardwareId = "vulkan|Adreno 740|driver-512000",
            probeOutputProvider = { createRichSignalPng(192, 192) },
            inferenceOutputProvider = { null }
        )
        val repo = createRepository(backend, appVersionCode = 2L)

        // 1. First open validates and caches PASS
        val firstSession = repo.openSession("runtime_fail_model", modelBasePath, preferGpu = true)
        assertNotNull(firstSession)
        assertEquals(2, backend.probeCalls)
        firstSession?.close()

        // 2. Second open hits cached PASS (0 probes)
        val cachedSession = repo.openSession("runtime_fail_model", modelBasePath, preferGpu = true)
        assertNotNull(cachedSession)
        assertEquals(2, backend.probeCalls)

        // 3. Real inference fails natively -> should return failure and evict cached PASS
        val processResult = cachedSession!!.process(
            input = ResolvedImageInput(
                uri = Uri.fromFile(inputPngFile),
                displayName = "input.png"
            ),
            outputFile = outputFile
        )
        assertTrue("Expected native GPU processing failure", processResult.isFailure)
        cachedSession.close()

        // 4. Third open (even after restart) must re-run validation because entry was evicted
        val repoAfterRestart = createRepository(backend, appVersionCode = 2L)
        val thirdSession = repoAfterRestart.openSession("runtime_fail_model", modelBasePath, preferGpu = true)
        assertNotNull(thirdSession)
        assertEquals("Evicted entry must trigger re-validation on next openSession", 4, backend.probeCalls)
        thirdSession?.close()
    }

    @Test
    fun cachePrunesDeletedModelsAndBoundsTotalEntries() {
        var nowMs = 1_000L
        val cache = GpuValidationCache(
            cacheFile = cacheFile,
            logRepository = logRepository,
            clockMs = { nowMs++ },
            maxEntries = 2
        )

        val modelA = createModelFiles("model_a")
        val modelB = createModelFiles("model_b")
        val modelC = createModelFiles("model_c")

        val keyA = GpuValidationCacheKey.fromModelFiles("hw1", 2L, modelA)!!
        val keyB = GpuValidationCacheKey.fromModelFiles("hw1", 2L, modelB)!!
        val keyC = GpuValidationCacheKey.fromModelFiles("hw1", 2L, modelC)!!

        cache.put(keyA, GpuValidationVerdict.PASS)
        cache.put(keyB, GpuValidationVerdict.PASS)
        assertEquals(GpuValidationVerdict.PASS, cache.get(keyA))
        assertEquals(GpuValidationVerdict.PASS, cache.get(keyB))

        // Delete modelB files; inserting modelC should prune deleted modelB and keep modelA + modelC.
        assertTrue(File("$modelB.param").delete())
        cache.put(keyC, GpuValidationVerdict.FAIL)

        val reloaded = GpuValidationCache(
            cacheFile = cacheFile,
            logRepository = logRepository,
            clockMs = { nowMs++ },
            maxEntries = 2
        )
        assertEquals(GpuValidationVerdict.PASS, reloaded.get(keyA))
        assertNull("Deleted model entry should be pruned", reloaded.get(keyB))
        assertEquals(GpuValidationVerdict.FAIL, reloaded.get(keyC))

        // Insert a 3rd live model -> oldest entry (keyA) evicted to respect maxEntries = 2.
        val modelD = createModelFiles("model_d")
        val keyD = GpuValidationCacheKey.fromModelFiles("hw1", 2L, modelD)!!
        reloaded.put(keyD, GpuValidationVerdict.PASS)

        val reloadedAgain = GpuValidationCache(
            cacheFile = cacheFile,
            logRepository = logRepository,
            clockMs = { nowMs++ },
            maxEntries = 2
        )
        assertNull("Oldest entry should be evicted when exceeding maxEntries", reloadedAgain.get(keyA))
        assertEquals(GpuValidationVerdict.FAIL, reloadedAgain.get(keyC))
        assertEquals(GpuValidationVerdict.PASS, reloadedAgain.get(keyD))
    }

    private fun createRepository(
        backend: FakeNativeEngineBackend,
        appVersionCode: Long
    ): NativeImageProcessingRepository {
        return NativeImageProcessingRepository(
            context = context,
            logRepository = logRepository,
            engineBackend = backend,
            validationCache = GpuValidationCache(context, logRepository),
            appVersionCodeProvider = { appVersionCode }
        )
    }

    private fun createModelFiles(name: String): String {
        val baseDir = tempFolder.root
        val paramFile = File(baseDir, "$name.param").apply { writeText("param:$name") }
        val binFile = File(baseDir, "$name.bin").apply { writeBytes(ByteArray(16) { 0x2A }) }
        assertTrue(paramFile.isFile && binFile.isFile)
        return File(baseDir, name).absolutePath
    }

    private fun deleteCacheFiles() {
        cacheFile.delete()
        File(cacheFile.path + ".new").deleteRecursively()
        File(cacheFile.path + ".bak").delete()
    }

    private fun createRichSignalPng(width: Int, height: Int): ByteArray {
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        for (y in 0 until height) {
            for (x in 0 until width) {
                val r = (x * 255) / (width - 1).coerceAtLeast(1)
                val g = (y * 255) / (height - 1).coerceAtLeast(1)
                val b = if (((x / 8) + (y / 8)) % 2 == 0) 220 else 30
                bitmap.setPixel(x, y, Color.rgb(r, g, b))
            }
        }
        return ByteArrayOutputStream().use { out ->
            bitmap.compress(Bitmap.CompressFormat.PNG, 100, out)
            bitmap.recycle()
            out.toByteArray()
        }
    }

    private fun createFlatPng(width: Int, height: Int): ByteArray {
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        bitmap.eraseColor(Color.BLACK)
        return ByteArrayOutputStream().use { out ->
            bitmap.compress(Bitmap.CompressFormat.PNG, 100, out)
            bitmap.recycle()
            out.toByteArray()
        }
    }

    private class FakeNativeEngineBackend(
        var hardwareId: String,
        var gpuInitFallsBackToCpu: Boolean = false,
        var probeOutputProvider: () -> ByteArray?,
        var inferenceOutputProvider: () -> ByteArray? = { null }
    ) : NativeEngineBackend {
        private val nextHandle = AtomicLong(1L)
        private val handleDevices = mutableMapOf<Long, Int>()

        var gpuLoadModelCalls = 0
        var cpuLoadModelCalls = 0
        var probeCalls = 0
        var inferenceCalls = 0

        override fun init(deviceType: Int): Long {
            val handle = nextHandle.getAndIncrement()
            val actualDevice = if (deviceType == 1 && gpuInitFallsBackToCpu) 0 else deviceType
            handleDevices[handle] = actualDevice
            return handle
        }

        override fun loadModel(enginePtr: Long, modelBasePath: String): Boolean {
            if (handleDevices[enginePtr] == 1) {
                gpuLoadModelCalls++
            } else {
                cpuLoadModelCalls++
            }
            return true
        }

        override fun getScaleFactor(enginePtr: Long): Int = 2

        override fun getCurrentDevice(enginePtr: Long): Int = handleDevices[enginePtr] ?: 0

        override fun getHardwareId(enginePtr: Long): String? = hardwareId

        override fun getLastError(): String? = "simulated native failure"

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
            return if (width == 96 && height == 96) {
                probeCalls++
                probeOutputProvider()
            } else {
                inferenceCalls++
                inferenceOutputProvider()
            }
        }

        override fun release(enginePtr: Long) {
            handleDevices.remove(enginePtr)
        }
    }
}
