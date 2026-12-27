package io.upix.nativelib

import androidx.annotation.VisibleForTesting
import io.upix.data.repository.EncoderSettings

object NCNNEngine {
    init {
        System.loadLibrary("upix-native")
    }

    external fun nativeInit(deviceType: Int): Long
    external fun nativeLoadModel(enginePtr: Long, modelPath: String): Boolean
    external fun nativeGetLastError(): String?
    external fun nativeCapabilities(): String

    /**
     * AVIF capabilities of the paired PC, learned from the latest successful
     * pairing handshake (CONNECT_RESPONSE caps fields). Same comma-token
     * format as [nativeCapabilities]; empty = nothing learned / no PC.
     */
    external fun nativePeerCapabilities(): String
    /**
     * Local on-device processing progress callback (native engine -> Kotlin).
     * [stage]: 0 = tile inference ([percent] 0..100, [etaSeconds] >= 0, 0 = unknown),
     * 1 = encoding output.
     */
    fun interface LocalProgressListener {
        fun onProgress(stage: Int, percent: Int, etaSeconds: Int)
    }

    external fun nativeProcessImage(
        enginePtr: Long,
        inputImage: ByteArray,
        width: Int,
        height: Int,
        channels: Int,
        outputFormat: String,
        outputQuality: Int,
        pngLevel: Int,
        jpegSubsampling: Int,
        webpMethod: Int,
        webpLossless: Boolean,
        avifSpeed: Int,
        avifSubsampling: Int,
        avifThreads: Int,
        outputScale: Double,
        outputWidth: Int,
        outputHeight: Int,
        resizeFilter: String,
        metadataBytes: ByteArray?,
        progressListener: LocalProgressListener? = null,
        ttaMode: Boolean = false,
        doubleUpscale: Boolean = false
    ): ByteArray?

    /**
     * Signals cancellation for an in-flight local inference on [enginePtr].
     * Lock-free, thread-safe, and non-blocking: sets the per-session native
     * atomic cancel flag with release memory ordering so TileProcessor halts at
     * the next tile, TTA, or two-pass boundary. Safe to call with 0.
     */
    external fun nativeCancelLocalTask(enginePtr: Long)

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
        progressListener: LocalProgressListener? = null,
        ttaMode: Boolean = false,
        doubleUpscale: Boolean = false
    ): ByteArray? = nativeProcessImage(
        enginePtr = enginePtr,
        inputImage = inputImage,
        width = width,
        height = height,
        channels = channels,
        outputFormat = outputFormat,
        outputQuality = outputQuality,
        pngLevel = encoderSettings.pngLevel,
        jpegSubsampling = encoderSettings.jpegSubsampling,
        webpMethod = encoderSettings.webpMethod,
        webpLossless = encoderSettings.webpLossless,
        avifSpeed = encoderSettings.avifSpeed,
        avifSubsampling = encoderSettings.avifSubsampling,
        avifThreads = encoderSettings.avifThreads,
        outputScale = outputScale,
        outputWidth = outputWidth,
        outputHeight = outputHeight,
        resizeFilter = resizeFilter,
        metadataBytes = metadataBytes,
        progressListener = progressListener,
        ttaMode = ttaMode,
        doubleUpscale = doubleUpscale
    )
    /**
     * PC 任务进度回调（PC→手机流式 TASK_PROGRESS）。[stage] 0=推理中（此时
     * [percent]/[etaSeconds] 有效），1=推理完成、PC 正在编码结果。
     */
    fun interface DistributedProgressListener {
        fun onProgress(stage: Int, percent: Int, etaSeconds: Int)
    }

    /**
     * 打开持久分布式会话：TCP 连接 + ECDH 握手 + 配对，整批任务只做一次。
     * 返回句柄（0=失败，详情走 [nativeGetLastError]）。
     */
    external fun nativeOpenDistributedSession(
        host: String,
        port: Int,
        peerPubKeyB64: String
    ): Long

    /**
     * 在打开的会话上上传一张图（seal + 发送 CLIENT_SUBMIT）。与接收拆分，
     * 调用方可在 PC 还在算第 N 张时先把第 N+1 张推上去。>4MB 的输入走
     * 分块格式（struct 帧 + ≤8MB CLIENT_DATA 续帧，削峰值内存）；
     * [allowChunked]=false 强制旧式单帧（对不支持分块的旧 PC 的降级重发）。
     */
    external fun nativeSendDistributedTask(
        handle: Long,
        modelName: String,
        tileSize: Int,
        tileOverlap: Int,
        inputFormat: String,
        inputImage: ByteArray,
        outputFormat: String,
        outputQuality: Int,
        pngLevel: Int,
        jpegSubsampling: Int,
        webpMethod: Int,
        webpLossless: Boolean,
        avifSpeed: Int,
        avifSubsampling: Int,
        avifThreads: Int,
        outputScale: Double,
        outputWidth: Int,
        outputHeight: Int,
        resizeFilter: String,
        allowChunked: Boolean
    ): Boolean

    fun sendDistributedTask(
        handle: Long,
        modelName: String,
        tileSize: Int,
        tileOverlap: Int,
        inputFormat: String,
        inputImage: ByteArray,
        outputFormat: String,
        outputQuality: Int,
        encoderSettings: EncoderSettings = EncoderSettings(),
        outputScale: Double = 0.0,
        outputWidth: Int = 0,
        outputHeight: Int = 0,
        resizeFilter: String = "lanczos",
        allowChunked: Boolean = true
    ): Boolean = nativeSendDistributedTask(
        handle = handle,
        modelName = modelName,
        tileSize = tileSize,
        tileOverlap = tileOverlap,
        inputFormat = inputFormat,
        inputImage = inputImage,
        outputFormat = outputFormat,
        outputQuality = outputQuality,
        pngLevel = encoderSettings.pngLevel,
        jpegSubsampling = encoderSettings.jpegSubsampling,
        webpMethod = encoderSettings.webpMethod,
        webpLossless = encoderSettings.webpLossless,
        avifSpeed = encoderSettings.avifSpeed,
        avifSubsampling = encoderSettings.avifSubsampling,
        avifThreads = encoderSettings.avifThreads,
        outputScale = outputScale,
        outputWidth = outputWidth,
        outputHeight = outputHeight,
        resizeFilter = resizeFilter,
        allowChunked = allowChunked
    )

    /**
     * 阻塞等待当前任务结果，期间把 PC 的进度帧转发给 [progressListener]
     * （可空）。返回编码后的输出字节；null=失败（nativeGetLastError，
     * "Distributed task failed:" 前缀表示 PC 侧任务错误、会话仍可用）。
     * 内部通过 poll + eventfd 阻塞等待：[nativeCancelDistributedTask] 置位并
     * 触发 eventfd 后，接收线程会立即唤醒并向 PC 发 MSG_TASK_CANCEL，在 PC
     * 回出终止响应（"canceled"）或耗尽排空超时后返回 "Distributed task canceled..." 错误。
     */
    external fun nativeReceiveDistributedResult(
        handle: Long,
        progressListener: DistributedProgressListener?
    ): ByteArray?

    /**
     * 请求取消该会话上在途的远程任务（线程安全、非阻塞）：置取消标志并向
     * 会话的 eventfd 写入唤醒信号，使阻塞中的 [nativeReceiveDistributedResult]
     * 立即唤醒发出 MSG_TASK_CANCEL 并尽快以"已取消"返回。无在途任务时为空操作。
     */
    external fun nativeCancelDistributedTask(handle: Long): Boolean

    /** 关闭并释放会话句柄；0 与重复关闭安全。 */
    external fun nativeCloseDistributedSession(handle: Long)

    /**
     * Decodes an encoded image buffer into packed RGB888 pixels (native input
     * path: jpg/png/webp; also the AVIF fallback when the platform decoder is
     * unavailable). [format] selects the decoder (jpg/png/webp/avif).
     * [exifOrientation] is the raw EXIF code (1-8, 1 = none) for formats whose
     * EXIF only Kotlin can parse (png/webp); JPEG orientation is parsed
     * natively. [outMeta] receives `[width, height, channels]`; optional
     * [outImageMetadata] (length >= 1) receives serialized `ImageMetadata`
     * bytes (or null when none). Returns the pixel bytes or null.
     */
    external fun nativeDecodeImage(
        encodedImage: ByteArray,
        format: String,
        exifOrientation: Int,
        outMeta: LongArray,
        outImageMetadata: Array<ByteArray?>? = null
    ): ByteArray?

    /**
     * Extracts and serializes container metadata (EXIF with Orientation reset
     * to 1, ICC profile, PNG metadata chunks) from encoded image bytes without
     * decoding pixels. Used by the BitmapFactory fallback decode route; returns
     * null when no supported metadata is present or on parse error.
     */
    external fun nativeExtractMetadata(encodedImage: ByteArray): ByteArray?

    external fun nativeGetScaleFactor(enginePtr: Long): Int
    external fun nativeGetCurrentDevice(enginePtr: Long): Int
    external fun nativeGetHardwareId(enginePtr: Long): String?
    external fun nativeRelease(enginePtr: Long)

    /**
     * Force-releases ncnn's process-global Vulkan GPU stack when no native
     * Engine instance is alive, then purges unused native heap pages.
     * Safe to invoke off the main thread on Android memory-trim callbacks.
     */
    external fun nativeReleaseGpuMemory(): Boolean

    /**
     * Diagnostic: runs one whole-image inference and returns a per-blob
     * value-range report, marking the first layer with non-finite output.
     */
    external fun nativeDebugBlobScan(
        enginePtr: Long,
        inputImage: ByteArray,
        width: Int,
        height: Int,
        channels: Int
    ): String?

    /**
     * Diagnostic: redirects the process's stderr to [path] so ncnn's
     * NCNN_LOGE output (stderr, invisible in logcat) can be pulled.
     */
    external fun nativeRedirectStderr(path: String): Boolean

    /**
     * Scans encoded image bytes for this tool's own SR XMP marker.
     * Returns "model|scale|ts" for a marked input, null otherwise
     * (including unreadable input — callers treat that as "process").
     */
    external fun nativeProbeSrMarker(encodedImage: ByteArray): String?
}

/**
 * Compile-time native build capabilities, probed once from
 * [NCNNEngine.nativeCapabilities] (comma-separated tokens built into
 * libupix-native.so; see the avif-encoder/avif-decoder options in the root
 * xmake.lua). `false` in the default lean build:
 *
 *  - [avifEncode]  on-device AVIF output (libavif+aom, +~4.9 MB arm64 .so)
 *  - [avifDecode]  native AVIF input decode (libavif+dav1d, +~0.9 MB), the
 *    fallback below the platform decoder's API 31 floor
 */
object NativeCapabilities {
    val avifEncode: Boolean by lazy { probe("avif-encode") }
    val avifDecode: Boolean by lazy { probe("avif-decode") }

    /**
     * Baseline native decoders (libjpeg/libpng/libwebp) are usable for the
     * input path, so [decodeRgb] can skip BitmapFactory entirely. Always
     * present in current builds; an older .so reports it as absent and the
     * platform decoder stays in charge.
     */
    val nativeDecode: Boolean by lazy { probe("native-decode") }

    private fun probe(capability: String): Boolean = runCatching {
        NCNNEngine.nativeCapabilities()
            .split(',')
            .any { it.trim().equals(capability, ignoreCase = true) }
    }.getOrDefault(false)
}

/**
 * Capabilities of the currently paired PC, refreshed from the native
 * layer after each pairing handshake ([NCNNEngine.nativePeerCapabilities]).
 * The native side clears the flags when a new pairing attempt starts, so a
 * stale PC's support never outlives its connection. Consumers:
 *
 *  - [CoordinatorClient] input preflight (AVIF input needs PC avif-decode)
 *  - output-format gating (AVIF output needs PC avif-encode)
 *  - [submitAhead] lets the run engine keep one task uploaded-but-unreceived
 *    (upload N+1 while the PC computes N; CONNECT_RESPONSE.pipeline_depth)
 *  - [deepPipeline] raises that to two outstanding uploads (N+1 AND N+2), so
 *    the phone's post-receive persist/commit overlaps with PC inference
 */
object PeerCapabilities {
    @Volatile
    var avifEncode: Boolean = false
        private set

    @Volatile
    var avifDecode: Boolean = false
        private set

    @Volatile
    var submitAhead: Boolean = false
        private set

    /**
     * PC runs a multi-worker pump (CONNECT_RESPONSE.pipeline_depth >= 2):
     * upload N+2 while awaiting result N — on top of [submitAhead]'s N+1 — so
     * the phone's persist/commit of result N overlaps with PC inference.
     */
    @Volatile
    var deepPipeline: Boolean = false
        private set

    /** PC coordinator advertises support for ClientTaskSubmit custom sizing tail. */
    @Volatile
    var customSizing: Boolean = false
        private set

    /** Re-read the comma-token string the last handshake published. */
    fun refresh() {
        val caps = runCatching { NCNNEngine.nativePeerCapabilities() }.getOrDefault("")
        avifEncode = caps.split(',').any { it.trim().equals("avif-encode", true) }
        avifDecode = caps.split(',').any { it.trim().equals("avif-decode", true) }
        submitAhead = caps.split(',').any { it.trim().equals("pipeline-ahead", true) }
        deepPipeline = caps.split(',').any { it.trim().equals("pipeline-deep", true) }
        customSizing = caps.split(',').any { it.trim().equals("custom-sizing", true) }
    }

    /** Forget everything (disconnect / switching endpoints). */
    fun reset() {
        avifEncode = false
        avifDecode = false
        submitAhead = false
        deepPipeline = false
        customSizing = false
    }
}

/**
 * Tracks whether a local native engine has been initialized in the current
 * process without touching [NCNNEngine] (which eagerly loads `libupix-native.so`
 * in its class initializer). Memory-trim callbacks consult this flag so
 * trimming before any local processing never loads the native library.
 */
object NativeEngineState {
    @Volatile
    var isLocalEngineInitialized: Boolean = false
        private set

    fun markLocalEngineInitialized() {
        isLocalEngineInitialized = true
    }

    @VisibleForTesting
    internal fun resetForTesting() {
        isLocalEngineInitialized = false
    }
}
