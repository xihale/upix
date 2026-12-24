package io.upix.data.repository

import android.content.Context
import kotlinx.serialization.json.Json
import androidx.core.content.edit

/**
 * App 级设置的小仓储（SharedPreferences 持久化）。
 *
 * 数据流的加密由协议本身保证（所有帧都经 EncryptedSession 密封），
 * 没有可配置的开关。当前承载高级编码参数（EncoderSettings）。
 */
class AppSettingsRepository(context: Context) {
    private val appContext = context.applicationContext

    private val prefs by lazy {
        appContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
    }

    private val json by lazy {
        Json {
            encodeDefaults = true
            ignoreUnknownKeys = true
        }
    }

    /** 读取持久化的编码参数；无记录或损坏时回退默认值（历史行为）。 */
    fun loadEncoderSettings(): EncoderSettings {
        val stored = prefs.getString(KEY_ENCODER_SETTINGS, null) ?: return EncoderSettings()
        return runCatching { json.decodeFromString<EncoderSettings>(stored) }
            .getOrDefault(EncoderSettings())
    }

    fun saveEncoderSettings(settings: EncoderSettings) {
        prefs.edit { putString(KEY_ENCODER_SETTINGS, json.encodeToString(settings)) }
    }

    /** 读取持久化的输出尺寸参数；无记录或损坏时回退默认值（原生倍率 + Lanczos3）。 */
    fun loadOutputSizingSettings(): OutputSizingSettings {
        val stored = prefs.getString(KEY_OUTPUT_SIZING_SETTINGS, null)
            ?: return OutputSizingSettings()
        return runCatching { json.decodeFromString<OutputSizingSettings>(stored) }
            .getOrDefault(OutputSizingSettings())
    }

    fun saveOutputSizingSettings(settings: OutputSizingSettings) {
        prefs.edit { putString(KEY_OUTPUT_SIZING_SETTINGS, json.encodeToString(settings)) }
    }

    /** 读取持久化的画质增强参数（TTA / 双轮超分）；无记录或损坏时回退默认值（均关闭）。 */
    fun loadQualityEnhancementSettings(): QualityEnhancementSettings {
        val stored = prefs.getString(KEY_QUALITY_ENHANCEMENT_SETTINGS, null)
            ?: return QualityEnhancementSettings()
        return runCatching { json.decodeFromString<QualityEnhancementSettings>(stored) }
            .getOrDefault(QualityEnhancementSettings())
    }

    fun saveQualityEnhancementSettings(settings: QualityEnhancementSettings) {
        prefs.edit { putString(KEY_QUALITY_ENHANCEMENT_SETTINGS, json.encodeToString(settings)) }
    }

    /** 读取持久化的模型下载镜像源；无记录或无效时回退至地区默认源。 */
    fun loadModelSource(): ModelSource {
        val stored = prefs.getString(KEY_MODEL_SOURCE, null)
        return ModelSource.fromId(stored) ?: ModelSource.defaultForLocale()
    }

    fun saveModelSource(source: ModelSource) {
        prefs.edit { putString(KEY_MODEL_SOURCE, source.id) }
    }

    private companion object {
        const val PREFS_NAME = "upix_settings"
        const val KEY_ENCODER_SETTINGS = "encoder_settings"
        const val KEY_OUTPUT_SIZING_SETTINGS = "output_sizing_settings"
        const val KEY_QUALITY_ENHANCEMENT_SETTINGS = "quality_enhancement_settings"
        const val KEY_MODEL_SOURCE = "model_source"
    }
}
