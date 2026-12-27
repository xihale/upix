package io.upix.ui.screens.home

import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.CloudDownload
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import io.upix.R
import io.upix.data.model.ModelInfo
import io.upix.data.model.classifyModelScene
import io.upix.ui.components.ModelFamilyEmptyCard
import io.upix.ui.components.ModelFamilyList
import io.upix.ui.components.ModelListRow
import io.upix.ui.components.ModelSceneBadge
import io.upix.ui.components.SheetHeaderRow
import io.upix.ui.components.UpixModalBottomSheet
import io.upix.ui.components.formatSizeBytes
import io.upix.ui.components.groupModelsByFamily
import io.upix.ui.theme.Spacing
import io.upix.ui.theme.valueStyleFor

/**
 * 模型选择 sheet：目录涨到 18 个后平铺单选行放不下也难读，改为按家族分组
 * （SectionHeader + 分组卡，分组与行基座见 components/ModelFamily.kt）。
 * 选中行 = surfaceContainerHighest 圆角染色 + 前置勾，纯中性色（primary
 * 使用白名单不含列表选中指示）。列表区约七成窗口高封顶后纵向滚动。
 */
@Composable
internal fun ModelPickerSheet(
    models: List<ModelInfo>,
    selectedModelName: String?,
    onDismiss: () -> Unit,
    onSelectModel: (ModelInfo) -> Unit,
    onOpenDownload: () -> Unit,
    onOpenHelp: () -> Unit = {}
) {
    val groups = remember(models) { groupModelsByFamily(models) }
    UpixModalBottomSheet(onDismissRequest = onDismiss) {
        SheetHeaderRow(title = stringResource(R.string.home_select_model_sheet_title)) {
            // 右上角下载入口：带文案的 Download 操作，直达远程模型下载 sheet。
            TextButton(onClick = onOpenDownload) {
                Icon(
                    imageVector = Icons.Outlined.CloudDownload,
                    contentDescription = null,
                    modifier = Modifier.size(18.dp)
                )
                Spacer(modifier = Modifier.width(Spacing.xs))
                Text(text = stringResource(R.string.models_download))
            }
        }
        ModelFamilyList(
            groups = groups,
            itemKey = { it.name },
            stateKey = "empty",
            stateContent = if (groups.isEmpty()) {
                {
                    ModelFamilyEmptyCard(
                        text = stringResource(R.string.model_picker_empty_title),
                        description = stringResource(R.string.model_picker_empty_description),
                        actionLabel = stringResource(R.string.models_remote_title),
                        onAction = onOpenDownload
                    )
                }
            } else {
                null
            }
        ) { entry ->
            val sizeText = remember(entry.value.totalSize) {
                formatSizeBytes(entry.value.totalSize)
            }
            val scene = remember(entry.value.name) {
                classifyModelScene(entry.value.name)
            }
            ModelListRow(
                label = entry.label,
                isSelected = entry.value.name == selectedModelName,
                onClick = {
                    onSelectModel(entry.value)
                    onDismiss()
                },
                badge = { ModelSceneBadge(scene) },
                trailing = {
                    Text(
                        text = sizeText,
                        style = valueStyleFor(sizeText),
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            )
        }
        // 底部固定的指南入口：列表再长也始终可见，目录涨到 27 个后的选型兜底。
        TextButton(
            onClick = onOpenHelp,
            colors = ButtonDefaults.textButtonColors(
                contentColor = MaterialTheme.colorScheme.onSurfaceVariant
            ),
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = Spacing.xl)
                .padding(bottom = Spacing.md)
        ) {
            Text(text = stringResource(R.string.home_model_picker_help))
        }
    }
}
