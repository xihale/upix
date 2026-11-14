package io.upix.data.repository

import kotlinx.serialization.json.Json
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

/**
 * EncoderSettings 持久化与参数规范化契约：
 *  - SharedPreferences 往返（含损坏回退默认与 snake_case JSON 键兼容性）
 *  - 默认值与质量归一化边界
 */
@RunWith(RobolectricTestRunner::class)
class EncoderSettingsTest {

    private fun repository(): AppSettingsRepository {
        val context = RuntimeEnvironment.getApplication()
        context.getSharedPreferences("upix_settings", 0).edit().clear().commit()
        return AppSettingsRepository(context)
    }

    @Test
    fun `defaults match historical behavior`() {
        val settings = EncoderSettings()
        assertEquals(90, settings.quality)
        assertEquals(-1, settings.pngLevel)
        assertEquals(420, settings.jpegSubsampling)
        assertEquals(-1, settings.webpMethod)
        assertFalse(settings.webpLossless)
        assertEquals(6, settings.avifSpeed)
        assertEquals(420, settings.avifSubsampling)
        assertEquals(0, settings.avifThreads)
    }

    @Test
    fun `persistence round-trips every field`() {
        val repo = repository()
        val settings = EncoderSettings(
            quality = 75,
            pngLevel = 7,
            jpegSubsampling = 444,
            webpMethod = 5,
            webpLossless = true,
            avifSpeed = 9,
            avifSubsampling = 444,
            avifThreads = 12
        )
        repo.saveEncoderSettings(settings)
        assertEquals(settings, repo.loadEncoderSettings())
    }

    @Test
    fun `missing repository entry falls back to defaults`() {
        assertEquals(EncoderSettings(), repository().loadEncoderSettings())
    }

    @Test
    fun `corrupted persisted entry falls back to defaults`() {
        val repo = repository()
        val context = RuntimeEnvironment.getApplication()
        context.getSharedPreferences("upix_settings", 0)
            .edit().putString("encoder_settings", "not json {").commit()
        assertEquals(EncoderSettings(), repo.loadEncoderSettings())
    }

    @Test
    fun `persisted json preserves snake_case keys for backwards compatibility`() {
        val repo = repository()
        val settings = EncoderSettings(
            quality = 85,
            pngLevel = 3,
            jpegSubsampling = 422,
            webpMethod = 2,
            webpLossless = true,
            avifSpeed = 8,
            avifSubsampling = 444,
            avifThreads = 4
        )
        repo.saveEncoderSettings(settings)
        val stored = RuntimeEnvironment.getApplication()
            .getSharedPreferences("upix_settings", 0)
            .getString("encoder_settings", "")
            .orEmpty()
        assertTrue(stored.contains("\"png_level\":3"))
        assertTrue(stored.contains("\"jpeg_subsampling\":422"))
        assertTrue(stored.contains("\"webp_method\":2"))
        assertTrue(stored.contains("\"webp_lossless\":true"))
        assertTrue(stored.contains("\"avif_speed\":8"))
        assertTrue(stored.contains("\"avif_subsampling\":444"))
        assertTrue(stored.contains("\"avif_threads\":4"))
    }

    @Test
    fun `persisted json ignores unknown keys on load`() {
        val repo = repository()
        val settings = EncoderSettings(quality = 66, pngLevel = 5, avifSpeed = 10)
        val raw = Json.encodeToString(settings).dropLast(1) + ",\"future_knob\":42}"
        RuntimeEnvironment.getApplication()
            .getSharedPreferences("upix_settings", 0)
            .edit().putString("encoder_settings", raw).commit()
        assertEquals(settings, repo.loadEncoderSettings())
    }

    @Test
    fun `quality is clamped into 1-100`() {
        assertEquals(1, EncoderSettings(quality = -7).normalizedQuality)
        assertEquals(100, EncoderSettings(quality = 250).normalizedQuality)
        assertEquals(90, EncoderSettings().normalizedQuality)
    }
}
