package io.upix

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import io.upix.NativeDecodeSupport.assertTrueOrFail
import io.upix.NativeDecodeSupport.log
import io.upix.nativelib.NCNNEngine
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import java.io.File
import java.security.MessageDigest

/**
 * Validity of `nativeProcessImage` after the single-buffer rework: the JNI
 * bridge now decodes the model output into one reused buffer instead of
 * allocating per call, so the risks to guard are
 *
 *  - a stale/short buffer leaking the previous call's tail or uninitialised
 *    bytes into the encoded output,
 *  - a wrong output geometry (scale factor not applied),
 *  - output that the platform decoder can no longer read.
 *
 * The assertions therefore are: the encoded bytes decode with `BitmapFactory`,
 * the decoded size is `input * scale`, the pixels are not a constant fill, and
 * repeated calls on the same input are byte-identical (a buffer-reuse bug shows
 * up as run-to-run drift or as a corrupt second run).
 *
 * Needs an installed model, like [LocalNativeBenchmarkTest]: without one the
 * test skips with an explicit message (`-e class` still reports it as skipped,
 * not failed).
 *
 * Run:
 *   ./gradlew :app:connectedDebugAndroidTest \
 *     -Pandroid.testInstrumentationRunnerArguments.class=io.upix.NativeProcessImageTest
 *
 * CPU device is the default (`-e device gpu` to try the Vulkan path); the CPU
 * path is what the memory optimisation touches, and it also runs on emulators
 * without a usable GPU.
 */
@RunWith(AndroidJUnit4::class)
class NativeProcessImageTest {

    private var enginePtr: Long = 0L
    private var modelBase: String? = null
    private var deviceType: Int = 0

    @Before
    fun setUp() {
        deviceType = if (arg("device", "cpu").equals("gpu", ignoreCase = true)) 1 else 0
        modelBase = findModelBase()
        assumeTrue(
            "No .param/.bin model found under the app's model directories " +
                "(${modelDirectories().joinToString(", ") { it.absolutePath }}); " +
                "install a model to exercise nativeProcessImage on this device",
            modelBase != null
        )
        val ptr = NCNNEngine.nativeInit(deviceType)
        assertTrue(
            "nativeInit(deviceType=$deviceType) failed: ${NCNNEngine.nativeGetLastError()}",
            ptr != 0L
        )
        enginePtr = ptr
        assertTrue(
            "nativeLoadModel(${modelBase}) failed: ${NCNNEngine.nativeGetLastError()}",
            NCNNEngine.nativeLoadModel(ptr, modelBase!!)
        )
        log("process-image engine init device=$deviceType model=$modelBase scale=${NCNNEngine.nativeGetScaleFactor(ptr)}")
    }

    @After
    fun tearDown() {
        if (enginePtr != 0L) {
            NCNNEngine.nativeRelease(enginePtr)
            enginePtr = 0L
        }
    }

    @Test
    fun pngOutputIsValidAndStableAcrossCalls() {
        assertOutputValidAndStable("png", 100)
    }

    @Test
    fun jpegOutputIsValidAndStableAcrossCalls() {
        assertOutputValidAndStable("jpg", 90)
    }

    /** Single-buffer reuse must not change the result run to run. */
    private fun assertOutputValidAndStable(format: String, quality: Int) {
        val width = arg("size", "128").toIntOrNull() ?: 128
        val height = width
        val input = syntheticRgb(width, height)
        val scale = NCNNEngine.nativeGetScaleFactor(enginePtr)
        assertTrue("scale factor must be >= 1, got $scale", scale >= 1)

        var first: ByteArray? = null
        var firstMd5: String? = null
        for (iteration in 0 until 3) {
            val output = NCNNEngine.processImage(
                enginePtr, input, width, height, 3, format, quality
            )
            assertNotNull(
                "nativeProcessImage($format q$quality, ${width}x$height) returned null on " +
                    "iteration $iteration: ${NCNNEngine.nativeGetLastError()}",
                output
            )
            val bytes = output!!
            assertTrueOrFail(
                "nativeProcessImage($format) iteration $iteration produced ${bytes.size} bytes; " +
                    "an encoded ${width * scale}x${height * scale} image cannot be empty",
                bytes.size > 32
            )

            val decoded = BitmapFactory.decodeByteArray(bytes, 0, bytes.size)
            assertNotNull(
                "nativeProcessImage($format) iteration $iteration returned bytes that " +
                    "BitmapFactory cannot decode (${bytes.size} bytes) — the single-buffer " +
                    "encode path produced an invalid stream",
                decoded
            )
            assertEquals(
                "nativeProcessImage($format): output width must be input * scale " +
                    "($width * $scale)",
                width * scale,
                decoded!!.width
            )
            assertEquals(
                "nativeProcessImage($format): output height must be input * scale " +
                    "($height * $scale)",
                height * scale,
                decoded.height
            )
            assertImageHasVariance(decoded, "iteration $iteration")
            decoded.recycle()

            val md5 = md5(bytes)
            log("process-image $format iter=$iteration bytes=${bytes.size} md5=$md5")
            if (first == null) {
                first = bytes
                firstMd5 = md5
            } else {
                assertEquals(
                    "nativeProcessImage($format) is not deterministic: iteration 0 md5=" +
                        "$firstMd5, iteration $iteration md5=$md5 — a reused output buffer " +
                        "(single-buffer rework) must still produce identical bytes",
                    firstMd5,
                    md5
                )
                assertEquals(
                    "nativeProcessImage($format) output length changed between iterations",
                    first.size,
                    bytes.size
                )
            }
        }
    }

    /** A constant-colour output means the buffer was never written. */
    private fun assertImageHasVariance(bitmap: Bitmap, label: String) {
        val stepX = (bitmap.width / 16).coerceAtLeast(1)
        val stepY = (bitmap.height / 16).coerceAtLeast(1)
        val seen = HashSet<Int>()
        var y = 0
        while (y < bitmap.height) {
            var x = 0
            while (x < bitmap.width) {
                seen.add(bitmap.getPixel(x, y))
                x += stepX
            }
            y += stepY
        }
        assertTrueOrFail(
            "nativeProcessImage($label): sampled ${seen.size} distinct colours over " +
                "${bitmap.width}x${bitmap.height} — an all-one-colour output means the " +
                "output buffer was returned unwritten (single-buffer reuse bug)",
            seen.size > 8
        )
    }

    /** Mirrors LocalNativeBenchmarkTest's generator so runs stay comparable. */
    private fun syntheticRgb(size: Int, height: Int): ByteArray {
        val rgb = ByteArray(size * height * 3)
        var i = 0
        for (y in 0 until height) {
            for (x in 0 until size) {
                rgb[i++] = ((x * 255 / size) xor (y * 3 and 0xFF)).toByte()
                rgb[i++] = ((y * 255 / height) xor (x and 0xFF)).toByte()
                rgb[i++] = (((x + y) * 255 / (size + height)) and 0xFF).toByte()
            }
        }
        return rgb
    }

    private fun md5(bytes: ByteArray): String =
        MessageDigest.getInstance("MD5").digest(bytes).joinToString("") { "%02x".format(it) }

    private fun arg(key: String, default: String): String =
        InstrumentationRegistry.getArguments().getString(key, default).trim()

    private fun modelDirectories(): List<File> {
        val context = InstrumentationRegistry.getInstrumentation().targetContext
        val dirs = ArrayList<File>()
        context.getExternalFilesDir(android.os.Environment.DIRECTORY_DOCUMENTS)
            ?.let { dirs.add(File(it, "models")) }
        dirs.add(File(context.filesDir, "models"))
        return dirs
    }

    private fun findModelBase(): String? {
        for (dir in modelDirectories()) {
            val params = dir.walkTopDown()
                .filter { it.isFile && it.name.endsWith(".param") }
                .toList()
            if (params.isNotEmpty()) return params.first().absolutePath.removeSuffix(".param")
        }
        return null
    }
}
