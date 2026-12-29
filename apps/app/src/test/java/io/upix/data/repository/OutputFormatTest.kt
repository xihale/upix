package io.upix.data.repository

import org.junit.Assert.assertEquals
import org.junit.Test

class OutputFormatTest {
    @Test
    fun outputFormatForExtensionRecognizesAvifAndGif() {
        assertEquals("avif", outputFormatForExtension("avif"))
        assertEquals("avif", outputFormatForExtension(".AVIF"))
        assertEquals("gif", outputFormatForExtension("gif"))
        assertEquals("gif", outputFormatForExtension(".GIF"))
        assertEquals("png", outputFormatForExtension("bmp"))
    }

    @Test
    fun normalizedOutputExtensionRecognizesGifAndAvif() {
        assertEquals("gif", normalizedOutputExtension("loop.gif"))
        assertEquals("gif", normalizedOutputExtension("LOOP.GIF"))
        assertEquals("avif", normalizedOutputExtension("photo.avif"))
        assertEquals("png", normalizedOutputExtension("unknown.bmp"))
    }

    @Test
    fun followAvifFallsBackToPngWhenLocal() {
        assertEquals(
            "png",
            resolveOutputExtension(
                displayName = "photo.avif",
                requested = OutputImageFormat.FOLLOW,
                overwriteOriginal = false,
                writeAvif = false
            )
        )
    }

    @Test
    fun followAvifKeepsAvifWhenRemote() {
        assertEquals(
            "avif",
            resolveOutputExtension(
                displayName = "photo.avif",
                requested = OutputImageFormat.FOLLOW,
                overwriteOriginal = false,
                writeAvif = true
            )
        )
    }

    @Test
    fun forcedAvifKeepsExtensionEvenLocally() {
        assertEquals(
            "avif",
            resolveOutputExtension(
                displayName = "photo.png",
                requested = OutputImageFormat.AVIF,
                overwriteOriginal = false,
                writeAvif = false
            )
        )
    }

    @Test
    fun overwriteKeepsOriginalAvifExtension() {
        assertEquals(
            "avif",
            resolveOutputExtension(
                displayName = "photo.avif",
                requested = OutputImageFormat.PNG,
                overwriteOriginal = true,
                writeAvif = false
            )
        )
    }

    @Test
    fun followGifFallsBackToPngWhenLocal() {
        assertEquals(
            "png",
            resolveOutputExtension(
                displayName = "loop.gif",
                requested = OutputImageFormat.FOLLOW,
                overwriteOriginal = false,
                writeAvif = false,
                writeGif = false
            )
        )
    }

    @Test
    fun followGifKeepsGifWhenRemote() {
        assertEquals(
            "gif",
            resolveOutputExtension(
                displayName = "loop.gif",
                requested = OutputImageFormat.FOLLOW,
                overwriteOriginal = false,
                writeAvif = false,
                writeGif = true
            )
        )
    }

    @Test
    fun forcedGifKeepsExtensionEvenLocally() {
        assertEquals(
            "gif",
            resolveOutputExtension(
                displayName = "photo.webp",
                requested = OutputImageFormat.GIF,
                overwriteOriginal = false,
                writeAvif = false,
                writeGif = false
            )
        )
    }

    @Test
    fun overwriteKeepsOriginalGifExtension() {
        assertEquals(
            "gif",
            resolveOutputExtension(
                displayName = "loop.gif",
                requested = OutputImageFormat.PNG,
                overwriteOriginal = true,
                writeAvif = false,
                writeGif = false
            )
        )
    }
}
