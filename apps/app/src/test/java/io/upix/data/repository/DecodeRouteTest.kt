package io.upix.data.repository

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/**
 * 解码路由契约：哪些输入走 native 解码、哪些回退到平台 BitmapFactory。
 *  - jpg/jpeg/png/webp：能力位打开时 native 优先（失败仍回退平台）
 *  - avif：保持既有行为——平台先解，失败才走 native AVIF 解码
 *  - heif/heic/gif/未知格式：始终平台路径
 */
class DecodeRouteTest {

    @Test
    fun `native capable builds decode common formats natively`() {
        for (format in listOf("jpg", "jpeg", "png", "webp")) {
            assertEquals(
                "format=$format",
                DecodeRoute.NATIVE_FIRST,
                decodeRouteFor(format, nativeDecodeAvailable = true)
            )
        }
    }

    @Test
    fun `without the capability the platform decoder is used`() {
        for (format in listOf("jpg", "jpeg", "png", "webp")) {
            assertEquals(
                "format=$format",
                DecodeRoute.PLATFORM_FIRST,
                decodeRouteFor(format, nativeDecodeAvailable = false)
            )
        }
    }

    @Test
    fun `avif keeps the platform first path`() {
        assertEquals(
            DecodeRoute.PLATFORM_FIRST,
            decodeRouteFor("avif", nativeDecodeAvailable = true)
        )
        assertEquals(
            DecodeRoute.PLATFORM_FIRST,
            decodeRouteFor("avif", nativeDecodeAvailable = false)
        )
    }

    @Test
    fun `unknown and unsupported formats stay on the platform path`() {
        for (format in listOf(null, "", "heif", "heic", "gif", "tiff", "bmp")) {
            assertEquals(
                "format=$format",
                DecodeRoute.PLATFORM_FIRST,
                decodeRouteFor(format, nativeDecodeAvailable = true)
            )
        }
    }

    @Test
    fun `format is read from the display name first`() {
        assertEquals("jpg", encodedFormatFor("Photo.JPG", "image/png"))
        assertEquals("jpg", encodedFormatFor("photo.jpeg", null))
        assertEquals("png", encodedFormatFor("scan.PNG", "image/jpeg"))
        assertEquals("webp", encodedFormatFor("a.b.webp", null))
        assertEquals("avif", encodedFormatFor("photo.AVIF", null))
        assertEquals("heif", encodedFormatFor("photo.HEIC", null))
        assertEquals("gif", encodedFormatFor("anim.gif", null))
    }

    @Test
    fun `format falls back to the content provider mime type`() {
        assertEquals("jpg", encodedFormatFor(null, "image/jpeg"))
        assertEquals("jpg", encodedFormatFor("no_extension", "image/jpeg"))
        assertEquals("png", encodedFormatFor("no_extension", "image/png"))
        assertEquals("webp", encodedFormatFor("no_extension", "image/webp"))
        assertEquals("avif", encodedFormatFor("no_extension", "image/avif"))
        assertEquals("heif", encodedFormatFor("no_extension", "image/heic"))
        assertEquals("heif", encodedFormatFor("no_extension", "image/heif"))
        assertEquals("gif", encodedFormatFor("no_extension", "image/gif"))
        assertNull(encodedFormatFor("no_extension", "application/pdf"))
        assertNull(encodedFormatFor(null, null))
        assertNull(encodedFormatFor("", ""))
    }

    @Test
    fun `exif orientation is parsed natively only for jpeg`() {
        var reads = 0
        fun code(value: Int): () -> Int = {
            reads++
            value
        }

        // JPEG: native 侧用 share/utils/exif 解析并烘焙，Kotlin 不再重复解析。
        assertEquals(1, nativeDecodeOrientationCode("jpg", code(6)))
        assertEquals(1, nativeDecodeOrientationCode("jpg", code(8)))
        assertEquals(1, nativeDecodeOrientationCode("JPEG", code(8)))
        assertEquals("jpeg 不应触发 Kotlin 侧 EXIF 解析", 0, reads)

        // PNG/WebP: share 的 EXIF 解析只认 JPEG，朝向码必须由 Kotlin 传下去，
        // 否则竖拍图会被躺着放大（平台路径本来会旋转）。
        assertEquals(6, nativeDecodeOrientationCode("webp", code(6)))
        assertEquals(3, nativeDecodeOrientationCode("png", code(3)))
        assertEquals(8, nativeDecodeOrientationCode("png", code(8)))

        // 无 EXIF / 非法值 → 1（不旋转）
        assertEquals(1, nativeDecodeOrientationCode("webp", code(1)))
        assertEquals(1, nativeDecodeOrientationCode("png", code(0)))
        assertEquals(1, nativeDecodeOrientationCode("png", code(9)))
    }
}
