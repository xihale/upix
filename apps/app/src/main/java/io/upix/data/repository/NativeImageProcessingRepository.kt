package io.upix.data.repository

import android.content.Context
import android.content.pm.PackageManager
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.os.Build
import androidx.core.content.pm.PackageInfoCompat
import io.upix.GpuIdleReleaseScheduler
import io.upix.R
import io.upix.nativelib.NCNNEngine
import io.upix.nativelib.NativeEngineState
import io.upix.nativelib.NativeCapabilities
import io.upix.util.AppLocale
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import kotlin.math.sqrt
import kotlinx.coroutines.CancellationException

data class NativeProcessResult(
    val outputFile: File,
    val inputWidth: Int,
    val inputHeight: Int,
    val outputWidth: Int,
    val outputHeight: Int,
    val encodedBytes: ByteArray? = null,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is NativeProcessResult) return false
        return outputFile == other.outputFile &&
            inputWidth == other.inputWidth &&
            inputHeight == other.inputHeight &&
            outputWidth == other.outputWidth &&
            outputHeight == other.outputHeight &&
            encodedBytes.contentEquals(other.encodedBytes)
    }

    override fun hashCode(): Int {
        var result = outputFile.hashCode()
        result = 31 * result + inputWidth
        result = 31 * result + inputHeight
        result = 31 * result + outputWidth
        result = 31 * result + outputHeight
        result = 31 * result + (encodedBytes?.contentHashCode() ?: 0)
        return result
    }
}

internal interface NativeEngineBackend {
    fun init(deviceType: Int): Long
    fun loadModel(enginePtr: Long, modelBasePath: String): Boolean
    fun getScaleFactor(enginePtr: Long): Int
    fun getCurrentDevice(enginePtr: Long): Int
    fun getHardwareId(enginePtr: Long): String?
    fun getLastError(): String?
    fun processImage(
        enginePtr: Long,
        inputImage: ByteArray,
        width: Int,
        height: Int,
        channels: Int,
        outputFormat: String,
        outputQuality: Int,
        encoderSettings: EncoderSettings = EncoderSettings(),
        outputScale: Double = 0.0,
        outputWidth: Int = 0,
        outputHeight: Int = 0,
        resizeFilter: String = "lanczos",
        metadataBytes: ByteArray? = null,
        progressListener: NCNNEngine.LocalProgressListener? = null,
        ttaMode: Boolean = false,
        doubleUpscale: Boolean = false
    ): ByteArray?
    fun cancelLocalTask(enginePtr: Long) {}
    fun release(enginePtr: Long)
}

private object DefaultNativeEngineBackend : NativeEngineBackend {
    override fun init(deviceType: Int): Long = NCNNEngine.nativeInit(deviceType)

    override fun loadModel(enginePtr: Long, modelBasePath: String): Boolean =
        NCNNEngine.nativeLoadModel(enginePtr, modelBasePath)

    override fun getScaleFactor(enginePtr: Long): Int =
        NCNNEngine.nativeGetScaleFactor(enginePtr)

    override fun getCurrentDevice(enginePtr: Long): Int =
        NCNNEngine.nativeGetCurrentDevice(enginePtr)

    override fun getHardwareId(enginePtr: Long): String? =
        NCNNEngine.nativeGetHardwareId(enginePtr)

    override fun getLastError(): String? = NCNNEngine.nativeGetLastError()

    override fun processImage(
        enginePtr: Long,
        inputImage: ByteArray,
        width: Int,
        height: Int,
        channels: Int,
        outputFormat: String,
        outputQuality: Int,
        encoderSettings: EncoderSettings,
        outputScale: Double,
        outputWidth: Int,
        outputHeight: Int,
        resizeFilter: String,
        metadataBytes: ByteArray?,
        progressListener: NCNNEngine.LocalProgressListener?,
        ttaMode: Boolean,
        doubleUpscale: Boolean
    ): ByteArray? = NCNNEngine.processImage(
        enginePtr = enginePtr,
        inputImage = inputImage,
        width = width,
        height = height,
        channels = channels,
        outputFormat = outputFormat,
        outputQuality = outputQuality,
        encoderSettings = encoderSettings,
        outputScale = outputScale,
        outputWidth = outputWidth,
        outputHeight = outputHeight,
        resizeFilter = resizeFilter,
        metadataBytes = metadataBytes,
        progressListener = progressListener,
        ttaMode = ttaMode,
        doubleUpscale = doubleUpscale
    )

    override fun cancelLocalTask(enginePtr: Long) = NCNNEngine.nativeCancelLocalTask(enginePtr)

    override fun release(enginePtr: Long) = NCNNEngine.nativeRelease(enginePtr)
}

class NativeImageProcessingRepository internal constructor(
    context: Context,
    private val logRepository: LogRepository,
    private val engineBackend: NativeEngineBackend,
    private val validationCache: GpuValidationCache,
    private val appVersionCodeProvider: () -> Long,
    private val onSessionOpened: () -> Unit = {},
    private val onSessionClosed: () -> Unit = {}
) : ImageProcessingStore {
    constructor(
        context: Context,
        logRepository: LogRepository,
        gpuIdleReleaseScheduler: GpuIdleReleaseScheduler? = null
    ) : this(
        context = context,
        logRepository = logRepository,
        engineBackend = DefaultNativeEngineBackend,
        validationCache = GpuValidationCache(context.applicationContext, logRepository),
        appVersionCodeProvider = { resolveAppVersionCode(context.applicationContext) },
        onSessionOpened = { gpuIdleReleaseScheduler?.cancelPendingIdleRelease() },
        onSessionClosed = { gpuIdleReleaseScheduler?.scheduleIdleRelease("session_closed") }
    )

    private val appContext = context.applicationContext

    // 高级编码参数：MainViewModel 在初始化/设置变更时推送；快照语义，
    // session.process() 每张图读取一次（run 中途改设置不影响进行中的批次）。
    @Volatile
    private var encoderSettings = EncoderSettings()

    @Volatile
    private var outputSizingSettings = OutputSizingSettings()

    @Volatile
    private var qualityEnhancementSettings = QualityEnhancementSettings()

    override fun updateEncoderSettings(settings: EncoderSettings) {
        encoderSettings = settings
    }

    override fun updateOutputSizingSettings(settings: OutputSizingSettings) {
        outputSizingSettings = settings
    }

    override fun updateQualityEnhancementSettings(settings: QualityEnhancementSettings) {
        qualityEnhancementSettings = settings
    }

    override fun currentQualityEnhancementSettings(): QualityEnhancementSettings =
        qualityEnhancementSettings

    @Synchronized
    override fun openSession(
        modelName: String,
        modelBasePath: String,
        preferGpu: Boolean
    ): ImageProcessingSession? {
        val enhancement = qualityEnhancementSettings
        return openSession(
            modelName = modelName,
            modelBasePath = modelBasePath,
            preferGpu = preferGpu,
            ttaMode = enhancement.ttaMode,
            doubleUpscale = enhancement.doubleUpscale
        )
    }

    @Synchronized
    override fun openSession(
        modelName: String,
        modelBasePath: String,
        preferGpu: Boolean,
        ttaMode: Boolean,
        doubleUpscale: Boolean
    ): ImageProcessingSession? {
        onSessionOpened()
        if (!preferGpu) {
            val cpuHandle = createEngineHandle(
                modelName = modelName,
                modelBasePath = modelBasePath,
                deviceType = DEVICE_TYPE_CPU
            ) ?: return null
            return createSession(
                handle = cpuHandle,
                modelName = modelName,
                ttaMode = ttaMode,
                doubleUpscale = doubleUpscale,
                onNativeGpuFailure = null
            )
        }

        val gpuEnginePtr = initEngine(
            modelName = modelName,
            deviceType = DEVICE_TYPE_GPU
        ) ?: return null

        val actualDevice = queryCurrentDevice(gpuEnginePtr)
        if (actualDevice != DEVICE_TYPE_GPU) {
            logRepository.info(
                "NativeImageProcessingRepository",
                "Native engine fell back to CPU during init for $modelName, skipping GPU validation"
            )
            val cpuHandle = loadModelIntoEngine(
                enginePtr = gpuEnginePtr,
                modelName = modelName,
                modelBasePath = modelBasePath,
                deviceType = DEVICE_TYPE_CPU
            ) ?: return null
            return createSession(
                handle = cpuHandle,
                modelName = modelName,
                ttaMode = ttaMode,
                doubleUpscale = doubleUpscale,
                onNativeGpuFailure = null
            )
        }

        val hardwareId = queryHardwareId(gpuEnginePtr)
        val cacheKey = GpuValidationCacheKey.fromModelFiles(
            hardwareId = hardwareId,
            appVersionCode = appVersionCodeProvider(),
            modelBasePath = modelBasePath
        )
        val cachedVerdict = cacheKey?.let { validationCache.get(it) }

        if (cachedVerdict == GpuValidationVerdict.FAIL) {
            logRepository.info(
                "NativeImageProcessingRepository",
                "GPU validation cache hit (FAIL) for $modelName, skipping GPU probes and opening CPU session"
            )
            releaseEngine(
                enginePtr = gpuEnginePtr,
                errorPrefix = "Failed to release cached-fail GPU engine"
            )
            val cpuHandle = createEngineHandle(
                modelName = modelName,
                modelBasePath = modelBasePath,
                deviceType = DEVICE_TYPE_CPU
            ) ?: return null
            return createSession(
                handle = cpuHandle,
                modelName = modelName,
                ttaMode = ttaMode,
                doubleUpscale = doubleUpscale,
                onNativeGpuFailure = null
            )
        }

        var selectedHandle = loadModelIntoEngine(
            enginePtr = gpuEnginePtr,
            modelName = modelName,
            modelBasePath = modelBasePath,
            deviceType = DEVICE_TYPE_GPU
        ) ?: return null

        var onNativeGpuFailure: (() -> Unit)? = null
        if (cachedVerdict == GpuValidationVerdict.PASS) {
            logRepository.info(
                "NativeImageProcessingRepository",
                "GPU validation cache hit (PASS) for $modelName, skipping GPU probes"
            )
            onNativeGpuFailure = evictCallbackFor(cacheKey = cacheKey, modelName = modelName)
        } else {
            val validationResult = validateGpuSession(
                gpuHandle = selectedHandle
            )
            if (cacheKey != null) {
                val verdict = if (validationResult.isStable) {
                    GpuValidationVerdict.PASS
                } else {
                    GpuValidationVerdict.FAIL
                }
                validationCache.put(cacheKey, verdict)
            }
            if (!validationResult.isStable) {
                logRepository.warning(
                    "NativeImageProcessingRepository",
                    "GPU output validation failed (${validationResult.reason}), falling back to CPU session"
                )
                releaseEngine(
                    enginePtr = selectedHandle.enginePtr,
                    errorPrefix = "Failed to release unstable GPU engine"
                )
                // Fall back to CPU instead of aborting the whole session.
                // The GPU may still be usable for larger real-world images, but the
                // synthetic probe is conservative — never block the user over a probe.
                selectedHandle = createEngineHandle(
                    modelName = modelName,
                    modelBasePath = modelBasePath,
                    deviceType = DEVICE_TYPE_CPU
                ) ?: return null
            } else {
                logRepository.info(
                    "NativeImageProcessingRepository",
                    "GPU output validation passed"
                )
                onNativeGpuFailure = cacheKey?.let { key ->
                    evictCallbackFor(cacheKey = key, modelName = modelName)
                }
            }
        }

        return createSession(
            handle = selectedHandle,
            modelName = modelName,
            ttaMode = ttaMode,
            doubleUpscale = doubleUpscale,
            onNativeGpuFailure = onNativeGpuFailure
        )
    }

    private fun createSession(
        handle: NativeEngineHandle,
        modelName: String,
        ttaMode: Boolean,
        doubleUpscale: Boolean,
        onNativeGpuFailure: (() -> Unit)?
    ): NativeImageProcessingSession {
        logRepository.info(
            "NativeImageProcessingRepository",
            "Native session ready: model=$modelName, scale=${handle.scaleFactor}, " +
                "mode=${deviceLabel(handle.deviceType)}, " +
                "tta=$ttaMode, doubleUpscale=$doubleUpscale"
        )

        return NativeImageProcessingSession(
            context = appContext,
            logRepository = logRepository,
            engineBackend = engineBackend,
            enginePtr = handle.enginePtr,
            scaleFactor = handle.scaleFactor,
            // 编码、输出尺寸与画质增强参数在 session 建立时快照：run 中途改设置不影响进行中的批次。
            encoderSettings = encoderSettings,
            outputSizingSettings = outputSizingSettings,
            ttaMode = ttaMode,
            doubleUpscale = doubleUpscale,
            onNativeGpuFailure = onNativeGpuFailure,
            onSessionClosed = onSessionClosed
        )
    }

    private fun evictCallbackFor(
        cacheKey: GpuValidationCacheKey,
        modelName: String
    ): () -> Unit = {
        if (validationCache.evict(cacheKey)) {
            logRepository.warning(
                "NativeImageProcessingRepository",
                "Evicted cached GPU validation entry for $modelName after native GPU processing failure"
            )
        }
    }

    private data class NativeEngineHandle(
        val enginePtr: Long,
        val scaleFactor: Int,
        val deviceType: Int
    )

    private data class GpuValidationResult(
        val isStable: Boolean,
        val reason: String
    )

    private fun initEngine(
        modelName: String,
        deviceType: Int
    ): Long? {
        val enginePtr = runCatching {
            engineBackend.init(deviceType)
        }.getOrElse { throwable ->
            logRepository.error(
                "NativeImageProcessingRepository",
                "Failed to initialize native engine (${deviceLabel(deviceType)}): ${throwable.message}"
            )
            return null
        }

        if (enginePtr == 0L) {
            logRepository.error(
                "NativeImageProcessingRepository",
                "Failed to initialize native engine pointer (model=$modelName, mode=${deviceLabel(deviceType)})"
            )
            return null
        }

        NativeEngineState.markLocalEngineInitialized()
        return enginePtr
    }

    private fun queryCurrentDevice(enginePtr: Long): Int {
        return runCatching {
            engineBackend.getCurrentDevice(enginePtr)
        }.getOrDefault(DEVICE_TYPE_GPU)
    }

    private fun queryHardwareId(enginePtr: Long): String {
        return runCatching {
            engineBackend.getHardwareId(enginePtr).orEmpty().trim()
        }.getOrDefault("")
    }

    private fun createEngineHandle(
        modelName: String,
        modelBasePath: String,
        deviceType: Int
    ): NativeEngineHandle? {
        val enginePtr = initEngine(
            modelName = modelName,
            deviceType = deviceType
        ) ?: return null
        return loadModelIntoEngine(
            enginePtr = enginePtr,
            modelName = modelName,
            modelBasePath = modelBasePath,
            deviceType = deviceType
        )
    }

    private fun loadModelIntoEngine(
        enginePtr: Long,
        modelName: String,
        modelBasePath: String,
        deviceType: Int
    ): NativeEngineHandle? {
        val loadSuccess = runCatching {
            engineBackend.loadModel(enginePtr, modelBasePath)
        }.getOrElse { throwable ->
            logRepository.error(
                "NativeImageProcessingRepository",
                "Failed to load model $modelName (${deviceLabel(deviceType)}): ${throwable.message}"
            )
            false
        }
        if (!loadSuccess) {
            val nativeError = runCatching {
                engineBackend.getLastError().orEmpty()
            }.getOrDefault("")
            releaseEngine(
                enginePtr = enginePtr,
                errorPrefix = "Failed to release engine after load failure"
            )
            logRepository.error(
                "NativeImageProcessingRepository",
                if (nativeError.isBlank()) {
                    "Native model load failed for $modelName ($modelBasePath, mode=${deviceLabel(deviceType)})"
                } else {
                    "Native model load failed for $modelName ($modelBasePath, mode=${deviceLabel(deviceType)}): $nativeError"
                }
            )
            return null
        }

        // native 侧异常路径返回 0（不是 Kotlin 异常，getOrDefault 拦不住）。
        // 0 若被 coerceAtLeast(1) 夹成 1，outputWidth = width * 1 与 native 真实
        // 倍率不符，整批都会以「Output dimensions mismatch」失败——按默认倍率兜底。
        val rawScaleFactor = runCatching {
            engineBackend.getScaleFactor(enginePtr)
        }.getOrDefault(DEFAULT_SCALE_FACTOR)
        val scaleFactor = if (rawScaleFactor <= 0) DEFAULT_SCALE_FACTOR else rawScaleFactor

        return NativeEngineHandle(
            enginePtr = enginePtr,
            scaleFactor = scaleFactor,
            deviceType = deviceType
        )
    }

    private fun releaseEngine(
        enginePtr: Long,
        errorPrefix: String
    ) {
        runCatching {
            engineBackend.release(enginePtr)
        }.onFailure { throwable ->
            logRepository.warning(
                "NativeImageProcessingRepository",
                "$errorPrefix: ${throwable.message}"
            )
        }
    }

    private fun validateGpuSession(
        gpuHandle: NativeEngineHandle
    ): GpuValidationResult {
        val probeInput = buildValidationInput()
        val firstProbeOutput = processValidationInput(
            enginePtr = gpuHandle.enginePtr,
            inputBytes = probeInput,
            width = GPU_VALIDATION_INPUT_SIZE,
            height = GPU_VALIDATION_INPUT_SIZE
        ) ?: return GpuValidationResult(
            isStable = false,
            reason = "GPU probe returned empty output"
        )

        val secondProbeOutput = processValidationInput(
            enginePtr = gpuHandle.enginePtr,
            inputBytes = probeInput,
            width = GPU_VALIDATION_INPUT_SIZE,
            height = GPU_VALIDATION_INPUT_SIZE
        ) ?: return GpuValidationResult(
            isStable = false,
            reason = "GPU probe second pass returned empty output"
        )

        val firstProbeBitmap = decodeValidationBitmap(firstProbeOutput)
            ?: return GpuValidationResult(
                isStable = false,
                reason = "GPU probe first decode failed"
            )
        val secondProbeBitmap = decodeValidationBitmap(secondProbeOutput)
        if (secondProbeBitmap == null) {
            // 解码失败路径同样要归还第一张探针位图：这正是 GPU 不稳时最容易
            // 走到的分支，交给 GC 终结器回收等于放任 native 位图内存堆积。
            firstProbeBitmap.recycle()
            return GpuValidationResult(
                isStable = false,
                reason = "GPU probe second decode failed"
            )
        }

        return try {
            val expectedWidth = GPU_VALIDATION_INPUT_SIZE * gpuHandle.scaleFactor
            val expectedHeight = GPU_VALIDATION_INPUT_SIZE * gpuHandle.scaleFactor
            if (
                firstProbeBitmap.width != expectedWidth ||
                firstProbeBitmap.height != expectedHeight ||
                secondProbeBitmap.width != expectedWidth ||
                secondProbeBitmap.height != expectedHeight
            ) {
                GpuValidationResult(
                    isStable = false,
                    reason = "Unexpected GPU output size first=${firstProbeBitmap.width}x${firstProbeBitmap.height}, second=${secondProbeBitmap.width}x${secondProbeBitmap.height}, expected=${expectedWidth}x${expectedHeight}"
                )
            } else {
                val firstMetrics = computeVisualSignal(firstProbeBitmap)
                val secondMetrics = computeVisualSignal(secondProbeBitmap)
                logRepository.debug(
                    "NativeImageProcessingRepository",
                    "GPU probe metrics: first(range=${firstMetrics.dynamicRange}, std=${"%.2f".format(firstMetrics.stdDev)}, mean=${"%.1f".format(firstMetrics.mean)}), " +
                        "second(range=${secondMetrics.dynamicRange}, std=${"%.2f".format(secondMetrics.stdDev)}, mean=${"%.1f".format(secondMetrics.mean)}), " +
                        "thresholds(range>=$GPU_VALIDATION_MIN_DYNAMIC_RANGE, std>=$GPU_VALIDATION_MIN_STD_DEV)"
                )
                // Save probe outputs for post-mortem analysis when they fail validation.
                if (!firstMetrics.hasSignal || !secondMetrics.hasSignal) {
                    saveProbeForDiagnosis(firstProbeOutput, secondProbeOutput)
                }
                when {
                    !firstMetrics.hasSignal -> GpuValidationResult(
                        isStable = false,
                        reason = "GPU probe output insufficient dynamic range " +
                            "(range=${firstMetrics.dynamicRange}, std=${"%.2f".format(firstMetrics.stdDev)}, mean=${"%.1f".format(firstMetrics.mean)})"
                    )
                    !secondMetrics.hasSignal -> GpuValidationResult(
                        isStable = false,
                        reason = "GPU probe second output insufficient dynamic range " +
                            "(range=${secondMetrics.dynamicRange}, std=${"%.2f".format(secondMetrics.stdDev)}, mean=${"%.1f".format(secondMetrics.mean)})"
                    )
                    else -> GpuValidationResult(
                        isStable = true,
                        reason = "ok"
                    )
                }
            }
        } finally {
            firstProbeBitmap.recycle()
            secondProbeBitmap.recycle()
        }
    }

    private data class VisualSignalMetrics(
        val dynamicRange: Int,
        val stdDev: Double,
        val mean: Double,
        val hasSignal: Boolean
    )

    private fun computeVisualSignal(bitmap: Bitmap): VisualSignalMetrics {
        val width = bitmap.width
        val height = bitmap.height
        if (width <= 0 || height <= 0) {
            return VisualSignalMetrics(0, 0.0, 0.0, false)
        }

        val pixelCount = width * height
        val pixels = IntArray(pixelCount)
        bitmap.getPixels(pixels, 0, width, 0, 0, width, height)

        // Single pass: accumulate sum and sum-of-squares, then derive
        // mean/variance (E[x^2] - E[x]^2) from the two accumulators.
        var minLuma = 255
        var maxLuma = 0
        var sum = 0.0
        var sumOfSquares = 0.0
        for (pixel in pixels) {
            val r = (pixel shr 16) and 0xFF
            val g = (pixel shr 8) and 0xFF
            val b = pixel and 0xFF
            val luma = (r * 299 + g * 587 + b * 114) / 1000
            minLuma = minOf(minLuma, luma)
            maxLuma = maxOf(maxLuma, luma)
            sum += luma.toDouble()
            sumOfSquares += luma.toDouble() * luma
        }

        val mean = sum / pixelCount
        val meanOfSquares = sumOfSquares / pixelCount
        val stdDev = sqrt((meanOfSquares - mean * mean).coerceAtLeast(0.0))
        val dynamicRange = maxLuma - minLuma
        val hasSignal = dynamicRange >= GPU_VALIDATION_MIN_DYNAMIC_RANGE &&
            stdDev >= GPU_VALIDATION_MIN_STD_DEV
        return VisualSignalMetrics(dynamicRange, stdDev, mean, hasSignal)
    }

    private fun processValidationInput(
        enginePtr: Long,
        inputBytes: ByteArray,
        width: Int,
        height: Int
    ): ByteArray? {
        val result = runCatching {
            engineBackend.processImage(
                enginePtr = enginePtr,
                inputImage = inputBytes,
                width = width,
                height = height,
                channels = RGB_CHANNELS,
                outputFormat = VALIDATION_OUTPUT_FORMAT,
                outputQuality = DEFAULT_OUTPUT_QUALITY
            )
        }
        result.onFailure { throwable ->
            logRepository.warning(
                "NativeImageProcessingRepository",
                "Validation probe failed: ${throwable.message}"
            )
        }
        // nativeProcessImage signals engine failures by returning null (not by
        // throwing); the actual reason is only in nativeGetLastError(). Without
        // this, the "GPU probe returned empty output" fallback warning carries
        // no root cause and the failure is only visible in logcat.
        val output = result.getOrNull()
        if (output == null) {
            val nativeError = runCatching {
                engineBackend.getLastError().orEmpty()
            }.getOrDefault("")
            logRepository.warning(
                "NativeImageProcessingRepository",
                if (nativeError.isBlank()) {
                    "Validation probe returned null (no native error recorded)"
                } else {
                    "Validation probe returned null: $nativeError"
                }
            )
        }
        return output
    }

    private fun decodeValidationBitmap(encodedBytes: ByteArray): Bitmap? {
        return runCatching {
            val decoded = BitmapFactory.decodeByteArray(encodedBytes, 0, encodedBytes.size)
                ?: return@runCatching null
            if (decoded.config == Bitmap.Config.ARGB_8888) {
                decoded
            } else {
                val converted = decoded.copy(Bitmap.Config.ARGB_8888, false)
                decoded.recycle()
                converted
            }
        }.getOrNull()
    }

    private fun buildValidationInput(): ByteArray {
        val width = GPU_VALIDATION_INPUT_SIZE
        val height = GPU_VALIDATION_INPUT_SIZE
        val data = ByteArray(width * height * RGB_CHANNELS)
        var index = 0
        for (y in 0 until height) {
            for (x in 0 until width) {
                val r = (x * 255) / (width - 1)
                val g = (y * 255) / (height - 1)
                val checker = if (((x / 8) + (y / 8)) % 2 == 0) 60 else 0
                val b = (((255 - r) + checker) / 2).coerceIn(0, 255)
                data[index++] = r.toByte()
                data[index++] = g.toByte()
                data[index++] = b.toByte()
            }
        }
        return data
    }

    /**
     * Dumps the failed probe PNGs to app cache so we can pull and inspect them.
     * Helps diagnose whether the GPU produced garbage, a constant image, or
     * just slightly-clipped output.
     */
    private fun saveProbeForDiagnosis(firstOutput: ByteArray, secondOutput: ByteArray) {
        runCatching {
            val dir = File(appContext.cacheDir, "gpu_probe").apply { mkdirs() }
            File(dir, "probe_first.png").writeBytes(firstOutput)
            File(dir, "probe_second.png").writeBytes(secondOutput)
            logRepository.info(
                "NativeImageProcessingRepository",
                "Saved failed GPU probe outputs to ${dir.absolutePath}"
            )
        }.onFailure { throwable ->
            logRepository.warning(
                "NativeImageProcessingRepository",
                "Failed to save probe outputs: ${throwable.message}"
            )
        }
    }

    private fun deviceLabel(deviceType: Int): String {
        return if (deviceType == DEVICE_TYPE_GPU) "GPU" else "CPU"
    }

    private class NativeImageProcessingSession(
        private val context: Context,
        private val logRepository: LogRepository,
        private val engineBackend: NativeEngineBackend,
        private var enginePtr: Long,
        private var scaleFactor: Int,
        private val encoderSettings: EncoderSettings,
        private val outputSizingSettings: OutputSizingSettings,
        private val ttaMode: Boolean,
        private val doubleUpscale: Boolean,
        private val onNativeGpuFailure: (() -> Unit)?,
        private val onSessionClosed: () -> Unit
    ) : ImageProcessingSession {
        // 保护 enginePtr 在 cancel() 与 close() 之间的生命周期竞争：
        // cancel() 持锁期间执行非阻塞的 nativeCancelLocalTask；close() 仅在锁内
        // 原子清零 enginePtr，再在锁外调用 nativeRelease，确保主线程 cancel()
        // 永不阻塞于 nativeRelease，且永不解引用已释放的 native 句柄。
        private val lifecycleLock = Any()

        @Volatile
        private var cancelRequested = false

        // depth-1 解码预取槽：处理第 N 张时后台解码第 N+1 张，推理期间
        // GPU/CPU 忙而解码线程空闲，重叠后每张图省一次解码墙钟。单槽即可
        // 覆盖批次顺序推进；最后一次写入者胜。锁保护跨线程读写。
        private val prefetchLock = Any()
        private var prefetchUriString: String? = null
        private var prefetchDecoded: DecodedRgbImage? = null

        override fun cancel() {
            cancelRequested = true
            synchronized(lifecycleLock) {
                val activePtr = enginePtr
                if (activePtr != 0L) {
                    runCatching {
                        engineBackend.cancelLocalTask(activePtr)
                    }.onFailure { throwable ->
                        logRepository.warning(
                            "NativeImageProcessingRepository",
                            "Failed to cancel native local task: ${throwable.message}"
                        )
                    }
                }
            }
        }

        override fun prefetch(input: ResolvedImageInput) {
            if (cancelRequested || synchronized(lifecycleLock) { enginePtr == 0L }) {
                return
            }
            val decoded = try {
                decodeInput(input)
            } catch (throwable: Throwable) {
                logRepository.warning(
                    "NativeImageProcessingRepository",
                    "Prefetch decode failed for ${input.displayName}: ${throwable.message}"
                )
                null
            }
            if (cancelRequested) {
                return
            }
            synchronized(prefetchLock) {
                prefetchUriString = input.uri.toString()
                prefetchDecoded = decoded
            }
        }

        private fun takePrefetched(input: ResolvedImageInput): DecodedRgbImage? {
            synchronized(prefetchLock) {
                val hit = prefetchUriString != null &&
                    prefetchUriString == input.uri.toString() && prefetchDecoded != null
                if (!hit) return null
                val decoded = prefetchDecoded
                prefetchUriString = null
                prefetchDecoded = null
                return decoded
            }
        }

        override fun process(
            input: ResolvedImageInput,
            outputFile: File
        ): Result<NativeProcessResult> = process(input, outputFile, null)

        override fun process(
            input: ResolvedImageInput,
            outputFile: File,
            onProgress: ((stage: Int, percent: Int, etaSeconds: Int) -> Unit)?
        ): Result<NativeProcessResult> = processToBytes(input, outputFile, onProgress).mapCatching { result ->
            if (cancelRequested) {
                throw CancellationException("Local processing canceled")
            }
            val encodedBytes = requireNotNull(result.encodedBytes) {
                "Encoded output bytes missing for ${input.displayName}"
            }
            writeOutputBytes(
                file = outputFile,
                encodedBytes = encodedBytes
            )
            result.copy(encodedBytes = null)
        }

        override fun processToBytes(
            input: ResolvedImageInput,
            outputFile: File,
            onProgress: ((stage: Int, percent: Int, etaSeconds: Int) -> Unit)?
        ): Result<NativeProcessResult> = runCatching {
            if (cancelRequested) {
                throw CancellationException("Local processing canceled")
            }
            val activeEnginePtr = synchronized(lifecycleLock) { enginePtr }
            require(activeEnginePtr != 0L) { "Native session already closed" }

            val decoded = takePrefetched(input)
                ?: (decodeInput(input)?.also {
                    logRepository.info(
                        "NativeImageProcessingRepository",
                        "decoded ${input.displayName} on the process path (no prefetch hit)"
                    )
                })
            if (cancelRequested) {
                throw CancellationException("Local processing canceled")
            }
            requireNotNull(decoded) {
                "Failed to decode image input: ${input.displayName}"
            }

            val expectedRgbBytes = decoded.width * decoded.height * RGB_CHANNELS
            require(decoded.rgbBytes.size == expectedRgbBytes) {
                "Decoded buffer size mismatch for ${input.displayName}: " +
                    "actual=${decoded.rgbBytes.size}, expected=$expectedRgbBytes"
            }
            val outputFormat = outputFormatFor(outputFile)
            // AVIF 本地编码仅在自带编码器的构建可用（-Pupix.avifEncoder=true）；
            // 精简构建保持旧行为——快速失败，引导改格式或连 PC。
            if (outputFormat == AVIF_OUTPUT_FORMAT && !NativeCapabilities.avifEncode) {
                throw IllegalArgumentException(
                    AppLocale.localizedContext(context).getString(R.string.processing_error_local_avif)
                )
            }
            if (outputFormat == GIF_OUTPUT_FORMAT) {
                throw IllegalArgumentException(
                    AppLocale.localizedContext(context).getString(R.string.processing_error_local_gif)
                )
            }
            val settings = encoderSettings
            val sizing = outputSizingSettings
            val resolvedSize = resolveOutputDimensions(
                inputWidth = decoded.width,
                inputHeight = decoded.height,
                nativeScale = scaleFactor,
                settings = sizing,
                doubleUpscale = doubleUpscale
            ).getOrThrow()

            logRepository.info(
                "NativeImageProcessingRepository",
                "Start native processing: input=${input.displayName}, uri=${input.uri}, " +
                    "size=${decoded.width}x${decoded.height}, rgbBytes=${decoded.rgbBytes.size}, " +
                    "target=${resolvedSize.width}x${resolvedSize.height} (resize=${resolvedSize.needsResize}), " +
                    "tta=$ttaMode, doubleUpscale=$doubleUpscale, " +
                    "output=${outputFile.absolutePath}, format=$outputFormat, " +
                    "quality=${settings.normalizedQuality}"
            )

            if (cancelRequested) {
                throw CancellationException("Local processing canceled")
            }

            val progressListener = onProgress?.let { callback ->
                NCNNEngine.LocalProgressListener { stage, percent, etaSeconds ->
                    if (!cancelRequested) {
                        callback(stage, percent, etaSeconds)
                    }
                }
            }
            val outputBytes = try {
                engineBackend.processImage(
                    enginePtr = activeEnginePtr,
                    inputImage = decoded.rgbBytes,
                    width = decoded.width,
                    height = decoded.height,
                    channels = RGB_CHANNELS,
                    outputFormat = outputFormat,
                    outputQuality = settings.normalizedQuality,
                    encoderSettings = settings,
                    outputScale = sizing.effectiveOutputScale,
                    outputWidth = sizing.effectiveOutputWidth,
                    outputHeight = sizing.effectiveOutputHeight,
                    resizeFilter = sizing.resizeFilter.wireValue,
                    metadataBytes = decoded.metadataBytes,
                    progressListener = progressListener,
                    ttaMode = ttaMode,
                    doubleUpscale = doubleUpscale
                )
            } catch (throwable: Throwable) {
                if (cancelRequested) {
                    throw CancellationException("Local processing canceled")
                }
                onNativeGpuFailure?.invoke()
                throw throwable
            }
            if (cancelRequested) {
                throw CancellationException("Local processing canceled")
            }
            if (outputBytes == null) {
                val nativeError = runCatching { engineBackend.getLastError().orEmpty() }
                    .getOrDefault("")
                    .trim()
                if (nativeError.equals("Local processing canceled", ignoreCase = true)) {
                    throw CancellationException("Local processing canceled")
                }
                onNativeGpuFailure?.invoke()
                throw IllegalArgumentException(
                    if (nativeError.isNotEmpty()) {
                        "Native engine processing failed (${input.displayName}): $nativeError"
                    } else {
                        "Native engine returned empty result: ${input.displayName}, " +
                            "size=${decoded.width}x${decoded.height}, format=$outputFormat"
                    }
                )
            }

            logRepository.info(
                "NativeImageProcessingRepository",
                "Native processing completed: input=${input.displayName}, outputBytes=${outputBytes.size}"
            )

            if (cancelRequested) {
                throw CancellationException("Local processing canceled")
            }

            val outputWidth = resolvedSize.width
            val outputHeight = resolvedSize.height
            try {
                validateEncodedOutput(
                    encodedBytes = outputBytes,
                    expectedWidth = outputWidth,
                    expectedHeight = outputHeight,
                    displayName = input.displayName
                )
            } catch (throwable: Throwable) {
                if (cancelRequested) {
                    throw CancellationException("Local processing canceled")
                }
                onNativeGpuFailure?.invoke()
                throw throwable
            }

            if (cancelRequested) {
                throw CancellationException("Local processing canceled")
            }

            NativeProcessResult(
                outputFile = outputFile,
                inputWidth = decoded.width,
                inputHeight = decoded.height,
                outputWidth = outputWidth,
                outputHeight = outputHeight,
                encodedBytes = outputBytes,
            )
        }

        override fun close() {
            val ptrToRelease = synchronized(lifecycleLock) {
                val currentPtr = enginePtr
                enginePtr = 0L
                currentPtr
            }
            if (ptrToRelease == 0L) {
                return
            }
            runCatching {
                engineBackend.release(ptrToRelease)
            }.onFailure { throwable ->
                logRepository.warning(
                    "NativeImageProcessingRepository",
                    "Failed to release native engine: ${throwable.message}"
                )
            }
            onSessionClosed()
        }

        private fun decodeInput(input: ResolvedImageInput): DecodedRgbImage? {
            return decodeRgb(
                resolver = context.contentResolver,
                uri = input.uri,
                displayName = input.displayName,
                mimeType = input.mimeType,
                sizeBytes = input.sizeBytes,
                context = context
            ) { message ->
                logRepository.error("NativeImageProcessingRepository", message)
            }
        }

        private fun validateEncodedOutput(
            encodedBytes: ByteArray,
            expectedWidth: Int,
            expectedHeight: Int,
            displayName: String
        ) {
            require(encodedBytes.isNotEmpty()) { "Output image buffer is empty: $displayName" }
            val bounds = decodeEncodedImageBounds(encodedBytes)
            require(bounds != null) {
                "Encoded output is not decodable: $displayName"
            }
            val (decodedWidth, decodedHeight) = bounds
            require(decodedWidth == expectedWidth && decodedHeight == expectedHeight) {
                "Output dimensions mismatch for $displayName: actual=${decodedWidth}x${decodedHeight}, " +
                    "expected=${expectedWidth}x${expectedHeight}"
            }
        }

        private fun writeOutputBytes(
            file: File,
            encodedBytes: ByteArray
        ) {
            require(encodedBytes.isNotEmpty()) { "Output image buffer is empty" }
            val outputPath = file.absolutePath
            // 固定条带写锁：64 个锁对象按路径 hash 取模。替代按路径
            // computeIfAbsent 的无界锁表（永不清理，长批次下持续增长）；
            // 不同路径偶发碰撞只会短暂串行，内存有界。
            val pathLock = FILE_WRITE_LOCK_STRIPES[
                (outputPath.hashCode() % FILE_WRITE_LOCK_STRIPE_COUNT + FILE_WRITE_LOCK_STRIPE_COUNT) %
                    FILE_WRITE_LOCK_STRIPE_COUNT
            ]
            synchronized(pathLock) {
                val parent = file.parentFile
                if (parent != null) {
                    if (parent.exists() && !parent.isDirectory) {
                        throw IOException("Output parent is not a directory: ${parent.absolutePath}")
                    }
                    if (!parent.exists() && !parent.mkdirs()) {
                        throw IOException("Failed to create output directory: ${parent.absolutePath}")
                    }
                }

                if (file.exists() && file.isDirectory) {
                    logRepository.warning(
                        "NativeImageProcessingRepository",
                        "Output target is a directory, removing stale directory: $outputPath"
                    )
                    if (!file.deleteRecursively()) {
                        throw IOException("Output target is a directory and cannot be removed: $outputPath")
                    }
                }

                logOutputPathState(file = file, stage = "before_write")

                val tempFile = File(
                    parent,
                    "${file.name}.tmp-${System.nanoTime()}-${Thread.currentThread().id}"
                )

                try {
                    FileOutputStream(tempFile).use { output ->
                        output.write(encodedBytes)
                        output.fd.sync()
                    }

                    moveTempFileAtomically(tempFile = tempFile, outputFile = file)
                } catch (throwable: Throwable) {
                    if (!isExistsConflict(throwable)) {
                        throw throwable
                    }

                    logRepository.warning(
                        "NativeImageProcessingRepository",
                        "Output write conflict detected for $outputPath, attempting cleanup and retry: ${throwable.message}"
                    )
                    logOutputPathState(file = file, stage = "conflict_retry_before_cleanup")

                    if (file.exists()) {
                        if (!file.delete()) {
                            file.deleteRecursively()
                        }
                    }

                    moveTempFileAtomically(tempFile = tempFile, outputFile = file)
                } finally {
                    if (tempFile.exists()) {
                        tempFile.delete()
                    }
                    logOutputPathState(file = file, stage = "after_write")
                }
            }
        }

        private fun moveTempFileAtomically(
            tempFile: File,
            outputFile: File
        ) {
            val sourcePath = tempFile.toPath()
            val destinationPath = outputFile.toPath()
            try {
                Files.move(
                    sourcePath,
                    destinationPath,
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(
                    sourcePath,
                    destinationPath,
                    StandardCopyOption.REPLACE_EXISTING
                )
            }
        }

        private fun logOutputPathState(
            file: File,
            stage: String
        ) {
            val parent = file.parentFile
            val parentState = if (parent == null) {
                "parent=<none>"
            } else {
                "parent=${parent.absolutePath}, exists=${parent.exists()}, isDir=${parent.isDirectory}, canWrite=${parent.canWrite()}"
            }
            logRepository.info(
                "NativeImageProcessingRepository",
                "Output state[$stage]: path=${file.absolutePath}, exists=${file.exists()}, isFile=${file.isFile}, isDir=${file.isDirectory}, canWrite=${file.canWrite()}, $parentState"
            )
        }

    }

    companion object {
        private const val DEVICE_TYPE_CPU = 0
        private const val DEVICE_TYPE_GPU = 1
        private const val DEFAULT_SCALE_FACTOR = 2
        private const val VALIDATION_OUTPUT_FORMAT = "png"
        private const val DEFAULT_OUTPUT_QUALITY = 90
        private const val GPU_VALIDATION_INPUT_SIZE = 96
        private const val GPU_VALIDATION_MIN_DYNAMIC_RANGE = 24
        private const val GPU_VALIDATION_MIN_STD_DEV = 8.0
        private const val FILE_WRITE_LOCK_STRIPE_COUNT = 64
        private val FILE_WRITE_LOCK_STRIPES: Array<Any> = Array(FILE_WRITE_LOCK_STRIPE_COUNT) { Any() }

        private fun resolveAppVersionCode(context: Context): Long {
            return runCatching {
                val packageInfo = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    context.packageManager.getPackageInfo(
                        context.packageName,
                        PackageManager.PackageInfoFlags.of(0)
                    )
                } else {
                    @Suppress("DEPRECATION")
                    context.packageManager.getPackageInfo(context.packageName, 0)
                }
                PackageInfoCompat.getLongVersionCode(packageInfo)
            }.getOrDefault(0L)
        }
    }
}
