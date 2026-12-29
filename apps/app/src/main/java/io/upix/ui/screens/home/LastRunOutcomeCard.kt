package io.upix.ui.screens.home

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.DeviceThermostat
import androidx.compose.material.icons.outlined.ErrorOutline
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.PlayArrow
import androidx.compose.material.icons.outlined.Refresh
import androidx.compose.material.icons.outlined.Share
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import io.upix.R
import io.upix.data.model.ProcessingStatus
import io.upix.ui.theme.Spacing
import io.upix.viewmodel.LastRunOutcome

/**
 * 主页行内结果卡：在 ImageStage 与 ParameterCard 之间持久展示最近一次前台处理的
 * 完成、部分完成或失败摘要，直到用户忽略或启动新一轮处理。
 *
 * 严格遵循 Material 3 Expressive 令牌规范：完成卡用 `surfaceContainer`，部分完成卡用
 * `tertiaryContainer`，失败卡用 `errorContainer`，统一 `MaterialTheme.shapes.medium`，无投影。
 */
@Composable
internal fun LastRunOutcomeCard(
    outcome: LastRunOutcome,
    isRetryFailedOnly: Boolean = false,
    onPreview: (Int) -> Unit,
    onShare: () -> Unit,
    onOpenOutput: () -> Unit,
    onRetry: () -> Unit,
    onResume: () -> Unit = {},
    onDismiss: () -> Unit
) {
    when (outcome.status) {
        ProcessingStatus.COMPLETED -> CompletedOutcomeCard(
            outcome = outcome,
            onPreview = onPreview,
            onShare = onShare,
            onOpenOutput = onOpenOutput,
            onDismiss = onDismiss
        )
        ProcessingStatus.PARTIAL_FAILURE -> PartialFailureOutcomeCard(
            outcome = outcome,
            isRetryFailedOnly = isRetryFailedOnly,
            onPreview = onPreview,
            onShare = onShare,
            onOpenOutput = onOpenOutput,
            onRetry = onRetry,
            onDismiss = onDismiss
        )
        ProcessingStatus.PAUSED_THERMAL -> PausedThermalOutcomeCard(
            outcome = outcome,
            onResume = onResume,
            onDismiss = onDismiss
        )
        ProcessingStatus.FAILED -> FailedOutcomeCard(
            outcome = outcome,
            isRetryFailedOnly = isRetryFailedOnly,
            onRetry = onRetry,
            onDismiss = onDismiss
        )
        else -> Unit
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CompletedOutcomeCard(
    outcome: LastRunOutcome,
    onPreview: (Int) -> Unit,
    onShare: () -> Unit,
    onOpenOutput: () -> Unit,
    onDismiss: () -> Unit
) {
    val outputs = outcome.resolvedOutputUris
    val isMultiOutput = outputs.size > 1
    val canPreview = outputs.isNotEmpty() || outcome.batchId != null
    val canShare = outputs.isNotEmpty() || outcome.batchId != null
    val canOpenOutput = outcome.batchId != null

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .testTag("home_outcome_completed_card"),
        shape = MaterialTheme.shapes.medium,
        color = MaterialTheme.colorScheme.surfaceContainer
    ) {
        Column(
            modifier = Modifier.padding(Spacing.lg),
            verticalArrangement = Arrangement.spacedBy(Spacing.md)
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(Spacing.md),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Surface(
                    shape = CircleShape,
                    color = MaterialTheme.colorScheme.primaryContainer,
                    contentColor = MaterialTheme.colorScheme.onPrimaryContainer,
                    modifier = Modifier.size(32.dp)
                ) {
                    Box(contentAlignment = Alignment.Center) {
                        Icon(
                            imageVector = Icons.Outlined.CheckCircle,
                            contentDescription = null,
                            modifier = Modifier.size(20.dp)
                        )
                    }
                }
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(Spacing.xs)
                ) {
                    Text(
                        text = stringResource(R.string.common_status_completed),
                        style = MaterialTheme.typography.titleMedium,
                        color = MaterialTheme.colorScheme.onSurface
                    )
                    Text(
                        text = stringResource(
                            R.string.home_outcome_completed_summary,
                            outcome.completedItems,
                            outcome.totalItems,
                            outcome.modelName
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis
                    )
                }
            }

            if (isMultiOutput) {
                LazyRow(
                    modifier = Modifier
                        .fillMaxWidth()
                        .testTag("home_outcome_gallery_strip"),
                    horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
                ) {
                    itemsIndexed(
                        items = outputs,
                        key = { index, uri -> "$index:$uri" }
                    ) { index, uri ->
                        OutputGalleryThumbnailTile(
                            source = uri,
                            index = index,
                            total = outputs.size,
                            size = 84.dp,
                            onClick = { onPreview(index) }
                        )
                    }
                }
            }

            FlowRow(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(Spacing.xs),
                itemVerticalAlignment = Alignment.CenterVertically
            ) {
                if (canShare) {
                    FilledTonalButton(
                        onClick = onShare,
                        colors = ButtonDefaults.filledTonalButtonColors(
                            containerColor = MaterialTheme.colorScheme.primaryContainer,
                            contentColor = MaterialTheme.colorScheme.onPrimaryContainer
                        ),
                        contentPadding = PaddingValues(horizontal = Spacing.md, vertical = Spacing.xs)
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Share,
                            contentDescription = null,
                            modifier = Modifier.size(16.dp)
                        )
                        Spacer(modifier = Modifier.width(Spacing.xs))
                        Text(
                            text = stringResource(
                                if (isMultiOutput) R.string.home_outcome_share_all else R.string.common_share
                            ),
                            maxLines = 1
                        )
                    }
                }
                if (canPreview) {
                    TextButton(
                        onClick = { onPreview(0) },
                        contentPadding = PaddingValues(horizontal = Spacing.sm, vertical = Spacing.xs)
                    ) {
                        Text(
                            text = stringResource(R.string.hero_thumbnail_preview),
                            maxLines = 1
                        )
                    }
                }
                if (canOpenOutput) {
                    TextButton(
                        onClick = onOpenOutput,
                        contentPadding = PaddingValues(horizontal = Spacing.sm, vertical = Spacing.xs)
                    ) {
                        Text(
                            text = stringResource(R.string.queue_open_output),
                            maxLines = 1
                        )
                    }
                }
                TextButton(
                    onClick = onDismiss,
                    colors = ButtonDefaults.textButtonColors(
                        contentColor = MaterialTheme.colorScheme.onSurfaceVariant
                    ),
                    contentPadding = PaddingValues(horizontal = Spacing.sm, vertical = Spacing.xs)
                ) {
                    Text(
                        text = stringResource(R.string.common_dismiss),
                        maxLines = 1
                    )
                }
            }
        }
    }
}

@Composable
internal fun OutputGalleryThumbnailTile(
    source: String,
    index: Int,
    total: Int,
    size: androidx.compose.ui.unit.Dp,
    onClick: () -> Unit
) {
    Box(modifier = Modifier.size(size)) {
        ThumbnailCell(
            source = source,
            size = size,
            persistentWell = true,
            onClick = onClick
        ) {
            Text(
                text = stringResource(R.string.queue_no_image),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
        Text(
            text = "${index + 1}/$total",
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurface,
            modifier = Modifier
                .align(Alignment.BottomEnd)
                .padding(Spacing.xs)
                .background(
                    color = MaterialTheme.colorScheme.surface.copy(alpha = 0.82f),
                    shape = MaterialTheme.shapes.extraSmall
                )
                .padding(horizontal = Spacing.xs, vertical = 1.dp)
        )
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun PartialFailureOutcomeCard(
    outcome: LastRunOutcome,
    isRetryFailedOnly: Boolean,
    onPreview: (Int) -> Unit,
    onShare: () -> Unit,
    onOpenOutput: () -> Unit,
    onRetry: () -> Unit,
    onDismiss: () -> Unit
) {
    val outputs = outcome.resolvedOutputUris
    val isMultiOutput = outputs.size > 1
    val canPreview = outputs.isNotEmpty() || outcome.batchId != null
    val canShare = outputs.isNotEmpty() || outcome.batchId != null
    val canOpenOutput = outcome.batchId != null
    val errorMessage = outcome.lastErrorMessage?.takeIf { it.isNotBlank() }
        ?: outcome.failureDetails.firstOrNull()?.errorMessage?.takeIf { it.isNotBlank() }
        ?: stringResource(R.string.processing_error_unknown_failure)
    val failedCount = if (outcome.failedItems > 0) {
        outcome.failedItems
    } else {
        outcome.failureDetails.size.coerceAtLeast(1)
    }
    var detailsExpanded by rememberSaveable(outcome.taskId) { mutableStateOf(false) }

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .testTag("home_outcome_partial_failure_card"),
        shape = MaterialTheme.shapes.medium,
        color = MaterialTheme.colorScheme.tertiaryContainer,
        contentColor = MaterialTheme.colorScheme.onTertiaryContainer
    ) {
        Column(
            modifier = Modifier.padding(Spacing.lg),
            verticalArrangement = Arrangement.spacedBy(Spacing.md)
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(Spacing.md),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Surface(
                    shape = CircleShape,
                    color = MaterialTheme.colorScheme.tertiary,
                    contentColor = MaterialTheme.colorScheme.onTertiary,
                    modifier = Modifier.size(32.dp)
                ) {
                    Box(contentAlignment = Alignment.Center) {
                        Icon(
                            imageVector = Icons.Outlined.WarningAmber,
                            contentDescription = null,
                            modifier = Modifier.size(20.dp)
                        )
                    }
                }
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(Spacing.xs)
                ) {
                    Text(
                        text = stringResource(R.string.common_status_partial_failure),
                        style = MaterialTheme.typography.titleMedium,
                        color = MaterialTheme.colorScheme.onTertiaryContainer
                    )
                    Text(
                        text = stringResource(
                            R.string.home_outcome_partial_summary,
                            outcome.completedItems,
                            outcome.totalItems,
                            failedCount,
                            outcome.modelName
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onTertiaryContainer.copy(alpha = 0.85f),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis
                    )
                }
            }

            if (isMultiOutput) {
                LazyRow(
                    modifier = Modifier
                        .fillMaxWidth()
                        .testTag("home_outcome_gallery_strip"),
                    horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
                ) {
                    itemsIndexed(
                        items = outputs,
                        key = { index, uri -> "$index:$uri" }
                    ) { index, uri ->
                        OutputGalleryThumbnailTile(
                            source = uri,
                            index = index,
                            total = outputs.size,
                            size = 84.dp,
                            onClick = { onPreview(index) }
                        )
                    }
                }
            }

            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = MaterialTheme.shapes.small,
                color = MaterialTheme.colorScheme.surfaceContainer.copy(alpha = 0.72f),
                contentColor = MaterialTheme.colorScheme.onSurface
            ) {
                Column(modifier = Modifier.fillMaxWidth()) {
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable { detailsExpanded = !detailsExpanded }
                            .testTag("home_outcome_failure_details_toggle")
                            .padding(horizontal = Spacing.md, vertical = Spacing.sm),
                        horizontalArrangement = Arrangement.spacedBy(Spacing.sm),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Text(
                            text = pluralStringResource(
                                R.plurals.home_outcome_partial_failure_summary,
                                failedCount,
                                failedCount,
                                errorMessage
                            ),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurface,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f)
                        )
                        Row(
                            horizontalArrangement = Arrangement.spacedBy(Spacing.xs),
                            verticalAlignment = Alignment.CenterVertically
                        ) {
                            Text(
                                text = stringResource(
                                    if (detailsExpanded) {
                                        R.string.home_outcome_failure_details_hide
                                    } else {
                                        R.string.home_outcome_failure_details_show
                                    }
                                ),
                                style = MaterialTheme.typography.labelMedium,
                                color = MaterialTheme.colorScheme.tertiary,
                                maxLines = 1
                            )
                            Icon(
                                imageVector = if (detailsExpanded) {
                                    Icons.Outlined.ExpandLess
                                } else {
                                    Icons.Outlined.ExpandMore
                                },
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.tertiary,
                                modifier = Modifier.size(18.dp)
                            )
                        }
                    }

                    AnimatedVisibility(visible = detailsExpanded) {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .testTag("home_outcome_failure_details_list")
                                .padding(
                                    start = Spacing.md,
                                    end = Spacing.md,
                                    bottom = Spacing.sm
                                ),
                            verticalArrangement = Arrangement.spacedBy(Spacing.xs)
                        ) {
                            HorizontalDivider(
                                color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.4f)
                            )
                            if (outcome.failureDetails.isNotEmpty()) {
                                outcome.failureDetails.forEach { detail ->
                                    Row(
                                        modifier = Modifier.fillMaxWidth(),
                                        horizontalArrangement = Arrangement.spacedBy(Spacing.sm),
                                        verticalAlignment = Alignment.Top
                                    ) {
                                        Text(
                                            text = detail.displayName,
                                            style = MaterialTheme.typography.bodySmall,
                                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                            modifier = Modifier.weight(1f)
                                        )
                                        Text(
                                            text = detail.errorMessage,
                                            style = MaterialTheme.typography.bodySmall,
                                            color = MaterialTheme.colorScheme.error,
                                            maxLines = 2,
                                            overflow = TextOverflow.Ellipsis
                                        )
                                    }
                                }
                            } else {
                                Text(
                                    text = errorMessage,
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.error
                                )
                            }
                        }
                    }
                }
            }

            Column(
                modifier = Modifier.fillMaxWidth(),
                verticalArrangement = Arrangement.spacedBy(Spacing.xs)
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(Spacing.sm),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Button(
                        onClick = onRetry,
                        modifier = Modifier
                            .weight(1f)
                            .testTag("home_outcome_retry_button"),
                        colors = ButtonDefaults.buttonColors(
                            containerColor = MaterialTheme.colorScheme.primaryContainer,
                            contentColor = MaterialTheme.colorScheme.onPrimaryContainer
                        ),
                        contentPadding = PaddingValues(horizontal = Spacing.md, vertical = Spacing.xs)
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Refresh,
                            contentDescription = null,
                            modifier = Modifier.size(16.dp)
                        )
                        Spacer(modifier = Modifier.width(Spacing.xs))
                        Text(
                            text = stringResource(
                                if (isRetryFailedOnly) {
                                    R.string.queue_retry_failed_only
                                } else {
                                    R.string.common_retry
                                }
                            ),
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis
                        )
                    }
                    if (canShare) {
                        FilledTonalButton(
                            onClick = onShare,
                            modifier = Modifier.weight(1f),
                            colors = ButtonDefaults.filledTonalButtonColors(
                                containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
                                contentColor = MaterialTheme.colorScheme.onSurface
                            ),
                            contentPadding = PaddingValues(horizontal = Spacing.md, vertical = Spacing.xs)
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Share,
                                contentDescription = null,
                                modifier = Modifier.size(16.dp)
                            )
                            Spacer(modifier = Modifier.width(Spacing.xs))
                            Text(
                                text = stringResource(
                                    if (isMultiOutput) R.string.home_outcome_share_all else R.string.common_share
                                ),
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis
                            )
                        }
                    }
                }

                FlowRow(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(Spacing.xs),
                    verticalArrangement = Arrangement.spacedBy(Spacing.xs),
                    itemVerticalAlignment = Alignment.CenterVertically
                ) {
                    if (canPreview) {
                        TextButton(
                            onClick = { onPreview(0) },
                            colors = ButtonDefaults.textButtonColors(
                                contentColor = MaterialTheme.colorScheme.onTertiaryContainer
                            ),
                            contentPadding = PaddingValues(horizontal = Spacing.sm, vertical = Spacing.xs)
                        ) {
                            Text(
                                text = stringResource(R.string.hero_thumbnail_preview),
                                maxLines = 1
                            )
                        }
                    }
                    if (canOpenOutput) {
                        TextButton(
                            onClick = onOpenOutput,
                            colors = ButtonDefaults.textButtonColors(
                                contentColor = MaterialTheme.colorScheme.onTertiaryContainer
                            ),
                            contentPadding = PaddingValues(horizontal = Spacing.sm, vertical = Spacing.xs)
                        ) {
                            Text(
                                text = stringResource(R.string.queue_open_output),
                                maxLines = 1
                            )
                        }
                    }
                    TextButton(
                        onClick = onDismiss,
                        colors = ButtonDefaults.textButtonColors(
                            contentColor = MaterialTheme.colorScheme.onTertiaryContainer.copy(alpha = 0.8f)
                        ),
                        contentPadding = PaddingValues(horizontal = Spacing.sm, vertical = Spacing.xs)
                    ) {
                        Text(
                            text = stringResource(R.string.common_dismiss),
                            maxLines = 1
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun FailedOutcomeCard(
    outcome: LastRunOutcome,
    isRetryFailedOnly: Boolean,
    onRetry: () -> Unit,
    onDismiss: () -> Unit
) {
    val errorMessage = outcome.lastErrorMessage?.takeIf { it.isNotBlank() }
        ?: stringResource(R.string.processing_error_unknown_failure)

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .testTag("home_outcome_failed_card"),
        shape = MaterialTheme.shapes.medium,
        color = MaterialTheme.colorScheme.errorContainer,
        contentColor = MaterialTheme.colorScheme.onErrorContainer
    ) {
        Column(
            modifier = Modifier.padding(Spacing.lg),
            verticalArrangement = Arrangement.spacedBy(Spacing.md)
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(Spacing.md),
                verticalAlignment = Alignment.Top
            ) {
                Icon(
                    imageVector = Icons.Outlined.ErrorOutline,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onErrorContainer,
                    modifier = Modifier
                        .padding(top = 2.dp)
                        .size(22.dp)
                )
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(Spacing.xs)
                ) {
                    Text(
                        text = stringResource(R.string.common_status_failed),
                        style = MaterialTheme.typography.titleMedium,
                        color = MaterialTheme.colorScheme.onErrorContainer
                    )
                    if (outcome.totalItems > 0) {
                        Text(
                            text = stringResource(
                                R.string.home_outcome_failed_counts,
                                outcome.completedItems,
                                outcome.totalItems,
                                outcome.failedItems
                            ),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onErrorContainer,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis
                        )
                    }
                    Text(
                        text = errorMessage,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onErrorContainer,
                        maxLines = 3,
                        overflow = TextOverflow.Ellipsis
                    )
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(Spacing.sm),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Button(
                    onClick = onRetry,
                    modifier = Modifier.testTag("home_outcome_retry_button"),
                    colors = ButtonDefaults.buttonColors(
                        containerColor = MaterialTheme.colorScheme.error,
                        contentColor = MaterialTheme.colorScheme.onError
                    ),
                    contentPadding = PaddingValues(horizontal = Spacing.lg, vertical = Spacing.xs)
                ) {
                    Text(
                        text = stringResource(
                            if (isRetryFailedOnly) {
                                R.string.queue_retry_failed_only
                            } else {
                                R.string.common_retry
                            }
                        ),
                        maxLines = 1
                    )
                }
                Spacer(modifier = Modifier.weight(1f))
                TextButton(
                    onClick = onDismiss,
                    colors = ButtonDefaults.textButtonColors(
                        contentColor = MaterialTheme.colorScheme.onErrorContainer
                    ),
                    contentPadding = PaddingValues(horizontal = Spacing.md, vertical = Spacing.xs)
                ) {
                    Text(
                        text = stringResource(R.string.common_dismiss),
                        maxLines = 1
                    )
                }
            }
        }
    }
}

@Composable
private fun PausedThermalOutcomeCard(
    outcome: LastRunOutcome,
    onResume: () -> Unit,
    onDismiss: () -> Unit
) {
    val pendingItems = outcome.pendingItems.coerceAtLeast(0)

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .testTag("home_outcome_paused_thermal_card"),
        shape = MaterialTheme.shapes.medium,
        color = MaterialTheme.colorScheme.surfaceContainer
    ) {
        Column(
            modifier = Modifier.padding(Spacing.lg),
            verticalArrangement = Arrangement.spacedBy(Spacing.md)
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(Spacing.md),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Surface(
                    shape = CircleShape,
                    color = MaterialTheme.colorScheme.secondaryContainer,
                    contentColor = MaterialTheme.colorScheme.onSecondaryContainer,
                    modifier = Modifier.size(36.dp)
                ) {
                    Box(contentAlignment = Alignment.Center) {
                        Icon(
                            imageVector = Icons.Outlined.DeviceThermostat,
                            contentDescription = null,
                            modifier = Modifier.size(20.dp)
                        )
                    }
                }
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(Spacing.xs)
                ) {
                    Text(
                        text = stringResource(R.string.home_outcome_paused_thermal_title),
                        style = MaterialTheme.typography.titleMedium,
                        color = MaterialTheme.colorScheme.onSurface
                    )
                    Text(
                        text = pluralStringResource(
                            R.plurals.home_outcome_paused_thermal_summary,
                            pendingItems,
                            outcome.completedItems,
                            outcome.totalItems,
                            pendingItems,
                            outcome.modelName
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis
                    )
                }
            }

            Text(
                text = stringResource(R.string.home_outcome_paused_thermal_body),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(Spacing.sm),
                verticalAlignment = Alignment.CenterVertically
            ) {
                FilledTonalButton(
                    onClick = onResume,
                    colors = ButtonDefaults.filledTonalButtonColors(
                        containerColor = MaterialTheme.colorScheme.primaryContainer,
                        contentColor = MaterialTheme.colorScheme.onPrimaryContainer
                    ),
                    contentPadding = PaddingValues(horizontal = Spacing.lg, vertical = Spacing.xs)
                ) {
                    Icon(
                        imageVector = Icons.Outlined.PlayArrow,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp)
                    )
                    Spacer(modifier = Modifier.width(Spacing.xs))
                    Text(
                        text = stringResource(R.string.checkpoint_resume),
                        maxLines = 1
                    )
                }
                Spacer(modifier = Modifier.weight(1f))
                TextButton(
                    onClick = onDismiss,
                    colors = ButtonDefaults.textButtonColors(
                        contentColor = MaterialTheme.colorScheme.onSurfaceVariant
                    ),
                    contentPadding = PaddingValues(horizontal = Spacing.md, vertical = Spacing.xs)
                ) {
                    Text(
                        text = stringResource(R.string.common_dismiss),
                        maxLines = 1
                    )
                }
            }
        }
    }
}
