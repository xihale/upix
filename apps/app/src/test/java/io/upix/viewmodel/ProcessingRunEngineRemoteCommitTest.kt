package io.upix.viewmodel

import android.graphics.Bitmap
import android.net.Uri
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.model.ProcessingStatus
import io.upix.data.repository.BatchOutputDirectory
import io.upix.data.repository.BatchOutputStore
import io.upix.data.repository.EncoderSettings
import io.upix.data.repository.ImageProcessingSession
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.InputSourceResolver
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.ProcessingCheckpoint
import io.upix.data.repository.ProcessingCheckpointDelta
import io.upix.data.repository.ProcessingCheckpointRepository
import io.upix.data.repository.ProcessingCheckpointStore
import io.upix.data.repository.ProcessingQueueSnapshot
import io.upix.data.repository.ProcessingQueueStore
import io.upix.data.repository.ResolvedImageInput
import io.upix.nativelib.NCNNEngine
import io.upix.nativelib.PeerCapabilities
import io.upix.network.CoordinatorClient
import io.upix.network.NativeSessionBridge
import io.upix.util.StringProvider
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.lang.ref.WeakReference
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class ProcessingRunEngineRemoteCommitTest {

    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Before
    fun setUp() {
        PeerCapabilities.reset()
    }

    @After
    fun tearDown() {
        PeerCapabilities.reset()
    }

    @Test
    fun remoteBatchCommitsBytesDirectlyWithoutStagingAndOverlapsNetworkWithStorage() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputs = createSampleInputs("img1.png", "img2.png", "img3.png")
            val commit1Entered = CountDownLatch(1)
            val receive2Started = CountDownLatch(1)
            val overlapObserved = CountDownLatch(1)
            val receiveIndex = AtomicInteger(0)

            val stagingRoot = File(tempFolder.root, "remote_overlap_staging")
            val outputStore = RecordingRemoteOutputStore(
                outputRoot = tempFolder.newFolder("remote_overlap_out"),
                stagingRoot = stagingRoot,
                onCommitBytesStart = { input ->
                    if (input.displayName == "img1.png") {
                        commit1Entered.countDown()
                        assertTrue(
                            "Expected remote receive #2 to overlap with commit #1",
                            receive2Started.await(3, TimeUnit.SECONDS)
                        )
                        overlapObserved.countDown()
                    }
                }
            )
            val bridge = FakeRemoteSessionBridge(
                onReceive = {
                    val idx = receiveIndex.getAndIncrement()
                    if (idx == 1) {
                        commit1Entered.await(3, TimeUnit.SECONDS)
                        receive2Started.countDown()
                    }
                    encodePngBytes(4, 4)
                }
            )
            val viewModel = makeViewModel(
                inputs = inputs,
                outputStore = outputStore,
                checkpointStore = InMemoryCheckpointStore(),
                coordinatorClient = newConnectedClient(bridge)
            )

            viewModel.startProcessing(
                imagePath = "content://source/remote_overlap",
                modelName = TEST_MODEL_NAME,
                distributedMode = true
            )
            waitUntilIdle(viewModel) { !viewModel.isProcessingJobActive() }

            assertTrue("Overlap between commit #1 and receive #2 was not observed", overlapObserved.await(1, TimeUnit.SECONDS))
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
            assertEquals(3, viewModel.uiState.value.task?.completedItems)
            assertEquals(0, outputStore.fileCommitCalls.get())
            assertEquals(3, outputStore.bytesCommitCalls.get())
            assertEquals(0, outputStore.outputFileForCalls.get())
            assertEquals(0, outputStore.stagingCreateDirCalls.get())
            assertFalse("Staging directory must never be created in remote mode", stagingRoot.exists())
            assertEquals(1, outputStore.peakConcurrentCommits.get())
            assertEquals(listOf("img1.png", "img2.png", "img3.png"), outputStore.committedNames)
        }

    @Test
    fun remoteBatchEnforcesInFlightCommitBackpressureBeforeReceivingNextItem() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputs = createSampleInputs("bp_1.png", "bp_2.png", "bp_3.png", "bp_4.png")
            val commit1Entered = CountDownLatch(1)
            val releaseCommit1 = CountDownLatch(1)
            val receive2Done = CountDownLatch(1)
            val receive3Started = CountDownLatch(1)
            val receiveIndex = AtomicInteger(0)

            val stagingRoot = File(tempFolder.root, "remote_bp_staging")
            val outputStore = RecordingRemoteOutputStore(
                outputRoot = tempFolder.newFolder("remote_bp_out"),
                stagingRoot = stagingRoot,
                onCommitBytesStart = { input ->
                    if (input.displayName == "bp_1.png") {
                        commit1Entered.countDown()
                        releaseCommit1.await(5, TimeUnit.SECONDS)
                    }
                }
            )
            val bridge = FakeRemoteSessionBridge(
                onReceive = {
                    val idx = receiveIndex.getAndIncrement()
                    when (idx) {
                        1 -> {
                            // Ensure commit #1 has acquired the serial commitLimiter before item 2 completes.
                            commit1Entered.await(3, TimeUnit.SECONDS)
                            val bytes = encodePngBytes(4, 4)
                            receive2Done.countDown()
                            bytes
                        }
                        2 -> {
                            receive3Started.countDown()
                            encodePngBytes(4, 4)
                        }
                        else -> encodePngBytes(4, 4)
                    }
                }
            )
            val viewModel = makeViewModel(
                inputs = inputs,
                outputStore = outputStore,
                checkpointStore = InMemoryCheckpointStore(),
                coordinatorClient = newConnectedClient(bridge)
            )

            viewModel.startProcessing(
                imagePath = "content://source/remote_bp",
                modelName = TEST_MODEL_NAME,
                distributedMode = true
            )

            waitForLatch(commit1Entered)
            waitForLatch(receive2Done)
            repeat(5) {
                advanceUntilIdle()
                Thread.sleep(20)
            }
            assertEquals(
                "Item 3 must not start receiving while 2 remote commits are already in flight",
                1L,
                receive3Started.count
            )

            releaseCommit1.countDown()
            waitUntilIdle(viewModel) { !viewModel.isProcessingJobActive() }

            assertEquals(0L, receive3Started.count)
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
            assertEquals(0, outputStore.fileCommitCalls.get())
            assertEquals(4, outputStore.bytesCommitCalls.get())
            assertFalse("Staging directory must never be created", stagingRoot.exists())
            assertEquals(
                listOf("bp_1.png", "bp_2.png", "bp_3.png", "bp_4.png"),
                outputStore.committedNames
            )
        }

    @Test
    fun cancelingRemoteBatchRecordsSettledCommitsAndReleasesQueuedByteBuffers() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputs = createSampleInputs("cancel_1.png", "cancel_2.png", "cancel_3.png")
            val commit1Done = CountDownLatch(1)
            val commit2Entered = CountDownLatch(1)
            val releaseCommit2 = CountDownLatch(1)
            val receive3Entered = CountDownLatch(1)
            val cancelTriggered = CountDownLatch(1)
            val receiveIndex = AtomicInteger(0)
            val secondPayloadWeakRef = AtomicReference<WeakReference<ByteArray>?>(null)

            val stagingRoot = File(tempFolder.root, "remote_cancel_staging")
            val outputStore = RecordingRemoteOutputStore(
                outputRoot = tempFolder.newFolder("remote_cancel_out"),
                stagingRoot = stagingRoot,
                onCommitBytesStart = { input ->
                    if (input.displayName == "cancel_2.png") {
                        commit2Entered.countDown()
                        releaseCommit2.await(5, TimeUnit.SECONDS)
                    }
                },
                onCommitBytesEnd = { input ->
                    if (input.displayName == "cancel_1.png") {
                        commit1Done.countDown()
                    }
                }
            )
            val bridge = FakeRemoteSessionBridge(
                onReceive = {
                    when (receiveIndex.getAndIncrement()) {
                        0 -> encodePngBytes(4, 4)
                        1 -> {
                            commit1Done.await(3, TimeUnit.SECONDS)
                            val payload = encodePngBytes(128, 128)
                            secondPayloadWeakRef.set(WeakReference(payload))
                            payload
                        }
                        else -> {
                            commit2Entered.await(3, TimeUnit.SECONDS)
                            receive3Entered.countDown()
                            cancelTriggered.await(5, TimeUnit.SECONDS)
                            null
                        }
                    }
                },
                onCancel = { cancelTriggered.countDown() },
                lastErrorProvider = { "Distributed task canceled" }
            )
            val checkpointStore = InMemoryCheckpointStore()
            val viewModel = makeViewModel(
                inputs = inputs,
                outputStore = outputStore,
                checkpointStore = checkpointStore,
                coordinatorClient = newConnectedClient(bridge)
            )

            viewModel.startProcessing(
                imagePath = "content://source/remote_cancel",
                modelName = TEST_MODEL_NAME,
                distributedMode = true
            )

            waitForLatch(receive3Entered)
            viewModel.cancelProcessing()
            releaseCommit2.countDown()
            waitUntilIdle(viewModel) { !viewModel.isProcessingJobActive() }

            val checkpoint = checkpointStore.loadCheckpoint()
            assertNotNull("Checkpoint must be persisted on cancellation", checkpoint)
            assertEquals("Only settled commit #1 should be completed", 1, checkpoint!!.completedItems)
            assertEquals(
                listOf(inputs[1].uri.toString(), inputs[2].uri.toString()),
                checkpoint.pendingItems.map { it.uri }
            )
            assertFalse("No staging directory should exist after cancellation", stagingRoot.exists())

            repeat(5) {
                System.gc()
                if (secondPayloadWeakRef.get()?.get() == null) return@repeat
                Thread.sleep(20)
            }
            assertTrue(
                "Queued remote ByteArray buffer should be eligible for GC after cancellation",
                secondPayloadWeakRef.get()?.get() == null
            )
        }

    @Test
    fun pcFailureMidBatchDrainsQueuedRemoteCommitsBeforeSavingCheckpoint() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputs = createSampleInputs("fail_1.png", "fail_2.png", "fail_3.png")
            val commit1Entered = CountDownLatch(1)
            val releaseCommit1 = CountDownLatch(1)
            val receive2Failed = CountDownLatch(1)
            val receiveIndex = AtomicInteger(0)

            val stagingRoot = File(tempFolder.root, "remote_fail_staging")
            val outputStore = RecordingRemoteOutputStore(
                outputRoot = tempFolder.newFolder("remote_fail_out"),
                stagingRoot = stagingRoot,
                onCommitBytesStart = { input ->
                    if (input.displayName == "fail_1.png") {
                        commit1Entered.countDown()
                        releaseCommit1.await(5, TimeUnit.SECONDS)
                    }
                }
            )
            val bridge = FakeRemoteSessionBridge(
                onReceive = {
                    when (receiveIndex.getAndIncrement()) {
                        0 -> encodePngBytes(4, 4)
                        else -> {
                            commit1Entered.await(3, TimeUnit.SECONDS)
                            receive2Failed.countDown()
                            null
                        }
                    }
                },
                lastErrorProvider = { "Distributed task failed: out of vram" }
            )
            val checkpointStore = InMemoryCheckpointStore()
            val viewModel = makeViewModel(
                inputs = inputs,
                outputStore = outputStore,
                checkpointStore = checkpointStore,
                coordinatorClient = newConnectedClient(bridge)
            )

            viewModel.startProcessing(
                imagePath = "content://source/remote_fail",
                modelName = TEST_MODEL_NAME,
                distributedMode = true
            )

            waitForLatch(receive2Failed)
            // Release commit #1 after PC has already failed on item #2; drainCompletedCommits(waitAll = true)
            // must wait for commit #1 and preserve it in the final checkpoint and UI state.
            releaseCommit1.countDown()
            waitUntilIdle(viewModel) { !viewModel.isProcessingJobActive() }

            val task = viewModel.uiState.value.task
            assertNotNull(task)
            assertEquals(ProcessingStatus.PARTIAL_FAILURE, task!!.status)
            assertEquals(1, task.completedItems)
            assertEquals(1, task.failedItems)
            assertEquals(listOf("fail_1.png"), outputStore.committedNames)
            assertEquals(0, outputStore.fileCommitCalls.get())
            assertEquals(1, outputStore.bytesCommitCalls.get())
            assertFalse("No staging directory should exist", stagingRoot.exists())

            val checkpoint = checkpointStore.loadCheckpoint()
            assertNotNull("Checkpoint must be persisted on PC failure", checkpoint)
            assertEquals(1, checkpoint!!.completedItems)
            assertEquals(
                listOf(inputs[1].uri.toString(), inputs[2].uri.toString()),
                checkpoint.pendingItems.map { it.uri }
            )
        }

    private fun createSampleInputs(vararg names: String): List<ResolvedImageInput> {
        val pngBytes = encodePngBytes(2, 2)
        return names.map { name ->
            val file = tempFolder.newFile(name)
            FileOutputStream(file).use { it.write(pngBytes) }
            ResolvedImageInput(uri = Uri.fromFile(file), displayName = name)
        }
    }

    private fun encodePngBytes(width: Int, height: Int): ByteArray {
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        return try {
            ByteArrayOutputStream().use { out ->
                assertTrue(bitmap.compress(Bitmap.CompressFormat.PNG, 100, out))
                out.toByteArray()
            }
        } finally {
            bitmap.recycle()
        }
    }

    private fun newConnectedClient(bridge: NativeSessionBridge): CoordinatorClient {
        val context = RuntimeEnvironment.getApplication()
        val client = CoordinatorClient(
            context = context,
            logRepository = LogRepository(),
            ensureIdentityReady = { true },
            sessionBridge = bridge
        )
        assertEquals(
            "test-pubkey",
            client.requestConnection(host = "192.168.1.50", port = 9527, peerPubKeyB64 = "test-pubkey")
        )
        return client
    }

    private fun kotlinx.coroutines.test.TestScope.waitForLatch(
        latch: CountDownLatch,
        timeoutMs: Long = 5_000L
    ) {
        val deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs)
        while (latch.count > 0 && System.nanoTime() < deadline) {
            advanceUntilIdle()
            latch.await(10, TimeUnit.MILLISECONDS)
        }
        assertEquals("Timed out waiting for latch", 0L, latch.count)
    }

    private fun kotlinx.coroutines.test.TestScope.waitUntilIdle(
        viewModel: ProcessingViewModel,
        timeoutMs: Long = 5_000L,
        predicate: () -> Boolean
    ) {
        val deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs)
        while (!predicate() && System.nanoTime() < deadline) {
            advanceUntilIdle()
            Thread.sleep(10)
        }
        advanceUntilIdle()
        assertTrue(
            "Timed out waiting for condition (status=${viewModel.uiState.value.task?.status})",
            predicate()
        )
    }

    private fun makeViewModel(
        inputs: List<ResolvedImageInput>,
        outputStore: BatchOutputStore,
        checkpointStore: ProcessingCheckpointStore,
        coordinatorClient: CoordinatorClient
    ): ProcessingViewModel {
        val context = RuntimeEnvironment.getApplication()
        val testModel = ModelInfo(
            name = TEST_MODEL_NAME,
            scaleFactor = 2,
            totalSize = 1024L,
            paramPath = "/models/$TEST_MODEL_NAME.param",
            binPath = "/models/$TEST_MODEL_NAME.bin"
        )
        return ProcessingViewModel(
            logRepository = LogRepository(),
            modelRepository = object : ModelProvider {
                override val models: StateFlow<List<ModelInfo>> = MutableStateFlow(listOf(testModel)).asStateFlow()
                override fun getModelByName(name: String): ModelInfo? = testModel.takeIf { it.name == name }
                override fun modelDirectoryPath(): String = "/models"
                override suspend fun refreshModels() = Unit
                override suspend fun importModels(inputUris: List<Uri>): ModelImportResult = ModelImportResult()
                override suspend fun deleteModel(modelInfo: ModelInfo) = Unit
            },
            inputSourceRepository = object : InputSourceResolver {
                override fun resolveImageInputs(source: String, nested: Boolean): List<ResolvedImageInput> = inputs
                override fun enumerateImageInputs(source: String, nested: Boolean): List<ResolvedImageInput> = inputs
            },
            batchOutputRepository = outputStore,
            checkpointRepository = checkpointStore,
            queueRepository = object : ProcessingQueueStore {
                private val flow = MutableStateFlow(ProcessingQueueSnapshot())
                override val queue: StateFlow<ProcessingQueueSnapshot> = flow.asStateFlow()
                override suspend fun persistQueue(snapshot: ProcessingQueueSnapshot) { flow.value = snapshot }
                override fun loadQueue(): ProcessingQueueSnapshot = flow.value
            },
            nativeImageProcessingRepository = object : ImageProcessingStore {
                override fun openSession(
                    modelName: String,
                    modelBasePath: String,
                    preferGpu: Boolean
                ): ImageProcessingSession? = null
            },
            coordinatorClient = coordinatorClient,
            ioDispatcher = Dispatchers.IO,
            defaultDispatcher = Dispatchers.Default,
            stringProvider = StringProvider { resId, args ->
                if (args.isEmpty()) context.getString(resId) else context.getString(resId, *args)
            },
            probeSrMarker = { null }
        )
    }

    private class FakeRemoteSessionBridge(
        private val onReceive: (handle: Long) -> ByteArray?,
        private val onCancel: () -> Unit = {},
        private val lastErrorProvider: () -> String? = { "mock native error" }
    ) : NativeSessionBridge {
        override fun requestConnection(host: String, port: Int, peerPubKeyB64: String): String =
            peerPubKeyB64.ifEmpty { "test-pubkey" }

        override fun openDistributedSession(host: String, port: Int, peerPubKeyB64: String): Long = 1001L

        override fun sendDistributedTask(
            handle: Long,
            modelName: String,
            tileSize: Int,
            tileOverlap: Int,
            inputFormat: String,
            inputImage: ByteArray,
            outputFormat: String,
            outputQuality: Int,
            encoderSettings: EncoderSettings,
            outputScale: Double,
            outputWidth: Int,
            outputHeight: Int,
            resizeFilter: String,
            allowChunked: Boolean
        ): Boolean = true

        override fun receiveDistributedResult(
            handle: Long,
            progressListener: NCNNEngine.DistributedProgressListener
        ): ByteArray? = onReceive(handle)

        override fun cancelDistributedTask(handle: Long): Boolean {
            onCancel()
            return true
        }

        override fun closeDistributedSession(handle: Long) = Unit

        override fun getLastError(): String? = lastErrorProvider()

        override fun refreshPeerCapabilities() = Unit
    }

    private class RecordingRemoteOutputStore(
        private val outputRoot: File,
        private val stagingRoot: File,
        private val onCommitBytesStart: (ResolvedImageInput) -> Unit = {},
        private val onCommitBytesEnd: (ResolvedImageInput) -> Unit = {}
    ) : BatchOutputStore {
        val fileCommitCalls = AtomicInteger(0)
        val bytesCommitCalls = AtomicInteger(0)
        val outputFileForCalls = AtomicInteger(0)
        val stagingCreateDirCalls = AtomicInteger(0)
        val activeCommits = AtomicInteger(0)
        val peakConcurrentCommits = AtomicInteger(0)
        val committedNames: MutableList<String> = Collections.synchronizedList(mutableListOf())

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
            batchId = "remote_batch",
            displayPath = outputRoot.absolutePath,
            outputDirectoryUri = preferredTreeUri,
            internalDirectory = outputRoot,
            overwriteOriginal = overwriteOriginal,
            backupOriginal = backupOriginal,
            processNestedFolders = processNestedFolders
        )

        override fun firstReadyOutputUri(outputDirectory: BatchOutputDirectory, inputs: List<ResolvedImageInput>): String? = null
        override fun hasBackup(input: ResolvedImageInput): Boolean = false
        override fun restoreBackup(input: ResolvedImageInput): Result<Unit> = Result.success(Unit)

        override fun outputFileFor(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): File {
            outputFileForCalls.incrementAndGet()
            return stagingFileFor(outputDirectory, input, createDirectory = true)
        }

        override fun stagingFileFor(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput,
            createDirectory: Boolean
        ): File {
            if (createDirectory) {
                stagingCreateDirCalls.incrementAndGet()
                stagingRoot.mkdirs()
            }
            return File(stagingRoot, input.displayName)
        }

        override fun isOutputReady(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): Boolean = false

        override fun commitOutput(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput,
            outputFile: File
        ): Result<String> {
            fileCommitCalls.incrementAndGet()
            return Result.failure(AssertionError("Remote mode should not call file-based commitOutput"))
        }

        override fun commitOutputBytes(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput,
            encodedBytes: ByteArray
        ): Result<String> {
            val concurrent = activeCommits.incrementAndGet()
            peakConcurrentCommits.accumulateAndGet(concurrent, ::maxOf)
            return try {
                onCommitBytesStart(input)
                bytesCommitCalls.incrementAndGet()
                committedNames.add(input.displayName)
                onCommitBytesEnd(input)
                Result.success(File(outputRoot, input.displayName).absolutePath)
            } finally {
                activeCommits.decrementAndGet()
            }
        }

        override fun discardOutputFile(outputFile: File) {
            if (outputFile.exists()) {
                outputFile.delete()
            }
        }
    }

    private class InMemoryCheckpointStore : ProcessingCheckpointStore {
        private val flow = MutableStateFlow<ProcessingCheckpoint?>(null)
        override val checkpoint: StateFlow<ProcessingCheckpoint?> = flow.asStateFlow()

        override suspend fun persistCheckpoint(checkpoint: ProcessingCheckpoint) {
            flow.value = checkpoint
        }

        override suspend fun appendCheckpointDelta(delta: ProcessingCheckpointDelta) {
            val current = flow.value ?: return
            flow.value = ProcessingCheckpointRepository.applyDeltas(current, listOf(delta))
        }

        override suspend fun loadCheckpoint(): ProcessingCheckpoint? = flow.value

        override suspend fun clearCheckpoint() {
            flow.value = null
        }
    }

    private companion object {
        private const val TEST_MODEL_NAME = "realesrgan-x4plus-anime"
    }
}
