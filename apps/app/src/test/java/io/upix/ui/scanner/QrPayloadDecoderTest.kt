package io.upix.ui.scanner

import com.google.zxing.BarcodeFormat
import com.google.zxing.BinaryBitmap
import com.google.zxing.DecodeHintType
import com.google.zxing.NotFoundException
import com.google.zxing.Reader
import com.google.zxing.Result
import com.google.zxing.qrcode.QRCodeWriter
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.nio.ByteBuffer

class QrPayloadDecoderTest {
    @Test
    fun decodeYPlane_readsEncodedQr() {
        val payload = """{"v":2,"ip":"192.168.1.100","port":9527}"""
        val (pixels, size) = encodeQrLuma(payload)

        assertEquals(payload, QrPayloadDecoder.decodeYPlane(pixels, size, size, 0))
    }

    @Test
    fun decodeYPlane_readsRotatedQr() {
        val payload = "upix://join?host=10.0.0.11&port=12000"
        val (pixels, size) = encodeQrLuma(payload)
        val (rotated, width, height) = QrPayloadDecoder.rotateY(pixels, size, size, 90)

        assertEquals(payload, QrPayloadDecoder.decodeYPlane(rotated, width, height, 270))
    }

    @Test
    fun decodeYPlane_returnsNullForEmptyLuma() {
        val blank = ByteArray(64 * 64) { 0xFF.toByte() }
        assertNull(QrPayloadDecoder.decodeYPlane(blank, 64, 64, 0))
    }

    @Test
    fun compactYPlane_stripsRowStride() {
        val width = 3
        val height = 2
        val rowStride = 5
        val packed = byteArrayOf(1, 2, 3, 4, 5, 6)
        val strided = ByteArray(rowStride * height)
        packed.copyInto(strided, 0, 0, width)
        packed.copyInto(strided, rowStride, width, packed.size)

        val out = QrPayloadDecoder.compactYPlane(
            buffer = ByteBuffer.wrap(strided),
            width = width,
            height = height,
            rowStride = rowStride,
            pixelStride = 1
        )

        assertArrayEquals(packed, out)
    }

    @Test
    fun rotateY_swapsDimensionsFor90() {
        val src = byteArrayOf(1, 2, 3, 4, 5, 6)
        val (dst, width, height) = QrPayloadDecoder.rotateY(src, 3, 2, 90)

        assertEquals(2, width)
        assertEquals(3, height)
        // 1 2 3      4 1
        // 4 5 6  ->  5 2
        //            6 3
        assertArrayEquals(byteArrayOf(4, 1, 5, 2, 6, 3), dst)
    }

    @Test
    fun session_decodesConsecutiveFramesAcrossRotations() {
        val session = QrPayloadDecoder.Session()
        val payload0 = "upix://join?host=10.0.0.1&port=9000"
        val payload90 = "upix://join?host=10.0.0.2&port=9001"
        val payload180 = "upix://join?host=10.0.0.3&port=9002"
        val payload270 = "upix://join?host=10.0.0.4&port=9003"

        val (qr0, size0) = encodeQrLuma(payload0)
        val (qr90Src, size90) = encodeQrLuma(payload90)
        val (qr90Rotated, w90, h90) = QrPayloadDecoder.rotateY(qr90Src, size90, size90, 270)
        val (qr180Src, size180) = encodeQrLuma(payload180)
        val (qr180Rotated, w180, h180) = QrPayloadDecoder.rotateY(qr180Src, size180, size180, 180)
        val (qr270Src, size270) = encodeQrLuma(payload270)
        val (qr270Rotated, w270, h270) = QrPayloadDecoder.rotateY(qr270Src, size270, size270, 90)

        assertEquals(
            payload0,
            session.decode(ByteBuffer.wrap(qr0), size0, size0, size0, 1, 0)
        )
        assertEquals(
            payload90,
            session.decode(ByteBuffer.wrap(qr90Rotated), w90, h90, w90, 1, 90)
        )
        assertEquals(
            payload180,
            session.decode(ByteBuffer.wrap(qr180Rotated), w180, h180, w180, 1, 180)
        )
        assertEquals(
            payload270,
            session.decode(ByteBuffer.wrap(qr270Rotated), w270, h270, w270, 1, 270)
        )
    }

    @Test
    fun session_stripsRowStrideAndInterleavesBlankAndResizedFrames() {
        val session = QrPayloadDecoder.Session()
        val payloadSmall = """{"v":2,"ip":"192.168.1.10","port":9527}"""
        val (smallPixels, smallSize) = encodeQrLuma(payloadSmall, size = 192)
        val rowStride = smallSize + 24
        val strided = ByteArray(rowStride * smallSize) { 0x7F }
        for (row in 0 until smallSize) {
            smallPixels.copyInto(
                destination = strided,
                destinationOffset = row * rowStride,
                startIndex = row * smallSize,
                endIndex = (row + 1) * smallSize
            )
        }

        // Valid strided frame
        assertEquals(
            payloadSmall,
            session.decode(ByteBuffer.wrap(strided), smallSize, smallSize, rowStride, 1, 0)
        )

        // Blank frame interleaved with valid frames (different dimensions too)
        val blank = ByteArray(128 * 96) { 0xFF.toByte() }
        assertNull(session.decode(ByteBuffer.wrap(blank), 128, 96, 128, 1, 0))

        // Invalid dimensions return null safely
        assertNull(session.decode(ByteBuffer.wrap(blank), 0, 96, 0, 1, 0))
        assertNull(session.decode(ByteBuffer.wrap(blank), 128, -1, 128, 1, 0))

        // Larger frame after smaller & blank frames
        val payloadLarge = "upix://join?host=172.16.0.5&port=18080"
        val (largePixels, largeSize) = encodeQrLuma(payloadLarge, size = 256)
        assertEquals(
            payloadLarge,
            session.decode(ByteBuffer.wrap(largePixels), largeSize, largeSize, largeSize, 1, 0)
        )
    }

    @Test
    fun session_doesNotTransposeBufferOnRotatedFrames() {
        val observedDimensions = mutableListOf<Pair<Int, Int>>()
        val spyReader = object : Reader {
            override fun decode(image: BinaryBitmap): Result = decode(image, null)

            override fun decode(image: BinaryBitmap, hints: MutableMap<DecodeHintType, *>?): Result {
                observedDimensions.add(image.width to image.height)
                throw NotFoundException.getNotFoundInstance()
            }

            override fun reset() = Unit
        }

        val session = QrPayloadDecoder.Session(reader = spyReader)
        val width = 32
        val height = 16
        val luma = ByteArray(width * height) { 0xFF.toByte() }

        for (rotation in listOf(0, 90, 180, 270)) {
            assertNull(
                session.decode(ByteBuffer.wrap(luma), width, height, width, 1, rotation)
            )
        }

        assertEquals(
            listOf(32 to 16, 32 to 16, 32 to 16, 32 to 16),
            observedDimensions
        )
    }

    @Test
    fun session_usesFastPathHintsAndPeriodicTryHarderFallback() {
        val observedTryHarder = mutableListOf<Boolean>()
        var nextResult: String? = null
        val spyReader = object : Reader {
            override fun decode(image: BinaryBitmap): Result = decode(image, null)

            override fun decode(image: BinaryBitmap, hints: MutableMap<DecodeHintType, *>?): Result {
                observedTryHarder.add(hints?.get(DecodeHintType.TRY_HARDER) == true)
                val payload = nextResult ?: throw NotFoundException.getNotFoundInstance()
                nextResult = null
                return Result(payload, null, null, BarcodeFormat.QR_CODE)
            }

            override fun reset() = Unit
        }

        val interval = QrPayloadDecoder.TRY_HARDER_INTERVAL
        val session = QrPayloadDecoder.Session(reader = spyReader, tryHarderInterval = interval)
        val blank = ByteArray(16 * 16) { 0xFF.toByte() }

        // Run 2 full cycles of missed frames: TRY_HARDER only on interval multiples.
        repeat(interval * 2) {
            assertNull(session.decode(ByteBuffer.wrap(blank), 16, 16, 16, 1, 90))
        }
        for (index in 0 until interval * 2) {
            val expectedTryHarder = (index + 1) % interval == 0
            assertEquals(
                "Frame ${index + 1} TRY_HARDER mismatch",
                expectedTryHarder,
                observedTryHarder[index]
            )
        }

        // A successful decode resets the miss counter back to fast-path hints.
        observedTryHarder.clear()
        nextResult = "upix://join?host=10.0.0.9&port=9527"
        assertEquals(
            "upix://join?host=10.0.0.9&port=9527",
            session.decode(ByteBuffer.wrap(blank), 16, 16, 16, 1, 0)
        )
        assertFalse(observedTryHarder.single())

        // After success, the next (interval - 1) misses use fast-path, then fallback enables TRY_HARDER.
        observedTryHarder.clear()
        repeat(interval) {
            assertNull(session.decode(ByteBuffer.wrap(blank), 16, 16, 16, 1, 0))
        }
        assertTrue(observedTryHarder.dropLast(1).none { it })
        assertTrue(observedTryHarder.last())
    }

    @Test
    fun hints_fastPathDisablesTryHarderAndFallbackEnablesIt() {
        assertFalse(QrPayloadDecoder.fastHints.containsKey(DecodeHintType.TRY_HARDER))
        assertEquals(true, QrPayloadDecoder.tryHarderHints[DecodeHintType.TRY_HARDER])
    }

    private fun encodeQrLuma(payload: String, size: Int = 192): Pair<ByteArray, Int> {
        val matrix = QRCodeWriter().encode(payload, BarcodeFormat.QR_CODE, size, size)
        val pixels = ByteArray(size * size)
        for (y in 0 until size) {
            for (x in 0 until size) {
                pixels[y * size + x] = if (matrix[x, y]) 0 else 0xFF.toByte()
            }
        }
        return pixels to size
    }
}
