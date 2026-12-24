package io.upix.viewmodel

import android.content.Context
import android.content.ContextWrapper
import android.content.SharedPreferences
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
import io.upix.data.repository.QualityEnhancementSettings
import io.upix.network.CoordinatorClient
import io.upix.util.StringProvider
import java.io.File
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.TestCoroutineScheduler
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class MainViewModelStartupTest {
    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    @Test
    fun startupDefersModelDirectoryAndEncoderSettingsOffConstructorAndUiCollection() =
        runTest(mainDispatcherRule.testDispatcher) {
            val persisted = EncoderSettings(quality = 72, pngLevel = 5, avifSpeed = 4)
            val appContext = RuntimeEnvironment.getApplication()
            val trackedPrefs = TrackedAppSettingsContext(appContext, persisted)
            val appSettingsRepository = AppSettingsRepository(trackedPrefs)
            val modelProvider = FakeModelProvider("/tmp/upix-test-models")
            val imageStore = FakeImageProcessingStore()
            val ioDispatcher = StandardTestDispatcher(TestCoroutineScheduler())

            assertEquals(0, trackedPrefs.getSharedPreferencesCalls)

            val viewModel = makeViewModel(
                appContext = appContext,
                modelProvider = modelProvider,
                imageStore = imageStore,
                appSettingsRepository = appSettingsRepository,
                ioDispatcher = ioDispatcher
            )

            backgroundScope.launch {
                viewModel.uiState.collect {}
            }
            testScheduler.runCurrent()

            assertEquals(0, trackedPrefs.getSharedPreferencesCalls)
            assertEquals(0, trackedPrefs.loadEncoderStringCalls)
            assertEquals(0, modelProvider.modelDirectoryPathCalls)
            assertEquals(0, modelProvider.refreshModelsCalls)
            assertEquals("", viewModel.uiState.value.modelDirectoryPath)
            assertEquals(EncoderSettings(), viewModel.encoderSettings.value)

            ioDispatcher.scheduler.advanceUntilIdle()
            advanceUntilIdle()

            assertEquals(1, trackedPrefs.loadEncoderStringCalls)
            assertEquals(1, modelProvider.modelDirectoryPathCalls)
            assertEquals(1, modelProvider.refreshModelsCalls)
            assertEquals("/tmp/upix-test-models", viewModel.uiState.value.modelDirectoryPath)
            assertEquals(persisted, viewModel.encoderSettings.value)
            assertEquals(persisted, imageStore.lastEncoderSettings)
        }

    @Test
    fun userEncoderSettingsBeforeIoCompletesAreNotOverwrittenByStalePersistedSettings() =
        runTest(mainDispatcherRule.testDispatcher) {
            val stalePersisted = EncoderSettings(quality = 55, pngLevel = 2, avifSpeed = 9)
            val userCustom = EncoderSettings(quality = 88, pngLevel = 9, avifSpeed = 1)
            val appContext = RuntimeEnvironment.getApplication()
            val trackedPrefs = TrackedAppSettingsContext(appContext, stalePersisted)
            val appSettingsRepository = AppSettingsRepository(trackedPrefs)
            val modelProvider = FakeModelProvider("/tmp/upix-test-models")
            val imageStore = FakeImageProcessingStore()
            val ioDispatcher = StandardTestDispatcher(TestCoroutineScheduler())

            val viewModel = makeViewModel(
                appContext = appContext,
                modelProvider = modelProvider,
                imageStore = imageStore,
                appSettingsRepository = appSettingsRepository,
                ioDispatcher = ioDispatcher
            )

            viewModel.setEncoderSettings(userCustom)
            assertEquals(userCustom, viewModel.encoderSettings.value)
            assertEquals(userCustom, imageStore.lastEncoderSettings)

            ioDispatcher.scheduler.advanceUntilIdle()
            advanceUntilIdle()

            assertEquals(1, trackedPrefs.loadEncoderStringCalls)
            assertEquals(userCustom, viewModel.encoderSettings.value)
            assertEquals(userCustom, imageStore.lastEncoderSettings)
        }

    @Test
    fun startupDefersAndSyncsQualityEnhancementSettingsAndPreservesEarlyUserToggle() =
        runTest(mainDispatcherRule.testDispatcher) {
            val persistedQuality = QualityEnhancementSettings(ttaMode = true, doubleUpscale = false)
            val appContext = RuntimeEnvironment.getApplication()
            val trackedPrefs = TrackedAppSettingsContext(
                base = appContext,
                persistedSettings = EncoderSettings(),
                persistedQualitySettings = persistedQuality
            )
            val appSettingsRepository = AppSettingsRepository(trackedPrefs)
            val modelProvider = FakeModelProvider("/tmp/upix-test-models")
            val imageStore = FakeImageProcessingStore()
            val ioDispatcher = StandardTestDispatcher(TestCoroutineScheduler())

            val viewModel = makeViewModel(
                appContext = appContext,
                modelProvider = modelProvider,
                imageStore = imageStore,
                appSettingsRepository = appSettingsRepository,
                ioDispatcher = ioDispatcher
            )

            assertEquals(QualityEnhancementSettings(), viewModel.qualityEnhancementSettings.value)
            assertEquals(0, trackedPrefs.loadQualityStringCalls)

            ioDispatcher.scheduler.advanceUntilIdle()
            advanceUntilIdle()

            assertEquals(1, trackedPrefs.loadQualityStringCalls)
            assertEquals(persistedQuality, viewModel.qualityEnhancementSettings.value)
            assertEquals(persistedQuality, imageStore.lastQualityEnhancementSettings)

            // Early user toggle before IO completes must not be overwritten by stale disk value.
            val stalePrefs = TrackedAppSettingsContext(
                base = appContext,
                persistedSettings = EncoderSettings(),
                persistedQualitySettings = QualityEnhancementSettings(ttaMode = false, doubleUpscale = false)
            )
            val raceImageStore = FakeImageProcessingStore()
            val raceIoDispatcher = StandardTestDispatcher(TestCoroutineScheduler())
            val raceViewModel = makeViewModel(
                appContext = appContext,
                modelProvider = FakeModelProvider("/tmp/upix-test-models"),
                imageStore = raceImageStore,
                appSettingsRepository = AppSettingsRepository(stalePrefs),
                ioDispatcher = raceIoDispatcher
            )

            raceViewModel.setTtaMode(true)
            raceViewModel.setDoubleUpscale(true)
            val expected = QualityEnhancementSettings(ttaMode = true, doubleUpscale = true)
            assertEquals(expected, raceViewModel.qualityEnhancementSettings.value)
            assertEquals(expected, raceImageStore.lastQualityEnhancementSettings)

            raceIoDispatcher.scheduler.advanceUntilIdle()
            advanceUntilIdle()

            assertEquals(1, stalePrefs.loadQualityStringCalls)
            assertEquals(expected, raceViewModel.qualityEnhancementSettings.value)
            assertEquals(expected, raceImageStore.lastQualityEnhancementSettings)
        }

    private fun makeViewModel(
        appContext: Context,
        modelProvider: ModelProvider,
        imageStore: ImageProcessingStore,
        appSettingsRepository: AppSettingsRepository,
        ioDispatcher: kotlinx.coroutines.CoroutineDispatcher
    ): MainViewModel {
        val logRepository = LogRepository()
        return MainViewModel(
            modelRepository = modelProvider,
            deviceRepository = DeviceRepository(logRepository),
            logRepository = logRepository,
            stringProvider = StringProvider { resId, formatArgs ->
                appContext.getString(resId, *formatArgs)
            },
            batchOutputRepository = BatchOutputRepository(appContext),
            coordinatorClient = CoordinatorClient(appContext, logRepository),
            nativeImageProcessingRepository = imageStore,
            appSettingsRepository = appSettingsRepository,
            modelsDirectory = { File(modelProvider.modelDirectoryPath()) },
            ioDispatcher = ioDispatcher
        )
    }

    private class FakeModelProvider(
        private val directoryPath: String
    ) : ModelProvider {
        private val _models = MutableStateFlow<List<ModelInfo>>(emptyList())
        override val models: StateFlow<List<ModelInfo>> = _models.asStateFlow()

        var modelDirectoryPathCalls = 0
            private set
        var refreshModelsCalls = 0
            private set

        override fun getModelByName(name: String): ModelInfo? = null

        override fun modelDirectoryPath(): String {
            modelDirectoryPathCalls += 1
            return directoryPath
        }

        override suspend fun refreshModels() {
            refreshModelsCalls += 1
        }

        override suspend fun importModels(inputUris: List<Uri>): ModelImportResult =
            ModelImportResult()

        override suspend fun deleteModel(modelInfo: ModelInfo) = Unit
    }

    private class FakeImageProcessingStore : ImageProcessingStore {
        var lastEncoderSettings: EncoderSettings? = null
            private set
        var lastQualityEnhancementSettings: QualityEnhancementSettings? = null
            private set

        override fun openSession(
            modelName: String,
            modelBasePath: String,
            preferGpu: Boolean
        ): ImageProcessingSession? = null

        override fun updateEncoderSettings(settings: EncoderSettings) {
            lastEncoderSettings = settings
        }

        override fun updateQualityEnhancementSettings(settings: QualityEnhancementSettings) {
            lastQualityEnhancementSettings = settings
        }
    }

    private class TrackedAppSettingsContext(
        base: Context,
        persistedSettings: EncoderSettings,
        persistedQualitySettings: QualityEnhancementSettings? = null
    ) : ContextWrapper(base) {
        var getSharedPreferencesCalls = 0
            private set
        var loadEncoderStringCalls = 0
            private set
        var loadQualityStringCalls = 0
            private set

        private val rawPrefs: SharedPreferences = base
            .getSharedPreferences("upix_settings_startup_test_${System.nanoTime()}", Context.MODE_PRIVATE)
            .apply {
                edit().apply {
                    putString(
                        "encoder_settings",
                        testJson.encodeToString(persistedSettings)
                    )
                    if (persistedQualitySettings != null) {
                        putString(
                            "quality_enhancement_settings",
                            testJson.encodeToString(persistedQualitySettings)
                        )
                    }
                }.commit()
            }

        private val trackedPrefs = object : SharedPreferences by rawPrefs {
            override fun getString(key: String?, defValue: String?): String? {
                if (key == "encoder_settings") {
                    loadEncoderStringCalls += 1
                } else if (key == "quality_enhancement_settings") {
                    loadQualityStringCalls += 1
                }
                return rawPrefs.getString(key, defValue)
            }
        }

        override fun getApplicationContext(): Context = this

        override fun getSharedPreferences(name: String?, mode: Int): SharedPreferences {
            getSharedPreferencesCalls += 1
            return trackedPrefs
        }

        private companion object {
            val testJson = Json { encodeDefaults = true }
        }
    }
}
