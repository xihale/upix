package io.upix.data.repository

import android.net.Uri
import io.upix.data.model.ModelImportResult
import io.upix.data.model.ModelInfo
import java.io.File
import kotlinx.coroutines.flow.StateFlow
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable

/**
 * Model catalog contract: observe the available models and manage their
 * lifecycle (discovery refresh, import, delete, remote download).
 */
interface ModelProvider {
    val models: StateFlow<List<ModelInfo>>
    fun getModelByName(name: String): ModelInfo?
    fun modelDirectoryPath(): String
    suspend fun refreshModels()
    suspend fun importModels(inputUris: List<Uri>): ModelImportResult
    suspend fun deleteModel(modelInfo: ModelInfo)
}

interface InputSourceResolver {
    fun resolveImageInputs(
        source: String,
        nested: Boolean
    ): List<ResolvedImageInput>

    /**
     * Lightweight enumeration using MIME type / filename extension only,
     * without opening streams or running BitmapFactory bounds decoding.
     */
    fun enumerateImageInputs(
        source: String,
        nested: Boolean
    ): List<ResolvedImageInput>

    /**
     * Counts processable images in a SAF folder tree using the shared enumeration path.
     * Returns null when [source] is not a SAF folder source or enumeration fails.
     */
    fun countFolderImages(
        source: String,
        nested: Boolean
    ): Int? = if (FolderInputInfo.isFolderSource(source)) {
        enumerateImageInputs(source = source, nested = nested).size
    } else {
        null
    }

    /**
     * Begins a scoped SAF tree enumeration cache session (e.g. a batch run).
     * Closing the returned handle releases the scope and clears cached entries
     * once no active scopes remain.
     */
    fun beginEnumerationCacheScope(): AutoCloseable = AutoCloseable {}

    /**
     * Invalidates cached SAF tree enumerations for [source] (both nested=true and nested=false),
     * or all cached entries when [source] is null.
     */
    fun invalidateEnumerationCache(source: String? = null) {}

    /**
     * Records a single-image source URI or file path already validated on pick so
     * run planning can skip redundant BitmapFactory bounds decoding.
     */
    fun markSourceValidated(source: String) {}

    /**
     * Returns cached enumeration results for ([source], [nested]) if present and unexpired,
     * without triggering any I/O.
     */
    fun peekCachedEnumeration(
        source: String,
        nested: Boolean
    ): List<ResolvedImageInput>? = null
}

/**
 * 输出格式设置：FOLLOW 表示跟随原图扩展名（现状行为），
 * 其余枚举在生成输出文件名时强制对应扩展名。
 *
 * AVIF 仅在自带编码器的构建（-Pupix.avifEncoder=true）或 PC 远程处理时可写；
 * 两种情况下本地处理都不再硬失败，详见 [NativeCapabilities]。
 */
enum class OutputImageFormat(val forcedExtension: String?) {
    FOLLOW(null),
    PNG("png"),
    JPG("jpg"),
    WEBP("webp"),
    GIF("gif"),
    AVIF("avif")
}

/**
 * 高级编码参数（与 native 端 upix::EncoderOptions 一一对应；SharedPreferences
 * 仍以 snake_case JSON 持久化以保持存储向后兼容，JNI 边界直接传递强类型参数）。
 * 默认值 = 历史行为。
 */
@Serializable
data class EncoderSettings(
    val quality: Int = 90,
    @SerialName("png_level") val pngLevel: Int = -1,
    @SerialName("jpeg_subsampling") val jpegSubsampling: Int = 420,
    @SerialName("webp_method") val webpMethod: Int = -1,
    @SerialName("webp_lossless") val webpLossless: Boolean = false,
    @SerialName("avif_speed") val avifSpeed: Int = 6,
    @SerialName("avif_subsampling") val avifSubsampling: Int = 420,
    @SerialName("avif_threads") val avifThreads: Int = 0
) {
    val normalizedQuality: Int get() = quality.coerceIn(1, 100)
}

data class ReadyOutputPair(
    val inputUri: String,
    val outputUri: String
)

interface BatchOutputStore {
    fun outputFormatSetting(): OutputImageFormat = OutputImageFormat.FOLLOW

    /** Writing AVIF is allowed: remote PC, or a local build with the AVIF encoder. */
    fun setWriteAvif(enabled: Boolean) {}

    /** Writing GIF is allowed: remote PC only (local Android builds have no GIF encoder). */
    fun setWriteGif(enabled: Boolean) {}

    fun prepareOutputDirectory(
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
    ): BatchOutputDirectory

    fun outputFileFor(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput
    ): File

    /**
     * Resolves the logical staging path for [input] without necessarily creating
     * the staging directory on disk when [createDirectory] is false (used by the
     * in-memory local commit path). Defaults to [outputFileFor] for test doubles.
     */
    fun stagingFileFor(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput,
        createDirectory: Boolean = true
    ): File = outputFileFor(outputDirectory, input)

    fun isOutputReady(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput
    ): Boolean

    fun firstReadyOutputUri(
        outputDirectory: BatchOutputDirectory,
        inputs: List<ResolvedImageInput>
    ): String?

    fun firstReadyOutputPair(
        outputDirectory: BatchOutputDirectory,
        inputs: List<ResolvedImageInput>
    ): ReadyOutputPair? {
        val outputUri = firstReadyOutputUri(outputDirectory, inputs) ?: return null
        val firstInputUri = inputs.firstOrNull()?.uri?.toString() ?: return null
        return ReadyOutputPair(inputUri = firstInputUri, outputUri = outputUri)
    }

    fun readyOutputPairs(
        outputDirectory: BatchOutputDirectory,
        inputs: List<ResolvedImageInput>
    ): List<ReadyOutputPair> {
        val outputs = readyOutputUris(outputDirectory, inputs)
        if (outputs.isEmpty() || inputs.isEmpty()) {
            return emptyList()
        }
        return outputs.mapIndexedNotNull { index, outputUri ->
            val inputUri = inputs.getOrNull(index)?.uri?.toString() ?: return@mapIndexedNotNull null
            ReadyOutputPair(inputUri = inputUri, outputUri = outputUri)
        }
    }

    fun readyOutputUris(
        outputDirectory: BatchOutputDirectory,
        inputs: List<ResolvedImageInput>
    ): List<String> = listOfNotNull(firstReadyOutputUri(outputDirectory, inputs))

    fun hasBackup(input: ResolvedImageInput): Boolean

    fun restoreBackup(input: ResolvedImageInput): Result<Unit>

    fun commitOutput(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput,
        outputFile: File
    ): Result<String>

    /**
     * Commits validated encoded output bytes directly to the final destination
     * without writing an intermediate staging file under cacheDir. Defaults to
     * staging through [outputFileFor] + [commitOutput] so test doubles remain compatible.
     */
    fun commitOutputBytes(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput,
        encodedBytes: ByteArray
    ): Result<String> {
        val stagingFile = outputFileFor(outputDirectory = outputDirectory, input = input)
        return try {
            stagingFile.parentFile?.mkdirs()
            stagingFile.writeBytes(encodedBytes)
            commitOutput(
                outputDirectory = outputDirectory,
                input = input,
                outputFile = stagingFile
            )
        } finally {
            discardOutputFile(stagingFile)
        }
    }

    fun discardOutputFile(outputFile: File)

    /**
     * Begins a scoped SAF directory-index session (e.g. a batch run or backup workflow).
     * Closing the returned handle releases the scope and clears cached entries once no
     * active scopes remain.
     */
    fun beginDirectoryIndexScope(): AutoCloseable = AutoCloseable {}

    /**
     * Clears any cached SAF directory index entries so subsequent lookups refresh from SAF.
     */
    fun invalidateDirectoryIndex() {}
}

interface ProcessingCheckpointStore {
    val checkpoint: StateFlow<ProcessingCheckpoint?>

    /** Off-main-thread save: serialization + disk write run on Dispatchers.IO. */
    suspend fun persistCheckpoint(checkpoint: ProcessingCheckpoint)

    /** Off-main-thread append: writes an incremental delta to the checkpoint journal. */
    suspend fun appendCheckpointDelta(delta: ProcessingCheckpointDelta)

    /** Off-main-thread read: disk IO must not run on the main thread. */
    suspend fun loadCheckpoint(): ProcessingCheckpoint?

    /** Off-main-thread delete: disk IO must not run on the main thread. */
    suspend fun clearCheckpoint()
}

interface ProcessingQueueStore {
    val queue: StateFlow<ProcessingQueueSnapshot>

    /** Off-main-thread save: serialization + disk write run on Dispatchers.IO. */
    suspend fun persistQueue(snapshot: ProcessingQueueSnapshot)

    fun loadQueue(): ProcessingQueueSnapshot
}

interface ImageProcessingSession : AutoCloseable {
    fun process(
        input: ResolvedImageInput,
        outputFile: File
    ): Result<NativeProcessResult>

    /**
     * Progress-aware processing overload: [onProgress] receives
     * `(stage, percent, etaSeconds)` where `stage == 0` is tile inference and
     * `stage == 1` is output encoding. Defaults to calling [process] without
     * progress so existing implementations and test doubles remain compatible.
     */
    fun process(
        input: ResolvedImageInput,
        outputFile: File,
        onProgress: ((stage: Int, percent: Int, etaSeconds: Int) -> Unit)?
    ): Result<NativeProcessResult> = process(input, outputFile)

    /**
     * Processes [input] and returns validated [NativeProcessResult.encodedBytes]
     * in memory without writing a temporary staging file to [outputFile].
     * [outputFile] is used only to determine the target output format extension.
     * Defaults to calling [process] so existing test doubles remain compatible.
     */
    fun processToBytes(
        input: ResolvedImageInput,
        outputFile: File,
        onProgress: ((stage: Int, percent: Int, etaSeconds: Int) -> Unit)? = null
    ): Result<NativeProcessResult> = process(input, outputFile, onProgress)

    /**
     * 预取提示：提前解码 [input]，让下一张图的解码与当前图的推理/编码
     * 重叠（depth-1）。实现可以忽略；失败必须吞掉——process() 里的正常
     * 解码路径会兜底重试并把真实错误上报。每次调用覆盖上一个预取槽位。
     */
    fun prefetch(input: ResolvedImageInput) {}

    /**
     * Requests cancellation of any in-flight or upcoming work on this session.
     * Must be thread-safe, non-blocking, and safe to call concurrently with [close].
     * Defaults to a no-op so existing test doubles remain source-compatible.
     */
    fun cancel() {}
}

interface ImageProcessingStore {
    fun openSession(
        modelName: String,
        modelBasePath: String,
        preferGpu: Boolean
    ): ImageProcessingSession?

    fun openSession(
        modelName: String,
        modelBasePath: String,
        preferGpu: Boolean,
        ttaMode: Boolean,
        doubleUpscale: Boolean
    ): ImageProcessingSession? = openSession(
        modelName = modelName,
        modelBasePath = modelBasePath,
        preferGpu = preferGpu
    )

    /** Run-time encoder settings; default no-op for test doubles. */
    fun updateEncoderSettings(settings: EncoderSettings) {}

    /** Run-time output sizing settings; default no-op for test doubles. */
    fun updateOutputSizingSettings(settings: OutputSizingSettings) {}

    /** Run-time quality enhancement settings (TTA / double upscale); default no-op for test doubles. */
    fun updateQualityEnhancementSettings(settings: QualityEnhancementSettings) {}

    /** Current quality enhancement settings snapshot; defaults to off for test doubles. */
    fun currentQualityEnhancementSettings(): QualityEnhancementSettings = QualityEnhancementSettings()
}
