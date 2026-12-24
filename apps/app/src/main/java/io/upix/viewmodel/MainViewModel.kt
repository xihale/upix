package io.upix.viewmodel

import android.net.Uri
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.Stable
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import io.upix.AppContainer
import io.upix.R
import io.upix.data.model.ConnectionState
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import io.upix.data.model.ModelLibraryEntry
import io.upix.data.model.PcModel
import io.upix.data.repository.BatchOutputRepository
import io.upix.data.repository.AppSettingsRepository
import io.upix.data.repository.DeviceRepository
import io.upix.data.repository.EncoderSettings
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.InputSourceSpec
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.OutputImageFormat
import io.upix.data.repository.OutputResizeFilter
import io.upix.data.repository.OutputSizeMode
import io.upix.data.repository.OutputSizingSettings
import io.upix.data.repository.QualityEnhancementSettings
import io.upix.data.repository.MAX_OUTPUT_DIM
import io.upix.data.repository.MAX_OUTPUT_SCALE
import io.upix.data.repository.sanitizeModelName
import io.upix.nativelib.NativeCapabilities
import io.upix.nativelib.PeerCapabilities
import io.upix.network.CoordinatorClient
import io.upix.util.StringProvider
import java.io.File
import java.util.Locale
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.flow.updateAndGet
import kotlinx.coroutines.launch

// List/Set fields are treated as immutable by convention (never mutated
// after construction), which keeps the state skippable for Compose.
@Immutable
data class MainUiState(
    val models: List<ModelInfo> = emptyList(),
    val selectedModel: ModelInfo? = null,
    val selectedInputSources: List<String> = emptyList(),
    val corruptedInputSources: Set<String> = emptySet(),
    val selectedImagePath: String? = null,
    val selectedOutputDirectoryUri: String? = null,
    val overwriteOriginalImage: Boolean = false,
    val backupOriginalImage: Boolean = true,
    val processNestedFolders: Boolean = true,
    val skipSrMarkedInputs: Boolean = true,
    val outputImageFormat: OutputImageFormat = OutputImageFormat.FOLLOW,
    val outputSizingSettings: OutputSizingSettings = OutputSizingSettings(),
    val qualityEnhancementSettings: QualityEnhancementSettings = QualityEnhancementSettings(),
    /** 本地构建是否带可选 AVIF 编码器（进程内恒定，进 state 便于 UI 消费）。 */
    val avifEncodeCapable: Boolean = false,
    /** 已连接 PC 是否支持 ClientTaskSubmit 自定义尺寸扩展字段。 */
    val peerSupportsCustomSizing: Boolean = false,
    val modelDirectoryPath: String = "",
    val useRemote: Boolean = false,
    /** 合并后的双端模型库（按名称排序，含双端存在标记）。 */
    val library: List<ModelLibraryEntry> = emptyList(),
    /** 正在向 PC 上传的模型名集合。 */
    val uploadingToPc: Set<String> = emptySet(),
    /** 正在从 PC 下载的模型名集合。 */
    val downloadingFromPc: Set<String> = emptySet(),
    /** PC 模型同步失败信息（key = 模型名，value = 错误消息）。 */
    val pcSyncErrors: Map<String, String> = emptyMap(),
    /** 主页选模型触发自动上传失败时的一次性提示（由 HomeScreen SnackbarHost 消费）。 */
    val autoUploadErrorMessage: String? = null
)

// Fused snapshot of PC model sync transfer state and errors so the top-level
// uiState combine stays within the 5-flow typed overload.
private data class PcSyncState(
    val uploadingToPc: Set<String> = emptySet(),
    val downloadingFromPc: Set<String> = emptySet(),
    val pcSyncErrors: Map<String, String> = emptyMap(),
    val autoUploadErrorMessage: String? = null
)

// Fused snapshot of the task-level toggle flows, combined ahead of the main
// uiState combine so it stays within the 5-flow overload.
private data class MainTaskSettings(
    val corruptedInputSources: Set<String>,
    val overwriteOriginalImage: Boolean,
    val backupOriginalImage: Boolean,
    val processNestedFolders: Boolean,
    val skipSrMarkedInputs: Boolean,
    val outputImageFormat: OutputImageFormat,
    val outputSizingSettings: OutputSizingSettings,
    val qualityEnhancementSettings: QualityEnhancementSettings,
    val localAvifEncodeCapable: Boolean,
    val modelDirectoryPath: String
)

// Observable state lives in StateFlow properties; the class itself never
// mutates through public API, so it is safe to mark @Stable.
@Stable
class MainViewModel(
    private val modelRepository: ModelProvider,
    private val deviceRepository: DeviceRepository,
    private val logRepository: LogRepository,
    private val stringProvider: StringProvider,
    private val batchOutputRepository: BatchOutputRepository,
    private val coordinatorClient: CoordinatorClient,
    private val nativeImageProcessingRepository: ImageProcessingStore,
    private val appSettingsRepository: AppSettingsRepository,
    private val modelsDirectory: () -> File,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO
) : ViewModel() {
    private val _selectedModelName = MutableStateFlow<String?>(null)
    private val _pcModels = MutableStateFlow<List<PcModel>>(emptyList())
    private val _uploadingToPc = MutableStateFlow<Set<String>>(emptySet())
    private val _downloadingFromPc = MutableStateFlow<Set<String>>(emptySet())
    private val _pcSyncErrors = MutableStateFlow<Map<String, String>>(emptyMap())
    private val _autoUploadErrorMessage = MutableStateFlow<String?>(null)
    private val _selectedInputSources = MutableStateFlow<List<String>>(emptyList())
    private val _corruptedInputSources = MutableStateFlow<Set<String>>(emptySet())
    private val _selectedOutputDirectoryUri = MutableStateFlow<String?>(null)
    private val _overwriteOriginalImage = MutableStateFlow(false)
    private val _backupOriginalImage = MutableStateFlow(true)
    private val _processNestedFolders = MutableStateFlow(true)
    private val _skipSrMarkedInputs = MutableStateFlow(true)
    private val _outputImageFormat = MutableStateFlow(OutputImageFormat.FOLLOW)
    private val _localAvifEncodeCapable = MutableStateFlow(false)
    private val _modelDirectoryPath = MutableStateFlow("")

    @Volatile
    private var userModifiedEncoderSettings = false

    @Volatile
    private var userModifiedOutputSizingSettings = false

    @Volatile
    private var userModifiedQualityEnhancementSettings = false

    // 高级编码参数：启动时从 AppSettingsRepository 恢复并推送到两个执行端
    //（本地 native / 远程 PC），变更时同路径下发+落盘。独立 StateFlow 暴露，
    // 不进 5 流上限的 uiState combine。
    private val _encoderSettings = MutableStateFlow(EncoderSettings())
    val encoderSettings: StateFlow<EncoderSettings> = _encoderSettings.asStateFlow()

    private val _outputSizingSettings = MutableStateFlow(OutputSizingSettings())
    val outputSizingSettings: StateFlow<OutputSizingSettings> = _outputSizingSettings.asStateFlow()

    private val _qualityEnhancementSettings = MutableStateFlow(QualityEnhancementSettings())
    val qualityEnhancementSettings: StateFlow<QualityEnhancementSettings> =
        _qualityEnhancementSettings.asStateFlow()

    private fun pushEncoderSettings(settings: EncoderSettings) {
        nativeImageProcessingRepository.updateEncoderSettings(settings)
        coordinatorClient.updateEncoderSettings(settings)
    }

    private fun pushOutputSizingSettings(settings: OutputSizingSettings) {
        nativeImageProcessingRepository.updateOutputSizingSettings(settings)
        coordinatorClient.updateOutputSizingSettings(settings)
    }

    private fun pushQualityEnhancementSettings(settings: QualityEnhancementSettings) {
        nativeImageProcessingRepository.updateQualityEnhancementSettings(settings)
    }

    /** 高级编码参数：持久化并推送到本地/远程两个执行端。 */
    fun setEncoderSettings(settings: EncoderSettings) {
        userModifiedEncoderSettings = true
        _encoderSettings.value = settings
        appSettingsRepository.saveEncoderSettings(settings)
        pushEncoderSettings(settings)
    }

    /** 输出尺寸参数：持久化并推送到本地/远程两个执行端。 */
    fun setOutputSizingSettings(settings: OutputSizingSettings) {
        userModifiedOutputSizingSettings = true
        _outputSizingSettings.value = settings
        appSettingsRepository.saveOutputSizingSettings(settings)
        pushOutputSizingSettings(settings)
    }

    /** 本地画质增强参数（TTA / 双轮超分）：持久化并推送到本地执行端。 */
    fun setQualityEnhancementSettings(settings: QualityEnhancementSettings) {
        userModifiedQualityEnhancementSettings = true
        _qualityEnhancementSettings.value = settings
        appSettingsRepository.saveQualityEnhancementSettings(settings)
        pushQualityEnhancementSettings(settings)
    }

    fun setTtaMode(enabled: Boolean) {
        val current = _qualityEnhancementSettings.value
        if (current.ttaMode == enabled) return
        setQualityEnhancementSettings(current.copy(ttaMode = enabled))
    }

    fun setDoubleUpscale(enabled: Boolean) {
        val current = _qualityEnhancementSettings.value
        if (current.doubleUpscale == enabled) return
        setQualityEnhancementSettings(current.copy(doubleUpscale = enabled))
    }

    fun setOutputSizeMode(mode: OutputSizeMode) {
        val current = _outputSizingSettings.value
        if (current.mode == mode) return
        setOutputSizingSettings(current.copy(mode = mode))
    }

    fun setOutputScale(scale: Double) {
        val sanitized = if (scale.isFinite()) scale.coerceIn(0.0, MAX_OUTPUT_SCALE) else 0.0
        val current = _outputSizingSettings.value
        setOutputSizingSettings(
            current.copy(
                mode = OutputSizeMode.SCALE,
                outputScale = sanitized
            )
        )
    }

    fun setOutputDimensions(width: Int, height: Int) {
        val sanitizedWidth = width.coerceIn(0, MAX_OUTPUT_DIM)
        val sanitizedHeight = height.coerceIn(0, MAX_OUTPUT_DIM)
        val current = _outputSizingSettings.value
        setOutputSizingSettings(
            current.copy(
                mode = OutputSizeMode.CUSTOM_PX,
                outputWidth = sanitizedWidth,
                outputHeight = sanitizedHeight
            )
        )
    }

    fun setResizeFilter(filter: OutputResizeFilter) {
        val current = _outputSizingSettings.value
        if (current.resizeFilter == filter) return
        setOutputSizingSettings(current.copy(resizeFilter = filter))
    }

    private val baseUiState = combine(
        modelRepository.models,
        _selectedModelName,
        _selectedInputSources,
        _selectedOutputDirectoryUri,
        deviceRepository.connectionState
    ) { models, selectedModelName, selectedInputSources, selectedOutputDirectoryUri, connectionState ->
        val selectedModel = models.firstOrNull { model ->
            model.name == selectedModelName
        } ?: models.firstOrNull()
        val encodedInputSource = InputSourceSpec.encode(selectedInputSources)
        MainUiState(
            models = models,
            selectedModel = selectedModel,
            selectedInputSources = selectedInputSources,
            selectedImagePath = encodedInputSource,
            selectedOutputDirectoryUri = selectedOutputDirectoryUri,
            useRemote = connectionState == ConnectionState.CONNECTED
        )
    }

    /** 合并后的双端模型库：手机端优先命名，按名称排序。 */
    private val libraryFlow = combine(
        modelRepository.models,
        _pcModels
    ) { models, pcModels ->
        data class Merge(var phone: ModelInfo? = null, var pc: PcModel? = null)
        val merged = linkedMapOf<String, Merge>()
        models.forEach { m -> merged.getOrPut(normalizeModelName(m.name)) { Merge() }.phone = m }
        pcModels.forEach { p -> merged.getOrPut(normalizeModelName(p.name)) { Merge() }.pc = p }
        merged.map { (_, pair) ->
            val display = pair.phone?.name ?: pair.pc?.name.orEmpty()
            ModelLibraryEntry(
                name = display,
                scaleFactor = pair.phone?.scaleFactor ?: pair.pc?.scaleFactor ?: 2,
                totalSize = pair.phone?.totalSize ?: pair.pc?.totalSize ?: 0L,
                onPhone = pair.phone != null,
                onPc = pair.pc != null,
                localModel = pair.phone
            )
        }.sortedBy { it.name.lowercase(Locale.ROOT) }
    }

    private data class RuntimeCapabilitiesSnapshot(
        val skipSrMarkedInputs: Boolean,
        val localAvifEncodeCapable: Boolean,
        val modelDirectoryPath: String,
        val outputSizingSettings: OutputSizingSettings,
        val qualityEnhancementSettings: QualityEnhancementSettings
    )

    private val runtimeCapabilities = combine(
        _skipSrMarkedInputs,
        _localAvifEncodeCapable,
        _modelDirectoryPath,
        _outputSizingSettings,
        _qualityEnhancementSettings
    ) { skipSrMarkedInputs, localAvifEncodeCapable, modelDirectoryPath, outputSizingSettings, qualityEnhancementSettings ->
        RuntimeCapabilitiesSnapshot(
            skipSrMarkedInputs = skipSrMarkedInputs,
            localAvifEncodeCapable = localAvifEncodeCapable,
            modelDirectoryPath = modelDirectoryPath,
            outputSizingSettings = outputSizingSettings,
            qualityEnhancementSettings = qualityEnhancementSettings
        )
    }

    private val taskSettings = combine(
        _corruptedInputSources,
        _overwriteOriginalImage,
        _backupOriginalImage,
        _processNestedFolders,
        _outputImageFormat
    ) { corruptedInputSources, overwriteOriginalImage, backupOriginalImage, processNestedFolders, outputImageFormat ->
        // skipSrMarkedInputs / localAvifEncodeCapable / modelDirectoryPath / outputSizingSettings / qualityEnhancementSettings 由下一级 combine 填入（5 流上限），占位值不外泄。
        MainTaskSettings(
            corruptedInputSources = corruptedInputSources,
            overwriteOriginalImage = overwriteOriginalImage,
            backupOriginalImage = backupOriginalImage,
            processNestedFolders = processNestedFolders,
            skipSrMarkedInputs = true,
            outputImageFormat = outputImageFormat,
            outputSizingSettings = OutputSizingSettings(),
            qualityEnhancementSettings = QualityEnhancementSettings(),
            localAvifEncodeCapable = false,
            modelDirectoryPath = ""
        )
    }.combine(runtimeCapabilities) { settings, caps ->
        settings.copy(
            skipSrMarkedInputs = caps.skipSrMarkedInputs,
            localAvifEncodeCapable = caps.localAvifEncodeCapable,
            modelDirectoryPath = caps.modelDirectoryPath,
            outputSizingSettings = caps.outputSizingSettings,
            qualityEnhancementSettings = caps.qualityEnhancementSettings
        )
    }

    private val pcSyncState = combine(
        _uploadingToPc,
        _downloadingFromPc,
        _pcSyncErrors,
        _autoUploadErrorMessage
    ) { uploading, downloading, syncErrors, autoUploadError ->
        PcSyncState(
            uploadingToPc = uploading,
            downloadingFromPc = downloading,
            pcSyncErrors = syncErrors,
            autoUploadErrorMessage = autoUploadError
        )
    }

    val uiState: StateFlow<MainUiState> = combine(
        baseUiState,
        taskSettings,
        libraryFlow,
        pcSyncState
    ) { state, settings, library, pcSync ->
        state.copy(
            corruptedInputSources = settings.corruptedInputSources,
            overwriteOriginalImage = settings.overwriteOriginalImage,
            backupOriginalImage = settings.backupOriginalImage,
            processNestedFolders = settings.processNestedFolders,
            skipSrMarkedInputs = settings.skipSrMarkedInputs,
            outputImageFormat = settings.outputImageFormat,
            outputSizingSettings = settings.outputSizingSettings,
            qualityEnhancementSettings = settings.qualityEnhancementSettings,
            modelDirectoryPath = settings.modelDirectoryPath,
            // AVIF 输出能力 = 本地构建期编码器 ∥ 已连接 PC 的握手能力位。
            // PeerCapabilities 在配对成功时刷新、断开时清零，且 CONNECTED 翻转
            // 本身就会触发 baseUiState 重算，因此这里直接读值即可保持响应式。
            avifEncodeCapable = settings.localAvifEncodeCapable ||
                (state.useRemote && PeerCapabilities.avifEncode),
            peerSupportsCustomSizing = state.useRemote && PeerCapabilities.customSizing,
            library = library,
            uploadingToPc = pcSync.uploadingToPc,
            downloadingFromPc = pcSync.downloadingFromPc,
            pcSyncErrors = pcSync.pcSyncErrors,
            autoUploadErrorMessage = pcSync.autoUploadErrorMessage
        )
    }.stateIn(
        scope = viewModelScope,
        started = SharingStarted.WhileSubscribed(5_000L),
        initialValue = MainUiState()
    )

    init {
        viewModelScope.launch(ioDispatcher) {
            val persisted = appSettingsRepository.loadEncoderSettings()
            if (!userModifiedEncoderSettings) {
                _encoderSettings.value = persisted
                pushEncoderSettings(persisted)
            }
            val persistedSizing = appSettingsRepository.loadOutputSizingSettings()
            if (!userModifiedOutputSizingSettings) {
                _outputSizingSettings.value = persistedSizing
                pushOutputSizingSettings(persistedSizing)
            }
            val persistedQuality = appSettingsRepository.loadQualityEnhancementSettings()
            if (!userModifiedQualityEnhancementSettings) {
                _qualityEnhancementSettings.value = persistedQuality
                pushQualityEnhancementSettings(persistedQuality)
            }
            _modelDirectoryPath.value = modelRepository.modelDirectoryPath()
            _localAvifEncodeCapable.value = NativeCapabilities.avifEncode
            modelRepository.refreshModels()
            logRepository.info("MainViewModel", "Model initialization finished")
        }

        viewModelScope.launch {
            modelRepository.models.collectLatest { models ->
                if (_selectedModelName.value == null && models.isNotEmpty()) {
                    _selectedModelName.value = models.first().name
                }
            }
        }

        // 连接建立时拉取 PC 模型库；断开时清空，避免残留过期状态。
        viewModelScope.launch {
            deviceRepository.connectionState.collectLatest { state ->
                when (state) {
                    ConnectionState.CONNECTED -> refreshPcModels()
                    else -> {
                        _pcModels.value = emptyList()
                        _uploadingToPc.value = emptySet()
                        _downloadingFromPc.value = emptySet()
                        _pcSyncErrors.value = emptyMap()
                        _autoUploadErrorMessage.value = null
                    }
                }
            }
        }
    }

    fun selectModel(model: ModelInfo) {
        _selectedModelName.value = model.name
        logRepository.info("MainViewModel", "Selected model: ${model.name}")
        // 选择即同步：PC 模型库没有该模型时自动上传，之后远程处理可直接调用。
        maybeAutoUploadToPc(model)
    }

    private fun normalizeModelName(name: String): String =
        name.lowercase(Locale.ROOT).replace('_', '-')

    private fun pcHasModel(name: String): Boolean {
        val key = normalizeModelName(name)
        return _pcModels.value.any { normalizeModelName(it.name) == key }
    }

    private fun maybeAutoUploadToPc(model: ModelInfo) {
        if (deviceRepository.connectionState.value != ConnectionState.CONNECTED) return
        if (!coordinatorClient.isConnected()) return
        if (pcHasModel(model.name)) return
        logRepository.info("MainViewModel", "PC lacks ${model.name}, auto-uploading")
        uploadModelToPcInternal(model, fromAutoUpload = true)
    }

    /** 拉取 PC 模型库元数据（连接后/上传下载完成后调用）。 */
    fun refreshPcModels() {
        viewModelScope.launch {
            val remote = withContext(ioDispatcher) { coordinatorClient.listPCModels() }
            if (remote != null) {
                _pcModels.value = remote
                logRepository.info("MainViewModel", "PC model library: ${remote.size} model(s)")
            } else {
                logRepository.warning("MainViewModel", "Failed to fetch PC model library")
            }
        }
    }

    fun clearPcSyncError(modelName: String) {
        _pcSyncErrors.update { current ->
            if (modelName !in current) current else current - modelName
        }
    }

    fun clearAutoUploadError() {
        _autoUploadErrorMessage.value = null
    }

    /** 上传手机本地模型到 PC 模型库。 */
    fun uploadModelToPc(entry: ModelLibraryEntry) {
        entry.localModel?.let(::uploadModelToPc)
    }

    fun uploadModelToPc(model: ModelInfo) {
        uploadModelToPcInternal(model, fromAutoUpload = false)
    }

    internal fun uploadModelToPcInternal(model: ModelInfo, fromAutoUpload: Boolean) {
        if (model.name in _uploadingToPc.value) return
        _pcSyncErrors.update { it - model.name }
        _uploadingToPc.update { it + model.name }
        viewModelScope.launch {
            val result = withContext(ioDispatcher) { coordinatorClient.uploadModelToPC(model) }
            result
                .onSuccess {
                    _pcSyncErrors.update { it - model.name }
                    logRepository.info("MainViewModel", "Uploaded to PC: ${model.name}")
                }
                .onFailure { throwable ->
                    val reason = throwable.message?.trim().orEmpty()
                        .ifBlank { stringProvider.getString(R.string.remote_error_transfer_failed) }
                    logRepository.error("MainViewModel", "Upload to PC failed (${model.name}): $reason")
                    _pcSyncErrors.update { it + (model.name to reason) }
                    if (fromAutoUpload) {
                        _autoUploadErrorMessage.value = stringProvider.getString(
                            R.string.home_snackbar_auto_upload_failed,
                            model.name,
                            reason
                        )
                    }
                }
            _uploadingToPc.update { it - model.name }
            refreshPcModels()
        }
    }

    /** 从 PC 模型库下载模型到本地模型目录。 */
    fun downloadModelFromPc(entry: ModelLibraryEntry) {
        if (entry.name in _downloadingFromPc.value) return
        _pcSyncErrors.update { it - entry.name }
        _downloadingFromPc.update { it + entry.name }
        viewModelScope.launch {
            // PC 下发的模型名不可信：统一过 sanitizeModelName 再拼本地路径，
            // 阻断路径穿越（与导入/发现扫描同一套命名规则）。
            val safeName = sanitizeModelName(entry.name)
            val directory = File(modelsDirectory(), safeName)
            val result = withContext(ioDispatcher) {
                // 目标目录可能不存在（首次下载该模型），必须先建目录。
                directory.mkdirs()
                coordinatorClient.downloadModelFromPC(
                    name = entry.name,
                    destParamPath = File(directory, "$safeName.param").absolutePath,
                    destBinPath = File(directory, "$safeName.bin").absolutePath
                )
            }
            result
                .onSuccess {
                    _pcSyncErrors.update { it - entry.name }
                    logRepository.info("MainViewModel", "Downloaded from PC: ${entry.name}")
                    modelRepository.refreshModels()
                }
                .onFailure { throwable ->
                    val reason = throwable.message?.trim().orEmpty()
                        .ifBlank { stringProvider.getString(R.string.remote_error_transfer_failed) }
                    logRepository.error("MainViewModel", "Download from PC failed (${entry.name}): $reason")
                    // 清掉半成品文件，避免扫描出残缺模型。
                    directory.deleteRecursively()
                    _pcSyncErrors.update { it + (entry.name to reason) }
                }
            _downloadingFromPc.update { it - entry.name }
        }
    }

    /**
     * 按倍率选模型：倍率由模型固有决定，切换倍率即切换到该倍率的模型。
     * 同倍率存在多个模型时优先同系列（名称去掉 -xN 后缀后相同），
     * 避免从 Real-CUGAN-denoise-x2 切 x3 时跳到无关模型。
     */
    fun selectModelByScale(scale: Int) {
        val models = modelRepository.models.value
        val currentModel = uiState.value.selectedModel
        if (currentModel?.scaleFactor == scale) {
            return
        }
        val familyOf = { name: String ->
            name.substringBeforeLast("-x", missingDelimiterValue = name)
        }
        val currentFamily = currentModel?.let { familyOf(it.name) }
        val targetModel = models.firstOrNull { model ->
            model.scaleFactor == scale && familyOf(model.name) == currentFamily
        } ?: models.firstOrNull { model -> model.scaleFactor == scale }
        if (targetModel == null) {
            logRepository.warning("MainViewModel", "No model found for scale x$scale")
            return
        }
        selectModel(targetModel)
    }

    fun selectImage(imagePath: String) {
        selectImages(listOf(imagePath))
    }

    fun selectImages(
        imagePaths: List<String>,
        corruptedSources: Set<String> = emptySet()
    ) {
        if (imagePaths.isEmpty()) {
            return
        }
        val normalizedSources = imagePaths
            .map { source -> source.trim() }
            .filter { source -> source.isNotBlank() }
            .distinct()
        if (normalizedSources.isEmpty()) {
            return
        }

        // lambda 保持纯净：计数在 CAS 重试中不会被重复累计，改为从返回值算差值。
        val previousSize = _selectedInputSources.value.size
        val mergedSources = _selectedInputSources.updateAndGet { currentSources ->
            val mergedSources = currentSources.toMutableList()
            normalizedSources.forEach { source ->
                if (source !in mergedSources) {
                    mergedSources.add(source)
                }
            }
            mergedSources
        }
        val addedCount = mergedSources.size - previousSize
        if (addedCount <= 0) {
            return
        }

        _corruptedInputSources.update { currentCorrupted ->
            val updatedCorrupted = currentCorrupted.toMutableSet()
            normalizedSources.forEach { source ->
                if (source in corruptedSources) {
                    updatedCorrupted.add(source)
                } else {
                    updatedCorrupted.remove(source)
                }
            }
            updatedCorrupted
        }
        logRepository.info(
            "MainViewModel",
            "Added $addedCount input source(s), total=${_selectedInputSources.value.size}"
        )
    }

    fun clearSelectedImage() {
        _selectedInputSources.value = emptyList()
        _corruptedInputSources.value = emptySet()
        logRepository.info("MainViewModel", "Cleared all input sources")
    }

    fun removeInputSource(source: String) {
        val normalizedSource = source.trim()
        if (normalizedSource.isBlank()) {
            return
        }
        var removed = false
        _selectedInputSources.update { currentSources ->
            if (normalizedSource !in currentSources) {
                currentSources
            } else {
                removed = true
                currentSources.filterNot { item ->
                    item == normalizedSource
                }
            }
        }
        if (removed) {
            _corruptedInputSources.update { currentCorrupted ->
                currentCorrupted - normalizedSource
            }
            logRepository.info(
                "MainViewModel",
                "Removed input source (${_selectedInputSources.value.size} left): $normalizedSource"
            )
        }
    }

    fun selectOutputDirectory(outputDirectoryUri: String?) {
        _selectedOutputDirectoryUri.value = outputDirectoryUri?.ifBlank { null }
        val outputLabel = _selectedOutputDirectoryUri.value ?: "App internal directory"
        logRepository.info("MainViewModel", "Selected output directory: $outputLabel")
    }

    fun setOverwriteOriginalImage(enabled: Boolean) {
        _overwriteOriginalImage.value = enabled
    }

    fun setBackupOriginalImage(enabled: Boolean) {
        _backupOriginalImage.value = enabled
    }

    fun setProcessNestedFolders(enabled: Boolean) {
        _processNestedFolders.value = enabled
    }

    /** 已超分输入（带本工具 XMP 标记）默认跳过；关闭后总是重新处理。 */
    fun setSkipSrMarkedInputs(enabled: Boolean) {
        _skipSrMarkedInputs.value = enabled
    }

    /** 输出格式：同步写入 BatchOutputRepository，输出名在处理时生成时读取。 */
    fun setOutputImageFormat(format: OutputImageFormat) {
        _outputImageFormat.value = format
        batchOutputRepository.requestedOutputFormat = format
    }

    fun refreshModels() {
        viewModelScope.launch {
            modelRepository.refreshModels()
        }
    }

    fun importModels(
        modelUris: List<Uri>,
        onCompleted: (ModelImportResult) -> Unit = {}
    ) {
        val normalizedUris = modelUris.distinct()
        if (normalizedUris.isEmpty()) {
            onCompleted(
                ModelImportResult(
                    invalidItems = listOf(
                        stringProvider.getString(R.string.models_import_error_no_files)
                    )
                )
            )
            return
        }

        viewModelScope.launch {
            val result = modelRepository.importModels(normalizedUris)
            if (result.importedCount > 0) {
                logRepository.info(
                    "MainViewModel",
                    "Imported ${result.importedCount} model(s): ${result.importedModelNames.joinToString()}"
                )
            }
            if (result.invalidCount > 0) {
                result.invalidItems.forEach { invalidItem ->
                    logRepository.warning("MainViewModel", "Model import invalid: $invalidItem")
                }
            }
            onCompleted(result)
        }
    }

    fun deleteModel(model: ModelInfo) {
        viewModelScope.launch {
            modelRepository.deleteModel(model)
        }
    }

    companion object {
        fun factory(container: AppContainer): ViewModelProvider.Factory = viewModelFactory {
            initializer {
                MainViewModel(
                    modelRepository = container.modelRepository,
                    deviceRepository = container.deviceRepository,
                    logRepository = container.logRepository,
                    stringProvider = container.stringProvider,
                    batchOutputRepository = container.batchOutputRepository,
                    coordinatorClient = container.coordinatorClient,
                    nativeImageProcessingRepository = container.nativeImageProcessingRepository,
                    appSettingsRepository = container.appSettingsRepository,
                    modelsDirectory = { container.modelRepository.modelsDirectory() },
                    ioDispatcher = container.ioDispatcher
                )
            }
        }
    }
}
