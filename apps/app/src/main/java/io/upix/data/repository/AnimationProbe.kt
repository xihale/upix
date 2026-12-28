package io.upix.data.repository

import java.io.ByteArrayOutputStream
import java.io.InputStream

internal data class AnimationProbeResult(
    val isAnimated: Boolean,
    val format: String? = null,
    val frameCount: Int = 1
)

internal fun probeAnimationStream(
    stream: InputStream,
    maxBytes: Int = 2 * 1024 * 1024
): AnimationProbeResult {
    val head = ByteArray(32)
    var headRead = 0
    while (headRead < head.size) {
        val n = stream.read(head, headRead, head.size - headRead)
        if (n <= 0) break
        headRead += n
    }
    if (headRead < 13) return AnimationProbeResult(false)

    val isWebp = headRead >= 30 &&
        head[0] == 0x52.toByte() && head[1] == 0x49.toByte() &&
        head[2] == 0x46.toByte() && head[3] == 0x46.toByte() &&
        head[8] == 0x57.toByte() && head[9] == 0x45.toByte() &&
        head[10] == 0x42.toByte() && head[11] == 0x50.toByte()
    val isGif = head[0] == 0x47.toByte() && head[1] == 0x49.toByte() &&
        head[2] == 0x46.toByte() && head[3] == 0x38.toByte() &&
        (head[4] == 0x37.toByte() || head[4] == 0x39.toByte()) &&
        head[5] == 0x61.toByte()

    if (!isWebp && !isGif) {
        return AnimationProbeResult(false)
    }

    // Fast path for WebP: VP8X animation flag is in the first 30 bytes.
    if (isWebp) {
        val isVp8x = head[12] == 0x56.toByte() && head[13] == 0x50.toByte() &&
            head[14] == 0x38.toByte() && head[15] == 0x58.toByte()
        if (!isVp8x || (head[20].toInt() and 0x02) == 0) {
            return AnimationProbeResult(false, format = "webp", frameCount = 1)
        }
        return AnimationProbeResult(true, format = "webp", frameCount = 2)
    }

    // GIF: read remaining bytes (up to maxBytes) to count image descriptors (0x2C).
    val out = ByteArrayOutputStream(minOf(maxBytes, 65536))
    out.write(head, 0, headRead)
    val buf = ByteArray(8192)
    var total = headRead
    while (total < maxBytes) {
        val toRead = minOf(buf.size, maxBytes - total)
        val n = stream.read(buf, 0, toRead)
        if (n <= 0) break
        out.write(buf, 0, n)
        total += n
    }
    return probeAnimationBytes(out.toByteArray())
}

internal fun probeAnimationBytes(bytes: ByteArray): AnimationProbeResult {
    val len = bytes.size
    if (len < 13) return AnimationProbeResult(false)

    // WebP: RIFF....WEBPVP8X with animation flag (bit 1 of byte 20)
    if (
        len >= 30 &&
        bytes[0] == 0x52.toByte() && bytes[1] == 0x49.toByte() &&
        bytes[2] == 0x46.toByte() && bytes[3] == 0x46.toByte() &&
        bytes[8] == 0x57.toByte() && bytes[9] == 0x45.toByte() &&
        bytes[10] == 0x42.toByte() && bytes[11] == 0x50.toByte()
    ) {
        val isVp8x = bytes[12] == 0x56.toByte() && bytes[13] == 0x50.toByte() &&
            bytes[14] == 0x38.toByte() && bytes[15] == 0x58.toByte()
        if (!isVp8x || (bytes[20].toInt() and 0x02) == 0) {
            return AnimationProbeResult(false, format = "webp", frameCount = 1)
        }
        var anmfCount = 0
        var off = 12
        while (off + 8 <= len) {
            val isAnmf = bytes[off] == 0x41.toByte() && bytes[off + 1] == 0x4E.toByte() &&
                bytes[off + 2] == 0x4D.toByte() && bytes[off + 3] == 0x46.toByte()
            val chunkSize = (bytes[off + 4].toInt() and 0xFF) or
                ((bytes[off + 5].toInt() and 0xFF) shl 8) or
                ((bytes[off + 6].toInt() and 0xFF) shl 16) or
                ((bytes[off + 7].toInt() and 0xFF) shl 24)
            if (isAnmf) anmfCount += 1
            if (chunkSize < 0) break
            val step = 8L + chunkSize.toLong() + (chunkSize and 1).toLong()
            if (step <= 8L || off + step > len.toLong()) break
            off += step.toInt()
        }
        return AnimationProbeResult(
            isAnimated = true,
            format = "webp",
            frameCount = maxOf(2, anmfCount)
        )
    }

    // GIF87a / GIF89a
    if (
        bytes[0] == 0x47.toByte() && bytes[1] == 0x49.toByte() &&
        bytes[2] == 0x46.toByte() && bytes[3] == 0x38.toByte() &&
        (bytes[4] == 0x37.toByte() || bytes[4] == 0x39.toByte()) &&
        bytes[5] == 0x61.toByte()
    ) {
        var pos = 13
        val gctFlag = bytes[10].toInt() and 0x80
        if (gctFlag != 0) {
            pos += 3 * (1 shl ((bytes[10].toInt() and 0x07) + 1))
        }
        var frames = 0
        fun skipSubBlocks() {
            while (pos < len) {
                val sz = bytes[pos].toInt() and 0xFF
                pos += 1
                if (sz == 0) break
                pos += sz
            }
        }
        while (pos < len) {
            val b = bytes[pos].toInt() and 0xFF
            pos += 1
            if (b == 0x3B) break
            if (b == 0x21) {
                if (pos >= len) break
                pos += 1 // extension label
                skipSubBlocks()
            } else if (b == 0x2C) {
                frames += 1
                if (pos + 9 > len) break
                val packed = bytes[pos + 8].toInt() and 0xFF
                pos += 9
                if ((packed and 0x80) != 0) {
                    pos += 3 * (1 shl ((packed and 0x07) + 1))
                }
                if (pos >= len) break
                pos += 1 // LZW min code size
                skipSubBlocks()
            } else {
                break
            }
        }
        return AnimationProbeResult(
            isAnimated = frames > 1,
            format = "gif",
            frameCount = maxOf(1, frames)
        )
    }

    return AnimationProbeResult(false)
}
