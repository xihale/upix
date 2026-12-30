package io.upix.data.thumbnails

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.os.ParcelFileDescriptor
import android.provider.DocumentsContract
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.unit.IntSize
import androidx.core.net.toUri
import io.upix.data.repository.AvifFormat
import io.upix.data.repository.InputSourceSpec
import io.upix.data.repository.applyExifRotation
import io.upix.data.repository.isImageMimeOrName
import io.upix.data.repository.readExifOrientationDegrees
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileDescriptor
import java.io.FileInputStream
import java.io.InputStream
import java.nio.channels.FileChannel
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

private const val THUMBNAIL_TARGET_SIZE_PX = 192
private const val AVIF_HEADER_SNIFF_LIMIT_BYTES = 64 * 1024

internal data class DecodedThumbnail(
    val bitmap: ImageBitmap,
    val sourceSize: IntSize
)

private data class DecodedBitmapWithBounds(
    val bitmap: Bitmap,
    val sourceSize: IntSize
)

private data class SeekableDescriptor(
    val fileDescriptor: FileDescriptor,
    val inputStream: FileInputStream,
    val channel: FileChannel
)

private fun decodeQueueThumbnailWithBounds(
    context: Context,
    source: String,
    targetSizePx: Int
): DecodedThumbnail? {
    val normalizedSource = source.trim()
    if (normalizedSource.isBlank()) {
        return null
    }

    val sourceKey = thumbnailCacheKey(normalizedSource, targetSizePx)
    ThumbnailMemoryCache.getThumbnail(sourceKey)?.let { cachedBitmap ->
        val cachedSize = ThumbnailMemoryCache.getSourceDimensions(normalizedSource)
            ?: readImageDimensions(context = context, source = normalizedSource)?.also { dims ->
                ThumbnailMemoryCache.putSourceDimensions(normalizedSource, dims)
            }
            ?: IntSize(cachedBitmap.width, cachedBitmap.height)
        return DecodedThumbnail(bitmap = cachedBitmap, sourceSize = cachedSize)
    }

    val triedSources = LinkedHashSet<String>()

    fun tryCandidate(thumbnailSource: String): DecodedThumbnail? {
        if (!triedSources.add(thumbnailSource)) {
            return null
        }

        val candidateKey = thumbnailCacheKey(thumbnailSource, targetSizePx)
        ThumbnailMemoryCache.getThumbnail(candidateKey)?.let { cachedBitmap ->
            val cachedSize = ThumbnailMemoryCache.getSourceDimensions(thumbnailSource)
                ?: ThumbnailMemoryCache.getSourceDimensions(normalizedSource)
                ?: readImageDimensions(context = context, source = thumbnailSource)?.also { dims ->
                    ThumbnailMemoryCache.putSourceDimensions(thumbnailSource, dims)
                }
                ?: IntSize(cachedBitmap.width, cachedBitmap.height)
            ThumbnailMemoryCache.putThumbnail(sourceKey, cachedBitmap)
            ThumbnailMemoryCache.putSourceDimensions(normalizedSource, cachedSize)
            ThumbnailMemoryCache.putSourceCandidates(normalizedSource, listOf(thumbnailSource))
            return DecodedThumbnail(bitmap = cachedBitmap, sourceSize = cachedSize)
        }

        val orientedThumbnail = decodeThumbnailBitmap(
            context = context,
            source = thumbnailSource,
            targetSizePx = targetSizePx
        ) ?: return null

        val imageBitmap = orientedThumbnail.bitmap.asImageBitmap()
        val sourceSize = orientedThumbnail.sourceSize
        ThumbnailMemoryCache.putThumbnail(candidateKey, imageBitmap)
        ThumbnailMemoryCache.putThumbnail(sourceKey, imageBitmap)
        ThumbnailMemoryCache.putSourceDimensions(thumbnailSource, sourceSize)
        ThumbnailMemoryCache.putSourceDimensions(normalizedSource, sourceSize)
        ThumbnailMemoryCache.putSourceCandidates(normalizedSource, listOf(thumbnailSource))
        return DecodedThumbnail(bitmap = imageBitmap, sourceSize = sourceSize)
    }

    ThumbnailMemoryCache.getSourceCandidates(normalizedSource)?.forEach { cachedCandidate ->
        tryCandidate(cachedCandidate)?.let { return it }
    }

    val decodedSources = InputSourceSpec.decode(normalizedSource).orEmpty()
    val directSources = if (decodedSources.isEmpty()) {
        listOf(normalizedSource)
    } else {
        decodedSources
    }

    for (rawCandidate in directSources) {
        val candidate = rawCandidate.trim()
        if (candidate.isBlank()) {
            continue
        }
        val treePreview = resolveTreeSourceThumbnail(context = context, source = candidate)
        if (treePreview != null) {
            tryCandidate(treePreview)?.let { return it }
        }
        tryCandidate(candidate)?.let { return it }
    }
    return null
}

private fun decodeThumbnailBitmap(
    context: Context,
    source: String,
    targetSizePx: Int
): DecodedBitmapWithBounds? {
    withSeekableDescriptor(context = context, source = source) { seekable ->
        if (!rewindChannel(seekable.channel)) {
            return@withSeekableDescriptor
        }
        val bounds = decodeBounds(seekable.fileDescriptor) ?: return null
        if (!rewindChannel(seekable.channel)) {
            return@withSeekableDescriptor
        }
        val decodeOptions = createDecodeOptions(
            sourceWidth = bounds.width,
            sourceHeight = bounds.height,
            targetSizePx = targetSizePx
        )
        val thumbnail = BitmapFactory.decodeFileDescriptor(
            seekable.fileDescriptor,
            null,
            decodeOptions
        ) ?: return null

        // 竖拍照片按 EXIF 朝向旋转，复用同一 seekable 描述符读取 EXIF。
        val orientationDegrees = readExifOrientationDegreesFromSeekable(
            context = context,
            source = source,
            seekable = seekable
        )
        return assembleDecodedBitmap(
            thumbnail = thumbnail,
            bounds = bounds,
            orientationDegrees = orientationDegrees
        )
    }

    return decodeThumbnailBitmapFromStreams(
        context = context,
        source = source,
        targetSizePx = targetSizePx
    )
}

private fun decodeThumbnailBitmapFromStreams(
    context: Context,
    source: String,
    targetSizePx: Int
): DecodedBitmapWithBounds? {
    val bounds = decodeBoundsFromStream(context = context, source = source) ?: return null
    val decodeOptions = createDecodeOptions(
        sourceWidth = bounds.width,
        sourceHeight = bounds.height,
        targetSizePx = targetSizePx
    )

    val thumbnail = openThumbnailInputStream(context = context, source = source)?.use { stream ->
        BitmapFactory.decodeStream(stream, null, decodeOptions)
    } ?: return null

    // 竖拍照片按 EXIF 朝向旋转，避免缩略图横躺；不可 seek 的流只能读一次，EXIF 单独再开一条。
    val orientationDegrees = readExifOrientationDegrees {
        openThumbnailInputStream(context = context, source = source)
    }
    return assembleDecodedBitmap(
        thumbnail = thumbnail,
        bounds = bounds,
        orientationDegrees = orientationDegrees
    )
}

private fun readImageDimensions(
    context: Context,
    source: String
): IntSize? {
    val normalizedSource = source.trim()
    if (normalizedSource.isBlank()) {
        return null
    }
    ThumbnailMemoryCache.getSourceDimensions(normalizedSource)?.let { cached ->
        return cached
    }

    val dimensions = readDirectImageDimensions(context = context, source = normalizedSource)
    if (dimensions != null) {
        ThumbnailMemoryCache.putSourceDimensions(normalizedSource, dimensions)
    }
    return dimensions
}

private fun readDirectImageDimensions(
    context: Context,
    source: String
): IntSize? {
    withSeekableDescriptor(context = context, source = source) { seekable ->
        if (rewindChannel(seekable.channel)) {
            decodeBounds(seekable.fileDescriptor)?.let { bounds ->
                val orientationDegrees = readExifOrientationDegreesFromSeekable(
                    context = context,
                    source = source,
                    seekable = seekable
                )
                return orientedDimensions(bounds.width, bounds.height, orientationDegrees)
            }
        }
        if (rewindChannel(seekable.channel)) {
            val header = readHeaderBytes(seekable.inputStream)
            AvifFormat.sniffDimensions(header)?.let { (w, h) ->
                return IntSize(w, h)
            }
        }
        return null
    }

    decodeBoundsFromStream(context = context, source = source)?.let { bounds ->
        val orientationDegrees = readExifOrientationDegrees {
            openThumbnailInputStream(context = context, source = source)
        }
        return orientedDimensions(bounds.width, bounds.height, orientationDegrees)
    }

    val header = openThumbnailInputStream(context = context, source = source)?.use { stream ->
        readHeaderBytes(stream)
    } ?: return null
    return AvifFormat.sniffDimensions(header)?.let { (w, h) -> IntSize(w, h) }
}

private fun rewindChannel(channel: FileChannel): Boolean = runCatching {
    channel.position(0L)
    true
}.getOrDefault(false)

private inline fun withSeekableDescriptor(
    context: Context,
    source: String,
    onSeekable: (SeekableDescriptor) -> Unit
) {
    val pfd = openThumbnailFileDescriptor(context = context, source = source) ?: return
    pfd.use { descriptor ->
        FileInputStream(descriptor.fileDescriptor).use { fis ->
            val channel = fis.channel
            val isSeekable = runCatching {
                channel.size()
                channel.position(0L)
                true
            }.getOrDefault(false)
            if (isSeekable) {
                onSeekable(
                    SeekableDescriptor(
                        fileDescriptor = descriptor.fileDescriptor,
                        inputStream = fis,
                        channel = channel
                    )
                )
            }
        }
    }
}

private fun readExifOrientationDegreesFromSeekable(
    context: Context,
    source: String,
    seekable: SeekableDescriptor
): Int {
    return if (rewindChannel(seekable.channel)) {
        readExifOrientationDegrees(seekable.fileDescriptor)
    } else {
        readExifOrientationDegrees {
            openThumbnailInputStream(context = context, source = source)
        }
    }
}

private fun decodeBounds(fileDescriptor: FileDescriptor): IntSize? {
    val boundsOptions = BitmapFactory.Options().apply {
        inJustDecodeBounds = true
    }
    BitmapFactory.decodeFileDescriptor(fileDescriptor, null, boundsOptions)
    return validBoundsOrNull(boundsOptions)
}

private fun decodeBoundsFromStream(
    context: Context,
    source: String
): IntSize? {
    val boundsOptions = BitmapFactory.Options().apply {
        inJustDecodeBounds = true
    }
    val hasBounds = openThumbnailInputStream(context = context, source = source)?.use { stream ->
        BitmapFactory.decodeStream(stream, null, boundsOptions)
        true
    } == true
    return if (hasBounds) validBoundsOrNull(boundsOptions) else null
}

private fun validBoundsOrNull(options: BitmapFactory.Options): IntSize? {
    val width = options.outWidth
    val height = options.outHeight
    return if (width > 0 && height > 0) IntSize(width, height) else null
}

private fun createDecodeOptions(
    sourceWidth: Int,
    sourceHeight: Int,
    targetSizePx: Int
): BitmapFactory.Options = BitmapFactory.Options().apply {
    inSampleSize = calculateInSampleSize(sourceWidth, sourceHeight, targetSizePx)
    // ARGB_8888：RGB_565 会色带/色偏；预览大图必须真彩。
    inPreferredConfig = Bitmap.Config.ARGB_8888
}

private fun assembleDecodedBitmap(
    thumbnail: Bitmap,
    bounds: IntSize,
    orientationDegrees: Int
): DecodedBitmapWithBounds {
    val rotated = applyExifRotation(thumbnail, orientationDegrees)
    return DecodedBitmapWithBounds(
        bitmap = rotated,
        sourceSize = orientedDimensions(bounds.width, bounds.height, orientationDegrees)
    )
}

private fun readHeaderBytes(stream: InputStream): ByteArray {
    val buffer = ByteArray(4096)
    val out = ByteArrayOutputStream()
    var remaining = AVIF_HEADER_SNIFF_LIMIT_BYTES
    while (remaining > 0) {
        val toRead = minOf(buffer.size, remaining)
        val count = stream.read(buffer, 0, toRead)
        if (count <= 0) break
        out.write(buffer, 0, count)
        remaining -= count
    }
    return out.toByteArray()
}

private fun orientedDimensions(
    width: Int,
    height: Int,
    orientationDegrees: Int
): IntSize {
    val normalized = ((orientationDegrees % 360) + 360) % 360
    return if (normalized == 90 || normalized == 270) {
        IntSize(height, width)
    } else {
        IntSize(width, height)
    }
}

internal suspend fun decodeQueueThumbnailWithBoundsLimit(
    context: Context,
    source: String,
    targetSizePx: Int = THUMBNAIL_TARGET_SIZE_PX
): DecodedThumbnail? {
    return withContext(Dispatchers.IO) {
        ThumbnailDecodeLimiter.withPermit {
            decodeQueueThumbnailWithBounds(context = context, source = source, targetSizePx = targetSizePx)
        }
    }
}

internal suspend fun readImageDimensionsWithLimit(
    context: Context,
    source: String
): IntSize? {
    return withContext(Dispatchers.IO) {
        ThumbnailDecodeLimiter.withPermit {
            readImageDimensions(context = context, source = source)
        }
    }
}

internal suspend fun decodeQueueThumbnailWithLimit(
    context: Context,
    source: String,
    targetSizePx: Int = THUMBNAIL_TARGET_SIZE_PX
): ImageBitmap? = decodeQueueThumbnailWithBoundsLimit(
    context = context,
    source = source,
    targetSizePx = targetSizePx
)?.bitmap

private fun resolveTreeSourceThumbnail(
    context: Context,
    source: String
): String? {
    val sourceUri = runCatching { source.toUri() }.getOrNull() ?: return null
    if (sourceUri.scheme?.lowercase() != "content") {
        return null
    }

    if (!DocumentsContract.isTreeUri(sourceUri)) {
        return null
    }

    val treeDocumentId = runCatching {
        DocumentsContract.getTreeDocumentId(sourceUri)
    }.getOrNull() ?: return null
    val childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(sourceUri, treeDocumentId)

    return runCatching {
        context.contentResolver.query(
            childrenUri,
            arrayOf(
                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_MIME_TYPE,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME
            ),
            null,
            null,
            null
        )?.use { cursor ->
            val documentIdIndex = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_DOCUMENT_ID)
            val mimeTypeIndex = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_MIME_TYPE)
            val displayNameIndex = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
            if (documentIdIndex < 0) {
                return@use null
            }
            while (cursor.moveToNext()) {
                val documentId = cursor.getString(documentIdIndex)?.trim().orEmpty()
                if (documentId.isBlank()) {
                    continue
                }
                val mimeType = if (mimeTypeIndex >= 0) {
                    cursor.getString(mimeTypeIndex)?.trim().orEmpty()
                } else {
                    ""
                }
                val displayName = if (displayNameIndex >= 0) {
                    cursor.getString(displayNameIndex)?.trim().orEmpty()
                } else {
                    ""
                }.ifEmpty { documentId.substringAfterLast(':') }
                if (!isImageMimeOrName(mimeType = mimeType, name = displayName)) {
                    continue
                }
                val documentUri = DocumentsContract.buildDocumentUriUsingTree(sourceUri, documentId)
                return@use documentUri.toString()
            }
            null
        }
    }.getOrNull()
}

private fun openThumbnailFileDescriptor(
    context: Context,
    source: String
): ParcelFileDescriptor? = runCatching {
    if (source.startsWith("/")) {
        return@runCatching ParcelFileDescriptor.open(File(source), ParcelFileDescriptor.MODE_READ_ONLY)
    }

    val parsedUri = source.toUri()
    when (parsedUri.scheme?.lowercase()) {
        null -> ParcelFileDescriptor.open(File(source), ParcelFileDescriptor.MODE_READ_ONLY)
        "file" -> {
            val path = parsedUri.path ?: return@runCatching null
            ParcelFileDescriptor.open(File(path), ParcelFileDescriptor.MODE_READ_ONLY)
        }
        else -> context.contentResolver.openFileDescriptor(parsedUri, "r")
    }
}.getOrNull()

private fun openThumbnailInputStream(
    context: Context,
    source: String
) = runCatching {
    if (source.startsWith("/")) {
        return@runCatching File(source).inputStream()
    }

    val parsedUri = source.toUri()
    when (parsedUri.scheme?.lowercase()) {
        null -> File(source).inputStream()
        "file" -> {
            val path = parsedUri.path ?: return@runCatching null
            File(path).inputStream()
        }
        else -> context.contentResolver.openInputStream(parsedUri)
    }
}.getOrNull()

internal fun calculateInSampleSize(
    sourceWidth: Int,
    sourceHeight: Int,
    requestedSizePx: Int
): Int {
    if (sourceWidth <= 0 || sourceHeight <= 0) return 1
    val req = requestedSizePx.coerceAtLeast(1)
    // 规则一：最大 2^n 使降采样后两维仍 >= requested——普通图保清晰，
    // 不冲过头（旧循环 3024px 在 1080 目标下采到 756px，拉伸发糊）。
    // 规则二：投影像素超预算继续翻倍——长图（如 1080x20000）不满足规则一，
    // 会全分辨率解码爆内存；统一降到预算内。
    var sampleSize = 1
    val totalPixels = sourceWidth.toLong() * sourceHeight.toLong()
    while (
        (sourceWidth / (sampleSize * 2) >= req &&
            sourceHeight / (sampleSize * 2) >= req) ||
        totalPixels / (sampleSize.toLong() * sampleSize.toLong()) > MaxDecodedPixels
    ) {
        sampleSize *= 2
    }
    return sampleSize
}

/** 单张解码像素上限（约 10MP）：超出即继续降采样，防长图 OOM。 */
private const val MaxDecodedPixels = 10_000_000L

// Cache keys must encode the decode size: the same source is decoded at
// different target sizes (queue rows vs. stage vs. preview) and must never
// alias onto each other's cache entries.
private fun thumbnailCacheKey(source: String, targetSizePx: Int): String {
    return "${source.trim()}#$targetSizePx"
}
