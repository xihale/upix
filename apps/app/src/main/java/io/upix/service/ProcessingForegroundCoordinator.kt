package io.upix.service

import android.content.Context
import android.content.Intent
import android.util.Log
import androidx.compose.runtime.Immutable
import androidx.core.content.ContextCompat
import io.upix.data.model.LocalItemPhase
import io.upix.data.model.RemoteItemPhase
import kotlinx.coroutines.channels.BufferOverflow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * 前台保活协调器：批处理进度的“共享总线”。
 *
 * ProcessingViewModel 在 init 中把 ProcessingUiState 投影成
 * [ForegroundProgressSnapshot] 推进来，ProcessingKeepAliveService 收集
 * [state] 渲染前台通知、收集 [completions] 发完成通知——两者互不持有引用，
 * 依赖关系只经过 AppContainer 里的这一个单例（与现有手写 DI 风格一致）。
 *
 * 协调器还负责服务的启动触发：active 变为 true（或换批次）时调用
 * startForegroundService；服务的停止由服务自己在观察到 active=false 时
 * stopSelf 完成。
 */
class ProcessingForegroundCoordinator(
    private val context: Context
) {
    private val _state = MutableStateFlow(ForegroundProgressSnapshot())
    val state: StateFlow<ForegroundProgressSnapshot> = _state.asStateFlow()

    // 完成事件（一次一条，带单调 id）：extraBufferCapacity + DROP_OLDEST 让
    // tryEmit 永不丢协程，慢消费者（服务未启动）只丢旧事件。
    private val _completions = MutableSharedFlow<ForegroundCompletionSnapshot>(
        extraBufferCapacity = 16,
        onBufferOverflow = BufferOverflow.DROP_OLDEST
    )
    val completions: SharedFlow<ForegroundCompletionSnapshot> = _completions.asSharedFlow()

    // 通知栏“取消”动作发回 ViewModel 的取消信号。
    private val _cancelRequests = MutableSharedFlow<Unit>(
        extraBufferCapacity = 4,
        onBufferOverflow = BufferOverflow.DROP_OLDEST
    )
    val cancelRequests: SharedFlow<Unit> = _cancelRequests.asSharedFlow()

    // App 是否处于前台（由 UpixApplication 活动生命周期回调维护）：
    // 在前台时抑制冗余的完成通知，避免用户已在看结果卡片时再次弹出提醒。
    private val _isAppInForeground = MutableStateFlow(false)
    val isAppInForeground: StateFlow<Boolean> = _isAppInForeground.asStateFlow()

    // 已向系统请求启动服务（服务自停后由 onServiceDestroyed 复位）。
    private var serviceStartRequested = false

    /** 当前批次进度快照；由 ProcessingViewModel 的 uiState 投影调用。 */
    fun onProgress(snapshot: ForegroundProgressSnapshot) {
        val previous = _state.value
        _state.value = snapshot
        if (!snapshot.active) {
            return
        }
        // active 期间保证服务在跑：批次启动（false→true 或换 taskId）时补一次
        // startForegroundService——服务已存活时这只是一次幂等的 onStartCommand。
        val newTaskStarted = snapshot.runningTaskId != null && snapshot.runningTaskId != previous.runningTaskId
        if (!serviceStartRequested || newTaskStarted) {
            ensureServiceStarted()
        }
    }

    /** 批次到达终态（COMPLETED/FAILED/CANCELED）时由 ViewModel 侧调用一次。 */
    fun emitCompletion(completion: ForegroundCompletionSnapshot) {
        _completions.tryEmit(completion)
    }

    /** 由前台进度通知的取消按钮触发，通知 ViewModel 取消当前批处理。 */
    fun requestCancel() {
        _cancelRequests.tryEmit(Unit)
    }

    /** 更新 App 前台可见状态（由 UpixApplication 生命周期回调驱动）。 */
    fun setAppInForeground(inForeground: Boolean) {
        _isAppInForeground.value = inForeground
    }

    /** 服务自行销毁后复位启动标记，下一轮 active 能重新拉起服务。 */
    fun onServiceDestroyed() {
        serviceStartRequested = false
    }

    private fun ensureServiceStarted() {
        // minSdk 26：startForegroundService 自 API 26 起可用，无需版本分支。
        val started = runCatching {
            ContextCompat.startForegroundService(
                context,
                Intent(context, ProcessingKeepAliveService::class.java)
            )
            true
        }.onFailure { throwable ->
            // API 31+ 后台启动受限时抛 ForegroundServiceStartNotAllowedException：
            // 不再静默吞掉（此前只在 serviceStartRequested 里留一个 false，日志里
            // 什么都看不到），至少留下可诊断的记录。active 期间每次状态变化都会
            // 重试，回到前台后自然成功。
            Log.w(
                TAG,
                "startForegroundService failed (keep-alive not active): ${throwable.message}"
            )
        }.isSuccess
        serviceStartRequested = started
    }

    private companion object {
        private const val TAG = "ProcessingForeground"
    }
}

/** 前台通知渲染所需的进度快照（原始数值，通知文案由服务层格式化）。 */
@Immutable
data class ForegroundProgressSnapshot(
    /** 有批次在跑（或队列在推进）：前台服务应存活。 */
    val active: Boolean = false,
    /** 正在等待当前图/原生会话收尾取消。 */
    val isCanceling: Boolean = false,
    val runningTaskId: String? = null,
    val modelName: String? = null,
    val completedItems: Int = 0,
    val totalItems: Int = 0,
    val currentItemName: String? = null,
    val remoteMode: Boolean = false,
    /** 远程当前图阶段（PC 流式 TASK_PROGRESS 透传）。 */
    val remotePhase: RemoteItemPhase? = null,
    /** PC 推理百分比 0..100；仅 INFERENCE 阶段非 null。 */
    val remoteInferencePercent: Int? = null,
    val remoteEtaSeconds: Int? = null,
    /** 本地当前阶段（手机端原生引擎流式进度）。 */
    val localPhase: LocalItemPhase? = null,
    /** 本地推理百分比 0..100；仅 INFERENCE 阶段非 null。 */
    val localInferencePercent: Int? = null,
    val localEtaSeconds: Int? = null,
    /** 整批进度 0..100；null 表示不确定阶段（如准备/加载模型）。 */
    val overallProgressPercent: Int? = null
)

/** 批次终态快照（完成/部分完成/过热暂停/失败/取消），驱动一条完成通知。 */
@Immutable
data class ForegroundCompletionSnapshot(
    val id: Long,
    val taskId: String,
    val completed: Boolean,
    val canceled: Boolean,
    val pausedThermal: Boolean = false,
    val completedItems: Int,
    val totalItems: Int,
    val failedItems: Int,
    val outputDirectory: String?,
    val errorMessage: String?,
    val outputUri: String? = null,
    val outputUris: List<String> = emptyList(),
    val partialFailure: Boolean = false
)
