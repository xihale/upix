package io.upix.viewmodel

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.repository.BatchOutputDirectory
import io.upix.data.repository.BatchOutputStore
import io.upix.data.repository.FolderInputInfo
import io.upix.data.repository.ImageProcessingSession
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.InputSourceRepository
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.ProcessingCheckpoint
import io.upix.data.repository.ProcessingCheckpointDelta
import io.upix.data.repository.ProcessingCheckpointStore
import io.upix.data.repository.ProcessingPendingItem
import io.upix.data.repository.ProcessingQueueSnapshot
import io.upix.data.repository.ProcessingQueueStore
import io.upix.data.repository.ProbeSrMarkerTest
import io.upix.data.repository.ResolvedImageInput
import io.upix.data.repository.probeSrMarker
import io.upix.util.StringProvider
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.shadows.ShadowContentResolver

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class ProcessingRunPlannerCacheTest {

    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun folderBatchSharesSingleSafWalkAcrossBadgeQueueAndPlannerWithZeroOpensWhenSkipDisabled() =
        runTest(mainDispatcherRule.testDispatcher) {
            val context = RuntimeEnvironment.getApplication()
            val authority = "io.upix.test.planner.shared.noskip"
            val treeQueryCalls = AtomicInteger(0)
            val sizeQueryCalls = AtomicInteger(0)
            val openFileCalls = AtomicInteger(0)

            val file1 = tempFolder.newFile("img1.jpg").apply {
                writeBytes(ProbeSrMarkerTest.buildSyntheticImage(1024))
            }
            val file2 = tempFolder.newFile("img2.png").apply {
                writeBytes(ProbeSrMarkerTest.buildSyntheticImage(2048))
            }

            val provider = object : ContentProvider() {
                override fun onCreate(): Boolean = true

                override fun query(
                    uri: Uri,
                    projection: Array<out String>?,
                    selection: String?,
                    selectionArgs: Array<out String>?,
                    sortOrder: String?
                ): Cursor {
                    if (uri.toString().contains("/children")) {
                        treeQueryCalls.incrementAndGet()
                        return MatrixCursor(
                            arrayOf(
                                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                                DocumentsContract.Document.COLUMN_MIME_TYPE,
                                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                                DocumentsContract.Document.COLUMN_SIZE
                            )
                        ).apply {
                            addRow(arrayOf<Any>("doc1", "image/jpeg", "img1.jpg", file1.length()))
                            addRow(arrayOf<Any>("doc2", "image/png", "img2.png", file2.length()))
                        }
                    }
                    if (projection?.contains(OpenableColumns.SIZE) == true) {
                        sizeQueryCalls.incrementAndGet()
                    }
                    return MatrixCursor(arrayOf(OpenableColumns.SIZE))
                }

                override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
                    openFileCalls.incrementAndGet()
                    val target = if (uri.toString().contains("doc1")) file1 else file2
                    return ParcelFileDescriptor.open(target, ParcelFileDescriptor.MODE_READ_ONLY)
                }

                override fun getType(uri: Uri): String = "image/jpeg"
                override fun insert(uri: Uri, values: ContentValues?): Uri? = null
                override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
                override fun update(
                    uri: Uri,
                    values: ContentValues?,
                    selection: String?,
                    selectionArgs: Array<out String>?
                ): Int = 0
            }
            provider.attachInfo(
                context,
                android.content.pm.ProviderInfo().apply { this.authority = authority }
            )
            ShadowContentResolver.registerProviderInternal(authority, provider)

            val treeUri = DocumentsContract.buildTreeDocumentUri(authority, "root").toString()
            val logRepository = LogRepository()
            val inputSourceRepository = InputSourceRepository(context, logRepository)
            val batchOutputStore = FakeBatchOutputStore()
            val checkpointStore = FakeCheckpointStore()
            val queueStore = FakeQueueStore()
            val viewModel = ProcessingViewModel(
                logRepository = logRepository,
                modelRepository = FakeModelProvider(),
                inputSourceRepository = inputSourceRepository,
                batchOutputRepository = batchOutputStore,
                checkpointRepository = checkpointStore,
                queueRepository = queueStore,
                nativeImageProcessingRepository = FakeImageProcessingStore(),
                stringProvider = StringProvider { resId, _ -> "s-$resId" },
                probeSrMarker = { null },
                ioDispatcher = mainDispatcherRule.testDispatcher,
                defaultDispatcher = mainDispatcherRule.testDispatcher
            )

            // 1. HeroArea folder badge count via shared InputSourceRepository
            val badgeCount = FolderInputInfo.countImages(
                context = context,
                source = treeUri,
                nested = true,
                inputSourceResolver = inputSourceRepository
            )
            assertEquals(2, badgeCount)

            // 2. ProcessingQueueController expected-item estimation on enqueue
            val batchId = viewModel.enqueueBatch(
                imagePath = treeUri,
                modelName = "realesrgan-x2plus",
                distributedMode = false,
                outputDirectoryUri = null,
                processNestedFolders = true,
                skipSrMarkedInputs = false
            )
            assertNotNull(batchId)
            advanceUntilIdle()
            assertEquals(2, viewModel.uiState.value.queueItems.single().expectedItems)

            // 3. ProcessingRunPlanner.buildRunSetup with skipSrMarkedInputs = false
            val planner = ProcessingRunPlanner(
                inputSourceRepository = inputSourceRepository,
                batchOutputRepository = batchOutputStore,
                checkpointRepository = checkpointStore,
                logRepository = logRepository,
                probeSrMarker = { input ->
                    probeSrMarker(
                        resolver = context.contentResolver,
                        uri = input.uri,
                        displayName = input.displayName,
                        sizeBytes = input.sizeBytes,
                        probeBytes = ProbeSrMarkerTest::jvmProbeSrMarker,
                        onError = {}
                    )
                }
            )
            val setup = planner.buildRunSetup(
                imagePath = treeUri,
                modelName = "realesrgan-x2plus",
                requestedOutputDirectoryUri = null,
                overwriteOriginal = false,
                backupOriginal = true,
                processNestedFolders = true,
                skipSrMarkedInputs = false,
                resumeCheckpoint = null,
                retryFailedOnly = false,
                resumePendingUris = null
            )

            assertNotNull(setup)
            assertEquals(2, setup?.totalItems)
            assertEquals(0, setup?.skippedItems)
            assertEquals(2, setup?.runImages?.size)
            assertEquals("Expected exactly 1 SAF tree walk across badge, queue, and planner", 1, treeQueryCalls.get())
            assertEquals("Expected 0 OpenableColumns.SIZE queries", 0, sizeQueryCalls.get())
            assertEquals("Expected 0 per-URI opens when skipSrMarkedInputs=false", 0, openFileCalls.get())
        }

    @Test
    fun plannerWithSkipSrMarkedInputsOpensEachPendingUriOnceAndSkipsSizeQueries() =
        runTest(mainDispatcherRule.testDispatcher) {
            val context = RuntimeEnvironment.getApplication()
            val authority = "io.upix.test.planner.shared.skip"
            val treeQueryCalls = AtomicInteger(0)
            val sizeQueryCalls = AtomicInteger(0)
            val openFileCalls = AtomicInteger(0)

            val xmp = ProbeSrMarkerTest.buildXmp("realesrgan-x2plus", scale = 2, ts = 1_735_000_000L)
            val markedFile = tempFolder.newFile("marked.jpg").apply {
                writeBytes(ProbeSrMarkerTest.buildSyntheticImage(4096, headPayload = xmp))
            }
            val cleanFile = tempFolder.newFile("clean.png").apply {
                writeBytes(ProbeSrMarkerTest.buildSyntheticImage(4096))
            }

            val provider = object : ContentProvider() {
                override fun onCreate(): Boolean = true

                override fun query(
                    uri: Uri,
                    projection: Array<out String>?,
                    selection: String?,
                    selectionArgs: Array<out String>?,
                    sortOrder: String?
                ): Cursor {
                    if (uri.toString().contains("/children")) {
                        treeQueryCalls.incrementAndGet()
                        return MatrixCursor(
                            arrayOf(
                                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                                DocumentsContract.Document.COLUMN_MIME_TYPE,
                                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                                DocumentsContract.Document.COLUMN_SIZE
                            )
                        ).apply {
                            addRow(arrayOf<Any>("marked", "image/jpeg", "marked.jpg", markedFile.length()))
                            addRow(arrayOf<Any>("clean", "image/png", "clean.png", cleanFile.length()))
                        }
                    }
                    if (projection?.contains(OpenableColumns.SIZE) == true) {
                        sizeQueryCalls.incrementAndGet()
                    }
                    return MatrixCursor(arrayOf(OpenableColumns.SIZE))
                }

                override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
                    openFileCalls.incrementAndGet()
                    val target = if (uri.toString().contains("marked")) markedFile else cleanFile
                    return ParcelFileDescriptor.open(target, ParcelFileDescriptor.MODE_READ_ONLY)
                }

                override fun getType(uri: Uri): String = "image/jpeg"
                override fun insert(uri: Uri, values: ContentValues?): Uri? = null
                override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
                override fun update(
                    uri: Uri,
                    values: ContentValues?,
                    selection: String?,
                    selectionArgs: Array<out String>?
                ): Int = 0
            }
            provider.attachInfo(
                context,
                android.content.pm.ProviderInfo().apply { this.authority = authority }
            )
            ShadowContentResolver.registerProviderInternal(authority, provider)

            val treeUri = DocumentsContract.buildTreeDocumentUri(authority, "root").toString()
            val logRepository = LogRepository()
            val inputSourceRepository = InputSourceRepository(context, logRepository)
            val planner = ProcessingRunPlanner(
                inputSourceRepository = inputSourceRepository,
                batchOutputRepository = FakeBatchOutputStore(),
                checkpointRepository = FakeCheckpointStore(),
                logRepository = logRepository,
                probeSrMarker = { input ->
                    probeSrMarker(
                        resolver = context.contentResolver,
                        uri = input.uri,
                        displayName = input.displayName,
                        sizeBytes = input.sizeBytes,
                        probeBytes = ProbeSrMarkerTest::jvmProbeSrMarker,
                        onError = {}
                    )
                }
            )

            val setup = planner.buildRunSetup(
                imagePath = treeUri,
                modelName = "realesrgan-x2plus",
                requestedOutputDirectoryUri = null,
                overwriteOriginal = false,
                backupOriginal = true,
                processNestedFolders = true,
                skipSrMarkedInputs = true,
                resumeCheckpoint = null,
                retryFailedOnly = false,
                resumePendingUris = null
            )

            assertNotNull(setup)
            assertEquals(2, setup?.totalItems)
            assertEquals(1, setup?.skippedItems)
            assertEquals(listOf("clean.png"), setup?.runImages?.map { it.displayName })
            assertEquals(1, treeQueryCalls.get())
            assertEquals("Expected 0 OpenableColumns.SIZE queries when sizeBytes is cached", 0, sizeQueryCalls.get())
            assertEquals("Expected 1 open per non-ready URI during SR probing", 2, openFileCalls.get())

            // Checkpoint resume reuses cached metadata without rescanning SAF or querying SIZE
            val cleanUri = setup!!.runImages.single().uri.toString()
            val checkpoint = ProcessingCheckpoint(
                taskId = "task-resume",
                source = treeUri,
                modelName = "realesrgan-x2plus",
                distributedMode = false,
                totalItems = 2,
                completedItems = 1,
                outputDirectory = "/tmp/out",
                outputDirectoryUri = null,
                processNestedFolders = true,
                skipSrMarkedInputs = true,
                createdAtEpochMs = 1L,
                updatedAtEpochMs = 1L,
                pendingItems = listOf(
                    ProcessingPendingItem(uri = cleanUri, displayName = "clean.png", attempts = 0)
                )
            )
            val resumed = planner.buildRunSetup(
                imagePath = treeUri,
                modelName = "realesrgan-x2plus",
                requestedOutputDirectoryUri = null,
                overwriteOriginal = false,
                backupOriginal = true,
                processNestedFolders = true,
                skipSrMarkedInputs = true,
                resumeCheckpoint = checkpoint,
                retryFailedOnly = false,
                resumePendingUris = null
            )
            assertNotNull(resumed)
            assertEquals(1, treeQueryCalls.get())
            assertEquals(0, sizeQueryCalls.get())
            assertEquals("image/png", resumed?.runImages?.single()?.mimeType)
            assertEquals(cleanFile.length(), resumed?.runImages?.single()?.sizeBytes)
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
            batchId = "batch-1",
            displayPath = "/tmp/out",
            internalDirectory = File("/tmp/out")
        )

        override fun outputFileFor(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): File =
            File("/tmp/out", input.displayName)

        override fun isOutputReady(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): Boolean = false
        override fun firstReadyOutputUri(outputDirectory: BatchOutputDirectory, inputs: List<ResolvedImageInput>): String? = null
        override fun hasBackup(input: ResolvedImageInput): Boolean = false
        override fun restoreBackup(input: ResolvedImageInput): Result<Unit> = Result.success(Unit)
        override fun commitOutput(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput,
            outputFile: File
        ): Result<String> = Result.success(outputFile.absolutePath)

        override fun discardOutputFile(outputFile: File) {}
    }

    private class FakeCheckpointStore : ProcessingCheckpointStore {
        private val state = MutableStateFlow<ProcessingCheckpoint?>(null)
        override val checkpoint: StateFlow<ProcessingCheckpoint?> = state.asStateFlow()
        override suspend fun persistCheckpoint(checkpoint: ProcessingCheckpoint) {
            state.value = checkpoint
        }
        override suspend fun appendCheckpointDelta(delta: ProcessingCheckpointDelta) {}
        override suspend fun loadCheckpoint(): ProcessingCheckpoint? = state.value
        override suspend fun clearCheckpoint() {
            state.value = null
        }
    }

    private class FakeQueueStore : ProcessingQueueStore {
        private val state = MutableStateFlow(ProcessingQueueSnapshot())
        override val queue: StateFlow<ProcessingQueueSnapshot> = state.asStateFlow()
        override suspend fun persistQueue(snapshot: ProcessingQueueSnapshot) {
            state.value = snapshot
        }
        override fun loadQueue(): ProcessingQueueSnapshot = state.value
    }

    private class FakeModelProvider : ModelProvider {
        private val state = MutableStateFlow<List<ModelInfo>>(emptyList())
        override val models: StateFlow<List<ModelInfo>> = state.asStateFlow()
        override fun getModelByName(name: String): ModelInfo? = null
        override fun modelDirectoryPath(): String = "/models"
        override suspend fun refreshModels() {}
        override suspend fun importModels(inputUris: List<Uri>): ModelImportResult =
            ModelImportResult(emptyList(), emptyList())
        override suspend fun deleteModel(modelInfo: ModelInfo) {}
    }

    private class FakeImageProcessingStore : ImageProcessingStore {
        override fun openSession(modelName: String, modelBasePath: String, preferGpu: Boolean): ImageProcessingSession? =
            null
    }
}
