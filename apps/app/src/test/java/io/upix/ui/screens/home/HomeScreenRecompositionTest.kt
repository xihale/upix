package io.upix.ui.screens.home

import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.remember
import androidx.compose.ui.test.assertIsDisplayed
import androidx.compose.ui.test.assertIsNotEnabled
import androidx.compose.ui.test.hasClickAction
import androidx.compose.ui.test.hasText
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithContentDescription
import androidx.compose.ui.test.onNodeWithText
import io.upix.R
import io.upix.data.model.ConnectionState
import io.upix.data.model.LocalItemPhase
import io.upix.data.model.ProcessingStatus
import io.upix.data.model.ProcessingTask
import io.upix.data.repository.PersistedQueueItemStatus
import io.upix.ui.navigation.toHomeLowFrequencySummary
import io.upix.ui.screens.HomeCallbacks
import io.upix.ui.screens.HomeRecompositionCounters
import io.upix.ui.screens.HomeScreen
import io.upix.ui.screens.LocalHomeRecompositionCounters
import io.upix.ui.theme.UpixTheme
import io.upix.viewmodel.MainUiState
import io.upix.viewmodel.ModelsUiState
import io.upix.viewmodel.ProcessingQueueItemSummary
import io.upix.viewmodel.ProcessingUiState
import io.upix.viewmodel.RemoteModelDownloadState
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.toList
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.runTest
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
class HomeScreenRecompositionTest {

    @get:Rule
    val composeRule = createComposeRule()

    private val appContext get() = RuntimeEnvironment.getApplication()

    private fun stableNoopCallbacks() = HomeCallbacks(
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
        onRetryQueuedBatch = {},
        onRetryQueuedBatchFailedOnly = {},
        onOpenQueuedBatchOutput = {},
        onRemoveQueuedBatch = {},
        onClearBatchQueue = {},
        onCancelProcessing = {},
        onResumeProcessing = {},
        onRetryFailedItems = {},
        onResumePendingItem = {},
        onRetryFailedItem = {},
        onDiscardCheckpoint = {}
    )

    private fun runningTask(
        completedItems: Int,
        progress: Float,
        currentItemName: String,
        localItemProgress: Float
    ) = ProcessingTask(
        id = "task-1",
        imagePath = "content://inputs/img1.png",
        modelName = "Real-ESRGANv3-anime-x4",
        distributedMode = false,
        currentItemName = currentItemName,
        completedItems = completedItems,
        pendingItems = 10 - completedItems,
        totalItems = 10,
        localPhase = LocalItemPhase.INFERENCE,
        localItemProgress = localItemProgress,
        progress = progress,
        status = ProcessingStatus.RUNNING
    )

    @Test
    fun processingTaskProgressTicksRecomposeOnlyStageProgressOverlay() {
        val counters = HomeRecompositionCounters()
        val taskFlow = MutableStateFlow<ProcessingTask?>(
            runningTask(
                completedItems = 1,
                progress = 0.1f,
                currentItemName = "IMG_0001.png",
                localItemProgress = 0.25f
            )
        )
        val processingSummary = ProcessingUiState(isProcessing = true)

        composeRule.setContent {
            val callbacks = remember { stableNoopCallbacks() }
            CompositionLocalProvider(LocalHomeRecompositionCounters provides counters) {
                UpixTheme(darkTheme = true) {
                    HomeScreen(
                        state = MainUiState(),
                        processingUiState = processingSummary,
                        connectionState = ConnectionState.DISCONNECTED,
                        connectedEndpoint = null,
                        remoteFallbackMessage = null,
                        callbacks = callbacks,
                        taskFlow = taskFlow
                    )
                }
            }
        }

        composeRule.waitForIdle()
        composeRule.onNodeWithText("IMG_0001.png").assertIsDisplayed()

        val initialHome = counters.homeScreen
        val initialTopBar = counters.topAppBar
        val initialImageStage = counters.imageStage
        val initialOverlay = counters.stageProgressOverlay
        val initialParamCard = counters.parameterCard
        val initialDock = counters.bottomActionDock

        // Emit repeated 4 Hz-like ProcessingTask progress ticks.
        val ticks = listOf(
            runningTask(2, 0.2f, "IMG_0002.png", 0.40f),
            runningTask(3, 0.3f, "IMG_0003.png", 0.55f),
            runningTask(4, 0.4f, "IMG_0004.png", 0.70f),
            runningTask(5, 0.5f, "IMG_0005.png", 0.85f)
        )
        ticks.forEach { tick ->
            composeRule.runOnUiThread { taskFlow.value = tick }
            composeRule.waitForIdle()
        }

        composeRule.onNodeWithText("IMG_0005.png").assertIsDisplayed()

        assertTrue(
            "Expected StageProgressOverlay to recompose on progress ticks (initial=$initialOverlay, after=${counters.stageProgressOverlay})",
            counters.stageProgressOverlay >= initialOverlay + ticks.size
        )
        assertEquals("HomeScreen should not recompose on task ticks", initialHome, counters.homeScreen)
        assertEquals("UpixTopAppBar should not recompose on task ticks", initialTopBar, counters.topAppBar)
        assertEquals("ImageStage should not recompose on task ticks", initialImageStage, counters.imageStage)
        assertEquals("ParameterCard should not recompose on task ticks", initialParamCard, counters.parameterCard)
        assertEquals("BottomActionDock should not recompose on task ticks", initialDock, counters.bottomActionDock)
    }

    @Test
    fun backgroundModelDownloadTicksCauseZeroHomeScreenRecompositionsWhileSheetClosed() {
        val counters = HomeRecompositionCounters()
        val remoteUiStateFlow = MutableStateFlow(ModelsUiState())

        composeRule.setContent {
            val callbacks = remember { stableNoopCallbacks() }
            CompositionLocalProvider(LocalHomeRecompositionCounters provides counters) {
                UpixTheme(darkTheme = true) {
                    HomeScreen(
                        state = MainUiState(),
                        processingUiState = ProcessingUiState(),
                        connectionState = ConnectionState.DISCONNECTED,
                        connectedEndpoint = null,
                        remoteFallbackMessage = null,
                        callbacks = callbacks,
                        remoteUiStateFlow = remoteUiStateFlow
                    )
                }
            }
        }

        composeRule.waitForIdle()

        val initialHome = counters.homeScreen
        val initialTopBar = counters.topAppBar
        val initialImageStage = counters.imageStage
        val initialParamCard = counters.parameterCard
        val initialDock = counters.bottomActionDock

        // Emit repeated 10 Hz-like background download progress updates while RemoteModelsSheet is closed.
        for (step in 1..10) {
            composeRule.runOnUiThread {
                remoteUiStateFlow.value = ModelsUiState(
                    downloads = mapOf(
                        "Real-ESRGANv3-anime-x4" to RemoteModelDownloadState(
                            downloadedBytes = step * 1024L * 100L,
                            totalBytes = 10L * 1024L * 100L
                        )
                    )
                )
            }
            composeRule.waitForIdle()
        }

        assertEquals("HomeScreen should not recompose while RemoteModelsSheet is closed", initialHome, counters.homeScreen)
        assertEquals("UpixTopAppBar should not recompose while RemoteModelsSheet is closed", initialTopBar, counters.topAppBar)
        assertEquals("ImageStage should not recompose while RemoteModelsSheet is closed", initialImageStage, counters.imageStage)
        assertEquals("ParameterCard should not recompose while RemoteModelsSheet is closed", initialParamCard, counters.parameterCard)
        assertEquals("BottomActionDock should not recompose while RemoteModelsSheet is closed", initialDock, counters.bottomActionDock)
    }

    @Test
    fun queueBottomSheetContentCollectsLiveTaskFlowUpdates() {
        val taskFlow = MutableStateFlow<ProcessingTask?>(
            runningTask(
                completedItems = 1,
                progress = 0.25f,
                currentItemName = "IMG_0001.png",
                localItemProgress = 0.25f
            )
        )
        val processingSummary = ProcessingUiState(
            isProcessing = true,
            isQueueRunning = true,
            queueItems = listOf(
                ProcessingQueueItemSummary(
                    id = "q-1",
                    source = "content://inputs/img1.png",
                    modelName = "Real-ESRGANv3-anime-x4",
                    distributedMode = false,
                    createdAtEpochMs = 1_700_000_000_000L,
                    status = PersistedQueueItemStatus.RUNNING
                )
            )
        )

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                QueueBottomSheetContent(
                    processingUiState = processingSummary,
                    taskFlow = taskFlow,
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

        composeRule.waitForIdle()
        composeRule.onNodeWithText(
            appContext.getString(R.string.processing_local_phase_inference, 25)
        ).assertIsDisplayed()

        composeRule.runOnUiThread {
            taskFlow.value = runningTask(
                completedItems = 1,
                progress = 0.75f,
                currentItemName = "IMG_0001.png",
                localItemProgress = 0.75f
            )
        }
        composeRule.waitForIdle()

        composeRule.onNodeWithText(
            appContext.getString(R.string.processing_local_phase_inference, 75)
        ).assertIsDisplayed()
    }

    @OptIn(ExperimentalCoroutinesApi::class)
    @Test
    fun homeLowFrequencySummaryIgnoresTaskOnlyUpdates() = runTest {
        val source = MutableStateFlow(ProcessingUiState(isProcessing = true))
        val emissions = mutableListOf<ProcessingUiState>()
        val job = launch(UnconfinedTestDispatcher(testScheduler)) {
            source.toHomeLowFrequencySummary().toList(emissions)
        }

        source.value = source.value.copy(
            task = runningTask(1, 0.1f, "a.png", 0.1f)
        )
        source.value = source.value.copy(
            task = runningTask(2, 0.2f, "b.png", 0.2f)
        )
        assertEquals(1, emissions.size)

        source.value = source.value.copy(isProcessing = false)
        assertEquals(2, emissions.size)
        assertEquals(false, emissions.last().isProcessing)
        assertEquals(null, emissions.last().task)

        job.cancel()
    }

    @OptIn(ExperimentalCoroutinesApi::class)
    @Test
    fun homeLowFrequencySummaryPropagatesCancelingTransition() = runTest {
        val source = MutableStateFlow(
            ProcessingUiState(
                isProcessing = true,
                task = runningTask(1, 0.25f, "a.png", 0.5f)
            )
        )
        val emissions = mutableListOf<ProcessingUiState>()
        val job = launch(UnconfinedTestDispatcher(testScheduler)) {
            source.toHomeLowFrequencySummary().toList(emissions)
        }

        assertEquals(1, emissions.size)
        assertEquals(false, emissions.last().isCanceling)

        source.value = source.value.copy(
            task = runningTask(1, 0.25f, "a.png", 0.5f).copy(
                status = ProcessingStatus.CANCELING,
                progress = null,
                localPhase = null
            )
        )
        assertEquals(2, emissions.size)
        assertEquals(true, emissions.last().isCanceling)
        assertEquals(null, emissions.last().task)

        job.cancel()
    }

    @Test
    fun homeScreenAndQueueSheetDisableCancelControlsWhileCanceling() {
        val cancelingTask = ProcessingTask(
            id = "task-canceling",
            imagePath = "content://inputs/IMG_2048.png",
            modelName = "Real-ESRGANv3-anime-x4",
            distributedMode = false,
            currentItemName = "IMG_2048.png",
            completedItems = 1,
            pendingItems = 3,
            totalItems = 4,
            progress = null,
            status = ProcessingStatus.CANCELING
        )
        val taskFlow = MutableStateFlow<ProcessingTask?>(cancelingTask)
        val processingSummary = ProcessingUiState(
            isProcessing = true,
            isCanceling = true,
            queueItems = listOf(
                ProcessingQueueItemSummary(
                    id = "q-canceling",
                    source = "content://inputs/IMG_2048.png",
                    modelName = "Real-ESRGANv3-anime-x4",
                    distributedMode = false,
                    createdAtEpochMs = 1_700_000_000_000L,
                    status = PersistedQueueItemStatus.RUNNING
                )
            )
        )

        composeRule.setContent {
            val callbacks = remember { stableNoopCallbacks() }
            UpixTheme(darkTheme = true) {
                HomeScreen(
                    state = MainUiState(),
                    processingUiState = processingSummary,
                    connectionState = ConnectionState.DISCONNECTED,
                    connectedEndpoint = null,
                    remoteFallbackMessage = null,
                    callbacks = callbacks,
                    taskFlow = taskFlow
                )
            }
        }

        composeRule.waitForIdle()
        val stoppingLabel = appContext.getString(R.string.home_stopping_processing)
        val cancelingLabel = appContext.getString(R.string.progress_status_canceling)
        composeRule.onNode(hasText(stoppingLabel) and hasClickAction())
            .assertIsDisplayed()
            .assertIsNotEnabled()
        composeRule.onNode(hasText(cancelingLabel) and hasClickAction())
            .assertIsDisplayed()
            .assertIsNotEnabled()
    }

    @Test
    fun queueBottomSheetDisablesRunningCancelActionWhileCanceling() {
        val cancelingTask = ProcessingTask(
            id = "task-queue-canceling",
            imagePath = "content://inputs/IMG_2048.png",
            modelName = "Real-ESRGANv3-anime-x4",
            distributedMode = false,
            currentItemName = "IMG_2048.png",
            completedItems = 1,
            pendingItems = 3,
            totalItems = 4,
            progress = null,
            status = ProcessingStatus.CANCELING
        )
        val taskFlow = MutableStateFlow<ProcessingTask?>(cancelingTask)
        val processingSummary = ProcessingUiState(
            isProcessing = true,
            isCanceling = true,
            isQueueRunning = true,
            queueItems = listOf(
                ProcessingQueueItemSummary(
                    id = "q-1",
                    source = "content://inputs/IMG_2048.png",
                    modelName = "Real-ESRGANv3-anime-x4",
                    distributedMode = false,
                    createdAtEpochMs = 1_700_000_000_000L,
                    status = PersistedQueueItemStatus.RUNNING
                )
            )
        )

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                QueueBottomSheetContent(
                    processingUiState = processingSummary,
                    taskFlow = taskFlow,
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

        composeRule.waitForIdle()
        val cancelingLabel = appContext.getString(R.string.progress_status_canceling)
        composeRule.onNodeWithText(cancelingLabel).assertIsDisplayed()
        composeRule.onNodeWithContentDescription(cancelingLabel)
            .assertIsDisplayed()
            .assertIsNotEnabled()
    }
}
