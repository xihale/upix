package io.upix.data.repository

import android.graphics.Bitmap
import android.graphics.Color
import android.net.Uri
import androidx.exifinterface.media.ExifInterface
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.GraphicsMode
import java.io.File

/**
 * decodeRgb 的朝向契约（BitmapFactory 回退路径）：
 * EXIF orientation=6 的 3x2 输入必须解成 2x3，像素按 90° 顺时针排布。
 *
 * 这条测试同时约束「按朝向做下标重排」的实现：重排写错方向、字长或宽高没有
 * 交换都会在这里失败。源图每格是 8x8 的纯色块（JPEG 4:2:0 对 1 像素一格
 * 的小图色度失真极大），取每格中心比较。
 */
@RunWith(RobolectricTestRunner::class)
@GraphicsMode(GraphicsMode.Mode.NATIVE)
class DecodeRgbOrientationTest {

    private val cellSize = 8
    private val gridWidth = 3
    private val gridHeight = 2

    // 3x2 网格，每格一个可区分颜色
    private val sourceColors = listOf(
        Color.rgb(255, 0, 0), Color.rgb(0, 255, 0), Color.rgb(0, 0, 255),
        Color.rgb(255, 255, 0), Color.rgb(255, 0, 255), Color.rgb(0, 255, 255)
    )

    @Test
    fun `exif orientation is baked into the rgb buffer`() {
        val decoded = decodeWithOrientation(ExifInterface.ORIENTATION_ROTATE_90)

        // 3x2 格旋转 90° → 2x3 格（每格 8x8 像素）
        assertEquals(2 * cellSize, decoded.width)
        assertEquals(3 * cellSize, decoded.height)
        assertEquals(decoded.width * decoded.height * RGB_CHANNELS, decoded.rgbBytes.size)
        assertCellsRotated(decoded, degrees = 90)
    }

    @Test
    fun `exif orientation 180 reverses the buffer`() {
        val decoded = decodeWithOrientation(ExifInterface.ORIENTATION_ROTATE_180)

        assertEquals(3 * cellSize, decoded.width)
        assertEquals(2 * cellSize, decoded.height)
        assertCellsRotated(decoded, degrees = 180)
    }

    @Test
    fun `exif orientation 270 maps the opposite quarter turn`() {
        val decoded = decodeWithOrientation(ExifInterface.ORIENTATION_ROTATE_270)

        assertEquals(2 * cellSize, decoded.width)
        assertEquals(3 * cellSize, decoded.height)
        assertCellsRotated(decoded, degrees = 270)
    }

    @Test
    fun `normal orientation keeps the source grid`() {
        val decoded = decodeWithOrientation(ExifInterface.ORIENTATION_NORMAL)

        assertEquals(3 * cellSize, decoded.width)
        assertEquals(2 * cellSize, decoded.height)
        assertCellsRotated(decoded, degrees = 0)
    }

    @Test
    fun `mirror orientations keep their mirror`() {
        // 2/4/5/7 各自的完整语义：2 左右翻转、4 上下翻转、5 转置、7 反斜转置。
        // 旧实现把它们折成纯旋转（2→180、5→90、7→270），会画出「转了但没镜像」的图。
        for (code in intArrayOf(2, 4, 5, 7)) {
            val decoded = decodeWithOrientation(code)
            assertCellsOriented(decoded, code)
        }
    }

    /** 每个源格子的中心色 == 目标网格里对应格子中心的色（含镜像码）。 */
    private fun assertCellsOriented(decoded: DecodedRgbImage, orientationCode: Int) {
        val (dstGridWidth, dstGridHeight) = exifOrientedDimensions(
            gridWidth,
            gridHeight,
            orientationCode
        )
        for (y in 0 until gridHeight) {
            for (x in 0 until gridWidth) {
                val expected = sourceColors[y * gridWidth + x]
                val dstCell = exifOrientedPixelIndex(x, y, gridWidth, gridHeight, orientationCode)
                val dstCellX = dstCell % dstGridWidth
                val dstCellY = dstCell / dstGridWidth
                val dstX = dstCellX * cellSize + cellSize / 2
                val dstY = dstCellY * cellSize + cellSize / 2
                val pixelOffset = (dstY * decoded.width + dstX) * RGB_CHANNELS
                assertClose(
                    "R",
                    Color.red(expected),
                    decoded.rgbBytes[pixelOffset],
                    x,
                    y,
                    orientationCode
                )
                assertClose(
                    "G",
                    Color.green(expected),
                    decoded.rgbBytes[pixelOffset + 1],
                    x,
                    y,
                    orientationCode
                )
                assertClose(
                    "B",
                    Color.blue(expected),
                    decoded.rgbBytes[pixelOffset + 2],
                    x,
                    y,
                    orientationCode
                )
            }
        }
        assertEquals(dstGridWidth * cellSize, decoded.width)
        assertEquals(dstGridHeight * cellSize, decoded.height)
    }

    /** 每个源格子的中心色 == 目标网格里对应格子中心的色。 */
    private fun assertCellsRotated(decoded: DecodedRgbImage, degrees: Int) {
        val (dstGridWidth, dstGridHeight) = rotatedDimensions(
            gridWidth,
            gridHeight,
            degrees
        )
        for (y in 0 until gridHeight) {
            for (x in 0 until gridWidth) {
                val expected = sourceColors[y * gridWidth + x]
                val dstCell = rotatedPixelIndex(x, y, gridWidth, gridHeight, degrees)
                val dstCellX = dstCell % dstGridWidth
                val dstCellY = dstCell / dstGridWidth
                // 目标像素坐标（8 倍放大后的格子中心）
                val dstX = dstCellX * cellSize + cellSize / 2
                val dstY = dstCellY * cellSize + cellSize / 2
                val pixelOffset = (dstY * decoded.width + dstX) * RGB_CHANNELS
                assertClose("R", Color.red(expected), decoded.rgbBytes[pixelOffset], x, y, degrees)
                assertClose(
                    "G",
                    Color.green(expected),
                    decoded.rgbBytes[pixelOffset + 1],
                    x,
                    y,
                    degrees
                )
                assertClose(
                    "B",
                    Color.blue(expected),
                    decoded.rgbBytes[pixelOffset + 2],
                    x,
                    y,
                    degrees
                )
            }
        }
        assertEquals(dstGridWidth * cellSize, decoded.width)
        assertEquals(dstGridHeight * cellSize, decoded.height)
    }

    private fun assertClose(
        channel: String,
        expected: Int,
        actualByte: Byte,
        x: Int,
        y: Int,
        degrees: Int
    ) {
        val actual = actualByte.toInt() and 0xFF
        if (kotlin.math.abs(expected - actual) > 40) {
            throw AssertionError(
                "$channel mismatch at source cell ($x,$y) @${degrees}°: " +
                    "expected=$expected actual=$actual"
            )
        }
    }

    private fun decodeWithOrientation(orientation: Int): DecodedRgbImage {
        val context = RuntimeEnvironment.getApplication()
        val file = File(context.cacheDir, "portrait-$orientation.jpg")
        val bitmap = Bitmap.createBitmap(
            gridWidth * cellSize,
            gridHeight * cellSize,
            Bitmap.Config.ARGB_8888
        )
        for (y in 0 until gridHeight) {
            for (x in 0 until gridWidth) {
                val color = sourceColors[y * gridWidth + x]
                for (py in 0 until cellSize) {
                    for (px in 0 until cellSize) {
                        bitmap.setPixel(x * cellSize + px, y * cellSize + py, color)
                    }
                }
            }
        }
        file.outputStream().use { stream ->
            bitmap.compress(Bitmap.CompressFormat.JPEG, 100, stream)
        }
        ExifInterface(file.absolutePath).apply {
            setAttribute(ExifInterface.TAG_ORIENTATION, orientation.toString())
            saveAttributes()
        }

        var error: String? = null
        val decoded = decodeRgb(
            resolver = context.contentResolver,
            uri = Uri.fromFile(file),
            displayName = file.name,
            context = context
        ) { message -> error = message }
        assertNotNull("decodeRgb returned null: $error", decoded)
        return decoded!!
    }
}
