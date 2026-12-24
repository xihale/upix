package io.upix.util

import android.content.ClipData
import android.content.Context
import android.content.Intent
import android.graphics.BitmapFactory
import android.net.Uri
import android.os.Build
import android.provider.OpenableColumns
import android.webkit.MimeTypeMap
import androidx.core.content.FileProvider
import androidx.core.content.IntentCompat
import androidx.core.net.toUri
import io.upix.R
import io.upix.data.repository.LogRepository
import io.upix.data.repository.isImageMimeOrName
import java.io.File
import java.util.Locale
import java.util.UUID

/**
 * URI / intent 相关的纯工具（无 Compose 依赖），从 UpixApp.kt 原样迁出：
 * 输出图片的 ACTION_VIEW / ACTION_SEND 分发（含 FileProvider 映射）、
 * 外部共享入站 Intent 解析与临时授权缓存、SAF 持久化授权、
 * 损坏图片源的边界解码探测、旧版存储权限判定。
 */

private const val EXTRA_SHARE_INTENT_CONSUMED = "io.upix.extra.SHARE_INTENT_CONSUMED"
private const val SHARED_INTAKE_CACHE_DIR = "shared_intake"

internal fun extractSharedImageUris(
    intent: Intent?,
    logRepository: LogRepository
): List<Uri> {
    if (intent == null) {
        return emptyList()
    }
    if ((intent.flags and Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) != 0) {
        return emptyList()
    }
    if (intent.getBooleanExtra(EXTRA_SHARE_INTENT_CONSUMED, false)) {
        return emptyList()
    }
    val action = intent.action
    if (action != Intent.ACTION_SEND && action != Intent.ACTION_SEND_MULTIPLE) {
        return emptyList()
    }
    val mimeType = intent.type?.trim()?.lowercase(Locale.US)
    if (mimeType == null || !mimeType.startsWith("image/")) {
        logRepository.warning(
            "UpixApp",
            "Ignored share intent ($action) with unsupported MIME type: ${intent.type}"
        )
        return emptyList()
    }

    val extracted = when (action) {
        Intent.ACTION_SEND -> {
            listOfNotNull(
                IntentCompat.getParcelableExtra(intent, Intent.EXTRA_STREAM, Uri::class.java)
            )
        }
        Intent.ACTION_SEND_MULTIPLE -> {
            IntentCompat.getParcelableArrayListExtra(intent, Intent.EXTRA_STREAM, Uri::class.java)
                ?.filterNotNull()
                .orEmpty()
        }
        else -> emptyList()
    }

    if (extracted.isEmpty()) {
        logRepository.warning("UpixApp", "Ignored share intent ($action) with empty EXTRA_STREAM")
        return emptyList()
    }
    return extracted
}

internal fun markShareIntentConsumed(intent: Intent?) {
    if (intent == null) {
        return
    }
    intent.putExtra(EXTRA_SHARE_INTENT_CONSUMED, true)
    intent.removeExtra(Intent.EXTRA_STREAM)
    intent.clipData = null
    intent.action = null
    intent.type = null
}

internal fun copyUriToIntakeCache(
    context: Context,
    uri: Uri,
    logRepository: LogRepository
): File? {
    val intakeDir = File(context.cacheDir, SHARED_INTAKE_CACHE_DIR)
    if (!intakeDir.exists() && !intakeDir.mkdirs()) {
        logRepository.warning("UpixApp", "Failed to create shared intake cache directory: ${intakeDir.absolutePath}")
        return null
    }

    val targetFileName = resolveIntakeCacheFileName(context = context, uri = uri)
    val targetFile = File(intakeDir, targetFileName)
    return runCatching {
        val inputStream = context.contentResolver.openInputStream(uri)
            ?: throw IllegalStateException("openInputStream returned null")
        val copiedBytes = inputStream.use { input ->
            targetFile.outputStream().use { output ->
                input.copyTo(output)
            }
        }
        if (copiedBytes <= 0L) {
            targetFile.delete()
            logRepository.warning("UpixApp", "Ignored empty shared image stream: $uri")
            null
        } else {
            targetFile
        }
    }.onFailure { throwable ->
        targetFile.delete()
        logRepository.warning(
            "UpixApp",
            "Failed to cache shared image URI ($uri): ${throwable.message}"
        )
    }.getOrNull()
}

private fun resolveIntakeCacheFileName(context: Context, uri: Uri): String {
    val rawDisplayName = runCatching {
        context.contentResolver.query(
            uri,
            arrayOf(OpenableColumns.DISPLAY_NAME),
            null,
            null,
            null
        )?.use { cursor ->
            val nameIdx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
            if (nameIdx >= 0 && cursor.moveToFirst()) cursor.getString(nameIdx) else null
        }
    }.getOrNull() ?: uri.lastPathSegment

    val sanitizedBase = rawDisplayName
        ?.substringAfterLast('/')
        ?.substringAfterLast('\\')
        ?.replace(Regex("[^A-Za-z0-9._-]"), "_")
        ?.trim('_')
        ?.takeIf { it.isNotBlank() && it != "." && it != ".." }
        ?: "shared_image"

    val finalName = if (isImageMimeOrName(mimeType = null, name = sanitizedBase)) {
        sanitizedBase
    } else {
        val mimeType = runCatching { context.contentResolver.getType(uri) }.getOrNull()
        val extFromMime = mimeType?.let { mime ->
            MimeTypeMap.getSingleton().getExtensionFromMimeType(mime.lowercase(Locale.US))
        }?.lowercase(Locale.US)
        val extension = when {
            extFromMime != null && isImageMimeOrName(mimeType = null, name = "file.$extFromMime") -> ".$extFromMime"
            mimeType?.lowercase(Locale.US) == "image/avif" -> ".avif"
            mimeType?.lowercase(Locale.US) == "image/heic" -> ".heic"
            mimeType?.lowercase(Locale.US) == "image/heif" -> ".heif"
            else -> ".png"
        }
        "$sanitizedBase$extension"
    }

    val uniquePrefix = "${System.currentTimeMillis()}_${UUID.randomUUID().toString().take(8)}"
    return "${uniquePrefix}_$finalName"
}

internal fun openImageOutput(
    context: Context,
    rawOutput: String,
    logRepository: LogRepository
): Boolean {
    val normalizedOutput = rawOutput.trim()
    if (normalizedOutput.isBlank()) {
        return false
    }

    val viewUri = resolveOutputViewUri(context = context, rawOutput = normalizedOutput)
    if (viewUri == null) {
        logRepository.warning("UpixApp", "Cannot resolve output URI: $normalizedOutput")
        return false
    }

    val viewIntent = Intent(Intent.ACTION_VIEW).apply {
        setDataAndType(viewUri, "image/*")
        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    }
    val canHandle = viewIntent.resolveActivity(context.packageManager) != null
    if (!canHandle) {
        logRepository.warning("UpixApp", "No app can open output image: $viewUri")
        return false
    }

    return runCatching {
        context.startActivity(viewIntent)
        true
    }.onFailure { throwable ->
        logRepository.warning("UpixApp", "Failed to open output image: ${throwable.message}")
    }.getOrDefault(false)
}

internal fun buildShareImageChooserIntent(
    context: Context,
    shareUri: Uri
): Intent {
    val sendIntent = Intent(Intent.ACTION_SEND).apply {
        type = "image/*"
        putExtra(Intent.EXTRA_STREAM, shareUri)
        clipData = ClipData.newRawUri(null, shareUri)
        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
    }
    val chooserTitle = context.getString(R.string.share_image_chooser_title)
    return Intent.createChooser(sendIntent, chooserTitle).apply {
        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    }
}

internal fun buildShareMultipleImagesChooserIntent(
    context: Context,
    shareUris: List<Uri>
): Intent {
    require(shareUris.isNotEmpty()) { "shareUris must not be empty" }
    if (shareUris.size == 1) {
        return buildShareImageChooserIntent(context = context, shareUri = shareUris.first())
    }
    val uriList = ArrayList(shareUris)
    val combinedClipData = ClipData.newRawUri(null, uriList.first()).apply {
        for (index in 1 until uriList.size) {
            addItem(ClipData.Item(uriList[index]))
        }
    }
    val sendIntent = Intent(Intent.ACTION_SEND_MULTIPLE).apply {
        type = "image/*"
        putParcelableArrayListExtra(Intent.EXTRA_STREAM, uriList)
        clipData = combinedClipData
        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
    }
    val chooserTitle = context.resources.getQuantityString(
        R.plurals.share_images_chooser_title,
        uriList.size,
        uriList.size
    )
    return Intent.createChooser(sendIntent, chooserTitle).apply {
        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    }
}

internal fun shareImageOutput(
    context: Context,
    rawOutput: String,
    logRepository: LogRepository
): Boolean {
    val normalizedOutput = rawOutput.trim()
    if (normalizedOutput.isBlank()) {
        return false
    }

    val shareUri = resolveOutputViewUri(context = context, rawOutput = normalizedOutput)
    if (shareUri == null) {
        logRepository.warning("UpixApp", "Cannot resolve share output URI: $normalizedOutput")
        return false
    }

    val chooserIntent = buildShareImageChooserIntent(context = context, shareUri = shareUri)
    return runCatching {
        context.startActivity(chooserIntent)
        true
    }.onFailure { throwable ->
        logRepository.warning("UpixApp", "Failed to share output image: ${throwable.message}")
    }.getOrDefault(false)
}

internal fun shareImageOutputs(
    context: Context,
    rawOutputs: List<String>,
    logRepository: LogRepository
): Boolean {
    val normalizedOutputs = rawOutputs
        .map { output -> output.trim() }
        .filter { output -> output.isNotBlank() }
        .distinct()
    if (normalizedOutputs.isEmpty()) {
        return false
    }

    val resolvedUris = normalizedOutputs
        .mapNotNull { output -> resolveOutputViewUri(context = context, rawOutput = output) }
        .distinct()
    if (resolvedUris.isEmpty()) {
        logRepository.warning(
            "UpixApp",
            "Cannot resolve any share output URIs (requested=${normalizedOutputs.size})"
        )
        return false
    }
    if (resolvedUris.size < normalizedOutputs.size) {
        logRepository.warning(
            "UpixApp",
            "Skipped ${normalizedOutputs.size - resolvedUris.size} missing output(s); sharing ${resolvedUris.size} valid output(s)"
        )
    }

    val chooserIntent = if (resolvedUris.size == 1) {
        buildShareImageChooserIntent(context = context, shareUri = resolvedUris.first())
    } else {
        buildShareMultipleImagesChooserIntent(context = context, shareUris = resolvedUris)
    }
    return runCatching {
        context.startActivity(chooserIntent)
        true
    }.onFailure { throwable ->
        logRepository.warning("UpixApp", "Failed to share output images: ${throwable.message}")
    }.getOrDefault(false)
}

internal fun resolveOutputViewUri(
    context: Context,
    rawOutput: String
): Uri? {
    if (rawOutput.startsWith("/")) {
        return fileViewUri(context, File(rawOutput))
    }

    val parsedUri = runCatching { rawOutput.toUri() }.getOrNull() ?: return null
    return when (parsedUri.scheme?.lowercase()) {
        null -> fileViewUri(context, File(rawOutput))
        "content" -> parsedUri
        "file" -> fileViewUri(context, File(parsedUri.path.orEmpty()))
        else -> null
    }
}

/**
 * 文件路径 → FileProvider content URI。路径不在 file_paths.xml 任何已配置
 * root 下时 getUriForFile 会抛 IllegalArgumentException——历史队列记录里可能
 * 存有现在未映射的输出路径，这里返回 null 让上层给出「打开失败」提示，
 * 而不是让点击行为直接闪退。
 */
private fun fileViewUri(context: Context, file: File): Uri? {
    if (!file.exists()) {
        return null
    }
    return runCatching {
        FileProvider.getUriForFile(context, "${context.packageName}.fileprovider", file)
    }.getOrNull()
}

internal fun needsLegacyWritePermission(): Boolean {
    return Build.VERSION.SDK_INT <= Build.VERSION_CODES.P
}

internal fun persistUriPermission(
    context: Context,
    uri: Uri,
    read: Boolean,
    write: Boolean
): Boolean {
    val flags = (if (read) Intent.FLAG_GRANT_READ_URI_PERMISSION else 0) or
        (if (write) Intent.FLAG_GRANT_WRITE_URI_PERMISSION else 0)
    if (flags == 0) {
        return false
    }
    try {
        context.contentResolver.takePersistableUriPermission(
            uri,
            flags
        )
        return true
    } catch (_: SecurityException) {
        // Photo Picker 之类只授予只读持久化权限：请求写权限会整体被拒，
        // 降级为仅读重试，至少保住读权限（否则一条授权都持久化不上）。
        val readFlag = flags and Intent.FLAG_GRANT_READ_URI_PERMISSION
        if (readFlag != 0) {
            try {
                context.contentResolver.takePersistableUriPermission(uri, readFlag)
                return true
            } catch (_: SecurityException) {
                // Some providers do not grant persistable permissions.
            } catch (_: IllegalArgumentException) {
                // URI does not support persistable permissions.
            }
        }
    } catch (_: IllegalArgumentException) {
        // URI does not support persistable permissions.
    }
    return false
}

internal fun isImageSourceDecodable(
    context: Context,
    rawSource: String
): Boolean {
    val normalizedSource = rawSource.trim()
    if (normalizedSource.isBlank()) {
        return false
    }

    return runCatching {
        val inputStream = when {
            normalizedSource.startsWith("/") -> File(normalizedSource).inputStream()
            else -> {
                val uri = normalizedSource.toUri()
                when (uri.scheme?.lowercase()) {
                    null -> File(normalizedSource).inputStream()
                    "file" -> {
                        val path = uri.path ?: return false
                        File(path).inputStream()
                    }
                    else -> context.contentResolver.openInputStream(uri)
                }
            }
        } ?: return false

        inputStream.use { stream ->
            val boundsOptions = BitmapFactory.Options().apply {
                inJustDecodeBounds = true
            }
            BitmapFactory.decodeStream(stream, null, boundsOptions)
            boundsOptions.outWidth > 0 && boundsOptions.outHeight > 0
        }
    }.getOrDefault(false)
}
