package io.upix.data.model

import androidx.compose.runtime.Immutable
import io.upix.R

/**
 * 目录模型的场景标注（动漫/照片/综合/修复…+ 推荐星标），供模型选择 sheet、
 * 远程下载 sheet 与模型库卡的场景徽标使用。本表是
 * share/core/model_metadata.cpp 的 Kotlin 对照版 —— 规则顺序即匹配优先级
 * （"real-cugan" 先于 1x "-denoise" 修复网、"x4plus-anime" 先于
 * "x4plus"），推荐位取自 models/README.md 点名的首选。目录新增模型时
 * 两处同步，权威描述见 README 的 "Use it for" 列。
 */
@Immutable
data class ModelScene(
    /** 展示标签资源列表，如 [动漫]、[照片, 修复]。 */
    val labelResList: List<Int>,
    /** 该场景下的首选推荐（README 点名）。 */
    val recommended: Boolean
)

private fun scene(vararg labels: Int, recommended: Boolean = false): ModelScene =
    ModelScene(labels.toList(), recommended)

/** 与 ModelManager::find_model 相同的归一化：小写 + 下划线/空格归并为连字符。 */
private fun normalize(name: String): String =
    name.lowercase().replace('_', '-').replace(' ', '-')

private val SCENE_RULES: List<Pair<String, ModelScene>> = listOf(
    // Real-ESRGAN v3 compact —— 双端默认推荐。
    "real-esrganv3-anime" to scene(R.string.model_scene_anime, recommended = true),
    "real-esrganv3-general" to scene(R.string.model_scene_photo, recommended = true),
    // x4plus 家族；anime 变体必须先于照片基础款。
    "real-esrgan-x4plus-anime" to scene(R.string.model_scene_anime),
    "real-esrgan-x4plus" to scene(R.string.model_scene_photo, recommended = true),
    "real-esrgan-x2plus" to scene(R.string.model_scene_photo),
    // Real-CUGAN —— 动漫专精（先于 1x "-denoise" 修复网）。
    "real-cugan" to scene(R.string.model_scene_anime),
    // Phhofm 照片 compact / 4x。
    "nomosuni-compact" to scene(R.string.model_scene_photo),
    "parimg-compact" to scene(R.string.model_scene_photo),
    "nomosuni-span" to scene(R.string.model_scene_photo),
    "lsdir-compact" to scene(R.string.model_scene_photo),
    "nomos2-otf" to scene(R.string.model_scene_photo),
    "nomos8ksc" to scene(R.string.model_scene_photo),
    "nomoswebphoto" to scene(R.string.model_scene_photo),
    // 1x 修复网 —— 原尺寸清理，不放大。
    "dejpg" to scene(R.string.model_scene_photo, R.string.model_scene_restore),
    "denoise" to scene(R.string.model_scene_photo, R.string.model_scene_restore),
    "deh264" to scene(R.string.model_scene_video, R.string.model_scene_restore),
    "archivist-medium" to scene(R.string.model_scene_anime, R.string.model_scene_restore, recommended = true),
    "archivist-rough" to scene(R.string.model_scene_anime, R.string.model_scene_restore),
    "nes-composite" to scene(R.string.model_scene_game, R.string.model_scene_restore),
    "genesis-cleanup" to scene(R.string.model_scene_game, R.string.model_scene_restore),
    // 社区动漫修复梯（一条规则同时命中 HFA2k 两个变体）。
    "hfa2k" to scene(R.string.model_scene_anime),
    "modernspanimation" to scene(R.string.model_scene_anime),
    // 社区经典。
    "ultrasharp" to scene(R.string.model_scene_general, recommended = true),
    "remacri" to scene(R.string.model_scene_general, recommended = true),
    "animesharp" to scene(R.string.model_scene_anime, recommended = true),
    "animejanai" to scene(R.string.model_scene_anime),
    "nmkd-siax" to scene(R.string.model_scene_general),
    "bsrgan" to scene(R.string.model_scene_photo),
)

/** 目录内模型返回场景标注；目录外（用户自导入）返回 null，调用方不画徽标。 */
fun classifyModelScene(name: String): ModelScene? {
    val key = normalize(name)
    return SCENE_RULES.firstOrNull { (pattern, _) -> pattern in key }?.second
}
