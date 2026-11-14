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
 * 0/90/180/270）；既有的镜像类朝向（transpose/transverse）在外层已折算成
 * 0/90/180/270，这里不再区分。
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
