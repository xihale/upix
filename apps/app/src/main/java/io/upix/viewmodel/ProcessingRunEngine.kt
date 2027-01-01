package io.upix.viewmodel

import io.upix.GpuIdleReleaseScheduler
import io.upix.R
import io.upix.data.model.LocalItemPhase
import io.upix.data.model.ProcessingStatus
import io.upix.data.model.ProcessingTask
import io.upix.data.model.RemoteItemPhase
import io.upix.data.repository.BatchOutputDirectory
import io.upix.data.repository.BatchOutputStore
import io.upix.data.repository.ImageProcessingSession
import io.upix.data.repository.ImageProcessingStore
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelProvider
import io.upix.data.repository.NativeProcessResult
import io.upix.data.repository.OutputImageFormat
import io.upix.data.repository.ProcessingCheckpoint
import io.upix.data.repository.ProcessingCheckpointDelta
import io.upix.data.repository.ProcessingCheckpointStore
import io.upix.data.repository.ProcessingFailureDetail
import io.upix.data.repository.ResolvedImageInput
import io.upix.data.repository.outputFormatFor
import io.upix.network.CoordinatorClient
import io.upix.nativelib.NCNNEngine
import io.upix.nativelib.NativeCapabilities
import io.upix.nativelib.NativeEngineState
import io.upix.nativelib.PeerCapabilities
import io.upix.service.DevicePowerSource
import io.upix.service.DevicePowerTier
import io.upix.util.StringProvider
import java.util.LinkedHashMap
import java.util.UUID
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Deferred
import kotlinx.coroutines.async
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withPermit
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull

// One queued output-commit job: the inference result is either in memory
// (local direct-byte path) or in a staging file (remote path); the commit
// (SAF copy / MediaStore insert / filesystem write) runs asynchronously and
// its bookkeeping is applied at a drain point.
private data class QueuedCommit(
    val item: ResolvedImageInput,
    val outputFile: java.io.File,
    val elapsedMs: Long,
    val job: Deferred<Result<String>>,
    val releasePayload: () -> Unit = {}
)

private fun ProcessingTask.clearItemProgress(
    clearRemote: Boolean,
    clearLocal: Boolean
): ProcessingTask {
    if (!clearRemote && !clearLocal) return this
    return copy(
        remotePhase = if (clearRemote) null else remotePhase,
        remoteItemProgress = if (clearRemote) null else remoteItemProgress,
        remoteItemEtaSeconds = if (clearRemote) null else remoteItemEtaSeconds,
        localPhase = if (clearLocal) null else localPhase,
        localItemProgress = if (clearLocal) null else localItemProgress,
        localItemEtaSeconds = if (clearLocal) null else localItemEtaSeconds
    )
}

private fun Throwable.toException(): Exception =
    this as? Exception ?: IllegalStateException(message)

data class LocalBatchPacingPolicy(
    val conserveDelayMs: Long = DEFAULT_CONSERVE_DELAY_MS,
    val coolingMaxWaitMs: Long = DEFAULT_COOLING_MAX_WAIT_MS,
    val coolingPollIntervalMs: Long = DEFAULT_COOLING_POLL_INTERVAL_MS
) {
    companion object {
        internal const val DEFAULT_CONSERVE_DELAY_MS = 1_500L
        internal const val DEFAULT_COOLING_MAX_WAIT_MS = 15_000L
        internal const val DEFAULT_COOLING_POLL_INTERVAL_MS = 2_000L
    }
}

// Execution engine for a single processing run, extracted verbatim from
// ProcessingViewModel.startProcessingInternal. It validates inputs, asks the
// planner for a ProcessingRunSetup, then drives the per-item loop (remote or
// native routing with mid-run remote fallback), output commit/discard,
// checkpointing and terminal state transitions — reporting every state change
// back to the owning ProcessingViewModel.
internal class ProcessingRunEngine(
    private val viewModel: ProcessingViewModel,
    private val planner: ProcessingRunPlanner,
    private val modelRepository: ModelProvider,
    private val nativeImageProcessingRepository: ImageProcessingStore,
    private val batchOutputRepository: BatchOutputStore,
    private val checkpointRepository: ProcessingCheckpointStore,
    private val coordinatorClient: CoordinatorClient?,
    private val logRepository: LogRepository,
    private val ioDispatcher: CoroutineDispatcher,
    private val defaultDispatcher: CoroutineDispatcher,
    private val stringProvider: StringProvider,
    private val devicePowerMonitor: DevicePowerSource? = null,
    private val localBatchPacingPolicy: LocalBatchPacingPolicy = LocalBatchPacingPolicy(),
    private val gpuIdleReleaseScheduler: GpuIdleReleaseScheduler? = null,
    private val maxInFlightLocalCommits: Int = DEFAULT_MAX_IN_FLIGHT_LOCAL_COMMITS
) {
    @Volatile
    private var activeLocalSession: ImageProcessingSession? = null

    internal fun cancelActiveLocalSession() {
        activeLocalSession?.cancel()
    }

    fun startProcessingInternal(
        imagePath: String,
        modelName: String,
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
    ): Boolean {
        if (imagePath.isBlank()) {
            logRepository.error("ProcessingViewModel", "Cannot start processing: no image selected")
            return false
        }
        if (retryFailedOnly && resumeCheckpoint == null) {
            logRepository.warning(
                "ProcessingViewModel",
                "Cannot run failed-only retry without checkpoint context"
            )
            return false
        }
        if (!resumePendingUris.isNullOrEmpty() && resumeCheckpoint == null) {
            logRepository.warning(
                "ProcessingViewModel",
                "Cannot resume selected pending items without checkpoint context"
            )
            return false
        }
        if (viewModel.isProcessingJobActive()) {
            return false
        }

        // Single source of truth for remote-vs-native routing: the coordinator is
        // "connected" iff a paired PC endpoint is set. The user "distributed"
        // toggle no longer overrides this — if the PC is reachable we use it,
        // otherwise we process on-device. Local-device-as-worker is gone.
        val useRemote = coordinatorClient?.isConnected() == true
        val effectiveDistributedMode = useRemote
        // AVIF 可写由真实能力决定：本地看构建期可选依赖（-Pupix.avifEncoder=true），
        // 远端看配对握手学到的 PC 编码能力位（CONNECT_RESPONSE），不再无脑假设。
        val pcAvifEncode = useRemote && PeerCapabilities.avifEncode
        batchOutputRepository.setWriteAvif(pcAvifEncode || NativeCapabilities.avifEncode)
        batchOutputRepository.setWriteGif(useRemote)
        // 跳过开关与目录扫描同规则：resume 还原 checkpoint 记录的值。
        val effectiveSkipSrMarked = resumeCheckpoint?.skipSrMarkedInputs ?: skipSrMarkedInputs
        val qualitySettings = nativeImageProcessingRepository.currentQualityEnhancementSettings()
        val effectiveTtaMode = ttaMode ?: qualitySettings.ttaMode
        val effectiveDoubleUpscale = doubleUpscale ?: qualitySettings.doubleUpscale

        fun failPreflight(errorMessage: String) {
            emitPreflightFailure(
                taskId = resumeCheckpoint?.taskId ?: UUID.randomUUID().toString(),
                queueItemId = queueItemId,
                imagePath = imagePath,
                modelName = modelName,
                distributedMode = effectiveDistributedMode,
                overwriteOriginal = overwriteOriginal,
                backupOriginal = backupOriginal,
                processNestedFolders = processNestedFolders,
                errorMessage = errorMessage
            )
        }

        // 快速失败路径保留在主线程：模型查表是内存操作。
        val modelInfo = modelRepository.getModelByName(modelName)
        if (modelInfo == null) {
            failPreflight(
                stringProvider.getString(R.string.processing_error_model_not_found, modelName)
            )
            return false
        }

        if (!pcAvifEncode && !NativeCapabilities.avifEncode &&
            batchOutputRepository.outputFormatSetting() == OutputImageFormat.AVIF
        ) {
            failPreflight(stringProvider.getString(R.string.processing_error_local_avif))
            return false
        }

        if (!useRemote && batchOutputRepository.outputFormatSetting() == OutputImageFormat.GIF) {
            failPreflight(stringProvider.getString(R.string.processing_error_local_gif))
            return false
        }

        val taskId = resumeCheckpoint?.taskId ?: UUID.randomUUID().toString()
        val createdAt = resumeCheckpoint?.createdAtEpochMs ?: System.currentTimeMillis()
        val modelBasePath = planner.modelBasePathFor(modelInfo)

        // 先亮出 RUNNING 占位任务：点击后立即反馈“进行中”，也让取消按钮可用。
        viewModel.updateUiState { state ->
            state.copy(
                task = ProcessingTask(
                    id = taskId,
                    imagePath = imagePath,
                    modelName = modelName,
                    distributedMode = effectiveDistributedMode,
                    overwriteOriginal = overwriteOriginal,
                    backupOriginal = backupOriginal,
                    processNestedFolders = processNestedFolders,
                    localPhase = if (!effectiveDistributedMode) LocalItemPhase.PREPARING else null,
                    progress = if (!effectiveDistributedMode) null else 0.0f,
                    status = ProcessingStatus.RUNNING
                ),
                isProcessing = true,
                lastRunOutcome = null
            )
        }

        viewModel.launchRun(queueItemId) {
            val directoryIndexScope = batchOutputRepository.beginDirectoryIndexScope()
            val enumerationCacheScope = planner.beginEnumerationCacheScope()
            try {
            // 规划阶段（整棵目录遍历 + 逐图解码探测 + 逐图 SAF 查询 + 输出目录
            // 准备）可能很慢，移到 run 协程内用 IO 调度器执行，绝不阻塞主线程。
            val setup = withContext(ioDispatcher) {
                planner.buildRunSetup(
                    imagePath = imagePath,
                    modelName = modelName,
                    requestedOutputDirectoryUri = outputDirectoryUri,
                    overwriteOriginal = overwriteOriginal,
                    backupOriginal = backupOriginal,
                    processNestedFolders = processNestedFolders,
                    skipSrMarkedInputs = skipSrMarkedInputs,
                    resumeCheckpoint = resumeCheckpoint,
                    retryFailedOnly = retryFailedOnly,
                    resumePendingUris = resumePendingUris
                )
            }
            if (setup == null) {
                logRepository.warning("ProcessingViewModel", "Unable to prepare processing inputs: $imagePath")
                val errorMessage = stringProvider.getString(R.string.queue_cannot_start_batch)
                emitTerminalFailure(
                    taskId = taskId,
                    queueItemId = queueItemId,
                    modelName = modelName,
                    errorMessage = errorMessage,
                    fallbackTask = ProcessingTask(
                        id = taskId,
                        imagePath = imagePath,
                        modelName = modelName,
                        distributedMode = effectiveDistributedMode,
                        progress = 0.0f,
                        status = ProcessingStatus.IDLE
                    )
                )
                return@launchRun
            }

            val outputDirectory = setup.outputDirectory
            val runImages = setup.runImages
            val allImages = setup.allImages
            val pendingImages = setup.pendingImages
            val totalItems = setup.totalItems
            val completedCount = setup.completedItems
            val srSkippedCount = setup.skippedItems
            val initialFailures = setup.failureDetails
            val initialFailureList = planner.orderedFailureDetails(initialFailures)
            val initialLastError = resumeCheckpoint?.lastErrorMessage

            if (pendingImages.isEmpty()) {
                if (srSkippedCount > 0) {
                    logRepository.info(
                        "ProcessingViewModel",
                        "Nothing to do: $srSkippedCount input(s) already super-resolved (marker), $totalItems total for source=$imagePath"
                    )
                }
                finalizeCompletedRun(
                    taskId = taskId,
                    queueItemId = queueItemId,
                    modelName = modelName,
                    outputDirectory = outputDirectory,
                    allImages = allImages,
                    totalItems = totalItems,
                    completionLogMessage = "All outputs already exist for source=$imagePath, outputDir=${outputDirectory.displayPath}"
                ) {
                    ProcessingTask(
                        id = taskId,
                        imagePath = imagePath,
                        modelName = modelName,
                        distributedMode = effectiveDistributedMode,
                        outputDirectory = outputDirectory.displayPath,
                        outputDirectoryUri = outputDirectory.outputDirectoryUri,
                        overwriteOriginal = outputDirectory.overwriteOriginal,
                        backupOriginal = outputDirectory.backupOriginal,
                        processNestedFolders = outputDirectory.processNestedFolders,
                        completedItems = totalItems,
                        pendingItems = 0,
                        totalItems = totalItems,
                        progress = 1.0f,
                        status = ProcessingStatus.COMPLETED
                    )
                }
                return@launchRun
            }

            viewModel.updateUiState { state ->
                state.copy(
                    task = ProcessingTask(
                        id = taskId,
                        imagePath = imagePath,
                        modelName = modelName,
                        distributedMode = effectiveDistributedMode,
                        outputDirectory = outputDirectory.displayPath,
                        outputDirectoryUri = outputDirectory.outputDirectoryUri,
                        overwriteOriginal = outputDirectory.overwriteOriginal,
                        backupOriginal = outputDirectory.backupOriginal,
                        processNestedFolders = outputDirectory.processNestedFolders,
                        skipSrMarkedInputs = effectiveSkipSrMarked,
                        currentItemName = runImages.firstOrNull()?.displayName,
                        completedItems = completedCount,
                        pendingItems = pendingImages.size,
                        failedItems = initialFailures.size,
                        skippedItems = srSkippedCount,
                        failureDetails = initialFailureList,
                        totalItems = totalItems,
                        localPhase = if (!effectiveDistributedMode) LocalItemPhase.PREPARING else null,
                        progress = if (!effectiveDistributedMode && completedCount == 0) {
                            null
                        } else {
                            planner.progressOf(completedCount, totalItems)
                        },
                        status = ProcessingStatus.RUNNING,
                        lastErrorMessage = initialLastError
                    ),
                    isProcessing = true
                )
            }
            logRepository.info(
                "ProcessingViewModel",
                "Started task $taskId with model=$modelName, total=$totalItems, completed=$completedCount, pending=${pendingImages.size}, run=${runImages.size}, skippedSr=$srSkippedCount, retryFailedOnly=$retryFailedOnly, outputDir=${outputDirectory.displayPath}"
            )

            var successfulCount = completedCount
            var lastError: String? = initialLastError
            val pendingByUri = LinkedHashMap<String, ResolvedImageInput>()
            pendingImages.forEach { pendingByUri[it.uri.toString()] = it }
            val failureDetailsByUri = initialFailures.toMutableMap()
            // Per-image routing mode, fixed for the whole run: a PC failure
            // aborts the batch with an error instead of silently falling back.
            val remoteRouting = effectiveDistributedMode
            var processingSession: ImageProcessingSession? = null
            // 远程流水线状态：remoteInFlight 是"已上传、待收结果"的任务，
            // remoteUploads 是按提交顺序排队的提前上传作业。索引 ↔ 输入
            // 的对应关系由 RemoteUploadWindow 唯一决定（PC 按提交顺序回帧，
            // 收错一张就会把 A 的成果写进 B 的文件）。深度 1 上传 N+1、深度 2
            // 再上传 N+2，与"收 N + 写盘 N + SAF 提交 N"并行，逐张周期收敛到
            // max(PC 推理, PC 编码+回传)。上传链串行（每个作业先 join 上一个），
            // 保证 wire 顺序 == 队列顺序且 DATA 帧永不交错（同一条 TCP 流上
            // 并发的两个 CLIENT_SUBMIT 会交错分块帧、颠倒 FIFO staging）。
            // remoteSendAheadError 非空 = 上传失败（发前路径不做任何会话恢复），
            // 循环下一迭代按当前图失败上报并终止批次。
            var remoteInFlight: CoordinatorClient.RemoteTask? = null
            val remoteUploads = ArrayDeque<
                kotlinx.coroutines.Deferred<Result<CoordinatorClient.RemoteTask>>>()
            var lastAheadUpload: kotlinx.coroutines.Deferred<Result<CoordinatorClient.RemoteTask>>? = null
            var remoteSendAheadError: Exception? = null

            // 提交（落盘）流水线：commit 是纯文件 IO（SAF copy/MediaStore/
            // rename），不在 GPU/网络关键路径上。远程与本地路径均将其异步入
            // 串行通道（Semaphore(1)），成功计数/pending 移除/checkpoint delta
            // 一并延后到收割点；本地路径额外施加有界在途上限，避免慢存储时
            // 编码字节在堆上无限积压。批次终态判定前全量收割，保证 checkpoint
            // 与磁盘一致；取消时仅结算已完成项并立即释放未提交的内存字节缓冲。
            val pendingCommits = mutableListOf<QueuedCommit>()
            val commitLimiter = Semaphore(1)
            val localCommitCapacity = maxInFlightLocalCommits.coerceAtLeast(1)
            val committedOutputs = LinkedHashSet<String>()
            val committedComparePairs = LinkedHashMap<String, String>()
            var lastCommittedOutputUri: String? = null
            var lastCommittedInputUri: String? = null

            fun flushQueueOutputUris() {
                if (committedOutputs.isEmpty() && lastCommittedOutputUri.isNullOrBlank()) return
                recordQueueOutputUri(
                    queueItemId = queueItemId,
                    outputUri = lastCommittedOutputUri,
                    inputUri = lastCommittedInputUri,
                    outputUris = if (committedOutputs.isNotEmpty()) committedOutputs.toList() else null,
                    outputInputUris = if (committedComparePairs.isNotEmpty()) committedComparePairs.toMap() else null,
                    mergeOutputUris = true
                )
            }

            // Persists a checkpoint reflecting the run's current progress. The
            // run-invariant fields are captured here; the mutable progress
            // (successfulCount / pendingByUri / failureDetailsByUri / lastError)
            // is read at invocation time, so every call site is a one-liner.
            suspend fun saveCheckpointSnapshot(pausedThermal: Boolean = false) {
                planner.saveCheckpointSnapshot(
                    taskId = taskId,
                    queueItemId = queueItemId,
                    imagePath = imagePath,
                    modelName = modelName,
                    distributedMode = effectiveDistributedMode,
                    totalItems = totalItems,
                    completedItems = successfulCount,
                    outputDirectory = outputDirectory.displayPath,
                    outputDirectoryUri = outputDirectory.outputDirectoryUri,
                    overwriteOriginal = outputDirectory.overwriteOriginal,
                    backupOriginal = outputDirectory.backupOriginal,
                    processNestedFolders = outputDirectory.processNestedFolders,
                    skipSrMarkedInputs = effectiveSkipSrMarked,
                    createdAtEpochMs = createdAt,
                    pendingImages = pendingByUri.values.toList(),
                    failureDetails = failureDetailsByUri,
                    lastErrorMessage = lastError,
                    pausedThermal = pausedThermal
                )
            }

            // Initial checkpoint (moved into the run coroutine so the disk
            // write happens off the main thread via persistCheckpoint).
            try {
                saveCheckpointSnapshot()
            } catch (cancellationException: CancellationException) {
                throw cancellationException
            } catch (exception: Exception) {
                val errorMessage = exception.message
                    ?: stringProvider.getString(R.string.processing_error_unknown_failure)
                logRepository.error(
                    "ProcessingViewModel",
                    "Failed to persist initial task checkpoint: $errorMessage"
                )
                viewModel.updateUiState { state ->
                    val currentTask = state.task ?: return@updateUiState state
                    state.copy(
                        task = currentTask.copy(
                            status = ProcessingStatus.FAILED,
                            lastErrorMessage = errorMessage,
                            currentItemName = null
                        ),
                        isProcessing = false
                    )
                }
                return@launchRun
            }
            suspend fun recordItemFailure(
                item: ResolvedImageInput,
                outputFile: java.io.File,
                errorMessage: String
            ): ProcessingFailureDetail {
                lastError = errorMessage
                val failedItemUri = item.uri.toString()
                val previousAttempts = failureDetailsByUri[failedItemUri]?.attempts ?: 0
                val failureDetail = ProcessingFailureDetail(
                    uri = failedItemUri,
                    displayName = item.displayName,
                    errorMessage = errorMessage,
                    attempts = previousAttempts + 1
                )
                failureDetailsByUri[failedItemUri] = failureDetail
                withContext(ioDispatcher) {
                    batchOutputRepository.discardOutputFile(outputFile)
                }
                return failureDetail
            }

            suspend fun applyCommitOutcome(
                item: ResolvedImageInput,
                outputFile: java.io.File,
                elapsedMs: Long,
                commitResult: Result<String>,
                fallbackDestination: String = outputFile.absolutePath,
                asyncCommit: Boolean = false,
                onCompleted: ((String) -> Unit)? = null,
                onFailed: ((ProcessingFailureDetail) -> Unit)? = null
            ) {
                val itemUri = item.uri.toString()
                if (commitResult.isSuccess) {
                    successfulCount += 1
                    pendingByUri.remove(itemUri)
                    failureDetailsByUri.remove(itemUri)
                    onCompleted?.invoke(itemUri)
                    val destination = commitResult.getOrNull() ?: fallbackDestination
                    if (destination.isNotBlank()) {
                        committedOutputs.add(destination)
                    }
                    val commitModeSuffix = if (asyncCommit) " committed async" else ""
                    logRepository.info(
                        "ProcessingViewModel",
                        "Processed ${item.displayName} -> $destination (${elapsedMs}ms$commitModeSuffix, done=$successfulCount/$totalItems, pending=${pendingByUri.size})"
                    )
                    val pairedInput = resolvePairedInputUri(
                        inputUri = itemUri,
                        outputUri = destination,
                        overwriteOriginal = outputDirectory.overwriteOriginal,
                        backupOriginal = outputDirectory.backupOriginal
                    )
                    if (destination.isNotBlank() && !pairedInput.isNullOrBlank() && pairedInput != destination) {
                        committedComparePairs[destination] = pairedInput
                    }
                    lastCommittedOutputUri = destination
                    lastCommittedInputUri = pairedInput
                } else {
                    val errText = commitResult.exceptionOrNull()?.message
                        ?: stringProvider.getString(R.string.processing_error_save_output)
                    val failureDetail = recordItemFailure(
                        item = item,
                        outputFile = outputFile,
                        errorMessage = errText
                    )
                    onFailed?.invoke(failureDetail)
                    logRepository.error(
                        "ProcessingViewModel",
                        "Failed to store output for ${item.displayName}: $lastError (pending=${pendingByUri.size})"
                    )
                }
            }

            fun publishTaskProgress(
                currentItemName: String? = null,
                clearRemoteProgress: Boolean = false,
                clearLocalProgress: Boolean = false
            ) {
                viewModel.updateUiState { state ->
                    val currentTask = state.task ?: return@updateUiState state
                    val orderedFailures = planner.orderedFailureDetails(failureDetailsByUri)
                    state.copy(
                        task = currentTask.copy(
                            progress = planner.progressOf(successfulCount, totalItems),
                            currentItemName = currentItemName ?: currentTask.currentItemName,
                            completedItems = successfulCount,
                            pendingItems = pendingByUri.size,
                            failedItems = orderedFailures.size,
                            failureDetails = orderedFailures,
                            lastErrorMessage = lastError
                        ).clearItemProgress(
                            clearRemote = clearRemoteProgress,
                            clearLocal = clearLocalProgress
                        )
                    )
                }
            }

            // Apply the bookkeeping of finished commit jobs: success bumps the
            // counter and shrinks the pending set (checkpoint + UI follow),
            // failure records the item and discards its staging file. In FIFO
            // order — the commit channel is serial, so completion order equals
            // enqueue order. waitAll=false only reaps what already finished
            // (per-round opportunity) unless pendingCommits exceeds maxRemaining
            // (backpressure bound); waitAll=true suspends until every queued
            // commit is settled (PC-failure exit, thermal pause, terminal state).
            suspend fun drainCompletedCommits(
                waitAll: Boolean,
                maxRemaining: Int = Int.MAX_VALUE
            ) {
                var drainedAny = false
                while (pendingCommits.isNotEmpty()) {
                    val head = pendingCommits.first()
                    val mustWaitForCapacity = pendingCommits.size > maxRemaining
                    if (!waitAll && !mustWaitForCapacity && !head.job.isCompleted) {
                        break
                    }
                    pendingCommits.removeAt(0)
                    val commitResult = try {
                        head.job.await()
                    } finally {
                        head.releasePayload()
                    }
                    var completedUri: String? = null
                    var failedItem: ProcessingFailureDetail? = null
                    applyCommitOutcome(
                        item = head.item,
                        outputFile = head.outputFile,
                        elapsedMs = head.elapsedMs,
                        commitResult = commitResult,
                        asyncCommit = true,
                        onCompleted = { completedUri = it },
                        onFailed = { failedItem = it }
                    )
                    if (completedUri != null || failedItem != null) {
                        drainedAny = true
                        checkpointRepository.appendCheckpointDelta(
                            ProcessingCheckpointDelta(
                                taskId = taskId,
                                completedUris = listOfNotNull(completedUri),
                                failedItems = listOfNotNull(failedItem),
                                lastErrorMessage = failedItem?.errorMessage,
                                updatedAtEpochMs = System.currentTimeMillis()
                            )
                        )
                    }
                }
                if (drainedAny) {
                    publishTaskProgress(currentItemName = null, clearRemoteProgress = false)
                }
            }

            // On cancellation or unexpected error, record only commits that have
            // already settled cleanly and immediately cancel/release all other
            // queued commits and their in-memory byte buffers.
            suspend fun settleCompletedAndReleasePendingCommits() {
                var settledAny = false
                val iterator = pendingCommits.iterator()
                while (iterator.hasNext()) {
                    val entry = iterator.next()
                    iterator.remove()
                    if (entry.job.isCompleted && !entry.job.isCancelled) {
                        val commitResult = try {
                            entry.job.await()
                        } catch (_: CancellationException) {
                            entry.releasePayload()
                            continue
                        } finally {
                            entry.releasePayload()
                        }
                        settledAny = true
                        applyCommitOutcome(
                            item = entry.item,
                            outputFile = entry.outputFile,
                            elapsedMs = entry.elapsedMs,
                            commitResult = commitResult,
                            asyncCommit = true
                        )
                    } else {
                        entry.releasePayload()
                        entry.job.cancel()
                    }
                }
                if (settledAny) {
                    publishTaskProgress(currentItemName = null, clearRemoteProgress = false)
                }
            }

            val powerMonitorHandle = if (!remoteRouting) {
                devicePowerMonitor?.startMonitoring()
            } else {
                null
            }
            var pausedForThermal = false
            try {
                if (remoteRouting) {
                    // remoteRouting == true only when coordinatorClient != null
                    // (invariant: effectiveDistributedMode = coordinatorClient?.isConnected() == true).
                    val endpoint = coordinatorClient?.activeDeviceId().orEmpty()
                    logRepository.info(
                        "ProcessingViewModel",
                        "Remote mode: routing tasks to coordinator $endpoint"
                    )
                } else {
                    logRepository.info(
                        "ProcessingViewModel",
                        "Native mode: processing on device (tta=$effectiveTtaMode, doubleUpscale=$effectiveDoubleUpscale)"
                    )
                }

                if (!remoteRouting &&
                    devicePowerMonitor?.sampleBetweenItems() == DevicePowerTier.CRITICAL
                ) {
                    pausedForThermal = true
                    logRepository.warning(
                        "ProcessingViewModel",
                        "Device thermal status is CRITICAL before starting local batch; pausing cleanly ($successfulCount/$totalItems completed)"
                    )
                }

                suspend fun ensureLocalSessionOpen(): Boolean {
                    if (processingSession != null) {
                        return true
                    }
                    viewModel.updateUiState { state ->
                        val currentTask = state.task ?: return@updateUiState state
                        state.copy(
                            task = currentTask.copy(
                                localPhase = LocalItemPhase.LOADING_MODEL,
                                localItemProgress = null,
                                localItemEtaSeconds = null,
                                progress = if (successfulCount > 0) {
                                    planner.progressOf(successfulCount, totalItems)
                                } else {
                                    null
                                }
                            )
                        )
                    }
                    // openSession 里的 nativeInit/nativeLoadModel 是阻塞调用，
                    // 不响应协程取消；withContext 的 prompt cancellation 会在
                    // 返回处丢弃已赋值的 session，此时若不显式释放，native 引擎
                    // （含已加载模型/Vulkan 资源）就永久泄漏——finally 里的
                    // processingSession 还是 null。close() 自身幂等。
                    var openedSession: ImageProcessingSession? = null
                    try {
                        withContext(defaultDispatcher) {
                            openedSession = nativeImageProcessingRepository.openSession(
                                modelName = modelName,
                                modelBasePath = modelBasePath,
                                preferGpu = true,
                                ttaMode = effectiveTtaMode,
                                doubleUpscale = effectiveDoubleUpscale
                            )
                        }
                    } catch (cancellationException: CancellationException) {
                        withContext(NonCancellable + defaultDispatcher) {
                            openedSession?.cancel()
                            openedSession?.close()
                        }
                        throw cancellationException
                    }
                    processingSession = openedSession
                    activeLocalSession = openedSession
                    if (!isActive) {
                        openedSession?.cancel()
                        throw CancellationException("Local processing canceled")
                    }

                    if (processingSession == null) {
                        val errorMessage = stringProvider.getString(
                            R.string.processing_error_native_session, modelName
                        )
                        lastError = errorMessage
                        logRepository.error("ProcessingViewModel", errorMessage)
                        flushQueueOutputUris()
                        saveCheckpointSnapshot()
                        val savedOutputUris = committedOutputs.toList()
                        val savedOutputUri = savedOutputUris.firstOrNull() ?: lastCommittedOutputUri
                        val savedComparePairs = committedComparePairs.toMap()
                        val savedInputUri = savedOutputUri?.let { savedComparePairs[it] } ?: lastCommittedInputUri
                        emitTerminalFailure(
                            taskId = taskId,
                            queueItemId = queueItemId,
                            modelName = modelName,
                            completedItems = successfulCount,
                            totalItems = totalItems,
                            pendingItems = pendingByUri.size,
                            failureDetails = planner.orderedFailureDetails(failureDetailsByUri),
                            progress = planner.progressOf(successfulCount, totalItems),
                            errorMessage = errorMessage,
                            outputUri = savedOutputUri,
                            inputUri = savedInputUri,
                            outputUris = savedOutputUris,
                            outputInputUris = savedComparePairs,
                            clearLocalProgress = true
                        )
                        return false
                    }
                    return true
                }

                if (!remoteRouting && !pausedForThermal) {
                    if (!ensureLocalSessionOpen()) {
                        return@launchRun
                    }
                }

                // 远程模式先把第一张上传（握手/配对在这条会话上只发生一次），
                // 之后的循环里每轮：收结果 → 上传下一张 → 写盘当前张。
                if (remoteRouting) {
                    remoteInFlight = withContext(ioDispatcher) {
                        val begun = submitRemoteTask(
                            input = runImages.first(),
                            outputDirectory = outputDirectory,
                            modelName = modelName,
                            ahead = false
                        )
                        remoteSendAheadError = begun.exceptionOrNull()?.toException()
                        begun.getOrNull()
                    }
                }

                // 流水线深度来自 PC 的 CONNECT_RESPONSE（握手/配对已随首发
                // 上传完成，PeerCapabilities 此刻已刷新）；窗口的索引↔输入
                // 对应关系在整个批次内固定。
                val remoteUploadWindow = RemoteUploadWindow(
                    aheadDepth = when {
                        PeerCapabilities.deepPipeline -> 2
                        PeerCapabilities.submitAhead -> 1
                        else -> 0
                    },
                    itemCount = runImages.size
                )

                for ((itemIndex, item) in runImages.withIndex()) {
                    if (pausedForThermal) {
                        break
                    }
                    if (!isActive) {
                        return@launchRun
                    }
                    if (!remoteRouting && itemIndex == 0 &&
                        devicePowerMonitor?.sampleBetweenItems() == DevicePowerTier.CRITICAL
                    ) {
                        pausedForThermal = true
                        logRepository.warning(
                            "ProcessingViewModel",
                            "Device thermal status is CRITICAL before starting local batch; pausing cleanly ($successfulCount/$totalItems completed)"
                        )
                        break
                    }
                    // 先收割上一拍已完成的异步 commit:成功计数/进度及时推进。
                    // 本地路径同时在下一张推理前执行有界背压，避免编码字节无限积压。
                    drainCompletedCommits(
                        waitAll = false,
                        maxRemaining = if (remoteRouting) Int.MAX_VALUE else localCommitCapacity - 1
                    )

                    if (!remoteRouting && processingSession == null) {
                        if (!ensureLocalSessionOpen()) {
                            return@launchRun
                        }
                    }

                    val completedOrQueuedForProgress = successfulCount + pendingCommits.size
                    viewModel.updateUiState { state ->
                        val currentTask = state.task ?: return@updateUiState state
                        state.copy(
                            task = currentTask
                                .clearItemProgress(clearRemote = true, clearLocal = true)
                                .copy(
                                    currentItemName = item.displayName,
                                    pendingItems = pendingByUri.size,
                                    localPhase = if (!remoteRouting) LocalItemPhase.PREPARING else null,
                                    progress = if (!remoteRouting && completedOrQueuedForProgress == 0) {
                                        null
                                    } else {
                                        planner.progressOf(completedOrQueuedForProgress, totalItems)
                                    }
                                )
                        )
                    }

                    // 远程路径需要临时目录承载暂存文件；本地路径直写内存字节，不创建暂存目录。
                    val outputFile = if (remoteRouting) {
                        withContext(ioDispatcher) {
                            batchOutputRepository.outputFileFor(outputDirectory = outputDirectory, input = item)
                        }
                    } else {
                        batchOutputRepository.stagingFileFor(
                            outputDirectory = outputDirectory,
                            input = item,
                            createDirectory = false
                        )
                    }

                    val startedAt = System.currentTimeMillis()
                    val currentSession = processingSession
                    val thermalAborted = AtomicBoolean(false)
                    // 远程路径是阻塞文件读 + 阻塞 JNI 网络，归 IO 调度器；
                    // 本地路径是 CPU 密集的 JNI 推理，保持在 defaultDispatcher。
                    val result = if (remoteRouting) {
                        val flight = remoteInFlight
                        if (flight == null) {
                            // send-ahead 已在上轮失败：按当前图失败上报并终止批次。
                            Result.failure<NativeProcessResult>(
                                remoteSendAheadError
                                    ?: IllegalStateException(
                                        stringProvider.getString(R.string.processing_error_remote_upload_failed)
                                    )
                            )
                        } else {
                    withContext(ioDispatcher) {
                        // 深度0（旧 PC，无发前窗口）：预取下一张原图字节，与
                        // PC 处理当前张重叠；上传在收完结果后串行进行。
                        if (remoteUploadWindow.aheadDepth == 0 && itemIndex + 1 < runImages.size) {
                            coordinatorClient!!.prefetchRemoteInput(runImages[itemIndex + 1])
                        }
                        // 补齐发前上传窗口：本轮要提前上传的索引由窗口决定
                        // （深度1 → N+1；深度2 → N+1、N+2）。每个作业先 join
                        // 上一个作业再发送，因此提交顺序 == 队列顺序，同一条
                        // 会话上不会有两个 CLIENT_SUBMIT 交错。
                        remoteUploadWindow.uploadsForRound(itemIndex).forEach { aheadIndex ->
                            val previousUpload = lastAheadUpload
                            val uploadJob = async(ioDispatcher) {
                                previousUpload?.join()
                                submitRemoteTask(
                                    input = runImages[aheadIndex],
                                    outputDirectory = outputDirectory,
                                    modelName = modelName,
                                    ahead = true
                                )
                            }
                            lastAheadUpload = uploadJob
                            remoteUploads.addLast(uploadJob)
                        }
                        val fetchResult = flight.awaitResult { stage, percent, eta ->
                            updateItemProgress(
                                isRemote = true,
                                stage = stage,
                                percent = percent,
                                etaSeconds = eta,
                                completedItems = successfulCount,
                                totalItems = totalItems
                            )
                        }
                        // 收完结果 N：窗口推进到下一张待收任务——队首已传完
                        // 的 submission 直接接棒；没有提前上传时（深度0 或
                        // 窗口尾部）在这里同步补一次上传。先落地窗口状态再
                        // 写盘：失败尽早进入 remoteSendAheadError 供下轮上报。
                        val successor = remoteUploadWindow.advanceAfterResult(itemIndex)
                        if (successor != null) {
                            val begun = if (successor.uploadedAhead) {
                                remoteUploads.removeFirst().await()
                            } else {
                                submitRemoteTask(
                                    input = runImages[successor.index],
                                    outputDirectory = outputDirectory,
                                    modelName = modelName,
                                    ahead = false
                                )
                            }
                            remoteInFlight = begun.getOrNull()
                            remoteSendAheadError = begun.exceptionOrNull()?.toException()
                            if (begun.isFailure) {
                                logRepository.error(
                                    "ProcessingRunEngine",
                                    "Send-ahead upload failed: ${begun.exceptionOrNull()?.message}"
                                )
                            }
                        }
                        fetchResult.fold(
                            onSuccess = { encoded -> flight.persist(encoded, outputFile) },
                            onFailure = { Result.failure(it) }
                        )
                    }
                        }
                    } else {
                        withContext(defaultDispatcher) {
                            val sessionForAhead = checkNotNull(currentSession)
                            // 本地 depth-1 流水线：仅在 NORMAL 电源/热等级下并发预解码
                            // 下一张，避免省电模式或中高热压时 CPU 解码与 GPU 推理叠加。
                            val allowPrefetch =
                                (devicePowerMonitor?.powerTier?.value ?: DevicePowerTier.NORMAL) ==
                                    DevicePowerTier.NORMAL
                            val decodeAheadJob = if (allowPrefetch) {
                                runImages.getOrNull(itemIndex + 1)?.let { next ->
                                    async(ioDispatcher) { sessionForAhead.prefetch(next) }
                                }
                            } else {
                                null
                            }
                            val thermalWatchJob = devicePowerMonitor?.let { monitor ->
                                launch(start = CoroutineStart.UNDISPATCHED) {
                                    monitor.powerTier.first { it == DevicePowerTier.CRITICAL }
                                    thermalAborted.set(true)
                                    sessionForAhead.cancel()
                                }
                            }
                            try {
                                val result = try {
                                    sessionForAhead.processToBytes(
                                        input = item,
                                        outputFile = outputFile,
                                        onProgress = { stage, percent, etaSeconds ->
                                            updateItemProgress(
                                                isRemote = false,
                                                stage = stage,
                                                percent = percent,
                                                etaSeconds = etaSeconds,
                                                completedItems = completedOrQueuedForProgress,
                                                totalItems = totalItems
                                            )
                                        }
                                    )
                                } finally {
                                    thermalWatchJob?.cancel()
                                }
                                if (!isActive ||
                                    thermalAborted.get() ||
                                    result.exceptionOrNull() is CancellationException
                                ) {
                                    decodeAheadJob?.cancel()
                                } else {
                                    decodeAheadJob?.join()
                                }
                                result
                            } finally {
                                thermalWatchJob?.cancel()
                                if (!isActive || thermalAborted.get()) {
                                    decodeAheadJob?.cancel()
                                }
                            }
                        }
                    }

                    if (!remoteRouting &&
                        thermalAborted.get() &&
                        result.exceptionOrNull() is CancellationException
                    ) {
                        if (!isActive || viewModel.currentUiState().isCanceling) {
                            throw CancellationException("Local processing canceled")
                        }
                        withContext(ioDispatcher) {
                            batchOutputRepository.discardOutputFile(outputFile)
                        }
                        pausedForThermal = true
                        logRepository.warning(
                            "ProcessingViewModel",
                            "Device thermal status escalated to CRITICAL while processing ${item.displayName}; pausing cleanly ($successfulCount/$totalItems completed)"
                        )
                        break
                    }

                    // PC 处理失败：直接报错并终止批次，不回退手机本地。
                    // 静默回退会掩盖 PC 端问题，且手机 CPU 处理大图极慢。
                    if (remoteRouting && result.isFailure) {
                        batchOutputRepository.setWriteGif(false)
                        val reason = result.exceptionOrNull()?.message
                            ?: stringProvider.getString(R.string.processing_error_unknown_processing)
                        val errText = stringProvider.getString(R.string.processing_error_pc_failed, reason)
                        recordItemFailure(
                            item = item,
                            outputFile = outputFile,
                            errorMessage = errText
                        )
                        saveCheckpointSnapshot()
                        publishTaskProgress(currentItemName = null, clearRemoteProgress = true)
                        viewModel.emitRemoteFallbackMessage(errText)
                        logRepository.error(
                            "ProcessingViewModel",
                            "Remote processing failed for ${item.displayName}, aborting batch: $errText"
                        )
                        // 已推理完成的结果仍尽力提交完再退(成果不因 PC 故障
                        // 丢弃);它们的成败同样进 failureDetails/checkpoint。
                        drainCompletedCommits(waitAll = true)
                        break
                    }
                    val elapsedMs = System.currentTimeMillis() - startedAt
                    var localFailedItem: ProcessingFailureDetail? = null

                    if (result.isSuccess) {
                        if (remoteRouting) {
                            // 远程路径:commit 异步入串行通道,与 PC 推理/
                            // 收流重叠;记账延后到收割点(循环头/终态前)。
                            val queued = QueuedCommit(
                                item = item,
                                outputFile = outputFile,
                                elapsedMs = elapsedMs,
                                job = async(ioDispatcher) {
                                    commitLimiter.withPermit {
                                        batchOutputRepository.commitOutput(
                                            outputDirectory = outputDirectory,
                                            input = item,
                                            outputFile = outputFile
                                        )
                                    }
                                }
                            )
                            pendingCommits.add(queued)
                        } else {
                            // 本地路径:校验后的编码字节直交有界异步串行提交通道,
                            // 与下一张推理重叠;提交完成或取消后立即释放字节数组引用。
                            val encodedBytes = result.getOrNull()?.encodedBytes
                            val queued = if (encodedBytes != null) {
                                val payloadRef = AtomicReference<ByteArray?>(encodedBytes)
                                QueuedCommit(
                                    item = item,
                                    outputFile = outputFile,
                                    elapsedMs = elapsedMs,
                                    releasePayload = { payloadRef.set(null) },
                                    job = async(ioDispatcher) {
                                        try {
                                            commitLimiter.withPermit {
                                                val bytes = payloadRef.getAndSet(null)
                                                    ?: throw CancellationException("Local output payload released")
                                                batchOutputRepository.commitOutputBytes(
                                                    outputDirectory = outputDirectory,
                                                    input = item,
                                                    encodedBytes = bytes
                                                )
                                            }
                                        } finally {
                                            payloadRef.set(null)
                                        }
                                    }
                                )
                            } else {
                                QueuedCommit(
                                    item = item,
                                    outputFile = outputFile,
                                    elapsedMs = elapsedMs,
                                    job = async(ioDispatcher) {
                                        commitLimiter.withPermit {
                                            batchOutputRepository.commitOutput(
                                                outputDirectory = outputDirectory,
                                                input = item,
                                                outputFile = outputFile
                                            )
                                        }
                                    }
                                )
                            }
                            pendingCommits.add(queued)
                        }
                    } else {
                        val errText = result.exceptionOrNull()?.message
                            ?: stringProvider.getString(R.string.processing_error_unknown_processing)
                        localFailedItem = recordItemFailure(
                            item = item,
                            outputFile = outputFile,
                            errorMessage = errText
                        )
                        logRepository.error(
                            "ProcessingViewModel",
                            "Failed to process ${item.displayName}: $lastError (pending=${pendingByUri.size})"
                        )
                    }
                    // 异步 commit 的成功/失败 checkpoint delta 随 drainCompletedCommits 追加;
                    // 本地推理直接失败的项未进入提交队列，在此立即追加增量 delta。
                    if (!remoteRouting && localFailedItem != null) {
                        checkpointRepository.appendCheckpointDelta(
                            ProcessingCheckpointDelta(
                                taskId = taskId,
                                completedUris = emptyList(),
                                failedItems = listOf(localFailedItem),
                                lastErrorMessage = localFailedItem.errorMessage,
                                updatedAtEpochMs = System.currentTimeMillis()
                            )
                        )
                    }

                    publishTaskProgress(
                        currentItemName = item.displayName,
                        clearRemoteProgress = true,
                        clearLocalProgress = true
                    )

                    if (!remoteRouting && itemIndex + 1 < runImages.size && devicePowerMonitor != null) {
                        val shouldPauseForThermal = paceBetweenLocalItems(
                            powerMonitor = devicePowerMonitor,
                            completedItems = successfulCount,
                            totalItems = totalItems,
                            onEnterCooling = {
                                val sessionToClose = processingSession
                                if (sessionToClose != null) {
                                    processingSession = null
                                    if (activeLocalSession === sessionToClose) {
                                        activeLocalSession = null
                                    }
                                    withContext(NonCancellable + defaultDispatcher) {
                                        sessionToClose.close()
                                    }
                                }
                                dispatchCooldownGpuRelease()
                            }
                        )
                        if (shouldPauseForThermal) {
                            pausedForThermal = true
                            break
                        }
                    }
                }

                // 终态前全量收割:最后几张的 commit(以及任意仍在飞的任务)
                // 必须全部落账,pendingByUri/失败清单才反映磁盘真实状态。
                drainCompletedCommits(waitAll = true)

                if (pendingByUri.isEmpty()) {
                    finalizeCompletedRun(
                        taskId = taskId,
                        queueItemId = queueItemId,
                        modelName = modelName,
                        outputDirectory = outputDirectory,
                        allImages = allImages,
                        totalItems = totalItems,
                        committedOutputs = committedOutputs,
                        committedComparePairs = committedComparePairs,
                        completionLogMessage = "Task $taskId completed, outputDir=${outputDirectory.displayPath}"
                    ) { currentTask ->
                        currentTask?.copy(
                            status = ProcessingStatus.COMPLETED,
                            progress = 1.0f,
                            completedItems = totalItems,
                            pendingItems = 0,
                            failedItems = 0,
                            failureDetails = emptyList(),
                            currentItemName = null,
                            lastErrorMessage = null
                        )?.clearItemProgress(clearRemote = true, clearLocal = true)
                    }
                } else {
                    // 部分完成/存在待重试项退出前做一次全量快照，压缩 journal 并刷新
                    // checkpointRepository.checkpoint 供 CheckpointSection 展示。
                    flushQueueOutputUris()
                    val hasFailedPending = failureDetailsByUri.isNotEmpty()
                    val isThermalPause = pausedForThermal && !hasFailedPending
                    saveCheckpointSnapshot(pausedThermal = isThermalPause)
                    val terminalStatus = when {
                        hasFailedPending && successfulCount > 0 -> ProcessingStatus.PARTIAL_FAILURE
                        hasFailedPending -> ProcessingStatus.FAILED
                        isThermalPause -> ProcessingStatus.PAUSED_THERMAL
                        else -> ProcessingStatus.IDLE
                    }
                    val savedOutputUris = committedOutputs.toList()
                    val savedOutputUri = savedOutputUris.firstOrNull() ?: lastCommittedOutputUri
                    val savedComparePairs = committedComparePairs.toMap()
                    val savedInputUri = savedOutputUri?.let { savedComparePairs[it] } ?: lastCommittedInputUri
                    emitTerminalFailure(
                        taskId = taskId,
                        queueItemId = queueItemId,
                        modelName = modelName,
                        status = terminalStatus,
                        completedItems = successfulCount,
                        totalItems = totalItems,
                        pendingItems = pendingByUri.size,
                        failureDetails = planner.orderedFailureDetails(failureDetailsByUri),
                        progress = planner.progressOf(successfulCount, totalItems),
                        errorMessage = if (hasFailedPending) lastError else null,
                        outputUri = savedOutputUri,
                        inputUri = savedInputUri,
                        outputUris = savedOutputUris,
                        outputInputUris = savedComparePairs,
                        clearRemoteProgress = true,
                        clearLocalProgress = true,
                        updateOutcome = hasFailedPending || isThermalPause
                    )
                    if (hasFailedPending) {
                        logRepository.warning(
                            "ProcessingViewModel",
                            "Task $taskId finished with failed pending items (${successfulCount}/$totalItems success, pending=${pendingByUri.size}, failed=${failureDetailsByUri.size}). Resume is available."
                        )
                    } else if (isThermalPause) {
                        logRepository.warning(
                            "ProcessingViewModel",
                            "Task $taskId paused due to critical thermal status (${successfulCount}/$totalItems success, pending=${pendingByUri.size}). Resume is available."
                        )
                    } else {
                        logRepository.info(
                            "ProcessingViewModel",
                            "Task $taskId finished with deferred pending items only (${successfulCount}/$totalItems success, pending=${pendingByUri.size}). Resume is available."
                        )
                    }
                }
            } catch (cancellationException: CancellationException) {
                // The coroutine is already cancelled; wrap in NonCancellable so
                // settled commits are recorded, queued byte buffers are released,
                // and the final checkpoint still reaches disk before rethrowing.
                withContext(NonCancellable) {
                    settleCompletedAndReleasePendingCommits()
                    flushQueueOutputUris()
                    try {
                        saveCheckpointSnapshot()
                    } catch (checkpointFailure: Exception) {
                        logRepository.error(
                            "ProcessingViewModel",
                            "Failed to persist canceled task checkpoint: ${checkpointFailure.message}"
                        )
                    }
                }
                logRepository.warning("ProcessingViewModel", "Task $taskId canceled")
                throw cancellationException
            } catch (throwable: Throwable) {
                val errorMessage = throwable.message
                    ?: stringProvider.getString(R.string.processing_error_unknown_failure)
                lastError = errorMessage
                settleCompletedAndReleasePendingCommits()
                flushQueueOutputUris()
                try {
                    saveCheckpointSnapshot()
                } catch (checkpointFailure: Exception) {
                    throwable.addSuppressed(checkpointFailure)
                    logRepository.error(
                        "ProcessingViewModel",
                        "Failed to persist failed task checkpoint: ${checkpointFailure.message}"
                    )
                }
                val savedOutputUris = committedOutputs.toList()
                val savedOutputUri = savedOutputUris.firstOrNull() ?: lastCommittedOutputUri
                val savedComparePairs = committedComparePairs.toMap()
                val savedInputUri = savedOutputUri?.let { savedComparePairs[it] } ?: lastCommittedInputUri
                val unexpectedStatus = if (successfulCount > 0) {
                    ProcessingStatus.PARTIAL_FAILURE
                } else {
                    ProcessingStatus.FAILED
                }
                emitTerminalFailure(
                    taskId = taskId,
                    queueItemId = queueItemId,
                    modelName = modelName,
                    status = unexpectedStatus,
                    completedItems = successfulCount,
                    totalItems = totalItems,
                    pendingItems = pendingByUri.size,
                    failureDetails = planner.orderedFailureDetails(failureDetailsByUri),
                    progress = planner.progressOf(successfulCount, totalItems),
                    errorMessage = errorMessage,
                    outputUri = savedOutputUri,
                    inputUri = savedInputUri,
                    outputUris = savedOutputUris,
                    outputInputUris = savedComparePairs,
                    clearRemoteProgress = true,
                    clearLocalProgress = true
                )
                logRepository.error(
                    "ProcessingViewModel",
                    "Task $taskId failed unexpectedly: $errorMessage"
                )
            } finally {
                powerMonitorHandle?.close()
                // 收尾的 native 调用都在主线程之外的调度器上做：run 体跑在
                // viewModelScope（Main.immediate），而 close() 会销毁 ncnn Net
                // 与 Vulkan 设备、endRemoteSession() 是阻塞 socket close——放在
                // 主线程上会卡顿（慢设备上可能 ANR）。NonCancellable 保证取消
                // 后也一定执行（Session.close() 本身幂等）。
                withContext(NonCancellable + defaultDispatcher) {
                    if (activeLocalSession === processingSession) {
                        activeLocalSession = null
                    }
                    processingSession?.close()
                    if (remoteRouting) {
                        coordinatorClient?.endRemoteSession()
                    }
                }
            }
            } finally {
                directoryIndexScope.close()
                enumerationCacheScope.close()
                val currentState = viewModel.currentUiState()
                if (currentState.isProcessing ||
                    currentState.isCanceling ||
                    currentState.task?.status == ProcessingStatus.CANCELING
                ) {
                    viewModel.updateUiState { state ->
                        val currentTask = state.task ?: return@updateUiState state.copy(
                            isProcessing = false,
                            isCanceling = false
                        )
                        val finalStatus = if (currentTask.status == ProcessingStatus.CANCELING) {
                            ProcessingStatus.CANCELED
                        } else {
                            currentTask.status
                        }
                        state.copy(
                            task = currentTask.copy(
                                status = finalStatus,
                                currentItemName = null,
                                pendingItems = (currentTask.totalItems - currentTask.completedItems).coerceAtLeast(0)
                            ).clearItemProgress(clearRemote = true, clearLocal = true),
                            isProcessing = false,
                            isCanceling = false
                        )
                    }
                }
            }
        }
        return true
    }

    private suspend fun dispatchCooldownGpuRelease() {
        val scheduler = gpuIdleReleaseScheduler
        if (scheduler != null) {
            scheduler.releaseNow("thermal_cooldown")
            return
        }
        if (!NativeEngineState.isLocalEngineInitialized) {
            return
        }
        withContext(NonCancellable + ioDispatcher) {
            runCatching {
                NCNNEngine.nativeReleaseGpuMemory()
            }.onFailure { throwable ->
                logRepository.warning(
                    "ProcessingViewModel",
                    "Native GPU memory release during cooldown failed: ${throwable.message}"
                )
            }
        }
    }

    private suspend fun paceBetweenLocalItems(
        powerMonitor: DevicePowerSource,
        completedItems: Int,
        totalItems: Int,
        onEnterCooling: suspend () -> Unit
    ): Boolean {
        return when (powerMonitor.sampleBetweenItems()) {
            DevicePowerTier.NORMAL -> false
            DevicePowerTier.CONSERVE -> {
                delay(localBatchPacingPolicy.conserveDelayMs)
                val escalatedToCritical = powerMonitor.powerTier.value == DevicePowerTier.CRITICAL
                if (escalatedToCritical) {
                    logRepository.warning(
                        "ProcessingViewModel",
                        "Device thermal status escalated to CRITICAL during conserve pacing; pausing local batch ($completedItems/$totalItems completed)"
                    )
                }
                escalatedToCritical
            }
            DevicePowerTier.COOLING -> {
                viewModel.updateUiState { state ->
                    val currentTask = state.task ?: return@updateUiState state
                    state.copy(
                        task = currentTask.copy(
                            localPhase = LocalItemPhase.COOLING_DOWN,
                            localItemProgress = null,
                            localItemEtaSeconds = null,
                            progress = planner.progressOf(completedItems, totalItems)
                        )
                    )
                }
                logRepository.info(
                    "ProcessingViewModel",
                    "Device thermal pressure high; cooling down before next local image ($completedItems/$totalItems completed)"
                )
                onEnterCooling()
                val pollIntervalMs = localBatchPacingPolicy.coolingPollIntervalMs
                val recoveredTier = withTimeoutOrNull(localBatchPacingPolicy.coolingMaxWaitMs) {
                    coroutineScope {
                        val pollJob = if (pollIntervalMs > 0L) {
                            launch {
                                while (true) {
                                    delay(pollIntervalMs)
                                    powerMonitor.sampleBetweenItems()
                                }
                            }
                        } else {
                            null
                        }
                        try {
                            powerMonitor.powerTier.first { it != DevicePowerTier.COOLING }
                        } finally {
                            pollJob?.cancel()
                        }
                    }
                } ?: powerMonitor.sampleBetweenItems()
                when (recoveredTier) {
                    DevicePowerTier.CRITICAL -> {
                        logRepository.warning(
                            "ProcessingViewModel",
                            "Device thermal status escalated to CRITICAL during cooldown; pausing local batch ($completedItems/$totalItems completed)"
                        )
                        true
                    }
                    DevicePowerTier.COOLING -> {
                        logRepository.warning(
                            "ProcessingViewModel",
                            "Device remained in COOLING after ${localBatchPacingPolicy.coolingMaxWaitMs}ms cooldown; pausing local batch ($completedItems/$totalItems completed)"
                        )
                        true
                    }
                    else -> false
                }
            }
            DevicePowerTier.CRITICAL -> {
                logRepository.warning(
                    "ProcessingViewModel",
                    "Device thermal status is CRITICAL; pausing local batch cleanly ($completedItems/$totalItems completed)"
                )
                true
            }
        }
    }

    private fun emitPreflightFailure(
        taskId: String,
        queueItemId: String?,
        imagePath: String,
        modelName: String,
        distributedMode: Boolean,
        overwriteOriginal: Boolean,
        backupOriginal: Boolean,
        processNestedFolders: Boolean,
        errorMessage: String
    ) {
        logRepository.error("ProcessingViewModel", errorMessage)
        viewModel.updateUiState { state ->
            state.copy(
                task = ProcessingTask(
                    id = taskId,
                    imagePath = imagePath,
                    modelName = modelName,
                    distributedMode = distributedMode,
                    overwriteOriginal = overwriteOriginal,
                    backupOriginal = backupOriginal,
                    processNestedFolders = processNestedFolders,
                    pendingItems = 0,
                    progress = 0.0f,
                    status = ProcessingStatus.FAILED,
                    lastErrorMessage = errorMessage
                ),
                isProcessing = false,
                lastRunOutcome = failedRunOutcome(
                    taskId = taskId,
                    batchId = queueItemId,
                    modelName = modelName,
                    completedItems = 0,
                    totalItems = 0,
                    failedItems = 0,
                    errorMessage = errorMessage
                )
            )
        }
    }

    private fun emitTerminalFailure(
        taskId: String,
        queueItemId: String?,
        modelName: String,
        status: ProcessingStatus = ProcessingStatus.FAILED,
        completedItems: Int = 0,
        totalItems: Int = 0,
        pendingItems: Int? = null,
        failureDetails: List<ProcessingFailureDetail>? = null,
        progress: Float? = null,
        errorMessage: String?,
        outputUri: String? = null,
        inputUri: String? = null,
        outputUris: List<String> = emptyList(),
        outputInputUris: Map<String, String> = emptyMap(),
        clearRemoteProgress: Boolean = false,
        clearLocalProgress: Boolean = false,
        updateOutcome: Boolean = true,
        fallbackTask: ProcessingTask? = null
    ) {
        viewModel.updateUiState { state ->
            val currentTask = state.task ?: fallbackTask ?: return@updateUiState state
            state.copy(
                task = currentTask.copy(
                    status = status,
                    currentItemName = null,
                    completedItems = if (progress != null) completedItems else currentTask.completedItems,
                    pendingItems = pendingItems ?: currentTask.pendingItems,
                    failedItems = failureDetails?.size ?: currentTask.failedItems,
                    failureDetails = failureDetails ?: currentTask.failureDetails,
                    progress = progress ?: currentTask.progress,
                    lastErrorMessage = errorMessage
                ).clearItemProgress(
                    clearRemote = clearRemoteProgress,
                    clearLocal = clearLocalProgress
                ),
                isProcessing = false,
                lastRunOutcome = if (updateOutcome) {
                    failedRunOutcome(
                        taskId = taskId,
                        batchId = queueItemId,
                        status = status,
                        modelName = modelName,
                        completedItems = completedItems,
                        totalItems = totalItems,
                        failedItems = failureDetails?.size ?: 0,
                        pendingItems = pendingItems ?: (totalItems - completedItems).coerceAtLeast(0),
                        outputUri = outputUri,
                        inputUri = inputUri,
                        outputUris = outputUris,
                        outputInputUris = outputInputUris,
                        errorMessage = errorMessage,
                        failureDetails = failureDetails.orEmpty()
                    )
                } else {
                    state.lastRunOutcome
                }
            )
        }
    }

    private fun failedRunOutcome(
        taskId: String,
        batchId: String?,
        status: ProcessingStatus = ProcessingStatus.FAILED,
        modelName: String,
        completedItems: Int,
        totalItems: Int,
        failedItems: Int,
        pendingItems: Int = (totalItems - completedItems).coerceAtLeast(0),
        outputUri: String? = null,
        inputUri: String? = null,
        outputUris: List<String> = emptyList(),
        outputInputUris: Map<String, String> = emptyMap(),
        errorMessage: String?,
        failureDetails: List<ProcessingFailureDetail> = emptyList()
    ): LastRunOutcome = LastRunOutcome(
        taskId = taskId,
        batchId = batchId,
        status = status,
        modelName = modelName,
        completedItems = completedItems,
        totalItems = totalItems,
        failedItems = failedItems,
        pendingItems = pendingItems,
        outputUri = outputUri,
        inputUri = inputUri,
        outputUris = outputUris,
        outputInputUris = outputInputUris,
        lastErrorMessage = errorMessage,
        failureDetails = failureDetails
    )

    private fun resolvePairedInputUri(
        inputUri: String?,
        outputUri: String?,
        overwriteOriginal: Boolean,
        backupOriginal: Boolean
    ): String? = if (overwriteOriginal && !backupOriginal) {
        null
    } else {
        inputUri?.takeUnless { it == outputUri }
    }

    private fun recordQueueOutputUri(
        queueItemId: String?,
        outputUri: String?,
        inputUri: String?,
        outputUris: List<String>? = null,
        outputInputUris: Map<String, String>? = null,
        mergeOutputUris: Boolean = false
    ) {
        if (queueItemId.isNullOrBlank()) return
        viewModel.updateUiState { state ->
            state.copy(
                queueItems = state.queueItems.map { queueItem ->
                    if (queueItem.id == queueItemId) {
                        val updatedOutputs = when {
                            outputUris != null && mergeOutputUris -> {
                                val merged = LinkedHashSet<String>(queueItem.outputUris.size + outputUris.size)
                                merged.addAll(queueItem.outputUris)
                                merged.addAll(outputUris)
                                merged.toList()
                            }
                            outputUris != null -> outputUris
                            !outputUri.isNullOrBlank() && outputUri !in queueItem.outputUris -> {
                                queueItem.outputUris + outputUri
                            }
                            else -> queueItem.outputUris
                        }
                        val updatedCompareMap = when {
                            outputInputUris != null && mergeOutputUris -> {
                                LinkedHashMap<String, String>(
                                    queueItem.outputInputUris.size + outputInputUris.size
                                ).apply {
                                    putAll(queueItem.outputInputUris)
                                    putAll(outputInputUris)
                                }
                            }
                            outputInputUris != null -> outputInputUris
                            !outputUri.isNullOrBlank() && !inputUri.isNullOrBlank() && outputUri != inputUri -> {
                                queueItem.outputInputUris + (outputUri to inputUri)
                            }
                            else -> queueItem.outputInputUris
                        }
                        queueItem.copy(
                            lastOutputUri = outputUri,
                            lastInputUri = inputUri,
                            outputUris = updatedOutputs,
                            outputInputUris = updatedCompareMap
                        )
                    } else {
                        queueItem
                    }
                }
            )
        }
    }

    private suspend fun finalizeCompletedRun(
        taskId: String,
        queueItemId: String?,
        modelName: String,
        outputDirectory: BatchOutputDirectory,
        allImages: List<ResolvedImageInput>,
        totalItems: Int,
        committedOutputs: Collection<String> = emptyList(),
        committedComparePairs: Map<String, String> = emptyMap(),
        completionLogMessage: String,
        buildCompletedTask: (ProcessingTask?) -> ProcessingTask?
    ) {
        checkpointRepository.clearCheckpoint()
        // Collect all ready output/input pairs so the outcome card and queue
        // sheet can browse, preview/compare, and share every image in the batch.
        // Skip re-querying storage when committed outputs/pairs already cover
        // every distinct input in this run with URI-form destinations (e.g.
        // MediaStore or SAF content:// URIs). Raw filesystem paths still fall
        // back to readyOutputPairs so file:// URIs are normalized consistently.
        val expectedDistinctInputs = allImages.asSequence().map { it.uri.toString() }.distinct().count()
        val expectsComparePairs = !(outputDirectory.overwriteOriginal && !outputDirectory.backupOriginal)
        val allCommittedAreUris = committedOutputs.all { it.contains("://") }
        val canReuseCommittedOutputs = expectedDistinctInputs > 0 &&
            committedOutputs.size >= expectedDistinctInputs &&
            allCommittedAreUris &&
            (!expectsComparePairs || committedOutputs.all { !committedComparePairs[it].isNullOrBlank() })
        val readyOutputPairs = if (canReuseCommittedOutputs) {
            emptyList()
        } else {
            withContext(ioDispatcher) {
                batchOutputRepository.readyOutputPairs(
                    outputDirectory = outputDirectory,
                    inputs = allImages
                )
            }
        }
        val readyOutputUris = readyOutputPairs.map { it.outputUri }
        val finalOutputUris = when {
            readyOutputUris.size >= committedOutputs.size && readyOutputUris.isNotEmpty() -> readyOutputUris
            committedOutputs.isNotEmpty() -> committedOutputs.toList()
            else -> readyOutputUris
        }
        val readyCompareMap = buildMap<String, String>(readyOutputPairs.size) {
            readyOutputPairs.forEach { pair ->
                val resolvedInput = resolvePairedInputUri(
                    inputUri = pair.inputUri,
                    outputUri = pair.outputUri,
                    overwriteOriginal = outputDirectory.overwriteOriginal,
                    backupOriginal = outputDirectory.backupOriginal
                )
                if (pair.outputUri.isNotBlank() && !resolvedInput.isNullOrBlank() && resolvedInput != pair.outputUri) {
                    put(pair.outputUri, resolvedInput)
                }
            }
        }
        val finalCompareMap = buildMap<String, String>(finalOutputUris.size) {
            finalOutputUris.forEach { outUri ->
                val rawInput = readyCompareMap[outUri] ?: committedComparePairs[outUri]
                val resolvedInput = resolvePairedInputUri(
                    inputUri = rawInput,
                    outputUri = outUri,
                    overwriteOriginal = outputDirectory.overwriteOriginal,
                    backupOriginal = outputDirectory.backupOriginal
                )
                if (outUri.isNotBlank() && !resolvedInput.isNullOrBlank() && resolvedInput != outUri) {
                    put(outUri, resolvedInput)
                }
            }
        }
        val outputUri = finalOutputUris.firstOrNull() ?: readyOutputPairs.firstOrNull()?.outputUri
        val inputUri = outputUri?.let { finalCompareMap[it] } ?: resolvePairedInputUri(
            inputUri = readyOutputPairs.firstOrNull()?.inputUri,
            outputUri = outputUri,
            overwriteOriginal = outputDirectory.overwriteOriginal,
            backupOriginal = outputDirectory.backupOriginal
        )
        if (finalOutputUris.isNotEmpty() || !outputUri.isNullOrBlank()) {
            recordQueueOutputUri(
                queueItemId = queueItemId,
                outputUri = outputUri,
                inputUri = inputUri,
                outputUris = finalOutputUris,
                outputInputUris = finalCompareMap
            )
        }
        viewModel.updateUiState { state ->
            val completedTask = buildCompletedTask(state.task) ?: return@updateUiState state
            state.copy(
                task = completedTask,
                isProcessing = false,
                lastRunOutcome = LastRunOutcome(
                    taskId = taskId,
                    batchId = queueItemId,
                    status = ProcessingStatus.COMPLETED,
                    modelName = modelName,
                    completedItems = totalItems,
                    totalItems = totalItems,
                    failedItems = 0,
                    outputUri = outputUri,
                    inputUri = inputUri,
                    outputUris = finalOutputUris,
                    outputInputUris = finalCompareMap,
                    lastErrorMessage = null
                )
            )
        }
        logRepository.info("ProcessingViewModel", completionLogMessage)
    }

    private fun submitRemoteTask(
        input: ResolvedImageInput,
        outputDirectory: BatchOutputDirectory,
        modelName: String,
        ahead: Boolean
    ): Result<CoordinatorClient.RemoteTask> {
        val outputFile = batchOutputRepository.outputFileFor(
            outputDirectory = outputDirectory,
            input = input
        )
        val outputFormat = outputFormatFor(outputFile)
        val client = coordinatorClient!!
        return if (ahead) {
            client.beginRemoteTaskAhead(
                input = input,
                modelName = modelName,
                tileSize = DISTRIBUTED_TILE_SIZE,
                tileOverlap = DISTRIBUTED_TILE_OVERLAP,
                outputFormat = outputFormat
            )
        } else {
            client.beginRemoteTask(
                input = input,
                modelName = modelName,
                tileSize = DISTRIBUTED_TILE_SIZE,
                tileOverlap = DISTRIBUTED_TILE_OVERLAP,
                outputFormat = outputFormat
            )
        }
    }

    private fun updateItemProgress(
        isRemote: Boolean,
        stage: Int,
        percent: Int,
        etaSeconds: Int,
        completedItems: Int,
        totalItems: Int
    ) {
        viewModel.updateUiState { state ->
            val currentTask = state.task ?: return@updateUiState state
            if (currentTask.status == ProcessingStatus.CANCELING ||
                currentTask.status == ProcessingStatus.CANCELED ||
                !state.isProcessing
            ) {
                return@updateUiState state
            }
            val isEncoding = stage == 1
            val itemFraction = if (isEncoding) {
                1.0f
            } else {
                (percent / 100.0f).coerceIn(0.0f, 1.0f)
            }
            val eta = if (stage == 0 && etaSeconds > 0) etaSeconds else null
            val combinedProgress = combinedRemoteProgress(completedItems, totalItems, itemFraction)
            state.copy(
                task = if (isRemote) {
                    currentTask.copy(
                        remotePhase = if (isEncoding) RemoteItemPhase.ENCODING else RemoteItemPhase.INFERENCE,
                        remoteItemProgress = itemFraction,
                        remoteItemEtaSeconds = eta,
                        progress = combinedProgress
                    )
                } else {
                    currentTask.copy(
                        localPhase = if (isEncoding) LocalItemPhase.ENCODING else LocalItemPhase.INFERENCE,
                        localItemProgress = itemFraction,
                        localItemEtaSeconds = eta,
                        progress = combinedProgress
                    )
                }
            )
        }
    }

    /** 整批进度 = 已完成张数占比 + 当前图进行中的占比（远程百分比透传用）。 */
    private fun combinedRemoteProgress(
        completedItems: Int,
        totalItems: Int,
        itemFraction: Float
    ): Float {
        val base = planner.progressOf(completedItems, totalItems)
        if (totalItems <= 0) {
            return base
        }
        return (base + itemFraction / totalItems).coerceIn(0.0f, 1.0f)
    }

    companion object {
        // 0 = protocol "auto" sentinel: the PC picks the tile size with its
        // TileSizeOptimizer (probe cached per model, far better informed
        // than the phone could be about the PC's GPU/VRAM).
        private const val DISTRIBUTED_TILE_SIZE = 0
        private const val DISTRIBUTED_TILE_OVERLAP = 16
        internal const val DEFAULT_MAX_IN_FLIGHT_LOCAL_COMMITS = 2
    }
}
