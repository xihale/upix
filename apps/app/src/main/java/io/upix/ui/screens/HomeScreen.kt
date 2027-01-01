package io.upix.ui.screens

import android.content.Context
import android.graphics.BitmapFactory
import android.net.Uri
import android.provider.DocumentsContract
import android.widget.Toast
import androidx.activity.compose.ReportDrawn
import androidx.exifinterface.media.ExifInterface
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.tween
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.listSaver
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.core.net.toUri
import io.upix.R
import io.upix.isOutputSizingInvalid
import io.upix.data.model.ConnectionState
import io.upix.data.model.ModelInfo
import io.upix.data.model.ProcessingStatus
import io.upix.data.model.ProcessingTask
import io.upix.data.model.RemoteEndpoint
import io.upix.data.model.RemoteModel
import io.upix.data.repository.OutputImageFormat
import io.upix.data.repository.OutputResizeFilter
import io.upix.data.repository.OutputSizeMode
import io.upix.data.repository.PersistedQueueItemStatus
import io.upix.data.repository.probeAnimationStream
import io.upix.data.repository.willFlattenAnimation
import io.upix.ui.components.UpixModalBottomSheet
import io.upix.ui.components.UpixTopAppBar
import io.upix.ui.components.RemoteModelsSheet
import io.upix.ui.components.SelectSheetItem
import io.upix.ui.components.StageProgressOverlay
import io.upix.ui.screens.home.BottomActionDock
import io.upix.ui.screens.home.CheckpointSection
import io.upix.ui.screens.home.DockCtaHeight
import io.upix.ui.screens.home.ImageStage
import io.upix.ui.screens.home.LastRunOutcomeCard
import io.upix.ui.screens.home.ModelPickerSheet
import io.upix.ui.screens.home.ParameterCard
import io.upix.ui.screens.home.PreviewBottomSheet
import io.upix.ui.screens.home.QueueBottomSheetContent
import io.upix.ui.theme.EnterMotionSpec
import io.upix.ui.theme.EnterSizeSpec
import io.upix.ui.theme.EnterTween
import io.upix.ui.theme.LocalScreenMargin
import io.upix.ui.theme.MaxContentWidth
import io.upix.ui.theme.Spacing
import io.upix.ui.theme.ValueMono
import io.upix.viewmodel.MainUiState
import io.upix.viewmodel.ModelsUiState
import io.upix.viewmodel.PairedPreviewUris
import io.upix.viewmodel.ProcessingUiState
import java.io.File
import java.util.concurrent.ConcurrentHashMap
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

internal class HomeRecompositionCounters {
    var homeScreen: Int = 0
    var topAppBar: Int = 0
    var imageStage: Int = 0
    var stageProgressOverlay: Int = 0
    var parameterCard: Int = 0
    var bottomActionDock: Int = 0
}

internal val LocalHomeRecompositionCounters =
    staticCompositionLocalOf<HomeRecompositionCounters?> { null }

private val EmptyTaskFlow: StateFlow<ProcessingTask?> = MutableStateFlow(null)
private val EmptyModelsUiStateFlow: StateFlow<ModelsUiState> = MutableStateFlow(ModelsUiState())

/**
 * Home「聚焦工作台」：图片舞台是唯一视觉焦点，UI 退后。
 * 顶部标识条 → 图片舞台 → 平铺参数区 → 断点续传通知条 → 底部悬浮 Dock。
 */
/** Home 的全部事件回调。收拢成数据类，避免 30+ 个逐参数透传。 */
@Immutable
data class HomeCallbacks(
    val onClearRemoteFallbackMessage: () -> Unit,
    val onSelectModel: (ModelInfo) -> Unit,
    val onSelectScale: (Int) -> Unit,
    val onSelectImages: () -> Unit,
    val onSelectImageFolder: () -> Unit,
    val onClearInputSources: () -> Unit,
    val onRemoveInputSource: (String) -> Unit,
    val onSelectOutputFolder: () -> Unit,
    val onToggleOverwriteOriginal: (Boolean) -> Unit,
    val onToggleBackupOriginal: (Boolean) -> Unit,
    val onToggleProcessNestedFolders: (Boolean) -> Unit,
    val onToggleSkipSrMarkedInputs: (Boolean) -> Unit = {},
    val onSelectOutputFormat: (OutputImageFormat) -> Unit,
    val onRefreshRemoteModels: () -> Unit,
    val onDownloadRemoteModel: (RemoteModel) -> Unit,
    val onDismissDownloadError: (String) -> Unit,
    val onStartProcessing: (onOpenModelDownload: () -> Unit) -> Unit,
    val onStartBatchQueue: () -> Unit,
    val onPauseBatchQueue: () -> Unit,
    val onRetryQueuedBatch: (String) -> Unit,
    val onRetryQueuedBatchFailedOnly: (String) -> Unit,
    val onOpenQueuedBatchOutput: (String) -> Unit,
    val onShareQueuedBatchOutput: (String) -> Unit = {},
    val onShareImageSource: (String) -> Unit = {},
    val onShareImageSources: (List<String>) -> Unit = {},
    val onRemoveQueuedBatch: (String) -> Unit,
    val onClearBatchQueue: () -> Unit,
    val onCancelProcessing: () -> Unit,
    val onResumeProcessing: () -> Unit,
    val onRetryFailedItems: () -> Unit,
    val onResumePendingItem: (String) -> Unit,
    val onRetryFailedItem: (String) -> Unit,
    val onDiscardCheckpoint: () -> Unit,
    val onRestoreBackup: () -> Unit = {},
    val onCancelDownload: (String) -> Unit = {},
    val onResolveQueuedBatchOutputUri: (String) -> String? = { null },
    val onResolveQueuedBatchOutputUris: (String) -> List<String> = { emptyList() },
    val onOpenHelp: () -> Unit = {},
    val onDismissLastRunOutcome: () -> Unit = {},
    val onClearAutoUploadError: () -> Unit = {},
    val onResolveQueuedBatchPreviewPair: (String) -> PairedPreviewUris? = { null },
    val onSelectOutputSizeMode: (OutputSizeMode) -> Unit = {},
    val onSelectOutputScale: (Double) -> Unit = {},
    val onChangeOutputDimensions: (Int, Int) -> Unit = { _, _ -> },
    val onSelectResizeFilter: (OutputResizeFilter) -> Unit = {},
    val onSelectModelSource: (io.upix.data.repository.ModelSource) -> Unit = {},
    val onToggleTtaMode: (Boolean) -> Unit = {},
    val onToggleDoubleUpscale: (Boolean) -> Unit = {},
    val onRefreshRemoteModelsIfEmpty: () -> Unit = {},
    val onOutputSizingInvalidChanged: (Boolean) -> Unit = {},
    val onResolveQueuedBatchCompareSources: (String) -> Map<String, String> = { emptyMap() }
)

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun HomeScreen(
    state: MainUiState,
    processingUiState: ProcessingUiState,
    connectionState: ConnectionState,
    connectedEndpoint: RemoteEndpoint?,
    remoteFallbackMessage: String?,
    hasBackupAvailable: Boolean = false,
    countFolderImages: (suspend (String, Boolean) -> Int?)? = null,
    callbacks: HomeCallbacks,
    taskFlow: StateFlow<ProcessingTask?> = EmptyTaskFlow,
    remoteUiStateFlow: StateFlow<ModelsUiState> = EmptyModelsUiStateFlow
) {
    LocalHomeRecompositionCounters.current?.let { counters ->
        SideEffect { counters.homeScreen++ }
    }
    // 解构回原名，函数体保持不变；顺序必须与 HomeCallbacks 属性声明一致。
    val (
        onClearRemoteFallbackMessage,
        onSelectModel,
        onSelectScale,
        onSelectImages,
        onSelectImageFolder,
        onClearInputSources,
        onRemoveInputSource,
        onSelectOutputFolder,
        onToggleOverwriteOriginal,
        onToggleBackupOriginal,
        onToggleProcessNestedFolders,
        onToggleSkipSrMarkedInputs,
        onSelectOutputFormat,
        onRefreshRemoteModels,
        onDownloadRemoteModel,
        onDismissDownloadError,
        onStartProcessing,
        onStartBatchQueue,
        onPauseBatchQueue,
        onRetryQueuedBatch,
        onRetryQueuedBatchFailedOnly,
        onOpenQueuedBatchOutput,
        onShareQueuedBatchOutput,
        onShareImageSource,
        onShareImageSources,
        onRemoveQueuedBatch,
        onClearBatchQueue,
        onCancelProcessing,
        onResumeProcessing,
        onRetryFailedItems,
        onResumePendingItem,
        onRetryFailedItem,
        onDiscardCheckpoint,
        onRestoreBackup,
        onCancelDownload,
        onResolveQueuedBatchOutputUri,
        onResolveQueuedBatchOutputUris,
        onOpenHelp,
        onDismissLastRunOutcome,
        onClearAutoUploadError,
        onResolveQueuedBatchPreviewPair,
        onSelectOutputSizeMode,
        onSelectOutputScale,
        onChangeOutputDimensions,
        onSelectResizeFilter,
        onSelectModelSource,
        onToggleTtaMode,
        onToggleDoubleUpscale,
        onRefreshRemoteModelsIfEmpty,
        onOutputSizingInvalidChanged,
        onResolveQueuedBatchCompareSources
    ) = callbacks
    val selectModelLabel = stringResource(R.string.home_model_select)
    val snackbarConnectedMessage = stringResource(R.string.home_snackbar_connected)
    val snackbarPcUnreachableLocalMessage = stringResource(R.string.home_snackbar_pc_unreachable_local)

    val selectedInputs = state.selectedInputSources
    ReportDrawn()
    val corruptedSources = state.corruptedInputSources
    val queueItems = processingUiState.queueItems
    // 倍率针对当前模型：只列出同系列（名称去掉 -xN 后缀）的倍率；
    // 系列内没有其他倍率时为空，参数卡即隐藏倍率选择。
    val availableScales = remember(state.models, state.selectedModel?.name) {
        val selectedFamily = state.selectedModel?.name?.let { name ->
            name.substringBeforeLast("-x", missingDelimiterValue = name)
        }
        state.models
            .filter { model ->
                model.name.substringBeforeLast("-x", missingDelimiterValue = model.name) == selectedFamily
            }
            .map { model -> model.scaleFactor }
            .distinct()
            .sorted()
    }
    // 队列角标只统计待处理 + 运行中：完成/失败条目不代表剩余工作量。
    val queueCount = remember(queueItems) {
        queueItems.count { item ->
            item.status == PersistedQueueItemStatus.PENDING ||
                item.status == PersistedQueueItemStatus.RUNNING
        }
    }

    var showModelSheet by rememberSaveable { mutableStateOf(false) }
    var showFormatSheet by rememberSaveable { mutableStateOf(false) }
    var showResizeFilterSheet by rememberSaveable { mutableStateOf(false) }
    var showRemoteModelsSheet by rememberSaveable { mutableStateOf(false) }
    var returnToModelPickerOnRemoteDismiss by rememberSaveable { mutableStateOf(false) }
    var queueSheetVisible by rememberSaveable { mutableStateOf(false) }
    var previewSources by rememberSaveable(stateSaver = PreviewSourcesSaver) {
        mutableStateOf<List<String>>(emptyList())
    }
    var previewInitialIndex by rememberSaveable { mutableIntStateOf(0) }
    var previewCompareBeforeSources by rememberSaveable(stateSaver = PreviewCompareMapSaver) {
        mutableStateOf<Map<String, String>>(emptyMap())
    }

    // 仅在用户主动打开远程目录且列表为空时拉取，启动主页时不主动联网。
    LaunchedEffect(showRemoteModelsSheet) {
        if (showRemoteModelsSheet) {
            onRefreshRemoteModelsIfEmpty()
        }
    }
    val context = LocalContext.current
    val firstInputSource = selectedInputs.firstOrNull()
    val previewInputSize by produceState<Pair<Int, Int>?>(initialValue = null, key1 = firstInputSource) {
        value = if (firstInputSource.isNullOrBlank()) {
            null
        } else {
            withContext(Dispatchers.IO) {
                readPreviewImageDimensions(context, firstInputSource)
            }
        }
    }
    val effectiveRemotePc = state.useRemote && connectionState == ConnectionState.CONNECTED
    val mayFlattenAnimation = willFlattenAnimation(
        isAnimated = true,
        useRemotePc = effectiveRemotePc,
        requested = state.outputImageFormat
    )
    val animationProbeCache = remember { ConcurrentHashMap<String, Boolean>() }
    val hasAnimatedInput by produceState(
        initialValue = false,
        key1 = selectedInputs,
        key2 = state.processNestedFolders,
        key3 = mayFlattenAnimation
    ) {
        value = if (selectedInputs.isEmpty() || !mayFlattenAnimation) {
            pruneAnimationProbeCache(animationProbeCache, selectedInputs)
            false
        } else {
            withContext(Dispatchers.IO) {
                hasAnyAnimatedInput(
                    context = context,
                    rawSources = selectedInputs,
                    processNestedFolders = state.processNestedFolders,
                    probeCache = animationProbeCache
                )
            }
        }
    }
    val showAnimatedFlattenWarning = willFlattenAnimation(
        isAnimated = hasAnimatedInput,
        useRemotePc = effectiveRemotePc,
        requested = state.outputImageFormat
    )
    val openOutputFailedMessage = stringResource(R.string.queue_open_output_failed)

    val snackbarHostState = remember { SnackbarHostState() }
    val snackbarScope = rememberCoroutineScope()
    val prevConnectionState = remember { mutableStateOf(connectionState) }
    val isProcessing = processingUiState.isProcessing
    var hasInvalidCustomDimensionDraft by remember { mutableStateOf(false) }
    LaunchedEffect(state.outputSizingSettings.mode) {
        if (state.outputSizingSettings.mode == OutputSizeMode.SCALE) {
            hasInvalidCustomDimensionDraft = false
        }
    }
    val onCustomDimensionInvalidChange = remember {
        { invalid: Boolean -> hasInvalidCustomDimensionDraft = invalid }
    }
    val isCustomDraftInvalid =
        state.outputSizingSettings.mode == OutputSizeMode.CUSTOM_PX && hasInvalidCustomDimensionDraft
    val hasInvalidOutputSizing = remember(
        state.outputSizingSettings,
        state.selectedModel?.scaleFactor,
        state.qualityEnhancementSettings.doubleUpscale,
        state.useRemote,
        previewInputSize,
        isCustomDraftInvalid
    ) {
        isOutputSizingInvalid(
            mainUiState = state,
            hasInvalidOutputSizing = isCustomDraftInvalid,
            previewInputSize = previewInputSize
        )
    }
    LaunchedEffect(hasInvalidOutputSizing) {
        onOutputSizingInvalidChanged(hasInvalidOutputSizing)
    }
    val isCanceling = processingUiState.isCanceling ||
        processingUiState.task?.status == ProcessingStatus.CANCELING
    LaunchedEffect(connectionState) {
        val previous = prevConnectionState.value
        if (previous != connectionState) {
            // 先落新状态再挂起等 snackbar：挂起期间状态再变不会用旧 previous 判错文案。
            prevConnectionState.value = connectionState
            val message = when (connectionState) {
                // 后台自动重连的 CONNECTING 与 CONNECTING -> DISCONNECTED 保持静默；
                // 处理中掉线由 ProcessingRunEngine.remoteFallbackMessage 统一提示一次。
                ConnectionState.CONNECTING -> null
                ConnectionState.CONNECTED -> snackbarConnectedMessage
                ConnectionState.DISCONNECTED -> {
                    if (previous == ConnectionState.CONNECTED && !isProcessing) {
                        snackbarPcUnreachableLocalMessage
                    } else {
                        null
                    }
                }
            }
            if (message != null) {
                snackbarHostState.showSnackbar(message)
            }
        }
    }

    // PC 掉线回退（处理中）：ProcessingViewModel 在远程不可达、已切换本地处理时
    // 发出一次性信号；先清除再由独立协程展示，避免清空 key 取消 showSnackbar 或重建重放。
    LaunchedEffect(remoteFallbackMessage) {
        val message = remoteFallbackMessage
        if (!message.isNullOrBlank()) {
            onClearRemoteFallbackMessage()
            snackbarScope.launch {
                snackbarHostState.showSnackbar(message)
            }
        }
    }

    // 主页选模型触发自动上传 PC 失败时，通过 SnackbarHost 提示失败原因。
    LaunchedEffect(state.autoUploadErrorMessage) {
        val message = state.autoUploadErrorMessage
        if (!message.isNullOrBlank()) {
            onClearAutoUploadError()
            snackbarScope.launch {
                snackbarHostState.showSnackbar(message)
            }
        }
    }

    // 滚动时顶栏随内容收放（enterAlways）：大图舞台向上滚动让位给参数区。
    val scrollBehavior = TopAppBarDefaults.enterAlwaysScrollBehavior()

    Scaffold(
        topBar = {
            LocalHomeRecompositionCounters.current?.let { counters ->
                SideEffect { counters.topAppBar++ }
            }
            UpixTopAppBar(
                title = stringResource(R.string.app_name),
                scrollBehavior = scrollBehavior,
                actions = {
                    HomeConnectionStatus(
                        connectionState = connectionState,
                        connectedEndpoint = connectedEndpoint
                    )
                }
            )
        },
        containerColor = MaterialTheme.colorScheme.background,
        // 顶层 app shell 已统一消费系统栏 insets（compact 由 NavigationBar 占位、
        // medium+ 由外层 navigationBarsPadding），这里不再叠加。
        contentWindowInsets = WindowInsets(0, 0, 0, 0)
    ) { innerPadding ->
        Box(
            modifier = Modifier
                .fillMaxSize()
                .nestedScroll(scrollBehavior.nestedScrollConnection)
                .padding(innerPadding),
            // 宽屏正文列限宽居中；悬浮 Dock/Snackbar 仍按全宽对齐。
            contentAlignment = Alignment.TopCenter
        ) {
            Column(
                modifier = Modifier
                    .fillMaxSize()
                    .widthIn(max = MaxContentWidth)
                    .testTag("home_scroll")
                    .verticalScroll(rememberScrollState())
                    .padding(horizontal = LocalScreenMargin.current)
                    .padding(top = Spacing.md, bottom = BottomDockClearance),
                // 规范：滚动屏主区块间垂直节奏统一 lg。
                verticalArrangement = Arrangement.spacedBy(Spacing.lg)
            ) {
            ImageStage(
                selectedInputs = selectedInputs,
                corruptedSources = corruptedSources,
                isProcessing = isProcessing,
                processNestedFolders = state.processNestedFolders,
                countFolderImages = countFolderImages,
                onAddImage = onSelectImages,
                onAddFolder = onSelectImageFolder,
                onClearInput = onClearInputSources,
                onRemoveInput = onRemoveInputSource,
                onPreviewInput = { source ->
                    previewInitialIndex = 0
                    previewSources = listOf(source)
                    previewCompareBeforeSources = emptyMap()
                },
                overlay = {
                    StageProcessingOverlay(
                        visible = isProcessing,
                        taskFlow = taskFlow,
                        onCancel = onCancelProcessing
                    )
                }
            )

            AnimatedVisibility(
                visible = showAnimatedFlattenWarning,
                enter = fadeIn(EnterMotionSpec) + expandVertically(EnterSizeSpec),
                exit = shrinkVertically(EnterSizeSpec) + fadeOut(EnterMotionSpec)
            ) {
                Surface(
                    modifier = Modifier
                        .fillMaxWidth()
                        .testTag("home_animated_flatten_warning"),
                    shape = MaterialTheme.shapes.medium,
                    color = MaterialTheme.colorScheme.tertiaryContainer,
                    contentColor = MaterialTheme.colorScheme.onTertiaryContainer
                ) {
                    Text(
                        text = stringResource(
                            if (effectiveRemotePc) {
                                R.string.home_animated_remote_flatten_warning
                            } else {
                                R.string.home_animated_flatten_warning
                            }
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        modifier = Modifier.padding(horizontal = Spacing.md, vertical = Spacing.sm)
                    )
                }
            }

            // 最近一次前台运行的完成/失败摘要卡：位于图片舞台与参数卡之间，
            // 处理中自动隐藏，结束后持久展示直至忽略或启动新任务。
            val lastRunOutcome = processingUiState.lastRunOutcome
            AnimatedVisibility(
                visible = !isProcessing && lastRunOutcome != null,
                enter = fadeIn(EnterMotionSpec) + expandVertically(EnterSizeSpec),
                exit = shrinkVertically(EnterSizeSpec) + fadeOut(EnterMotionSpec)
            ) {
                lastRunOutcome?.let { outcome ->
                    val hasPartialFailures = outcome.completedItems > 0 &&
                        outcome.failedItems > 0 &&
                        processingUiState.canRetryFailedOnly
                    LastRunOutcomeCard(
                        outcome = outcome,
                        isRetryFailedOnly = hasPartialFailures,
                        onPreview = { index ->
                            val pair = outcome.batchId?.let(onResolveQueuedBatchPreviewPair)
                            val resolved = outcome.batchId?.let(onResolveQueuedBatchOutputUris).orEmpty()
                                .ifEmpty { outcome.resolvedOutputUris }
                                .ifEmpty {
                                    listOfNotNull(
                                        pair?.outputUri ?: outcome.batchId?.let(onResolveQueuedBatchOutputUri)
                                    )
                                }
                            if (resolved.isEmpty()) {
                                Toast.makeText(context, openOutputFailedMessage, Toast.LENGTH_SHORT).show()
                            } else {
                                val compareMap = outcome.batchId?.let(onResolveQueuedBatchCompareSources).orEmpty()
                                    .ifEmpty { outcome.resolvedCompareBeforeSources }
                                    .ifEmpty {
                                        val pairedOutputUri = pair?.outputUri ?: outcome.outputUri ?: resolved.firstOrNull()
                                        val pairedInputUri = (pair?.inputUri ?: outcome.inputUri)
                                            ?.takeUnless { it == pairedOutputUri }
                                        if (!pairedOutputUri.isNullOrBlank() && !pairedInputUri.isNullOrBlank()) {
                                            mapOf(pairedOutputUri to pairedInputUri)
                                        } else {
                                            emptyMap()
                                        }
                                    }
                                previewInitialIndex = index.coerceIn(0, resolved.lastIndex)
                                previewSources = resolved
                                previewCompareBeforeSources = compareMap.filter { (out, inp) ->
                                    out.isNotBlank() && inp.isNotBlank() && out != inp
                                }
                            }
                        },
                        onShare = {
                            val batchId = outcome.batchId
                            if (batchId != null) {
                                onShareQueuedBatchOutput(batchId)
                            } else {
                                val resolved = outcome.resolvedOutputUris
                                if (resolved.isNotEmpty()) {
                                    onShareImageSources(resolved)
                                }
                            }
                        },
                        onOpenOutput = {
                            outcome.batchId?.let(onOpenQueuedBatchOutput)
                        },
                        onRetry = {
                            val batchId = outcome.batchId
                            if (batchId != null) {
                                if (hasPartialFailures) {
                                    onRetryQueuedBatchFailedOnly(batchId)
                                } else {
                                    onRetryQueuedBatch(batchId)
                                }
                            } else {
                                onRetryFailedItems()
                            }
                        },
                        onResume = {
                            val batchId = outcome.batchId
                            if (batchId != null && processingUiState.queueItems.any { it.id == batchId }) {
                                onStartBatchQueue()
                            } else {
                                onResumeProcessing()
                            }
                        },
                        onDismiss = onDismissLastRunOutcome
                    )
                }
            }

            val followFormatLabel = stringResource(R.string.config_output_format_follow)
            ParameterCard(
                selectedModel = state.selectedModel,
                hasLocalModels = state.models.isNotEmpty(),
                selectModelLabel = selectModelLabel,
                outputDirectoryLabel = state.selectedOutputDirectoryUri?.let { prettyOutputPath(it) }
                    ?: DefaultOutputPathLabel,
                overwriteOriginal = state.overwriteOriginalImage,
                backupOriginal = state.backupOriginalImage,
                processNestedFolders = state.processNestedFolders,
                skipSrMarkedInputs = state.skipSrMarkedInputs,
                outputFormatLabel = outputFormatLabel(
                    format = state.outputImageFormat,
                    followLabel = followFormatLabel
                ),
                outputFormatFollowsOriginal = state.outputImageFormat == OutputImageFormat.FOLLOW,
                outputFormatFollowLabel = followFormatLabel,
                availableScales = availableScales,
                outputSizingSettings = state.outputSizingSettings,
                qualityEnhancementSettings = state.qualityEnhancementSettings,
                previewInputSize = previewInputSize,
                isRemoteConnected = state.useRemote,
                showLegacyPcSizingWarning = state.useRemote &&
                    !state.peerSupportsCustomSizing &&
                    state.outputSizingSettings.requiresCustomSizingFor(state.selectedModel?.scaleFactor ?: 1),
                onPickModel = { showModelSheet = true },
                onPickScale = onSelectScale,
                onSelectOutputSizeMode = onSelectOutputSizeMode,
                onSelectOutputScale = onSelectOutputScale,
                onChangeOutputDimensions = onChangeOutputDimensions,
                onCustomOutputDimensionInvalidChange = onCustomDimensionInvalidChange,
                onPickResizeFilter = { showResizeFilterSheet = true },
                onPickFormat = { showFormatSheet = true },
                onSelectOutputFolder = onSelectOutputFolder,
                onToggleOverwriteOriginal = onToggleOverwriteOriginal,
                onToggleBackupOriginal = onToggleBackupOriginal,
                onToggleProcessNestedFolders = onToggleProcessNestedFolders,
                onToggleSkipSrMarkedInputs = onToggleSkipSrMarkedInputs,
                onToggleTtaMode = onToggleTtaMode,
                onToggleDoubleUpscale = onToggleDoubleUpscale
            )

            // 断点续传通知条：存在/消失做 fade + 纵向展开/收起。
            AnimatedVisibility(
                visible = !isProcessing && processingUiState.checkpointSummary != null,
                enter = fadeIn(EnterMotionSpec) + expandVertically(EnterSizeSpec),
                exit = shrinkVertically(EnterSizeSpec) + fadeOut(EnterMotionSpec)
            ) {
                CheckpointSection(
                    processingUiState = processingUiState,
                    onResumeProcessing = onResumeProcessing,
                    onRetryFailedItems = onRetryFailedItems,
                    onResumePendingItem = onResumePendingItem,
                    onRetryFailedItem = onRetryFailedItem,
                    onDiscardCheckpoint = onDiscardCheckpoint
                )
            }
        }

            BottomActionDock(
                modifier = Modifier.align(Alignment.BottomCenter),
                isProcessing = isProcessing,
                startEnabled = !hasInvalidOutputSizing,
                isCanceling = isCanceling,
                hasBackupAvailable = hasBackupAvailable,
                queueCount = queueCount,
                onShowQueue = {
                    queueSheetVisible = true
                },
                onStart = {
                    if (!hasInvalidOutputSizing) {
                        onStartProcessing {
                            returnToModelPickerOnRemoteDismiss = false
                            showModelSheet = false
                            showRemoteModelsSheet = true
                        }
                    }
                },
                onStop = onCancelProcessing,
                onRestore = onRestoreBackup
            )

            SnackbarHost(
                hostState = snackbarHostState,
                modifier = Modifier
                    .align(Alignment.BottomCenter)
                    .padding(bottom = SnackbarAboveDockPadding)
            )
        }
    }

    if (showModelSheet) {
        // 仅在远程列表为空时自动拉取一次；已有列表时不主动联网，靠手动刷新。
        LaunchedEffect(Unit) { onRefreshRemoteModelsIfEmpty() }
        // 大屏取舍：官方暂无 SideSheet 组件，medium+ 上 ModalBottomSheet
        // 自动限宽居中展示（不拉伸全宽），作为侧栏方案的过渡实现。
        ModelPickerSheet(
            models = state.models,
            selectedModelName = state.selectedModel?.name,
            onDismiss = { showModelSheet = false },
            onSelectModel = onSelectModel,
            // 打开下载 sheet 前先收起选择 sheet：两个 ModalBottomSheet 不叠放；
            // 从选择 sheet 进入时，下载 sheet 关闭后回到选择 sheet。
            onOpenDownload = {
                returnToModelPickerOnRemoteDismiss = true
                showModelSheet = false
                showRemoteModelsSheet = true
            },
            // 指南是页面导航而非 sheet：同样先收起本 sheet，避免叠放。
            onOpenHelp = {
                showModelSheet = false
                onOpenHelp()
            }
        )
    }

    if (showFormatSheet) {
        val followLabel = stringResource(R.string.config_output_format_follow)
        UpixModalBottomSheet(onDismissRequest = { showFormatSheet = false }) {
            Text(
                text = stringResource(R.string.home_select_output_format_sheet_title),
                style = MaterialTheme.typography.titleMedium,
                modifier = Modifier.padding(horizontal = Spacing.xl, vertical = Spacing.sm)
            )
            // 无任何 AVIF 编码能力（本地构建未带、已连 PC 也不支持）时，副标签
            // 如实提示；选项保留，本地运行会快速失败。GIF 仅在已连 PC 时可写，
            // 断开时提示需连接 PC，已连时标注 PC 端保留多帧动图。
            val avifHint = stringResource(R.string.home_output_format_avif_remote_only)
            val gifRemoteOnlyHint = stringResource(R.string.home_output_format_gif_remote_only)
            val gifConnectedHint = stringResource(R.string.home_output_format_gif_pc_animated)
            OutputImageFormat.entries.forEach { format ->
                val sublabel = when (format) {
                    OutputImageFormat.AVIF -> if (!state.avifEncodeCapable) avifHint else null
                    OutputImageFormat.GIF -> if (effectiveRemotePc) gifConnectedHint else gifRemoteOnlyHint
                    else -> null
                }
                SelectSheetItem(
                    label = outputFormatLabel(format, followLabel),
                    sublabel = sublabel,
                    selected = state.outputImageFormat == format,
                    // 等宽字体无 CJK 字形：「跟随原图」等中文走系统字体，仅拉丁格式名用 mono。
                    labelStyle = if (format == OutputImageFormat.FOLLOW) null else ValueMono
                ) {
                    showFormatSheet = false
                    onSelectOutputFormat(format)
                }
            }
            Spacer(modifier = Modifier.height(Spacing.xl))
        }
    }

    if (showResizeFilterSheet) {
        UpixModalBottomSheet(onDismissRequest = { showResizeFilterSheet = false }) {
            Text(
                text = stringResource(R.string.home_select_resize_filter_sheet_title),
                style = MaterialTheme.typography.titleMedium,
                modifier = Modifier.padding(horizontal = Spacing.xl, vertical = Spacing.sm)
            )
            OutputResizeFilter.entries.forEach { filter ->
                val label = stringResource(
                    when (filter) {
                        OutputResizeFilter.LANCZOS3 -> R.string.config_resize_filter_lanczos3
                        OutputResizeFilter.BICUBIC -> R.string.config_resize_filter_bicubic
                    }
                )
                SelectSheetItem(
                    label = label,
                    selected = state.outputSizingSettings.resizeFilter == filter,
                    labelStyle = ValueMono
                ) {
                    showResizeFilterSheet = false
                    onSelectResizeFilter(filter)
                }
            }
            Spacer(modifier = Modifier.height(Spacing.xl))
        }
    }

    if (queueSheetVisible) {
        UpixModalBottomSheet(
            onDismissRequest = {
                queueSheetVisible = false
            }
        ) {
            QueueBottomSheetContent(
                processingUiState = processingUiState,
                taskFlow = taskFlow,
                onStartBatchQueue = onStartBatchQueue,
                onPauseBatchQueue = onPauseBatchQueue,
                onCancelProcessing = onCancelProcessing,
                onRetryQueuedBatch = onRetryQueuedBatch,
                onRetryQueuedBatchFailedOnly = onRetryQueuedBatchFailedOnly,
                // 点卡片本体或缩略图 = 应用内预览输出图（支持多图翻页与分屏对比）；仅 FolderOpen 图标才外部打开。
                onPreviewQueuedBatchOutput = { batchId, index ->
                    val pair = onResolveQueuedBatchPreviewPair(batchId)
                    val resolved = onResolveQueuedBatchOutputUris(batchId)
                        .ifEmpty { listOfNotNull(pair?.outputUri ?: onResolveQueuedBatchOutputUri(batchId)) }
                    if (resolved.isEmpty()) {
                        Toast.makeText(context, openOutputFailedMessage, Toast.LENGTH_SHORT).show()
                    } else {
                        val compareMap = onResolveQueuedBatchCompareSources(batchId)
                            .ifEmpty {
                                val pairedOutputUri = pair?.outputUri ?: resolved.firstOrNull()
                                val pairedInputUri = pair?.inputUri?.takeUnless { it == pairedOutputUri }
                                if (!pairedOutputUri.isNullOrBlank() && !pairedInputUri.isNullOrBlank()) {
                                    mapOf(pairedOutputUri to pairedInputUri)
                                } else {
                                    emptyMap()
                                }
                            }
                        previewInitialIndex = index.coerceIn(0, resolved.lastIndex)
                        previewSources = resolved
                        previewCompareBeforeSources = compareMap.filter { (out, inp) ->
                            out.isNotBlank() && inp.isNotBlank() && out != inp
                        }
                    }
                },
                onOpenQueuedBatchOutput = onOpenQueuedBatchOutput,
                onShareQueuedBatchOutput = onShareQueuedBatchOutput,
                onRemoveQueuedBatch = onRemoveQueuedBatch,
                onClearBatchQueue = onClearBatchQueue,
                onDismiss = { queueSheetVisible = false }
            )
        }
    }

    if (previewSources.isNotEmpty()) {
        // 输入图与已完成输出图共用同一预览 sheet；多图批次支持左右翻页浏览。
        PreviewBottomSheet(
            sources = previewSources,
            initialIndex = previewInitialIndex,
            compareBeforeSources = previewCompareBeforeSources,
            corruptedSources = corruptedSources,
            processNestedFolders = state.processNestedFolders,
            countFolderImages = countFolderImages,
            onShare = onShareImageSource,
            onDismiss = {
                previewSources = emptyList()
                previewInitialIndex = 0
                previewCompareBeforeSources = emptyMap()
            }
        )
    }

    if (showRemoteModelsSheet) {
        val installedModelNames = remember(state.models) {
            state.models.mapTo(HashSet(state.models.size)) { it.name }
        }
        HomeRemoteModelsSheet(
            remoteUiStateFlow = remoteUiStateFlow,
            installedModelNames = installedModelNames,
            onRefresh = onRefreshRemoteModels,
            onDownload = onDownloadRemoteModel,
            onDismiss = {
                showRemoteModelsSheet = false
                if (returnToModelPickerOnRemoteDismiss) {
                    returnToModelPickerOnRemoteDismiss = false
                    // 从模型选择 sheet 进入时，关闭下载 sheet 后回到选择 sheet。
                    showModelSheet = true
                }
            },
            onSelectSource = onSelectModelSource,
            onDismissError = onDismissDownloadError,
            onCancelDownload = onCancelDownload
        )
    }
}

private val PreviewSourcesSaver = listSaver<List<String>, String>(
    save = { it },
    restore = { it }
)

private val PreviewCompareMapSaver = listSaver<Map<String, String>, String>(
    save = { map -> map.entries.flatMap { listOf(it.key, it.value) } },
    restore = { flat ->
        flat.chunked(2).mapNotNull { pair ->
            if (pair.size == 2) pair[0] to pair[1] else null
        }.toMap()
    }
)

/**
 * 底部悬浮 Dock 占位推导：[DockCtaHeight]（56dp）+ [Spacing.lg] 悬浮间距 +
 * [Spacing.xxl] 滚动间隙，供滚动列底部预留与 Snackbar 避让共用。
 * 全部由 token 组成（§3 纪律），无裸 dp 算术。
 */
private val BottomDockClearance = DockCtaHeight + Spacing.lg + Spacing.xxl

/** Snackbar 在 Dock 之上再留 [Spacing.md] 间隙。 */
private val SnackbarAboveDockPadding = DockCtaHeight + Spacing.lg + Spacing.md

/**
 * 远程模型下载 sheet 的独立收集作用域：仅在 sheet 可见时收集 [remoteUiStateFlow]，
 * 后台 10 Hz 下载进度不再失效 HomeScreen。
 */
@Composable
private fun HomeRemoteModelsSheet(
    remoteUiStateFlow: StateFlow<ModelsUiState>,
    installedModelNames: Set<String>,
    onRefresh: () -> Unit,
    onDownload: (RemoteModel) -> Unit,
    onDismiss: () -> Unit,
    onSelectSource: (io.upix.data.repository.ModelSource) -> Unit,
    onDismissError: (String) -> Unit,
    onCancelDownload: (String) -> Unit
) {
    val remoteUiState by remoteUiStateFlow.collectAsStateWithLifecycle()
    RemoteModelsSheet(
        remoteModels = remoteUiState.remoteModels,
        installedModelNames = installedModelNames,
        downloads = remoteUiState.downloads,
        isLoading = remoteUiState.isLoadingRemote,
        errorMessage = remoteUiState.remoteError,
        onRefresh = onRefresh,
        onDownload = onDownload,
        onDismiss = onDismiss,
        selectedSource = remoteUiState.selectedSource,
        onSelectSource = onSelectSource,
        onDismissError = onDismissError,
        onCancelDownload = onCancelDownload
    )
}

/** 舞台处理 scrim/覆盖层：出现/消失做 fade。仅在可见内容作用域收集 taskFlow，避免整包 UI state 或 ImageStage 重组。 */
@Composable
private fun BoxScope.StageProcessingOverlay(
    visible: Boolean,
    taskFlow: StateFlow<ProcessingTask?>,
    onCancel: () -> Unit
) {
    AnimatedVisibility(
        visible = visible,
        enter = fadeIn(EnterMotionSpec),
        exit = fadeOut(EnterMotionSpec)
    ) {
        val task by taskFlow.collectAsStateWithLifecycle()
        LocalHomeRecompositionCounters.current?.let { counters ->
            SideEffect { counters.stageProgressOverlay++ }
        }
        StageProgressOverlay(
            task = task,
            onCancel = onCancel
        )
    }
}

/** 顶栏连接状态指示：状态点 + 文本，颜色随连接状态（原 HomeIdentityBar 升级为 TopAppBar actions）。 */
@Composable
private fun HomeConnectionStatus(
    connectionState: ConnectionState,
    connectedEndpoint: io.upix.data.model.RemoteEndpoint?
) {
    val (statusLabelRes, statusColor) = when (connectionState) {
        ConnectionState.CONNECTED -> R.string.config_mode_remote to MaterialTheme.colorScheme.primary
        ConnectionState.DISCONNECTED -> R.string.config_mode_local to MaterialTheme.colorScheme.onSurfaceVariant
        ConnectionState.CONNECTING -> R.string.config_mode_connecting to MaterialTheme.colorScheme.primary
    }

    val statusLabel = stringResource(statusLabelRes)
    val endpoint = connectedEndpoint?.let { "${it.host}:${it.port}" }
    val text = if (connectionState == ConnectionState.CONNECTED && endpoint != null) {
        "$statusLabel $endpoint"
    } else {
        statusLabel
    }

    // 状态点颜色切换做短 fade：状态变化可感知但不闪跳。
    val dotColor by animateColorAsState(
        targetValue = statusColor,
        animationSpec = tween(EnterTween),
        label = "connectionDotColor"
    )

    Row(
        modifier = Modifier
            .padding(end = Spacing.md)
            .semantics(mergeDescendants = true) {},
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
    ) {
        Box(
            modifier = Modifier
                .size(8.dp)
                .clip(CircleShape)
                .background(dotColor)
        )
        Text(
            text = text,
            style = MaterialTheme.typography.labelMedium,
            color = statusColor,
            // 顶栏空间有限：endpoint 过长时截断省略，不撑破标题区。
            maxLines = 1,
            overflow = TextOverflow.Ellipsis
        )
    }
}

/** 默认输出目录展示名（未自选目录时参数卡路径行显示）。 */
private const val DefaultOutputPathLabel = "Pictures/Upix"

/**
 * SAF tree URI 转可读路径：取 tree/ 后的路径并 URL 解码，primary: 前缀
 * 表示内部存储根目录，剥去前缀（与默认展示一致，不带前导 /）。
 * 解析失败时原样返回。
 */
private fun prettyOutputPath(uri: String): String {
    val marker = "/tree/"
    val idx = uri.indexOf(marker)
    if (!uri.startsWith("content://") || idx < 0) {
        return uri
    }
    val decoded = runCatching {
        java.net.URLDecoder.decode(uri.substring(idx + marker.length), "UTF-8")
    }.getOrDefault("")
    if (decoded.isEmpty()) {
        return uri
    }
    return when {
        decoded.startsWith("primary:") -> decoded.removePrefix("primary:")
        else -> decoded.trimStart('/')
    }
}

/** 输出格式选项文本：「跟随原图」走资源，其余用常量。 */
private fun outputFormatLabel(format: OutputImageFormat, followLabel: String): String = when (format) {
    OutputImageFormat.FOLLOW -> followLabel
    OutputImageFormat.PNG -> "PNG"
    OutputImageFormat.JPG -> "JPG"
    OutputImageFormat.WEBP -> "WebP"
    OutputImageFormat.GIF -> "GIF"
    OutputImageFormat.AVIF -> "AVIF"
}

/**
 * Reads display-oriented pixel dimensions (respecting EXIF orientation) for a single image
 * source so ParameterCard can render a live input -> output resolution preview.
 */
private fun readPreviewImageDimensions(context: Context, rawSource: String): Pair<Int, Int>? {
    val source = rawSource.trim()
    if (source.isEmpty() || source.contains("/tree/")) return null

    fun openStream(): java.io.InputStream? = when {
        source.startsWith("/") -> {
            val file = File(source)
            if (file.isFile) file.inputStream() else null
        }
        else -> {
            val uri = source.toUri()
            when (uri.scheme?.lowercase()) {
                null -> {
                    val file = File(source)
                    if (file.isFile) file.inputStream() else null
                }
                "file" -> {
                    val path = uri.path ?: return null
                    val file = File(path)
                    if (file.isFile) file.inputStream() else null
                }
                else -> context.contentResolver.openInputStream(uri)
            }
        }
    }

    return runCatching {
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        openStream()?.use { stream ->
            BitmapFactory.decodeStream(stream, null, bounds)
        } ?: return null
        val rawW = bounds.outWidth
        val rawH = bounds.outHeight
        if (rawW <= 0 || rawH <= 0) return null

        val orientation = runCatching {
            openStream()?.use { stream ->
                ExifInterface(stream).getAttributeInt(
                    ExifInterface.TAG_ORIENTATION,
                    ExifInterface.ORIENTATION_NORMAL
                )
            }
        }.getOrDefault(ExifInterface.ORIENTATION_NORMAL)

        val swapsAxes = orientation == ExifInterface.ORIENTATION_ROTATE_90 ||
            orientation == ExifInterface.ORIENTATION_ROTATE_270 ||
            orientation == ExifInterface.ORIENTATION_TRANSPOSE ||
            orientation == ExifInterface.ORIENTATION_TRANSVERSE

        if (swapsAxes) rawH to rawW else rawW to rawH
    }.getOrNull()
}

internal const val MAX_ANIMATION_PROBE_FILES_PER_FOLDER = 128

internal fun hasAnyAnimatedInput(
    context: Context,
    rawSources: List<String>,
    processNestedFolders: Boolean = false,
    maxFolderFilesToProbe: Int = MAX_ANIMATION_PROBE_FILES_PER_FOLDER,
    probeCache: MutableMap<String, Boolean>? = null
): Boolean {
    val probeLimit = maxFolderFilesToProbe.coerceAtLeast(0)
    val normalizedSources = rawSources.mapNotNull { it.trim().takeIf(String::isNotEmpty) }
    if (probeCache != null) {
        pruneNormalizedAnimationProbeCache(probeCache, normalizedSources)
    }
    for (source in normalizedSources) {
        if (source.contains("/tree/")) {
            if (probeLimit <= 0) continue
            val cacheKey = animationProbeFolderCacheKey(source, processNestedFolders)
            val isAnimated = probeCache?.get(cacheKey) ?: hasAnimatedInTreeFolder(
                context = context,
                treeUri = source.toUri(),
                processNestedFolders = processNestedFolders,
                maxFiles = probeLimit
            ).also { result ->
                probeCache?.put(cacheKey, result)
            }
            if (isAnimated) return true
            continue
        }
        val cachedDirectResult = probeCache?.get(source)
        if (cachedDirectResult != null) {
            if (cachedDirectResult) return true
            continue
        }
        val localDir = resolveLocalDirectory(source)
        if (localDir != null) {
            if (probeLimit <= 0) continue
            val cacheKey = animationProbeFolderCacheKey(source, processNestedFolders)
            val isAnimated = probeCache?.get(cacheKey) ?: hasAnimatedInLocalFolder(
                directory = localDir,
                processNestedFolders = processNestedFolders,
                maxFiles = probeLimit
            ).also { result ->
                probeCache?.put(cacheKey, result)
            }
            if (isAnimated) return true
            continue
        }
        val isAnimated = probeDirectFileAnimation(context = context, source = source).also { result ->
            probeCache?.put(source, result)
        }
        if (isAnimated) return true
    }
    return false
}

private fun animationProbeFolderCacheKey(source: String, processNestedFolders: Boolean): String =
    "$source|nested=$processNestedFolders"

private fun pruneAnimationProbeCache(
    probeCache: MutableMap<String, Boolean>,
    rawSources: List<String>
) {
    if (probeCache.isEmpty()) return
    val normalizedSources = rawSources.mapNotNull { it.trim().takeIf(String::isNotEmpty) }
    pruneNormalizedAnimationProbeCache(probeCache, normalizedSources)
}

private fun pruneNormalizedAnimationProbeCache(
    probeCache: MutableMap<String, Boolean>,
    normalizedSources: List<String>
) {
    if (probeCache.isEmpty()) return
    if (normalizedSources.isEmpty()) {
        probeCache.clear()
        return
    }
    val activeKeys = HashSet<String>(normalizedSources.size * 3)
    for (source in normalizedSources) {
        activeKeys.add(source)
        activeKeys.add(animationProbeFolderCacheKey(source, processNestedFolders = false))
        activeKeys.add(animationProbeFolderCacheKey(source, processNestedFolders = true))
    }
    probeCache.keys.retainAll(activeKeys)
}

private fun probeDirectFileAnimation(
    context: Context,
    source: String
): Boolean = runCatching {
    val stream = when {
        source.startsWith("/") -> {
            val file = File(source)
            if (file.isFile && mayBeAnimatedFormat(mimeType = null, displayName = file.name)) {
                file.inputStream()
            } else {
                null
            }
        }
        else -> {
            val uri = source.toUri()
            when (uri.scheme?.lowercase()) {
                null -> {
                    val file = File(source)
                    if (file.isFile && mayBeAnimatedFormat(mimeType = null, displayName = file.name)) {
                        file.inputStream()
                    } else {
                        null
                    }
                }
                "file" -> {
                    val path = uri.path ?: return@runCatching false
                    val file = File(path)
                    if (file.isFile && mayBeAnimatedFormat(mimeType = null, displayName = file.name)) {
                        file.inputStream()
                    } else {
                        null
                    }
                }
                else -> {
                    val mimeType = context.contentResolver.getType(uri)
                    if (!mayBeAnimatedFormat(mimeType = mimeType, displayName = uri.lastPathSegment)) {
                        return@runCatching false
                    }
                    context.contentResolver.openInputStream(uri)
                }
            }
        }
    } ?: return@runCatching false
    stream.use { probeAnimationStream(it).isAnimated }
}.getOrDefault(false)

private fun resolveLocalDirectory(source: String): File? {
    val file = when {
        source.startsWith("/") -> File(source)
        else -> {
            val uri = source.toUri()
            when (uri.scheme?.lowercase()) {
                null -> File(source)
                "file" -> uri.path?.let(::File) ?: return null
                else -> return null
            }
        }
    }
    return file.takeIf { it.isDirectory }
}

private fun mayBeAnimatedFormat(mimeType: String?, displayName: String?): Boolean {
    val normalizedMime = mimeType?.trim()?.lowercase()
    if (!normalizedMime.isNullOrEmpty()) {
        if (normalizedMime == "image/gif" || normalizedMime == "image/webp") return true
        if (normalizedMime.startsWith("image/")) return false
    }
    val fileName = displayName?.substringAfterLast('/')
    val ext = fileName?.substringAfterLast('.', "")?.lowercase()
    return ext == "gif" || ext == "webp" || ext.isNullOrEmpty()
}

private fun hasAnimatedInLocalFolder(
    directory: File,
    processNestedFolders: Boolean,
    maxFiles: Int
): Boolean {
    val pendingDirs = ArrayDeque<File>()
    pendingDirs.add(directory)
    var inspectedFiles = 0
    while (pendingDirs.isNotEmpty() && inspectedFiles < maxFiles) {
        val currentDir = pendingDirs.removeFirst()
        val children = currentDir.listFiles() ?: continue
        children.sortBy { it.name.lowercase() }
        for (child in children) {
            if (inspectedFiles >= maxFiles) return false
            if (child.isDirectory) {
                if (processNestedFolders) {
                    pendingDirs.addLast(child)
                }
                continue
            }
            if (!child.isFile) continue
            inspectedFiles += 1
            if (!mayBeAnimatedFormat(mimeType = null, displayName = child.name)) continue
            val animated = runCatching {
                child.inputStream().use { probeAnimationStream(it).isAnimated }
            }.getOrDefault(false)
            if (animated) return true
        }
    }
    return false
}

private fun hasAnimatedInTreeFolder(
    context: Context,
    treeUri: Uri,
    processNestedFolders: Boolean,
    maxFiles: Int
): Boolean {
    val rootDocumentId = runCatching { DocumentsContract.getTreeDocumentId(treeUri) }.getOrNull()
        ?: return false
    val pendingDocumentIds = ArrayDeque<String>()
    pendingDocumentIds.add(rootDocumentId)
    val contentResolver = context.contentResolver
    val projection = arrayOf(
        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
        DocumentsContract.Document.COLUMN_MIME_TYPE,
        DocumentsContract.Document.COLUMN_DISPLAY_NAME
    )
    var inspectedFiles = 0

    while (pendingDocumentIds.isNotEmpty() && inspectedFiles < maxFiles) {
        val currentDocumentId = pendingDocumentIds.removeFirst()
        val childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, currentDocumentId)
        val cursor = runCatching {
            contentResolver.query(childrenUri, projection, null, null, null)
        }.getOrNull() ?: continue
        cursor.use { c ->
            val docIdIndex = c.getColumnIndex(DocumentsContract.Document.COLUMN_DOCUMENT_ID)
            val mimeIndex = c.getColumnIndex(DocumentsContract.Document.COLUMN_MIME_TYPE)
            val nameIndex = c.getColumnIndex(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
            while (c.moveToNext()) {
                if (inspectedFiles >= maxFiles) return false
                if (docIdIndex < 0) continue
                val childDocId = c.getString(docIdIndex) ?: continue
                val mimeType = if (mimeIndex >= 0) c.getString(mimeIndex) else null
                if (mimeType == DocumentsContract.Document.MIME_TYPE_DIR) {
                    if (processNestedFolders) {
                        pendingDocumentIds.addLast(childDocId)
                    }
                    continue
                }
                val displayName = if (nameIndex >= 0) c.getString(nameIndex) else null
                inspectedFiles += 1
                if (!mayBeAnimatedFormat(mimeType = mimeType, displayName = displayName)) continue
                val childUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, childDocId)
                val animated = runCatching {
                    contentResolver.openInputStream(childUri)?.use { probeAnimationStream(it).isAnimated } ?: false
                }.getOrDefault(false)
                if (animated) return true
            }
        }
    }
    return false
}
