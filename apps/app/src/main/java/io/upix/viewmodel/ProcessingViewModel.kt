package io.upix.viewmodel

import androidx.compose.runtime.Stable
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import androidx.lifecycle.viewmodel.initializer
import androidx.lifecycle.viewmodel.viewModelFactory
import io.upix.AppContainer
import io.upix.GpuIdleReleaseScheduler
import io.upix.data.model.LocalItemPhase
import io.upix.data.model.ProcessingStatus
import io.upix.data.model.ProcessingTask
import io.upix.data.model.RemoteItemPhase
import io.upix.data.repository.BatchOutputStore
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.InputSourceResolver
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.ProcessingCheckpoint
import io.upix.data.repository.ProcessingCheckpointStore
import io.upix.data.repository.ProcessingQueueStore
import io.upix.data.repository.ResolvedImageInput
import io.upix.data.repository.SrMarkerInfo
import io.upix.data.repository.canRetryFailedOnly
import io.upix.data.repository.probeSrMarker
import io.upix.network.CoordinatorClient
import io.upix.service.DevicePowerSource
import io.upix.service.ForegroundCompletionSnapshot
import io.upix.service.ForegroundProgressSnapshot
import io.upix.service.ProcessingForegroundCoordinator
import io.upix.util.StringProvider
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.conflate
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.filter
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.take
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.flow.updateAndGet
import kotlinx.coroutines.launch
import kotlin.math.roundToInt
import kotlinx.coroutines.withContext

// Observable state lives in StateFlow properties; the class itself never
// mutates through public API, so it is safe to mark @Stable.
//
// The run engine and queue controller (both internal, constructed only here)
// operate on this ViewModel directly through the internal hooks below; they
// never hold _uiState, processingJob or activeQueueItemId themselves.
@Stable
class ProcessingViewModel(
    private val logRepository: LogRepository,
    private val modelRepository: ModelProvider,
    private val inputSourceRepository: InputSourceResolver,
    private val batchOutputRepository: BatchOutputStore,
    private val checkpointRepository: ProcessingCheckpointStore,
    private val queueRepository: ProcessingQueueStore,
    private val nativeImageProcessingRepository: ImageProcessingStore,
    private val coordinatorClient: CoordinatorClient? = null,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val defaultDispatcher: CoroutineDispatcher = Dispatchers.Default,
    private val stringProvider: StringProvider,
    private val probeSrMarker: (ResolvedImageInput) -> SrMarkerInfo?,
    // 前台保活协调器（AppContainer 单例）：null = 不驱动前台服务（单测注入 null）。
    private val foregroundCoordinator: ProcessingForegroundCoordinator? = null,
    // 设备电源/温控监视器（AppContainer 单例）：null = 不做热/省电节流（单测按需注入）。
    private val devicePowerMonitor: DevicePowerSource? = null,
    private val localBatchPacingPolicy: LocalBatchPacingPolicy = LocalBatchPacingPolicy(),
    private val gpuIdleReleaseScheduler: GpuIdleReleaseScheduler? = null
) : ViewModel() {
    private val _uiState = MutableStateFlow(ProcessingUiState())
    val uiState: StateFlow<ProcessingUiState> = _uiState.asStateFlow()

    /**
     * Read-only projection of high-frequency [ProcessingUiState.task] updates for
     * leaf progress composables so parent routes can skip 4 Hz progress ticks.
     */
    private val _taskFlow = MutableStateFlow<ProcessingTask?>(null)
    val taskFlow: StateFlow<ProcessingTask?> = _taskFlow.asStateFlow()

    // One-shot signal emitted when the PC becomes unreachable mid-run and
    // processing fell back to on-device for the current (and remaining) images.
    // UI shows a snackbar/banner; null when idle. Clear via clearRemoteFallbackMessage().
    private val _remoteFallbackMessage = MutableStateFlow<String?>(null)
    val remoteFallbackMessage: StateFlow<String?> = _remoteFallbackMessage.asStateFlow()

    fun clearRemoteFallbackMessage() {
        _remoteFallbackMessage.value = null
    }

    fun dismissLastRunOutcome() {
        _uiState.update { state ->
            if (state.lastRunOutcome == null) state else state.copy(lastRunOutcome = null)
        }
    }

    private val runPlanner = ProcessingRunPlanner(
        inputSourceRepository = inputSourceRepository,
        batchOutputRepository = batchOutputRepository,
        checkpointRepository = checkpointRepository,
        logRepository = logRepository,
        probeSrMarker = probeSrMarker
    )

    private val runEngine = ProcessingRunEngine(
        viewModel = this,
        planner = runPlanner,
        modelRepository = modelRepository,
        nativeImageProcessingRepository = nativeImageProcessingRepository,
        batchOutputRepository = batchOutputRepository,
        checkpointRepository = checkpointRepository,
        coordinatorClient = coordinatorClient,
        logRepository = logRepository,
        ioDispatcher = ioDispatcher,
        defaultDispatcher = defaultDispatcher,
        stringProvider = stringProvider,
        devicePowerMonitor = devicePowerMonitor,
        localBatchPacingPolicy = localBatchPacingPolicy,
        gpuIdleReleaseScheduler = gpuIdleReleaseScheduler
    )

    private val queueController = ProcessingQueueController(
        viewModel = this,
        inputSourceRepository = inputSourceRepository,
        checkpointRepository = checkpointRepository,
        logRepository = logRepository,
        coordinatorClient = coordinatorClient,
        stringProvider = stringProvider,
        scope = viewModelScope,
        ioDispatcher = ioDispatcher
    )

    private var processingJob: Job? = null
    private var activeQueueItemId: String? = null

    // run 代际令牌：cancelProcessing 只取消不清引用，旧 run 的收尾回调只在
    // “它仍是当前代际”时才清理 job/队列，避免清掉新 run 的状态或用错批次 id。
    private var runGenerationCounter = 0L
    private var activeRunGeneration = 0L

    // 启动恢复完成门闩：收集器在恢复完成前不持久化，否则“初始空队列”会先
    // 落盘并把 processing_queue.json 删掉，随后恢复读取拿到空快照（启动竞态）。
    private val queueRestoreCompleted = MutableStateFlow(false)

    init {
        restorePersistedQueueAsync()
        restorePersistedCheckpointAsync()

        viewModelScope.launch {
            // Project the raw checkpoint into UI-facing values first so that
            // data-class equality (ProcessingCheckpointSummary is a data class
            // with data-class elements) can dedupe unchanged snapshots before
            // they ever touch _uiState; conflate drops intermediate values if
            // the collector falls behind.
            checkpointRepository.checkpoint
                .map { checkpoint ->
                    CheckpointUiProjection(
                        summary = checkpoint?.toUiSummary(stringProvider),
                        canRetryFailedOnly = checkpoint?.canRetryFailedOnly() == true
                    )
                }
                .distinctUntilChanged()
                .conflate()
                .collect { projection ->
                    _uiState.update { state ->
                        state.copy(
                            checkpointSummary = projection.summary,
                            canRetryFailedOnly = projection.canRetryFailedOnly
                        )
                    }
                }
        }

        viewModelScope.launch {
            // 先等恢复完成，再开始持久化（修复启动竞态）。
            queueRestoreCompleted
                .filter { it }
                .take(1)
                .collectLatest {
                    uiState
                        .distinctUntilChanged { old, new ->
                            old.queueItems == new.queueItems && old.isQueueRunning == new.isQueueRunning
                        }
                        .map { state -> state.toQueueSnapshot() }
                        .distinctUntilChanged()
                        .conflate()
                        .collectLatest { snapshot ->
                            // Runs on the injected IO dispatcher (test dispatcher in
                            // unit tests, Dispatchers.IO in production); inside the
                            // repository the serialization + write are additionally
                            // wrapped in withContext(Dispatchers.IO). collectLatest
                            // cancels an in-flight stale save so only the newest
                            // snapshot hits disk.
                            try {
                                withContext(ioDispatcher) {
                                    queueRepository.persistQueue(snapshot)
                                }
                            } catch (cancellationException: CancellationException) {
                                throw cancellationException
                            } catch (exception: Exception) {
                                logRepository.error(
                                    "ProcessingViewModel",
                                    "Failed to persist queue snapshot: ${exception.message}"
                                )
                            }
                        }
                }
        }

        // 前台保活投影：把 uiState 压成协调器需要的进度快照（远端百分比取整
        // 让 data class 相等去重高频透传），并在任务从 RUNNING 翻到终态时发
        // 一条完成事件，由 ProcessingKeepAliveService 渲染前台/完成通知。
        val coordinator = foregroundCoordinator
        if (coordinator != null) {
            viewModelScope.launch {
                coordinator.cancelRequests.collect {
                    cancelProcessing()
                }
            }
            viewModelScope.launch {
                var observedTaskId: String? = null
                var observedStatus: ProcessingStatus? = null
                var completionId = 0L
                uiState.collect { state ->
                    val task = state.task
                    val isCanceling = task?.status == ProcessingStatus.CANCELING
                    val isLocalInference = task != null &&
                        !isCanceling &&
                        !task.distributedMode &&
                        task.localPhase == LocalItemPhase.INFERENCE
                    coordinator.onProgress(
                        ForegroundProgressSnapshot(
                            active = state.isProcessing || state.isQueueRunning,
                            isCanceling = isCanceling,
                            runningTaskId = task?.id,
                            modelName = task?.modelName,
                            completedItems = task?.completedItems ?: 0,
                            totalItems = task?.totalItems ?: 0,
                            currentItemName = task?.currentItemName,
                            remoteMode = task?.distributedMode == true,
                            remotePhase = if (!isCanceling && task?.distributedMode == true) {
                                task.remotePhase
                            } else {
                                null
                            },
                            remoteInferencePercent = if (
                                !isCanceling && task?.remotePhase == RemoteItemPhase.INFERENCE
                            ) {
                                ((task.remoteItemProgress ?: 0.0f) * 100.0f)
                                    .toInt()
                                    .coerceIn(0, 100)
                            } else {
                                null
                            },
                            remoteEtaSeconds = if (!isCanceling && task?.remotePhase == RemoteItemPhase.INFERENCE) {
                                task.remoteItemEtaSeconds
                            } else {
                                null
                            },
                            localPhase = if (!isCanceling && task?.distributedMode == false) {
                                task.localPhase
                            } else {
                                null
                            },
                            localInferencePercent = if (isLocalInference) {
                                task.localItemProgress?.let {
                                    (it * 100.0f).roundToInt().coerceIn(0, 100)
                                }
                            } else {
                                null
                            },
                            localEtaSeconds = if (isLocalInference) {
                                task.localItemEtaSeconds
                            } else {
                                null
                            },
                            overallProgressPercent = if (isCanceling) {
                                null
                            } else {
                                task?.progress?.let {
                                    (it * 100.0f).roundToInt().coerceIn(0, 100)
                                }
                            }
                        )
                    )
                    val status = task?.status
                    // 只对本会话内观察过的任务发终态通知（collector 首个值恒为
                    // 空 task：uiState 不跨进程存活，不会重放旧终态）。
                    val isTerminal = status == ProcessingStatus.COMPLETED ||
                        status == ProcessingStatus.PARTIAL_FAILURE ||
                        status == ProcessingStatus.FAILED ||
                        status == ProcessingStatus.CANCELED ||
                        status == ProcessingStatus.PAUSED_THERMAL
                    if (task != null && isTerminal && observedTaskId == task.id &&
                        (observedStatus == ProcessingStatus.RUNNING ||
                            observedStatus == ProcessingStatus.CANCELING)
                    ) {
                        completionId += 1
                        val outcome = state.lastRunOutcome?.takeIf { it.taskId == task.id }
                        val resolvedOutputUris = outcome?.resolvedOutputUris.orEmpty()
                        coordinator.emitCompletion(
                            ForegroundCompletionSnapshot(
                                id = completionId,
                                taskId = task.id,
                                completed = status == ProcessingStatus.COMPLETED,
                                canceled = status == ProcessingStatus.CANCELED,
                                pausedThermal = status == ProcessingStatus.PAUSED_THERMAL,
                                completedItems = task.completedItems,
                                totalItems = task.totalItems,
                                failedItems = task.failedItems,
                                outputDirectory = task.outputDirectory ?: task.outputDirectoryUri,
                                errorMessage = task.lastErrorMessage,
                                outputUri = outcome?.outputUri ?: resolvedOutputUris.firstOrNull(),
                                outputUris = resolvedOutputUris,
                                partialFailure = status == ProcessingStatus.PARTIAL_FAILURE
                            )
                        )
                    }
                    observedTaskId = task?.id
                    observedStatus = status
                }
            }
        }
    }

    fun startProcessing(
        imagePath: String,
        modelName: String,
        distributedMode: Boolean,
        outputDirectoryUri: String? = null,
        overwriteOriginal: Boolean = false,
        backupOriginal: Boolean = true,
        processNestedFolders: Boolean = true,
        skipSrMarkedInputs: Boolean = true,
        ttaMode: Boolean? = null,
        doubleUpscale: Boolean? = null
    ) {
        queueController.pauseBatchQueueForManualRun()
        startProcessingInternal(
            imagePath = imagePath,
            modelName = modelName,
            distributedMode = distributedMode,
            outputDirectoryUri = outputDirectoryUri,
            overwriteOriginal = overwriteOriginal,
            backupOriginal = backupOriginal,
            processNestedFolders = processNestedFolders,
            skipSrMarkedInputs = skipSrMarkedInputs,
            resumeCheckpoint = null,
            retryFailedOnly = false,
            resumePendingUris = null,
            queueItemId = null,
            ttaMode = ttaMode,
            doubleUpscale = doubleUpscale
        )
    }

    fun enqueueBatch(
        imagePath: String,
        modelName: String,
        distributedMode: Boolean,
        outputDirectoryUri: String?,
        overwriteOriginal: Boolean = false,
        backupOriginal: Boolean = true,
        processNestedFolders: Boolean = true,
        skipSrMarkedInputs: Boolean = true
    ): String? = queueController.enqueueBatch(
        imagePath = imagePath,
        modelName = modelName,
        distributedMode = distributedMode,
        outputDirectoryUri = outputDirectoryUri,
        overwriteOriginal = overwriteOriginal,
        backupOriginal = backupOriginal,
        processNestedFolders = processNestedFolders,
        skipSrMarkedInputs = skipSrMarkedInputs
    )

    fun startBatchQueue(preferredBatchId: String? = null) = queueController.startBatchQueue(preferredBatchId)

    fun syncPendingQueueDefaults(
        distributedMode: Boolean,
        outputDirectoryUri: String?,
        overwriteOriginal: Boolean,
        backupOriginal: Boolean,
        processNestedFolders: Boolean,
        skipSrMarkedInputs: Boolean,
        modelName: String? = null
    ) = queueController.syncPendingQueueDefaults(
        distributedMode = distributedMode,
        outputDirectoryUri = outputDirectoryUri,
        overwriteOriginal = overwriteOriginal,
        backupOriginal = backupOriginal,
        processNestedFolders = processNestedFolders,
        skipSrMarkedInputs = skipSrMarkedInputs,
        modelName = modelName
    )

    fun pauseBatchQueue() = queueController.pauseBatchQueue()

    fun retryQueuedBatch(batchId: String, autoStart: Boolean = false) =
        queueController.retryQueuedBatch(batchId, autoStart = autoStart)

    fun retryQueuedBatchFailedOnly(batchId: String, autoStart: Boolean = false) =
        queueController.retryQueuedBatchFailedOnly(batchId, autoStart = autoStart)

    fun removeQueuedBatch(batchId: String) = queueController.removeQueuedBatch(batchId)

    fun sourceForQueuedBatch(batchId: String): String? = queueController.sourceForQueuedBatch(batchId)

    fun hasQueuedBatchForSource(source: String): Boolean = queueController.hasQueuedBatchForSource(source)

    fun queuedSources(): Set<String> = queueController.queuedSources()

    fun removeQueuedBatchesBySource(source: String): Int = queueController.removeQueuedBatchesBySource(source)

    fun clearBatchQueue() = queueController.clearBatchQueue()

    private fun restorePersistedQueueAsync() {
        viewModelScope.launch {
            val restoredSnapshot = withContext(ioDispatcher) {
                queueRepository.loadQueue()
            }
            if (restoredSnapshot.items.isNotEmpty() || restoredSnapshot.isQueueRunning) {
                _uiState.update { state ->
                    // 合并而非整体覆盖：恢复完成前新入队的项必须存活。
                    val restoredItems = restoredSnapshot.items.map { item -> item.toUiQueueItem() }
                    val existingIds = state.queueItems.mapTo(hashSetOf()) { item -> item.id }
                    state.copy(
                        queueItems = state.queueItems + restoredItems.filterNot { item ->
                            item.id in existingIds
                        },
                        isQueueRunning = state.isQueueRunning || restoredSnapshot.isQueueRunning
                    )
                }
                logRepository.info(
                    "ProcessingViewModel",
                    "Restored ${restoredSnapshot.items.size} queued batch(es)"
                )
            }
            queueRestoreCompleted.value = true
        }
    }

    private fun restorePersistedCheckpointAsync() {
        viewModelScope.launch {
            withContext(ioDispatcher) {
                checkpointRepository.loadCheckpoint()
            }
        }
    }

    fun resumeLastProcessing() {
        viewModelScope.launch {
            runFromCheckpoint(retryFailedOnly = false)
        }
    }

    fun retryFailedItems() {
        if (isProcessingJobActive()) {
            return
        }
        // checkpoint 读取是磁盘 IO：入口保持非挂起，内部起协程切 IO。
        viewModelScope.launch {
            val checkpoint = withContext(ioDispatcher) {
                checkpointRepository.loadCheckpoint()
            }
            if (checkpoint != null) {
                if (!checkpoint.canRetryFailedOnly()) {
                    logRepository.warning("ProcessingViewModel", "No failed items available in checkpoint")
                    return@launch
                }
                runFromCheckpoint(retryFailedOnly = true)
                return@launch
            }
            // No checkpoint: fall back to rerunning the whole source of the
            // in-memory task.
            queueController.pauseBatchQueueForManualRun()
            val task = _uiState.value.task
            if (task == null || task.failedItems <= 0) {
                logRepository.warning("ProcessingViewModel", "No failed items available for retry")
                return@launch
            }
            startProcessing(
                imagePath = task.imagePath,
                modelName = task.modelName,
                distributedMode = task.distributedMode,
                outputDirectoryUri = task.outputDirectoryUri,
                overwriteOriginal = task.overwriteOriginal,
                backupOriginal = task.backupOriginal,
                processNestedFolders = task.processNestedFolders,
                skipSrMarkedInputs = task.skipSrMarkedInputs
            )
        }
    }

    fun resumePendingItem(uri: String) {
        val normalizedUri = uri.trim()
        if (normalizedUri.isBlank()) {
            return
        }
        viewModelScope.launch {
            runFromCheckpoint(retryFailedOnly = false, resumePendingUris = setOf(normalizedUri))
        }
    }

    fun retryFailedItem(uri: String) {
        val normalizedUri = uri.trim()
        if (normalizedUri.isBlank()) {
            return
        }
        viewModelScope.launch {
            runFromCheckpoint(retryFailedOnly = true, resumePendingUris = setOf(normalizedUri))
        }
    }

    // Shared body of the manual resume/retry entry points: refuses to start
    // while a run is active, pauses a running batch queue, loads the persisted
    // checkpoint and (re)starts it.
    private suspend fun runFromCheckpoint(
        retryFailedOnly: Boolean,
        resumePendingUris: Set<String>? = null
    ) {
        if (isProcessingJobActive()) {
            return
        }
        queueController.pauseBatchQueueForManualRun()
        val checkpoint = withContext(ioDispatcher) {
            checkpointRepository.loadCheckpoint()
        }
        if (checkpoint == null) {
            logRepository.warning("ProcessingViewModel", "No checkpoint found to resume")
            return
        }
        val compatibleQueueItemId = checkpoint.queueItemId?.takeIf { id ->
            _uiState.value.queueItems.any { item ->
                item.id == id &&
                    item.source.trim() == checkpoint.source.trim() &&
                    item.modelName.trim() == checkpoint.modelName.trim() &&
                    item.distributedMode == checkpoint.distributedMode &&
                    item.outputDirectoryUri?.trim().orEmpty() == checkpoint.outputDirectoryUri?.trim().orEmpty() &&
                    item.overwriteOriginal == checkpoint.overwriteOriginal &&
                    item.backupOriginal == checkpoint.backupOriginal &&
                    item.processNestedFolders == checkpoint.processNestedFolders &&
                    item.skipSrMarkedInputs == checkpoint.skipSrMarkedInputs
            }
        }
        startProcessingInternal(
            imagePath = checkpoint.source,
            modelName = checkpoint.modelName,
            distributedMode = checkpoint.distributedMode,
            outputDirectoryUri = checkpoint.outputDirectoryUri,
            overwriteOriginal = checkpoint.overwriteOriginal,
            backupOriginal = checkpoint.backupOriginal,
            processNestedFolders = checkpoint.processNestedFolders,
            skipSrMarkedInputs = checkpoint.skipSrMarkedInputs,
            resumeCheckpoint = checkpoint,
            retryFailedOnly = retryFailedOnly,
            resumePendingUris = resumePendingUris,
            queueItemId = compatibleQueueItemId
        )
    }

    fun discardCheckpoint() {
        if (isProcessingJobActive()) {
            logRepository.warning("ProcessingViewModel", "Cannot discard checkpoint while processing is running")
            return
        }
        // 读/删 checkpoint 都是磁盘 IO：内部起协程，公开 API 保持非挂起。
        viewModelScope.launch {
            try {
                if (checkpointRepository.loadCheckpoint() == null) {
                    logRepository.info("ProcessingViewModel", "No checkpoint to discard")
                    return@launch
                }
                checkpointRepository.clearCheckpoint()
                logRepository.info("ProcessingViewModel", "Discarded processing checkpoint")
            } catch (cancellationException: CancellationException) {
                throw cancellationException
            } catch (exception: Exception) {
                logRepository.error(
                    "ProcessingViewModel",
                    "Failed to discard processing checkpoint: ${exception.message}"
                )
            }
        }
    }

    suspend fun countFolderImages(source: String, nested: Boolean): Int? = withContext(ioDispatcher) {
        inputSourceRepository.countFolderImages(source = source, nested = nested)
    }

    fun invalidateInputSourceCache(source: String? = null) {
        inputSourceRepository.invalidateEnumerationCache(source)
    }

    fun markInputSourceValidated(source: String) {
        inputSourceRepository.markSourceValidated(source)
    }

    suspend fun hasBackupFor(imagePath: String, nested: Boolean): Boolean = withContext(ioDispatcher) {
        batchOutputRepository.beginDirectoryIndexScope().use {
            inputSourceRepository.enumerateImageInputs(source = imagePath, nested = nested)
                .any { input -> batchOutputRepository.hasBackup(input) }
        }
    }

    fun restoreBackup(imagePath: String, nested: Boolean, onComplete: (Int, Int) -> Unit) {
        viewModelScope.launch {
            var restored = 0
            var failed = 0
            withContext(ioDispatcher) {
                batchOutputRepository.beginDirectoryIndexScope().use {
                    val inputs = inputSourceRepository.enumerateImageInputs(source = imagePath, nested = nested)
                    for (input in inputs) {
                        if (batchOutputRepository.hasBackup(input)) {
                            batchOutputRepository.restoreBackup(input).fold(
                                onSuccess = { restored++ },
                                onFailure = {
                                    failed++
                                    logRepository.error("ProcessingViewModel", "Failed to restore backup for ${input.displayName}: ${it.message}")
                                }
                            )
                        }
                    }
                }
            }
            if (restored > 0 || failed > 0) {
                logRepository.info("ProcessingViewModel", "Restore completed. Restored: $restored, Failed: $failed")
            }
            onComplete(restored, failed)
        }
    }

    internal fun startProcessingInternal(
        imagePath: String,
        modelName: String,
        distributedMode: Boolean,
        outputDirectoryUri: String?,
        overwriteOriginal: Boolean,
        backupOriginal: Boolean,
        processNestedFolders: Boolean,
        skipSrMarkedInputs: Boolean,
        resumeCheckpoint: ProcessingCheckpoint?,
        retryFailedOnly: Boolean,
        resumePendingUris: Set<String>?,
        queueItemId: String?,
        ttaMode: Boolean? = null,
        doubleUpscale: Boolean? = null
    ): Boolean = runEngine.startProcessingInternal(
        imagePath = imagePath,
        modelName = modelName,
        distributedMode = distributedMode,
        outputDirectoryUri = outputDirectoryUri,
        overwriteOriginal = overwriteOriginal,
        backupOriginal = backupOriginal,
        processNestedFolders = processNestedFolders,
        skipSrMarkedInputs = skipSrMarkedInputs,
        resumeCheckpoint = resumeCheckpoint,
        retryFailedOnly = retryFailedOnly,
        resumePendingUris = resumePendingUris,
        queueItemId = queueItemId,
        ttaMode = ttaMode,
        doubleUpscale = doubleUpscale
    )

    // ---- Internal hooks for ProcessingRunEngine / ProcessingQueueController ----
    // The ViewModel keeps owning _uiState, processingJob, activeQueueItemId and
    // the queue chain; the run engine and queue controller touch them only
    // through these hooks.

    internal fun updateUiState(transform: (ProcessingUiState) -> ProcessingUiState) {
        val updated = _uiState.updateAndGet { state ->
            val next = transform(state)
            val canceling = next.isProcessing && next.task?.status == ProcessingStatus.CANCELING
            if (next.isCanceling == canceling) next else next.copy(isCanceling = canceling)
        }
        _taskFlow.value = updated.task
    }

    internal fun currentUiState(): ProcessingUiState = _uiState.value

    // 一个 run 在“已取消但尚未收尾完成”期间也算活跃：新的 run 会被拒绝启动，
    // 直到旧 run 的 finally（含 NonCancellable 的 checkpoint 落盘）跑完。
    // 选择“视为忙碌”而不是“取消并 join”：后者需要把入口变挂起函数，
    // 与非挂起的公开 API 冲突，且实现更复杂。
    internal fun isProcessingJobActive(): Boolean = processingJob?.isCompleted == false

    internal fun currentActiveQueueItemId(): String? = activeQueueItemId

    internal fun emitRemoteFallbackMessage(message: String) {
        _remoteFallbackMessage.value = message
    }

    internal fun launchRun(queueItemId: String?, block: suspend CoroutineScope.() -> Unit) {
        runGenerationCounter += 1
        val generation = runGenerationCounter
        activeRunGeneration = generation
        activeQueueItemId = queueItemId
        processingJob = viewModelScope.launch {
            try {
                block()
            } finally {
                // 收尾统一在这里：引擎的 finally 不再直接调用 onRunFinished。
                onRunFinished(generation)
            }
        }
    }

    internal suspend fun onRunFinished(finishedRunGeneration: Long) {
        if (finishedRunGeneration != activeRunGeneration) {
            // 旧 run 被新 run 取代后才收尾：不动当前 run 的 job/活跃批次。
            return
        }
        val completedQueueItemId = activeQueueItemId
        processingJob = null
        activeQueueItemId = null
        if (completedQueueItemId != null) {
            // run 可能是被取消的：NonCancellable 保证队列收尾（含链式推进的
            // 磁盘读取）不会在取消的协程里被 CancellationException 打断。
            withContext(NonCancellable) {
                queueController.handleQueuedRunFinished(
                    queueItemId = completedQueueItemId,
                    status = _uiState.value.task?.status,
                    lastErrorMessage = _uiState.value.task?.lastErrorMessage
                )
            }
        }
    }

    fun cancelProcessing() {
        val jobActive = isProcessingJobActive()
        if (jobActive && _uiState.value.task?.status == ProcessingStatus.CANCELING) {
            return
        }
        updateUiState { state ->
            val currentTask = state.task ?: return@updateUiState state.copy(
                isProcessing = jobActive,
                isCanceling = jobActive
            )
            state.copy(
                task = currentTask.copy(
                    status = if (jobActive) ProcessingStatus.CANCELING else ProcessingStatus.CANCELED,
                    currentItemName = if (jobActive) currentTask.currentItemName else null,
                    pendingItems = (currentTask.totalItems - currentTask.completedItems).coerceAtLeast(0),
                    remotePhase = null,
                    remoteItemProgress = null,
                    remoteItemEtaSeconds = null,
                    localPhase = null,
                    localItemProgress = null,
                    localItemEtaSeconds = null,
                    progress = if (jobActive) null else currentTask.progress
                ),
                isProcessing = jobActive,
                isCanceling = jobActive
            )
        }
        // 只取消不清引用：job 由该 run 自己的 finally（校验代际后）清理。
        // 取消期间 isProcessingJobActive() 仍为 true，新 run 不会与收尾交错。
        processingJob?.cancel()
        // 本地推理：通过每个会话独立的原生原子取消标志通知 TileProcessor 在下一个
        // tile/TTA/双通边界退出，并跳过后续缩放、编码和落盘。
        runEngine.cancelActiveLocalSession()
        // 远程在途任务：单取消协程解不开阻塞的 JNI 接收。发协议级取消
        // （MSG_TASK_CANCEL），PC 立即停算，接收线程随后以"已取消"返回。
        coordinatorClient?.cancelRemoteTask()
        val task = _uiState.value.task
        if (task != null) {
            logRepository.warning(
                "ProcessingViewModel",
                if (jobActive) {
                    "Cancellation requested, waiting for teardown (done=${task.completedItems}/${task.totalItems}, pending=${task.pendingItems})"
                } else {
                    "Processing canceled, resume available (done=${task.completedItems}/${task.totalItems}, pending=${task.pendingItems})"
                }
            )
        } else {
            logRepository.warning("ProcessingViewModel", "Processing canceled")
        }
    }

    fun outputUriForQueuedBatch(batchId: String): String? = queueController.outputUriForQueuedBatch(batchId)

    fun previewPairForQueuedBatch(batchId: String): PairedPreviewUris? =
        queueController.previewPairForQueuedBatch(batchId)

    fun compareBeforeSourcesForQueuedBatch(batchId: String): Map<String, String> =
        queueController.compareBeforeSourcesForQueuedBatch(batchId)

    fun outputUrisForQueuedBatch(batchId: String): List<String> = queueController.outputUrisForQueuedBatch(batchId)

    companion object {
        fun factory(container: AppContainer): ViewModelProvider.Factory = viewModelFactory {
            initializer {
                ProcessingViewModel(
                    logRepository = container.logRepository,
                    modelRepository = container.modelRepository,
                    inputSourceRepository = container.inputSourceRepository,
                    batchOutputRepository = container.batchOutputRepository,
                    checkpointRepository = container.processingCheckpointRepository,
                    queueRepository = container.processingQueueRepository,
                    nativeImageProcessingRepository = container.nativeImageProcessingRepository,
                    coordinatorClient = container.coordinatorClient,
                    stringProvider = container.stringProvider,
                    probeSrMarker = { input ->
                        probeSrMarker(
                            resolver = container.appContext.contentResolver,
                            uri = input.uri,
                            displayName = input.displayName,
                            sizeBytes = input.sizeBytes
                        ) { message ->
                            container.logRepository.warning("ProcessingViewModel", message)
                        }
                    },
                    foregroundCoordinator = container.processingForegroundCoordinator,
                    devicePowerMonitor = container.devicePowerMonitor,
                    gpuIdleReleaseScheduler = container.gpuIdleReleaseScheduler
                )
            }
        }
    }
}

// Dedup key for the checkpoint -> UI projection: data-class equality over the
// summary (itself a data class of data-class elements) makes
// distinctUntilChanged effective even when the repository emits fresh
// ProcessingCheckpoint instances with identical UI content.
private data class CheckpointUiProjection(
    val summary: ProcessingCheckpointSummary?,
    val canRetryFailedOnly: Boolean
)
