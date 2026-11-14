package io.upix.data.repository

/**
 * 输入解码路由：native（libjpeg/libpng/libwebp）还是平台 BitmapFactory。
 *
 * native 路径不建 Bitmap、不做 ARGB→RGB 条带提取，12MP 输入的 Java 堆峰值
 * 从「Bitmap + 旋转副本 + RGB 缓冲」降到单个 RGB 缓冲。能力位关闭（精简/
 * 旧 .so）或 native 解码失败时，调用方仍会回退平台路径。
 */
internal enum class DecodeRoute {
    /** native 先解，失败再回退平台 BitmapFactory。 */
    NATIVE_FIRST,

    /** 平台 BitmapFactory 先解（AVIF 另有 native AVIF 兜底，逻辑不变）。 */
    PLATFORM_FIRST
}

/** 自带 native 解码器、且平台解码没有额外价值（无 AVIF 兜底语义）的格式。 */
private val NATIVE_DECODE_FORMATS = setOf("jpg", "jpeg", "png", "webp")

internal fun decodeRouteFor(format: String?, nativeDecodeAvailable: Boolean): DecodeRoute {
    if (!nativeDecodeAvailable) {
        return DecodeRoute.PLATFORM_FIRST
    }
    val normalized = format?.trim()?.lowercase()
    return if (normalized != null && normalized in NATIVE_DECODE_FORMATS) {
        DecodeRoute.NATIVE_FIRST
    } else {
        DecodeRoute.PLATFORM_FIRST
    }
}

/**
 * 输入格式：先看显示名扩展名（SAF 上更可靠），再退回 ContentProvider 的 mime
 * 类型。返回 native 解码器认识的短名（jpg/png/webp/avif）或 heif/gif；
 * 认不出时返回 null（调用方按平台路径处理）。
 */
internal fun encodedFormatFor(displayName: String?, mimeType: String?): String? {
    val extension = displayName?.substringAfterLast('.', "")?.trim()?.lowercase()
    when (extension) {
        "jpg", "jpeg" -> return "jpg"
        "png", "webp", "avif", "gif" -> return extension
        "heic", "heif" -> return "heif"
    }
    return when (mimeType?.trim()?.lowercase()) {
        "image/jpeg" -> "jpg"
        "image/png" -> "png"
        "image/webp" -> "webp"
        "image/avif" -> "avif"
        "image/heic", "image/heif" -> "heif"
        "image/gif" -> "gif"
        else -> null
    }
}

/**
 * EXIF 朝向码（1-8）要传给 native 解码器的那一份。
 *
 * JPEG 的朝向由 native 侧自己解析（share/utils/exif 的 parse_jpeg_exif_orientation，
 * 与 CLI/远程路径同一份实现），所以 Kotlin 不再重复扫描字节。PNG/WebP 的 EXIF
 * 解析只存在于 Kotlin（androidx ExifInterface），若不下传，竖拍的 webp/png 就会
 * 躺着被放大——平台路径本来会旋转。非法值一律折算成 1（不旋转）。
 */
internal inline fun nativeDecodeOrientationCode(format: String?, readExifCode: () -> Int): Int {
    val normalized = format?.trim()?.lowercase()
    if (normalized == "jpg" || normalized == "jpeg") {
        // native 自己解析 JPEG EXIF，不必在 Kotlin 再扫一遍字节。
        return 1
    }
    val code = readExifCode()
    return if (code in 1..8) code else 1
}
