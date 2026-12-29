package io.upix.ui.screens.home

import android.graphics.Bitmap
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.test.assertIsDisplayed
import androidx.compose.ui.test.assertIsEnabled
import androidx.compose.ui.test.assertIsNotEnabled
import androidx.compose.ui.test.hasClickAction
import androidx.compose.ui.test.hasText
import androidx.compose.ui.test.junit4.StateRestorationTester
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onAllNodesWithText
import androidx.compose.ui.test.onNodeWithContentDescription
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import androidx.compose.ui.test.performScrollTo
import androidx.compose.ui.test.performTextReplacement
import io.upix.R
import io.upix.data.model.ConnectionState
import io.upix.data.model.LogEntry
import io.upix.data.model.LogLevel
import io.upix.data.model.ModelInfo
import io.upix.data.model.ModelLibraryEntry
import io.upix.data.model.ProcessingStatus
import io.upix.data.model.RemoteEndpoint
import io.upix.data.repository.MAX_OUTPUT_DIM
import io.upix.data.repository.OutputSizeMode
import io.upix.data.repository.OutputSizingSettings
import io.upix.data.repository.PersistedQueueItemStatus
import io.upix.data.repository.QualityEnhancementSettings
import io.upix.ui.screens.HomeCallbacks
import io.upix.ui.screens.HomeScreen
import io.upix.ui.screens.LogsScreen
import io.upix.ui.screens.ModelsScreen
import io.upix.ui.theme.UpixTheme
import io.upix.viewmodel.LastRunOutcome
import io.upix.viewmodel.MainUiState
import io.upix.viewmodel.ModelsUiState
import io.upix.viewmodel.ProcessingCheckpointItemSummary
import io.upix.viewmodel.ProcessingCheckpointSummary
import io.upix.viewmodel.ProcessingQueueItemSummary
import io.upix.viewmodel.ProcessingUiState
import java.io.File
import java.time.Instant
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(qualifiers = "w411dp-h891dp-xhdpi")
class HomeScreenSnackbarAndStateTest {

    @get:Rule
    val composeRule = createComposeRule()

    private val appContext get() = RuntimeEnvironment.getApplication()

    private fun noopHomeCallbacks(
        onClearRemoteFallbackMessage: () -> Unit = {},
        onStartProcessing: (() -> Unit) -> Unit = {},
        onStartBatchQueue: () -> Unit = {},
        onCancelProcessing: () -> Unit = {},
        onResumeProcessing: () -> Unit = {},
        onDismissLastRunOutcome: () -> Unit = {},
        onSelectOutputSizeMode: (OutputSizeMode) -> Unit = {},
        onChangeOutputDimensions: (Int, Int) -> Unit = { _, _ -> }
    ) = HomeCallbacks(
        onClearRemoteFallbackMessage = onClearRemoteFallbackMessage,
        onSelectModel = {},
        onSelectScale = {},
        onSelectImages = {},
        onSelectImageFolder = {},
        onClearInputSources = {},
        onRemoveInputSource = {},
        onSelectOutputFolder = {},
        onToggleOverwriteOriginal = {},
        onToggleBackupOriginal = {},
        onToggleProcessNestedFolders = {},
        onSelectOutputFormat = {},
        onRefreshRemoteModels = {},
        onDownloadRemoteModel = {},
        onDismissDownloadError = {},
        onStartProcessing = onStartProcessing,
        onStartBatchQueue = onStartBatchQueue,
        onPauseBatchQueue = {},
        onRetryQueuedBatch = {},
        onRetryQueuedBatchFailedOnly = {},
        onOpenQueuedBatchOutput = {},
        onRemoveQueuedBatch = {},
        onClearBatchQueue = {},
        onCancelProcessing = onCancelProcessing,
        onResumeProcessing = onResumeProcessing,
        onRetryFailedItems = {},
        onResumePendingItem = {},
        onRetryFailedItem = {},
        onDiscardCheckpoint = {},
        onDismissLastRunOutcome = onDismissLastRunOutcome,
        onSelectOutputSizeMode = onSelectOutputSizeMode,
        onChangeOutputDimensions = onChangeOutputDimensions
    )

    @Test
    fun offlineAutoReconnectTransitionsEmitZeroSnackbarsOnHome() {
        var connectionState by mutableStateOf(ConnectionState.DISCONNECTED)

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                HomeScreen(
                    state = MainUiState(),
                    processingUiState = ProcessingUiState(),
                    connectionState = connectionState,
                    connectedEndpoint = null,
                    remoteFallbackMessage = null,
                    callbacks = noopHomeCallbacks()
                )
            }
        }

        // Simulate background auto-reconnect: DISCONNECTED -> CONNECTING -> DISCONNECTED.
        composeRule.runOnUiThread { connectionState = ConnectionState.CONNECTING }
        composeRule.waitForIdle()
        composeRule.onNodeWithText(appContext.getString(R.string.home_snackbar_connecting))
            .assertDoesNotExist()

        composeRule.runOnUiThread { connectionState = ConnectionState.DISCONNECTED }
        composeRule.waitForIdle()
        composeRule.onNodeWithText(appContext.getString(R.string.home_snackbar_pc_unreachable_local))
            .assertDoesNotExist()
        composeRule.onNodeWithText(appContext.getString(R.string.config_mode_local))
            .assertIsDisplayed()
    }

    @Test
    fun midRunDisconnectSuppressesConnectionSnackbarAndShowsRemoteFallbackOnce() {
        var connectionState by mutableStateOf(ConnectionState.CONNECTED)
        var processingUiState by mutableStateOf(ProcessingUiState(isProcessing = true))
        var remoteFallbackMessage by mutableStateOf<String?>(null)
        val fallbackText = "PC processing failed: connection lost"

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                HomeScreen(
                    state = MainUiState(),
                    processingUiState = processingUiState,
                    connectionState = connectionState,
                    connectedEndpoint = RemoteEndpoint("192.168.1.42", 9527, "ABCDEF"),
                    remoteFallbackMessage = remoteFallbackMessage,
                    callbacks = noopHomeCallbacks(
                        onClearRemoteFallbackMessage = { remoteFallbackMessage = null }
                    )
                )
            }
        }

        // Mid-run PC disconnect flips connectionState while isProcessing = true,
        // and ProcessingRunEngine emits remoteFallbackMessage.
        composeRule.runOnUiThread {
            connectionState = ConnectionState.DISCONNECTED
            remoteFallbackMessage = fallbackText
        }
        composeRule.waitForIdle()

        composeRule.onNodeWithText(fallbackText).assertIsDisplayed()
        composeRule.onNodeWithText(appContext.getString(R.string.processing_remote_fallback))
            .assertDoesNotExist()
        composeRule.onNodeWithText(appContext.getString(R.string.home_snackbar_pc_unreachable_local))
            .assertDoesNotExist()
        assertEquals(null, remoteFallbackMessage)
    }

    @Test
    fun parameterCardAdvancedExpandedSurvivesStateRestoration() {
        val restorationTester = StateRestorationTester(composeRule)

        restorationTester.setContent {
            UpixTheme(darkTheme = true) {
                ParameterCard(
                    selectedModel = null,
                    selectModelLabel = "Select model",
                    outputDirectoryLabel = "Pictures/Upix",
                    overwriteOriginal = false,
                    backupOriginal = true,
                    processNestedFolders = false,
                    onPickModel = {},
                    onSelectOutputFolder = {},
                    onToggleOverwriteOriginal = {},
                    onToggleBackupOriginal = {},
                    onToggleProcessNestedFolders = {}
                )
            }
        }

        composeRule.onNodeWithTag("param_advanced_row").performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.common_overwrite_original))
            .assertIsDisplayed()

        restorationTester.emulateSavedInstanceStateRestore()

        composeRule.onNodeWithText(appContext.getString(R.string.common_overwrite_original))
            .assertIsDisplayed()
    }

    @Test
    fun checkpointSectionExpandedDetailsAndDiscardDialogSurviveStateRestoration() {
        val restorationTester = StateRestorationTester(composeRule)
        val processingUiState = ProcessingUiState(
            checkpointSummary = ProcessingCheckpointSummary(
                taskId = "task-1",
                source = "content://inputs/img1.png",
                modelName = "Real-ESRGANv3-anime-x4",
                distributedMode = false,
                outputDirectory = "Pictures/Upix",
                outputDirectoryUri = null,
                updatedAtEpochMs = 1_700_000_000_000L,
                totalItems = 2,
                completedItems = 0,
                pendingItems = 1,
                failedItems = 1,
                deferredItems = 0,
                statusLabel = "Resumable",
                lastErrorMessage = null,
                pendingItemDetails = listOf(
                    ProcessingCheckpointItemSummary(
                        uri = "content://inputs/img1.png",
                        displayName = "IMG_4021.png",
                        attempts = 1,
                        isFailed = true,
                        lastErrorMessage = "timeout"
                    )
                )
            )
        )

        restorationTester.setContent {
            UpixTheme(darkTheme = true) {
                CheckpointSection(
                    processingUiState = processingUiState,
                    onResumeProcessing = {},
                    onRetryFailedItems = {},
                    onResumePendingItem = {},
                    onRetryFailedItem = {},
                    onDiscardCheckpoint = {}
                )
            }
        }

        composeRule.onNodeWithContentDescription(appContext.getString(R.string.common_details))
            .performClick()
        composeRule.onNodeWithText("IMG_4021.png").assertIsDisplayed()

        composeRule.onNodeWithContentDescription(appContext.getString(R.string.checkpoint_discard))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.checkpoint_discard_confirm_title))
            .assertIsDisplayed()

        restorationTester.emulateSavedInstanceStateRestore()

        composeRule.onNodeWithText("IMG_4021.png").assertIsDisplayed()
        composeRule.onNodeWithText(appContext.getString(R.string.checkpoint_discard_confirm_title))
            .assertIsDisplayed()
    }

    @Test
    fun queueSheetClearConfirmDialogSurvivesStateRestoration() {
        val restorationTester = StateRestorationTester(composeRule)
        val processingUiState = ProcessingUiState(
            queueItems = listOf(
                ProcessingQueueItemSummary(
                    id = "q-1",
                    source = "content://inputs/img1.png",
                    modelName = "Real-ESRGANv3-anime-x4",
                    distributedMode = false,
                    createdAtEpochMs = 1_700_000_000_000L,
                    status = PersistedQueueItemStatus.PENDING
                )
            )
        )

        restorationTester.setContent {
            UpixTheme(darkTheme = true) {
                QueueBottomSheetContent(
                    processingUiState = processingUiState,
                    onStartBatchQueue = {},
                    onPauseBatchQueue = {},
                    onCancelProcessing = {},
                    onRetryQueuedBatch = {},
                    onRetryQueuedBatchFailedOnly = {},
                    onPreviewQueuedBatchOutput = { _, _ -> },
                    onOpenQueuedBatchOutput = {},
                    onRemoveQueuedBatch = {},
                    onClearBatchQueue = {},
                    onDismiss = {}
                )
            }
        }

        composeRule.onNodeWithContentDescription(appContext.getString(R.string.queue_clear))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.queue_clear_confirm_title))
            .assertIsDisplayed()

        restorationTester.emulateSavedInstanceStateRestore()

        composeRule.onNodeWithText(appContext.getString(R.string.queue_clear_confirm_title))
            .assertIsDisplayed()
    }

    @Test
    fun modelsScreenDeleteConfirmDialogSurvivesStateRestoration() {
        val restorationTester = StateRestorationTester(composeRule)
        val modelInfo = ModelInfo(
            name = "Real-ESRGANv3-anime-x4",
            scaleFactor = 4,
            totalSize = 1_024L,
            paramPath = "/tmp/model.param",
            binPath = "/tmp/model.bin"
        )
        val library = listOf(
            ModelLibraryEntry(
                name = modelInfo.name,
                scaleFactor = 4,
                totalSize = 1_024L,
                onPhone = true,
                onPc = false,
                localModel = modelInfo
            )
        )

        restorationTester.setContent {
            UpixTheme(darkTheme = true) {
                ModelsScreen(
                    library = library,
                    phoneModelNames = setOf(modelInfo.name),
                    pcConnected = false,
                    onRefreshModels = {},
                    onImportModels = {},
                    onDeleteModel = {},
                    modelDirectoryPath = "/data/models",
                    uploadingToPc = emptySet(),
                    downloadingFromPc = emptySet(),
                    onUploadToPc = {},
                    onDownloadFromPc = {},
                    remoteUiState = ModelsUiState(),
                    onRefreshRemoteModels = {},
                    onDownloadRemoteModel = {},
                    onDismissDownloadError = {},
                    onCancelDownload = {}
                )
            }
        }

        composeRule.onNodeWithContentDescription(appContext.getString(R.string.models_delete))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.models_delete_confirm_title))
            .assertIsDisplayed()

        restorationTester.emulateSavedInstanceStateRestore()

        composeRule.onNodeWithText(appContext.getString(R.string.models_delete_confirm_title))
            .assertIsDisplayed()
        assertEquals(
            1,
            composeRule.onAllNodesWithText(
                appContext.getString(R.string.models_delete_confirm_body, modelInfo.name)
            ).fetchSemanticsNodes().size
        )
    }

    @Test
    fun logsScreenClearConfirmDialogSurvivesStateRestoration() {
        val restorationTester = StateRestorationTester(composeRule)
        val logs = listOf(
            LogEntry(
                id = 1L,
                timestamp = Instant.ofEpochMilli(1_700_000_000_000L),
                level = LogLevel.INFO,
                tag = "Upix",
                message = "Ready"
            )
        )

        restorationTester.setContent {
            UpixTheme(darkTheme = true) {
                LogsScreen(
                    logs = logs,
                    onClearLogs = {}
                )
            }
        }

        composeRule.onNodeWithContentDescription(appContext.getString(R.string.logs_clear))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.logs_clear_confirm_title))
            .assertIsDisplayed()

        restorationTester.emulateSavedInstanceStateRestore()

        composeRule.onNodeWithText(appContext.getString(R.string.logs_clear_confirm_title))
            .assertIsDisplayed()
    }

    @Test
    fun invalidCustomOutputDimensionDisablesStartKeepsStopEnabledAndRecovers() {
        val modelInfo = ModelInfo(
            name = "Real-ESRGANv3-anime-x4",
            scaleFactor = 4,
            totalSize = 1_024L,
            paramPath = "/tmp/model.param",
            binPath = "/tmp/model.bin"
        )
        var mainUiState by mutableStateOf(
            MainUiState(
                models = listOf(modelInfo),
                selectedModel = modelInfo,
                selectedImagePath = "content://inputs/img1.png",
                selectedInputSources = listOf("content://inputs/img1.png"),
                outputSizingSettings = OutputSizingSettings(mode = OutputSizeMode.CUSTOM_PX)
            )
        )
        var processingUiState by mutableStateOf(ProcessingUiState())
        var startCount = 0
        var cancelCount = 0
        val dimensionUpdates = mutableListOf<Pair<Int, Int>>()

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                HomeScreen(
                    state = mainUiState,
                    processingUiState = processingUiState,
                    connectionState = ConnectionState.DISCONNECTED,
                    connectedEndpoint = null,
                    remoteFallbackMessage = null,
                    callbacks = noopHomeCallbacks(
                        onStartProcessing = { startCount++ },
                        onCancelProcessing = { cancelCount++ },
                        onSelectOutputSizeMode = { mode ->
                            mainUiState = mainUiState.copy(
                                outputSizingSettings = mainUiState.outputSizingSettings.copy(mode = mode)
                            )
                        },
                        onChangeOutputDimensions = { width, height ->
                            dimensionUpdates.add(width to height)
                            mainUiState = mainUiState.copy(
                                outputSizingSettings = mainUiState.outputSizingSettings.copy(
                                    mode = OutputSizeMode.CUSTOM_PX,
                                    outputWidth = width.coerceIn(0, MAX_OUTPUT_DIM),
                                    outputHeight = height.coerceIn(0, MAX_OUTPUT_DIM)
                                )
                            )
                        }
                    )
                )
            }
        }

        val startLabel = appContext.getString(R.string.home_start_upscaling)
        val stopLabel = appContext.getString(R.string.home_stop_processing)
        val scaleModeLabel = appContext.getString(R.string.config_output_size_mode_scale)

        composeRule.onNode(hasText(startLabel) and hasClickAction()).assertIsEnabled()

        // Paste / enter oversized 5-digit value into empty width field: Start must be disabled
        // and invalid value must not be persisted.
        composeRule.onNodeWithTag("param_output_width_field")
            .performScrollTo()
            .performTextReplacement("20000")
        composeRule.waitForIdle()

        composeRule.onNodeWithTag("param_output_size_error").assertIsDisplayed()
        composeRule.onNode(hasText(startLabel) and hasClickAction()).assertIsNotEnabled()
        assertTrue(dimensionUpdates.none { (w, _) -> w > MAX_OUTPUT_DIM })
        assertEquals(0, startCount)

        // While processing, Stop must remain clickable even with invalid draft sizing.
        composeRule.runOnUiThread {
            processingUiState = ProcessingUiState(isProcessing = true)
        }
        composeRule.waitForIdle()

        composeRule.onNode(hasText(stopLabel) and hasClickAction())
            .assertIsEnabled()
            .performClick()
        assertEquals(1, cancelCount)

        // Return to idle and recover with valid width 4096.
        composeRule.runOnUiThread {
            processingUiState = ProcessingUiState(isProcessing = false)
        }
        composeRule.waitForIdle()
        composeRule.onNode(hasText(startLabel) and hasClickAction()).assertIsNotEnabled()

        composeRule.onNodeWithTag("param_output_width_field")
            .performScrollTo()
            .performTextReplacement("4096")
        composeRule.waitForIdle()

        composeRule.onNodeWithTag("param_output_size_error").assertDoesNotExist()
        composeRule.onNode(hasText(startLabel) and hasClickAction()).assertIsEnabled()

        // Enter invalid 20000 again, then recover by switching to Scale mode.
        composeRule.onNodeWithTag("param_output_width_field")
            .performScrollTo()
            .performTextReplacement("20000")
        composeRule.waitForIdle()
        composeRule.onNode(hasText(startLabel) and hasClickAction()).assertIsNotEnabled()

        composeRule.onNodeWithText(scaleModeLabel)
            .performScrollTo()
            .performClick()
        composeRule.waitForIdle()

        composeRule.onNode(hasText(startLabel) and hasClickAction()).assertIsEnabled()
    }

    @Test
    fun doubleUpscaleOverflowOnLargeInputDisablesStart() {
        val largePng = writeSolidPng(
            file = File(appContext.cacheDir, "large_preview_test.png"),
            width = 2048,
            height = 2048
        )
        try {
            val modelInfo = ModelInfo(
                name = "Real-ESRGANv3-anime-x4",
                scaleFactor = 4,
                totalSize = 1_024L,
                paramPath = "/tmp/model.param",
                binPath = "/tmp/model.bin"
            )
            var mainUiState by mutableStateOf(
                MainUiState(
                    models = listOf(modelInfo),
                    selectedModel = modelInfo,
                    selectedImagePath = largePng.absolutePath,
                    selectedInputSources = listOf(largePng.absolutePath),
                    outputSizingSettings = OutputSizingSettings(mode = OutputSizeMode.SCALE),
                    qualityEnhancementSettings = QualityEnhancementSettings(doubleUpscale = true)
                )
            )

            composeRule.setContent {
                UpixTheme(darkTheme = true) {
                    HomeScreen(
                        state = mainUiState,
                        processingUiState = ProcessingUiState(),
                        connectionState = ConnectionState.DISCONNECTED,
                        connectedEndpoint = null,
                        remoteFallbackMessage = null,
                        callbacks = noopHomeCallbacks()
                    )
                }
            }

            val startLabel = appContext.getString(R.string.home_start_upscaling)
            composeRule.waitUntil(timeoutMillis = 5_000L) {
                composeRule.onAllNodesWithText(
                    appContext.getString(R.string.config_output_size_limit_error, MAX_OUTPUT_DIM)
                ).fetchSemanticsNodes().isNotEmpty()
            }
            composeRule.onNode(hasText(startLabel) and hasClickAction()).assertIsNotEnabled()

            // Turning off doubleUpscale resolves to 8192x8192 (valid) and re-enables Start.
            composeRule.runOnUiThread {
                mainUiState = mainUiState.copy(
                    qualityEnhancementSettings = QualityEnhancementSettings(doubleUpscale = false)
                )
            }
            composeRule.waitForIdle()
            composeRule.onNode(hasText(startLabel) and hasClickAction()).assertIsEnabled()
        } finally {
            largePng.delete()
        }
    }

    @Test
    fun thermalPausedOutcomeCardAndCheckpointDisplayCopyAndWireResumeAndDismiss() {
        var manualResumeClicks = 0
        var queueStartClicks = 0
        var dismissClicks = 0
        var processingUiState by mutableStateOf(
            ProcessingUiState(
                lastRunOutcome = LastRunOutcome(
                    taskId = "thermal-task-1",
                    batchId = null,
                    status = ProcessingStatus.PAUSED_THERMAL,
                    modelName = "Real-ESRGANv3-anime",
                    completedItems = 4,
                    totalItems = 12,
                    failedItems = 0,
                    pendingItems = 8,
                    outputUri = null,
                    lastErrorMessage = null
                ),
                checkpointSummary = ProcessingCheckpointSummary(
                    taskId = "thermal-task-1",
                    source = "content://inputs/folder",
                    modelName = "Real-ESRGANv3-anime",
                    distributedMode = false,
                    outputDirectory = "Pictures/Upix",
                    outputDirectoryUri = null,
                    updatedAtEpochMs = 1_700_000_000_000L,
                    totalItems = 12,
                    completedItems = 4,
                    pendingItems = 8,
                    failedItems = 0,
                    deferredItems = 8,
                    statusLabel = appContext.getString(R.string.checkpoint_status_paused_thermal),
                    lastErrorMessage = null,
                    pausedThermal = true
                )
            )
        )

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                HomeScreen(
                    state = MainUiState(),
                    processingUiState = processingUiState,
                    connectionState = ConnectionState.DISCONNECTED,
                    connectedEndpoint = null,
                    remoteFallbackMessage = null,
                    callbacks = noopHomeCallbacks(
                        onStartBatchQueue = { queueStartClicks += 1 },
                        onResumeProcessing = { manualResumeClicks += 1 },
                        onDismissLastRunOutcome = { dismissClicks += 1 }
                    )
                )
            }
        }

        composeRule.onNodeWithTag("home_outcome_paused_thermal_card").assertIsDisplayed()
        composeRule.onNodeWithText(appContext.getString(R.string.home_outcome_paused_thermal_title))
            .assertIsDisplayed()
        composeRule.onNodeWithText(
            appContext.resources.getQuantityString(
                R.plurals.home_outcome_paused_thermal_summary,
                8,
                4,
                12,
                8,
                "Real-ESRGANv3-anime"
            )
        ).assertIsDisplayed()
        composeRule.onNodeWithText(appContext.getString(R.string.home_outcome_paused_thermal_body))
            .assertIsDisplayed()
        composeRule.onNodeWithText(
            appContext.getString(
                R.string.checkpoint_summary,
                appContext.getString(R.string.checkpoint_status_paused_thermal),
                8,
                0
            )
        ).performScrollTo().assertIsDisplayed()

        // Tapping Resume on a manual thermal-paused outcome resumes the checkpoint.
        composeRule.onNode(
            hasText(appContext.getString(R.string.checkpoint_resume)) and hasClickAction()
        ).performScrollTo().performClick()
        assertEquals(1, manualResumeClicks)
        assertEquals(0, queueStartClicks)

        // Tapping Dismiss invokes onDismissLastRunOutcome.
        composeRule.onNode(
            hasText(appContext.getString(R.string.common_dismiss)) and hasClickAction()
        ).performScrollTo().performClick()
        assertEquals(1, dismissClicks)

        // When the thermal-paused outcome belongs to a queued batch, Resume starts the batch queue.
        composeRule.runOnUiThread {
            processingUiState = processingUiState.copy(
                lastRunOutcome = processingUiState.lastRunOutcome?.copy(batchId = "batch-1"),
                queueItems = listOf(
                    ProcessingQueueItemSummary(
                        id = "batch-1",
                        source = "content://inputs/folder",
                        modelName = "Real-ESRGANv3-anime",
                        distributedMode = false,
                        createdAtEpochMs = 1_700_000_000_000L,
                        status = PersistedQueueItemStatus.PENDING
                    )
                )
            )
        }
        composeRule.waitForIdle()
        composeRule.onNode(
            hasText(appContext.getString(R.string.checkpoint_resume)) and hasClickAction()
        ).performScrollTo().performClick()
        assertEquals(1, queueStartClicks)
        assertEquals(1, manualResumeClicks)
    }

    private fun writeSolidPng(file: File, width: Int, height: Int): File {
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ALPHA_8)
        try {
            file.outputStream().use { out ->
                bitmap.compress(Bitmap.CompressFormat.PNG, 100, out)
            }
        } finally {
            bitmap.recycle()
        }
        return file
    }
}
