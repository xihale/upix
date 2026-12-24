package io.upix.ui.components

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.CloudDownload
import androidx.compose.material.icons.outlined.CloudOff
import androidx.compose.material.icons.outlined.ErrorOutline
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material3.Button
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.ModalBottomSheet
import androidx.compose.material3.SegmentedButton
import androidx.compose.material3.SegmentedButtonDefaults
import androidx.compose.material3.SheetValue
import androidx.compose.material3.SingleChoiceSegmentedButtonRow
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.rememberBottomSheetState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalWindowInfo
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import io.upix.R
import io.upix.data.model.RemoteModel
import io.upix.data.model.classifyModelScene
import io.upix.data.repository.ModelSource
import io.upix.ui.theme.Spacing
import io.upix.ui.theme.rememberSmoothProgress
import io.upix.ui.theme.valueStyleFor
import io.upix.viewmodel.RemoteModelDownloadState

/**
 * 远程模型下载 sheet：列出多源模型发布目录中的模型，按家族分组
 * （与模型选择 sheet 同一语言），支持切换镜像源（HF-Mirror / Hugging Face / GitHub）、
 * 逐个下载（进度条）、取消与失败重试。
 * 行状态全部收进行内：未安装=容量+下载钮；下载中=进度条+取消；失败=错误
 * 行+重试；已安装=弱色「已安装」徽标。§9.10：picker/queue 类走
 * ModalBottomSheet，不再用 AlertDialog。
 */
@Composable
@OptIn(ExperimentalMaterial3Api::class)
fun RemoteModelsSheet(
    remoteModels: List<RemoteModel>,
    installedModelNames: Set<String>,
    downloads: Map<String, RemoteModelDownloadState>,
    isLoading: Boolean,
    errorMessage: String?,
    onRefresh: () -> Unit,
    onDownload: (RemoteModel) -> Unit,
    onDismiss: () -> Unit,
    selectedSource: ModelSource = ModelSource.defaultForLocale(),
    onSelectSource: (ModelSource) -> Unit = {},
    onDismissError: (String) -> Unit = {},
    onCancelDownload: (String) -> Unit = {}
) {
    ModalBottomSheet(
        onDismissRequest = onDismiss,
        sheetState = rememberBottomSheetState(
            initialValue = SheetValue.Hidden,
            enabledValues = setOf(SheetValue.Hidden, SheetValue.Expanded)
        ),
        shape = MaterialTheme.shapes.extraLarge,
        containerColor = MaterialTheme.colorScheme.surface,
        scrimColor = MaterialTheme.colorScheme.scrim.copy(alpha = 0.18f)
    ) {
        RemoteModelsSheetContent(
            remoteModels = remoteModels,
            installedModelNames = installedModelNames,
            downloads = downloads,
            isLoading = isLoading,
            errorMessage = errorMessage,
            onRefresh = onRefresh,
            onDownload = onDownload,
            selectedSource = selectedSource,
            onSelectSource = onSelectSource,
            onDismissError = onDismissError,
            onCancelDownload = onCancelDownload
        )
    }
}

@Composable
internal fun RemoteModelsSheetContent(
    remoteModels: List<RemoteModel>,
    installedModelNames: Set<String>,
    downloads: Map<String, RemoteModelDownloadState>,
    isLoading: Boolean,
    errorMessage: String?,
    onRefresh: () -> Unit,
    onDownload: (RemoteModel) -> Unit,
    selectedSource: ModelSource = ModelSource.defaultForLocale(),
    onSelectSource: (ModelSource) -> Unit = {},
    onDismissError: (String) -> Unit = {},
    onCancelDownload: (String) -> Unit = {}
) {
    val groups = remember(remoteModels) { groupByFamilyPrefix(remoteModels) { it.name } }
    Column(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(start = Spacing.xl, end = Spacing.sm),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically
        ) {
            Text(
                text = stringResource(R.string.models_remote_title),
                style = MaterialTheme.typography.titleMedium,
                modifier = Modifier.padding(vertical = Spacing.sm)
            )
            // 加载中不用 spinner 整个替换刷新钮（避免同一位置控件跳变）：
            // 刷新钮常驻、加载时禁用，忙碌指示器并列展示在左侧；
            // 20dp 占位常驻，避免忙碌指示器出现/消失时标题行高度跳变。
            Row(verticalAlignment = Alignment.CenterVertically) {
                Box(modifier = Modifier.size(20.dp)) {
                    if (isLoading) {
                        BusyIndicator()
                    }
                }
                IconButton(onClick = onRefresh, enabled = !isLoading) {
                    Icon(
                        imageVector = Icons.Outlined.Refresh,
                        contentDescription = stringResource(R.string.models_refresh)
                    )
                }
            }
        }
        ModelSourceSelector(
            selectedSource = selectedSource,
            onSelectSource = onSelectSource,
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = Spacing.xl)
                .padding(bottom = Spacing.md)
        )
        if (remoteModels.isNotEmpty() && errorMessage != null) {
            Surface(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = Spacing.xl)
                    .padding(bottom = Spacing.md),
                shape = MaterialTheme.shapes.small,
                color = MaterialTheme.colorScheme.errorContainer,
                contentColor = MaterialTheme.colorScheme.onErrorContainer
            ) {
                Row(
                    modifier = Modifier.padding(horizontal = Spacing.md, vertical = Spacing.sm),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
                ) {
                    Icon(
                        imageVector = Icons.Outlined.ErrorOutline,
                        contentDescription = null,
                        modifier = Modifier.size(18.dp)
                    )
                    Text(
                        text = errorMessage,
                        style = MaterialTheme.typography.bodySmall,
                        modifier = Modifier.weight(1f)
                    )
                }
            }
        }
        // 分组列表限高约七成窗口，与模型选择 sheet 一致。
        val listMaxHeight = with(LocalDensity.current) {
            (LocalWindowInfo.current.containerSize.height * 0.7f).toDp()
        }
        LazyColumn(
            modifier = Modifier
                .fillMaxWidth()
                .heightIn(max = listMaxHeight),
            contentPadding = PaddingValues(
                start = Spacing.xl,
                end = Spacing.xl,
                bottom = Spacing.xl
            ),
            verticalArrangement = Arrangement.spacedBy(Spacing.md)
        ) {
            when {
                remoteModels.isEmpty() && isLoading -> item(key = "loading") {
                    Text(
                        text = stringResource(R.string.models_remote_loading),
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.padding(vertical = Spacing.lg)
                    )
                }

                remoteModels.isEmpty() && errorMessage != null -> item(key = "error") {
                    RemoteCatalogErrorCard(
                        message = errorMessage,
                        onRetry = onRefresh
                    )
                }

                remoteModels.isEmpty() -> item(key = "empty") {
                    ModelFamilyEmptyCard(
                        text = stringResource(R.string.models_remote_empty)
                    )
                }

                else -> items(
                    items = groups,
                    key = { group ->
                        group.label ?: "__ungrouped__${group.items.firstOrNull()?.value?.name.orEmpty()}"
                    }
                ) { group ->
                    Column(verticalArrangement = Arrangement.spacedBy(Spacing.sm)) {
                        if (group.label != null) {
                            SectionHeader(text = group.label)
                        }
                        ModelFamilyCard {
                            group.items.forEach { entry ->
                                RemoteModelRow(
                                    model = entry.value,
                                    label = entry.label,
                                    installed = entry.value.name in installedModelNames,
                                    downloadState = downloads[entry.value.name],
                                    onDownload = onDownload,
                                    onDismissError = onDismissError,
                                    onCancelDownload = onCancelDownload
                                )
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun RemoteCatalogErrorCard(
    message: String,
    onRetry: () -> Unit
) {
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = MaterialTheme.shapes.medium,
        color = MaterialTheme.colorScheme.surfaceContainerHigh
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(Spacing.xl),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(Spacing.sm)
        ) {
            Box(
                modifier = Modifier
                    .size(56.dp)
                    .background(
                        color = MaterialTheme.colorScheme.errorContainer,
                        shape = CircleShape
                    ),
                contentAlignment = Alignment.Center
            ) {
                Icon(
                    imageVector = Icons.Outlined.CloudOff,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onErrorContainer,
                    modifier = Modifier.size(28.dp)
                )
            }
            Text(
                text = stringResource(R.string.models_remote_error_title),
                style = MaterialTheme.typography.titleMedium,
                color = MaterialTheme.colorScheme.onSurface,
                textAlign = TextAlign.Center,
                modifier = Modifier.padding(top = Spacing.sm)
            )
            Text(
                text = message,
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                textAlign = TextAlign.Center
            )
            Button(
                onClick = onRetry,
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(top = Spacing.md)
                    .heightIn(min = 48.dp)
            ) {
                Icon(
                    imageVector = Icons.Outlined.Refresh,
                    contentDescription = null,
                    modifier = Modifier.size(20.dp)
                )
                Spacer(modifier = Modifier.width(Spacing.sm))
                Text(text = stringResource(R.string.models_remote_retry))
            }
        }
    }
}

@Composable
private fun RemoteModelRow(
    model: RemoteModel,
    label: String,
    installed: Boolean,
    downloadState: RemoteModelDownloadState?,
    onDownload: (RemoteModel) -> Unit,
    onDismissError: (String) -> Unit,
    onCancelDownload: (String) -> Unit
) {
    // 就地接住可空态：supporting/trailing 闭包里直接用这个局部 val 保住 smart cast。
    val state = downloadState
    val sizeText = remember(model.sizeBytes) { formatSizeBytes(model.sizeBytes) }
    val scene = remember(model.name) { classifyModelScene(model.name) }
    ModelListRow(
        label = label,
        badge = { ModelSceneBadge(scene) },
        supporting = when {
            state != null && !state.failed && state.indeterminate -> {
                // 总大小未知（如服务端不返回 Content-Length）：不确定进度 + 已下载字节提示。
                {
                    Column(verticalArrangement = Arrangement.spacedBy(Spacing.xs)) {
                        LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                        Text(
                            text = stringResource(
                                R.string.download_downloaded_bytes,
                                formatSizeBytes(state.downloadedBytes)
                            ),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                    }
                }
            }

            state != null && !state.failed -> {
                {
                    val animatedProgress = rememberSmoothProgress(state.progress)
                    LinearProgressIndicator(
                        progress = { animatedProgress.value },
                        modifier = Modifier.fillMaxWidth()
                    )
                }
            }

            state != null && state.failed && state.errorMessage != null -> {
                {
                    Text(
                        text = state.errorMessage,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error
                    )
                }
            }

            else -> null
        },
        trailing = {
            when {
                installed -> Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
                ) {
                    Text(
                        text = sizeText,
                        style = valueStyleFor(sizeText),
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                    Text(
                        text = stringResource(R.string.models_remote_installed),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }

                state != null && !state.failed -> TextButton(onClick = { onCancelDownload(model.name) }) {
                    Text(
                        text = stringResource(R.string.models_download_cancel),
                        style = MaterialTheme.typography.labelMedium
                    )
                }

                state != null && state.failed -> TextButton(
                    onClick = {
                        onDismissError(model.name)
                        onDownload(model)
                    }
                ) {
                    Text(
                        text = stringResource(R.string.models_remote_retry),
                        style = MaterialTheme.typography.labelMedium
                    )
                }

                else -> Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
                ) {
                    Text(
                        text = sizeText,
                        style = valueStyleFor(sizeText),
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                    IconButton(onClick = { onDownload(model) }) {
                        Icon(
                            imageVector = Icons.Outlined.CloudDownload,
                            contentDescription = stringResource(R.string.models_download)
                        )
                    }
                }
            }
        }
    )
}

@Composable
private fun ModelSourceSelector(
    selectedSource: ModelSource,
    onSelectSource: (ModelSource) -> Unit,
    modifier: Modifier = Modifier
) {
    val sources = remember {
        listOf(
            ModelSource.HF_MIRROR to R.string.models_remote_source_hf_mirror,
            ModelSource.HUGGING_FACE to R.string.models_remote_source_hf,
            ModelSource.GITHUB to R.string.models_remote_source_github
        )
    }
    val selectorCd = stringResource(R.string.models_remote_source_cd)
    Column(
        modifier = modifier,
        verticalArrangement = Arrangement.spacedBy(Spacing.xs)
    ) {
        SingleChoiceSegmentedButtonRow(
            modifier = Modifier
                .fillMaxWidth()
                .semantics { contentDescription = selectorCd }
        ) {
            sources.forEachIndexed { index, (source, labelRes) ->
                val selected = source == selectedSource
                SegmentedButton(
                    selected = selected,
                    onClick = { onSelectSource(source) },
                    shape = SegmentedButtonDefaults.itemShape(index = index, count = sources.size),
                    icon = { SegmentedButtonDefaults.Icon(active = selected) }
                ) {
                    Text(
                        text = stringResource(labelRes),
                        style = MaterialTheme.typography.labelMedium,
                        maxLines = 1,
                        softWrap = false,
                        overflow = TextOverflow.Ellipsis
                    )
                }
            }
        }
        Text(
            text = stringResource(R.string.models_remote_source_fallback_hint),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.padding(horizontal = Spacing.xs)
        )
    }
}
