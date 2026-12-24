package io.upix.ui.input

import android.net.Uri
import androidx.compose.runtime.mutableStateOf
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.repository.AppSettingsRepository
import io.upix.data.repository.BatchOutputDirectory
import io.upix.data.repository.BatchOutputRepository
import io.upix.data.repository.BatchOutputStore
import io.upix.data.repository.DeviceRepository
import io.upix.data.repository.ImageProcessingSession
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.InputSourceResolver
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.PersistedQueueItem
import io.upix.data.repository.PersistedQueueItemStatus
import io.upix.data.repository.ProcessingCheckpoint
import io.upix.data.repository.ProcessingCheckpointDelta
import io.upix.data.repository.ProcessingCheckpointStore
import io.upix.data.repository.ProcessingQueueSnapshot
import io.upix.data.repository.ProcessingQueueStore
import io.upix.data.repository.ResolvedImageInput
import io.upix.network.CoordinatorClient
import io.upix.util.StringProvider
import io.upix.viewmodel.MainDispatcherRule
import io.upix.viewmodel.MainUiState
import io.upix.viewmodel.MainViewModel
import io.upix.viewmodel.ProcessingViewModel
import java.io.File
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class InputSelectionControllerTest {
    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    private val modelA = ModelInfo(
        name = "realesrgan-x2plus",
        scaleFactor = 2,
        totalSize = 1024L,
        paramPath = "/models/realesrgan-x2plus.param",
        binPath = "/models/realesrgan-x2plus.bin"
    )

    private val modelB = ModelInfo(
        name = "realesrgan-x4plus",
        scaleFactor = 4,
        totalSize = 2048L,
        paramPath = "/models/realesrgan-x4plus.param",
        binPath = "/models/realesrgan-x4plus.bin"
    )

    @Test
    fun nullToModelTransitionBackfillsSelectedSourcesAndSkipsInitialObservation() =
        runTest(mainDispatcherRule.testDispatcher) {
            val processingViewModel = makeProcessingViewModel()
            val controller = makeController(processingViewModel = processingViewModel, scope = this)

            // Initial observation with no model does nothing.
            controller.mainUiState = MainUiState(
                selectedModel = null,
                selectedInputSources = listOf("content://images/1.jpg", "content://images/bad.jpg"),
                corruptedInputSources = setOf("content://images/bad.jpg")
            )
            controller.onSelectedModelNameChanged()
            advanceUntilIdle()
            assertTrue(processingViewModel.uiState.value.queueItems.isEmpty())

            // Null -> modelA backfills the non-corrupted source with modelA.
            controller.mainUiState = controller.mainUiState.copy(selectedModel = modelA)
            controller.onSelectedModelNameChanged()
            advanceUntilIdle()

            val items = processingViewModel.uiState.value.queueItems
            assertEquals(1, items.size)
            assertEquals("content://images/1.jpg", items.single().source)
            assertEquals(modelA.name, items.single().modelName)
            assertEquals(PersistedQueueItemStatus.PENDING, items.single().status)
        }

    @Test
    fun modelAToModelBSwitchImmediatelySyncsPendingItemsOnly() =
        runTest(mainDispatcherRule.testDispatcher) {
            val queueStore = FakeQueueStore(
                ProcessingQueueSnapshot(
                    items = listOf(
                        PersistedQueueItem(
                            id = "completed-1",
                            source = "content://images/completed.jpg",
                            modelName = modelA.name,
                            distributedMode = false,
                            createdAtEpochMs = 1L,
                            status = PersistedQueueItemStatus.COMPLETED
                        ),
                        PersistedQueueItem(
                            id = "failed-1",
                            source = "content://images/failed.jpg",
                            modelName = modelA.name,
                            distributedMode = false,
                            createdAtEpochMs = 2L,
                            status = PersistedQueueItemStatus.FAILED,
                            lastErrorMessage = "err"
                        ),
                        PersistedQueueItem(
                            id = "pending-1",
                            source = "content://images/pending1.jpg",
                            modelName = modelA.name,
                            distributedMode = false,
                            createdAtEpochMs = 3L,
                            status = PersistedQueueItemStatus.PENDING
                        ),
                        PersistedQueueItem(
                            id = "pending-2",
                            source = "content://images/pending2.jpg",
                            modelName = modelA.name,
                            distributedMode = false,
                            createdAtEpochMs = 4L,
                            status = PersistedQueueItemStatus.PENDING
                        )
                    )
                )
            )
            val processingViewModel = makeProcessingViewModel(queueStore = queueStore)
            advanceUntilIdle()

            val controller = makeController(processingViewModel = processingViewModel, scope = this)

            // First observation with modelA aligns lastSeenModelName without mutating queue.
            controller.mainUiState = MainUiState(selectedModel = modelA)
            controller.onSelectedModelNameChanged()

            // Switching modelA -> modelB immediately updates all PENDING items only.
            controller.mainUiState = controller.mainUiState.copy(selectedModel = modelB)
            controller.onSelectedModelNameChanged()
            advanceUntilIdle()

            val itemsById = processingViewModel.uiState.value.queueItems.associateBy { it.id }
            assertEquals(modelA.name, itemsById.getValue("completed-1").modelName)
            assertEquals(modelA.name, itemsById.getValue("failed-1").modelName)
            assertEquals(modelB.name, itemsById.getValue("pending-1").modelName)
            assertEquals(modelB.name, itemsById.getValue("pending-2").modelName)

            // Transitioning to null must not clear pending items' modelName.
            controller.mainUiState = controller.mainUiState.copy(selectedModel = null)
            controller.onSelectedModelNameChanged()
            advanceUntilIdle()

            val afterNullById = processingViewModel.uiState.value.queueItems.associateBy { it.id }
            assertEquals(modelB.name, afterNullById.getValue("pending-1").modelName)
            assertEquals(modelB.name, afterNullById.getValue("pending-2").modelName)
        }

    private fun makeController(
        processingViewModel: ProcessingViewModel,
        scope: kotlinx.coroutines.CoroutineScope
    ): InputSelectionController {
        val appContext = RuntimeEnvironment.getApplication()
        val logRepository = LogRepository()
        val modelProvider = FakeModelProvider(modelA, modelB)
        val mainViewModel = MainViewModel(
            modelRepository = modelProvider,
            deviceRepository = DeviceRepository(logRepository),
            logRepository = logRepository,
            stringProvider = StringProvider { _, _ -> "" },
            batchOutputRepository = BatchOutputRepository(appContext),
            coordinatorClient = CoordinatorClient(appContext, logRepository),
            nativeImageProcessingRepository = FakeImageProcessingStore(),
            appSettingsRepository = AppSettingsRepository(appContext),
            modelsDirectory = { File("/models") },
            ioDispatcher = mainDispatcherRule.testDispatcher
        )
        return InputSelectionController(
            context = appContext,
            logRepository = logRepository,
            mainViewModel = mainViewModel,
            processingViewModel = processingViewModel,
            pendingQueueStartBatchId = mutableStateOf(null),
            scope = scope
        )
    }

    private fun makeProcessingViewModel(
        queueStore: ProcessingQueueStore = FakeQueueStore()
    ): ProcessingViewModel = ProcessingViewModel(
        logRepository = LogRepository(),
        modelRepository = FakeModelProvider(modelA, modelB),
        inputSourceRepository = FakeInputSourceResolver(),
        batchOutputRepository = FakeBatchOutputStore(),
        checkpointRepository = FakeCheckpointStore(),
        queueRepository = queueStore,
        nativeImageProcessingRepository = FakeImageProcessingStore(),
        ioDispatcher = mainDispatcherRule.testDispatcher,
        defaultDispatcher = mainDispatcherRule.testDispatcher,
        stringProvider = StringProvider { _, _ -> "" },
        probeSrMarker = { null }
    )

    private class FakeModelProvider(
        private vararg val modelInfos: ModelInfo
    ) : ModelProvider {
        private val _models = MutableStateFlow(modelInfos.toList())
        override val models: StateFlow<List<ModelInfo>> = _models.asStateFlow()
        override fun getModelByName(name: String): ModelInfo? = modelInfos.firstOrNull { it.name == name }
        override fun modelDirectoryPath(): String = "/models"
        override suspend fun refreshModels() = Unit
        override suspend fun importModels(inputUris: List<Uri>): ModelImportResult = ModelImportResult()
        override suspend fun deleteModel(modelInfo: ModelInfo) = Unit
    }

    private class FakeInputSourceResolver : InputSourceResolver {
        override fun resolveImageInputs(source: String, nested: Boolean): List<ResolvedImageInput> = emptyList()

        override fun enumerateImageInputs(source: String, nested: Boolean): List<ResolvedImageInput> = emptyList()
    }

    private class FakeBatchOutputStore : BatchOutputStore {
        override fun prepareOutputDirectory(
            source: String,
            modelName: String,
            preferredTreeUri: String?,
            overwriteOriginal: Boolean,
            backupOriginal: Boolean,
            processNestedFolders: Boolean,
            resumeOutputDirectory: String?,
            resumeOutputDirectoryUri: String?,
            resumeOverwriteOriginal: Boolean?,
            resumeBackupOriginal: Boolean?
        ): BatchOutputDirectory = BatchOutputDirectory(
            batchId = "batch",
            displayPath = "/tmp/out",
            outputDirectoryUri = null,
            internalDirectory = File("/tmp/out")
        )

        override fun outputFileFor(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): File =
            File("/tmp/out/${input.displayName}.png")

        override fun isOutputReady(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): Boolean = false
        override fun firstReadyOutputUri(
            outputDirectory: BatchOutputDirectory,
            inputs: List<ResolvedImageInput>
        ): String? = null

        override fun hasBackup(input: ResolvedImageInput): Boolean = false
        override fun restoreBackup(input: ResolvedImageInput): Result<Unit> = Result.success(Unit)
        override fun commitOutput(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput,
            outputFile: File
        ): Result<String> = Result.success(outputFile.absolutePath)

        override fun discardOutputFile(outputFile: File) = Unit
    }

    private class FakeCheckpointStore : ProcessingCheckpointStore {
        private val state = MutableStateFlow<ProcessingCheckpoint?>(null)
        override val checkpoint: StateFlow<ProcessingCheckpoint?> = state.asStateFlow()
        override suspend fun persistCheckpoint(checkpoint: ProcessingCheckpoint) {
            state.value = checkpoint
        }

        override suspend fun appendCheckpointDelta(delta: ProcessingCheckpointDelta) = Unit

        override suspend fun loadCheckpoint(): ProcessingCheckpoint? = state.value
        override suspend fun clearCheckpoint() {
            state.value = null
        }
    }

    private class FakeQueueStore(
        initialSnapshot: ProcessingQueueSnapshot = ProcessingQueueSnapshot()
    ) : ProcessingQueueStore {
        private val state = MutableStateFlow(initialSnapshot)
        override val queue: StateFlow<ProcessingQueueSnapshot> = state.asStateFlow()
        override suspend fun persistQueue(snapshot: ProcessingQueueSnapshot) {
            state.value = snapshot
        }

        override fun loadQueue(): ProcessingQueueSnapshot = state.value
    }

    private class FakeImageProcessingStore : ImageProcessingStore {
        override fun openSession(
            modelName: String,
            modelBasePath: String,
            preferGpu: Boolean
        ): ImageProcessingSession? = null
    }
}
