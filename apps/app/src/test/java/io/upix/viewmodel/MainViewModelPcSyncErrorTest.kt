package io.upix.viewmodel

import android.content.Context
import android.net.Uri
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.model.ModelLibraryEntry
import io.upix.data.model.RemoteEndpoint
import io.upix.data.repository.AppSettingsRepository
import io.upix.data.repository.BatchOutputRepository
import io.upix.data.repository.DeviceRepository
import io.upix.data.repository.ImageProcessingSession
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.network.CoordinatorClient
import io.upix.util.StringProvider
import java.io.File
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class MainViewModelPcSyncErrorTest {
    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    @Test
    fun failedUploadAndDownloadPopulatePcSyncErrorsAndClearRemovesThem() =
        runTest(mainDispatcherRule.testDispatcher) {
            val appContext = RuntimeEnvironment.getApplication()
            val logRepository = LogRepository()
            val deviceRepository = DeviceRepository(logRepository)
            val ioDispatcher = StandardTestDispatcher(testScheduler)
            val viewModel = makeViewModel(appContext, logRepository, deviceRepository, ioDispatcher)

            backgroundScope.launch { viewModel.uiState.collect {} }
            advanceUntilIdle()

            val localModel = ModelInfo(
                name = "AnimeSharp-x4",
                paramPath = "/tmp/AnimeSharp-x4.param",
                binPath = "/tmp/AnimeSharp-x4.bin",
                scaleFactor = 4,
                totalSize = 1024L
            )
            viewModel.uploadModelToPc(localModel)
            advanceUntilIdle()

            val uploadError = viewModel.uiState.value.pcSyncErrors["AnimeSharp-x4"]
            assertNotNull(uploadError)
            assertTrue(uploadError!!.isNotBlank())
            assertFalse("AnimeSharp-x4" in viewModel.uiState.value.uploadingToPc)

            val remoteEntry = ModelLibraryEntry(
                name = "RemoteOnly-x2",
                scaleFactor = 2,
                totalSize = 2048L,
                onPhone = false,
                onPc = true,
                localModel = null
            )
            viewModel.downloadModelFromPc(remoteEntry)
            advanceUntilIdle()

            val downloadError = viewModel.uiState.value.pcSyncErrors["RemoteOnly-x2"]
            assertNotNull(downloadError)
            assertTrue(downloadError!!.isNotBlank())
            assertFalse("RemoteOnly-x2" in viewModel.uiState.value.downloadingFromPc)

            viewModel.clearPcSyncError("AnimeSharp-x4")
            advanceUntilIdle()
            assertNull(viewModel.uiState.value.pcSyncErrors["AnimeSharp-x4"])
            assertNotNull(viewModel.uiState.value.pcSyncErrors["RemoteOnly-x2"])
        }

    @Test
    fun autoUploadFailureSurfacesSnackbarMessageAndDisconnectClearsStaleSyncErrors() =
        runTest(mainDispatcherRule.testDispatcher) {
            val appContext = RuntimeEnvironment.getApplication()
            val logRepository = LogRepository()
            val deviceRepository = DeviceRepository(logRepository)
            val ioDispatcher = StandardTestDispatcher(testScheduler)
            val viewModel = makeViewModel(appContext, logRepository, deviceRepository, ioDispatcher)

            backgroundScope.launch { viewModel.uiState.collect {} }
            deviceRepository.setConnected(
                RemoteEndpoint(
                    host = "192.168.1.24",
                    port = 9000,
                    fingerprint = "0123456789ABCDEF"
                )
            )
            advanceUntilIdle()

            val localModel = ModelInfo(
                name = "Real-ESRGANv3-anime-x4",
                paramPath = "/tmp/anime.param",
                binPath = "/tmp/anime.bin",
                scaleFactor = 4,
                totalSize = 1024L
            )
            viewModel.uploadModelToPcInternal(localModel, fromAutoUpload = true)
            advanceUntilIdle()

            assertNotNull(viewModel.uiState.value.pcSyncErrors["Real-ESRGANv3-anime-x4"])
            val snackbarMessage = viewModel.uiState.value.autoUploadErrorMessage
            assertNotNull(snackbarMessage)
            assertTrue(snackbarMessage!!.contains("Real-ESRGANv3-anime-x4"))

            viewModel.clearAutoUploadError()
            advanceUntilIdle()
            assertNull(viewModel.uiState.value.autoUploadErrorMessage)

            // Disconnecting PC clears all stale PC sync errors.
            deviceRepository.setDisconnected()
            advanceUntilIdle()
            assertEquals(emptyMap<String, String>(), viewModel.uiState.value.pcSyncErrors)
        }

    private fun makeViewModel(
        appContext: Context,
        logRepository: LogRepository,
        deviceRepository: DeviceRepository,
        ioDispatcher: kotlinx.coroutines.CoroutineDispatcher
    ): MainViewModel {
        val tempDir = File(appContext.cacheDir, "pc-sync-error-test-${System.nanoTime()}").apply {
            mkdirs()
        }
        val modelProvider = object : ModelProvider {
            private val _models = MutableStateFlow<List<ModelInfo>>(emptyList())
            override val models: StateFlow<List<ModelInfo>> = _models.asStateFlow()
            override fun getModelByName(name: String): ModelInfo? = null
            override fun modelDirectoryPath(): String = tempDir.absolutePath
            override suspend fun refreshModels() = Unit
            override suspend fun importModels(inputUris: List<Uri>): ModelImportResult = ModelImportResult()
            override suspend fun deleteModel(modelInfo: ModelInfo) = Unit
        }
        val imageStore = object : ImageProcessingStore {
            override fun openSession(
                modelName: String,
                modelBasePath: String,
                preferGpu: Boolean
            ): ImageProcessingSession? = null
        }
        return MainViewModel(
            modelRepository = modelProvider,
            deviceRepository = deviceRepository,
            logRepository = logRepository,
            stringProvider = StringProvider { resId, formatArgs ->
                appContext.getString(resId, *formatArgs)
            },
            batchOutputRepository = BatchOutputRepository(appContext),
            coordinatorClient = CoordinatorClient(appContext, logRepository),
            nativeImageProcessingRepository = imageStore,
            appSettingsRepository = AppSettingsRepository(appContext),
            modelsDirectory = { tempDir },
            ioDispatcher = ioDispatcher
        )
    }
}
