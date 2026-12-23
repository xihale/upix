package io.upix.service

import android.os.Looper
import io.upix.UpixApplication
import org.junit.After
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.Robolectric
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows
import org.robolectric.android.controller.ServiceController
import org.robolectric.shadows.ShadowPowerManager

@RunWith(RobolectricTestRunner::class)
class ProcessingKeepAliveServiceTest {

    private lateinit var coordinator: ProcessingForegroundCoordinator
    private var controller: ServiceController<ProcessingKeepAliveService>? = null

    @Before
    fun setUp() {
        ShadowPowerManager.reset()
        val app = RuntimeEnvironment.getApplication() as UpixApplication
        coordinator = app.container.processingForegroundCoordinator
        coordinator.onProgress(ForegroundProgressSnapshot(active = false))
    }

    @After
    fun tearDown() {
        coordinator.onProgress(ForegroundProgressSnapshot(active = false))
        controller?.destroy()
        controller = null
        ShadowPowerManager.reset()
    }

    @Test
    fun localBatchAcquiresOnlyPartialWakeLock() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-1",
                remoteMode = false
            )
        )

        val service = startService()

        assertTrue(service.isWakeLockHeld)
        assertTrue(ShadowPowerManager.getLatestWakeLock()?.isHeld == true)
        assertFalse(service.isWifiLockHeld)
    }

    @Test
    fun remoteBatchAcquiresBothWakeLockAndWifiLock() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-1",
                remoteMode = true
            )
        )

        val service = startService()

        assertTrue(service.isWakeLockHeld)
        assertTrue(ShadowPowerManager.getLatestWakeLock()?.isHeld == true)
        assertTrue(service.isWifiLockHeld)
    }

    @Test
    fun mixedQueueTogglesWifiLockWhileKeepingWakeLockHeld() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-1",
                remoteMode = false
            )
        )

        val service = startService()
        val initialWakeLock = ShadowPowerManager.getLatestWakeLock()
        assertNotNull(initialWakeLock)
        assertTrue(service.isWakeLockHeld)
        assertFalse(service.isWifiLockHeld)

        // Local -> Remote: acquires WifiLock even though PARTIAL_WAKE_LOCK is already held.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-1",
                remoteMode = true
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertTrue(initialWakeLock?.isHeld == true)
        assertTrue(service.isWifiLockHeld)

        // Inter-batch queue gap (active = true, remoteMode = false): releases WifiLock only.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = null,
                remoteMode = false
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertTrue(initialWakeLock?.isHeld == true)
        assertFalse(service.isWifiLockHeld)

        // Gap -> Remote again: re-acquires WifiLock.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-2",
                remoteMode = true
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertTrue(initialWakeLock?.isHeld == true)
        assertTrue(service.isWifiLockHeld)

        // Remote -> Local: releases WifiLock while keeping PARTIAL_WAKE_LOCK held.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-2",
                remoteMode = false
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertTrue(initialWakeLock?.isHeld == true)
        assertFalse(service.isWifiLockHeld)
    }

    @Test
    fun inactiveStateReleasesBothWakeLockAndWifiLock() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-1",
                remoteMode = true
            )
        )

        val service = startService()
        val wakeLock = ShadowPowerManager.getLatestWakeLock()
        assertNotNull(wakeLock)
        assertTrue(service.isWakeLockHeld)
        assertTrue(service.isWifiLockHeld)

        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = false,
                runningTaskId = "remote-1",
                remoteMode = true
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertFalse(service.isWakeLockHeld)
        assertFalse(wakeLock?.isHeld == true)
        assertFalse(service.isWifiLockHeld)
    }

    @Test
    fun onStartCommandSyncsWifiLockWithSnapshotRemoteMode() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-1",
                remoteMode = false
            )
        )

        val serviceController = Robolectric.buildService(ProcessingKeepAliveService::class.java)
            .create()
        controller = serviceController
        val service = serviceController.get()
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertFalse(service.isWifiLockHeld)

        serviceController.startCommand(0, 0)
        assertTrue(service.isWakeLockHeld)
        assertFalse(service.isWifiLockHeld)

        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-1",
                remoteMode = true
            )
        )
        serviceController.startCommand(0, 1)
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertTrue(service.isWifiLockHeld)
    }

    private fun startService(): ProcessingKeepAliveService {
        val serviceController = Robolectric.buildService(ProcessingKeepAliveService::class.java)
            .create()
            .startCommand(0, 0)
        controller = serviceController
        Shadows.shadowOf(Looper.getMainLooper()).idle()
        return serviceController.get()
    }
}
