package io.upix.data.repository

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable

/**
 * Persisted local quality enhancement settings (Test-Time Augmentation and
 * two-pass double upscaling). Both default to `false` so baseline latency and
 * memory usage stay unchanged.
 */
@Serializable
data class QualityEnhancementSettings(
    @SerialName("tta_mode") val ttaMode: Boolean = false,
    @SerialName("double_upscale") val doubleUpscale: Boolean = false
)
