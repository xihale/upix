package io.upix.viewmodel

import android.net.Uri
import com.sun.net.httpserver.HttpServer
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.repository.AppSettingsRepository
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.ModelReleaseRepository
import io.upix.data.repository.ModelSource
import io.upix.util.StringProvider
import java.io.File
import java.net.InetSocketAddress
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@RunWith(RobolectricTestRunner::class)
class ModelsViewModelTest {
    @get:Rule
    val mainDispatcherRule = MainDispatcherRule()

    @Test
    fun selectModelSourcePersistsAndRefreshesFromChosenMirror() {
        val context = RuntimeEnvironment.getApplication()
        val settings = AppSettingsRepository(context)
        settings.saveModelSource(ModelSource.HUGGING_FACE)

        val requestedPaths = mutableListOf<String>()
        val manifest = """
            {"version": 1, "models": [
              {"name": "demo-x2", "scale": 2, "size_bytes": 100,
               "sha256": "aa", "url": "https://github.com/xihale/upix/releases/download/models/demo-x2.zip"}
            ]}
        """.trimIndent().toByteArray()
        val server = HttpServer.create(InetSocketAddress(0), 0)
        server.createContext("/") { exchange ->
            requestedPaths += exchange.requestURI.path
            exchange.sendResponseHeaders(200, manifest.size.toLong())
            exchange.responseBody.use { it.write(manifest) }
        }
        server.start()
        val port = server.address.port

        val releaseRepo = ModelReleaseRepository(LogRepository()) { source ->
            "http://127.0.0.1:$port/${source.id}"
        }
        val modelsDir = File.createTempFile("vm-models", "").let { it.delete(); it.apply { mkdirs() } }
        val viewModel = ModelsViewModel(
            modelRepository = StubModelProvider(modelsDir),
            modelReleaseRepository = releaseRepo,
            appSettingsRepository = settings,
            logRepository = LogRepository(),
            stringProvider = StringProvider { resId, _ -> "res:$resId" },
            modelsDirectoryProvider = { modelsDir }
        )

        assertEquals(ModelSource.HUGGING_FACE, viewModel.uiState.value.selectedSource)

        viewModel.selectModelSource(ModelSource.GITHUB)
        mainDispatcherRule.testDispatcher.scheduler.advanceUntilIdle()
        // Wait briefly for Dispatchers.IO HTTP call to complete and deliver result to Main.
        val deadline = System.nanoTime() + 5_000_000_000L
        while (viewModel.uiState.value.isLoadingRemote && System.nanoTime() < deadline) {
            Thread.sleep(20)
            mainDispatcherRule.testDispatcher.scheduler.advanceUntilIdle()
        }

        server.stop(0)
        assertEquals(ModelSource.GITHUB, viewModel.uiState.value.selectedSource)
        assertEquals(ModelSource.GITHUB, settings.loadModelSource())
        assertEquals(listOf("/github/manifest.json"), requestedPaths)
        assertEquals(listOf("demo-x2"), viewModel.uiState.value.remoteModels.map { it.name })
    }

    private class StubModelProvider(private val dir: File) : ModelProvider {
        private val _models = MutableStateFlow<List<ModelInfo>>(emptyList())
        override val models: StateFlow<List<ModelInfo>> = _models.asStateFlow()
        override fun modelDirectoryPath(): String = dir.absolutePath
        override suspend fun refreshModels() {}
        override suspend fun importModels(inputUris: List<Uri>): ModelImportResult =
            ModelImportResult()
        override suspend fun deleteModel(modelInfo: ModelInfo) {}
        override fun getModelByName(name: String): ModelInfo? = null
    }
}
