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
 * QualityEnhancementSettings 持久化契约及 doubleUpscale 两阶段输出尺寸解析测试。
 */
@RunWith(RobolectricTestRunner::class)
class QualityEnhancementSettingsTest {

    private fun repository(): AppSettingsRepository {
        val context = RuntimeEnvironment.getApplication()
        context.getSharedPreferences("upix_settings", 0).edit().clear().commit()
        return AppSettingsRepository(context)
    }

    @Test
    fun `defaults disable TTA and double upscale`() {
        val settings = QualityEnhancementSettings()
        assertFalse(settings.ttaMode)
        assertFalse(settings.doubleUpscale)
    }

    @Test
    fun `persistence round-trips fields and preserves snake_case keys`() {
        val repo = repository()
        val settings = QualityEnhancementSettings(
            ttaMode = true,
            doubleUpscale = true
        )
        repo.saveQualityEnhancementSettings(settings)
        assertEquals(settings, repo.loadQualityEnhancementSettings())

        val stored = RuntimeEnvironment.getApplication()
            .getSharedPreferences("upix_settings", 0)
            .getString("quality_enhancement_settings", "")
            .orEmpty()
        assertTrue(stored.contains("\"tta_mode\":true"))
        assertTrue(stored.contains("\"double_upscale\":true"))
    }

    @Test
    fun `missing or corrupted persisted entry falls back to defaults and ignores unknown keys`() {
        val repo = repository()
        assertEquals(QualityEnhancementSettings(), repo.loadQualityEnhancementSettings())

        val prefs = RuntimeEnvironment.getApplication().getSharedPreferences("upix_settings", 0)
        prefs.edit().putString("quality_enhancement_settings", "{broken json").commit()
        assertEquals(QualityEnhancementSettings(), repo.loadQualityEnhancementSettings())

        val valid = QualityEnhancementSettings(ttaMode = true, doubleUpscale = false)
        val withExtra = Json.encodeToString(valid).dropLast(1) + ",\"future_knob\":true}"
        prefs.edit().putString("quality_enhancement_settings", withExtra).commit()
        assertEquals(valid, repo.loadQualityEnhancementSettings())
    }

    @Test
    fun `resolveOutputDimensions squares native scale when doubleUpscale is enabled`() {
        val resolved4x = resolveOutputDimensions(
            inputWidth = 512,
            inputHeight = 512,
            nativeScale = 4,
            settings = OutputSizingSettings(),
            doubleUpscale = true
        ).getOrThrow()

        assertEquals(8192, resolved4x.width)
        assertEquals(8192, resolved4x.height)
        assertEquals(16.0, resolved4x.effectiveScale, 1e-9)
        assertFalse(resolved4x.needsResize)

        val resolved2x = resolveOutputDimensions(
            inputWidth = 300,
            inputHeight = 200,
            nativeScale = 2,
            settings = OutputSizingSettings(),
            doubleUpscale = true
        ).getOrThrow()

        assertEquals(1200, resolved2x.width)
        assertEquals(800, resolved2x.height)
        assertEquals(4.0, resolved2x.effectiveScale, 1e-9)
        assertFalse(resolved2x.needsResize)
    }

    @Test
    fun `resolveOutputDimensions with doubleUpscale skips resize when custom target matches squared size`() {
        val matchingScale = resolveOutputDimensions(
            inputWidth = 512,
            inputHeight = 512,
            nativeScale = 4,
            settings = OutputSizingSettings(mode = OutputSizeMode.SCALE, outputScale = 16.0),
            doubleUpscale = true
        ).getOrThrow()
        assertEquals(8192, matchingScale.width)
        assertEquals(8192, matchingScale.height)
        assertFalse(matchingScale.needsResize)

        val downscaledFromDouble = resolveOutputDimensions(
            inputWidth = 512,
            inputHeight = 512,
            nativeScale = 4,
            settings = OutputSizingSettings(mode = OutputSizeMode.SCALE, outputScale = 8.0),
            doubleUpscale = true
        ).getOrThrow()
        assertEquals(4096, downscaledFromDouble.width)
        assertEquals(4096, downscaledFromDouble.height)
        assertEquals(8.0, downscaledFromDouble.effectiveScale, 1e-9)
        assertTrue(downscaledFromDouble.needsResize)

        val matchingCustomPx = resolveOutputDimensions(
            inputWidth = 300,
            inputHeight = 200,
            nativeScale = 2,
            settings = OutputSizingSettings(
                mode = OutputSizeMode.CUSTOM_PX,
                outputWidth = 1200,
                outputHeight = 800
            ),
            doubleUpscale = true
        ).getOrThrow()
        assertEquals(1200, matchingCustomPx.width)
        assertEquals(800, matchingCustomPx.height)
        assertFalse(matchingCustomPx.needsResize)
    }

    @Test
    fun `resolveOutputDimensions rejects doubleUpscale when pass 1 or pass 2 exceeds MAX_OUTPUT_DIM`() {
        // 1025 * 4 * 4 = 16400 > 16384 (pass 2 exceeds MAX_OUTPUT_DIM)
        val pass2Overflow = resolveOutputDimensions(
            inputWidth = 1025,
            inputHeight = 512,
            nativeScale = 4,
            settings = OutputSizingSettings(),
            doubleUpscale = true
        )
        assertTrue(pass2Overflow.isFailure)

        // Even with custom scale downscale to 2x, intermediate pass 2 still exceeds MAX_OUTPUT_DIM
        val pass2OverflowWithDownscale = resolveOutputDimensions(
            inputWidth = 1025,
            inputHeight = 512,
            nativeScale = 4,
            settings = OutputSizingSettings(mode = OutputSizeMode.SCALE, outputScale = 2.0),
            doubleUpscale = true
        )
        assertTrue(pass2OverflowWithDownscale.isFailure)

        // 4097 * 4 = 16388 > 16384 (pass 1 exceeds MAX_OUTPUT_DIM)
        val pass1Overflow = resolveOutputDimensions(
            inputWidth = 4097,
            inputHeight = 512,
            nativeScale = 4,
            settings = OutputSizingSettings(),
            doubleUpscale = true
        )
        assertTrue(pass1Overflow.isFailure)

        // Boundary: 1024 * 16 = 16384 is allowed
        val boundaryAllowed = resolveOutputDimensions(
            inputWidth = 1024,
            inputHeight = 512,
            nativeScale = 4,
            settings = OutputSizingSettings(),
            doubleUpscale = true
        )
        assertTrue(boundaryAllowed.isSuccess)
        assertEquals(MAX_OUTPUT_DIM, boundaryAllowed.getOrThrow().width)
        assertEquals(8192, boundaryAllowed.getOrThrow().height)
    }
}
