package io.upix

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Color
import androidx.test.platform.app.InstrumentationRegistry
import io.upix.nativelib.NCNNEngine
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.fail
import kotlin.math.abs

/**
 * Shared helpers for the native-decoder instrumentation tests
 * ([NativeDecodeParityTest], [NativeProcessImageTest]).
 *
 * Everything here talks to the JNI surface only
 * ([NCNNEngine.nativeDecodeImage]) plus the platform decoder, and re-implements
 * the expected transforms from the EXIF spec — no dependency on
 * `data/repository/ImageRgb.kt` internals, so these tests keep working while
 * that file is refactored.
 */
internal object NativeDecodeSupport {

    /** Packed RGB888 decode result as the JNI contract returns it. */
    class NativeRgb(val width: Int, val height: Int, val bytes: ByteArray) {
        val pixelCount: Int get() = width * height
    }

    /** `CSDEC` lines are the machine-readable evidence trail (logcat tag Upix). */
    fun log(message: String) {
        android.util.Log.i("Upix", "CSDEC $message")
    }

    /**
     * Decodes [encoded] through [NCNNEngine.nativeDecodeImage].
     *
     * Returns null when the native decoder declines the input (the app then
     * falls back to the platform decoder); the JNI error string is logged so a
     * failing assertion has a reason attached. Contract violations (non-3
     * channels, wrong byte count) fail the test instead of returning null —
     * those are bugs, not fallbacks.
     */
    fun nativeDecode(
        encoded: ByteArray,
        format: String,
        exifOrientation: Int = 1
    ): NativeRgb? {
        val meta = LongArray(3)
        val pixels = NCNNEngine.nativeDecodeImage(encoded, format, exifOrientation, meta, null)
        if (pixels == null) {
            val reason = runCatching { NCNNEngine.nativeGetLastError() }.getOrNull()
            log("native-declined format=$format bytes=${encoded.size} reason=${reason?.trim()}")
            return null
        }
        val width = meta[0].toInt()
        val height = meta[1].toInt()
        val channels = meta[2].toInt()
        assertEquals(
            "nativeDecodeImage(format=$format) must normalise channels to 3 " +
                "(outMeta=[$width, $height, $channels])",
            3,
            channels
        )
        assertEquals(
            "nativeDecodeImage(format=$format) byte count must be w*h*3 " +
                "($width x $height), got ${pixels.size}",
            width * height * 3,
            pixels.size
        )
        return NativeRgb(width, height, pixels)
    }

    /** Asserts the native decoder handles [encoded]; fails with the JNI reason when not. */
    fun requireNativeDecode(
        encoded: ByteArray,
        format: String,
        exifOrientation: Int = 1
    ): NativeRgb {
        val decoded = nativeDecode(encoded, format, exifOrientation)
        assertNotNull(
            "nativeDecodeImage declined $format input (${encoded.size} bytes) — " +
                "the native main path must decode this format",
            decoded
        )
        return decoded!!
    }

    /** Platform decoder, configured like the app's fallback path (ARGB_8888). */
    fun platformDecode(encoded: ByteArray, label: String): Bitmap {
        val options = BitmapFactory.Options().apply {
            inPreferredConfig = Bitmap.Config.ARGB_8888
            inScaled = false
        }
        val bitmap = BitmapFactory.decodeByteArray(encoded, 0, encoded.size, options)
        assertNotNull(
            "platform BitmapFactory could not decode $label (${encoded.size} bytes)",
            bitmap
        )
        return bitmap!!
    }

    /**
     * ARGB_8888 → packed RGB888, alpha dropped, row by row — the exact
     * convention the app's platform fallback uses (`pixels[i] shr 16` etc.).
     */
    fun Bitmap.toRgbBytes(): ByteArray {
        val width = width
        val height = height
        val out = ByteArray(width * height * 3)
        val row = IntArray(width)
        var offset = 0
        for (y in 0 until height) {
            getPixels(row, 0, width, 0, y, width, 1)
            for (x in 0 until width) {
                val argb = row[x]
                out[offset++] = (argb shr 16 and 0xFF).toByte()
                out[offset++] = (argb shr 8 and 0xFF).toByte()
                out[offset++] = (argb and 0xFF).toByte()
            }
        }
        return out
    }

    class PixelDiff(
        val maxDiff: Int,
        val meanDiff: Double,
        val psnr: Double,
        val overTolerance: Int,
        val totalBytes: Int,
        val worstIndex: Int
    ) {
        override fun toString(): String =
            "maxDiff=%d meanAbs=%.4f psnr=%.2fdB over=%d/%d worstByteOffset=%d".format(
                maxDiff, meanDiff, psnr, overTolerance, totalBytes, worstIndex
            )
    }

    /** Byte-wise comparison of two packed RGB buffers (expected = platform). */
    fun diff(expected: ByteArray, actual: ByteArray, tolerance: Int = 0): PixelDiff {
        val n = minOf(expected.size, actual.size)
        var maxDiff = 0
        var sum = 0L
        var sumSquares = 0L
        var over = 0
        var worst = -1
        for (i in 0 until n) {
            val e = expected[i].toInt() and 0xFF
            val a = actual[i].toInt() and 0xFF
            val d = abs(e - a)
            sum += d
            sumSquares += d.toLong() * d
            if (d > maxDiff) {
                maxDiff = d
                worst = i
            }
            if (d > tolerance) over++
        }
        if (n == 0) return PixelDiff(0, 0.0, Double.POSITIVE_INFINITY, 0, 0, -1)
        val mse = sumSquares.toDouble() / n
        // Peak = 255 per channel: the usual PSNR on 8-bit samples.
        val psnr = if (mse == 0.0) Double.POSITIVE_INFINITY else 10.0 * kotlin.math.log10(255.0 * 255.0 / mse)
        return PixelDiff(maxDiff, sum.toDouble() / n, psnr, over, n, worst)
    }

    private fun assertGeometry(
        label: String,
        expected: ByteArray,
        expectedWidth: Int,
        expectedHeight: Int,
        actual: NativeRgb
    ) {
        assertEquals(
            "$label: width — expected $expectedWidth, native ${actual.width}" +
                " (native frame ${actual.width}x${actual.height}, expected" +
                " ${expectedWidth}x$expectedHeight)",
            expectedWidth,
            actual.width
        )
        assertEquals(
            "$label: height — expected $expectedHeight, native ${actual.height}" +
                " (native frame ${actual.width}x${actual.height}, expected" +
                " ${expectedWidth}x$expectedHeight)",
            expectedHeight,
            actual.height
        )
        assertEquals(
            "$label: buffer length — expected ${expected.size}, got ${actual.bytes.size}",
            expected.size,
            actual.bytes.size
        )
    }

    /**
     * Asserts [actual] matches [expected] within [tolerance] on **every** byte.
     * For lossless formats (png, lossless webp) and for the EXIF transforms
     * (pure pixel permutation, no resampling) this is the right metric: a
     * single byte off means a real bug (wrong offset, wrong channel order).
     * Measured on a Pixel-API-31 emulator: maxDiff = 0 for png/webp and for
     * every orientation transform.
     */
    fun assertRgbClose(
        label: String,
        expected: ByteArray,
        expectedWidth: Int,
        expectedHeight: Int,
        actual: NativeRgb,
        tolerance: Int,
        channels: Int = 3
    ) {
        assertGeometry(label, expected, expectedWidth, expectedHeight, actual)
        val d = diff(expected, actual.bytes, tolerance)
        log("$label tol=$tolerance $d")
        assertTrueOrFail(
            "$label: native output differs from the platform decode beyond $tolerance/255 " +
                "levels — $d. First offending pixel: " +
                describePixel(d.worstIndex, expected, actual.bytes, expectedWidth) +
                " (a pure permutation comparison, so any difference is a real bug)",
            d.maxDiff <= tolerance
        )
    }

    /**
     * Comparison for **lossy** formats (baseline/progressive JPEG, CMYK JPEG).
     *
     * A per-byte bound is the wrong test here: both sides decode the same file
     * with libjpeg-turbo's IDCT and dequantisation, but they upsample chroma
     * with different filters (libjpeg's "fancy" triangular filter vs Skia's
     * YCbCr path), so pixels next to a hard colour edge legitimately differ by
     * tens of levels even though both decodes are conformant. Measured on a
     * 96x64 Android-encoded q95 4:2:0 JPEG: maxDiff = 60 with meanAbs = 1.37
     * (PSNR ~40 dB); the extreme outliers are the native decode being *closer*
     * to the source, not further from it.
     *
     * What this metric does catch, and a per-byte bound cannot (the outliers
     * mask it): channel swaps, row-stride errors, off-by-one shifts, wrong
     * colour-space handling — all of which collapse PSNR below ~20 dB.
     */
    fun assertRgbVisuallyClose(
        label: String,
        expected: ByteArray,
        expectedWidth: Int,
        expectedHeight: Int,
        actual: NativeRgb,
        minPsnr: Double,
        maxMeanAbs: Double,
        channels: Int = 3
    ) {
        assertGeometry(label, expected, expectedWidth, expectedHeight, actual)
        val d = diff(expected, actual.bytes)
        log("$label psnrFloor=$minPsnr meanAbsCeil=$maxMeanAbs $d")
        assertTrueOrFail(
            "$label: PSNR ${("%.2f".format(d.psnr))} dB is below the $minPsnr dB floor — " +
                "native and platform decodes are not the same image any more ($d). " +
                "Worst pixel: " +
                describePixel(d.worstIndex, expected, actual.bytes, expectedWidth),
            d.psnr >= minPsnr
        )
        assertTrueOrFail(
            "$label: mean absolute difference ${("%.4f".format(d.meanDiff))} exceeds " +
                "$maxMeanAbs levels — a systematic offset, not chroma-upsampling noise ($d)",
            d.meanDiff <= maxMeanAbs
        )
    }

    /** Byte-for-byte comparison of two already-sliced buffers. */
    fun assertBytesClose(label: String, expected: ByteArray, actual: ByteArray, tolerance: Int) {
        assertEquals("$label: buffer length", expected.size, actual.size)
        val d = diff(expected, actual, tolerance)
        log("$label tol=$tolerance $d")
        assertTrueOrFail(
            "$label: differs beyond $tolerance/255 levels — $d",
            d.maxDiff <= tolerance
        )
    }

    /**
     * Splits both buffers down to the pixels the platform decode reports as
     * **fully opaque**.
     *
     * `BitmapFactory` hands back a premultiplied ARGB bitmap and `getPixels`
     * returns those stored values, so a translucent pixel's RGB arrives
     * darkened (a fully transparent one arrives as 0,0,0), and 8-bit
     * premultiply/unpremultiply round-trips lose up to a few levels. The native
     * decoder keeps **straight** alpha and returns the stored RGB. Comparing
     * translucent pixels would therefore compare two different conventions,
     * not two decoders — so the strict comparison is restricted to opaque
     * pixels and the translucent population is reported separately.
     */
    fun opaqueOnly(bitmap: Bitmap, platformRgb: ByteArray, native: NativeRgb): OpaqueSplit {
        require(bitmap.width == native.width && bitmap.height == native.height) {
            "opaqueOnly needs matching frames: platform ${bitmap.width}x${bitmap.height}, " +
                "native ${native.width}x${native.height}"
        }
        val pixelCount = bitmap.width * bitmap.height
        val row = IntArray(bitmap.width)
        val platformOut = java.io.ByteArrayOutputStream(pixelCount * 3)
        val nativeOut = java.io.ByteArrayOutputStream(pixelCount * 3)
        var opaque = 0
        var translucent = 0
        for (y in 0 until bitmap.height) {
            bitmap.getPixels(row, 0, bitmap.width, 0, y, bitmap.width, 1)
            for (x in 0 until bitmap.width) {
                val alpha = row[x] ushr 24
                val offset = (y * bitmap.width + x) * 3
                if (alpha == 255) {
                    opaque++
                    platformOut.write(platformRgb, offset, 3)
                    nativeOut.write(native.bytes, offset, 3)
                } else {
                    translucent++
                }
            }
        }
        return OpaqueSplit(opaque, translucent, platformOut.toByteArray(), nativeOut.toByteArray())
    }

    class OpaqueSplit(
        val opaquePixels: Int,
        val translucentPixels: Int,
        val platformOpaque: ByteArray,
        val nativeOpaque: ByteArray
    )

    private fun describePixel(
        byteOffset: Int,
        expected: ByteArray,
        actual: ByteArray,
        width: Int
    ): String {
        if (byteOffset < 0 || byteOffset >= expected.size) return "n/a"
        val pixel = byteOffset / 3
        val x = pixel % width
        val y = pixel / width
        val base = pixel * 3
        fun rgb(buf: ByteArray) = String.format(
            "(%3d,%3d,%3d)",
            buf[base].toInt() and 0xFF,
            buf[base + 1].toInt() and 0xFF,
            buf[base + 2].toInt() and 0xFF
        )
        return "at ($x,$y) platform=${rgb(expected)} native=${rgb(actual)}"
    }

    fun assertTrueOrFail(message: String, condition: Boolean) {
        if (!condition) fail(message)
    }

    /** Test-APK asset (src/androidTest/assets), e.g. "decode/progressive.jpg". */
    fun asset(name: String): ByteArray {
        val context = InstrumentationRegistry.getInstrumentation().context
        return context.assets.open(name).use { it.readBytes() }
    }

    /**
     * Deterministic 96x64 RGB test image: gradients plus strongly asymmetric
     * markers (red block top-left, green block bottom-right, blue square
     * off-centre). Any wrong mirror/rotation shows up as a large diff instead
     * of a plausible-looking image.
     */
    fun syntheticBitmap(width: Int = 96, height: Int = 64): Bitmap {
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        val pixels = IntArray(width * height)
        for (y in 0 until height) {
            for (x in 0 until width) {
                val r = (x * 255 / (width - 1)).coerceIn(0, 255)
                val g = (y * 255 / (height - 1)).coerceIn(0, 255)
                val b = ((x + y) * 255 / (width + height - 2)).coerceIn(0, 255)
                pixels[y * width + x] = Color.rgb(r, g, b)
            }
        }
        fun fill(x0: Int, y0: Int, x1: Int, y1: Int, color: Int) {
            for (y in y0 until y1) {
                for (x in x0 until x1) {
                    if (x in 0 until width && y in 0 until height) pixels[y * width + x] = color
                }
            }
        }
        fill(2, 2, width / 5, height / 4, Color.rgb(255, 0, 0))
        fill(width - width / 5, height - height / 4, width - 2, height - 2, Color.rgb(0, 200, 40))
        fill(width / 2 - 4, height / 3 - 3, width / 2 + 4, height / 3 + 3, Color.rgb(20, 40, 220))
        bitmap.setPixels(pixels, 0, width, 0, 0, width, height)
        return bitmap
    }

    fun Bitmap.encode(format: Bitmap.CompressFormat, quality: Int): ByteArray {
        val out = java.io.ByteArrayOutputStream()
        if (!compress(format, quality, out)) {
            fail("platform encoder failed for $format quality=$quality")
        }
        return out.toByteArray()
    }

    /**
     * Reference implementation of the EXIF orientation transforms, mirroring
     * `share/utils/exif.cpp::transpose_transform` / `autorotate_image` exactly
     * (that is what `nativeDecodeImage` runs through `autorotate_image`):
     *
     *   out(x,y) = in(w-1-x, y)       orientation 2 (mirror horizontal)
     *   out(x,y) = in(w-1-x, h-1-y)   orientation 3 (rotate 180°)
     *   out(x,y) = in(x, h-1-y)       orientation 4 (mirror vertical)
     *   out(x,y) = in(y, x)           orientation 5 (transpose)
     *   out(x,y) = in(y, h-1-x)       orientation 6 (rotate 90° CW)
     *   out(x,y) = in(w-1-y, h-1-x)   orientation 7 (transverse)
     *   out(x,y) = in(w-1-y, x)       orientation 8 (rotate 90° CCW)
     *
     * Orientations 5-8 swap width and height.
     */
    fun applyExifOrientation(
        rgb: ByteArray,
        width: Int,
        height: Int,
        orientation: Int
    ): Triple<Int, Int, ByteArray> {
        require(orientation in 1..8) { "invalid EXIF orientation: $orientation" }
        if (orientation == 1) return Triple(width, height, rgb)
        val outWidth = if (orientation >= 5) height else width
        val outHeight = if (orientation >= 5) width else height
        val out = ByteArray(outWidth * outHeight * 3)
        var dst = 0
        for (y in 0 until outHeight) {
            for (x in 0 until outWidth) {
                val sx: Int
                val sy: Int
                when (orientation) {
                    2 -> { sx = width - 1 - x; sy = y }
                    3 -> { sx = width - 1 - x; sy = height - 1 - y }
                    4 -> { sx = x; sy = height - 1 - y }
                    5 -> { sx = y; sy = x }
                    6 -> { sx = y; sy = height - 1 - x }
                    7 -> { sx = width - 1 - y; sy = height - 1 - x }
                    else -> { sx = width - 1 - y; sy = x } // 8
                }
                val src = (sy * width + sx) * 3
                out[dst++] = rgb[src]
                out[dst++] = rgb[src + 1]
                out[dst++] = rgb[src + 2]
            }
        }
        return Triple(outWidth, outHeight, out)
    }

    /**
     * The rotation-only transform the **platform fallback path** applies
     * (`exifOrientationDegrees` + `applyExifRotation`): clockwise rotation with
     * no mirroring, so 2/5/7 lose their flip and 4 becomes a 180° rotation.
     */
    fun applyPlatformRotationOnly(
        rgb: ByteArray,
        width: Int,
        height: Int,
        orientation: Int
    ): Triple<Int, Int, ByteArray> {
        val clockwiseDegrees = when (orientation) {
            2, 3, 4 -> 180
            5, 6 -> 90
            7, 8 -> 270
            else -> 0
        }
        if (clockwiseDegrees == 0) return Triple(width, height, rgb)
        // Clockwise rotation == the EXIF transpose codes' maths for 6/8; here it
        // is expressed directly so it stays independent of the EXIF table.
        val outWidth = if (clockwiseDegrees == 180) width else height
        val outHeight = if (clockwiseDegrees == 180) height else width
        val out = ByteArray(outWidth * outHeight * 3)
        var dst = 0
        for (y in 0 until outHeight) {
            for (x in 0 until outWidth) {
                val sx: Int
                val sy: Int
                when (clockwiseDegrees) {
                    180 -> { sx = width - 1 - x; sy = height - 1 - y }
                    90 -> { sx = y; sy = height - 1 - x }
                    else -> { sx = width - 1 - y; sy = x }
                }
                val src = (sy * width + sx) * 3
                out[dst++] = rgb[src]
                out[dst++] = rgb[src + 1]
                out[dst++] = rgb[src + 2]
            }
        }
        return Triple(outWidth, outHeight, out)
    }
}
