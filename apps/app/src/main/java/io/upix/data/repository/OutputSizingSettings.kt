package io.upix.data.repository

import kotlin.math.roundToLong
import kotlin.math.sqrt
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable

internal const val MAX_OUTPUT_SCALE = 16.0
internal const val MAX_OUTPUT_DIM = 16384

/**
 * Mutually exclusive output sizing modes matching `share/core/config.hpp`.
 */
@Serializable
enum class OutputSizeMode {
    @SerialName("scale")
    SCALE,

    @SerialName("custom_px")
    CUSTOM_PX
}

/**
 * Post-upscale resampling filter matching `upix::ResizeFilter` in `share/utils/image.hpp`.
 */
@Serializable
enum class OutputResizeFilter(val wireValue: String) {
    @SerialName("lanczos")
    LANCZOS3("lanczos"),

    @SerialName("bicubic")
    BICUBIC("bicubic")
}

/**
 * Persisted output sizing settings for both local JNI and paired PC offload runs.
 *
 * Enforces mutual exclusion between [outputScale] and [outputWidth]/[outputHeight]
 * through [mode], mirroring `ProcessingConfig::validate()` in `share/core/config.cpp`.
 */
@Serializable
data class OutputSizingSettings(
    @SerialName("mode") val mode: OutputSizeMode = OutputSizeMode.SCALE,
    @SerialName("output_scale") val outputScale: Double = 0.0,
    @SerialName("output_width") val outputWidth: Int = 0,
    @SerialName("output_height") val outputHeight: Int = 0,
    @SerialName("resize_filter") val resizeFilter: OutputResizeFilter = OutputResizeFilter.LANCZOS3
) {
    /** Active custom scale in `(0, 16]`, or `0.0` for native model scale / custom-px mode. */
    val effectiveOutputScale: Double
        get() = if (mode == OutputSizeMode.SCALE && outputScale.isFinite() && outputScale > 0.0) {
            outputScale
        } else {
            0.0
        }

    /** Active target pixel width in `1..16384`, or `0` for auto / scale mode. */
    val effectiveOutputWidth: Int
        get() = if (mode == OutputSizeMode.CUSTOM_PX && outputWidth > 0) outputWidth else 0

    /** Active target pixel height in `1..16384`, or `0` for auto / scale mode. */
    val effectiveOutputHeight: Int
        get() = if (mode == OutputSizeMode.CUSTOM_PX && outputHeight > 0) outputHeight else 0

    /** True when any custom sizing parameter is active (not native model scale). */
    val hasCustomOutputSize: Boolean
        get() = effectiveOutputScale > 0.0 || effectiveOutputWidth > 0 || effectiveOutputHeight > 0

    /**
     * True when this configuration requires custom sizing relative to [nativeScale]
     * (used to warn when offloading to a legacy PC without custom sizing support).
     */
    fun requiresCustomSizingFor(nativeScale: Int): Boolean {
        if (!hasCustomOutputSize) return false
        return when (mode) {
            OutputSizeMode.SCALE -> effectiveOutputScale > 0.0 &&
                effectiveOutputScale != nativeScale.toDouble()
            OutputSizeMode.CUSTOM_PX -> effectiveOutputWidth > 0 || effectiveOutputHeight > 0
        }
    }
}

/**
 * Resolved post-upscale target dimensions for a single image, mirroring
 * `upix::ResolvedOutputSize` in `share/core/config.hpp`.
 */
data class ResolvedOutputSize(
    val width: Int,
    val height: Int,
    val effectiveScale: Double,
    val needsResize: Boolean
)

/**
 * Resolves target output dimensions from input size, native model scale, and
 * [OutputSizingSettings], matching `upix::resolve_output_dimensions()` in
 * `share/core/config.cpp`.
 */
fun resolveOutputDimensions(
    inputWidth: Int,
    inputHeight: Int,
    nativeScale: Int,
    settings: OutputSizingSettings,
    doubleUpscale: Boolean = false
): Result<ResolvedOutputSize> {
    if (inputWidth <= 0 || inputHeight <= 0 || nativeScale <= 0) {
        return Result.failure(
            IllegalArgumentException("Invalid input dimensions or model scale factor")
        )
    }

    val activeScale = settings.effectiveOutputScale
    val activeWidth = settings.effectiveOutputWidth
    val activeHeight = settings.effectiveOutputHeight

    if (!settings.outputScale.isFinite() || settings.outputScale < 0.0 ||
        settings.outputScale > MAX_OUTPUT_SCALE
    ) {
        return Result.failure(
            IllegalArgumentException("output_scale must be 0 (native) or between (0, 16]")
        )
    }
    if (settings.outputWidth < 0 || settings.outputWidth > MAX_OUTPUT_DIM) {
        return Result.failure(
            IllegalArgumentException("output_width must be between 0 (auto) and $MAX_OUTPUT_DIM")
        )
    }
    if (settings.outputHeight < 0 || settings.outputHeight > MAX_OUTPUT_DIM) {
        return Result.failure(
            IllegalArgumentException("output_height must be between 0 (auto) and $MAX_OUTPUT_DIM")
        )
    }
    if (activeScale > 0.0 && (activeWidth > 0 || activeHeight > 0)) {
        return Result.failure(
            IllegalArgumentException("output_scale cannot be combined with output_width or output_height")
        )
    }

    val pass1W64 = inputWidth.toLong() * nativeScale.toLong()
    val pass1H64 = inputHeight.toLong() * nativeScale.toLong()
    if (pass1W64 <= 0L || pass1H64 <= 0L ||
        pass1W64 > Int.MAX_VALUE.toLong() ||
        pass1H64 > Int.MAX_VALUE.toLong()
    ) {
        return Result.failure(
            IllegalArgumentException("Native upscaled dimensions exceed integer range")
        )
    }

    var nativeW64 = pass1W64
    var nativeH64 = pass1H64
    var neuralScale64 = nativeScale.toLong()
    if (doubleUpscale) {
        if (pass1W64 > MAX_OUTPUT_DIM.toLong() || pass1H64 > MAX_OUTPUT_DIM.toLong()) {
            return Result.failure(
                IllegalArgumentException(
                    "Intermediate two-pass dimensions ${pass1W64}x${pass1H64} exceed maximum edge limit ($MAX_OUTPUT_DIM px)"
                )
            )
        }
        val scaleLong = nativeScale.toLong()
        if (scaleLong > Long.MAX_VALUE / scaleLong ||
            pass1W64 > Long.MAX_VALUE / scaleLong ||
            pass1H64 > Long.MAX_VALUE / scaleLong
        ) {
            return Result.failure(
                IllegalArgumentException("Two-pass upscaled dimensions exceed integer range")
            )
        }
        neuralScale64 = scaleLong * scaleLong
        nativeW64 = pass1W64 * scaleLong
        nativeH64 = pass1H64 * scaleLong
        if (nativeW64 <= 0L || nativeH64 <= 0L ||
            nativeW64 > Int.MAX_VALUE.toLong() ||
            nativeH64 > Int.MAX_VALUE.toLong()
        ) {
            return Result.failure(
                IllegalArgumentException("Two-pass upscaled dimensions exceed integer range")
            )
        }
        if (nativeW64 > MAX_OUTPUT_DIM.toLong() || nativeH64 > MAX_OUTPUT_DIM.toLong()) {
            return Result.failure(
                IllegalArgumentException(
                    "Two-pass upscaled dimensions ${nativeW64}x${nativeH64} exceed maximum edge limit ($MAX_OUTPUT_DIM px)"
                )
            )
        }
    }

    if (!settings.hasCustomOutputSize) {
        return Result.success(
            ResolvedOutputSize(
                width = nativeW64.toInt(),
                height = nativeH64.toInt(),
                effectiveScale = neuralScale64.toDouble(),
                needsResize = false
            )
        )
    }

    val dstW64: Long
    val dstH64: Long
    val effectiveScale: Double

    when {
        activeScale > 0.0 -> {
            dstW64 = maxOf(1L, (inputWidth.toDouble() * activeScale).roundToLong())
            dstH64 = maxOf(1L, (inputHeight.toDouble() * activeScale).roundToLong())
            effectiveScale = activeScale
        }
        activeWidth > 0 && activeHeight > 0 -> {
            dstW64 = activeWidth.toLong()
            dstH64 = activeHeight.toLong()
            effectiveScale = sqrt(
                (dstW64.toDouble() * dstH64.toDouble()) /
                    (inputWidth.toDouble() * inputHeight.toDouble())
            )
        }
        activeWidth > 0 -> {
            dstW64 = activeWidth.toLong()
            dstH64 = maxOf(
                1L,
                (inputHeight.toDouble() * activeWidth.toDouble() / inputWidth.toDouble()).roundToLong()
            )
            effectiveScale = dstW64.toDouble() / inputWidth.toDouble()
        }
        else -> {
            dstH64 = activeHeight.toLong()
            dstW64 = maxOf(
                1L,
                (inputWidth.toDouble() * activeHeight.toDouble() / inputHeight.toDouble()).roundToLong()
            )
            effectiveScale = dstH64.toDouble() / inputHeight.toDouble()
        }
    }

    if (dstW64 <= 0L || dstH64 <= 0L ||
        dstW64 > MAX_OUTPUT_DIM.toLong() || dstH64 > MAX_OUTPUT_DIM.toLong()
    ) {
        return Result.failure(
            IllegalArgumentException(
                "Resolved output dimensions ${dstW64}x${dstH64} exceed maximum edge limit ($MAX_OUTPUT_DIM px)"
            )
        )
    }

    val needsResize = (dstW64 != nativeW64 || dstH64 != nativeH64)
    return Result.success(
        ResolvedOutputSize(
            width = dstW64.toInt(),
            height = dstH64.toInt(),
            effectiveScale = effectiveScale,
            needsResize = needsResize
        )
    )
}
