package io.upix.data.repository

internal const val DEFAULT_OUTPUT_FORMAT = "png"
internal const val AVIF_OUTPUT_FORMAT = "avif"
internal const val GIF_OUTPUT_FORMAT = "gif"

/** Native encode format requested from a file extension. */
internal fun outputFormatForExtension(extension: String): String {
    val normalized = extension.trim().lowercase().trimStart('.')
    return when (normalized) {
        "png" -> "png"
        "jpg" -> "jpg"
        "jpeg" -> "jpeg"
        "webp" -> "webp"
        "gif" -> GIF_OUTPUT_FORMAT
        "avif" -> AVIF_OUTPUT_FORMAT
        else -> DEFAULT_OUTPUT_FORMAT
    }
}

internal fun normalizedOutputExtension(displayName: String): String {
    return when (displayName.substringAfterLast('.', "").lowercase()) {
        "jpg" -> "jpg"
        "jpeg" -> "jpeg"
        "webp" -> "webp"
        "png" -> "png"
        "gif" -> GIF_OUTPUT_FORMAT
        "avif" -> AVIF_OUTPUT_FORMAT
        else -> DEFAULT_OUTPUT_FORMAT
    }
}

/**
 * Output file extension for one item.
 *
 * Local device cannot encode AVIF or GIF, so FOLLOW + `.avif`/`.gif` input
 * falls back to PNG unless [writeAvif]/[writeGif] (remote PC). Overwrite keeps
 * the original extension so the encode path can fail loudly instead of writing
 * PNG bytes into a `.avif` or `.gif`.
 */
internal fun resolveOutputExtension(
    displayName: String,
    requested: OutputImageFormat,
    overwriteOriginal: Boolean,
    writeAvif: Boolean,
    writeGif: Boolean = false
): String {
    if (overwriteOriginal) {
        return normalizedOutputExtension(displayName)
    }
    val extension = requested.forcedExtension ?: normalizedOutputExtension(displayName)
    if (extension == AVIF_OUTPUT_FORMAT && !writeAvif && requested != OutputImageFormat.AVIF) {
        return DEFAULT_OUTPUT_FORMAT
    }
    if (extension == GIF_OUTPUT_FORMAT && !writeGif && requested != OutputImageFormat.GIF) {
        return DEFAULT_OUTPUT_FORMAT
    }
    return extension
}

/**
 * Returns true when an animated GIF/WebP input will be flattened to a static
 * single-frame output under the current local/remote execution settings.
 */
internal fun willFlattenAnimation(
    isAnimated: Boolean,
    useRemotePc: Boolean,
    requested: OutputImageFormat
): Boolean {
    if (!isAnimated) return false
    if (!useRemotePc) return true
    return requested != OutputImageFormat.FOLLOW &&
        requested != OutputImageFormat.WEBP &&
        requested != OutputImageFormat.GIF
}
