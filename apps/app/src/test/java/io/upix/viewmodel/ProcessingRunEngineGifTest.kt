package io.upix.viewmodel

import android.net.Uri
import io.upix.R
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.model.ProcessingStatus
import io.upix.data.repository.BatchOutputRepository
import io.upix.data.repository.EncoderSettings
import io.upix.data.repository.ImageProcessingSession
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.InputSourceResolver
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.NativeProcessResult
import io.upix.data.repository.OutputImageFormat
import io.upix.data.repository.ProcessingCheckpoint
import io.upix.data.repository.ProcessingCheckpointDelta
import io.upix.data.repository.ProcessingCheckpointStore
import io.upix.data.repository.ProcessingQueueSnapshot
import io.upix.data.repository.ProcessingQueueStore
import io.upix.data.repository.ResolvedImageInput
import io.upix.nativelib.NCNNEngine
import io.upix.network.CoordinatorClient
import io.upix.network.NativeSessionBridge
import io.upix.util.StringProvider
import java.io.File
import java.util.Collections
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
class ProcessingRunEngineGifTest {

    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    @get:Rule
    val tempFolder = TemporaryFolder()

    private fun animatedGifBytes(): ByteArray = byteArrayOf(
        0x47, 0x49, 0x46, 0x38, 0x39, 0x61,
        0x02, 0x00, 0x02, 0x00,
        0x80.toByte(), 0x00, 0x00,
        0x00, 0x00, 0x00, 0xFF.toByte(), 0xFF.toByte(), 0xFF.toByte(),
        0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
        0x02, 0x02, 0x4C, 0x01, 0x00,
        0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
        0x02, 0x02, 0x4C, 0x01, 0x00,
        0x3B
    )

    @Test
    fun localRunWithGifOutputFailsPreflightWithLocalizedError() = runTest(mainDispatcherRule.testDispatcher) {
        val context = RuntimeEnvironment.getApplication()
        val batchOutputRepo = BatchOutputRepository(context).apply {
            requestedOutputFormat = OutputImageFormat.GIF
        }
        val localStore = RecordingImageProcessingStore()
        val gifFile = tempFolder.newFile("loop.gif").apply { writeBytes(animatedGifBytes()) }
        val input = ResolvedImageInput(uri = Uri.fromFile(gifFile), displayName = "loop.gif")

        val viewModel = makeViewModel(
            inputSourceResolver = FixedInputSourceResolver(listOf(input)),
            batchOutputRepository = batchOutputRepo,
            imageProcessingStore = localStore,
            coordinatorClient = null
        )

        viewModel.startProcessing(
            imagePath = gifFile.absolutePath,
            modelName = TEST_MODEL_NAME,
            distributedMode = false
        )
        advanceUntilIdle()

        assertEquals(0, localStore.openSessionCount)
        val task = viewModel.uiState.value.task
        assertNotNull(task)
        assertEquals(ProcessingStatus.FAILED, task?.status)
        assertEquals(
            context.getString(R.string.processing_error_local_gif),
            task?.lastErrorMessage
        )
    }

    @Test
    fun localRunWithFollowOnGifInputWritesPngWithoutFailing() = runTest(mainDispatcherRule.testDispatcher) {
        val context = RuntimeEnvironment.getApplication()
        val batchOutputRepo = BatchOutputRepository(context).apply {
            requestedOutputFormat = OutputImageFormat.FOLLOW
        }
        val localStore = RecordingImageProcessingStore()
        val gifFile = tempFolder.newFile("loop.gif").apply { writeBytes(animatedGifBytes()) }
        val input = ResolvedImageInput(uri = Uri.fromFile(gifFile), displayName = "loop.gif")

        val viewModel = makeViewModel(
            inputSourceResolver = FixedInputSourceResolver(listOf(input)),
            batchOutputRepository = batchOutputRepo,
            imageProcessingStore = localStore,
            coordinatorClient = null
        )

        viewModel.startProcessing(
            imagePath = gifFile.absolutePath,
            modelName = TEST_MODEL_NAME,
            distributedMode = false
        )
        advanceUntilIdle()

        assertEquals(1, localStore.openSessionCount)
        assertEquals(listOf("loop.png"), localStore.outputFileNames)
        assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
    }

    @Test
    fun remoteRunWithFollowOrGifSendsGifOutputFormatToCoordinator() = runTest(mainDispatcherRule.testDispatcher) {
        val context = RuntimeEnvironment.getApplication()
        val gifBytes = animatedGifBytes()
        val bridge = RecordingNativeSessionBridge(returnedBytes = gifBytes)
        val coordinatorClient = CoordinatorClient(
            context = context,
            logRepository = LogRepository(),
            ensureIdentityReady = { true },
            sessionBridge = bridge
        )
        assertEquals(
            "test-pubkey",
            coordinatorClient.requestConnection(host = "192.168.1.50", port = 9527, peerPubKeyB64 = "test-pubkey")
        )

        val gifFile = tempFolder.newFile("crane_loop.gif").apply { writeBytes(gifBytes) }
        val input = ResolvedImageInput(uri = Uri.fromFile(gifFile), displayName = "crane_loop.gif")

        for (format in listOf(OutputImageFormat.FOLLOW, OutputImageFormat.GIF)) {
            bridge.sentOutputFormats.clear()
            val batchOutputRepo = BatchOutputRepository(context).apply {
                requestedOutputFormat = format
            }
            val viewModel = makeViewModel(
                inputSourceResolver = FixedInputSourceResolver(listOf(input)),
                batchOutputRepository = batchOutputRepo,
                imageProcessingStore = RecordingImageProcessingStore(),
                coordinatorClient = coordinatorClient
            )

            viewModel.startProcessing(
                imagePath = gifFile.absolutePath,
                modelName = TEST_MODEL_NAME,
                distributedMode = true
            )
            advanceUntilIdle()

            assertEquals(
                "Expected outputFormat='gif' for $format",
                listOf("gif"),
                bridge.sentOutputFormats
            )
            assertEquals(ProcessingStatus.COMPLETED, viewModel.uiState.value.task?.status)
        }
    }

    private fun makeViewModel(
        inputSourceResolver: InputSourceResolver,
        batchOutputRepository: BatchOutputRepository,
        imageProcessingStore: ImageProcessingStore,
        coordinatorClient: CoordinatorClient?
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
            inputSourceRepository = inputSourceResolver,
            batchOutputRepository = batchOutputRepository,
            checkpointRepository = object : ProcessingCheckpointStore {
                private val flow = MutableStateFlow<ProcessingCheckpoint?>(null)
                override val checkpoint: StateFlow<ProcessingCheckpoint?> = flow.asStateFlow()
                override suspend fun persistCheckpoint(checkpoint: ProcessingCheckpoint) { flow.value = checkpoint }
                override suspend fun appendCheckpointDelta(delta: ProcessingCheckpointDelta) = Unit
                override suspend fun loadCheckpoint(): ProcessingCheckpoint? = flow.value
                override suspend fun clearCheckpoint() { flow.value = null }
            },
            queueRepository = object : ProcessingQueueStore {
                private val flow = MutableStateFlow(ProcessingQueueSnapshot())
                override val queue: StateFlow<ProcessingQueueSnapshot> = flow.asStateFlow()
                override suspend fun persistQueue(snapshot: ProcessingQueueSnapshot) { flow.value = snapshot }
                override fun loadQueue(): ProcessingQueueSnapshot = flow.value
            },
            nativeImageProcessingRepository = imageProcessingStore,
            coordinatorClient = coordinatorClient,
            ioDispatcher = mainDispatcherRule.testDispatcher,
            defaultDispatcher = mainDispatcherRule.testDispatcher,
            stringProvider = StringProvider { resId, args ->
                if (args.isEmpty()) context.getString(resId) else context.getString(resId, *args)
            },
            probeSrMarker = { null }
        )
    }

    private class FixedInputSourceResolver(
        private val inputs: List<ResolvedImageInput>
    ) : InputSourceResolver {
        override fun resolveImageInputs(source: String, nested: Boolean): List<ResolvedImageInput> = inputs
        override fun enumerateImageInputs(source: String, nested: Boolean): List<ResolvedImageInput> = inputs
    }

    private class RecordingImageProcessingStore : ImageProcessingStore {
        var openSessionCount: Int = 0
            private set
        val outputFileNames: MutableList<String> = mutableListOf()

        override fun openSession(
            modelName: String,
            modelBasePath: String,
            preferGpu: Boolean
        ): ImageProcessingSession {
            openSessionCount += 1
            return object : ImageProcessingSession {
                override fun process(
                    input: ResolvedImageInput,
                    outputFile: File
                ): Result<NativeProcessResult> {
                    outputFileNames.add(outputFile.name)
                    outputFile.parentFile?.mkdirs()
                    outputFile.writeBytes(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47))
                    return Result.success(
                        NativeProcessResult(
                            outputFile = outputFile,
                            inputWidth = 2,
                            inputHeight = 2,
                            outputWidth = 4,
                            outputHeight = 4
                        )
                    )
                }

                override fun close() = Unit
            }
        }
    }

    private class RecordingNativeSessionBridge(
        private val returnedBytes: ByteArray
    ) : NativeSessionBridge {
        val sentOutputFormats: MutableList<String> = Collections.synchronizedList(mutableListOf())

        override fun requestConnection(host: String, port: Int, peerPubKeyB64: String): String =
            peerPubKeyB64.ifEmpty { "learned-pubkey" }

        override fun openDistributedSession(host: String, port: Int, peerPubKeyB64: String): Long = 42L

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
        ): Boolean {
            sentOutputFormats.add(outputFormat)
            return true
        }

        override fun receiveDistributedResult(
            handle: Long,
            progressListener: NCNNEngine.DistributedProgressListener
        ): ByteArray = returnedBytes

        override fun cancelDistributedTask(handle: Long): Boolean = true
        override fun closeDistributedSession(handle: Long) = Unit
        override fun getLastError(): String? = null
        override fun refreshPeerCapabilities() = Unit
    }

    private companion object {
        private const val TEST_MODEL_NAME = "Real-ESRGANv3-anime-x2"
    }
}
