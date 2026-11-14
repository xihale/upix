package io.upix.data.repository

import androidx.exifinterface.media.ExifInterface
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * EXIF 朝向 1..8 的完整几何语义（镜像 + 旋转），与 native
 * `upix::exif::autorotate_image` 逐格对齐：
 *
 *   1 = 原样             2 = 水平翻转           3 = 180°            4 = 垂直翻转
 *   5 = 转置 (transpose) 6 = 90° 顺时针         7 = 反斜转置        8 = 270° 顺时针
 *
 * 旧实现把 2/4/5/7 的镜像折叠成纯旋转（2→180、5→90、7→270），画出来的图
 * 是「转了但没镜像」，与 native 路径不一致。这里把手写期望表（目标格子 →
 * 源格子）作为契约，覆盖奇偶尺寸与四个镜像码。
 */
class ExifOrientationTransformTest {

    @Test
    fun `mirror codes decompose into mirror plus rotation`() {
        assertEquals(ExifTransform(ExifMirror.NONE, 0), exifTransformFor(1))
        assertEquals(ExifTransform(ExifMirror.HORIZONTAL, 0), exifTransformFor(2))
        assertEquals(ExifTransform(ExifMirror.NONE, 180), exifTransformFor(3))
        assertEquals(ExifTransform(ExifMirror.VERTICAL, 0), exifTransformFor(4))
        assertEquals(ExifTransform(ExifMirror.VERTICAL, 90), exifTransformFor(5))
        assertEquals(ExifTransform(ExifMirror.NONE, 90), exifTransformFor(6))
        assertEquals(ExifTransform(ExifMirror.HORIZONTAL, 90), exifTransformFor(7))
        assertEquals(ExifTransform(ExifMirror.NONE, 270), exifTransformFor(8))

        // 非法/缺失朝向按 1 处理（与 native parse 的归一一致）。
        assertEquals(ExifTransform(ExifMirror.NONE, 0), exifTransformFor(0))
        assertEquals(ExifTransform(ExifMirror.NONE, 0), exifTransformFor(9))
        assertEquals(ExifTransform(ExifMirror.NONE, 0), exifTransformFor(-3))
    }

    @Test
    fun `transposing codes swap the destination dimensions`() {
        // 1..4 是几何保持的翻转；5..8 转置，宽高交换（与 native transpose_transform 一致）。
        val w = 5
        val h = 3
        for (code in 1..4) {
            assertEquals("code $code", w to h, exifOrientedDimensions(w, h, code))
        }
        for (code in 5..8) {
            assertEquals("code $code", h to w, exifOrientedDimensions(w, h, code))
        }
    }

    @Test
    fun `destination cells match the native autorotate geometry`() {
        // 每个尺寸都跑一遍：偶数、奇数、单行/单列，确保取整与轴上镜像都没写反。
        val sizes = listOf(4 to 2, 2 to 3, 5 to 3, 1 to 4, 4 to 1, 3 to 3)
        for ((w, h) in sizes) {
            for (code in 1..8) {
                val swaps = code >= 5
                val dstWidth = if (swaps) h else w
                val dstHeight = if (swaps) w else h
                // 期望表：目标格子 -> 源格子（按 native 的 out(x,y) = in(sx,sy) 公式）。
                for (dy in 0 until dstHeight) {
                    for (dx in 0 until dstWidth) {
                        val (sx, sy) = nativeSourceCeller(dx, dy, w, h, code)
                        assertEquals(
                            "code $code ${w}x$h: dest ($dx,$dy) <- src ($sx,$sy)",
                            dy * dstWidth + dx,
                            exifOrientedPixelIndex(sx, sy, w, h, code)
                        )
                    }
                }
            }
        }
    }

    @Test
    fun `mirroring a pixel index uses the source grid`() {
        // 四个镜像码的独立契约（目标格子只是源格子在源网格内的镜像，不交换宽高）。
        val w = 5
        val h = 4
        for (y in 0 until h) {
            for (x in 0 until w) {
                assertEquals(y * w + x, exifMirroredPixelIndex(x, y, w, h, ExifMirror.NONE))
                assertEquals(
                    y * w + (w - 1 - x),
                    exifMirroredPixelIndex(x, y, w, h, ExifMirror.HORIZONTAL)
                )
                assertEquals(
                    (h - 1 - y) * w + x,
                    exifMirroredPixelIndex(x, y, w, h, ExifMirror.VERTICAL)
                )
            }
        }
    }

    @Test
    fun `every orientation writes each destination cell exactly once`() {
        val sizes = listOf(4 to 3, 3 to 4, 5 to 5, 1 to 7, 7 to 1, 2 to 3, 6 to 1, 9 to 4)
        for ((w, h) in sizes) {
            for (code in 1..8) {
                val (dstWidth, dstHeight) = exifOrientedDimensions(w, h, code)
                val hits = IntArray(dstWidth * dstHeight)
                for (y in 0 until h) {
                    for (x in 0 until w) {
                        val dst = exifOrientedPixelIndex(x, y, w, h, code)
                        assertTrue("code $code ${w}x$h ($x,$y)->$dst", dst in hits.indices)
                        hits[dst] += 1
                    }
                }
                for ((index, count) in hits.withIndex()) {
                    assertEquals("code $code ${w}x$h cell $index", 1, count)
                }
            }
        }
    }

    @Test
    fun `orientation two is a left-right flip and four a top-bottom flip`() {
        // 4x2 网格，左上角标记为 0：水平翻转后 0 落到右上角，垂直翻转后落到左下角。
        val w = 4
        val h = 2
        assertEquals(0, exifOrientedPixelIndex(w - 1, 0, w, h, 2))
        assertEquals(0, exifOrientedPixelIndex(0, h - 1, w, h, 4))
        // 5 = 转置：源 (0,1) 落到目标 (1,0)（目标宽 = h）
        assertEquals(0 * h + 1, exifOrientedPixelIndex(0, 1, w, h, 5))
        // 7 = 反斜转置：源 (0,0) 落到目标最后一行的最后一列
        assertEquals((w - 1) * h + (h - 1), exifOrientedPixelIndex(0, 0, w, h, 7))
    }

    @Test
    fun `exif interface codes line up with the numeric orientation codes`() {
        // 防止常量与文档顺序不一致（ExifInterface 的 5/7 是 TRANSPOSE/TRANSVERSE）。
        assertEquals(1, ExifInterface.ORIENTATION_NORMAL)
        assertEquals(2, ExifInterface.ORIENTATION_FLIP_HORIZONTAL)
        assertEquals(3, ExifInterface.ORIENTATION_ROTATE_180)
        assertEquals(4, ExifInterface.ORIENTATION_FLIP_VERTICAL)
        assertEquals(5, ExifInterface.ORIENTATION_TRANSPOSE)
        assertEquals(6, ExifInterface.ORIENTATION_ROTATE_90)
        assertEquals(7, ExifInterface.ORIENTATION_TRANSVERSE)
        assertEquals(8, ExifInterface.ORIENTATION_ROTATE_270)
    }

    /**
     * native `exif.cpp` transpose_transform / 镜像分支的公式，返回目标格子
     * (`dx`, `dy`) 应当读的源格子：
     *
     *   out(x, y) = in(w-1-x, y)           code 2
     *   out(x, y) = in(w-1-x, h-1-y)       code 3
     *   out(x, y) = in(x, h-1-y)           code 4
     *   out(x, y) = in(y, x)               code 5
     *   out(x, y) = in(y, h-1-x)           code 6
     *   out(x, y) = in(w-1-y, h-1-x)       code 7
     *   out(x, y) = in(w-1-y, x)           code 8
     */
    private fun nativeSourceCeller(x: Int, y: Int, w: Int, h: Int, code: Int): Pair<Int, Int> =
        when (code) {
            2 -> (w - 1 - x) to y
            3 -> (w - 1 - x) to (h - 1 - y)
            4 -> x to (h - 1 - y)
            5 -> y to x
            6 -> y to (h - 1 - x)
            7 -> (w - 1 - y) to (h - 1 - x)
            8 -> (w - 1 - y) to x
            else -> x to y
        }
}
