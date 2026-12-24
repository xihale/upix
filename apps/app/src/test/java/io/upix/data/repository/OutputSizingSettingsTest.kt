package io.upix.data.repository

import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

/**
 * OutputSizingSettings 维度解析（与 share/core/config.cpp 对齐）、互斥/边界校验与持久化契约测试。
 */
@RunWith(RobolectricTestRunner::class)
class OutputSizingSettingsTest {

    private fun repository(): AppSettingsRepository {
        val context = RuntimeEnvironment.getApplication()
        context.getSharedPreferences("upix_settings", 0).edit().clear().commit()
        return AppSettingsRepository(context)
    }

    @Test
    fun `defaults use native scale and Lanczos3 filter`() {
        val settings = OutputSizingSettings()
        assertEquals(OutputSizeMode.SCALE, settings.mode)
        assertEquals(0.0, settings.outputScale, 1e-9)
        assertEquals(0, settings.outputWidth)
        assertEquals(0, settings.outputHeight)
        assertEquals(OutputResizeFilter.LANCZOS3, settings.resizeFilter)
        assertFalse(settings.hasCustomOutputSize)
        assertFalse(settings.requiresCustomSizingFor(4))
    }

    @Test
    fun `resolveOutputDimensions returns native size without resize when default`() {
        val resolved = resolveOutputDimensions(
            inputWidth = 1200,
            inputHeight = 800,
            nativeScale = 4,
            settings = OutputSizingSettings()
        ).getOrThrow()

        assertEquals(4800, resolved.width)
        assertEquals(3200, resolved.height)
        assertEquals(4.0, resolved.effectiveScale, 1e-9)
        assertFalse(resolved.needsResize)
    }

    @Test
    fun `resolveOutputDimensions skips resize when custom scale equals native scale`() {
        val settings = OutputSizingSettings(
            mode = OutputSizeMode.SCALE,
            outputScale = 4.0
        )
        val resolved = resolveOutputDimensions(
            inputWidth = 1200,
            inputHeight = 800,
            nativeScale = 4,
            settings = settings
        ).getOrThrow()

        assertEquals(4800, resolved.width)
        assertEquals(3200, resolved.height)
        assertFalse(resolved.needsResize)
        assertFalse(settings.requiresCustomSizingFor(4))
        assertTrue(settings.requiresCustomSizingFor(2))
    }

    @Test
    fun `resolveOutputDimensions supports fractional downscale and up to 16x upscale`() {
        val downscale = resolveOutputDimensions(
            inputWidth = 1200,
            inputHeight = 800,
            nativeScale = 4,
            settings = OutputSizingSettings(mode = OutputSizeMode.SCALE, outputScale = 1.5)
        ).getOrThrow()
        assertEquals(1800, downscale.width)
        assertEquals(1200, downscale.height)
        assertEquals(1.5, downscale.effectiveScale, 1e-9)
        assertTrue(downscale.needsResize)

        val maxScale = resolveOutputDimensions(
            inputWidth = 100,
            inputHeight = 80,
            nativeScale = 4,
            settings = OutputSizingSettings(mode = OutputSizeMode.SCALE, outputScale = 16.0)
        ).getOrThrow()
        assertEquals(1600, maxScale.width)
        assertEquals(1280, maxScale.height)
        assertEquals(16.0, maxScale.effectiveScale, 1e-9)
        assertTrue(maxScale.needsResize)
    }

    @Test
    fun `resolveOutputDimensions preserves aspect ratio for single-axis custom px`() {
        val byWidth = resolveOutputDimensions(
            inputWidth = 1200,
            inputHeight = 800,
            nativeScale = 4,
            settings = OutputSizingSettings(
                mode = OutputSizeMode.CUSTOM_PX,
                outputWidth = 1920,
                outputHeight = 0
            )
        ).getOrThrow()
        assertEquals(1920, byWidth.width)
        assertEquals(1280, byWidth.height)
        assertEquals(1.6, byWidth.effectiveScale, 1e-9)
        assertTrue(byWidth.needsResize)

        val byHeight = resolveOutputDimensions(
            inputWidth = 1200,
            inputHeight = 800,
            nativeScale = 4,
            settings = OutputSizingSettings(
                mode = OutputSizeMode.CUSTOM_PX,
                outputWidth = 0,
                outputHeight = 1080
            )
        ).getOrThrow()
        assertEquals(1620, byHeight.width)
        assertEquals(1080, byHeight.height)
        assertEquals(1.35, byHeight.effectiveScale, 1e-9)
        assertTrue(byHeight.needsResize)
    }

    @Test
    fun `resolveOutputDimensions supports exact width and height and zero-overhead native match`() {
        val exact = resolveOutputDimensions(
            inputWidth = 1200,
            inputHeight = 800,
            nativeScale = 4,
            settings = OutputSizingSettings(
                mode = OutputSizeMode.CUSTOM_PX,
                outputWidth = 1920,
                outputHeight = 1080
            )
        ).getOrThrow()
        assertEquals(1920, exact.width)
        assertEquals(1080, exact.height)
        assertTrue(exact.needsResize)

        val nativeMatch = resolveOutputDimensions(
            inputWidth = 1200,
            inputHeight = 800,
            nativeScale = 4,
            settings = OutputSizingSettings(
                mode = OutputSizeMode.CUSTOM_PX,
                outputWidth = 4800,
                outputHeight = 3200
            )
        ).getOrThrow()
        assertEquals(4800, nativeMatch.width)
        assertEquals(3200, nativeMatch.height)
        assertFalse(nativeMatch.needsResize)
    }

    @Test
    fun `mode enforces mutual exclusion between scale and custom dimensions`() {
        val scaleMode = OutputSizingSettings(
            mode = OutputSizeMode.SCALE,
            outputScale = 2.0,
            outputWidth = 1920,
            outputHeight = 1080
        )
        assertEquals(2.0, scaleMode.effectiveOutputScale, 1e-9)
        assertEquals(0, scaleMode.effectiveOutputWidth)
        assertEquals(0, scaleMode.effectiveOutputHeight)

        val customMode = OutputSizingSettings(
            mode = OutputSizeMode.CUSTOM_PX,
            outputScale = 2.0,
            outputWidth = 1920,
            outputHeight = 0
        )
        assertEquals(0.0, customMode.effectiveOutputScale, 1e-9)
        assertEquals(1920, customMode.effectiveOutputWidth)
        assertEquals(0, customMode.effectiveOutputHeight)
    }

    @Test
    fun `resolveOutputDimensions rejects out-of-bounds scale and dimensions`() {
        assertTrue(
            resolveOutputDimensions(
                100,
                100,
                4,
                OutputSizingSettings(mode = OutputSizeMode.SCALE, outputScale = 16.5)
            ).isFailure
        )
        assertTrue(
            resolveOutputDimensions(
                100,
                100,
                4,
                OutputSizingSettings(mode = OutputSizeMode.SCALE, outputScale = -1.0)
            ).isFailure
        )
        assertTrue(
            resolveOutputDimensions(
                100,
                100,
                4,
                OutputSizingSettings(mode = OutputSizeMode.CUSTOM_PX, outputWidth = MAX_OUTPUT_DIM + 1)
            ).isFailure
        )
        assertTrue(
            resolveOutputDimensions(
                100,
                100,
                4,
                OutputSizingSettings(mode = OutputSizeMode.CUSTOM_PX, outputHeight = MAX_OUTPUT_DIM + 1)
            ).isFailure
        )
        // Resolved output exceeds MAX_OUTPUT_DIM (2000 * 16 = 32000 > 16384)
        assertTrue(
            resolveOutputDimensions(
                2000,
                2000,
                4,
                OutputSizingSettings(mode = OutputSizeMode.SCALE, outputScale = 16.0)
            ).isFailure
        )
    }

    @Test
    fun `persistence round-trips every field and preserves snake_case keys`() {
        val repo = repository()
        val settings = OutputSizingSettings(
            mode = OutputSizeMode.CUSTOM_PX,
            outputScale = 3.5,
            outputWidth = 1920,
            outputHeight = 1080,
            resizeFilter = OutputResizeFilter.BICUBIC
        )
        repo.saveOutputSizingSettings(settings)
        assertEquals(settings, repo.loadOutputSizingSettings())

        val stored = RuntimeEnvironment.getApplication()
            .getSharedPreferences("upix_settings", 0)
            .getString("output_sizing_settings", "")
            .orEmpty()
        assertTrue(stored.contains("\"mode\":\"custom_px\""))
        assertTrue(stored.contains("\"output_scale\":3.5"))
        assertTrue(stored.contains("\"output_width\":1920"))
        assertTrue(stored.contains("\"output_height\":1080"))
        assertTrue(stored.contains("\"resize_filter\":\"bicubic\""))
    }

    @Test
    fun `missing or corrupted persisted entry falls back to defaults and ignores unknown keys`() {
        val repo = repository()
        assertEquals(OutputSizingSettings(), repo.loadOutputSizingSettings())

        val prefs = RuntimeEnvironment.getApplication().getSharedPreferences("upix_settings", 0)
        prefs.edit().putString("output_sizing_settings", "{broken json").commit()
        assertEquals(OutputSizingSettings(), repo.loadOutputSizingSettings())

        val valid = OutputSizingSettings(
            mode = OutputSizeMode.SCALE,
            outputScale = 2.5,
            resizeFilter = OutputResizeFilter.BICUBIC
        )
        val withExtra = Json.encodeToString(valid).dropLast(1) + ",\"future_field\":123}"
        prefs.edit().putString("output_sizing_settings", withExtra).commit()
        assertEquals(valid, repo.loadOutputSizingSettings())
    }
}
