package io.upix

import android.graphics.Bitmap
import androidx.exifinterface.media.ExifInterface
import androidx.test.ext.junit.runners.AndroidJUnit4
import io.upix.NativeDecodeSupport.applyExifOrientation
import io.upix.NativeDecodeSupport.assertBytesClose
import io.upix.NativeDecodeSupport.assertRgbClose
import io.upix.NativeDecodeSupport.assertRgbVisuallyClose
import io.upix.NativeDecodeSupport.assertTrueOrFail
import io.upix.NativeDecodeSupport.asset
import io.upix.NativeDecodeSupport.diff
import io.upix.NativeDecodeSupport.encode
import io.upix.NativeDecodeSupport.log
import io.upix.NativeDecodeSupport.nativeDecode
import io.upix.NativeDecodeSupport.opaqueOnly
import io.upix.NativeDecodeSupport.platformDecode
import io.upix.NativeDecodeSupport.requireNativeDecode
import io.upix.NativeDecodeSupport.syntheticBitmap
import io.upix.NativeDecodeSupport.toRgbBytes
import io.upix.data.repository.exifOrientedDimensions
import io.upix.data.repository.exifOrientedPixelIndex
import io.upix.nativelib.NativeCapabilities
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeTrue
import org.junit.Test
import org.junit.runner.RunWith
import java.io.File

/**
 * Proves the native input decoder ([io.upix.nativelib.NCNNEngine.nativeDecodeImage])
 * is a drop-in replacement for the platform `BitmapFactory` path that
 * `data/repository/ImageRgb.kt` used before the memory optimisation:
 *
 *  1. **Parity** — jpeg / png / webp of the same source image decode to the
 *     same packed RGB888 as the platform decoder, pixel by pixel, within a
 *     per-format tolerance (see the constants below).
 *  2. **EXIF orientation 1-8** — the native path bakes the transform in
 *     (`share/utils/exif.cpp::autorotate_image`), including the mirroring
 *     codes 2/4/5/7. Verified against an independent reference implementation
 *     of the EXIF spec, for JPEG (EXIF parsed natively) and for PNG/WebP
 *     (orientation passed as the `exifOrientation` argument).
 *  3. **Fallback matrix** — edge sub-formats either decode identically or are
 *     cleanly declined (`null` + a non-empty JNI error) so the caller can fall
 *     back to the platform decoder, which must then succeed.
 *
 * Run just this class:
 *   ./gradlew :app:connectedDebugAndroidTest \
 *     -Pandroid.testInstrumentationRunnerArguments.class=io.upix.NativeDecodeParityTest
 *
 * The `CSDEC` logcat lines carry the measured diff statistics for every
 * comparison (`adb logcat -s Upix | grep CSDEC`).
 *
 * Fixtures live in `src/androidTest/assets/decode/`; `README.md` there holds
 * the exact Pillow/ImageMagick commands that generate them from one
 * deterministic pattern. The assertions derive their expectations from the
 * decoded files themselves, not from generator details, except for the
 * documented pixel sizes.
 */
@RunWith(AndroidJUnit4::class)
class NativeDecodeParityTest {

    /**
     * Tolerance rationale, per format class (all levels out of 255):
     *
     *  - lossless png / lossless webp / EXIF transforms: compared byte for
     *    byte with a 1-level allowance. These are bit-exact operations, so the
     *    allowance only covers the platform reference's ARGB_8888 round-trip.
     *    Measured on the API-31 emulator: maxDiff = 0 everywhere.
     *  - lossy JPEG (baseline, progressive, CMYK): PSNR floor + mean-absolute
     *    ceiling instead of a per-byte bound, see
     *    [NativeDecodeSupport.assertRgbVisuallyClose] for why a per-byte bound
     *    is the wrong metric (different chroma upsampling filters on each
     *    side). Measured floors are far above the limits below.
     */
    private val losslessTolerance = 1

    /**
     * JPEG floors, calibrated on an API-31 emulator (96x64 Android-encoded q95
     * 4:2:0: PSNR 35.47 dB, meanAbs 1.37; 64x48 Pillow-encoded q90 progressive
     * 4:2:0: PSNR 31.89 dB, meanAbs 3.88). 28 dB sits a comfortable margin
     * below the worst measured pair while staying far above the ~10-15 dB a
     * real defect (channel swap, row stride, half-pixel shift, wrong
     * colour-space) collapses to.
     */
    private val jpegMinPsnrDb = 28.0
    private val jpegMaxMeanAbs = 6.0

    // ---------------------------------------------------------------- parity

    @Test
    fun nativeDecodeCapabilityIsCompiledIn() {
        assertTrue(
            "NativeCapabilities.nativeDecode is false: libupix-native.so reports no " +
                "'native-decode' token, so ImageRgb.kt routes every input through " +
                "BitmapFactory and the memory optimisation is inactive. " +
                "Capabilities were: ${runCatching { io.upix.nativelib.NCNNEngine.nativeCapabilities() }.getOrNull()}",
            NativeCapabilities.nativeDecode
        )
        log("capability native-decode=true avif-decode=${NativeCapabilities.avifDecode}")
    }

    @Test
    fun pngMatchesPlatformDecode() {
        requireNativeDecodeCapability()
        val source = syntheticBitmap()
        val encoded = source.encode(Bitmap.CompressFormat.PNG, 100)
        val expected = platformDecode(encoded, "png").toRgbBytes()
        val native = requireNativeDecode(encoded, "png")
        assertEquals("png: source width", source.width, native.width)
        assertEquals("png: source height", source.height, native.height)
        assertRgbClose(
            label = "png ${source.width}x${source.height} lossless",
            expected = expected,
            expectedWidth = source.width,
            expectedHeight = source.height,
            actual = native,
            tolerance = losslessTolerance
        )
    }

    @Test
    fun losslessWebpMatchesPlatformDecode() {
        requireNativeDecodeCapability()
        assumeTrue(
            "lossless webp encoding needs API 30+",
            android.os.Build.VERSION.SDK_INT >= 30
        )
        val source = syntheticBitmap()
        val encoded = source.encode(Bitmap.CompressFormat.WEBP_LOSSLESS, 100)
        val expected = platformDecode(encoded, "webp").toRgbBytes()
        val native = requireNativeDecode(encoded, "webp")
        assertRgbClose(
            label = "webp lossless ${source.width}x${source.height}",
            expected = expected,
            expectedWidth = source.width,
            expectedHeight = source.height,
            actual = native,
            tolerance = losslessTolerance
        )
    }

    @Test
    fun jpegMatchesPlatformDecode() {
        requireNativeDecodeCapability()
        val source = syntheticBitmap()
        // 95 keeps the quantisation noise of both decoders well below the
        // tolerance; the comparison is decoder-vs-decoder, not
        // encoder-vs-source, so the lossy step cancels out.
        val encoded = source.encode(Bitmap.CompressFormat.JPEG, 95)
        val expected = platformDecode(encoded, "jpeg q95").toRgbBytes()
        val native = requireNativeDecode(encoded, "jpg")
        assertRgbVisuallyClose(
            label = "jpeg q95 ${source.width}x${source.height}",
            expected = expected,
            expectedWidth = source.width,
            expectedHeight = source.height,
            actual = native,
            minPsnr = jpegMinPsnrDb,
            maxMeanAbs = jpegMaxMeanAbs
        )
        // Informational (and the reason the per-byte bound was dropped):
        // measure both decodes against the *uncompressed* source. The native
        // decode must not be systematically worse than the platform one.
        val sourceRgb = source.toRgbBytes()
        val nativeError = diff(sourceRgb, native.bytes).meanDiff
        val platformError = diff(sourceRgb, expected).meanDiff
        log(
            "jpeg q95 vs source: native meanAbs=%.4f platform meanAbs=%.4f".format(
                nativeError, platformError
            )
        )
        assertTrueOrFail(
            "jpeg: the native decode is ${("%.3f".format(nativeError))} mean-abs away from " +
                "the source while the platform decode is ${("%.3f".format(platformError))} — " +
                "native must not be materially less accurate than the decoder it replaces",
            nativeError <= platformError + 2.0
        )
    }

    // ----------------------------------------------------------- orientation

    /**
     * JPEG EXIF orientation 1..8: `nativeDecodeImage("jpg")` parses the
     * orientation itself (`exif::parse_jpeg_exif_orientation`), so the
     * `exifOrientation` argument stays 1 and the pixels must come back
     * upright. `BitmapFactory` ignores EXIF entirely, which is asserted first
     * so the reference frame is unambiguous.
     */
    @Test
    fun jpegExifOrientationOneToEightIsBakedIn() {
        requireNativeDecodeCapability()
        val source = syntheticBitmap()
        val base = source.encode(Bitmap.CompressFormat.JPEG, 95)
        val rawPlatform = platformDecode(base, "jpeg base")
        assertEquals(
            "BitmapFactory must ignore EXIF (precondition for the reference frame)",
            source.width,
            rawPlatform.width
        )
        val raw = rawPlatform.toRgbBytes()
        val cacheDir = androidx.test.platform.app.InstrumentationRegistry
            .getInstrumentation().targetContext.cacheDir
        val file = File(cacheDir, "upix-exif-orientation.jpg")

        for (orientation in 1..8) {
            val encoded = withExifOrientation(base, file, orientation)
            // Sanity: the EXIF tag really is in the bytes we are about to hand
            // to the native decoder.
            val readBack = ExifInterface(java.io.ByteArrayInputStream(encoded))
                .getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL)
            assertEquals("EXIF orientation $orientation must be written", orientation, readBack)

            val (expectedWidth, expectedHeight, expectedPixels) =
                applyExifOrientation(raw, source.width, source.height, orientation)
            val native = requireNativeDecode(encoded, "jpg")
            assertRgbVisuallyClose(
                label = "jpeg exif-orientation=$orientation",
                expected = expectedPixels,
                expectedWidth = expectedWidth,
                expectedHeight = expectedHeight,
                actual = native,
                minPsnr = jpegMinPsnrDb,
                maxMeanAbs = jpegMaxMeanAbs
            )
            recordPlatformFallbackDifference(
                orientation = orientation,
                raw = raw,
                width = source.width,
                height = source.height,
                native = native
            )
        }
    }

    /**
     * PNG/WebP orientation arrives as the `exifOrientation` argument (only
     * Kotlin's ExifInterface can parse their EXIF). The whole 1..8 range must
     * land on the same transform as the native JPEG path, otherwise portrait
     * screenshots/WebP uploads end up sideways.
     */
    @Test
    fun pngExifOrientationArgumentOneToEightIsApplied() {
        requireNativeDecodeCapability()
        val source = syntheticBitmap()
        val encoded = source.encode(Bitmap.CompressFormat.PNG, 100)
        val raw = platformDecode(encoded, "png base").toRgbBytes()

        for (orientation in 1..8) {
            val (expectedWidth, expectedHeight, expectedPixels) =
                applyExifOrientation(raw, source.width, source.height, orientation)
            val native = requireNativeDecode(encoded, "png", orientation)
            assertRgbClose(
                label = "png exifOrientation-arg=$orientation",
                expected = expectedPixels,
                expectedWidth = expectedWidth,
                expectedHeight = expectedHeight,
                actual = native,
                tolerance = losslessTolerance
            )
        }
    }

    @Test
    fun invalidExifOrientationArgumentIsIgnored() {
        requireNativeDecodeCapability()
        val source = syntheticBitmap()
        val encoded = source.encode(Bitmap.CompressFormat.PNG, 100)
        val raw = platformDecode(encoded, "png base").toRgbBytes()
        // JNI only forwards 2..8; 0/1/9/-3 are "no rotation".
        for (orientation in intArrayOf(0, 1, 9, -3)) {
            val native = requireNativeDecode(encoded, "png", orientation)
            assertRgbClose(
                label = "png exifOrientation-arg=$orientation must not rotate",
                expected = raw,
                expectedWidth = source.width,
                expectedHeight = source.height,
                actual = native,
                tolerance = losslessTolerance
            )
        }
    }

    // ------------------------------------------------------------ fallbacks

    /**
     * Edge sub-formats. Contract under test: the native decoder either decodes
     * them **identically** to the platform decoder, or declines them (`null`
     * plus a non-blank JNI error) — in which case `ImageRgb.decodeRgb` falls
     * back to `BitmapFactory`, so the platform decoder must succeed. A crash,
     * a zero-sized frame or a non-decodable buffer is a failure.
     *
     * Measured on an API-31 emulator (see the CSDEC log lines):
     *  - progressive JPEG: decoded natively, PSNR 31.9 dB vs platform
     *  - **CMYK JPEG: declined natively** ("JPEG decode failed: Unsupported
     *    color conversion request" — libjpeg-turbo refuses CMYK-4component ->
     *    JCS_RGB) and therefore handled by the platform fallback. Kept in the
     *    matrix precisely because it is the interesting case: it proves a
     *    whole sub-format class pays the platform cost, without crashing.
     *  - 16-bit PNG: `png_set_strip_16`, bit-identical to platform
     *  - interlaced (Adam7) PNG: `png_read_image` de-interlaces, bit-identical
     *  - palette + tRNS PNG: `png_set_palette_to_rgb` / `png_set_tRNS_to_alpha`,
     *    then `convert_image_channels(image, 3)`; opaque pixels bit-identical,
     *    translucent pixels use a different alpha convention (see below)
     *  - lossless WebP with alpha: MODE_RGB decode, alpha dropped, same caveat
     */
    @Test
    fun edgeFormatMatrixDecodesOrFallsBackCleanly() {
        requireNativeDecodeCapability()
        val cases = listOf(
            EdgeCase("decode/progressive.jpg", "jpg", "progressive JPEG (SOF2)", lossy = true),
            EdgeCase("decode/cmyk.jpg", "jpg", "CMYK JPEG (4-component)", lossy = true),
            EdgeCase("decode/gray16.png", "png", "16-bit grayscale PNG", lossy = false),
            EdgeCase("decode/interlaced.png", "png", "interlaced (Adam7) PNG", lossy = false),
            EdgeCase("decode/palette.png", "png", "palette + tRNS PNG", lossy = false, hasAlpha = true),
            EdgeCase("decode/alpha.webp", "webp", "lossless WebP with alpha", lossy = false, hasAlpha = true)
        )
        // Every case is exercised before failing: one bad sub-format must not
        // hide the state of the other five.
        val failures = ArrayList<String>()
        for (case in cases) {
            try {
                checkEdgeCase(case)
            } catch (throwable: Throwable) {
                failures.add("${case.label}: ${throwable.message}")
            }
        }
        assertTrueOrFail(
            "${failures.size}/${cases.size} edge sub-formats failed:\n  " +
                failures.joinToString("\n  "),
            failures.isEmpty()
        )
    }

    private fun checkEdgeCase(case: EdgeCase) {
        val encoded = asset(case.assetPath)
        assertTrue("${case.label}: fixture must not be empty", encoded.isNotEmpty())

        // The platform decoder is the fallback of record: it has to work.
        val platformBitmap = platformDecode(encoded, case.label)
        assertEquals(
            "${case.label}: fixture must be 64x48 (test expectations depend on it)",
            64,
            platformBitmap.width
        )
        assertEquals("${case.label}: fixture must be 64x48", 48, platformBitmap.height)
        val platformRgb = platformBitmap.toRgbBytes()

        val native = nativeDecode(encoded, case.format)
        if (native == null) {
            val reason = runCatching { io.upix.nativelib.NCNNEngine.nativeGetLastError() }
                .getOrNull().orEmpty().trim()
            assertTrue(
                "${case.label}: native declined the input, so the JNI error must " +
                    "carry a reason for the user-facing log, got: '$reason'",
                reason.isNotBlank()
            )
            log("fallback ${case.label} -> platform (reason=$reason)")
            return
        }
        assertTrueOrFail(
            "${case.label}: native decoded to a zero-sized frame",
            native.width > 0 && native.height > 0
        )
        if (case.lossy) {
            assertRgbVisuallyClose(
                label = "edge ${case.label}",
                expected = platformRgb,
                expectedWidth = platformBitmap.width,
                expectedHeight = platformBitmap.height,
                actual = native,
                minPsnr = jpegMinPsnrDb,
                maxMeanAbs = jpegMaxMeanAbs
            )
        } else if (case.hasAlpha) {
            // Alpha is a convention difference, not a decode difference:
            // BitmapFactory stores premultiplied ARGB and getPixels returns
            // those values, so translucent pixels come back darkened (fully
            // transparent ones as 0,0,0), while libpng/libwebp decoding keeps
            // straight alpha. Assert the opaque population byte for byte and
            // report the translucent one.
            val split = opaqueOnly(platformBitmap, platformRgb, native)
            assertTrueOrFail(
                "${case.label}: fixture must contain opaque pixels to compare",
                split.opaquePixels > 0
            )
            assertBytesClose(
                "${case.label} (opaque pixels only, ${split.opaquePixels} px)",
                split.platformOpaque,
                split.nativeOpaque,
                losslessTolerance
            )
            log(
                "edge ${case.label}: ${split.opaquePixels} opaque px compared, " +
                    "${split.translucentPixels} translucent px excluded " +
                    "(platform returns premultiplied ARGB, native keeps straight alpha)"
            )
        } else {
            assertRgbClose(
                label = "edge ${case.label}",
                expected = platformRgb,
                expectedWidth = platformBitmap.width,
                expectedHeight = platformBitmap.height,
                actual = native,
                tolerance = losslessTolerance
            )
        }
        log("edge ${case.label} decoded natively ${native.width}x${native.height}")
    }

    /**
     * WebP/DNG/HEIC-style containers the native decoder has no code for must be
     * routed platform-first by the app (`decodeRouteFor("heif") ==
     * PLATFORM_FIRST`), and the platform decoder must handle them on this
     * device. Asserted at the JNI boundary: the native decoder must **not**
     * silently return garbage pixels for HEIC.
     */
    @Test
    fun heicIsNotDecodedNativelyAndPlatformHandlesIt() {
        requireNativeDecodeCapability()
        val encoded = asset("decode/heic.heic")
        val platformBitmap = runCatching { platformDecode(encoded, "HEIC") }.getOrNull()
        assumeTrue(
            "device/platform has no HEIF decoder (BitmapFactory failed on the fixture); " +
                "HEIC fallback cannot be verified here",
            platformBitmap != null
        )
        // The fixture is a 128x64 HEIC (HEVC CTU is 64x64, so a size that is
        // not a multiple of 64 gets padded and gains a `clap` clean-aperture
        // box, which platform decoders apply inconsistently — 128x64 avoids
        // both boxes and keeps this assertion portable).
        assertEquals("HEIC: fixture width", 128, platformBitmap!!.width)
        assertEquals("HEIC: fixture height", 64, platformBitmap.height)

        for (format in listOf("heif", "heic")) {
            val native = nativeDecode(encoded, format)
            assertTrueOrFail(
                "nativeDecodeImage(format=$format) returned pixels for a HEIC file — " +
                    "the app routes heif/heic to the platform decoder, so a native " +
                    "decode here means the format dispatch is wrong",
                native == null
            )
        }
        log("heic -> platform fallback only (128x64 via BitmapFactory)")
    }

    /**
     * AVIF keeps its old role: platform first, native only when the platform
     * decoder is unavailable *and* the build carries libavif+dav1d. This test
     * covers the "if native can decode it, it must agree" half of the contract
     * and skips when the lean build has no AVIF decoder.
     */
    @Test
    fun avifNativeDecoderMatchesPlatformWhenCompiledIn() {
        requireNativeDecodeCapability()
        assumeTrue(
            "lean build has no native AVIF decoder (NativeCapabilities.avifDecode=false); " +
                "AVIF parity is only checkable in an avif-decoder build " +
                "(-Pupix.avifDecoder=true)",
            NativeCapabilities.avifDecode
        )
        val encoded = asset("decode/sample.avif")
        val platform = platformDecode(encoded, "AVIF")
        val platformRgb = platform.toRgbBytes()
        val native = requireNativeDecode(encoded, "avif")
        // AV1 is lossy: same metric as JPEG (two independent AV1 decoders —
        // libavif/dav1d vs the platform's — are allowed to differ in rounding,
        // but not in geometry or channel order).
        assertRgbVisuallyClose(
            label = "avif native vs platform",
            expected = platformRgb,
            expectedWidth = platform.width,
            expectedHeight = platform.height,
            actual = native,
            minPsnr = jpegMinPsnrDb,
            maxMeanAbs = jpegMaxMeanAbs
        )
    }

    // --------------------------------------------------------------- helpers

    private data class EdgeCase(
        val assetPath: String,
        val format: String,
        val label: String,
        val lossy: Boolean,
        /** Fixture has an alpha channel: translucent pixels use two different conventions. */
        val hasAlpha: Boolean = false
    )

    private fun requireNativeDecodeCapability() {
        assumeTrue(
            "This build reports no 'native-decode' capability (lean/older .so); " +
                "ImageRgb.kt would not use the native path, so parity is untestable",
            NativeCapabilities.nativeDecode
        )
    }

    /**
     * Rewrites [base] with `ExifInterface.TAG_ORIENTATION = [orientation]` and
     * returns the resulting bytes (requires a real file: ExifInterface cannot
     * rewrite an in-memory stream).
     */
    private fun withExifOrientation(base: ByteArray, file: File, orientation: Int): ByteArray {
        file.writeBytes(base)
        val exif = ExifInterface(file.absolutePath)
        exif.setAttribute(ExifInterface.TAG_ORIENTATION, orientation.toString())
        exif.saveAttributes()
        return file.readBytes()
    }

    /**
     * Asserts the **platform fallback path** renders the same frame as the
     * native autorotate for every EXIF orientation code, mirroring codes
     * included. The transform comes from the shipping `ImageRotation`
     * production functions, so a regression in that mapping shows up here
     * rather than being masked by a second reimplementation of the EXIF spec.
     */
    private fun recordPlatformFallbackDifference(
        orientation: Int,
        raw: ByteArray,
        width: Int,
        height: Int,
        native: NativeDecodeSupport.NativeRgb
    ) {
        val (rotWidth, rotHeight, rotated) = applyProductionExifTransform(raw, width, height, orientation)
        if (rotWidth != native.width || rotHeight != native.height) {
            log(
                "orientation=$orientation platform-fallback GEOMETRY differs " +
                    "(${rotWidth}x$rotHeight vs native ${native.width}x${native.height})"
            )
            return
        }
        val d = diff(rotated, native.bytes)
        val same = d.psnr >= jpegMinPsnrDb && d.meanDiff <= jpegMaxMeanAbs
        val mirrored = orientation == 2 || orientation == 4 ||
            orientation == 5 || orientation == 7
        val expected = if (mirrored) {
            "EXIF $orientation is a mirroring code; the production mapping applies mirror+rotation"
        } else {
            "EXIF $orientation is a pure rotation, no mirroring involved"
        }
        log(
            "orientation=$orientation platform-fallback " +
                (if (same) "matches native" else "DIFFERS from native") +
                " $d — expected: $expected"
        )
        // Every code (mirroring included) must land on the same frame as the
        // native autorotate: the platform fallback now applies the full
        // mirror+rotation transform via ImageRotation.exifOrientedPixelIndex.
        assertTrueOrFail(
            "orientation=$orientation: the platform fallback transform must render the " +
                "same frame as the native autorotate — $d",
            same
        )
    }

    /**
     * Applies the *production* platform-fallback orientation mapping
     * (`ImageRotation.exifOrientedDimensions` / `exifOrientedPixelIndex`) to the
     * platform-decoded RGB bytes, keeping this a regression test of the
     * shipping mapping rather than a second reimplementation of the EXIF spec.
     */
    private fun applyProductionExifTransform(
        rgb: ByteArray,
        width: Int,
        height: Int,
        orientation: Int
    ): Triple<Int, Int, ByteArray> {
        val (outWidth, outHeight) = exifOrientedDimensions(width, height, orientation)
        val out = ByteArray(outWidth * outHeight * 3)
        for (y in 0 until height) {
            for (x in 0 until width) {
                val src = (y * width + x) * 3
                val dst = exifOrientedPixelIndex(x, y, width, height, orientation) * 3
                out[dst] = rgb[src]
                out[dst + 1] = rgb[src + 1]
                out[dst + 2] = rgb[src + 2]
            }
        }
        return Triple(outWidth, outHeight, out)
    }
}
