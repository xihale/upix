package io.upix.service

import android.app.Notification
import android.app.NotificationManager
import android.content.Context
import android.os.Looper
import android.os.SystemClock
import io.upix.R
import io.upix.UpixApplication
import io.upix.data.model.LocalItemPhase
import org.junit.After
import org.junit.Assert.assertEquals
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
import org.robolectric.shadows.ShadowSystemClock
import java.time.Duration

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

    @Test
    fun localSetupNotificationIsIndeterminateWithLoadingModelLabel() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-setup",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 1,
                currentItemName = "photo.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.LOADING_MODEL,
                overallProgressPercent = null
            )
        )

        startService()

        val notification = latestProgressNotification()
        assertNotNull(notification)
        assertTrue(notification!!.extras.getBoolean(Notification.EXTRA_PROGRESS_INDETERMINATE))
        val text = notification.extras.getCharSequence(Notification.EXTRA_TEXT)?.toString().orEmpty()
        val expectedPhase = RuntimeEnvironment.getApplication()
            .getString(R.string.processing_local_phase_loading_model)
        assertTrue("Expected '$expectedPhase' in '$text'", text.contains(expectedPhase))
    }

    @Test
    fun localInferenceNotificationShowsScaledDeterminateProgressPercentEtaAndThrottlesAt1Hz() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-inf",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 1,
                currentItemName = "photo.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.INFERENCE,
                localInferencePercent = 42,
                localEtaSeconds = 8,
                overallProgressPercent = 42
            )
        )

        startService()

        val first = latestProgressNotification()
        assertNotNull(first)
        assertFalse(first!!.extras.getBoolean(Notification.EXTRA_PROGRESS_INDETERMINATE))
        assertEquals(100, first.extras.getInt(Notification.EXTRA_PROGRESS_MAX))
        assertEquals(42, first.extras.getInt(Notification.EXTRA_PROGRESS))
        val firstText = first.extras.getCharSequence(Notification.EXTRA_TEXT)?.toString().orEmpty()
        val expectedFirst = RuntimeEnvironment.getApplication()
            .getString(R.string.processing_local_phase_inference_eta, 42, 8)
        assertTrue("Expected '$expectedFirst' in '$firstText'", firstText.contains(expectedFirst))

        // Rapid update within 1s window should be throttled.
        ShadowSystemClock.advanceBy(Duration.ofMillis(250))
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-inf",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 1,
                currentItemName = "photo.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.INFERENCE,
                localInferencePercent = 55,
                localEtaSeconds = 6,
                overallProgressPercent = 55
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()
        assertEquals(42, latestProgressNotification()!!.extras.getInt(Notification.EXTRA_PROGRESS))

        // Advancing past 1s allows the next inference update through.
        ShadowSystemClock.advanceBy(Duration.ofMillis(1_000))
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-inf",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 1,
                currentItemName = "photo.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.INFERENCE,
                localInferencePercent = 75,
                localEtaSeconds = 3,
                overallProgressPercent = 75
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()
        assertEquals(75, latestProgressNotification()!!.extras.getInt(Notification.EXTRA_PROGRESS))

        // Transitioning to ENCODING updates immediately even without waiting 1s.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-inf",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 1,
                currentItemName = "photo.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.ENCODING,
                overallProgressPercent = 100
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()
        val encodingNotif = latestProgressNotification()!!
        val encodingText = encodingNotif.extras.getCharSequence(Notification.EXTRA_TEXT)?.toString().orEmpty()
        val expectedEncoding = RuntimeEnvironment.getApplication()
            .getString(R.string.processing_local_phase_encoding)
        assertTrue("Expected '$expectedEncoding' in '$encodingText'", encodingText.contains(expectedEncoding))
        assertEquals(100, encodingNotif.extras.getInt(Notification.EXTRA_PROGRESS))
    }

    private fun latestProgressNotification(): Notification? {
        val manager = RuntimeEnvironment.getApplication()
            .getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        return Shadows.shadowOf(manager).getNotification(1001)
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
