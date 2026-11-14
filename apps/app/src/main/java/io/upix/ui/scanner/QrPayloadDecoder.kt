package io.upix.ui.scanner

import com.google.zxing.BarcodeFormat
import com.google.zxing.BinaryBitmap
import com.google.zxing.DecodeHintType
import com.google.zxing.PlanarYUVLuminanceSource
import com.google.zxing.ReaderException
import com.google.zxing.common.HybridBinarizer
import com.google.zxing.qrcode.QRCodeReader
import java.nio.ByteBuffer

internal object QrPayloadDecoder {
    private val hints: Map<DecodeHintType, Any> = mapOf(
        DecodeHintType.POSSIBLE_FORMATS to listOf(BarcodeFormat.QR_CODE),
        DecodeHintType.TRY_HARDER to true,
        DecodeHintType.CHARACTER_SET to "UTF-8"
    )

    /** Single-threaded analyzer session that reuses [QRCodeReader] and plane scratch buffers across frames. */
    internal class Session {
        private val reader = QRCodeReader()
        private var compactBuf = ByteArray(0)
        private var rotateBuf = ByteArray(0)

        fun decode(
            buffer: ByteBuffer,
            width: Int,
            height: Int,
            rowStride: Int,
            pixelStride: Int,
            rotationDegrees: Int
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

            val rotation = ((rotationDegrees % 360) + 360) % 360
            val data: ByteArray
            val w: Int
            val h: Int
            if (rotation == 90 || rotation == 180 || rotation == 270) {
                if (rotateBuf.size != packed) {
                    rotateBuf = ByteArray(packed)
                }
                val dims = rotateInto(compactBuf, width, height, rotation, rotateBuf)
                data = rotateBuf
                w = dims.first
                h = dims.second
            } else {
                data = compactBuf
                w = width
                h = height
            }

            val source = PlanarYUVLuminanceSource(data, w, h, 0, 0, w, h, false)
            val bitmap = BinaryBitmap(HybridBinarizer(source))
            return try {
                reader.decode(bitmap, hints).text?.trim()?.takeIf { it.isNotEmpty() }
            } catch (_: ReaderException) {
                null
            } finally {
                reader.reset()
            }
        }
    }

    fun decodeYPlane(
        yPlane: ByteArray,
        width: Int,
        height: Int,
        rotationDegrees: Int
    ): String? {
        val (data, w, h) = rotateY(yPlane, width, height, rotationDegrees)
        val source = PlanarYUVLuminanceSource(data, w, h, 0, 0, w, h, false)
        val bitmap = BinaryBitmap(HybridBinarizer(source))
        val reader = QRCodeReader()
        return try {
            reader.decode(bitmap, hints).text?.trim()?.takeIf { it.isNotEmpty() }
        } catch (_: ReaderException) {
            null
        } finally {
            reader.reset()
        }
    }

    fun compactYPlane(
        buffer: ByteBuffer,
        width: Int,
        height: Int,
        rowStride: Int,
        pixelStride: Int
    ): ByteArray {
        val out = ByteArray(width * height)
        compactInto(
            buffer = buffer,
            width = width,
            height = height,
            rowStride = rowStride,
            pixelStride = pixelStride,
            out = out
        )
        return out
    }

    internal fun rotateY(
        src: ByteArray,
        width: Int,
        height: Int,
        rotationDegrees: Int
    ): Triple<ByteArray, Int, Int> {
        val rotation = ((rotationDegrees % 360) + 360) % 360
        return when (rotation) {
            90, 180, 270 -> {
                val dst = ByteArray(width * height)
                val (outW, outH) = rotateInto(src, width, height, rotation, dst)
                Triple(dst, outW, outH)
            }
            else -> Triple(src, width, height)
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

    private fun rotateInto(
        src: ByteArray,
        width: Int,
        height: Int,
        rotation: Int,
        dst: ByteArray
    ): Pair<Int, Int> {
        return when (rotation) {
            90 -> {
                for (y in 0 until height) {
                    for (x in 0 until width) {
                        dst[x * height + (height - 1 - y)] = src[y * width + x]
                    }
                }
                height to width
            }
            180 -> {
                val last = width * height - 1
                for (i in 0 until width * height) {
                    dst[last - i] = src[i]
                }
                width to height
            }
            270 -> {
                for (y in 0 until height) {
                    for (x in 0 until width) {
                        dst[(width - 1 - x) * height + y] = src[y * width + x]
                    }
                }
                height to width
            }
            else -> width to height
        }
    }
}
