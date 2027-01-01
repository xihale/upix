package io.upix.viewmodel

import android.net.Uri
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.model.ProcessingStatus
import io.upix.data.repository.BatchOutputDirectory
import io.upix.data.repository.BatchOutputStore
import io.upix.data.repository.ImageProcessingSession
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.InputSourceResolver
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.NativeProcessResult
import io.upix.data.repository.ProcessingCheckpoint
import io.upix.data.repository.ProcessingCheckpointDelta
import io.upix.data.repository.ProcessingCheckpointRepository
import io.upix.data.repository.ProcessingCheckpointStore
import io.upix.data.repository.ProcessingQueueSnapshot
import io.upix.data.repository.ProcessingQueueStore
import io.upix.data.repository.ReadyOutputPair
import io.upix.data.repository.ResolvedImageInput
import io.upix.util.StringProvider
import java.io.File
import java.lang.ref.WeakReference
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class ProcessingRunEngineAsyncLocalCommitTest {

    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun localBatchOverlapsCommitOutputBytesWithNextImageInferenceAndSkipsStaging() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputs = listOf("img1.png", "img2.png", "img3.png").map { name ->
                ResolvedImageInput(uri = Uri.parse("content://images/$name"), displayName = name)
            }
            val commit1Entered = CountDownLatch(1)
            val infer2Started = CountDownLatch(1)
            val overlapObserved = CountDownLatch(1)

            val outputStore = RecordingDirectOutputStore(
                outputRoot = tempFolder.newFolder("overlap_out"),
                onCommitBytesStart = { input ->
                    if (input.displayName == "img1.png") {
                        commit1Entered.countDown()
                        // Hold commit #1 open until inference #2 starts on defaultDispatcher.
                        // If local commits were synchronous, infer2Started would never count down!
                        assertTrue(
                            "Expected image 2 inference to overlap with image 1 commitOutputBytes",
                            infer2Started.await(3, TimeUnit.SECONDS)
                        )
                        overlapObserved.countDown()
                    }
                }
            )
            val processingStore = DirectBytesProcessingStore(
                payloadSize = 4096,
                onProcessStart = { input ->
                    if (input.displayName == "img2.png") {
                        commit1Entered.await(3, TimeUnit.SECONDS)
                        infer2Started.countDown()
                    }
                }
            )
            val checkpointStore = InMemoryCheckpointStore()
            val viewModel = makeViewModel(
                inputs = inputs,
                outputStore = outputStore,
                checkpointStore = checkpointStore,
                processingStore = processingStore
            )

            viewModel.startProcessing(
                imagePath = "content://source/overlap",
                modelName = TEST_MODEL_NAME,
                distributedMode = false
            )
            waitUntilIdle(viewModel) { !viewModel.isProcessingJobActive() }

            assertTrue("Overlap between commit #1 and inference #2 was not observed", overlapObserved.await(1, TimeUnit.SECONDS))
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
            assertEquals(3, viewModel.uiState.value.task?.completedItems)
            assertEquals(0, outputStore.fileCommitCalls.get())
            assertEquals(3, outputStore.bytesCommitCalls.get())
            assertEquals(1, outputStore.peakConcurrentCommits.get())
            assertEquals(listOf("img1.png", "img2.png", "img3.png"), outputStore.committedNames)
            assertEquals(0, processingStore.legacyProcessCalls.get())
            assertEquals(3, processingStore.processToBytesCalls.get())
        }

    @Test
    fun localBatchEnforcesInFlightCommitBackpressureBeforeStartingNextImage() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputs = (1..4).map { idx ->
                ResolvedImageInput(uri = Uri.parse("content://images/bp_$idx.png"), displayName = "bp_$idx.png")
            }
            val commit1Entered = CountDownLatch(1)
            val releaseCommit1 = CountDownLatch(1)
            val infer2Done = CountDownLatch(1)
            val infer3Started = CountDownLatch(1)

            val outputStore = RecordingDirectOutputStore(
                outputRoot = tempFolder.newFolder("bp_out"),
                onCommitBytesStart = { input ->
                    if (input.displayName == "bp_1.png") {
                        commit1Entered.countDown()
                        releaseCommit1.await(5, TimeUnit.SECONDS)
                    }
                }
            )
            val processingStore = DirectBytesProcessingStore(
                payloadSize = 4096,
                onProcessStart = { input ->
                    if (input.displayName == "bp_3.png") {
                        infer3Started.countDown()
                    }
                },
                onProcessEnd = { input ->
                    if (input.displayName == "bp_2.png") {
                        infer2Done.countDown()
                    }
                }
            )
            val viewModel = makeViewModel(
                inputs = inputs,
                outputStore = outputStore,
                checkpointStore = InMemoryCheckpointStore(),
                processingStore = processingStore
            )

            viewModel.startProcessing(
                imagePath = "content://source/bp",
                modelName = TEST_MODEL_NAME,
                distributedMode = false
            )

            waitForLatch(commit1Entered)
            // Wait until image 2 finishes inference and enqueues commit #2 (hitting default bound = 2).
            waitForLatch(infer2Done)
            // Pump main loop briefly; image 3 must remain blocked by backpressure while 2 commits are in flight.
            repeat(5) {
                advanceUntilIdle()
                Thread.sleep(20)
            }
            assertEquals(
                "Image 3 must not start inference while 2 local commits are already in flight",
                1L,
                infer3Started.count
            )

            // Releasing commit #1 frees capacity so image 3 proceeds and the batch finishes.
            releaseCommit1.countDown()
            waitUntilIdle(viewModel) { !viewModel.isProcessingJobActive() }

            assertEquals(0L, infer3Started.count)
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
            assertEquals(4, outputStore.bytesCommitCalls.get())
            assertEquals(
                listOf("bp_1.png", "bp_2.png", "bp_3.png", "bp_4.png"),
                outputStore.committedNames
            )
        }

    @Test
    fun cancelingLocalBatchRecordsOnlySettledCommitsAndReleasesQueuedByteBuffers() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputs = (1..3).map { idx ->
                ResolvedImageInput(uri = Uri.parse("content://images/cancel_$idx.png"), displayName = "cancel_$idx.png")
            }
            val commit1Done = CountDownLatch(1)
            val commit2Entered = CountDownLatch(1)
            val releaseCommit2 = CountDownLatch(1)
            val infer3Entered = CountDownLatch(1)
            val cancelTriggered = CountDownLatch(1)
            val secondPayloadWeakRef = java.util.concurrent.atomic.AtomicReference<WeakReference<ByteArray>?>(null)

            val outputStore = RecordingDirectOutputStore(
                outputRoot = tempFolder.newFolder("cancel_out"),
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
            val processingStore = DirectBytesProcessingStore(
                payloadSize = 64 * 1024,
                onProcessStart = { input ->
                    if (input.displayName == "cancel_2.png") {
                        commit1Done.await(3, TimeUnit.SECONDS)
                    } else if (input.displayName == "cancel_3.png") {
                        commit2Entered.await(3, TimeUnit.SECONDS)
                        infer3Entered.countDown()
                        cancelTriggered.await(5, TimeUnit.SECONDS)
                    }
                },
                onPayloadAllocated = { input, bytes ->
                    if (input.displayName == "cancel_2.png") {
                        secondPayloadWeakRef.set(WeakReference(bytes))
                    }
                },
                returnCancellationOnCancel = true,
                onSessionCancel = { cancelTriggered.countDown() }
            )
            val checkpointStore = InMemoryCheckpointStore()
            val viewModel = makeViewModel(
                inputs = inputs,
                outputStore = outputStore,
                checkpointStore = checkpointStore,
                processingStore = processingStore
            )

            viewModel.startProcessing(
                imagePath = "content://source/cancel",
                modelName = TEST_MODEL_NAME,
                distributedMode = false
            )

            // Wait until commit #1 is settled, commit #2 is in-flight, and image #3 is in inference.
            waitForLatch(infer3Entered)
            viewModel.cancelProcessing()
            releaseCommit2.countDown()
            waitUntilIdle(viewModel) { !viewModel.isProcessingJobActive() }

            val checkpoint = checkpointStore.loadCheckpoint()
            assertNotNull("Checkpoint must be persisted on cancellation", checkpoint)
            assertEquals("Only settled commit #1 should be completed", 1, checkpoint!!.completedItems)
            assertEquals(
                listOf("content://images/cancel_2.png", "content://images/cancel_3.png"),
                checkpoint.pendingItems.map { it.uri }
            )

            // Encourage GC and verify queued byte payload is no longer strongly retained.
            repeat(5) {
                System.gc()
                if (secondPayloadWeakRef.get()?.get() == null) return@repeat
                Thread.sleep(20)
            }
            assertTrue(
                "Queued ByteArray buffer should be eligible for GC after cancellation",
                secondPayloadWeakRef.get()?.get() == null
            )
        }

    @Test
    fun benchmarkDirectAsyncBytesHalvesDiskWritesAndReducesBatchWallClockTime() =
        runTest(mainDispatcherRule.testDispatcher) {
            val itemCount = 6
            val payloadBytes = 256 * 1024 // 256 KiB per image
            val inferDelayMs = 50L
            val commitDelayMs = 50L
            val inputs = (1..itemCount).map { idx ->
                ResolvedImageInput(uri = Uri.parse("content://images/bench_$idx.png"), displayName = "bench_$idx.png")
            }

            // BEFORE: legacy staged file write + synchronous file commit (2 disk writes + 1 read-back per image).
            val beforeBytesWritten = AtomicLong(0L)
            val beforeStagingDir = tempFolder.newFolder("bench_before_staging")
            val beforeFinalDir = tempFolder.newFolder("bench_before_final")
            val beforeOutputStore = object : BatchOutputStore by RecordingDirectOutputStore(beforeFinalDir) {
                override fun outputFileFor(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): File =
                    File(beforeStagingDir, input.displayName)

                override fun commitOutput(
                    outputDirectory: BatchOutputDirectory,
                    input: ResolvedImageInput,
                    outputFile: File
                ): Result<String> = runCatching {
                    Thread.sleep(commitDelayMs)
                    val data = outputFile.readBytes()
                    val target = File(beforeFinalDir, input.displayName)
                    target.writeBytes(data)
                    beforeBytesWritten.addAndGet(data.size.toLong())
                    outputFile.delete()
                    target.absolutePath
                }
            }
            val beforeStartNs = System.nanoTime()
            for (input in inputs) {
                Thread.sleep(inferDelayMs)
                val staging = beforeOutputStore.outputFileFor(
                    BatchOutputDirectory("b", beforeFinalDir.absolutePath, null, beforeFinalDir),
                    input
                )
                val encoded = ByteArray(payloadBytes) { 0x5A }
                staging.writeBytes(encoded)
                beforeBytesWritten.addAndGet(encoded.size.toLong())
                beforeOutputStore.commitOutput(
                    BatchOutputDirectory("b", beforeFinalDir.absolutePath, null, beforeFinalDir),
                    input,
                    staging
                ).getOrThrow()
            }
            val beforeElapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - beforeStartNs)

            // AFTER: direct in-memory processToBytes + bounded async commitOutputBytes.
            val afterBytesWritten = AtomicLong(0L)
            val afterFinalDir = tempFolder.newFolder("bench_after_final")
            val afterOutputStore = RecordingDirectOutputStore(
                outputRoot = afterFinalDir,
                writeToDisk = true,
                commitDelayMs = commitDelayMs,
                bytesWrittenCounter = afterBytesWritten
            )
            val afterProcessingStore = DirectBytesProcessingStore(
                payloadSize = payloadBytes,
                inferDelayMs = inferDelayMs
            )
            val viewModel = makeViewModel(
                inputs = inputs,
                outputStore = afterOutputStore,
                checkpointStore = InMemoryCheckpointStore(),
                processingStore = afterProcessingStore
            )

            val afterStartNs = System.nanoTime()
            viewModel.startProcessing(
                imagePath = "content://source/bench",
                modelName = TEST_MODEL_NAME,
                distributedMode = false
            )
            waitUntilIdle(viewModel) { !viewModel.isProcessingJobActive() }
            val afterElapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - afterStartNs)

            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
            assertEquals(
                "Expected exact 50% reduction in total bytes written to disk",
                beforeBytesWritten.get() / 2L,
                afterBytesWritten.get()
            )
            assertEquals(itemCount.toLong() * payloadBytes, afterBytesWritten.get())
            assertTrue(
                "Expected overlapped direct async pipeline (${afterElapsedMs}ms) to beat synchronous staged baseline (${beforeElapsedMs}ms)",
                afterElapsedMs < beforeElapsedMs
            )
        }

    @Test
    fun finalizeCompletedRun_skipsReadyOutputPairsWhenCommittedOutputsCoverAllImages() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputs = listOf("fresh_1.png", "fresh_2.png", "fresh_3.png").map { name ->
                ResolvedImageInput(uri = Uri.parse("content://images/$name"), displayName = name)
            }
            val outputRoot = tempFolder.newFolder("fresh_reuse_out")
            val outputStore = RecordingDirectOutputStore(
                outputRoot = outputRoot,
                commitUriPrefix = "content://media/external/images/media/"
            )
            val processingStore = DirectBytesProcessingStore(payloadSize = 1024)
            val viewModel = makeViewModel(
                inputs = inputs,
                outputStore = outputStore,
                checkpointStore = InMemoryCheckpointStore(),
                processingStore = processingStore
            )

            viewModel.startProcessing(
                imagePath = "content://source/fresh_reuse",
                modelName = TEST_MODEL_NAME,
                distributedMode = false
            )
            waitUntilIdle(viewModel) { !viewModel.isProcessingJobActive() }

            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
            assertEquals(0, outputStore.readyOutputPairsCalls.get())

            val expectedOutputs = inputs.map { "content://media/external/images/media/${it.displayName}" }
            val expectedComparePairs = inputs.associate { input ->
                "content://media/external/images/media/${input.displayName}" to input.uri.toString()
            }
            val outcome = viewModel.uiState.value.lastRunOutcome
            assertNotNull(outcome)
            assertEquals(expectedOutputs, outcome!!.outputUris)
            assertEquals(expectedComparePairs, outcome.outputInputUris)
            assertEquals(expectedOutputs.first(), outcome.outputUri)
            assertEquals(inputs.first().uri.toString(), outcome.inputUri)
        }

    @Test
    fun finalizeCompletedRun_resumedAndAllPreExistingRunsPopulateAllOutputsAndComparePairs() =
        runTest(mainDispatcherRule.testDispatcher) {
            val inputs = listOf("item_1.png", "item_2.png", "item_3.png").map { name ->
                ResolvedImageInput(uri = Uri.parse("content://images/$name"), displayName = name)
            }

            // Case 1: Resumed run where item_1.png already existed before the run.
            val resumedRoot = tempFolder.newFolder("resumed_out")
            val preExistingUri1 = "content://media/external/images/media/101"
            val resumedOutputStore = RecordingDirectOutputStore(
                outputRoot = resumedRoot,
                preExistingOutputsByName = mapOf("item_1.png" to preExistingUri1)
            )
            val resumedViewModel = makeViewModel(
                inputs = inputs,
                outputStore = resumedOutputStore,
                checkpointStore = InMemoryCheckpointStore(),
                processingStore = DirectBytesProcessingStore(payloadSize = 1024)
            )

            resumedViewModel.startProcessing(
                imagePath = "content://source/resumed",
                modelName = TEST_MODEL_NAME,
                distributedMode = false
            )
            waitUntilIdle(resumedViewModel) { !resumedViewModel.isProcessingJobActive() }

            assertEquals(ProcessingStatus.COMPLETED, resumedViewModel.uiState.value.task?.status)
            assertEquals(listOf("item_2.png", "item_3.png"), resumedOutputStore.committedNames)
            assertEquals(1, resumedOutputStore.readyOutputPairsCalls.get())

            val expectedResumedOutputs = listOf(
                preExistingUri1,
                File(resumedRoot, "item_2.png").absolutePath,
                File(resumedRoot, "item_3.png").absolutePath
            )
            val expectedResumedComparePairs = mapOf(
                preExistingUri1 to "content://images/item_1.png",
                File(resumedRoot, "item_2.png").absolutePath to "content://images/item_2.png",
                File(resumedRoot, "item_3.png").absolutePath to "content://images/item_3.png"
            )
            val resumedOutcome = resumedViewModel.uiState.value.lastRunOutcome
            assertNotNull(resumedOutcome)
            assertEquals(expectedResumedOutputs, resumedOutcome!!.outputUris)
            assertEquals(expectedResumedComparePairs, resumedOutcome.outputInputUris)

            // Case 2: All-pre-existing run where every image already has a ready output.
            val allExistingRoot = tempFolder.newFolder("all_existing_out")
            val preExistingAll = mapOf(
                "item_1.png" to "content://media/external/images/media/201",
                "item_2.png" to "content://media/external/images/media/202",
                "item_3.png" to "content://media/external/images/media/203"
            )
            val allExistingOutputStore = RecordingDirectOutputStore(
                outputRoot = allExistingRoot,
                preExistingOutputsByName = preExistingAll
            )
            val allExistingProcessingStore = DirectBytesProcessingStore(payloadSize = 1024)
            val allExistingViewModel = makeViewModel(
                inputs = inputs,
                outputStore = allExistingOutputStore,
                checkpointStore = InMemoryCheckpointStore(),
                processingStore = allExistingProcessingStore
            )

            allExistingViewModel.startProcessing(
                imagePath = "content://source/all_existing",
                modelName = TEST_MODEL_NAME,
                distributedMode = false
            )
            waitUntilIdle(allExistingViewModel) { !allExistingViewModel.isProcessingJobActive() }

            assertEquals(ProcessingStatus.COMPLETED, allExistingViewModel.uiState.value.task?.status)
            assertEquals(0, allExistingProcessingStore.processToBytesCalls.get())
            assertEquals(1, allExistingOutputStore.readyOutputPairsCalls.get())

            val allExistingOutcome = allExistingViewModel.uiState.value.lastRunOutcome
            assertNotNull(allExistingOutcome)
            assertEquals(
                listOf(
                    "content://media/external/images/media/201",
                    "content://media/external/images/media/202",
                    "content://media/external/images/media/203"
                ),
                allExistingOutcome!!.outputUris
            )
            assertEquals(
                mapOf(
                    "content://media/external/images/media/201" to "content://images/item_1.png",
                    "content://media/external/images/media/202" to "content://images/item_2.png",
                    "content://media/external/images/media/203" to "content://images/item_3.png"
                ),
                allExistingOutcome.outputInputUris
            )
        }

    private fun waitForLatch(latch: CountDownLatch) {
        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
        while (latch.count > 0 && System.nanoTime() < deadline) {
            mainDispatcherRule.testDispatcher.scheduler.advanceUntilIdle()
            latch.await(10, TimeUnit.MILLISECONDS)
        }
        assertEquals("Timed out waiting for latch", 0L, latch.count)
    }

    private fun waitUntilIdle(viewModel: ProcessingViewModel, condition: () -> Boolean) {
        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(10)
        while (!condition() && System.nanoTime() < deadline) {
            mainDispatcherRule.testDispatcher.scheduler.advanceUntilIdle()
            Thread.sleep(1)
        }
        mainDispatcherRule.testDispatcher.scheduler.advanceUntilIdle()
        assertTrue(
            "Timed out waiting for condition (status=${viewModel.uiState.value.task?.status})",
            condition()
        )
    }

    private fun makeViewModel(
        inputs: List<ResolvedImageInput>,
        outputStore: BatchOutputStore,
        checkpointStore: ProcessingCheckpointStore,
        processingStore: ImageProcessingStore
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
            nativeImageProcessingRepository = processingStore,
            coordinatorClient = null,
            ioDispatcher = Dispatchers.IO,
            defaultDispatcher = Dispatchers.Default,
            stringProvider = StringProvider { resId, args ->
                if (args.isEmpty()) context.getString(resId) else context.getString(resId, *args)
            },
            probeSrMarker = { null }
        )
    }

    private class RecordingDirectOutputStore(
        private val outputRoot: File,
        private val writeToDisk: Boolean = false,
        private val commitDelayMs: Long = 0L,
        private val bytesWrittenCounter: AtomicLong? = null,
        private val preExistingOutputsByName: Map<String, String> = emptyMap(),
        private val commitUriPrefix: String? = null,
        private val onCommitBytesStart: ((ResolvedImageInput) -> Unit)? = null,
        private val onCommitBytesEnd: ((ResolvedImageInput) -> Unit)? = null
    ) : BatchOutputStore {
        val fileCommitCalls = AtomicInteger(0)
        val bytesCommitCalls = AtomicInteger(0)
        val readyOutputPairsCalls = AtomicInteger(0)
        val activeCommits = AtomicInteger(0)
        val peakConcurrentCommits = AtomicInteger(0)
        val committedNames: MutableList<String> = Collections.synchronizedList(mutableListOf())
        private val outputsByName = java.util.concurrent.ConcurrentHashMap<String, String>().apply {
            putAll(preExistingOutputsByName)
        }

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
            batchId = "batch_direct",
            displayPath = outputRoot.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = outputRoot,
            overwriteOriginal = overwriteOriginal,
            backupOriginal = backupOriginal
        )

        override fun outputFileFor(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): File =
            File(outputRoot, input.displayName)

        override fun isOutputReady(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): Boolean =
            outputsByName.containsKey(input.displayName)

        override fun firstReadyOutputUri(outputDirectory: BatchOutputDirectory, inputs: List<ResolvedImageInput>): String? =
            inputs.firstNotNullOfOrNull { outputsByName[it.displayName] }

        override fun readyOutputPairs(
            outputDirectory: BatchOutputDirectory,
            inputs: List<ResolvedImageInput>
        ): List<ReadyOutputPair> {
            readyOutputPairsCalls.incrementAndGet()
            return inputs.mapNotNull { input ->
                val outUri = outputsByName[input.displayName] ?: return@mapNotNull null
                ReadyOutputPair(inputUri = input.uri.toString(), outputUri = outUri)
            }
        }

        override fun hasBackup(input: ResolvedImageInput): Boolean = false
        override fun restoreBackup(input: ResolvedImageInput): Result<Unit> = Result.success(Unit)
        override fun discardOutputFile(outputFile: File) = Unit

        override fun commitOutput(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput,
            outputFile: File
        ): Result<String> {
            fileCommitCalls.incrementAndGet()
            return Result.success(outputFile.absolutePath)
        }

        override fun commitOutputBytes(
            outputDirectory: BatchOutputDirectory,
            input: ResolvedImageInput,
            encodedBytes: ByteArray
        ): Result<String> {
            val concurrent = activeCommits.incrementAndGet()
            peakConcurrentCommits.accumulateAndGet(concurrent, ::maxOf)
            try {
                onCommitBytesStart?.invoke(input)
                if (commitDelayMs > 0L) {
                    Thread.sleep(commitDelayMs)
                }
                val target = File(outputRoot, input.displayName)
                if (writeToDisk) {
                    target.writeBytes(encodedBytes)
                }
                bytesWrittenCounter?.addAndGet(encodedBytes.size.toLong())
                val destination = commitUriPrefix?.let { "$it${input.displayName}" } ?: target.absolutePath
                bytesCommitCalls.incrementAndGet()
                committedNames.add(input.displayName)
                outputsByName[input.displayName] = destination
                onCommitBytesEnd?.invoke(input)
                return Result.success(destination)
            } finally {
                activeCommits.decrementAndGet()
            }
        }
    }

    private class DirectBytesProcessingStore(
        private val payloadSize: Int,
        private val inferDelayMs: Long = 0L,
        private val onProcessStart: ((ResolvedImageInput) -> Unit)? = null,
        private val onProcessEnd: ((ResolvedImageInput) -> Unit)? = null,
        private val onPayloadAllocated: ((ResolvedImageInput, ByteArray) -> Unit)? = null,
        private val returnCancellationOnCancel: Boolean = false,
        private val onSessionCancel: (() -> Unit)? = null
    ) : ImageProcessingStore {
        val legacyProcessCalls = AtomicInteger(0)
        val processToBytesCalls = AtomicInteger(0)

        override fun openSession(
            modelName: String,
            modelBasePath: String,
            preferGpu: Boolean
        ): ImageProcessingSession = object : ImageProcessingSession {
            @Volatile
            private var canceled = false

            override fun process(input: ResolvedImageInput, outputFile: File): Result<NativeProcessResult> {
                legacyProcessCalls.incrementAndGet()
                return Result.failure(AssertionError("Local batch must call processToBytes, not process"))
            }

            override fun processToBytes(
                input: ResolvedImageInput,
                outputFile: File,
                onProgress: ((stage: Int, percent: Int, etaSeconds: Int) -> Unit)?
            ): Result<NativeProcessResult> {
                processToBytesCalls.incrementAndGet()
                onProcessStart?.invoke(input)
                if (inferDelayMs > 0L) {
                    Thread.sleep(inferDelayMs)
                }
                if (returnCancellationOnCancel && canceled) {
                    return Result.failure(kotlinx.coroutines.CancellationException("Canceled"))
                }
                val bytes = ByteArray(payloadSize) { 0x5A }
                onPayloadAllocated?.invoke(input, bytes)
                onProcessEnd?.invoke(input)
                return Result.success(
                    NativeProcessResult(
                        outputFile = outputFile,
                        inputWidth = 16,
                        inputHeight = 16,
                        outputWidth = 32,
                        outputHeight = 32,
                        encodedBytes = bytes
                    )
                )
            }

            override fun cancel() {
                canceled = true
                onSessionCancel?.invoke()
            }

            override fun close() = Unit
        }
    }

    private class InMemoryCheckpointStore : ProcessingCheckpointStore {
        private val state = MutableStateFlow<ProcessingCheckpoint?>(null)
        private val deltas = Collections.synchronizedList(mutableListOf<ProcessingCheckpointDelta>())

        override val checkpoint: StateFlow<ProcessingCheckpoint?> = state.asStateFlow()

        override suspend fun persistCheckpoint(checkpoint: ProcessingCheckpoint) {
            deltas.clear()
            state.value = checkpoint
        }

        override suspend fun appendCheckpointDelta(delta: ProcessingCheckpointDelta) {
            deltas.add(delta)
        }

        override suspend fun loadCheckpoint(): ProcessingCheckpoint? {
            val base = state.value ?: return null
            val snapshot = synchronized(deltas) { deltas.toList() }
            return if (snapshot.isEmpty()) base else ProcessingCheckpointRepository.applyDeltas(base, snapshot)
        }

        override suspend fun clearCheckpoint() {
            deltas.clear()
            state.value = null
        }
    }

    private companion object {
        private const val TEST_MODEL_NAME = "Real-ESRGANv3-anime-x2"
    }
}
