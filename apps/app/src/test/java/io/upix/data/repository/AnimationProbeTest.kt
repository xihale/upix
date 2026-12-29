package io.upix.data.repository

import java.io.ByteArrayInputStream
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AnimationProbeTest {

    private fun animatedGifBytes(): ByteArray = byteArrayOf(
        0x47, 0x49, 0x46, 0x38, 0x39, 0x61, // GIF89a
        0x02, 0x00, 0x02, 0x00,
        0x80.toByte(), 0x00, 0x00,
        0x00, 0x00, 0x00, 0xFF.toByte(), 0xFF.toByte(), 0xFF.toByte(),
        // Frame 1
        0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
        0x02, 0x02, 0x4C, 0x01, 0x00,
        // Frame 2
        0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
        0x02, 0x02, 0x4C, 0x01, 0x00,
        0x3B
    )

    private fun staticGifBytes(): ByteArray = byteArrayOf(
        0x47, 0x49, 0x46, 0x38, 0x39, 0x61,
        0x02, 0x00, 0x02, 0x00,
        0x80.toByte(), 0x00, 0x00,
        0x00, 0x00, 0x00, 0xFF.toByte(), 0xFF.toByte(), 0xFF.toByte(),
        0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
        0x02, 0x02, 0x4C, 0x01, 0x00,
        0x3B
    )

    private fun animatedWebpBytes(): ByteArray {
        val buf = ByteArray(30 + 32)
        // RIFF
        buf[0] = 0x52; buf[1] = 0x49; buf[2] = 0x46; buf[3] = 0x46
        buf[4] = (buf.size - 8).toByte()
        // WEBP
        buf[8] = 0x57; buf[9] = 0x45; buf[10] = 0x42; buf[11] = 0x50
        // VP8X
        buf[12] = 0x56; buf[13] = 0x50; buf[14] = 0x38; buf[15] = 0x58
        buf[16] = 10
        buf[20] = 0x02 // animation flag
        // ANMF 1
        buf[30] = 0x41; buf[31] = 0x4E; buf[32] = 0x4D; buf[33] = 0x46
        buf[34] = 8
        // ANMF 2
        buf[46] = 0x41; buf[47] = 0x4E; buf[48] = 0x4D; buf[49] = 0x46
        buf[50] = 8
        return buf
    }

    @Test
    fun `probeAnimationBytes detects animated and static GIF`() {
        val anim = probeAnimationBytes(animatedGifBytes())
        assertTrue(anim.isAnimated)
        assertEquals("gif", anim.format)
        assertEquals(2, anim.frameCount)

        val stat = probeAnimationBytes(staticGifBytes())
        assertFalse(stat.isAnimated)
        assertEquals("gif", stat.format)
        assertEquals(1, stat.frameCount)
    }

    @Test
    fun `probeAnimationBytes and stream detect animated WebP`() {
        val webp = animatedWebpBytes()
        val fromBytes = probeAnimationBytes(webp)
        assertTrue(fromBytes.isAnimated)
        assertEquals("webp", fromBytes.format)
        assertEquals(2, fromBytes.frameCount)

        val fromStream = probeAnimationStream(ByteArrayInputStream(webp))
        assertTrue(fromStream.isAnimated)
        assertEquals("webp", fromStream.format)
    }

    @Test
    fun `willFlattenAnimation reflects local vs remote PC support`() {
        assertFalse(willFlattenAnimation(isAnimated = false, useRemotePc = false, requested = OutputImageFormat.PNG))
        assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = false, requested = OutputImageFormat.FOLLOW))
        assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = false, requested = OutputImageFormat.WEBP))
        assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = false, requested = OutputImageFormat.GIF))
        assertFalse(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.FOLLOW))
        assertFalse(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.WEBP))
        assertFalse(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.GIF))
        assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.PNG))
        assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.JPG))
        assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.AVIF))
    }
}
