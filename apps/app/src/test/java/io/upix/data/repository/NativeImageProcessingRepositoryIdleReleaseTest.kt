package io.upix.data.repository

import android.content.Context
import io.upix.GpuIdleReleaseScheduler
import io.upix.nativelib.NCNNEngine
import io.upix.nativelib.NativeEngineState
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class NativeImageProcessingRepositoryIdleReleaseTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private lateinit var context: Context
    private lateinit var logRepository: LogRepository

    @Before
    fun setUp() {
        context = RuntimeEnvironment.getApplication()
        logRepository = LogRepository()
        NativeEngineState.resetForTesting()
    }

    @After
    fun tearDown() {
        NativeEngineState.resetForTesting()
    }

    @Test
    fun closingSessionSchedulesSingleDebouncedGpuReleaseAfterIdleTimeout() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        val releaseGpuCalls = AtomicInteger(0)
        val scheduler = GpuIdleReleaseScheduler(
            scope = this,
            ioDispatcher = dispatcher,
            idleTimeoutMs = 45_000L,
            releaseNativeGpuMemory = {
                releaseGpuCalls.incrementAndGet()
                true
            }
        )
        val backend = FakeLifecycleBackend()
        val repo = createRepository(backend, scheduler)
        val modelBasePath = createModelFiles("idle_close")

        val session = repo.openSession("idle_close", modelBasePath, preferGpu = false)
        assertNotNull(session)

        // Repeated close() is idempotent and schedules only one release after the idle window.
        session!!.close()
        session.close()
        assertEquals(1, backend.releaseCalls.get())

        advanceTimeBy(44_999L)
        runCurrent()
        assertEquals(0, releaseGpuCalls.get())

        advanceTimeBy(1L)
        runCurrent()
        assertEquals(1, releaseGpuCalls.get())
    }

    @Test
    fun openingNewSessionBeforeIdleExpiryCancelsPendingGpuRelease() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        val releaseGpuCalls = AtomicInteger(0)
        val scheduler = GpuIdleReleaseScheduler(
            scope = this,
            ioDispatcher = dispatcher,
            idleTimeoutMs = 45_000L,
            releaseNativeGpuMemory = {
                releaseGpuCalls.incrementAndGet()
                true
            }
        )
        val backend = FakeLifecycleBackend()
        val repo = createRepository(backend, scheduler)
        val modelBasePath = createModelFiles("idle_cancel_reopen")

        val firstSession = repo.openSession("idle_cancel_reopen", modelBasePath, preferGpu = false)
        assertNotNull(firstSession)
        firstSession!!.close()

        advanceTimeBy(20_000L)
        runCurrent()
        assertEquals(0, releaseGpuCalls.get())

        // Opening a new session before the idle window expires cancels the pending release.
        val secondSession = repo.openSession("idle_cancel_reopen", modelBasePath, preferGpu = false)
        assertNotNull(secondSession)

        advanceTimeBy(60_000L)
        runCurrent()
        assertEquals(0, releaseGpuCalls.get())

        // Closing the second session schedules a fresh idle timer.
        secondSession!!.close()
        advanceTimeBy(45_000L)
        runCurrent()
        assertEquals(1, releaseGpuCalls.get())
    }

    private fun createRepository(
        backend: FakeLifecycleBackend,
        scheduler: GpuIdleReleaseScheduler
    ): NativeImageProcessingRepository {
        return NativeImageProcessingRepository(
            context = context,
            logRepository = logRepository,
            engineBackend = backend,
            validationCache = GpuValidationCache(context, logRepository),
            appVersionCodeProvider = { 1L },
            onSessionOpened = { scheduler.cancelPendingIdleRelease() },
            onSessionClosed = { scheduler.scheduleIdleRelease("session_closed") }
        )
    }

    private fun createModelFiles(name: String): String {
        File(tempFolder.root, "$name.param").writeText("param:$name")
        File(tempFolder.root, "$name.bin").writeText("bin:$name")
        return File(tempFolder.root, name).absolutePath
    }

    private class FakeLifecycleBackend : NativeEngineBackend {
        private val nextHandle = AtomicLong(1L)
        val releaseCalls = AtomicInteger(0)

        override fun init(deviceType: Int): Long = nextHandle.getAndIncrement()

        override fun loadModel(enginePtr: Long, modelBasePath: String): Boolean = true

        override fun getScaleFactor(enginePtr: Long): Int = 2

        override fun getCurrentDevice(enginePtr: Long): Int = 0

        override fun getHardwareId(enginePtr: Long): String = "cpu"

        override fun getLastError(): String = ""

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
        ): ByteArray? = null

        override fun release(enginePtr: Long) {
            releaseCalls.incrementAndGet()
        }
    }
}
