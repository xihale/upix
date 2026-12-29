package io.upix

import android.os.Looper
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.asCoroutineDispatcher
import kotlinx.coroutines.cancel
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class GpuIdleReleaseSchedulerTest {

    @Test
    fun scheduleIdleRelease_beforeLocalEngineInit_isNoOp() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        val releaseCalls = AtomicInteger(0)
        val scheduler = GpuIdleReleaseScheduler(
            scope = this,
            ioDispatcher = dispatcher,
            idleTimeoutMs = 45_000L,
            isLocalEngineInitialized = { false },
            releaseNativeGpuMemory = {
                releaseCalls.incrementAndGet()
                true
            }
        )

        assertNull(scheduler.scheduleIdleRelease("session_closed"))
        assertNull(scheduler.releaseNow("trim"))
        advanceTimeBy(60_000L)
        runCurrent()
        assertEquals(0, releaseCalls.get())
    }

    @Test
    fun scheduleIdleRelease_firesOnceAfterIdleTimeoutAndDebouncesRepeatedCalls() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        val releaseCalls = AtomicInteger(0)
        val scheduler = GpuIdleReleaseScheduler(
            scope = this,
            ioDispatcher = dispatcher,
            idleTimeoutMs = 45_000L,
            isLocalEngineInitialized = { true },
            releaseNativeGpuMemory = {
                releaseCalls.incrementAndGet()
                true
            }
        )

        scheduler.scheduleIdleRelease("first_close")
        advanceTimeBy(30_000L)
        runCurrent()
        assertEquals(0, releaseCalls.get())

        // Second close resets the idle window so only a single debounced release fires.
        scheduler.scheduleIdleRelease("second_close")
        advanceTimeBy(30_000L)
        runCurrent()
        assertEquals(0, releaseCalls.get())

        advanceTimeBy(15_000L)
        runCurrent()
        assertEquals(1, releaseCalls.get())
    }

    @Test
    fun cancelPendingIdleRelease_preventsScheduledReleaseFromFiring() = runTest {
        val dispatcher = StandardTestDispatcher(testScheduler)
        val releaseCalls = AtomicInteger(0)
        val scheduler = GpuIdleReleaseScheduler(
            scope = this,
            ioDispatcher = dispatcher,
            idleTimeoutMs = 45_000L,
            isLocalEngineInitialized = { true },
            releaseNativeGpuMemory = {
                releaseCalls.incrementAndGet()
                true
            }
        )

        scheduler.scheduleIdleRelease("session_closed")
        advanceTimeBy(20_000L)
        runCurrent()
        scheduler.cancelPendingIdleRelease()

        advanceTimeBy(60_000L)
        runCurrent()
        assertEquals(0, releaseCalls.get())
    }

    @Test
    fun releaseNow_cancelsPendingTimerAndDeduplicatesConcurrentCalls() {
        val executor = Executors.newFixedThreadPool(2) { runnable ->
            Thread(runnable, "test-io-scheduler")
        }
        val dispatcher = executor.asCoroutineDispatcher()
        val scope = CoroutineScope(SupervisorJob() + dispatcher)
        try {
            val releaseCalls = AtomicInteger(0)
            val ranOffMainThread = AtomicBoolean(false)
            val threadName = AtomicReference<String>()
            val enteredRelease = CountDownLatch(1)
            val allowReleaseToFinish = CountDownLatch(1)
            val scheduler = GpuIdleReleaseScheduler(
                scope = scope,
                ioDispatcher = dispatcher,
                idleTimeoutMs = 60_000L,
                isLocalEngineInitialized = { true },
                releaseNativeGpuMemory = {
                    threadName.set(Thread.currentThread().name)
                    ranOffMainThread.set(Looper.myLooper() != Looper.getMainLooper())
                    releaseCalls.incrementAndGet()
                    enteredRelease.countDown()
                    allowReleaseToFinish.await(5, TimeUnit.SECONDS)
                    true
                }
            )

            val pendingIdle = scheduler.scheduleIdleRelease("session_closed")
            val firstImmediate = scheduler.releaseNow("trim_ui_hidden")
            assertTrue("Expected first release to start", enteredRelease.await(5, TimeUnit.SECONDS))
            assertTrue("Pending idle timer must be cancelled", pendingIdle?.isCancelled == true)

            // Concurrent releaseNow while first is still in flight returns the same job without duplicate calls.
            val secondImmediate = scheduler.releaseNow("trim_background")
            assertSame(firstImmediate, secondImmediate)

            allowReleaseToFinish.countDown()
            kotlinx.coroutines.runBlocking {
                firstImmediate?.join()
            }

            assertEquals(1, releaseCalls.get())
            assertTrue("GPU release must run off main thread", ranOffMainThread.get())
            assertTrue(
                "Expected IO dispatcher thread, got ${threadName.get()}",
                threadName.get()?.startsWith("test-io-scheduler") == true
            )
        } finally {
            scope.cancel()
            executor.shutdownNow()
        }
    }
}
