package io.upix.ui.screens.home

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.Delete
import androidx.compose.material.icons.outlined.DeleteSweep
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.FolderOpen
import androidx.compose.material.icons.outlined.Inbox
import androidx.compose.material.icons.outlined.Pause
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Share
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.ListItem
import androidx.compose.material3.ListItemDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.SwipeToDismissBox
import androidx.compose.material3.SwipeToDismissBoxValue
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.rememberSwipeToDismissBoxState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import io.upix.R
import io.upix.data.model.ProcessingStatus
import io.upix.data.model.ProcessingTask
import io.upix.data.repository.InputSourceSpec
import io.upix.data.repository.PersistedQueueItemStatus
import io.upix.ui.components.runningPhaseLabel
import io.upix.ui.theme.EnterMotionSpec
import io.upix.ui.theme.EnterSizeSpec
import io.upix.ui.theme.LogMonoStyle
import io.upix.ui.theme.Spacing
import io.upix.ui.theme.pressable
import io.upix.ui.theme.rememberSmoothProgress
import io.upix.ui.theme.valueStyleFor
import io.upix.viewmodel.ProcessingQueueItemSummary
import io.upix.viewmodel.ProcessingUiState
import androidx.core.net.toUri
import kotlinx.coroutines.flow.StateFlow

internal fun countPendingQueueItems(queueItems: List<ProcessingQueueItemSummary>): Int {
    return queueItems.count { item -> item.status == PersistedQueueItemStatus.PENDING }
}

internal fun countFailedQueueItems(queueItems: List<ProcessingQueueItemSummary>): Int {
    return queueItems.count { item -> item.status == PersistedQueueItemStatus.FAILED }
}

/**
 * 处理队列 sheet：头部（标题/统计 + 官方 IconButton 家族动作）+ 列表。
 * 列表项 = M3 [ListItem] 承载内容，外层 [SwipeToDismissBox] 左滑移除；
 * 状态用容器色胶囊表达；运行中条目底部进度条优先精确（实时任务进度），
 * 无进度时回退不确定样式。
 */
@Composable
internal fun QueueBottomSheetContent(
    processingUiState: ProcessingUiState,
    taskFlow: StateFlow<ProcessingTask?>? = null,
    onStartBatchQueue: () -> Unit,
    onPauseBatchQueue: () -> Unit,
    onCancelProcessing: () -> Unit,
    onRetryQueuedBatch: (String) -> Unit,
    onRetryQueuedBatchFailedOnly: (String) -> Unit,
    onPreviewQueuedBatchOutput: (String, Int) -> Unit,
    onOpenQueuedBatchOutput: (String) -> Unit,
    onShareQueuedBatchOutput: (String) -> Unit = {},
    onRemoveQueuedBatch: (String) -> Unit,
    onClearBatchQueue: () -> Unit,
    onDismiss: () -> Unit
) {
    val queueItems = processingUiState.queueItems
    val liveTask = if (taskFlow != null) {
        taskFlow.collectAsStateWithLifecycle().value
    } else {
        processingUiState.task
    }
    val pendingQueueCount = remember(queueItems) { countPendingQueueItems(queueItems) }
    val failedQueueCount = remember(queueItems) { countFailedQueueItems(queueItems) }
    // 清空为批量破坏性操作：先弹确认框再执行。
    var showClearConfirm by rememberSaveable { mutableStateOf(false) }

    Column(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = 240.dp, max = 640.dp)
            .padding(horizontal = Spacing.xl),
        verticalArrangement = Arrangement.spacedBy(Spacing.sm)
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(Spacing.xs),
            verticalAlignment = Alignment.CenterVertically
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = stringResource(R.string.queue_sheet_title),
                    style = MaterialTheme.typography.titleMedium
                )
                Text(
                    text = stringResource(
                        R.string.queue_sheet_summary,
                        pendingQueueCount,
                        failedQueueCount
                    ),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            // 启停互斥：同一位置在 播放/暂停 间切换，强调色用 FilledTonal。
            if (processingUiState.isQueueRunning) {
                FilledTonalIconButton(onClick = onPauseBatchQueue) {
                    Icon(
                        imageVector = Icons.Outlined.Pause,
                        contentDescription = stringResource(R.string.queue_pause),
                        modifier = Modifier.size(20.dp)
                    )
                }
            } else {
                FilledTonalIconButton(
                    onClick = onStartBatchQueue,
                    enabled = !processingUiState.isProcessing && pendingQueueCount > 0
                ) {
                    Icon(
                        imageVector = Icons.Outlined.PlayArrow,
                        contentDescription = stringResource(R.string.queue_start),
                        modifier = Modifier.size(20.dp)
                    )
                }
            }
            IconButton(
                onClick = { showClearConfirm = true },
                enabled = queueItems.isNotEmpty()
            ) {
                Icon(
                    imageVector = Icons.Outlined.DeleteSweep,
                    contentDescription = stringResource(R.string.queue_clear),
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(20.dp)
                )
            }
            IconButton(onClick = onDismiss) {
                Icon(
                    imageVector = Icons.Outlined.Close,
                    contentDescription = stringResource(R.string.queue_close_cd),
                    modifier = Modifier.size(20.dp)
                )
            }
        }

        if (queueItems.isEmpty()) {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .heightIn(min = 180.dp),
                contentAlignment = Alignment.Center
            ) {
                Column(
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(Spacing.md)
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Inbox,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.size(24.dp)
                    )
                    Text(
                        text = stringResource(R.string.queue_empty),
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
            }
        } else {
            LazyColumn(
                modifier = Modifier
                    .fillMaxWidth()
                    .weight(1f, fill = false),
                verticalArrangement = Arrangement.spacedBy(Spacing.sm)
            ) {
                itemsIndexed(items = queueItems, key = { _, item -> item.id }) { index, queueItem ->
                    // 运行中条目接上当前任务的实时进度（本地分块/远程 PC 百分比透传）；
                    // 非运行/无进度（如准备/加载模型阶段）回退不确定样式。
                    val runningTask = liveTask
                        ?.takeIf {
                            processingUiState.isProcessing &&
                                queueItem.status == PersistedQueueItemStatus.RUNNING
                        }
                    val isRunningItemCanceling = runningTask?.status == ProcessingStatus.CANCELING ||
                        (queueItem.status == PersistedQueueItemStatus.RUNNING && processingUiState.isCanceling)
                    val runningFraction = if (isRunningItemCanceling) null else runningTask?.progress
                    val runningPhaseCaption = if (isRunningItemCanceling) {
                        stringResource(R.string.progress_status_canceling)
                    } else {
                        runningTask?.let { runningPhaseLabel(it) }
                    }
                    DismissibleQueueItem(
                        index = index,
                        queueItem = queueItem,
                        isProcessing = processingUiState.isProcessing,
                        isCanceling = isRunningItemCanceling,
                        runningProgress = runningFraction,
                        runningPhaseCaption = runningPhaseCaption,
                        modifier = Modifier.animateItem(),
                        onCancelProcessing = onCancelProcessing,
                        onRetryQueuedBatch = onRetryQueuedBatch,
                        onRetryQueuedBatchFailedOnly = onRetryQueuedBatchFailedOnly,
                        onPreviewQueuedBatchOutput = onPreviewQueuedBatchOutput,
                        onOpenQueuedBatchOutput = onOpenQueuedBatchOutput,
                        onShareQueuedBatchOutput = onShareQueuedBatchOutput,
                        onRemoveQueuedBatch = onRemoveQueuedBatch
                    )
                }
            }
        }

        Spacer(modifier = Modifier.height(Spacing.lg))
    }

    if (showClearConfirm) {
        AlertDialog(
            onDismissRequest = { showClearConfirm = false },
            title = { Text(stringResource(R.string.queue_clear_confirm_title)) },
            text = {
                Text(
                    pluralStringResource(
                        R.plurals.queue_clear_confirm_body,
                        queueItems.size,
                        queueItems.size
                    )
                )
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        showClearConfirm = false
                        onClearBatchQueue()
                    }
                ) {
                    Text(stringResource(R.string.common_confirm))
                }
            },
            dismissButton = {
                TextButton(onClick = { showClearConfirm = false }) {
                    Text(stringResource(R.string.common_cancel))
                }
            }
        )
    }
}

/** 左滑移除包装：背景为 errorContainer + 删除图标；运行中禁止滑动。 */
@Composable
private fun DismissibleQueueItem(
    index: Int,
    queueItem: ProcessingQueueItemSummary,
    isProcessing: Boolean,
    isCanceling: Boolean,
    runningProgress: Float?,
    runningPhaseCaption: String?,
    modifier: Modifier = Modifier,
    onCancelProcessing: () -> Unit,
    onRetryQueuedBatch: (String) -> Unit,
    onRetryQueuedBatchFailedOnly: (String) -> Unit,
    onPreviewQueuedBatchOutput: (String, Int) -> Unit,
    onOpenQueuedBatchOutput: (String) -> Unit,
    onShareQueuedBatchOutput: (String) -> Unit,
    onRemoveQueuedBatch: (String) -> Unit
) {
    val canRemove = queueItem.status != PersistedQueueItemStatus.RUNNING
    val dismissState = rememberSwipeToDismissBoxState()

    SwipeToDismissBox(
        state = dismissState,
        modifier = modifier,
        enableDismissFromStartToEnd = false,
        enableDismissFromEndToStart = canRemove,
        onDismiss = { direction ->
            if (direction == SwipeToDismissBoxValue.EndToStart && canRemove) {
                onRemoveQueuedBatch(queueItem.id)
            }
        },
        backgroundContent = {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .clip(MaterialTheme.shapes.medium)
                    .background(MaterialTheme.colorScheme.errorContainer),
                contentAlignment = Alignment.CenterEnd
            ) {
                Icon(
                    imageVector = Icons.Outlined.Delete,
                    contentDescription = stringResource(R.string.queue_remove),
                    tint = MaterialTheme.colorScheme.onErrorContainer,
                    modifier = Modifier
                        .padding(end = Spacing.lg)
                        .size(24.dp)
                )
            }
        }
    ) {
        QueueItemCard(
            index = index,
            queueItem = queueItem,
            isProcessing = isProcessing,
            isCanceling = isCanceling,
            runningProgress = runningProgress,
            runningPhaseCaption = runningPhaseCaption,
            onCancelProcessing = onCancelProcessing,
            onRetryQueuedBatch = onRetryQueuedBatch,
            onRetryQueuedBatchFailedOnly = onRetryQueuedBatchFailedOnly,
            onPreviewQueuedBatchOutput = onPreviewQueuedBatchOutput,
            onOpenQueuedBatchOutput = onOpenQueuedBatchOutput,
            onShareQueuedBatchOutput = onShareQueuedBatchOutput
        )
    }
}

@Composable
private fun QueueItemCard(
    index: Int,
    queueItem: ProcessingQueueItemSummary,
    isProcessing: Boolean,
    isCanceling: Boolean,
    runningProgress: Float?,
    runningPhaseCaption: String?,
    onCancelProcessing: () -> Unit,
    onRetryQueuedBatch: (String) -> Unit,
    onRetryQueuedBatchFailedOnly: (String) -> Unit,
    onPreviewQueuedBatchOutput: (String, Int) -> Unit,
    onOpenQueuedBatchOutput: (String) -> Unit,
    onShareQueuedBatchOutput: (String) -> Unit
) {
    val outputUris = queueItem.resolvedOutputUris
    val canOpenOutput = queueItem.status == PersistedQueueItemStatus.COMPLETED &&
        outputUris.isNotEmpty()
    val isMultiOutput = canOpenOutput && outputUris.size > 1
    var outputsExpanded by remember(queueItem.id) { mutableStateOf(false) }
    val isFailed = queueItem.status == PersistedQueueItemStatus.FAILED
    val isRunning = queueItem.status == PersistedQueueItemStatus.RUNNING
    val unnamedInputLabel = stringResource(R.string.queue_unnamed_input)
    // Decoding a (possibly multi-source) spec parses JSON and URIs; only
    // recompute when the source itself changes, not on every recomposition.
    val sourceLabel = remember(queueItem.source, unnamedInputLabel) {
        inputSourceLabel(queueItem.source, unnamedInputLabel)
    }
    // Allocation summary resolves 5-6 string resources and formats them;
    // resolve the resources outside remember, then cache the assembled string
    // keyed on the item fields + resolved labels.
    val allocationSummary = rememberAllocationSummary(queueItem)
    val errorText = queueItem.lastErrorMessage

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            // clip 必须在 pressable 之前：pressable 的涟漪不受 Surface shape 裁剪，
            // 不裁剪会在圆角卡上画出方形涟漪（视觉不和谐）。
            .clip(MaterialTheme.shapes.medium)
            // 点卡片本体 = 应用内预览输出图；外部分享/打开走行尾 FolderOpen 图标。
            .pressable(enabled = canOpenOutput) { onPreviewQueuedBatchOutput(queueItem.id, 0) },
        shape = MaterialTheme.shapes.medium,
        color = MaterialTheme.colorScheme.surfaceContainerLowest
    ) {
        Column {
            ListItem(
                leadingContent = { QueueItemThumbnail(source = queueItem.source) },
                supportingContent = {
                    Column(verticalArrangement = Arrangement.spacedBy(Spacing.xs)) {
                        if (queueItem.modelName.isNotBlank()) {
                            QueueModelBadge(modelName = queueItem.modelName)
                        }
                        Text(
                            text = stringResource(R.string.queue_allocation_label, allocationSummary),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis
                        )
                        if (isRunning && !runningPhaseCaption.isNullOrBlank()) {
                            Text(
                                text = runningPhaseCaption,
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.primary,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis
                            )
                        }
                        if (isFailed && !errorText.isNullOrBlank()) {
                            Text(
                                text = errorText,
                                style = MaterialTheme.typography.labelSmall,
                                color = MaterialTheme.colorScheme.error,
                                maxLines = 2,
                                overflow = TextOverflow.Ellipsis
                            )
                        }
                    }
                },
                trailingContent = { QueueStatusPill(status = queueItem.status) },
                colors = ListItemDefaults.colors(containerColor = Color.Transparent)
            ) {
                Text(
                    text = "#${index + 1} $sourceLabel",
                    style = valueStyleFor(sourceLabel),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis
                )
            }

            if (isFailed || canOpenOutput) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(start = Spacing.md, end = Spacing.sm, bottom = Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    if (isFailed) {
                        TextButton(
                            onClick = { onRetryQueuedBatchFailedOnly(queueItem.id) },
                            enabled = !isProcessing,
                            contentPadding = PaddingValues(horizontal = Spacing.sm)
                        ) {
                            Text(
                                text = stringResource(R.string.queue_retry_failed_only),
                                style = MaterialTheme.typography.labelMedium
                            )
                        }
                    }
                    if (isMultiOutput) {
                        TextButton(
                            onClick = { outputsExpanded = !outputsExpanded },
                            contentPadding = PaddingValues(horizontal = Spacing.sm)
                        ) {
                            Text(
                                text = pluralStringResource(
                                    R.plurals.queue_outputs_count_toggle,
                                    outputUris.size,
                                    outputUris.size
                                ),
                                style = MaterialTheme.typography.labelMedium
                            )
                            Spacer(modifier = Modifier.width(Spacing.xs))
                            Icon(
                                imageVector = if (outputsExpanded) {
                                    Icons.Outlined.ExpandLess
                                } else {
                                    Icons.Outlined.ExpandMore
                                },
                                contentDescription = stringResource(
                                    if (outputsExpanded) R.string.common_collapse else R.string.common_expand
                                ),
                                modifier = Modifier.size(16.dp)
                            )
                        }
                    }
                    Spacer(modifier = Modifier.weight(1f))
                    if (isFailed) {
                        QueueItemAction(
                            iconVector = Icons.Outlined.Refresh,
                            contentDescriptionRes = R.string.common_retry,
                            onClick = { onRetryQueuedBatch(queueItem.id) },
                            enabled = !isProcessing
                        )
                    }
                    if (canOpenOutput) {
                        QueueItemAction(
                            iconVector = Icons.Outlined.Share,
                            contentDescriptionRes = if (isMultiOutput) {
                                R.string.home_outcome_share_all
                            } else {
                                R.string.queue_share_output
                            },
                            onClick = { onShareQueuedBatchOutput(queueItem.id) }
                        )
                        QueueItemAction(
                            iconVector = Icons.Outlined.FolderOpen,
                            contentDescriptionRes = R.string.queue_open_output,
                            onClick = { onOpenQueuedBatchOutput(queueItem.id) }
                        )
                    }
                }
            }

            AnimatedVisibility(
                visible = isMultiOutput && outputsExpanded,
                enter = fadeIn(EnterMotionSpec) + expandVertically(EnterSizeSpec),
                exit = shrinkVertically(EnterSizeSpec) + fadeOut(EnterMotionSpec)
            ) {
                LazyRow(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(start = Spacing.md, end = Spacing.md, bottom = Spacing.sm),
                    horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
                ) {
                    itemsIndexed(
                        items = outputUris,
                        key = { outputIndex, uri -> "$outputIndex:$uri" }
                    ) { outputIndex, uri ->
                        OutputGalleryThumbnailTile(
                            source = uri,
                            index = outputIndex,
                            total = outputUris.size,
                            size = 64.dp,
                            onClick = { onPreviewQueuedBatchOutput(queueItem.id, outputIndex) }
                        )
                    }
                }
            }

            if (isRunning) {
                // 取消入口在处理队列内：终止当前运行中的批次。
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(start = Spacing.md, end = Spacing.sm, bottom = Spacing.xs),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Spacer(modifier = Modifier.weight(1f))
                    QueueItemAction(
                        iconVector = Icons.Outlined.Close,
                        contentDescriptionRes = if (isCanceling) {
                            R.string.progress_status_canceling
                        } else {
                            R.string.queue_cancel
                        },
                        onClick = onCancelProcessing,
                        enabled = !isCanceling
                    )
                }
            }

            // 运行中条目底部进度条：有实时进度（远程 PC 百分比透传）走精确
            // 进度，否则回退不确定样式；出现/收起做 fade + 纵向展开。
            AnimatedVisibility(
                visible = isRunning,
                enter = fadeIn(EnterMotionSpec) + expandVertically(EnterSizeSpec),
                exit = shrinkVertically(EnterSizeSpec) + fadeOut(EnterMotionSpec)
            ) {
                val fraction = runningProgress
                if (fraction != null) {
                    val smooth = rememberSmoothProgress(fraction)
                    LinearProgressIndicator(
                        progress = { smooth.value },
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(2.dp)
                    )
                } else {
                    LinearProgressIndicator(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(2.dp)
                    )
                }
            }
        }
    }
}

@Composable
private fun QueueItemAction(
    iconVector: ImageVector,
    contentDescriptionRes: Int,
    onClick: () -> Unit,
    enabled: Boolean = true
) {
    // 不覆盖尺寸：IconButton 默认保证 48dp 最小触控目标（MD3 无障碍要求）。
    IconButton(onClick = onClick, enabled = enabled) {
        Icon(
            imageVector = iconVector,
            contentDescription = stringResource(contentDescriptionRes),
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(18.dp)
        )
    }
}

/** 队列批次模型徽标：中性容器色 + hairline 描边，等宽单行截断，避免占用 primary 强调色。 */
@Composable
private fun QueueModelBadge(modelName: String) {
    val textStyle = if (modelName.any { it.code > 0x7F }) {
        MaterialTheme.typography.bodySmall
    } else {
        LogMonoStyle
    }
    Surface(
        shape = MaterialTheme.shapes.extraSmall,
        color = MaterialTheme.colorScheme.surfaceContainer,
        contentColor = MaterialTheme.colorScheme.onSurfaceVariant,
        border = BorderStroke(0.5.dp, MaterialTheme.colorScheme.outlineVariant)
    ) {
        Text(
            text = modelName,
            style = textStyle,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
            modifier = Modifier.padding(horizontal = Spacing.sm, vertical = 2.dp)
        )
    }
}

/** 状态胶囊：M3 容器色角色（中性=variant / 运行=primary / 完成=secondary / 失败=error）。 */
@Composable
private fun QueueStatusPill(status: PersistedQueueItemStatus) {
    val containerColor: Color
    val contentColor: Color
    val labelRes: Int
    when (status) {
        PersistedQueueItemStatus.PENDING -> {
            containerColor = MaterialTheme.colorScheme.surfaceVariant
            contentColor = MaterialTheme.colorScheme.onSurfaceVariant
            labelRes = R.string.queue_status_pending
        }
        PersistedQueueItemStatus.RUNNING -> {
            containerColor = MaterialTheme.colorScheme.primaryContainer
            contentColor = MaterialTheme.colorScheme.onPrimaryContainer
            labelRes = R.string.common_status_processing
        }
        PersistedQueueItemStatus.COMPLETED -> {
            containerColor = MaterialTheme.colorScheme.secondaryContainer
            contentColor = MaterialTheme.colorScheme.onSecondaryContainer
            labelRes = R.string.common_status_completed
        }
        PersistedQueueItemStatus.FAILED -> {
            containerColor = MaterialTheme.colorScheme.errorContainer
            contentColor = MaterialTheme.colorScheme.onErrorContainer
            labelRes = R.string.common_status_failed
        }
    }
    Surface(shape = CircleShape, color = containerColor, contentColor = contentColor) {
        Text(
            text = stringResource(labelRes),
            style = MaterialTheme.typography.labelSmall,
            modifier = Modifier.padding(horizontal = Spacing.sm, vertical = Spacing.xs)
        )
    }
}

/** 队列行头图：回落态刻意保持透明底（列表行内不铺常驻井，与舞台瓦片不同）。 */
@Composable
private fun QueueItemThumbnail(source: String) {
    ThumbnailCell(
        source = source,
        size = 48.dp,
        persistentWell = false
    ) {
        Text(
            text = stringResource(R.string.queue_no_image),
            style = MaterialTheme.typography.labelSmall
        )
    }
}

/**
 * allocation summary 缓存：stringResource 只能在 composable 上下文调用，
 * 因此先在 remember 外解析全部资源串，再用纯函数拼接并按 item 字段缓存，
 * 避免每次重组重复 5-6 次资源查找 + 格式化。
 */
@Composable
private fun rememberAllocationSummary(item: ProcessingQueueItemSummary): String {
    val modeDistributed = stringResource(R.string.queue_mode_distributed)
    val modeStandalone = stringResource(R.string.queue_mode_standalone)
    val expected = item.expectedItems?.let { count ->
        pluralStringResource(R.plurals.queue_expected_count, count, count)
    } ?: stringResource(R.string.queue_expected_pending)
    val overwriteOriginalLabel = stringResource(R.string.common_overwrite_original)
    val writeToOutputLabel = stringResource(R.string.queue_write_to_output)
    val backupSuffixLabel = stringResource(R.string.queue_backup_suffix)
    val summaryPattern = stringResource(R.string.queue_allocation_summary)
    return remember(
        item.distributedMode,
        item.overwriteOriginal,
        item.backupOriginal,
        modeDistributed,
        modeStandalone,
        expected,
        overwriteOriginalLabel,
        writeToOutputLabel,
        backupSuffixLabel,
        summaryPattern
    ) {
        val mode = if (item.distributedMode) modeDistributed else modeStandalone
        val overwrite = if (item.overwriteOriginal) overwriteOriginalLabel else writeToOutputLabel
        val backup = if (item.overwriteOriginal && item.backupOriginal) backupSuffixLabel else ""
        String.format(summaryPattern, mode, expected, overwrite, backup)
    }
}

private fun inputSourceLabel(source: String, unnamedInputLabel: String): String {
    if (source.isBlank()) {
        return unnamedInputLabel
    }
    val decodedSources = InputSourceSpec.decode(source).orEmpty()
    if (decodedSources.isNotEmpty()) {
        val firstLabel = inputSourceLabel(decodedSources.first(), unnamedInputLabel)
        val remainingCount = decodedSources.size - 1
        return if (remainingCount > 0) "$firstLabel +$remainingCount" else firstLabel
    }
    val parsedUri = runCatching { source.toUri() }.getOrNull()
    val lastSegment = parsedUri?.lastPathSegment
    if (!lastSegment.isNullOrBlank()) {
        return lastSegment
    }
    val fallback = source.substringAfterLast('/', source)
    return if (fallback.isBlank()) source else fallback
}
