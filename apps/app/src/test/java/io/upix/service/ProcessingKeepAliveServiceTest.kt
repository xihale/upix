package io.upix.service

import android.app.Notification
import android.app.NotificationManager
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.net.Uri
import android.os.Looper
import android.os.SystemClock
import androidx.core.content.IntentCompat
import io.upix.MainActivity
import io.upix.R
import io.upix.UpixApplication
import io.upix.data.model.LocalItemPhase
import io.upix.data.model.RemoteItemPhase
import io.upix.handleNotificationCompletionIntent
import java.io.File
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.launch
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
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

    private lateinit var app: UpixApplication
    private lateinit var coordinator: ProcessingForegroundCoordinator
    private var controller: ServiceController<ProcessingKeepAliveService>? = null

    @Before
    fun setUp() {
        ShadowPowerManager.reset()
        clearFileProviderCache()
        app = RuntimeEnvironment.getApplication() as UpixApplication
        coordinator = app.container.processingForegroundCoordinator
        coordinator.setAppInForeground(false)
        coordinator.onProgress(ForegroundProgressSnapshot(active = false))
        notificationManager().cancelAll()
    }

    @After
    fun tearDown() {
        coordinator.setAppInForeground(false)
        coordinator.onProgress(ForegroundProgressSnapshot(active = false))
        controller?.destroy()
        controller = null
        notificationManager().cancelAll()
        ShadowPowerManager.reset()
    }

    private fun clearFileProviderCache() {
        runCatching {
            val cacheField = androidx.core.content.FileProvider::class.java.getDeclaredField("sCache")
            cacheField.isAccessible = true
            (cacheField.get(null) as? MutableMap<*, *>)?.clear()
        }
    }

    private fun notificationManager(): NotificationManager =
        app.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager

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
    fun progressNotificationIncludesCancelActionPendingIntent() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "task-cancel-ui",
                modelName = "RealESRGAN x4plus",
                completedItems = 2,
                totalItems = 5,
                currentItemName = "IMG_4028.png"
            )
        )

        val service = startService()
        val notification = Shadows.shadowOf(service).lastForegroundNotification
        assertNotNull(notification)

        val actions = notification.actions
        assertNotNull(actions)
        assertEquals(1, actions.size)
        assertEquals(app.getString(R.string.notification_action_cancel), actions[0].title.toString())

        val cancelShadowPi = Shadows.shadowOf(actions[0].actionIntent)
        assertTrue(cancelShadowPi.isService)
        assertEquals(ProcessingKeepAliveService.ACTION_CANCEL, cancelShadowPi.savedIntent.action)
        assertEquals(
            ProcessingKeepAliveService::class.java.name,
            cancelShadowPi.savedIntent.component?.className
        )
    }

    @Test
    fun actionCancelDispatchesCancelRequestWhenActive() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "task-active-cancel"
            )
        )

        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
        var cancelRequests = 0
        scope.launch {
            coordinator.cancelRequests.collect {
                cancelRequests += 1
            }
        }
        try {
            val service = startService()
            val cancelIntent = Intent(app, ProcessingKeepAliveService::class.java).apply {
                action = ProcessingKeepAliveService.ACTION_CANCEL
            }
            service.onStartCommand(cancelIntent, 0, 1)
            Shadows.shadowOf(Looper.getMainLooper()).idle()

            assertEquals(1, cancelRequests)
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun actionCancelAfterJobFinishedStopsKeepAliveWithoutCrashing() {
        coordinator.onProgress(ForegroundProgressSnapshot(active = false))

        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
        var cancelRequests = 0
        scope.launch {
            coordinator.cancelRequests.collect {
                cancelRequests += 1
            }
        }
        try {
            val cancelIntent = Intent(app, ProcessingKeepAliveService::class.java).apply {
                action = ProcessingKeepAliveService.ACTION_CANCEL
            }
            val serviceController = Robolectric.buildService(
                ProcessingKeepAliveService::class.java,
                cancelIntent
            ).create().startCommand(0, 0)
            controller = serviceController
            Shadows.shadowOf(Looper.getMainLooper()).idle()

            val service = serviceController.get()
            assertEquals(0, cancelRequests)
            assertFalse(service.isWakeLockHeld)
            assertFalse(service.isWifiLockHeld)
            assertTrue(Shadows.shadowOf(service).isStoppedBySelf)
        } finally {
            scope.cancel()
        }
    }

    @Test
    fun completionNotificationSuppressedWhenAppInForeground() {
        coordinator.setAppInForeground(true)
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "task-fg"
            )
        )
        startService()

        coordinator.emitCompletion(
            ForegroundCompletionSnapshot(
                id = 100L,
                taskId = "task-fg",
                completed = true,
                canceled = false,
                completedItems = 1,
                totalItems = 1,
                failedItems = 0,
                outputDirectory = "Pictures/Upix",
                errorMessage = null,
                outputUri = "content://io.upix.fileprovider/internal_output/fg.png",
                outputUris = listOf("content://io.upix.fileprovider/internal_output/fg.png")
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        val posted = Shadows.shadowOf(notificationManager())
            .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)
        assertNull(posted)
    }

    @Test
    fun completionNotificationForSingleOutputIncludesOpenAndShareActions() {
        val outputFile = File(app.filesDir, "Upix/notif_single_out.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
        }
        try {
            coordinator.setAppInForeground(false)
            coordinator.onProgress(
                ForegroundProgressSnapshot(
                    active = true,
                    runningTaskId = "task-single"
                )
            )
            startService()

            coordinator.emitCompletion(
                ForegroundCompletionSnapshot(
                    id = 200L,
                    taskId = "task-single",
                    completed = true,
                    canceled = false,
                    completedItems = 1,
                    totalItems = 1,
                    failedItems = 0,
                    outputDirectory = "Pictures/Upix",
                    errorMessage = null,
                    outputUri = outputFile.absolutePath,
                    outputUris = listOf(outputFile.absolutePath)
                )
            )
            Shadows.shadowOf(Looper.getMainLooper()).idle()

            val posted = Shadows.shadowOf(notificationManager())
                .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)
            assertNotNull(posted)

            val contentShadowPi = Shadows.shadowOf(posted!!.contentIntent)
            assertTrue(contentShadowPi.isActivity)
            val contentIntent = contentShadowPi.savedIntent
            assertEquals(MainActivity::class.java.name, contentIntent.component?.className)
            assertEquals(ProcessingKeepAliveService.ACTION_OPEN_COMPLETION_OUTPUT, contentIntent.action)
            assertEquals(
                "task-single",
                contentIntent.getStringExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_TASK_ID)
            )
            val contentOutputUri = contentIntent.getStringExtra(
                ProcessingKeepAliveService.EXTRA_NOTIFICATION_OUTPUT_URI
            )
            assertNotNull(contentOutputUri)
            assertTrue(contentOutputUri!!.startsWith("content://${app.packageName}.fileprovider/"))

            val actions = posted.actions
            assertNotNull(actions)
            assertEquals(2, actions.size)

            assertEquals(app.getString(R.string.notification_action_open), actions[0].title.toString())
            val openShadowPi = Shadows.shadowOf(actions[0].actionIntent)
            assertTrue(openShadowPi.isActivity)
            assertEquals(MainActivity::class.java.name, openShadowPi.savedIntent.component?.className)
            assertEquals(
                contentOutputUri,
                openShadowPi.savedIntent.getStringExtra(
                    ProcessingKeepAliveService.EXTRA_NOTIFICATION_OUTPUT_URI
                )
            )

            assertEquals(app.getString(R.string.notification_action_share), actions[1].title.toString())
            val shareShadowPi = Shadows.shadowOf(actions[1].actionIntent)
            assertTrue(shareShadowPi.isActivity)
            val chooserIntent = shareShadowPi.savedIntent
            assertEquals(Intent.ACTION_CHOOSER, chooserIntent.action)
            val innerIntent = IntentCompat.getParcelableExtra(
                chooserIntent,
                Intent.EXTRA_INTENT,
                Intent::class.java
            )
            assertNotNull(innerIntent)
            assertEquals(Intent.ACTION_SEND, innerIntent!!.action)
            assertEquals(
                Uri.parse(contentOutputUri),
                IntentCompat.getParcelableExtra(innerIntent, Intent.EXTRA_STREAM, Uri::class.java)
            )
            assertTrue((innerIntent.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0)
        } finally {
            outputFile.delete()
        }
    }

    @Test
    fun completionNotificationForMultipleOutputsUsesActionSendMultiple() {
        val output1 = File(app.filesDir, "Upix/notif_batch_1.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
        }
        val output2 = File(app.filesDir, "Upix/notif_batch_2.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
        }
        try {
            coordinator.setAppInForeground(false)
            coordinator.onProgress(
                ForegroundProgressSnapshot(
                    active = true,
                    runningTaskId = "task-batch"
                )
            )
            startService()

            coordinator.emitCompletion(
                ForegroundCompletionSnapshot(
                    id = 300L,
                    taskId = "task-batch",
                    completed = true,
                    canceled = false,
                    completedItems = 2,
                    totalItems = 2,
                    failedItems = 0,
                    outputDirectory = "Pictures/Upix",
                    errorMessage = null,
                    outputUri = output1.absolutePath,
                    outputUris = listOf(output1.absolutePath, output2.absolutePath)
                )
            )
            Shadows.shadowOf(Looper.getMainLooper()).idle()

            val posted = Shadows.shadowOf(notificationManager())
                .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)
            assertNotNull(posted)
            assertEquals(2, posted!!.actions.size)

            val chooserIntent = Shadows.shadowOf(posted.actions[1].actionIntent).savedIntent
            assertEquals(Intent.ACTION_CHOOSER, chooserIntent.action)
            val innerIntent = IntentCompat.getParcelableExtra(
                chooserIntent,
                Intent.EXTRA_INTENT,
                Intent::class.java
            )
            assertNotNull(innerIntent)
            assertEquals(Intent.ACTION_SEND_MULTIPLE, innerIntent!!.action)
            val streams = IntentCompat.getParcelableArrayListExtra(
                innerIntent,
                Intent.EXTRA_STREAM,
                Uri::class.java
            )
            assertNotNull(streams)
            assertEquals(2, streams!!.size)
        } finally {
            output1.delete()
            output2.delete()
        }
    }

    @Test
    fun completionNotificationWithMissingOutputFallsBackToHomeAndOmitsShare() {
        val missingPath = File(app.filesDir, "Upix/does_not_exist.png").absolutePath
        coordinator.setAppInForeground(false)
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "task-missing"
            )
        )
        startService()

        coordinator.emitCompletion(
            ForegroundCompletionSnapshot(
                id = 400L,
                taskId = "task-missing",
                completed = true,
                canceled = false,
                completedItems = 1,
                totalItems = 1,
                failedItems = 0,
                outputDirectory = "Pictures/Upix",
                errorMessage = null,
                outputUri = missingPath,
                outputUris = listOf(missingPath)
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        val posted = Shadows.shadowOf(notificationManager())
            .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)
        assertNotNull(posted)
        assertEquals(1, posted!!.actions.size)
        assertEquals(app.getString(R.string.notification_action_open), posted.actions[0].title.toString())

        val openIntent = Shadows.shadowOf(posted.actions[0].actionIntent).savedIntent
        assertEquals(MainActivity::class.java.name, openIntent.component?.className)
        assertEquals(
            "task-missing",
            openIntent.getStringExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_TASK_ID)
        )
        assertNull(openIntent.getStringExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_OUTPUT_URI))
    }

    @Test
    fun failedAndCanceledNotificationsOmitOpenAndShareActions() {
        coordinator.setAppInForeground(false)
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "task-failed"
            )
        )
        startService()

        coordinator.emitCompletion(
            ForegroundCompletionSnapshot(
                id = 500L,
                taskId = "task-failed",
                completed = false,
                canceled = false,
                completedItems = 0,
                totalItems = 2,
                failedItems = 2,
                outputDirectory = "Pictures/Upix",
                errorMessage = "OOM"
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        val failedNotification = Shadows.shadowOf(notificationManager())
            .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)
        assertNotNull(failedNotification)
        assertTrue(failedNotification!!.actions.isNullOrEmpty())

        coordinator.emitCompletion(
            ForegroundCompletionSnapshot(
                id = 501L,
                taskId = "task-canceled",
                completed = false,
                canceled = true,
                completedItems = 1,
                totalItems = 2,
                failedItems = 0,
                outputDirectory = "Pictures/Upix",
                errorMessage = null
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        val canceledNotification = Shadows.shadowOf(notificationManager())
            .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)
        assertNotNull(canceledNotification)
        assertTrue(canceledNotification!!.actions.isNullOrEmpty())
    }

    @Test
    fun partialFailureNotificationUsesPartialTitleAndIncludesOpenAndShareActions() {
        val output1 = File(app.filesDir, "Upix/notif_partial_1.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
        }
        val output2 = File(app.filesDir, "Upix/notif_partial_2.png").apply {
            parentFile?.mkdirs()
            writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
        }
        try {
            coordinator.setAppInForeground(false)
            coordinator.onProgress(
                ForegroundProgressSnapshot(
                    active = true,
                    runningTaskId = "task-partial"
                )
            )
            startService()

            coordinator.emitCompletion(
                ForegroundCompletionSnapshot(
                    id = 550L,
                    taskId = "task-partial",
                    completed = false,
                    partialFailure = true,
                    canceled = false,
                    completedItems = 2,
                    totalItems = 3,
                    failedItems = 1,
                    outputDirectory = "Pictures/Upix",
                    errorMessage = "OOM",
                    outputUri = output1.absolutePath,
                    outputUris = listOf(output1.absolutePath, output2.absolutePath)
                )
            )
            Shadows.shadowOf(Looper.getMainLooper()).idle()

            val posted = Shadows.shadowOf(notificationManager())
                .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)
            assertNotNull(posted)
            val extras = posted!!.extras
            assertEquals(
                app.getString(R.string.notification_partial_title),
                extras.getCharSequence(Notification.EXTRA_TITLE)?.toString()
            )
            assertEquals(
                app.getString(R.string.notification_partial_content, 2, 3, 1),
                extras.getCharSequence(Notification.EXTRA_TEXT)?.toString()
            )

            val contentIntent = Shadows.shadowOf(posted.contentIntent).savedIntent
            assertEquals(ProcessingKeepAliveService.ACTION_OPEN_COMPLETION_OUTPUT, contentIntent.action)
            assertEquals(
                "task-partial",
                contentIntent.getStringExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_TASK_ID)
            )
            assertNotNull(
                contentIntent.getStringExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_OUTPUT_URI)
            )

            val actions = posted.actions
            assertNotNull(actions)
            assertEquals(2, actions.size)
            assertEquals(app.getString(R.string.notification_action_open), actions[0].title.toString())
            assertEquals(app.getString(R.string.notification_action_share), actions[1].title.toString())

            val chooserIntent = Shadows.shadowOf(actions[1].actionIntent).savedIntent
            assertEquals(Intent.ACTION_CHOOSER, chooserIntent.action)
            val innerIntent = IntentCompat.getParcelableExtra(
                chooserIntent,
                Intent.EXTRA_INTENT,
                Intent::class.java
            )
            assertNotNull(innerIntent)
            assertEquals(Intent.ACTION_SEND_MULTIPLE, innerIntent!!.action)
            val streams = IntentCompat.getParcelableArrayListExtra(
                innerIntent,
                Intent.EXTRA_STREAM,
                Uri::class.java
            )
            assertNotNull(streams)
            assertEquals(2, streams!!.size)
        } finally {
            output1.delete()
            output2.delete()
        }
    }

    @Test
    fun notificationDeepLinkOpensViewerAndConsumesIntent() {
        val viewerComponent = ComponentName("com.example.gallery", "com.example.gallery.ViewActivity")
        val shadowPm = Shadows.shadowOf(app.packageManager)
        shadowPm.addActivityIfNotPresent(viewerComponent)
        val filter = IntentFilter(Intent.ACTION_VIEW).apply {
            addCategory(Intent.CATEGORY_DEFAULT)
            addDataType("image/*")
        }
        shadowPm.addIntentFilterForActivity(viewerComponent, filter)

        val outputUri = "content://io.upix.fileprovider/internal_output/result.png"
        val intent = Intent(app, MainActivity::class.java).apply {
            action = ProcessingKeepAliveService.ACTION_OPEN_COMPLETION_OUTPUT
            putExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_TASK_ID, "task-open")
            putExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_OUTPUT_URI, outputUri)
        }

        val openedFirst = handleNotificationCompletionIntent(
            context = app,
            incomingIntent = intent,
            logRepository = app.container.logRepository
        )
        assertTrue(openedFirst)

        val startedIntent = Shadows.shadowOf(app).nextStartedActivity
        assertNotNull(startedIntent)
        assertEquals(Intent.ACTION_VIEW, startedIntent.action)
        assertEquals(Uri.parse(outputUri), startedIntent.data)
        assertTrue((startedIntent.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0)

        // Second invocation with the same intent must be ignored after consumption.
        val openedSecond = handleNotificationCompletionIntent(
            context = app,
            incomingIntent = intent,
            logRepository = app.container.logRepository
        )
        assertFalse(openedSecond)
        assertNull(Shadows.shadowOf(app).nextStartedActivity)
    }

    @Test
    fun notificationDeepLinkFallsBackWhenNoViewerExists() {
        val outputUri = "content://io.upix.fileprovider/internal_output/no_viewer.png"
        val intent = Intent(app, MainActivity::class.java).apply {
            action = ProcessingKeepAliveService.ACTION_OPEN_COMPLETION_OUTPUT
            putExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_TASK_ID, "task-no-viewer")
            putExtra(ProcessingKeepAliveService.EXTRA_NOTIFICATION_OUTPUT_URI, outputUri)
        }

        val opened = handleNotificationCompletionIntent(
            context = app,
            incomingIntent = intent,
            logRepository = app.container.logRepository
        )

        assertFalse(opened)
        assertNull(Shadows.shadowOf(app).nextStartedActivity)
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

    @Test
    fun wakeLockUsesBoundedTimeoutAndRenewsOnActiveProgress() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-wl",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 2,
                currentItemName = "photo_1.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.INFERENCE,
                localInferencePercent = 20,
                overallProgressPercent = 10
            )
        )

        val service = startService()
        val wakeLock = ShadowPowerManager.getLatestWakeLock()
        assertNotNull(wakeLock)
        assertTrue(service.isWakeLockHeld)
        val initialAcquires = service.wakeLockAcquireCount
        assertEquals(1, initialAcquires)

        // Progress and phase changes inside WAKE_LOCK_RENEW_MIN_INTERVAL_MS do not renew the wake lock.
        ShadowSystemClock.advanceBy(Duration.ofSeconds(2))
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-wl",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 2,
                currentItemName = "photo_1.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.INFERENCE,
                localInferencePercent = 60,
                overallProgressPercent = 30
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertEquals(initialAcquires, service.wakeLockAcquireCount)

        ShadowSystemClock.advanceBy(
            Duration.ofMillis(ProcessingKeepAliveService.WAKE_LOCK_RENEW_MIN_INTERVAL_MS - 3_000L)
        )
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-wl",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 2,
                currentItemName = "photo_2.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.PREPARING,
                overallProgressPercent = 50
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertEquals(initialAcquires, service.wakeLockAcquireCount)

        // Advancing past WAKE_LOCK_RENEW_MIN_INTERVAL_MS renews the bounded wake lock on progress change.
        ShadowSystemClock.advanceBy(Duration.ofSeconds(2))
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-wl",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 2,
                currentItemName = "photo_2.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.INFERENCE,
                localInferencePercent = 25,
                overallProgressPercent = 62
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertEquals(initialAcquires + 1, service.wakeLockAcquireCount)

        // Advancing past WAKE_LOCK_RENEW_MIN_INTERVAL_MS again renews on phase/item transition.
        ShadowSystemClock.advanceBy(Duration.ofMillis(ProcessingKeepAliveService.WAKE_LOCK_RENEW_MIN_INTERVAL_MS))
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-wl",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 2,
                currentItemName = "photo_2.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.ENCODING,
                overallProgressPercent = 95
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertEquals(initialAcquires + 2, service.wakeLockAcquireCount)

        // Verify the wake lock has a bounded timeout (expires after WAKE_LOCK_TIMEOUT_MS if not renewed).
        ShadowSystemClock.advanceBy(Duration.ofMillis(ProcessingKeepAliveService.WAKE_LOCK_TIMEOUT_MS + 1_000L))
        Shadows.shadowOf(Looper.getMainLooper()).idle()
        assertFalse(wakeLock!!.isHeld)
        assertFalse(service.isWakeLockHeld)
    }

    @Test
    fun remotePassivePhasesReleaseWifiLockAndActivePhasesReacquire() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-phases",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 2,
                currentItemName = "photo_1.jpg",
                remoteMode = true,
                remotePhase = RemoteItemPhase.UPLOADING
            )
        )

        val service = startService()
        assertTrue(service.isWakeLockHeld)
        assertTrue(service.isWifiLockHeld)

        // Passive PC inference wait releases Wi-Fi lock while keeping partial wake lock held.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-phases",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 2,
                currentItemName = "photo_1.jpg",
                remoteMode = true,
                remotePhase = RemoteItemPhase.INFERENCE,
                remoteInferencePercent = 40
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertFalse(service.isWifiLockHeld)

        // Passive PC encoding wait keeps Wi-Fi lock released.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-phases",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 2,
                currentItemName = "photo_1.jpg",
                remoteMode = true,
                remotePhase = RemoteItemPhase.ENCODING
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertFalse(service.isWifiLockHeld)

        // Inter-item handoff (remotePhase = null) re-acquires Wi-Fi lock.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-phases",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 2,
                currentItemName = "photo_2.jpg",
                remoteMode = true,
                remotePhase = null
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
        assertTrue(service.isWifiLockHeld)

        // Transition back to INFERENCE releases, then UPLOADING re-acquires.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-phases",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 2,
                currentItemName = "photo_2.jpg",
                remoteMode = true,
                remotePhase = RemoteItemPhase.INFERENCE,
                remoteInferencePercent = 10
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()
        assertFalse(service.isWifiLockHeld)

        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-phases",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 2,
                currentItemName = "photo_2.jpg",
                remoteMode = true,
                remotePhase = RemoteItemPhase.UPLOADING
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()
        assertTrue(service.isWifiLockHeld)
    }

    @Test
    fun wifiLockExpiresAfterBoundedTimeoutAndRenewsOnActiveRemoteUpdates() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-timeout",
                modelName = "realesrgan-x4plus",
                completedItems = 0,
                totalItems = 2,
                currentItemName = "photo_1.jpg",
                remoteMode = true,
                remotePhase = RemoteItemPhase.UPLOADING
            )
        )

        val service = startService()
        assertTrue(service.isWifiLockHeld)

        // Halfway through the timeout, Wi-Fi lock is still held.
        val halfTimeout = ProcessingKeepAliveService.WIFI_LOCK_TIMEOUT_MS / 2L
        Shadows.shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(halfTimeout))
        assertTrue(service.isWifiLockHeld)

        // Active non-passive remote update renews the timeout window.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-timeout",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 2,
                currentItemName = "photo_2.jpg",
                remoteMode = true,
                remotePhase = RemoteItemPhase.UPLOADING
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        // Past the original deadline (halfTimeout + halfTimeout + 1s), still held thanks to renewal.
        Shadows.shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(halfTimeout + 1_000L))
        assertTrue(service.isWifiLockHeld)

        // Advancing past the renewed WIFI_LOCK_TIMEOUT_MS releases the Wi-Fi lock.
        Shadows.shadowOf(Looper.getMainLooper()).idleFor(Duration.ofMillis(halfTimeout))
        assertFalse(service.isWifiLockHeld)

        // Subsequent active remote update re-acquires the Wi-Fi lock.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "remote-timeout",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 2,
                currentItemName = "photo_3.jpg",
                remoteMode = true,
                remotePhase = RemoteItemPhase.UPLOADING
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()
        assertTrue(service.isWifiLockHeld)
    }

    @Test
    fun coolingDownReleasesWakeLockShowsCoolingNotificationAndReacquiresOnResume() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-cool",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 3,
                currentItemName = "photo_1.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.INFERENCE,
                localInferencePercent = 80,
                overallProgressPercent = 60
            )
        )

        val service = startService()
        assertTrue(service.isWakeLockHeld)

        // Enter COOLING_DOWN: release PARTIAL_WAKE_LOCK while keeping foreground notification updated.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-cool",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 3,
                currentItemName = "photo_1.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.COOLING_DOWN,
                overallProgressPercent = 33
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertFalse(service.isWakeLockHeld)
        val coolingNotif = latestProgressNotification()
        assertNotNull(coolingNotif)
        val coolingText = coolingNotif!!.extras.getCharSequence(Notification.EXTRA_TEXT)?.toString().orEmpty()
        val expectedCooling = RuntimeEnvironment.getApplication()
            .getString(R.string.processing_local_phase_cooling_down)
        assertTrue("Expected '$expectedCooling' in '$coolingText'", coolingText.contains(expectedCooling))

        // Resume active processing: wake lock is re-acquired.
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-cool",
                modelName = "realesrgan-x4plus",
                completedItems = 1,
                totalItems = 3,
                currentItemName = "photo_2.jpg",
                remoteMode = false,
                localPhase = LocalItemPhase.PREPARING,
                overallProgressPercent = 33
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(service.isWakeLockHeld)
    }

    @Test
    fun cancelingSnapshotUpdatesNotificationImmediatelyWithStoppingCopyIndeterminateProgressAndNoCancelAction() {
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-cancel-notif",
                modelName = "Real-ESRGANv3-anime",
                completedItems = 1,
                totalItems = 4,
                currentItemName = "IMG_2048.png",
                remoteMode = false,
                localPhase = LocalItemPhase.INFERENCE,
                localInferencePercent = 42,
                localEtaSeconds = 10,
                overallProgressPercent = 35
            )
        )

        val service = startService()
        val runningNotif = latestProgressNotification()
        assertNotNull(runningNotif)
        assertFalse(runningNotif!!.extras.getBoolean(Notification.EXTRA_PROGRESS_INDETERMINATE))
        assertEquals(1, runningNotif.actions?.size ?: 0)

        // Transition to isCanceling=true within the 1s throttle window: must update immediately.
        ShadowSystemClock.advanceBy(Duration.ofMillis(100))
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                isCanceling = true,
                runningTaskId = "local-cancel-notif",
                modelName = "Real-ESRGANv3-anime",
                completedItems = 1,
                totalItems = 4,
                currentItemName = "IMG_2048.png",
                remoteMode = false,
                localPhase = null,
                overallProgressPercent = null
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertFalse(Shadows.shadowOf(service).isStoppedBySelf)
        assertTrue(service.isWakeLockHeld)
        val stoppingNotif = latestProgressNotification()
        assertNotNull(stoppingNotif)
        assertEquals(
            app.getString(R.string.notification_stopping_title, "Real-ESRGANv3-anime"),
            stoppingNotif!!.extras.getCharSequence(Notification.EXTRA_TITLE)?.toString()
        )
        val stoppingText = stoppingNotif.extras.getCharSequence(Notification.EXTRA_TEXT)?.toString().orEmpty()
        assertTrue(
            "Expected stopping status in '$stoppingText'",
            stoppingText.contains(app.getString(R.string.notification_stopping_status))
        )
        assertTrue(stoppingNotif.extras.getBoolean(Notification.EXTRA_PROGRESS_INDETERMINATE))
        assertTrue("Cancel action must be omitted while stopping", stoppingNotif.actions.isNullOrEmpty())

        // Teardown completes: active=false stops service and emits Batch canceled notification.
        coordinator.onProgress(ForegroundProgressSnapshot(active = false))
        coordinator.emitCompletion(
            ForegroundCompletionSnapshot(
                id = 900L,
                taskId = "local-cancel-notif",
                completed = false,
                canceled = true,
                completedItems = 1,
                totalItems = 4,
                failedItems = 0,
                outputDirectory = "Pictures/Upix",
                errorMessage = null
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(Shadows.shadowOf(service).isStoppedBySelf)
        val completionNotif = Shadows.shadowOf(notificationManager())
            .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)
        assertNotNull(completionNotif)
        assertEquals(
            app.getString(R.string.notification_canceled_title),
            completionNotif!!.extras.getCharSequence(Notification.EXTRA_TITLE)?.toString()
        )
    }

    @Test
    fun backgroundThermalPauseStopsServiceAndPostsLocalizedThermalPausedNotification() {
        coordinator.setAppInForeground(false)
        coordinator.onProgress(
            ForegroundProgressSnapshot(
                active = true,
                runningTaskId = "local-thermal-notif",
                modelName = "Real-ESRGANv3-anime",
                completedItems = 4,
                totalItems = 12,
                remoteMode = false
            )
        )
        val service = startService()

        coordinator.onProgress(ForegroundProgressSnapshot(active = false))
        coordinator.emitCompletion(
            ForegroundCompletionSnapshot(
                id = 901L,
                taskId = "local-thermal-notif",
                completed = false,
                canceled = false,
                pausedThermal = true,
                completedItems = 4,
                totalItems = 12,
                failedItems = 0,
                outputDirectory = "Pictures/Upix",
                errorMessage = null
            )
        )
        Shadows.shadowOf(Looper.getMainLooper()).idle()

        assertTrue(Shadows.shadowOf(service).isStoppedBySelf)
        val notification = Shadows.shadowOf(notificationManager())
            .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_COMPLETION)
        assertNotNull(notification)
        assertEquals(
            app.getString(R.string.notification_paused_thermal_title),
            notification!!.extras.getCharSequence(Notification.EXTRA_TITLE)?.toString()
        )
        assertEquals(
            app.getString(R.string.notification_paused_thermal_content, 4, 12),
            notification.extras.getCharSequence(Notification.EXTRA_TEXT)?.toString()
        )
        assertTrue(notification.actions.isNullOrEmpty())
    }

    private fun latestProgressNotification(): Notification? {
        return Shadows.shadowOf(notificationManager())
            .getNotification(ProcessingKeepAliveService.NOTIFICATION_ID_PROGRESS)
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
