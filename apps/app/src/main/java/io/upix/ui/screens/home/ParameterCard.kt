package io.upix.ui.screens.home

import androidx.compose.animation.animateContentSize
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.AspectRatio
import androidx.compose.material.icons.outlined.Backup
import androidx.compose.material.icons.outlined.ChevronRight
import androidx.compose.material.icons.outlined.CloudDownload
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.FolderOpen
import androidx.compose.material.icons.outlined.Image
import androidx.compose.material.icons.outlined.Layers
import androidx.compose.material.icons.outlined.Memory
import androidx.compose.material.icons.outlined.Save
import androidx.compose.material.icons.outlined.SubdirectoryArrowRight
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.SegmentedButton
import androidx.compose.material3.SegmentedButtonDefaults
import androidx.compose.material3.SingleChoiceSegmentedButtonRow
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import io.upix.R
import io.upix.data.model.ModelInfo
import io.upix.data.repository.MAX_OUTPUT_DIM
import io.upix.data.repository.MAX_OUTPUT_SCALE
import io.upix.data.repository.OutputResizeFilter
import io.upix.data.repository.OutputSizeMode
import io.upix.data.repository.OutputSizingSettings
import io.upix.data.repository.QualityEnhancementSettings
import io.upix.data.repository.resolveOutputDimensions
import io.upix.ui.screens.LocalHomeRecompositionCounters
import io.upix.ui.theme.ExpandSizeSpec
import io.upix.ui.theme.Spacing
import io.upix.ui.theme.ValueMono
import io.upix.ui.theme.pressable
import io.upix.ui.theme.valueStyleFor
import java.util.Locale
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * 参数卡：一张容器内聚合所有任务配置。
 * 行组件采用轻量 Row 布局（对齐字阶/高度/内边距），
 * 倍率用官方 [SingleChoiceSegmentedButtonRow] 直接切换（不再经 sheet）；
 * 开关行整行 toggleable + Switch 仅作指示（M3 官方模式）。
 */
@Composable
internal fun ParameterCard(
    selectedModel: ModelInfo?,
    hasLocalModels: Boolean = true,
    selectModelLabel: String,
    outputDirectoryLabel: String,
    overwriteOriginal: Boolean,
    backupOriginal: Boolean,
    processNestedFolders: Boolean,
    skipSrMarkedInputs: Boolean = true,
    outputFormatLabel: String = "",
    outputFormatFollowsOriginal: Boolean = true,
    outputFormatFollowLabel: String = "",
    availableScales: List<Int> = emptyList(),
    outputSizingSettings: OutputSizingSettings = OutputSizingSettings(),
    qualityEnhancementSettings: QualityEnhancementSettings = QualityEnhancementSettings(),
    previewInputSize: Pair<Int, Int>? = null,
    isRemoteConnected: Boolean = false,
    showLegacyPcSizingWarning: Boolean = false,
    onPickModel: () -> Unit,
    onPickScale: (Int) -> Unit = {},
    onSelectOutputSizeMode: (OutputSizeMode) -> Unit = {},
    onSelectOutputScale: (Double) -> Unit = {},
    onChangeOutputDimensions: (Int, Int) -> Unit = { _, _ -> },
    onCustomOutputDimensionInvalidChange: (Boolean) -> Unit = {},
    onPickResizeFilter: () -> Unit = {},
    onPickFormat: () -> Unit = {},
    onSelectOutputFolder: () -> Unit,
    onToggleOverwriteOriginal: (Boolean) -> Unit,
    onToggleBackupOriginal: (Boolean) -> Unit,
    onToggleProcessNestedFolders: (Boolean) -> Unit,
    onToggleSkipSrMarkedInputs: (Boolean) -> Unit = {},
    onToggleTtaMode: (Boolean) -> Unit = {},
    onToggleDoubleUpscale: (Boolean) -> Unit = {}
) {
    LocalHomeRecompositionCounters.current?.let { counters ->
        SideEffect { counters.parameterCard++ }
    }
    var advancedExpanded by rememberSaveable { mutableStateOf(false) }
    // 覆盖原图开启时输出写回原路径，输出目录与输出格式均不生效：整组锁定。
    val overwriteUsable = overwriteSwitchEnabled(
        outputFormatFollowsOriginal = outputFormatFollowsOriginal,
        overwriteOriginal = overwriteOriginal
    )
    val expandIconRotation = animateFloatAsState(
        targetValue = if (advancedExpanded) 180f else 0f,
        label = "advancedExpandRotation"
    )

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            // 高级设置折叠区展开（180ms ease-out，统一 spec）。
            .animateContentSize(ExpandSizeSpec),
        // 设计规范：所有分组卡统一 shapes.medium（16dp），仅舞台更大。
        shape = MaterialTheme.shapes.medium,
        color = MaterialTheme.colorScheme.surfaceContainer
    ) {
        Column {
            // 模型 + 倍率是一个联动整体：倍率分段紧贴模型行下方，点倍率即换模型。
            // 单行自述：选中显模型名，未选显「选择模型」（CTA 弱色）——
            // 内容即标签，不再叠加「超分模型」标题。
            Column(modifier = Modifier.fillMaxWidth()) {
                val showDownloadPrompt = needsModelSetup(
                    selectedModel = selectedModel,
                    hasLocalModels = hasLocalModels
                )
                val modelLabel = when {
                    selectedModel != null -> selectedModel.name
                    showDownloadPrompt -> stringResource(R.string.home_model_download_prompt)
                    else -> selectModelLabel
                }
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .testTag("param_model_row")
                        .semantics(mergeDescendants = true) {}
                        .pressable(
                            role = Role.Button,
                            onClickLabel = modelLabel,
                            onClick = onPickModel
                        )
                        .padding(horizontal = Spacing.lg, vertical = Spacing.md),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Icon(
                        imageVector = if (showDownloadPrompt) {
                            Icons.Outlined.CloudDownload
                        } else {
                            Icons.Outlined.Memory
                        },
                        contentDescription = null,
                        tint = if (showDownloadPrompt) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        }
                    )
                    Text(
                        text = modelLabel,
                        style = valueStyleFor(modelLabel),
                        color = when {
                            showDownloadPrompt -> MaterialTheme.colorScheme.primary
                            selectedModel == null -> MaterialTheme.colorScheme.onSurfaceVariant
                            else -> Color.Unspecified
                        },
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier
                            .weight(1f)
                            .padding(start = Spacing.md)
                    )
                    Icon(
                        imageVector = Icons.Outlined.ChevronRight,
                        contentDescription = null,
                        tint = if (showDownloadPrompt) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        },
                        modifier = Modifier
                            .padding(start = Spacing.sm)
                            .size(20.dp)
                    )
                }

                // 输出尺寸区：倍率 / 自定义像素互斥切换 + 实时像素尺寸预览。
                OutputSizeSection(
                    selectedModel = selectedModel,
                    availableScales = availableScales,
                    settings = outputSizingSettings,
                    doubleUpscale = qualityEnhancementSettings.doubleUpscale && !isRemoteConnected,
                    previewInputSize = previewInputSize,
                    showLegacyPcSizingWarning = showLegacyPcSizingWarning,
                    onPickModelScale = onPickScale,
                    onSelectMode = onSelectOutputSizeMode,
                    onSelectScale = onSelectOutputScale,
                    onChangeDimensions = onChangeOutputDimensions,
                    onCustomDimInvalidChange = onCustomOutputDimensionInvalidChange
                )
            }

            // 输出路径：单行自述，显当前生效目录——未自选时即默认 Pictures/Upix，
            // 自选后显所选路径（与默认同样不带前导 /）。覆盖原图开启时输出
            // 写回原图位置，该行不生效：不可点击且整行降透明。
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .semantics(mergeDescendants = true) {}
                    .pressable(
                        enabled = !overwriteOriginal,
                        role = Role.Button,
                        onClick = onSelectOutputFolder
                    )
                    .alpha(if (overwriteOriginal) LockedRowAlpha else 1f)
                    .padding(horizontal = Spacing.lg, vertical = Spacing.md),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Icon(
                    imageVector = Icons.Outlined.FolderOpen,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant
                )
                Text(
                    text = outputDirectoryLabel,
                    style = valueStyleFor(outputDirectoryLabel),
                    // 与模型名同色：默认值也是真实生效目录，不做弱化；
                    // 弱色只留给「选择模型」这类纯 CTA 占位。
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier
                        .weight(1f)
                        .padding(start = Spacing.md)
                )
                Icon(
                    imageVector = Icons.Outlined.ChevronRight,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier
                        .padding(start = Spacing.sm)
                        .size(20.dp)
                )
            }

            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .heightIn(min = 56.dp)
                    .testTag("param_advanced_row")
                    .semantics(mergeDescendants = true) {}
                    .pressable(
                        role = Role.Button,
                        onClickLabel = stringResource(
                            if (advancedExpanded) R.string.common_collapse else R.string.common_expand
                        )
                    ) { advancedExpanded = !advancedExpanded }
                    .padding(horizontal = Spacing.lg, vertical = Spacing.sm),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Icon(
                    imageVector = Icons.Outlined.Tune,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant
                )
                Column(
                    modifier = Modifier
                        .weight(1f)
                        .padding(start = Spacing.md, end = Spacing.sm)
                ) {
                    Text(
                        text = stringResource(R.string.config_advanced_title),
                        style = MaterialTheme.typography.bodyLarge
                    )
                }
                Icon(
                    imageVector = Icons.Outlined.ExpandMore,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier
                        .size(20.dp)
                        .graphicsLayer { rotationZ = expandIconRotation.value }
                )
            }

            if (advancedExpanded) {
                Column {
                    // 画质增强（仅本地处理）：TTA 8 路增强 + 双轮超分。
                    Text(
                        text = stringResource(R.string.config_quality_enhancement_title),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(
                            start = Spacing.lg,
                            end = Spacing.lg,
                            top = Spacing.xs,
                            bottom = Spacing.xs
                        )
                    )
                    QualityEnhancementSwitchItem(
                        title = stringResource(R.string.config_tta_mode),
                        subtitle = stringResource(R.string.config_tta_mode_subtitle),
                        costBadge = stringResource(R.string.config_tta_cost_badge),
                        checked = qualityEnhancementSettings.ttaMode,
                        testTag = "param_tta_mode_switch",
                        onCheckedChange = onToggleTtaMode
                    )
                    QualityEnhancementSwitchItem(
                        title = stringResource(R.string.config_double_upscale),
                        subtitle = stringResource(R.string.config_double_upscale_subtitle),
                        costBadge = stringResource(R.string.config_double_upscale_cost_badge),
                        checked = qualityEnhancementSettings.doubleUpscale,
                        testTag = "param_double_upscale_switch",
                        onCheckedChange = onToggleDoubleUpscale
                    )
                    val showPcOffloadNotice = isRemoteConnected &&
                        (qualityEnhancementSettings.ttaMode || qualityEnhancementSettings.doubleUpscale)
                    Text(
                        text = stringResource(
                            if (showPcOffloadNotice) {
                                R.string.config_quality_enhancement_pc_offload_notice
                            } else {
                                R.string.config_quality_enhancement_helper
                            }
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = if (showPcOffloadNotice) {
                            MaterialTheme.colorScheme.error
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        },
                        modifier = Modifier
                            .padding(
                                start = Spacing.lg,
                                end = Spacing.lg,
                                top = Spacing.xs,
                                bottom = Spacing.sm
                            )
                            .testTag(
                                if (showPcOffloadNotice) {
                                    "param_quality_pc_offload_notice"
                                } else {
                                    "param_quality_local_helper"
                                }
                            )
                    )
                    HorizontalDivider(
                        modifier = Modifier.padding(horizontal = Spacing.lg),
                        color = MaterialTheme.colorScheme.outlineVariant
                    )
                    // 覆盖原图开启时输出写回原路径原格式：该行不可点击且整行降透明，
                    // 值静默切换为「跟随原图」——所见即实际行为，无需文字解释。
                    // 等宽字体无 CJK 字形：中文标签走系统字体，仅拉丁格式名用 mono。
                    val displayLabel = if (overwriteOriginal) {
                        outputFormatFollowLabel
                    } else {
                        outputFormatLabel
                    }
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(min = 56.dp)
                            .semantics(mergeDescendants = true) {}
                            .alpha(if (overwriteOriginal) LockedRowAlpha else 1f)
                            .pressable(
                                enabled = !overwriteOriginal,
                                role = Role.Button,
                                onClick = onPickFormat
                            )
                            .padding(horizontal = Spacing.lg, vertical = Spacing.sm),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Image,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                        Column(
                            modifier = Modifier
                                .weight(1f)
                                .padding(start = Spacing.md, end = Spacing.sm)
                        ) {
                            Text(
                                text = stringResource(R.string.config_output_format),
                                style = MaterialTheme.typography.bodyLarge
                            )
                            Text(
                                text = displayLabel,
                                style = valueStyleFor(displayLabel),
                                color = MaterialTheme.colorScheme.onSurface
                            )
                        }
                    }
                    val resizeFilterLabel = stringResource(
                        when (outputSizingSettings.resizeFilter) {
                            OutputResizeFilter.LANCZOS3 -> R.string.config_resize_filter_lanczos3
                            OutputResizeFilter.BICUBIC -> R.string.config_resize_filter_bicubic
                        }
                    )
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(min = 56.dp)
                            .testTag("param_resize_filter_row")
                            .semantics(mergeDescendants = true) {}
                            .pressable(
                                role = Role.Button,
                                onClick = onPickResizeFilter
                            )
                            .padding(horizontal = Spacing.lg, vertical = Spacing.sm),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.AspectRatio,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                        Column(
                            modifier = Modifier
                                .weight(1f)
                                .padding(start = Spacing.md, end = Spacing.sm)
                        ) {
                            Text(
                                text = stringResource(R.string.config_resize_filter),
                                style = MaterialTheme.typography.bodyLarge
                            )
                            Text(
                                text = resizeFilterLabel,
                                style = valueStyleFor(resizeFilterLabel),
                                color = MaterialTheme.colorScheme.onSurfaceVariant
                            )
                        }
                        Icon(
                            imageVector = Icons.Outlined.ChevronRight,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onSurfaceVariant,
                            modifier = Modifier
                                .padding(start = Spacing.sm)
                                .size(20.dp)
                        )
                    }
                    // 手动选了具体输出格式（非跟随原图）时与覆盖原图冲突：开关锁定为关，
                    // 整行降透明；已开启时保持可用以便关闭（兼容旧版持久化的冲突组合）。
                    SwitchListItem(
                        icon = Icons.Outlined.Save,
                        title = stringResource(R.string.common_overwrite_original),
                        checked = overwriteOriginal,
                        enabled = overwriteUsable,
                        onCheckedChange = onToggleOverwriteOriginal
                    )
                    SwitchListItem(
                        icon = Icons.Outlined.Backup,
                        title = stringResource(R.string.home_backup_original),
                        checked = backupOriginal,
                        enabled = overwriteOriginal,
                        onCheckedChange = onToggleBackupOriginal
                    )
                    SwitchListItem(
                        icon = Icons.Outlined.SubdirectoryArrowRight,
                        title = stringResource(R.string.home_include_subdirectories),
                        checked = processNestedFolders,
                        onCheckedChange = onToggleProcessNestedFolders
                    )
                    SwitchListItem(
                        icon = Icons.Outlined.Layers,
                        title = stringResource(R.string.home_skip_sr_marked),
                        checked = skipSrMarkedInputs,
                        onCheckedChange = onToggleSkipSrMarkedInputs
                    )
                    Spacer(modifier = Modifier.height(Spacing.sm))
                }
            }
        }
    }
}

/** 开关行：整行 toggleable（M3 官方模式），Switch 只作状态指示；禁用时整行降透明。 */
@Composable
private fun SwitchListItem(
    icon: ImageVector,
    title: String,
    checked: Boolean,
    enabled: Boolean = true,
    onCheckedChange: (Boolean) -> Unit
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = 56.dp)
            .alpha(if (enabled) 1f else LockedRowAlpha)
            .toggleable(
                value = checked,
                enabled = enabled,
                role = Role.Switch,
                onValueChange = onCheckedChange
            )
            .padding(horizontal = Spacing.lg, vertical = Spacing.sm),
        verticalAlignment = Alignment.CenterVertically
    ) {
        Icon(
            imageVector = icon,
            contentDescription = null,
            tint = MaterialTheme.colorScheme.onSurfaceVariant
        )
        Column(
            modifier = Modifier
                .weight(1f)
                .padding(start = Spacing.md, end = Spacing.sm)
        ) {
            Text(
                text = title,
                style = MaterialTheme.typography.bodyLarge
            )
        }
        Switch(checked = checked, onCheckedChange = null, enabled = enabled)
    }
}

/** 画质增强开关行：标题 + 紧凑耗时/轮次徽标 + 副标题 + 尾部开关。 */
@Composable
private fun QualityEnhancementSwitchItem(
    title: String,
    subtitle: String,
    costBadge: String,
    checked: Boolean,
    testTag: String,
    onCheckedChange: (Boolean) -> Unit
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = 56.dp)
            .testTag(testTag)
            .toggleable(
                value = checked,
                role = Role.Switch,
                onValueChange = onCheckedChange
            )
            .padding(horizontal = Spacing.lg, vertical = Spacing.sm),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
    ) {
        Column(modifier = Modifier.weight(1f)) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
            ) {
                Text(
                    text = title,
                    style = MaterialTheme.typography.bodyLarge
                )
                RuntimeCostBadge(text = costBadge)
            }
            Text(
                text = subtitle,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
        Switch(checked = checked, onCheckedChange = null)
    }
}

@Composable
private fun RuntimeCostBadge(text: String) {
    val badgeStyle = if (text.any { it.code > 0x7F }) {
        MaterialTheme.typography.labelSmall
    } else {
        MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace)
    }
    Surface(
        shape = MaterialTheme.shapes.extraSmall,
        color = MaterialTheme.colorScheme.secondaryContainer,
        contentColor = MaterialTheme.colorScheme.onSecondaryContainer
    ) {
        Text(
            text = text,
            style = badgeStyle,
            maxLines = 1,
            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp)
        )
    }
}

/** M3 禁用态内容透明度：冲突锁定的行整行降透明，视觉即语义，不写解释文字。 */
private const val LockedRowAlpha = 0.38f

/**
 * 覆盖原图开关可用性：手动选了具体输出格式（非跟随原图）时冲突锁定；
 * 已开启时保持可用，让用户能关回去（也兼容旧版本持久化的冲突组合）。
 */
internal fun overwriteSwitchEnabled(
    outputFormatFollowsOriginal: Boolean,
    overwriteOriginal: Boolean
): Boolean = outputFormatFollowsOriginal || overwriteOriginal

/** 无本地模型且未选中模型时，参数卡模型行转为明确下载引导。 */
internal fun needsModelSetup(
    selectedModel: ModelInfo?,
    hasLocalModels: Boolean
): Boolean = selectedModel == null && !hasLocalModels

private val ScalePresets = listOf(1, 2, 4, 8, 16)
private const val ScaleSliderMin = 1f
private const val ScaleSliderSteps = 29 // 0.5x increments from 1.0x to 16.0x

@Composable
private fun OutputSizeSection(
    selectedModel: ModelInfo?,
    availableScales: List<Int>,
    settings: OutputSizingSettings,
    doubleUpscale: Boolean,
    previewInputSize: Pair<Int, Int>?,
    showLegacyPcSizingWarning: Boolean,
    onPickModelScale: (Int) -> Unit,
    onSelectMode: (OutputSizeMode) -> Unit,
    onSelectScale: (Double) -> Unit,
    onChangeDimensions: (Int, Int) -> Unit,
    onCustomDimInvalidChange: (Boolean) -> Unit = {}
) {
    val nativeScale = selectedModel?.scaleFactor ?: 1
    val effectiveNativeScale = if (doubleUpscale) nativeScale * nativeScale else nativeScale
    val modeCd = stringResource(R.string.config_output_size_mode_cd)

    Column(
        modifier = Modifier
            .fillMaxWidth()
            .padding(horizontal = Spacing.lg)
            .padding(bottom = Spacing.md),
        verticalArrangement = Arrangement.spacedBy(Spacing.sm)
    ) {
        SingleChoiceSegmentedButtonRow(
            modifier = Modifier
                .fillMaxWidth()
                .testTag("param_output_size_mode_row")
                .semantics { contentDescription = modeCd }
        ) {
            SegmentedButton(
                selected = settings.mode == OutputSizeMode.SCALE,
                onClick = {
                    onCustomDimInvalidChange(false)
                    onSelectMode(OutputSizeMode.SCALE)
                },
                icon = { },
                shape = SegmentedButtonDefaults.itemShape(index = 0, count = 2),
                label = {
                    Text(
                        text = stringResource(R.string.config_output_size_mode_scale),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis
                    )
                }
            )
            SegmentedButton(
                selected = settings.mode == OutputSizeMode.CUSTOM_PX,
                onClick = { onSelectMode(OutputSizeMode.CUSTOM_PX) },
                icon = { },
                shape = SegmentedButtonDefaults.itemShape(index = 1, count = 2),
                label = {
                    Text(
                        text = stringResource(R.string.config_output_size_mode_custom_px),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis
                    )
                }
            )
        }

        val dimLimitExceeded: Boolean

        if (settings.mode == OutputSizeMode.SCALE) {
            dimLimitExceeded = false
            val activeScale = if (settings.effectiveOutputScale > 0.0) {
                settings.effectiveOutputScale
            } else {
                effectiveNativeScale.toDouble()
            }
            val scaleLabel = stringResource(R.string.config_label_scale)
            SingleChoiceSegmentedButtonRow(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState())
                    .semantics { contentDescription = scaleLabel }
            ) {
                ScalePresets.forEachIndexed { index, preset ->
                    val isSelected = abs(activeScale - preset.toDouble()) < 1e-6
                    SegmentedButton(
                        selected = isSelected,
                        onClick = {
                            if (availableScales.contains(preset) && selectedModel?.scaleFactor != preset) {
                                onPickModelScale(preset)
                                onSelectScale(0.0)
                            } else if (selectedModel != null && preset == effectiveNativeScale) {
                                onSelectScale(0.0)
                            } else {
                                onSelectScale(preset.toDouble())
                            }
                        },
                        icon = { },
                        shape = SegmentedButtonDefaults.itemShape(
                            index = index,
                            count = ScalePresets.size
                        ),
                        label = {
                            Text(
                                text = stringResource(R.string.config_scale_preset_value, preset),
                                style = ValueMono
                            )
                        }
                    )
                }
            }

            val sliderValue = activeScale.toFloat().coerceIn(ScaleSliderMin, MAX_OUTPUT_SCALE.toFloat())
            val isNativeScale = selectedModel != null &&
                (settings.effectiveOutputScale <= 0.0 || abs(activeScale - effectiveNativeScale.toDouble()) < 1e-6)
            val readoutText = if (isNativeScale) {
                stringResource(R.string.config_scale_native, effectiveNativeScale)
            } else {
                stringResource(R.string.config_scale_custom_value, formatScaleFactor(activeScale))
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
            ) {
                Slider(
                    value = sliderValue,
                    onValueChange = { raw ->
                        val snapped = ((raw * 2f).roundToInt() / 2.0)
                            .coerceIn(ScaleSliderMin.toDouble(), MAX_OUTPUT_SCALE)
                        if (selectedModel != null && abs(snapped - effectiveNativeScale.toDouble()) < 1e-6) {
                            onSelectScale(0.0)
                        } else {
                            onSelectScale(snapped)
                        }
                    },
                    valueRange = ScaleSliderMin..MAX_OUTPUT_SCALE.toFloat(),
                    steps = ScaleSliderSteps,
                    modifier = Modifier
                        .weight(1f)
                        .testTag("param_scale_slider")
                )
                Text(
                    text = readoutText,
                    style = valueStyleFor(readoutText),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1
                )
            }
        } else {
            var widthText by remember {
                mutableStateOf(if (settings.outputWidth > 0) settings.outputWidth.toString() else "")
            }
            var heightText by remember {
                mutableStateOf(if (settings.outputHeight > 0) settings.outputHeight.toString() else "")
            }
            LaunchedEffect(settings.outputWidth) {
                val parsed = widthText.toIntOrNull() ?: 0
                if (parsed != settings.outputWidth && parsed <= MAX_OUTPUT_DIM) {
                    widthText = if (settings.outputWidth > 0) settings.outputWidth.toString() else ""
                }
            }
            LaunchedEffect(settings.outputHeight) {
                val parsed = heightText.toIntOrNull() ?: 0
                if (parsed != settings.outputHeight && parsed <= MAX_OUTPUT_DIM) {
                    heightText = if (settings.outputHeight > 0) settings.outputHeight.toString() else ""
                }
            }

            val parsedWidth = widthText.toIntOrNull() ?: 0
            val parsedHeight = heightText.toIntOrNull() ?: 0
            val widthOverLimit = parsedWidth > MAX_OUTPUT_DIM
            val heightOverLimit = parsedHeight > MAX_OUTPUT_DIM
            dimLimitExceeded = widthOverLimit || heightOverLimit

            val previewForPlaceholders = previewInputSize?.let { (inW, inH) ->
                resolveOutputDimensions(inW, inH, nativeScale, settings, doubleUpscale = doubleUpscale).getOrNull()
            }
            val widthPlaceholder = if (widthText.isEmpty() && settings.outputHeight > 0 && previewForPlaceholders != null) {
                stringResource(R.string.config_output_dim_auto_value, previewForPlaceholders.width)
            } else {
                stringResource(R.string.config_output_dim_auto)
            }
            val heightPlaceholder = if (heightText.isEmpty() && settings.outputWidth > 0 && previewForPlaceholders != null) {
                stringResource(R.string.config_output_dim_auto_value, previewForPlaceholders.height)
            } else {
                stringResource(R.string.config_output_dim_auto)
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(Spacing.md)
            ) {
                OutlinedTextField(
                    value = widthText,
                    onValueChange = { raw ->
                        val digits = raw.filter(Char::isDigit).take(5)
                        widthText = digits
                        val nextW = digits.toIntOrNull() ?: 0
                        onCustomDimInvalidChange(nextW > MAX_OUTPUT_DIM || heightOverLimit)
                        if (nextW <= MAX_OUTPUT_DIM) {
                            onChangeDimensions(nextW, settings.outputHeight)
                        }
                    },
                    modifier = Modifier
                        .weight(1f)
                        .testTag("param_output_width_field"),
                    label = { Text(stringResource(R.string.config_output_width_label)) },
                    placeholder = {
                        Text(
                            text = widthPlaceholder,
                            style = valueStyleFor(widthPlaceholder),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis
                        )
                    },
                    textStyle = ValueMono,
                    singleLine = true,
                    isError = widthOverLimit,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number)
                )
                OutlinedTextField(
                    value = heightText,
                    onValueChange = { raw ->
                        val digits = raw.filter(Char::isDigit).take(5)
                        heightText = digits
                        val nextH = digits.toIntOrNull() ?: 0
                        onCustomDimInvalidChange(widthOverLimit || nextH > MAX_OUTPUT_DIM)
                        if (nextH <= MAX_OUTPUT_DIM) {
                            onChangeDimensions(settings.outputWidth, nextH)
                        }
                    },
                    modifier = Modifier
                        .weight(1f)
                        .testTag("param_output_height_field"),
                    label = { Text(stringResource(R.string.config_output_height_label)) },
                    placeholder = {
                        Text(
                            text = heightPlaceholder,
                            style = valueStyleFor(heightPlaceholder),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis
                        )
                    },
                    textStyle = ValueMono,
                    singleLine = true,
                    isError = heightOverLimit,
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number)
                )
            }
        }

        LaunchedEffect(dimLimitExceeded) {
            onCustomDimInvalidChange(dimLimitExceeded)
        }

        val resolvedPreview = previewInputSize?.let { (inW, inH) ->
            resolveOutputDimensions(inW, inH, nativeScale, settings, doubleUpscale = doubleUpscale)
        }
        when {
            dimLimitExceeded || resolvedPreview?.isFailure == true -> {
                Text(
                    text = stringResource(R.string.config_output_size_limit_error, MAX_OUTPUT_DIM),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.error,
                    modifier = Modifier.testTag("param_output_size_error")
                )
            }
            previewInputSize != null && resolvedPreview?.isSuccess == true -> {
                val resolved = resolvedPreview.getOrThrow()
                Text(
                    text = stringResource(
                        R.string.config_output_size_preview,
                        previewInputSize.first,
                        previewInputSize.second,
                        resolved.width,
                        resolved.height
                    ),
                    style = ValueMono,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.testTag("param_output_size_preview")
                )
            }
        }

        if (showLegacyPcSizingWarning) {
            Text(
                text = stringResource(R.string.config_output_size_legacy_pc_warning),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
                modifier = Modifier.testTag("param_output_size_legacy_pc_warning")
            )
        }
    }
}

private fun formatScaleFactor(scale: Double): String {
    val rounded = scale.roundToInt()
    return if (abs(scale - rounded.toDouble()) < 1e-6) {
        rounded.toString()
    } else {
        String.format(Locale.US, "%.1f", scale)
    }
}
