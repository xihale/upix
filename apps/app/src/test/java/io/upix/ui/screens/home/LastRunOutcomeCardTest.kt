package io.upix.ui.screens.home

import androidx.compose.ui.test.assertIsDisplayed
import androidx.compose.ui.test.assertTextEquals
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import androidx.compose.ui.test.performScrollTo
import io.upix.R
import io.upix.data.model.ConnectionState
import io.upix.data.model.ProcessingStatus
import io.upix.data.repository.ProcessingFailureDetail
import io.upix.ui.screens.HomeCallbacks
import io.upix.ui.screens.HomeScreen
import io.upix.ui.theme.UpixTheme
import io.upix.viewmodel.LastRunOutcome
import io.upix.viewmodel.MainUiState
import io.upix.viewmodel.ProcessingUiState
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
class LastRunOutcomeCardTest {

    @get:Rule
    val composeRule = createComposeRule()

    private val appContext get() = RuntimeEnvironment.getApplication()

    private fun noopHomeCallbacks(
        onRetryQueuedBatch: (String) -> Unit = {},
        onRetryQueuedBatchFailedOnly: (String) -> Unit = {}
    ) = HomeCallbacks(
        onClearRemoteFallbackMessage = {},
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
        onStartProcessing = {},
        onStartBatchQueue = {},
        onPauseBatchQueue = {},
        onRetryQueuedBatch = onRetryQueuedBatch,
        onRetryQueuedBatchFailedOnly = onRetryQueuedBatchFailedOnly,
        onOpenQueuedBatchOutput = {},
        onRemoveQueuedBatch = {},
        onClearBatchQueue = {},
        onCancelProcessing = {},
        onResumeProcessing = {},
        onRetryFailedItems = {},
        onResumePendingItem = {},
        onRetryFailedItem = {},
        onDiscardCheckpoint = {},
        onSelectOutputSizeMode = {},
        onChangeOutputDimensions = { _, _ -> }
    )

    @Test
    fun partialFailureCardDisplaysOutputsExpandableFailureDetailsAndActions() {
        var previewIndex = -1
        var shareCount = 0
        var openOutputCount = 0
        var retryCount = 0
        var dismissCount = 0

        val outcome = LastRunOutcome(
            taskId = "task-partial-1",
            batchId = "batch-1",
            status = ProcessingStatus.PARTIAL_FAILURE,
            modelName = "RealESRGAN_x4plus",
            completedItems = 8,
            totalItems = 10,
            failedItems = 2,
            outputUri = "content://outputs/1.png",
            outputUris = listOf("content://outputs/1.png", "content://outputs/2.png"),
            lastErrorMessage = "Out of memory",
            failureDetails = listOf(
                ProcessingFailureDetail(
                    uri = "content://inputs/9.dng",
                    displayName = "IMG_4829_RAW.dng",
                    errorMessage = "Out of memory (8K tile)"
                ),
                ProcessingFailureDetail(
                    uri = "content://inputs/10.dng",
                    displayName = "IMG_4830_RAW.dng",
                    errorMessage = "Decode failed"
                )
            )
        )

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                LastRunOutcomeCard(
                    outcome = outcome,
                    isRetryFailedOnly = true,
                    onPreview = { previewIndex = it },
                    onShare = { shareCount += 1 },
                    onOpenOutput = { openOutputCount += 1 },
                    onRetry = { retryCount += 1 },
                    onDismiss = { dismissCount += 1 }
                )
            }
        }

        composeRule.onNodeWithTag("home_outcome_partial_failure_card").assertIsDisplayed()
        composeRule.onNodeWithText(appContext.getString(R.string.common_status_partial_failure))
            .assertIsDisplayed()
        composeRule.onNodeWithTag("home_outcome_gallery_strip").assertIsDisplayed()

        // Failure details are initially collapsed.
        composeRule.onNodeWithTag("home_outcome_failure_details_list").assertDoesNotExist()
        composeRule.onNodeWithTag("home_outcome_failure_details_toggle").performClick()
        composeRule.waitForIdle()

        // Expanded details show per-item failure reasons while keeping output actions visible.
        composeRule.onNodeWithTag("home_outcome_failure_details_list").assertIsDisplayed()
        composeRule.onNodeWithText("IMG_4829_RAW.dng").assertIsDisplayed()
        composeRule.onNodeWithText("Decode failed").assertIsDisplayed()
        composeRule.onNodeWithText(appContext.getString(R.string.home_outcome_share_all))
            .assertIsDisplayed()

        // Collapse again.
        composeRule.onNodeWithTag("home_outcome_failure_details_toggle").performClick()
        composeRule.waitForIdle()
        composeRule.onNodeWithTag("home_outcome_failure_details_list").assertDoesNotExist()

        // Verify all action callbacks.
        composeRule.onNodeWithTag("home_outcome_retry_button")
            .assertTextEquals(appContext.getString(R.string.queue_retry_failed_only))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.home_outcome_share_all))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.hero_thumbnail_preview))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.queue_open_output))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.common_dismiss))
            .performClick()

        assertEquals(1, retryCount)
        assertEquals(1, shareCount)
        assertEquals(0, previewIndex)
        assertEquals(1, openOutputCount)
        assertEquals(1, dismissCount)
    }

    @Test
    fun failedOutcomeCardUsesRetryLabelMatchingRetryScope() {
        val totalFailure = LastRunOutcome(
            taskId = "task-failed-1",
            batchId = "batch-failed",
            status = ProcessingStatus.FAILED,
            modelName = "RealESRGAN_x4plus",
            completedItems = 0,
            totalItems = 3,
            failedItems = 3,
            outputUri = null,
            lastErrorMessage = "Model load failed"
        )

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                LastRunOutcomeCard(
                    outcome = totalFailure,
                    isRetryFailedOnly = false,
                    onPreview = {},
                    onShare = {},
                    onOpenOutput = {},
                    onRetry = {},
                    onDismiss = {}
                )
            }
        }

        composeRule.onNodeWithTag("home_outcome_failed_card").assertIsDisplayed()
        composeRule.onNodeWithTag("home_outcome_gallery_strip").assertDoesNotExist()
        composeRule.onNodeWithTag("home_outcome_retry_button")
            .assertTextEquals(appContext.getString(R.string.common_retry))
    }

    @Test
    fun homeScreenWiresRetryLabelAndActionToHasPartialFailures() {
        var retriedFullBatchId: String? = null
        var retriedFailedOnlyBatchId: String? = null

        val partialOutcome = LastRunOutcome(
            taskId = "task-partial-home",
            batchId = "batch-partial",
            status = ProcessingStatus.PARTIAL_FAILURE,
            modelName = "RealESRGAN_x4plus",
            completedItems = 2,
            totalItems = 3,
            failedItems = 1,
            outputUri = "content://outputs/1.png",
            outputUris = listOf("content://outputs/1.png", "content://outputs/2.png"),
            lastErrorMessage = "OOM"
        )

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                HomeScreen(
                    state = MainUiState(),
                    processingUiState = ProcessingUiState(
                        canRetryFailedOnly = true,
                        lastRunOutcome = partialOutcome
                    ),
                    connectionState = ConnectionState.DISCONNECTED,
                    connectedEndpoint = null,
                    remoteFallbackMessage = null,
                    callbacks = noopHomeCallbacks(
                        onRetryQueuedBatch = { retriedFullBatchId = it },
                        onRetryQueuedBatchFailedOnly = { retriedFailedOnlyBatchId = it }
                    )
                )
            }
        }

        composeRule.onNodeWithTag("home_outcome_partial_failure_card")
            .performScrollTo()
            .assertIsDisplayed()
        composeRule.onNodeWithTag("home_outcome_retry_button")
            .performScrollTo()
            .assertTextEquals(appContext.getString(R.string.queue_retry_failed_only))
            .performClick()

        assertEquals("batch-partial", retriedFailedOnlyBatchId)
        assertTrue(retriedFullBatchId == null)
    }

    @Test
    fun homeScreenUsesFullBatchRetryLabelAndActionOnTotalFailure() {
        var retriedFullBatchId: String? = null
        var retriedFailedOnlyBatchId: String? = null

        val totalFailureOutcome = LastRunOutcome(
            taskId = "task-fail-home",
            batchId = "batch-fail",
            status = ProcessingStatus.FAILED,
            modelName = "RealESRGAN_x4plus",
            completedItems = 0,
            totalItems = 2,
            failedItems = 2,
            outputUri = null,
            lastErrorMessage = "OOM"
        )

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                HomeScreen(
                    state = MainUiState(),
                    processingUiState = ProcessingUiState(
                        canRetryFailedOnly = true,
                        lastRunOutcome = totalFailureOutcome
                    ),
                    connectionState = ConnectionState.DISCONNECTED,
                    connectedEndpoint = null,
                    remoteFallbackMessage = null,
                    callbacks = noopHomeCallbacks(
                        onRetryQueuedBatch = { retriedFullBatchId = it },
                        onRetryQueuedBatchFailedOnly = { retriedFailedOnlyBatchId = it }
                    )
                )
            }
        }

        composeRule.onNodeWithTag("home_outcome_failed_card")
            .performScrollTo()
            .assertIsDisplayed()
        composeRule.onNodeWithTag("home_outcome_retry_button")
            .performScrollTo()
            .assertTextEquals(appContext.getString(R.string.common_retry))
            .performClick()

        assertEquals("batch-fail", retriedFullBatchId)
        assertTrue(retriedFailedOnlyBatchId == null)
    }

    @Test
    fun completedOutcomeCardDisplaysGalleryStripAndActionCallbacks() {
        val previewIndices = mutableListOf<Int>()
        var shareCount = 0
        var openOutputCount = 0
        var dismissCount = 0

        val outcome = LastRunOutcome(
            taskId = "task-completed-1",
            batchId = "batch-completed",
            status = ProcessingStatus.COMPLETED,
            modelName = "RealESRGAN_x4plus",
            completedItems = 2,
            totalItems = 2,
            failedItems = 0,
            outputUri = "content://outputs/1.png",
            outputUris = listOf("content://outputs/1.png", "content://outputs/2.png"),
            lastErrorMessage = null
        )

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                LastRunOutcomeCard(
                    outcome = outcome,
                    onPreview = { previewIndices += it },
                    onShare = { shareCount += 1 },
                    onOpenOutput = { openOutputCount += 1 },
                    onRetry = {},
                    onDismiss = { dismissCount += 1 }
                )
            }
        }

        composeRule.onNodeWithTag("home_outcome_completed_card").assertIsDisplayed()
        composeRule.onNodeWithText(appContext.getString(R.string.common_status_completed))
            .assertIsDisplayed()
        composeRule.onNodeWithTag("home_outcome_gallery_strip").assertIsDisplayed()

        composeRule.onNodeWithText("2/2").performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.home_outcome_share_all))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.hero_thumbnail_preview))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.queue_open_output))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.common_dismiss))
            .performClick()

        assertEquals(listOf(1, 0), previewIndices)
        assertEquals(1, shareCount)
        assertEquals(1, openOutputCount)
        assertEquals(1, dismissCount)
    }

    @Test
    fun pausedThermalOutcomeCardDisplaysSummaryAndActionCallbacks() {
        var resumeCount = 0
        var dismissCount = 0

        val outcome = LastRunOutcome(
            taskId = "task-paused-thermal-1",
            batchId = "batch-paused",
            status = ProcessingStatus.PAUSED_THERMAL,
            modelName = "Real-ESRGANv3-anime",
            completedItems = 4,
            totalItems = 12,
            pendingItems = 8,
            failedItems = 0,
            outputUri = null,
            lastErrorMessage = null
        )

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                LastRunOutcomeCard(
                    outcome = outcome,
                    onPreview = {},
                    onShare = {},
                    onOpenOutput = {},
                    onRetry = {},
                    onResume = { resumeCount += 1 },
                    onDismiss = { dismissCount += 1 }
                )
            }
        }

        composeRule.onNodeWithTag("home_outcome_paused_thermal_card").assertIsDisplayed()
        composeRule.onNodeWithText(appContext.getString(R.string.home_outcome_paused_thermal_title))
            .assertIsDisplayed()
        composeRule.onNodeWithText(appContext.getString(R.string.home_outcome_paused_thermal_body))
            .assertIsDisplayed()

        composeRule.onNodeWithText(appContext.getString(R.string.checkpoint_resume))
            .performClick()
        composeRule.onNodeWithText(appContext.getString(R.string.common_dismiss))
            .performClick()

        assertEquals(1, resumeCount)
        assertEquals(1, dismissCount)
    }
}
