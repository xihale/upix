package io.upix.data.repository

import android.content.ContentResolver
import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Matrix
import android.net.Uri
import android.provider.OpenableColumns
import androidx.exifinterface.media.ExifInterface
import io.upix.R
import io.upix.nativelib.NCNNEngine
import io.upix.nativelib.NativeCapabilities
import io.upix.util.AppLocale
import java.io.ByteArrayInputStream
import java.io.File
import java.io.FileDescriptor
import java.io.FileInputStream
import java.io.IOException
import java.io.InputStream
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.channels.SeekableByteChannel

/** Decoded RGB888 image payload handed to the native layer. */
data class DecodedRgbImage(
    val width: Int,
    val height: Int,
    val rgbBytes: ByteArray,
    val metadataBytes: ByteArray? = null
)

internal const val RGB_CHANNELS = 3

private const val MAX_RGB_BUFFER_HEAP_RATIO = 0.85
private const val ANDROID_AVIF_DECODE_SDK = 31

/** 单个输入（远程处理上传用）的编码字节上限：256 MB，超过按失败处理而非 OOM。 */
internal const val MAX_ENCODED_INPUT_BYTES: Long = 256L * 1024 * 1024

/**
 * Decodes [uri] into a packed RGB (3 bytes/pixel) buffer for the native layer.
 *
 * Two routes, chosen by [decodeRouteFor]:
 *  - jpeg/png/webp on a build with the native decoders: the encoded bytes go
 *    straight to libjpeg/libpng/libwebp ([NCNNEngine.nativeDecodeImage]) and
 *    come back as packed RGB888 with the JPEG EXIF orientation baked in. No
 *    Bitmap, no ARGB->RGB strip extraction: a 12MP input keeps one RGB frame
 *    (36MB) on the Java heap instead of Bitmap (48MB) + rotated copy (48MB) +
 *    strip buffer.
 *  - everything else (AVIF, HEIF, GIF, unknown, or a failed native decode):
 *    the platform decoder, then row-wise ARGB->RGB extraction. EXIF rotation
 *    is applied by remapping destination indices while reading strips, so no
 *    whole-image `createBitmap` copy either.
 *
 * Returns null on any failure; [onError] receives a diagnostic message the
 * caller can log with its own tag.
 */
internal fun decodeRgb(
    resolver: ContentResolver,
    uri: Uri,
    displayName: String? = null,
    mimeType: String? = null,
    sizeBytes: Long? = null,
    context: Context? = null,
    onError: (message: String) -> Unit
): DecodedRgbImage? {
    val label = displayName ?: uri.toString()
    val resolvedMimeType = mimeType?.trim()?.takeIf { it.isNotEmpty() }
        ?: runCatching { resolver.getType(uri) }.getOrNull()
    val format = encodedFormatFor(
        displayName = displayName,
        mimeType = resolvedMimeType
    )

    var preExtractedMetadata: ByteArray? = null
    var triedNativeFirst = false
    if (format != null &&
        decodeRouteFor(format, NativeCapabilities.nativeDecode) == DecodeRoute.NATIVE_FIRST
    ) {
        // 编码字节读取沿用远程上传路径的双重大小防护（声明值 + 实际值）。
        val encoded = readEncodedBytes(
            resolver = resolver,
            uri = uri,
            displayName = label,
            mimeType = resolvedMimeType,
            sizeBytes = sizeBytes
        ) { message -> onError(message) }
            ?: return null
        val nativeDecoded = decodeNativeRgb(
            encodedBytes = encoded.first,
            format = format,
            // JPEG 朝向由 native 解析；PNG/WebP 只有 Kotlin 的 ExifInterface 认，
            // 得把朝向码传下去，否则竖拍图会被躺着放大。
            exifOrientation = nativeDecodeOrientationCode(format) {
                exifOrientationCodeOf(encoded.first)
            },
            label = label,
            onError = onError
        )
        if (nativeDecoded != null) {
            return nativeDecoded
        }
        // native 解码器拒绝了合法输入（子格式/版本差异）：先从已读字节提取
        // 元数据再释放编码缓冲，避免回退平台解码时重读 URI 或抬高峰值堆占用。
        triedNativeFirst = true
        preExtractedMetadata = extractMetadataFromEncodedBytes(encoded.first)
    }

    val bitmap = runCatching {
        resolver.openInputStream(uri)?.use { inputStream ->
            BitmapFactory.decodeStream(inputStream)
        }
    }.onFailure { throwable ->
        onError("Unable to read input URI $uri: ${throwable.message}")
    }.getOrNull()
    if (bitmap == null) {
        if (isAvifName(displayName) || resolvedMimeType?.equals("image/avif", ignoreCase = true) == true) {
            // 平台解码器不认（API 26-30 或 OEM 差异）：带 native dav1d 的构建
            // 走 native 解码回退，精简构建维持错误提示。
            return decodeAvifNative(resolver, uri, label, context, onError)
        }
        return null
    }

    // 竖拍照片的 EXIF 朝向：解码后按朝向码烘焙，否则人像图会被横着放大。
    // 流只能读一次，EXIF 需要单独再开一个流。这里读的是原始朝向码 1..8，
    // 不是折叠后的角度：2/4/5/7 是镜像类朝向，折成纯旋转会画出镜像反了的图
    // （与 native exif::autorotate_image 不一致）。
    val orientationCode = readExifOrientationCode { resolver.openInputStream(uri) }

    val argbBitmap = if (bitmap.config == Bitmap.Config.ARGB_8888) {
        bitmap
    } else {
        val converted = bitmap.copy(Bitmap.Config.ARGB_8888, false)
        bitmap.recycle()
        converted ?: return null
    }

    val sourceWidth = argbBitmap.width
    val sourceHeight = argbBitmap.height
    if (sourceWidth <= 0 || sourceHeight <= 0) {
        argbBitmap.recycle()
        return null
    }

    // 朝向在条带读取时用下标重排烘焙：0 度是恒等映射，镜像码 2/4/5/7 先镜像
    // 再旋转，5..8 交换宽高。旧实现走 Matrix.createBitmap，会再要一张全尺寸
    // Bitmap（12MP 再 +48MB）。
    val (width, height) = exifOrientedDimensions(sourceWidth, sourceHeight, orientationCode)

    val rgbByteCount = width.toLong() * height.toLong() * RGB_CHANNELS
    if (rgbByteCount <= 0L || rgbByteCount > Int.MAX_VALUE.toLong()) {
        onError("Input image is too large to allocate RGB buffer: $width x $height")
        argbBitmap.recycle()
        return null
    }

    val stripRows = minOf(sourceHeight, (65_536 / sourceWidth).coerceIn(1, 64))
    if (!hasSufficientHeapForRgbBuffer(
            width = sourceWidth,
            stripRows = stripRows,
            rgbByteCount = rgbByteCount
        )
    ) {
        val runtime = Runtime.getRuntime()
        val used = runtime.totalMemory() - runtime.freeMemory()
        val available = (runtime.maxMemory() - used).coerceAtLeast(0L)
        onError(
            "Insufficient heap before RGB conversion: $width x $height, " +
                "required=${rgbByteCount}B, available=${available}B"
        )
        argbBitmap.recycle()
        return null
    }

    val rgbBytes = runCatching {
        ByteArray(rgbByteCount.toInt())
    }.onFailure { throwable ->
        onError("Failed to allocate RGB buffer for $uri (${width}x$height): ${throwable.message}")
    }.getOrNull() ?: run {
        argbBitmap.recycle()
        return null
    }

    val stripPixels = IntArray(sourceWidth * stripRows)
    var row = 0
    while (row < sourceHeight) {
        val batchRows = minOf(stripRows, sourceHeight - row)
        argbBitmap.getPixels(
            stripPixels,
            0,
            sourceWidth,
            0,
            row,
            sourceWidth,
            batchRows
        )
        for (stripRow in 0 until batchRows) {
            val sourceY = row + stripRow
            val stripBase = stripRow * sourceWidth
            for (sourceX in 0 until sourceWidth) {
                val pixel = stripPixels[stripBase + sourceX]
                val target = exifOrientedPixelIndex(
                    x = sourceX,
                    y = sourceY,
                    width = sourceWidth,
                    height = sourceHeight,
                    orientationCode = orientationCode
                ) * RGB_CHANNELS
                rgbBytes[target] = ((pixel shr 16) and 0xFF).toByte()
                rgbBytes[target + 1] = ((pixel shr 8) and 0xFF).toByte()
                rgbBytes[target + 2] = (pixel and 0xFF).toByte()
            }
        }
        row += batchRows
    }
    argbBitmap.recycle()

    val metadataBytes = if (triedNativeFirst) {
        preExtractedMetadata
    } else {
        extractFallbackMetadata(
            resolver = resolver,
            uri = uri,
            label = label,
            mimeType = resolvedMimeType,
            sizeBytes = sizeBytes
        )
    }

    return DecodedRgbImage(
        width = width,
        height = height,
        rgbBytes = rgbBytes,
        metadataBytes = metadataBytes
    )
}

/**
 * 轻量提取已读编码字节中的 EXIF/ICC/PNG 元数据（Orientation 已归 1）；
 * 失败或无原生库时静默降级返回 null，不阻断放大流程。
 */
internal fun extractMetadataFromEncodedBytes(
    encodedBytes: ByteArray,
    extractor: (ByteArray) -> ByteArray? = { bytes -> NCNNEngine.nativeExtractMetadata(bytes) }
): ByteArray? {
    if (encodedBytes.isEmpty() || encodedBytes.size > MAX_ENCODED_INPUT_BYTES) {
        return null
    }
    return runCatching { extractor(encodedBytes) }.getOrNull()?.takeIf { it.isNotEmpty() }
}

private fun extractFallbackMetadata(
    resolver: ContentResolver,
    uri: Uri,
    label: String,
    mimeType: String? = null,
    sizeBytes: Long? = null
): ByteArray? {
    val encoded = readEncodedBytes(
        resolver = resolver,
        uri = uri,
        displayName = label,
        mimeType = mimeType,
        sizeBytes = sizeBytes
    ) { _ -> } ?: return null
    return extractMetadataFromEncodedBytes(encoded.first)
}

/**
 * native 解码主路径：编码字节 → libjpeg/libpng/libwebp → 打包 RGB888
 * （JPEG 的 EXIF 朝向在 native 侧烘焙，见 nativeDecodeImage）。失败返回 null
 * 并记录原因，调用方回退平台解码。
 */
private fun decodeNativeRgb(
    encodedBytes: ByteArray,
    format: String,
    exifOrientation: Int,
    label: String,
    onError: (message: String) -> Unit
): DecodedRgbImage? {
    if (encodedBytes.isEmpty() || encodedBytes.size > MAX_ENCODED_INPUT_BYTES) {
        onError("Input has invalid size (${encodedBytes.size} bytes): $label")
        return null
    }
    val meta = LongArray(3)
    val outImageMetadata = arrayOfNulls<ByteArray>(1)
    val pixels = runCatching {
        NCNNEngine.nativeDecodeImage(
            encodedImage = encodedBytes,
            format = format,
            exifOrientation = exifOrientation,
            outMeta = meta,
            outImageMetadata = outImageMetadata
        )
    }.onFailure { throwable ->
        onError("Native decode failed for $label: ${throwable.message}")
    }.getOrNull() ?: run {
        val nativeError = runCatching { NCNNEngine.nativeGetLastError() }
            .getOrNull().orEmpty().trim()
        onError(
            if (nativeError.isBlank()) {
                "Native decode returned no pixels for $label"
            } else {
                "Native decode returned no pixels for $label ($nativeError)"
            }
        )
        return null
    }
    return decodedRgbFromNative(
        pixels = pixels,
        meta = meta,
        metadataBytes = outImageMetadata[0],
        label = label,
        onError = onError
    )
}

/** 校验 native 解码产物（尺寸、字节数、堆余量）并包装成 [DecodedRgbImage]。 */
private fun decodedRgbFromNative(
    pixels: ByteArray,
    meta: LongArray,
    metadataBytes: ByteArray? = null,
    label: String,
    onError: (message: String) -> Unit
): DecodedRgbImage? {
    val width = meta[0].toInt()
    val height = meta[1].toInt()
    val rgbByteCount = width.toLong() * height.toLong() * RGB_CHANNELS
    if (width <= 0 || height <= 0 || rgbByteCount > Int.MAX_VALUE ||
        pixels.size != rgbByteCount.toInt()
    ) {
        onError(
            "Native decode produced invalid output for $label: " +
                "${width}x$height, bytes=${pixels.size}"
        )
        return null
    }
    if (!hasSufficientHeapForRgbBuffer(width = width, stripRows = 0, rgbByteCount = rgbByteCount)) {
        onError("Insufficient heap for decoded image: ${width}x$height ($label)")
        return null
    }
    return DecodedRgbImage(
        width = width,
        height = height,
        rgbBytes = pixels,
        metadataBytes = metadataBytes
    )
}

private fun hasSufficientHeapForRgbBuffer(
    width: Int,
    stripRows: Int,
    rgbByteCount: Long
): Boolean {
    val runtime = Runtime.getRuntime()
    val used = runtime.totalMemory() - runtime.freeMemory()
    val available = runtime.maxMemory() - used
    val estimatedAdditionalBytes = rgbByteCount + (width.toLong() * stripRows.toLong() * Int.SIZE_BYTES)
    val safeBudget = (available * MAX_RGB_BUFFER_HEAP_RATIO).toLong()
    return estimatedAdditionalBytes <= safeBudget
}

/**
 * Native AVIF 解码回退（需构建携带 libavif+dav1d，见 NativeCapabilities）。
 * 平台 BitmapFactory 解不了 AVIF 的场合（API 26-30、OEM 解码器缺陷）由这里
 * 兜底。AVIF 的朝向放在容器 irot/imir box 中而非 EXIF，native 解码已按
 * libavif 语义处理；此处不做 EXIF 旋转（AVIF 输入无 EXIF 朝向）。
 */
private fun decodeAvifNative(
    resolver: ContentResolver,
    uri: Uri,
    label: String,
    context: Context?,
    onError: (message: String) -> Unit
): DecodedRgbImage? {
    if (!NativeCapabilities.avifDecode) {
        onError(avifDecodeErrorMessage(label, context))
        return null
    }
    val bytes = runCatching {
        resolver.openInputStream(uri)?.use { stream -> stream.readBytes() }
    }.onFailure { throwable ->
        onError("Unable to read AVIF input $uri: ${throwable.message}")
    }.getOrNull() ?: return null
    if (bytes.isEmpty() || bytes.size > MAX_ENCODED_INPUT_BYTES) {
        onError("AVIF input has invalid size (${bytes.size} bytes): $label")
        return null
    }
    val meta = LongArray(3)
    val outImageMetadata = arrayOfNulls<ByteArray>(1)
    val pixels = runCatching {
        NCNNEngine.nativeDecodeImage(bytes, "avif", 1, meta, outImageMetadata)
    }.onFailure { throwable ->
        onError("Native AVIF decode failed for $label: ${throwable.message}")
    }.getOrNull()
    if (pixels == null) {
        val nativeError = runCatching { NCNNEngine.nativeGetLastError() }
            .getOrNull().orEmpty().trim()
        val localizedCtx = context?.let(AppLocale::localizedContext)
        onError(
            if (nativeError.isNotBlank()) {
                localizedCtx?.getString(
                    R.string.processing_error_avif_native_decode_with_reason,
                    label,
                    nativeError
                ) ?: "Failed to decode AVIF: $label ($nativeError)"
            } else {
                localizedCtx?.getString(
                    R.string.processing_error_avif_native_decode,
                    label
                ) ?: "Failed to decode AVIF: $label"
            }
        )
        return null
    }
    return decodedRgbFromNative(
        pixels = pixels,
        meta = meta,
        metadataBytes = outImageMetadata[0],
        label = label,
        onError = onError
    )
}

/** Output encoding format requested from the native layer for [file]'s extension. */
internal fun outputFormatFor(file: File): String {
    return outputFormatForExtension(file.extension)
}

internal fun decodeEncodedImageBounds(encodedBytes: ByteArray): Pair<Int, Int>? {
    val options = BitmapFactory.Options().apply {
        inJustDecodeBounds = true
    }
    BitmapFactory.decodeByteArray(encodedBytes, 0, encodedBytes.size, options)
    if (options.outWidth > 0 && options.outHeight > 0) {
        return options.outWidth to options.outHeight
    }
    return AvifFormat.sniffDimensions(encodedBytes)
}

internal fun isAvifName(name: String?): Boolean {
    return name?.substringAfterLast('.', "")?.equals("avif", ignoreCase = true) == true
}

internal fun avifDecodeErrorMessage(label: String, context: Context? = null): String {
    val localizedCtx = context?.let(AppLocale::localizedContext)
    return if (android.os.Build.VERSION.SDK_INT < ANDROID_AVIF_DECODE_SDK) {
        localizedCtx?.getString(R.string.processing_error_avif_requires_android_12, label)
            ?: "Failed to decode AVIF (requires Android 12 or later): $label"
    } else {
        localizedCtx?.getString(R.string.processing_error_avif_decode, label)
            ?: "Failed to decode AVIF: $label"
    }
}

/**
 * True for EEXIST/"File exists" IO failures raced between a temp write and the
 * move onto the target — the retryable case shared by the output writers.
 */
internal fun isExistsConflict(throwable: Throwable): Boolean {
    return throwable is IOException &&
        (throwable.message?.contains("EEXIST", ignoreCase = true) == true ||
            throwable.message?.contains("File exists", ignoreCase = true) == true)
}

// ── SR 标记探测（planner 跳过已超分输入用）─────────────────────────

/** Bounded header/tail slice size (64 KiB) for SR marker probing. */
internal const val SR_MARKER_PROBE_WINDOW_BYTES: Int = 64 * 1024

/**
 * Sliding-window overlap (1 KiB) for non-seekable stream SR marker probing.
 * Exceeds kNamespaceUrn.size() (13) + kAttributeWindowBytes (512) in sr_marker.cpp.
 */
internal const val SR_MARKER_STREAM_OVERLAP_BYTES: Int = 1024

/** Parsed fields of a super-resolution marker found on an input image. */
data class SrMarkerInfo(
    val model: String,
    val scale: Int,
    val timestampSec: Long
)

/**
 * Probes [uri] for this tool's own SR marker using bounded reads:
 *  - Rejects inputs whose declared or actual size exceeds [MAX_ENCODED_INPUT_BYTES].
 *  - For seekable local (`file://`) and SAF (`content://`) files, reads at most
 *    64 KiB from the head (PNG iTXt / JPEG APP1 / AVIF meta) and, if no marker
 *    is found and the file is larger than 64 KiB, seeks to the last 64 KiB
 *    (WebP trailing XMP chunk / trailing AVIF meta).
 *  - For non-seekable streams (or when `openFileDescriptor` is unavailable),
 *    streams 64 KiB chunks with a 1 KiB sliding overlap and stops on the first
 *    match or at [MAX_ENCODED_INPUT_BYTES].
 *
 * Returns null when the input is not one of our outputs or cannot be read
 * (both mean "process normally"); [onError] gets a diagnostic only for read
 * or size-limit failures.
 */
internal fun probeSrMarker(
    resolver: ContentResolver,
    uri: Uri,
    displayName: String,
    sizeBytes: Long? = null,
    onError: (String) -> Unit
): SrMarkerInfo? = probeSrMarker(
    resolver = resolver,
    uri = uri,
    displayName = displayName,
    sizeBytes = sizeBytes,
    probeBytes = { bytes -> runCatching { NCNNEngine.nativeProbeSrMarker(bytes) }.getOrNull() },
    onError = onError
)

internal fun probeSrMarker(
    resolver: ContentResolver,
    uri: Uri,
    displayName: String,
    sizeBytes: Long? = null,
    maxBytes: Long = MAX_ENCODED_INPUT_BYTES,
    probeBytes: (ByteArray) -> String?,
    onError: (String) -> Unit
): SrMarkerInfo? {
    val declaredSize = sizeBytes?.takeIf { it >= 0L } ?: queryInputSizeBytes(resolver, uri)
    if (declaredSize != null && declaredSize > maxBytes) {
        onError(
            "Input exceeds ${maxBytes / (1024L * 1024)} MB limit " +
                "($declaredSize bytes): $displayName"
        )
        return null
    }

    if (uri.scheme.equals("file", ignoreCase = true)) {
        val path = uri.path
        if (path != null) {
            return runCatching {
                RandomAccessFile(File(path), "r").use { raf ->
                    probeSrMarkerFromChannel(
                        channel = raf.channel,
                        displayName = displayName,
                        maxBytes = maxBytes,
                        probeBytes = probeBytes,
                        onError = onError
                    )
                }
            }.onFailure { throwable ->
                onError("Failed to read $displayName for SR marker probe: ${throwable.message}")
            }.getOrNull()
        }
    }

    val pfd = runCatching { resolver.openFileDescriptor(uri, "r") }.getOrNull()
    if (pfd != null) {
        return runCatching {
            pfd.use { descriptor ->
                FileInputStream(descriptor.fileDescriptor).use { fis ->
                    val channel = fis.channel
                    val isSeekable = runCatching {
                        channel.size()
                        channel.position(0L)
                        true
                    }.getOrDefault(false)
                    if (isSeekable) {
                        probeSrMarkerFromChannel(
                            channel = channel,
                            displayName = displayName,
                            maxBytes = maxBytes,
                            probeBytes = probeBytes,
                            onError = onError
                        )
                    } else {
                        probeSrMarkerFromStream(
                            stream = fis,
                            displayName = displayName,
                            maxBytes = maxBytes,
                            probeBytes = probeBytes,
                            onError = onError
                        )
                    }
                }
            }
        }.onFailure { throwable ->
            onError("Failed to read $displayName for SR marker probe: ${throwable.message}")
        }.getOrNull()
    }

    return runCatching {
        resolver.openInputStream(uri)?.use { stream ->
            probeSrMarkerFromStream(
                stream = stream,
                displayName = displayName,
                maxBytes = maxBytes,
                probeBytes = probeBytes,
                onError = onError
            )
        }
    }.onFailure { throwable ->
        onError("Failed to read $displayName for SR marker probe: ${throwable.message}")
    }.getOrNull()
}

internal fun probeSrMarkerFromChannel(
    channel: SeekableByteChannel,
    displayName: String,
    maxBytes: Long = MAX_ENCODED_INPUT_BYTES,
    probeBytes: (ByteArray) -> String?,
    onError: (String) -> Unit
): SrMarkerInfo? {
    val size = channel.size()
    if (size > maxBytes) {
        onError(
            "Input exceeds ${maxBytes / (1024L * 1024)} MB limit " +
                "($size bytes): $displayName"
        )
        return null
    }
    if (size <= 0L) {
        return null
    }

    val headerLen = minOf(size, SR_MARKER_PROBE_WINDOW_BYTES.toLong()).toInt()
    val headerBytes = readChannelSlice(channel, offset = 0L, length = headerLen)
    if (headerBytes.isEmpty()) {
        return null
    }
    parseSrMarker(probeBytes(headerBytes))?.let { return it }

    if (size <= SR_MARKER_PROBE_WINDOW_BYTES.toLong()) {
        return null
    }

    val tailOffset = size - SR_MARKER_PROBE_WINDOW_BYTES.toLong()
    val tailBytes = readChannelSlice(
        channel = channel,
        offset = tailOffset,
        length = SR_MARKER_PROBE_WINDOW_BYTES
    )
    if (tailBytes.isEmpty()) {
        return null
    }
    return parseSrMarker(probeBytes(tailBytes))
}

internal fun probeSrMarkerFromStream(
    stream: InputStream,
    displayName: String,
    maxBytes: Long = MAX_ENCODED_INPUT_BYTES,
    probeBytes: (ByteArray) -> String?,
    onError: (String) -> Unit
): SrMarkerInfo? {
    val buffer = ByteArray(SR_MARKER_STREAM_OVERLAP_BYTES + SR_MARKER_PROBE_WINDOW_BYTES)
    var carryLen = 0
    var totalBytesRead = 0L

    while (true) {
        var chunkRead = 0
        var eof = false
        while (chunkRead < SR_MARKER_PROBE_WINDOW_BYTES) {
            val n = stream.read(
                buffer,
                carryLen + chunkRead,
                SR_MARKER_PROBE_WINDOW_BYTES - chunkRead
            )
            if (n <= 0) {
                eof = true
                break
            }
            totalBytesRead += n
            if (totalBytesRead > maxBytes) {
                onError(
                    "Input exceeds ${maxBytes / (1024L * 1024)} MB limit " +
                        "($totalBytesRead bytes): $displayName"
                )
                return null
            }
            chunkRead += n
        }

        if (chunkRead == 0) {
            return null
        }

        val windowLen = carryLen + chunkRead
        val probeSlice = if (windowLen == buffer.size) buffer else buffer.copyOf(windowLen)
        parseSrMarker(probeBytes(probeSlice))?.let { return it }

        if (eof) {
            return null
        }

        val nextCarry = minOf(windowLen, SR_MARKER_STREAM_OVERLAP_BYTES)
        System.arraycopy(buffer, windowLen - nextCarry, buffer, 0, nextCarry)
        carryLen = nextCarry
    }
}

private fun readChannelSlice(
    channel: SeekableByteChannel,
    offset: Long,
    length: Int
): ByteArray {
    if (length <= 0) return ByteArray(0)
    channel.position(offset)
    val bytes = ByteArray(length)
    val buffer = ByteBuffer.wrap(bytes)
    while (buffer.hasRemaining()) {
        val read = channel.read(buffer)
        if (read <= 0) {
            break
        }
    }
    val actual = buffer.position()
    return if (actual == length) bytes else bytes.copyOf(actual)
}

private fun parseSrMarker(raw: String?): SrMarkerInfo? {
    if (raw == null) return null
    val parts = raw.split('|')
    if (parts.size != 3) return null
    val scale = parts[1].toIntOrNull() ?: return null
    val timestampSec = parts[2].toLongOrNull() ?: return null
    return SrMarkerInfo(
        model = parts[0],
        scale = scale,
        timestampSec = timestampSec
    )
}

// ── EXIF 朝向（缩略图与 RGB 解码共用）──────────────────────────────

/**
 * 读取 EXIF 朝向角（0/90/180/270）。流只能消费一次，[openStream] 由调用方
 * 提供一条独立的新流；读不到或不含 EXIF 时返回 0。
 */
internal fun readExifOrientationDegrees(openStream: () -> InputStream?): Int {
    return exifOrientationDegrees(readExifOrientationCode(openStream))
}

/** 原始 EXIF 朝向码（1-8，非法/缺失折算成 1）。native 解码烘焙朝向用。 */
internal fun readExifOrientationCode(openStream: () -> InputStream?): Int {
    return runCatching {
        openStream()?.use { stream -> ExifInterface(stream).exifOrientationCode() } ?: 1
    }.getOrDefault(1)
}

/**
 * 从可 seek 的 [FileDescriptor] 读取 EXIF 朝向角（0/90/180/270）。
 * 调用方需先将文件偏移重置到 0；读不到或不含 EXIF 时返回 0。
 */
internal fun readExifOrientationDegrees(fileDescriptor: FileDescriptor): Int {
    return exifOrientationDegrees(readExifOrientationCode(fileDescriptor))
}

/** 从可 seek 的 [FileDescriptor] 读取原始 EXIF 朝向码（1-8，非法/缺失折算成 1）。 */
internal fun readExifOrientationCode(fileDescriptor: FileDescriptor): Int {
    return runCatching {
        ExifInterface(fileDescriptor).exifOrientationCode()
    }.recoverCatching {
        val fis = FileInputStream(fileDescriptor)
        runCatching { fis.channel.position(0L) }
        ExifInterface(fis).exifOrientationCode()
    }.getOrDefault(1)
}

/** 从已经读进内存的编码字节取 EXIF 朝向码（不用再开一条流）。 */
private fun exifOrientationCodeOf(encodedBytes: ByteArray): Int {
    return runCatching {
        ExifInterface(ByteArrayInputStream(encodedBytes)).exifOrientationCode()
    }.getOrDefault(1)
}

private fun ExifInterface.exifOrientationCode(): Int {
    val code = getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL)
    // EXIF 1..8；注意 ORIENTATION_ROTATE_270 是 8，比 ORIENTATION_TRANSVERSE(7) 大。
    return if (code in 1..8) code else ExifInterface.ORIENTATION_NORMAL
}

/** EXIF 朝向码 → 顺时针角度（**丢镜像**，仅用于缩略图等纯旋转场合；解码
 * 路径请用 [exifOrientedPixelIndex] 以免丢掉 2/4/5/7 的镜像）。 */
internal fun exifOrientationDegrees(code: Int): Int {
    return when (code) {
        ExifInterface.ORIENTATION_ROTATE_90,
        ExifInterface.ORIENTATION_TRANSPOSE -> 90

        ExifInterface.ORIENTATION_ROTATE_180,
        ExifInterface.ORIENTATION_FLIP_HORIZONTAL -> 180

        ExifInterface.ORIENTATION_ROTATE_270,
        ExifInterface.ORIENTATION_TRANSVERSE -> 270

        else -> 0
    }
}

/** 按角度顺时针旋转 [bitmap]；0 度原样返回。非 0 度时原 bitmap 会被回收。 */
internal fun applyExifRotation(bitmap: Bitmap, degrees: Int): Bitmap {
    val normalizedDegrees = ((degrees % 360) + 360) % 360
    if (normalizedDegrees == 0) {
        return bitmap
    }
    val matrix = Matrix().apply { postRotate(normalizedDegrees.toFloat()) }
    val rotated = Bitmap.createBitmap(bitmap, 0, 0, bitmap.width, bitmap.height, matrix, false)
    bitmap.recycle()
    return rotated
}

/**
 * Raw encoded image bytes read straight from [uri] — shipped as-is to the PC
 * for distributed jobs, so the phone never decodes (or holds raw pixels) and
 * the radio carries ~1/10 the data. Format comes from the display name's
 * extension, falling back to the content provider's mime type. Returns null
 * on any failure; [onError] receives a diagnostic message.
 *
 * 输入完全不可信（用户可从 SAF 选到任意文件）：读取前先查声明大小，读取后
 * 再校验实际大小，超过 [MAX_ENCODED_INPUT_BYTES] 直接判失败，绝不把超大
 * 文件整个读进堆里 OOM。
 */
internal fun readEncodedBytes(
    resolver: ContentResolver,
    uri: Uri,
    displayName: String,
    mimeType: String? = null,
    sizeBytes: Long? = null,
    onError: (String) -> Unit
): Pair<ByteArray, String>? {
    val ext = displayName.substringAfterLast('.', "").lowercase()
    val format = when (ext) {
        "png", "jpg", "jpeg", "webp", "avif" -> if (ext == "jpeg") "jpg" else ext
        else -> {
            val resolvedMime = mimeType?.trim()?.takeIf { it.isNotEmpty() }
                ?: runCatching { resolver.getType(uri) }.getOrNull()
            when (resolvedMime?.lowercase()) {
                "image/png" -> "png"
                "image/jpeg" -> "jpg"
                "image/webp" -> "webp"
                "image/avif" -> "avif"
                else -> "jpg"
            }
        }
    }
    // 先查大小（SAF 用 OpenableColumns.SIZE，file:// 用 length()），
    // 声明超限就不开流。声明可能缺失或不准，读完后再兜底校验一次。
    val declaredSize = sizeBytes?.takeIf { it >= 0L } ?: queryInputSizeBytes(resolver, uri)
    if (declaredSize != null && declaredSize > MAX_ENCODED_INPUT_BYTES) {
        onError(
            "Input exceeds ${MAX_ENCODED_INPUT_BYTES / (1024L * 1024)} MB limit " +
                "($declaredSize bytes): $displayName"
        )
        return null
    }
    return try {
        resolver.openInputStream(uri)?.use { stream ->
            val bytes = stream.readBytes()
            when {
                bytes.isEmpty() -> {
                    onError("Input is empty: $displayName")
                    null
                }
                bytes.size > MAX_ENCODED_INPUT_BYTES -> {
                    onError(
                        "Input exceeds ${MAX_ENCODED_INPUT_BYTES / (1024L * 1024)} MB limit " +
                            "(${bytes.size} bytes): $displayName"
                    )
                    null
                }
                else -> bytes to format
            }
        } ?: run {
            onError("Cannot open input stream: $displayName")
            null
        }
    } catch (e: IOException) {
        onError("Failed to read $displayName: ${e.message}")
        null
    }
}

/** 输入声明大小：file:// 走 [File.length]，content:// 查 [OpenableColumns.SIZE]；未知返回 null。 */
private fun queryInputSizeBytes(resolver: ContentResolver, uri: Uri): Long? {
    if (uri.scheme.equals("file", ignoreCase = true)) {
        val path = uri.path ?: return null
        return runCatching { File(path).length() }.getOrNull()
    }
    return runCatching {
        resolver.query(uri, arrayOf(OpenableColumns.SIZE), null, null, null)?.use { cursor ->
            if (!cursor.moveToFirst()) {
                return@use null
            }
            val sizeIndex = cursor.getColumnIndex(OpenableColumns.SIZE)
            if (sizeIndex != -1 && !cursor.isNull(sizeIndex)) {
                cursor.getLong(sizeIndex)
            } else {
                null
            }
        }
    }.getOrNull()
}
