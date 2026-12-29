package io.upix

import android.content.Context
import android.widget.Toast
import io.upix.data.repository.LogRepository
import io.upix.data.repository.MAX_OUTPUT_DIM
import io.upix.data.repository.MAX_OUTPUT_SCALE
import io.upix.data.repository.PersistedQueueItemStatus
import io.upix.data.repository.resolveOutputDimensions
import io.upix.util.openImageOutput
import io.upix.util.shareImageOutput
import io.upix.util.shareImageOutputs
import io.upix.viewmodel.MainUiState
import io.upix.viewmodel.MainViewModel
import io.upix.viewmodel.ProcessingUiState
import io.upix.viewmodel.ProcessingViewModel
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * 导航接线中的复合编排回调（跨 MainViewModel / ProcessingViewModel 的组合动作），
 * 从 UpixApp 原样迁出，按 queue / checkpoint 区块分组。逻辑与原先
 * 内联在 UpixNavigation 调用处的事件 lambda 逐字等价，仅在调用时
 * 以参数显式传入所需依赖。
 */

// ---- queue 区块 ----

internal enum class StartPrecondition {
    READY,
    OPEN_MODEL_DOWNLOAD,
    NEED_IMAGE_AND_MODEL,
    NEED_MODEL,
    NEED_IMAGE,
    INVALID_OUTPUT_SIZE
}

internal fun isOutputSizingInvalid(
    mainUiState: MainUiState,
    hasInvalidOutputSizing: Boolean = false,
    previewInputSize: Pair<Int, Int>? = null
): Boolean {
    if (hasInvalidOutputSizing) return true
    val settings = mainUiState.outputSizingSettings
    if (!settings.outputScale.isFinite() ||
        settings.outputScale < 0.0 ||
        settings.outputScale > MAX_OUTPUT_SCALE ||
        settings.outputWidth < 0 ||
        settings.outputWidth > MAX_OUTPUT_DIM ||
        settings.outputHeight < 0 ||
        settings.outputHeight > MAX_OUTPUT_DIM
    ) {
        return true
    }
    if (previewInputSize != null) {
        val nativeScale = mainUiState.selectedModel?.scaleFactor ?: 1
        val doubleUpscale = mainUiState.qualityEnhancementSettings.doubleUpscale && !mainUiState.useRemote
        val resolved = resolveOutputDimensions(
            inputWidth = previewInputSize.first,
            inputHeight = previewInputSize.second,
            nativeScale = nativeScale,
            settings = settings,
            doubleUpscale = doubleUpscale
        )
        if (resolved.isFailure) return true
    }
    return false
}

internal fun notifyInvalidOutputSize(
    context: Context,
    logRepository: LogRepository
) {
    logRepository.warning("UpixApp", "Invalid output dimensions exceed maximum edge limit ($MAX_OUTPUT_DIM px)")
    Toast.makeText(
        context,
        context.getString(R.string.config_output_size_limit_error, MAX_OUTPUT_DIM),
        Toast.LENGTH_SHORT
    ).show()
}

internal fun resolveStartPrecondition(
    mainUiState: MainUiState,
    hasInvalidOutputSizing: Boolean = false,
    previewInputSize: Pair<Int, Int>? = null
): StartPrecondition {
    val selectedModelName = mainUiState.selectedModel?.name
    val imagePath = mainUiState.selectedImagePath
    return when {
        selectedModelName == null && mainUiState.models.isEmpty() -> StartPrecondition.OPEN_MODEL_DOWNLOAD
        selectedModelName == null && imagePath == null -> StartPrecondition.NEED_IMAGE_AND_MODEL
        selectedModelName == null -> StartPrecondition.NEED_MODEL
        imagePath == null -> StartPrecondition.NEED_IMAGE
        isOutputSizingInvalid(
            mainUiState = mainUiState,
            hasInvalidOutputSizing = hasInvalidOutputSizing,
            previewInputSize = previewInputSize
        ) -> StartPrecondition.INVALID_OUTPUT_SIZE
        else -> StartPrecondition.READY
    }
}

internal fun startProcessing(
    context: Context,
    mainUiState: MainUiState,
    processingUiState: ProcessingUiState,
    processingViewModel: ProcessingViewModel,
    logRepository: LogRepository,
    startQueueWithWritePermissionCheck: (String?) -> Unit,
    onOpenModelDownload: () -> Unit = {},
    hasInvalidOutputSizing: Boolean = false,
    previewInputSize: Pair<Int, Int>? = null
) {
    processingViewModel.syncPendingQueueDefaults(
        distributedMode = mainUiState.useRemote,
        outputDirectoryUri = mainUiState.selectedOutputDirectoryUri,
        overwriteOriginal = mainUiState.overwriteOriginalImage,
        backupOriginal = mainUiState.backupOriginalImage,
        processNestedFolders = mainUiState.processNestedFolders,
        skipSrMarkedInputs = mainUiState.skipSrMarkedInputs,
        modelName = mainUiState.selectedModel?.name
    )
    var hasQueueItems = processingUiState.queueItems.isNotEmpty()
    if (processingUiState.queueItems.isEmpty()) {
        when (
            resolveStartPrecondition(
                mainUiState = mainUiState,
                hasInvalidOutputSizing = hasInvalidOutputSizing,
                previewInputSize = previewInputSize
            )
        ) {
            StartPrecondition.OPEN_MODEL_DOWNLOAD -> {
                logRepository.info("UpixApp", "No local models installed; opening model download catalog")
                onOpenModelDownload()
            }

            StartPrecondition.NEED_IMAGE_AND_MODEL -> {
                logRepository.warning("UpixApp", "Select image and model before processing")
                // 前置条件不满足必须给用户可见反馈，不能只写日志。
                Toast.makeText(
                    context,
                    context.getString(R.string.start_need_image_and_model),
                    Toast.LENGTH_SHORT
                ).show()
            }

            StartPrecondition.NEED_MODEL -> {
                logRepository.warning("UpixApp", "Select model before processing")
                Toast.makeText(
                    context,
                    context.getString(R.string.start_need_model),
                    Toast.LENGTH_SHORT
                ).show()
            }

            StartPrecondition.NEED_IMAGE -> {
                logRepository.warning("UpixApp", "Select image before processing")
                Toast.makeText(
                    context,
                    context.getString(R.string.start_need_image),
                    Toast.LENGTH_SHORT
                ).show()
            }

            StartPrecondition.INVALID_OUTPUT_SIZE -> {
                notifyInvalidOutputSize(context, logRepository)
            }

            StartPrecondition.READY -> {
                val selectedModelName = requireNotNull(mainUiState.selectedModel?.name)
                val imagePath = requireNotNull(mainUiState.selectedImagePath)
                processingViewModel.enqueueBatch(
                    imagePath = imagePath,
                    modelName = selectedModelName,
                    distributedMode = mainUiState.useRemote,
                    outputDirectoryUri = mainUiState.selectedOutputDirectoryUri,
                    overwriteOriginal = mainUiState.overwriteOriginalImage,
                    backupOriginal = mainUiState.backupOriginalImage,
                    processNestedFolders = mainUiState.processNestedFolders,
                    skipSrMarkedInputs = mainUiState.skipSrMarkedInputs
                )
                hasQueueItems = true
            }
        }
    } else if (
        isOutputSizingInvalid(
            mainUiState = mainUiState,
            hasInvalidOutputSizing = hasInvalidOutputSizing,
            previewInputSize = previewInputSize
        )
    ) {
        notifyInvalidOutputSize(context, logRepository)
        return
    }
    if (hasQueueItems) {
        // 队列里只剩已完成/失败记录时无可启动项：可见反馈，而不是无声空转。
        val hasPending = processingUiState.queueItems.any { item ->
            item.status == PersistedQueueItemStatus.PENDING
        }
        if (hasPending) {
            startQueueWithWritePermissionCheck(null)
        } else {
            Toast.makeText(
                context,
                context.getString(R.string.queue_no_pending_items),
                Toast.LENGTH_SHORT
            ).show()
        }
    }
}

internal fun openQueuedBatchOutput(
    context: Context,
    batchId: String,
    processingViewModel: ProcessingViewModel,
    logRepository: LogRepository,
    scope: CoroutineScope
) {
    val outputUri = processingViewModel.outputUriForQueuedBatch(batchId)
    if (outputUri.isNullOrBlank()) {
        logRepository.warning("UpixApp", "No completed output found for batch=$batchId")
        notifyOpenOutputFailed(context)
    } else {
        // openImageOutput 内含 resolveActivity binder IPC 与输出文件 File.exists() 磁盘
        // IO，而点击回调在主线程：整体搬到 IO 线程执行；scope 为主线程域，结果分支
        // （失败 Toast）仍回主线程。
        scope.launch {
            val opened = withContext(Dispatchers.IO) {
                openImageOutput(context = context, rawOutput = outputUri, logRepository = logRepository)
            }
            if (!opened) {
                // 文件被删/移动或无查看器：静默失败等于坏按钮，必须可见反馈。
                notifyOpenOutputFailed(context)
            }
        }
    }
}

private fun notifyOpenOutputFailed(context: Context) {
    Toast.makeText(
        context,
        context.getString(R.string.queue_open_output_failed),
        Toast.LENGTH_SHORT
    ).show()
}

internal fun shareQueuedBatchOutput(
    context: Context,
    batchId: String,
    processingViewModel: ProcessingViewModel,
    logRepository: LogRepository,
    scope: CoroutineScope
) {
    val outputUris = processingViewModel.outputUrisForQueuedBatch(batchId)
    if (outputUris.isEmpty()) {
        logRepository.warning("UpixApp", "No completed output found to share for batch=$batchId")
        notifyShareOutputFailed(context)
    } else {
        shareImageSources(
            context = context,
            rawSources = outputUris,
            logRepository = logRepository,
            scope = scope
        )
    }
}

internal fun shareImageSources(
    context: Context,
    rawSources: List<String>,
    logRepository: LogRepository,
    scope: CoroutineScope
) {
    val normalizedSources = rawSources
        .map { source -> source.trim() }
        .filter { source -> source.isNotBlank() }
        .distinct()
    if (normalizedSources.isEmpty()) {
        logRepository.warning("UpixApp", "Cannot share empty image sources")
        notifyShareOutputFailed(context)
        return
    }
    scope.launch {
        val shared = withContext(Dispatchers.IO) {
            shareImageOutputs(
                context = context,
                rawOutputs = normalizedSources,
                logRepository = logRepository
            )
        }
        if (!shared) {
            notifyShareOutputFailed(context)
        }
    }
}

internal fun shareImageSource(
    context: Context,
    rawSource: String,
    logRepository: LogRepository,
    scope: CoroutineScope
) {
    val normalizedSource = rawSource.trim()
    if (normalizedSource.isBlank()) {
        logRepository.warning("UpixApp", "Cannot share blank image source")
        notifyShareOutputFailed(context)
        return
    }
    scope.launch {
        val shared = withContext(Dispatchers.IO) {
            shareImageOutput(
                context = context,
                rawOutput = normalizedSource,
                logRepository = logRepository
            )
        }
        if (!shared) {
            notifyShareOutputFailed(context)
        }
    }
}

private fun notifyShareOutputFailed(context: Context) {
    Toast.makeText(
        context,
        context.getString(R.string.queue_share_output_failed),
        Toast.LENGTH_SHORT
    ).show()
}

internal fun removeQueuedBatch(
    batchId: String,
    mainViewModel: MainViewModel,
    processingViewModel: ProcessingViewModel
) {
    val removedSource = processingViewModel.sourceForQueuedBatch(batchId)
    processingViewModel.removeQueuedBatch(batchId)
    if (removedSource != null && !processingViewModel.hasQueuedBatchForSource(removedSource)) {
        mainViewModel.removeInputSource(removedSource)
    }
}

internal fun clearBatchQueue(
    mainUiState: MainUiState,
    mainViewModel: MainViewModel,
    processingViewModel: ProcessingViewModel
) {
    processingViewModel.clearBatchQueue()
    val remainingSources = processingViewModel.queuedSources()
    mainUiState.selectedInputSources
        .filter { source -> source !in remainingSources }
        .forEach { source ->
            mainViewModel.removeInputSource(source)
        }
}

// ---- checkpoint 区块 ----

internal fun restoreBackup(
    context: Context,
    mainUiState: MainUiState,
    processingViewModel: ProcessingViewModel,
    scope: CoroutineScope,
    onBackupAvailabilityChanged: (Boolean) -> Unit
) {
    val path = mainUiState.selectedImagePath
    if (path != null) {
        processingViewModel.restoreBackup(path, mainUiState.processNestedFolders) { restored, failed ->
            scope.launch {
                val msg = if (failed > 0) {
                    context.getString(R.string.home_restore_backup_result_partial, restored, failed)
                } else {
                    context.resources.getQuantityString(
                        R.plurals.home_restore_backup_result_success,
                        restored,
                        restored
                    )
                }
                Toast.makeText(context, msg, Toast.LENGTH_SHORT).show()
                // Refresh backup availability state after restore
                onBackupAvailabilityChanged(processingViewModel.hasBackupFor(path, mainUiState.processNestedFolders))
            }
        }
    }
}
