package io.upix

import android.net.Uri
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.repository.AppSettingsRepository
import io.upix.data.repository.BatchOutputRepository
import io.upix.data.repository.DeviceRepository
import io.upix.data.repository.EncoderSettings
import io.upix.data.repository.ImageProcessingSession
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.network.CoordinatorClient
import io.upix.ui.screens.home.needsModelSetup
import io.upix.util.StringProvider
import io.upix.viewmodel.MainDispatcherRule
import io.upix.viewmodel.MainUiState
import io.upix.viewmodel.MainViewModel
import java.io.File
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class ModelSetupGuidanceTest {
    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    private val sampleModel = ModelInfo(
        name = "Real-ESRGANv3-anime-x2",
        paramPath = "/tmp/models/Real-ESRGANv3-anime-x2.param",
        binPath = "/tmp/models/Real-ESRGANv3-anime-x2.bin",
        scaleFactor = 2,
        totalSize = 1_500_000L
    )

    @Test
    fun needsModelSetupOnlyWhenSelectedModelIsNullAndNoLocalModelsExist() {
        assertTrue(needsModelSetup(selectedModel = null, hasLocalModels = false))
        assertFalse(needsModelSetup(selectedModel = null, hasLocalModels = true))
        assertFalse(needsModelSetup(selectedModel = sampleModel, hasLocalModels = true))
    }

    @Test
    fun startPreconditionOpensModelDownloadWhenNoLocalModelsExist() {
        val stateWithImage = MainUiState(
            models = emptyList(),
            selectedModel = null,
            selectedImagePath = "content://images/1.png"
        )
        val stateWithoutImage = MainUiState(
            models = emptyList(),
            selectedModel = null,
            selectedImagePath = null
        )

        assertEquals(StartPrecondition.OPEN_MODEL_DOWNLOAD, resolveStartPrecondition(stateWithImage))
        assertEquals(StartPrecondition.OPEN_MODEL_DOWNLOAD, resolveStartPrecondition(stateWithoutImage))
    }

    @Test
    fun startPreconditionDistinguishesMissingImageAndMissingModelWhenModelsExist() {
        assertEquals(
            StartPrecondition.NEED_IMAGE,
            resolveStartPrecondition(
                MainUiState(
                    models = listOf(sampleModel),
                    selectedModel = sampleModel,
                    selectedImagePath = null
                )
            )
        )
        assertEquals(
            StartPrecondition.NEED_MODEL,
            resolveStartPrecondition(
                MainUiState(
                    models = listOf(sampleModel),
                    selectedModel = null,
                    selectedImagePath = "content://images/1.png"
                )
            )
        )
        assertEquals(
            StartPrecondition.NEED_IMAGE_AND_MODEL,
            resolveStartPrecondition(
                MainUiState(
                    models = listOf(sampleModel),
                    selectedModel = null,
                    selectedImagePath = null
                )
            )
        )
        assertEquals(
            StartPrecondition.READY,
            resolveStartPrecondition(
                MainUiState(
                    models = listOf(sampleModel),
                    selectedModel = sampleModel,
                    selectedImagePath = "content://images/1.png"
                )
            )
        )
    }

    @Test
    fun mainViewModelAutoSelectsFirstInstalledModelAfterEmptyStart() =
        runTest(mainDispatcherRule.testDispatcher) {
            val appContext = RuntimeEnvironment.getApplication()
            val logRepository = LogRepository()
            val modelProvider = MutableFakeModelProvider()
            val viewModel = MainViewModel(
                modelRepository = modelProvider,
                deviceRepository = DeviceRepository(logRepository),
                logRepository = logRepository,
                stringProvider = StringProvider { resId, formatArgs ->
                    appContext.getString(resId, *formatArgs)
                },
                batchOutputRepository = BatchOutputRepository(appContext),
                coordinatorClient = CoordinatorClient(appContext, logRepository),
                nativeImageProcessingRepository = NoOpImageProcessingStore(),
                appSettingsRepository = AppSettingsRepository(appContext),
                modelsDirectory = { File("/tmp/upix-test-models") },
                ioDispatcher = mainDispatcherRule.testDispatcher
            )

            backgroundScope.launch {
                viewModel.uiState.collect {}
            }
            advanceUntilIdle()

            assertTrue(viewModel.uiState.value.models.isEmpty())
            assertNull(viewModel.uiState.value.selectedModel)

            modelProvider.emitModels(listOf(sampleModel))
            advanceUntilIdle()

            assertEquals(listOf(sampleModel), viewModel.uiState.value.models)
            assertEquals(sampleModel, viewModel.uiState.value.selectedModel)
        }

    private class MutableFakeModelProvider : ModelProvider {
        private val _models = MutableStateFlow<List<ModelInfo>>(emptyList())
        override val models: StateFlow<List<ModelInfo>> = _models.asStateFlow()

        fun emitModels(newModels: List<ModelInfo>) {
            _models.value = newModels
        }

        override fun getModelByName(name: String): ModelInfo? =
            _models.value.firstOrNull { it.name == name }

        override fun modelDirectoryPath(): String = "/tmp/upix-test-models"

        override suspend fun refreshModels() = Unit

        override suspend fun importModels(inputUris: List<Uri>): ModelImportResult =
            ModelImportResult()

        override suspend fun deleteModel(modelInfo: ModelInfo) = Unit
    }

    private class NoOpImageProcessingStore : ImageProcessingStore {
        override fun openSession(
            modelName: String,
            modelBasePath: String,
            preferGpu: Boolean
        ): ImageProcessingSession? = null

        override fun updateEncoderSettings(settings: EncoderSettings) = Unit
    }
}
