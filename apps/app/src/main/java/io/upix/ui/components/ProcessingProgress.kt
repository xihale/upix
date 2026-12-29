package io.upix.ui.components

import androidx.annotation.StringRes
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import io.upix.R
import io.upix.data.model.LocalItemPhase
import io.upix.data.model.ProcessingStatus
import io.upix.data.model.ProcessingTask
import io.upix.data.model.RemoteItemPhase
import io.upix.ui.theme.Spacing
import io.upix.ui.theme.rememberSmoothProgress
import io.upix.ui.theme.valueStyleFor
import kotlin.math.roundToInt

/**
 * 舞台遮罩进度：处理中覆盖在图片舞台之上。
 * 大号进度条 + 一句话阶段 + 已完成/总数 + 取消；细节字段收成单行 mono。
 * 只接收 [task]（而非整个 UI state）以缩小上游重组面。
 */
@Composable
fun StageProgressOverlay(
    task: ProcessingTask?,
    onCancel: () -> Unit
) {
    val task = task ?: return
    val isCanceling = task.status == ProcessingStatus.CANCELING

    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(MaterialTheme.colorScheme.surface.copy(alpha = 0.55f))
    ) {
        Column(
            modifier = Modifier
                .align(Alignment.BottomCenter)
                .fillMaxWidth()
                .padding(horizontal = Spacing.lg, vertical = Spacing.lg),
            verticalArrangement = Arrangement.spacedBy(Spacing.sm)
        ) {
            // 进度数值做 300ms 线性平滑（lambda 版 API + State 读取下沉到绘制阶段）；
            // progress 为 null（如本地准备/加载模型/取消收尾阶段）显示不确定进度条。
            val progress = if (isCanceling) null else task.progress
            if (progress != null) {
                val animatedProgress = rememberSmoothProgress(progress)
                LinearProgressIndicator(
                    progress = { animatedProgress.value },
                    modifier = Modifier.fillMaxWidth()
                )
            } else {
                LinearProgressIndicator(
                    modifier = Modifier.fillMaxWidth()
                )
            }
            Text(
                text = stringResource(task.status.toDisplayLabelRes()),
                style = MaterialTheme.typography.titleSmall,
                color = MaterialTheme.colorScheme.onSurface
            )
            Text(
                text = stringResource(
                    R.string.progress_completed_items,
                    task.completedItems,
                    task.totalItems
                ),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
            if (task.skippedItems > 0) {
                Text(
                    text = stringResource(R.string.processing_progress_skipped, task.skippedItems),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            // 阶段行：远程（PC 流式进度）或本地（原生分块进度/模型加载/编码）。
            if (task.status == ProcessingStatus.RUNNING) {
                runningPhaseLabel(task)?.let { text ->
                    Text(
                        text = text,
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.primary
                    )
                }
            }
            task.currentItemName?.let { itemName ->
                // 文件/模型名属机器值：ASCII 走 ValueMono，含 CJK 回退系统字阶（§2.1/§2.2）。
                Text(
                    text = itemName,
                    style = valueStyleFor(itemName),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis
                )
            }
            task.lastErrorMessage?.let { errorMessage ->
                // 错误文案可能含中文：必须经 valueStyleFor 做 CJK 回退（§2.2）。
                Text(
                    text = errorMessage,
                    style = valueStyleFor(errorMessage),
                    color = MaterialTheme.colorScheme.error,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis
                )
            }
            TextButton(
                onClick = onCancel,
                enabled = !isCanceling,
                colors = ButtonDefaults.textButtonColors(
                    contentColor = MaterialTheme.colorScheme.error
                )
            ) {
                Text(
                    stringResource(
                        if (isCanceling) R.string.progress_status_canceling else R.string.common_cancel
                    )
                )
            }
        }
    }
}

/**
 * Localized active phase label for a running [ProcessingTask] (shared by
 * [StageProgressOverlay] and the Queue sheet running card).
 */
@Composable
internal fun runningPhaseLabel(task: ProcessingTask): String? {
    if (task.status != ProcessingStatus.RUNNING) {
        return null
    }
    return if (task.distributedMode) {
        when (task.remotePhase) {
            RemoteItemPhase.UPLOADING ->
                stringResource(R.string.processing_remote_phase_uploading)
            RemoteItemPhase.INFERENCE -> {
                val percent = task.remoteItemProgress?.let { (it * 100).roundToInt() }
                val eta = task.remoteItemEtaSeconds ?: 0
                when {
                    percent == null ->
                        stringResource(R.string.processing_remote_phase_uploading)
                    eta > 0 -> stringResource(
                        R.string.processing_remote_phase_inference_eta, percent, eta
                    )
                    else ->
                        stringResource(R.string.processing_remote_phase_inference, percent)
                }
            }
            RemoteItemPhase.ENCODING ->
                stringResource(R.string.processing_remote_phase_encoding)
            null -> null
        }
    } else {
        when (task.localPhase) {
            LocalItemPhase.PREPARING ->
                stringResource(R.string.processing_local_phase_preparing)
            LocalItemPhase.LOADING_MODEL ->
                stringResource(R.string.processing_local_phase_loading_model)
            LocalItemPhase.INFERENCE -> {
                val percent = task.localItemProgress?.let { (it * 100).roundToInt().coerceIn(0, 100) }
                val eta = task.localItemEtaSeconds ?: 0
                when {
                    percent == null ->
                        stringResource(R.string.processing_local_phase_preparing)
                    eta > 0 -> stringResource(
                        R.string.processing_local_phase_inference_eta, percent, eta
                    )
                    else ->
                        stringResource(R.string.processing_local_phase_inference, percent)
                }
            }
            LocalItemPhase.ENCODING ->
                stringResource(R.string.processing_local_phase_encoding)
            LocalItemPhase.COOLING_DOWN ->
                stringResource(R.string.processing_local_phase_cooling_down)
            null -> null
        }
    }
}

@StringRes
private fun ProcessingStatus.toDisplayLabelRes(): Int {
    return when (this) {
        ProcessingStatus.IDLE -> R.string.progress_status_idle
        ProcessingStatus.RUNNING -> R.string.common_status_processing
        ProcessingStatus.CANCELING -> R.string.progress_status_canceling
        ProcessingStatus.COMPLETED -> R.string.common_status_completed
        ProcessingStatus.PARTIAL_FAILURE -> R.string.common_status_partial_failure
        ProcessingStatus.FAILED -> R.string.common_status_failed
        ProcessingStatus.CANCELED -> R.string.progress_status_canceled
        ProcessingStatus.PAUSED_THERMAL -> R.string.progress_status_paused_thermal
    }
}
