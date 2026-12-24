package io.upix.ui.scanner

import com.google.zxing.BarcodeFormat
import com.google.zxing.BinaryBitmap
import com.google.zxing.DecodeHintType
import com.google.zxing.PlanarYUVLuminanceSource
import com.google.zxing.Reader
import com.google.zxing.ReaderException
import com.google.zxing.common.HybridBinarizer
import com.google.zxing.qrcode.QRCodeReader
import java.nio.ByteBuffer

internal object QrPayloadDecoder {
    internal const val TRY_HARDER_INTERVAL = 5

    internal val fastHints: Map<DecodeHintType, Any> = mapOf(
        DecodeHintType.POSSIBLE_FORMATS to listOf(BarcodeFormat.QR_CODE),
        DecodeHintType.CHARACTER_SET to "UTF-8"
    )

    internal val tryHarderHints: Map<DecodeHintType, Any> = mapOf(
        DecodeHintType.POSSIBLE_FORMATS to listOf(BarcodeFormat.QR_CODE),
        DecodeHintType.TRY_HARDER to true,
        DecodeHintType.CHARACTER_SET to "UTF-8"
    )

    /**
     * Single-threaded analyzer session that reuses [Reader] and compact plane scratch buffer
     * across frames. Passes unrotated luminance directly to ZXing (QR finder patterns are
     * orientation-independent) and enables [DecodeHintType.TRY_HARDER] only on periodic
     * fallback frames after consecutive misses.
     */
    internal class Session(
        private val reader: Reader = QRCodeReader(),
        private val tryHarderInterval: Int = TRY_HARDER_INTERVAL
    ) {
        private var compactBuf = ByteArray(0)
        private var consecutiveMisses = 0

        fun decode(
            buffer: ByteBuffer,
            width: Int,
            height: Int,
            rowStride: Int,
            pixelStride: Int
        ): String? {
            if (width <= 0 || height <= 0) {
                return null
            }
            val packed = width * height
            if (compactBuf.size != packed) {
                compactBuf = ByteArray(packed)
            }
            compactInto(
                buffer = buffer,
                width = width,
                height = height,
                rowStride = rowStride,
                pixelStride = pixelStride,
                out = compactBuf
            )

            val useTryHarder = tryHarderInterval > 0 &&
                (consecutiveMisses + 1) % tryHarderInterval == 0
            val decodeHints = if (useTryHarder) tryHarderHints else fastHints

            val source = PlanarYUVLuminanceSource(compactBuf, width, height, 0, 0, width, height, false)
            val bitmap = BinaryBitmap(HybridBinarizer(source))
            val decoded = try {
                reader.decode(bitmap, decodeHints).text?.trim()?.takeIf { it.isNotEmpty() }
            } catch (_: ReaderException) {
                null
            } finally {
                reader.reset()
            }
            if (decoded != null) {
                consecutiveMisses = 0
            } else {
                consecutiveMisses++
            }
            return decoded
        }
    }

    private fun compactInto(
        buffer: ByteBuffer,
        width: Int,
        height: Int,
        rowStride: Int,
        pixelStride: Int,
        out: ByteArray
    ) {
        val src = buffer.duplicate()
        val packed = width * height
        if (pixelStride == 1 && rowStride == width && src.remaining() >= packed) {
            src.get(out)
            return
        }
        var offset = 0
        for (row in 0 until height) {
            val rowStart = row * rowStride
            if (pixelStride == 1) {
                src.position(rowStart)
                src.get(out, offset, width)
                offset += width
            } else {
                for (col in 0 until width) {
                    out[offset++] = src.get(rowStart + col * pixelStride)
                }
            }
        }
    }
}
