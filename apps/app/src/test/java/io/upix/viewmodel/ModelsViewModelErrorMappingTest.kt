package io.upix.viewmodel

import android.content.res.Configuration
import android.net.Uri
import io.upix.R
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.model.RemoteModel
import io.upix.data.repository.AppSettingsRepository
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.ModelReleaseException
import io.upix.data.repository.ModelReleaseFailureReason
import io.upix.data.repository.ModelReleaseRepository
import io.upix.data.repository.ModelSource
import io.upix.util.StringProvider
import java.io.File
import java.util.Locale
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
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@OptIn(ExperimentalCoroutinesApi::class)
@RunWith(RobolectricTestRunner::class)
class ModelsViewModelErrorMappingTest {

    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    private val sampleRemoteModel = RemoteModel(
        name = "Real-ESRGANv3-anime-x2",
        scale = 2,
        sizeBytes = 1_500_000L,
        sha256 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        url = "https://github.com/xihale/upix/releases/download/models/Real-ESRGANv3-anime-x2.zip"
    )

    private fun stringProviderFor(locale: Locale): StringProvider {
        val baseContext = RuntimeEnvironment.getApplication()
        val config = Configuration(baseContext.resources.configuration).apply {
            setLocale(locale)
        }
        val localizedContext = baseContext.createConfigurationContext(config)
        return StringProvider { resId, formatArgs ->
            localizedContext.getString(resId, *formatArgs)
        }
    }

    @Test
    fun catalogErrorsMapToLocalizedCopyWithoutLeakingUrlsOrRawExceptions_enAndZh() =
        runTest(mainDispatcherRule.testDispatcher) {
            for (locale in listOf(Locale.US, Locale.SIMPLIFIED_CHINESE)) {
                val strings = stringProviderFor(locale)
                val logRepository = LogRepository()
                val fakeRepo = FakeModelReleaseRepository(logRepository)
                val viewModel = ModelsViewModel(
                    modelRepository = NoOpModelProvider(),
                    modelReleaseRepository = fakeRepo,
                    appSettingsRepository = AppSettingsRepository(RuntimeEnvironment.getApplication()),
                    logRepository = logRepository,
                    stringProvider = strings,
                    modelsDirectoryProvider = { File("/tmp/upix-test-models") }
                )

                val httpUrl = "https://github.com/xihale/upix/releases/download/models/manifest.json"
                fakeRepo.nextFetchResult = Result.failure(
                    ModelReleaseException(
                        reason = ModelReleaseFailureReason.HTTP_STATUS,
                        httpStatus = 404,
                        diagnosticMessage = "HTTP 404 for $httpUrl"
                    )
                )
                viewModel.refreshRemoteModels()
                advanceUntilIdle()

                val httpError = viewModel.uiState.value.remoteError
                assertEquals(strings.getString(R.string.models_remote_error_http, 404), httpError)
                assertFalse(httpError!!.contains("github.com"))

                fakeRepo.nextFetchResult = Result.failure(
                    RuntimeException("java.io.IOException: raw stack detail /data/user/0/io.upix")
                )
                viewModel.refreshRemoteModels()
                advanceUntilIdle()

                val unexpectedError = viewModel.uiState.value.remoteError
                assertEquals(strings.getString(R.string.models_remote_error), unexpectedError)
                assertFalse(unexpectedError!!.contains("/data/user"))
                assertTrue(
                    "full diagnostic details must remain in LogRepository",
                    logRepository.logs.value.any { it.message.contains("HTTP 404 for $httpUrl") }
                )
            }
        }

    @Test
    fun downloadErrorsMapHttp404ChecksumArchiveAndStorage_enAndZh() =
        runTest(mainDispatcherRule.testDispatcher) {
            val cases = listOf(
                Triple(
                    ModelReleaseException(
                        reason = ModelReleaseFailureReason.HTTP_STATUS,
                        httpStatus = 404,
                        diagnosticMessage = "HTTP 404 for https://github.com/xihale/upix/model.zip"
                    ),
                    R.string.models_download_error_http,
                    arrayOf<Any>(404)
                ),
                Triple(
                    ModelReleaseException(
                        reason = ModelReleaseFailureReason.CHECKSUM_MISMATCH,
                        diagnosticMessage = "sha256 mismatch: expected deadbeef01234567, got cafe89abcdef0123"
                    ),
                    R.string.models_download_error_checksum,
                    emptyArray<Any>()
                ),
                Triple(
                    ModelReleaseException(
                        reason = ModelReleaseFailureReason.INVALID_ARCHIVE,
                        diagnosticMessage = "zip did not contain one .param + one .bin with the same name"
                    ),
                    R.string.models_download_error_archive,
                    emptyArray<Any>()
                ),
                Triple(
                    ModelReleaseException(
                        reason = ModelReleaseFailureReason.STORAGE_ERROR,
                        diagnosticMessage = "cannot create /storage/emulated/0/upix/models"
                    ),
                    R.string.models_download_error_storage,
                    emptyArray<Any>()
                )
            )

            for (locale in listOf(Locale.US, Locale.SIMPLIFIED_CHINESE)) {
                val strings = stringProviderFor(locale)
                for ((exception, expectedResId, formatArgs) in cases) {
                    val logRepository = LogRepository()
                    val fakeRepo = FakeModelReleaseRepository(logRepository).apply {
                        nextDownloadResult = Result.failure(exception)
                    }
                    val viewModel = ModelsViewModel(
                        modelRepository = NoOpModelProvider(),
                        modelReleaseRepository = fakeRepo,
                        appSettingsRepository = AppSettingsRepository(RuntimeEnvironment.getApplication()),
                        logRepository = logRepository,
                        stringProvider = strings,
                        modelsDirectoryProvider = { File("/tmp/upix-test-models") }
                    )

                    viewModel.downloadRemoteModel(sampleRemoteModel)
                    advanceUntilIdle()

                    val downloadState = viewModel.uiState.value.downloads[sampleRemoteModel.name]
                    assertNotNull(downloadState)
                    assertTrue(downloadState!!.failed)
                    val expectedMessage = strings.getString(expectedResId, *formatArgs)
                    assertEquals(expectedMessage, downloadState.errorMessage)
                    val msg = downloadState.errorMessage!!
                    assertFalse("must not leak URL: $msg", msg.contains("https://"))
                    assertFalse("must not leak digest: $msg", msg.contains("deadbeef"))
                    assertFalse("must not leak zip details: $msg", msg.contains(".param"))
                    assertFalse("must not leak filesystem path: $msg", msg.contains("/storage/"))
                    assertTrue(
                        "LogRepository must keep technical diagnostics",
                        logRepository.logs.value.any { it.message.contains(exception.message!!) }
                    )
                }
            }
        }

    private class FakeModelReleaseRepository(
        logRepository: LogRepository
    ) : ModelReleaseRepository(logRepository) {
        var nextFetchResult: Result<List<RemoteModel>> = Result.success(emptyList())
        var nextDownloadResult: Result<String> = Result.success("ok")

        override suspend fun fetchRemoteModels(primarySource: ModelSource): Result<List<RemoteModel>> = nextFetchResult

        override suspend fun downloadModel(
            model: RemoteModel,
            modelsDirectory: File,
            primarySource: ModelSource,
            onProgress: (Long, Long) -> Unit
        ): Result<String> = nextDownloadResult
    }

    private class NoOpModelProvider : ModelProvider {
        private val _models = MutableStateFlow<List<ModelInfo>>(emptyList())
        override val models: StateFlow<List<ModelInfo>> = _models.asStateFlow()
        override fun getModelByName(name: String): ModelInfo? = null
        override fun modelDirectoryPath(): String = "/tmp/upix-test-models"
        override suspend fun refreshModels() = Unit
        override suspend fun importModels(inputUris: List<Uri>): ModelImportResult = ModelImportResult()
        override suspend fun deleteModel(modelInfo: ModelInfo) = Unit
    }
}
