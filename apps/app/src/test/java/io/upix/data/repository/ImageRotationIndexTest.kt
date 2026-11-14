package io.upix.data.repository

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * EXIF 朝向在条带读取时做下标重排（替代 Bitmap.createBitmap 全图复制）的
 * 纯函数契约：
 *  - 0/90/180/270 的目标网格尺寸
 *  - 每个源像素落到正确的目标格子（手写期望表，覆盖奇偶尺寸）
 *  - 映射是双射（目标每个格子恰好被写一次）
 */
class ImageRotationIndexTest {

    @Test
    fun `rotated dimensions swap on quarter turns`() {
        assertEquals(4 to 2, rotatedDimensions(4, 2, 0))
        assertEquals(2 to 4, rotatedDimensions(4, 2, 90))
        assertEquals(4 to 2, rotatedDimensions(4, 2, 180))
        assertEquals(2 to 4, rotatedDimensions(4, 2, 270))

        // 奇数尺寸（条带高度与宽高都不整除的场合）
        assertEquals(5 to 3, rotatedDimensions(3, 5, 90))
        assertEquals(5 to 3, rotatedDimensions(3, 5, 270))
        assertEquals(3 to 5, rotatedDimensions(3, 5, 180))

        // 单行/单列/单像素
        assertEquals(1 to 7, rotatedDimensions(7, 1, 90))
        assertEquals(1 to 1, rotatedDimensions(1, 1, 270))
    }

    @Test
    fun `rotation degrees are normalized into 0 90 180 270`() {
        assertEquals(0, normalizeRotationDegrees(0))
        assertEquals(0, normalizeRotationDegrees(360))
        assertEquals(0, normalizeRotationDegrees(-720))
        assertEquals(90, normalizeRotationDegrees(90))
        assertEquals(90, normalizeRotationDegrees(450))
        assertEquals(270, normalizeRotationDegrees(-90))
        assertEquals(180, normalizeRotationDegrees(-180))
        // 非 90 倍数按最近的合法角度归一到 0（安全默认：不旋转）
        assertEquals(0, normalizeRotationDegrees(37))
        // -270° 与 +90° 等价：宽高同样交换
        assertEquals(2 to 4, rotatedDimensions(4, 2, -270))
    }

    @Test
    fun `two by three grid maps clockwise`() {
        // 源 2x3:            90° CW:      180°:        270° (90° CCW):
        //   0 1              4 2 0        5 4          1 3 5
        //   2 3              5 3 1        3 2          0 2 4
        //   4 5                          1 0
        val w = 2
        val h = 3

        val expected90 = intArrayOf(4, 2, 0, 5, 3, 1)
        val expected180 = intArrayOf(5, 4, 3, 2, 1, 0)
        val expected270 = intArrayOf(1, 3, 5, 0, 2, 4)

        for (src in 0 until w * h) {
            val x = src % w
            val y = src / w
            // 期望表是「目标下标 -> 源像素值」，反查即该源像素的目标下标
            assertEquals(
                "90° src=$src",
                indexOf(expected90, src),
                rotatedPixelIndex(x, y, w, h, 90)
            )
            assertEquals(
                "180° src=$src",
                indexOf(expected180, src),
                rotatedPixelIndex(x, y, w, h, 180)
            )
            assertEquals(
                "270° src=$src",
                indexOf(expected270, src),
                rotatedPixelIndex(x, y, w, h, 270)
            )
        }
    }

    @Test
    fun `zero degrees is the identity mapping`() {
        for ((w, h) in listOf(4 to 3, 3 to 4, 5 to 5, 1 to 1, 1 to 7, 7 to 1)) {
            for (y in 0 until h) {
                for (x in 0 until w) {
                    assertEquals(
                        "identity ${w}x$h ($x,$y)",
                        y * w + x,
                        rotatedPixelIndex(x, y, w, h, 0)
                    )
                }
            }
        }
    }

    @Test
    fun `mapping is a bijection for odd and even sizes`() {
        val sizes = listOf(4 to 3, 3 to 4, 5 to 5, 1 to 7, 7 to 1, 2 to 3, 6 to 1, 9 to 4)
        for ((w, h) in sizes) {
            for (degrees in listOf(0, 90, 180, 270)) {
                val (dstWidth, dstHeight) = rotatedDimensions(w, h, degrees)
                val hits = IntArray(dstWidth * dstHeight) { 0 }
                for (y in 0 until h) {
                    for (x in 0 until w) {
                        val dst = rotatedPixelIndex(x, y, w, h, degrees)
                        assertTrue(
                            "out of range ${w}x$h $degrees ($x,$y)->$dst",
                            dst in hits.indices
                        )
                        hits[dst] += 1
                    }
                }
                for ((index, count) in hits.withIndex()) {
                    assertEquals(
                        "${w}x$h @$degrees destination $index written $count time(s)",
                        1,
                        count
                    )
                }
            }
        }
    }

    @Test
    fun `quarter turn rows come from columns`() {
        // 90° CW：目标第 0 列自上而下取自源最后一行；目标最后一行取自源第 0 列。
        val w = 3
        val h = 2
        val (dstWidth, _) = rotatedDimensions(w, h, 90)
        assertEquals(2, dstWidth)
        // 目标 (0,0) = 源 (0, h-1)
        assertEquals(rotatedPixelIndex(0, h - 1, w, h, 90), 0)
        // 目标 (dstWidth-1, 0) = 源 (0, 0)
        assertEquals(rotatedPixelIndex(0, 0, w, h, 90), dstWidth - 1)
    }

    private fun indexOf(table: IntArray, value: Int): Int {
        val index = table.indexOf(value)
        check(index >= 0) { "value $value not in table" }
        return index
    }
}
