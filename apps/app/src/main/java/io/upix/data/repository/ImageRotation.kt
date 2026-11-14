package io.upix.data.repository

/**
 * EXIF 朝向的下标映射。
 *
 * 旧路径靠 `Bitmap.createBitmap(src, 0, 0, w, h, matrix, false)` 旋转：一次
 * 12MP ARGB_8888 就是 +48MB 峰值，且必须先生成整张旋转后的 Bitmap 才能开始
 * 抽 RGB 条带。这里改成在条带读取时按朝向把像素写到目标缓冲的正确位置，
 * 于是旋转零额外内存、零额外整图复制。
 *
 * 角度语义与 `Matrix.postRotate` 一致（顺时针，[normalizeRotationDegrees] 归一到
 * 0/90/180/270）。镜像类朝向（2/4/5/7）不能被折成角度：它们是「先镜像再旋转」
 * 两步（见 [exifTransformFor] / [exifOrientedPixelIndex]），与 native
 * `exif::autorotate_image` 的几何逐格一致；只折角度的旧实现把 2 画成 180°、
 * 5 画成 90°、7 画成 270°，镜像全部丢失。
 */

/** 归一到 0/90/180/270；非 90 倍数的值按「不旋转」处理。 */
internal fun normalizeRotationDegrees(degrees: Int): Int {
    val normalized = ((degrees % 360) + 360) % 360
    return when (normalized) {
        90, 180, 270 -> normalized
        else -> 0
    }
}

/** 旋转后目标网格的 `width to height`（90/270 交换宽高）。 */
internal fun rotatedDimensions(width: Int, height: Int, degrees: Int): Pair<Int, Int> {
    val rotation = normalizeRotationDegrees(degrees)
    return if (rotation == 90 || rotation == 270) height to width else width to height
}

/**
 * 源像素 `([x], [y])`（网格 [width] x [height]，行主序）在旋转 [degrees] 后
 * 目标网格中的像素下标（行主序，目标宽高见 [rotatedDimensions]）。
 */
internal fun rotatedPixelIndex(
    x: Int,
    y: Int,
    width: Int,
    height: Int,
    degrees: Int
): Int {
    return when (normalizeRotationDegrees(degrees)) {
        // 90° CW：目标列 = 源行，目标行 = 源列反向（目标宽 = height）
        90 -> x * height + (height - 1 - y)
        180 -> (height - 1 - y) * width + (width - 1 - x)
        // 270° CW（= 90° CCW）：目标宽 = height
        270 -> (width - 1 - x) * height + y
        else -> y * width + x
    }
}

/** EXIF 朝向里的镜像轴（不改变网格尺寸，只在源网格内换位）。 */
internal enum class ExifMirror {
    NONE,

    /** 左右翻转（EXIF 2）。 */
    HORIZONTAL,

    /** 上下翻转（EXIF 4）。 */
    VERTICAL
}

/**
 * 一个 EXIF 朝向码的等价分解：先在源网格内镜像，再顺时针旋转。
 *
 * 8 个朝向码全部可以这样表示（与 native `exif.cpp` 的镜像 + transpose_transform
 * 语义逐格一致）：
 *
 * | code | 语义 | 分解 |
 * |------|------|------|
 * | 1 | 原样 | 无 |
 * | 2 | 水平翻转 | H |
 * | 3 | 180° | 180 |
 * | 4 | 垂直翻转 | V |
 * | 5 | 转置 (transpose) | V + 90° |
 * | 6 | 90° 顺时针 | 90° |
 * | 7 | 反斜转置 (transverse) | H + 90° |
 * | 8 | 270° 顺时针 | 270° |
 *
 * 非法/缺失的朝向码按 1 处理（与 native parse 的归一一致）。
 */
internal data class ExifTransform(
    val mirror: ExifMirror = ExifMirror.NONE,
    val rotationDegrees: Int = 0
)

internal fun exifTransformFor(orientationCode: Int): ExifTransform = when (orientationCode) {
    2 -> ExifTransform(ExifMirror.HORIZONTAL, 0)
    3 -> ExifTransform(ExifMirror.NONE, 180)
    4 -> ExifTransform(ExifMirror.VERTICAL, 0)
    5 -> ExifTransform(ExifMirror.VERTICAL, 90)
    6 -> ExifTransform(ExifMirror.NONE, 90)
    7 -> ExifTransform(ExifMirror.HORIZONTAL, 90)
    8 -> ExifTransform(ExifMirror.NONE, 270)
    else -> ExifTransform()
}

/**
 * 源像素 `([x], [y])` 在镜像 [mirror] 后落在同一个 `[width]` x `[height]` 网格的
 * 哪个下标（行主序）。镜像不交换宽高，旋转才交换。
 */
internal fun exifMirroredPixelIndex(
    x: Int,
    y: Int,
    width: Int,
    height: Int,
    mirror: ExifMirror
): Int {
    return when (mirror) {
        ExifMirror.NONE -> y * width + x
        ExifMirror.HORIZONTAL -> y * width + (width - 1 - x)
        ExifMirror.VERTICAL -> (height - 1 - y) * width + x
    }
}

/** EXIF 朝向码处理后的目标网格 `width to height`（5..8 交换宽高）。 */
internal fun exifOrientedDimensions(
    width: Int,
    height: Int,
    orientationCode: Int
): Pair<Int, Int> {
    return rotatedDimensions(width, height, exifTransformFor(orientationCode).rotationDegrees)
}

/**
 * EXIF 朝向码的完整映射：源像素 `([x], [y])`（网格 `[width]` x `[height]`，行主序）
 * 在烘焙朝向后的目标网格中的像素下标，目标宽高见 [exifOrientedDimensions]。
 *
 * 先在源网格内镜像（[exifMirroredPixelIndex]），再按旋转把中间网格的坐标
 * 映射到目标网格（[rotatedPixelIndex]）。镜像码 2/4/5/7 不再被折成纯旋转，
 * 与 native `exif::autorotate_image` 的输出逐像素一致。
 */
internal fun exifOrientedPixelIndex(
    x: Int,
    y: Int,
    width: Int,
    height: Int,
    orientationCode: Int
): Int {
    val transform = exifTransformFor(orientationCode)
    val mirrored = exifMirroredPixelIndex(x, y, width, height, transform.mirror)
    return rotatedPixelIndex(
        x = mirrored % width,
        y = mirrored / width,
        width = width,
        height = height,
        degrees = transform.rotationDegrees
    )
}
