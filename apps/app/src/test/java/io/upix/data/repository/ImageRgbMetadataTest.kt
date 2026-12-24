package io.upix.data.repository

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertNull
import org.junit.Test

class ImageRgbMetadataTest {

    @Test
    fun decodedRgbImageDefaultsMetadataToNullAndPreservesProvidedBytes() {
        val pixels = ByteArray(2 * 2 * RGB_CHANNELS) { 42 }
        val withoutMeta = DecodedRgbImage(width = 2, height = 2, rgbBytes = pixels)
        assertNull(withoutMeta.metadataBytes)

        val meta = byteArrayOf(0x55, 0x4D, 0x44, 0x31, 0x00)
        val withMeta = DecodedRgbImage(
            width = 2,
            height = 2,
            rgbBytes = pixels,
            metadataBytes = meta
        )
        assertArrayEquals(meta, withMeta.metadataBytes)
    }

    @Test
    fun extractMetadataFromEncodedBytesForwardsValidPayloadAndDegradesGracefully() {
        val sampleInput = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0xD9.toByte())
        val expected = byteArrayOf(1, 2, 3, 4)

        val extracted = extractMetadataFromEncodedBytes(sampleInput) { expected }
        assertArrayEquals(expected, extracted)

        assertNull(extractMetadataFromEncodedBytes(ByteArray(0)) { expected })
        assertNull(extractMetadataFromEncodedBytes(sampleInput) { ByteArray(0) })
        assertNull(extractMetadataFromEncodedBytes(sampleInput) { null })
        assertNull(
            extractMetadataFromEncodedBytes(sampleInput) {
                throw UnsatisfiedLinkError("no native library in JVM test")
            }
        )
    }
}
