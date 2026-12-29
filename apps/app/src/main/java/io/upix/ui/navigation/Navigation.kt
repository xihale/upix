package io.upix.ui.navigation

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import io.upix.data.model.ProcessingStatus
import io.upix.data.repository.LogRepository
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.lifecycle.viewmodel.compose.viewModel
import androidx.navigation.NavHostController
import androidx.navigation.compose.NavHost
import androidx.navigation.compose.composable
import io.upix.AppContainer
import io.upix.IncomingShareBatch
import io.upix.clearBatchQueue
import io.upix.openQueuedBatchOutput
import io.upix.removeQueuedBatch
import io.upix.restoreBackup
import io.upix.shareImageSource
import io.upix.shareImageSources
import io.upix.shareQueuedBatchOutput
import io.upix.isOutputSizingInvalid
import io.upix.notifyInvalidOutputSize
import io.upix.startProcessing
import io.upix.ui.input.rememberInputSelection
import io.upix.ui.components.RemoteModelsSheet
import io.upix.ui.components.SecondaryScreenScaffold
import io.upix.ui.screens.ConnectionScreen
import io.upix.ui.screens.EncoderSettingsPane
import io.upix.ui.screens.HelpScreen
import io.upix.ui.screens.HomeCallbacks
import io.upix.ui.screens.HomeScreen
import io.upix.ui.screens.LogsScreen
import io.upix.ui.screens.ModelsScreen
import io.upix.ui.screens.SettingsDetail
import io.upix.ui.screens.SettingsScreen
import io.upix.ui.theme.NavEnterTransition
import io.upix.ui.theme.NavExitTransition
import io.upix.ui.theme.NavPopEnterTransition
import io.upix.ui.theme.NavPopExitTransition
import io.upix.viewmodel.DeviceViewModel
import io.upix.viewmodel.MainUiState
import io.upix.viewmodel.MainViewModel
import io.upix.viewmodel.ModelsViewModel
import io.upix.viewmodel.ProcessingUiState
import io.upix.viewmodel.ProcessingViewModel
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.map

/**
 * 导航图自行解析三个 ViewModel（与 UpixApp 同一 Activity 级
 * ViewModelStore，viewModel() 返回同一实例），并在各目的地的调用点
 * 直接绑定 VM 方法。跨 VM 的复合编排回调（startProcessing 等）位于
 * AppCallbacks.kt，此处仅做接线；不经过逐参数透传的回调墙。
 */
@Composable
fun UpixNavigation(
    container: AppContainer,
    navController: NavHostController,
    modifier: Modifier = Modifier,
    incomingShareBatch: IncomingShareBatch? = null,
    onIncomingShareConsumed: (Long) -> Unit = {}
) {
    val context = LocalContext.current
    val mainViewModel: MainViewModel = viewModel(factory = MainViewModel.factory(container))
    val deviceViewModel: DeviceViewModel = viewModel(factory = DeviceViewModel.factory(container))
    val processingViewModel: ProcessingViewModel = viewModel(factory = ProcessingViewModel.factory(container))
    val modelsViewModel: ModelsViewModel = viewModel(factory = ModelsViewModel.factory(container))

    // 仅 mainUiState（低频：选择/配置变化）在导航层收集；高频流（处理进度、
    // 下载进度、连接状态）下沉到各自目的地收集，避免任一更新重跑整个 NavHost。
    val mainUiState by mainViewModel.uiState.collectAsStateWithLifecycle()
    val logRepository = container.logRepository

    val scope = rememberCoroutineScope()

    val inputSelection = rememberInputSelection(
        mainViewModel = mainViewModel,
        processingViewModel = processingViewModel,
        mainUiState = mainUiState,
        logRepository = logRepository
    )

    LaunchedEffect(incomingShareBatch?.id) {
        val batch = incomingShareBatch ?: return@LaunchedEffect
        if (navController.currentDestination?.route != AppScreen.Home.route) {
            navController.navigate(AppScreen.Home.route) {
                popUpTo(AppScreen.Home.route) { inclusive = false }
                launchSingleTop = true
            }
        }
        inputSelection.handlePickedImageUris(
            uris = batch.uris,
            pickerName = "share intent"
        )
        onIncomingShareConsumed(batch.id)
    }

    NavHost(
        navController = navController,
        startDestination = AppScreen.Home.route,
        modifier = modifier,
        enterTransition = { NavEnterTransition },
        exitTransition = { NavExitTransition },
        popEnterTransition = { NavPopEnterTransition },
        popExitTransition = { NavPopExitTransition }
    ) {
        composable(AppScreen.Home.route) {
            // 仅收集低频处理摘要与连接状态；高频任务进度（4 Hz）和远程模型下载进度
            // （10 Hz）下沉到 StageProcessingOverlay / QueueBottomSheetContent /
            // RemoteModelsSheet 叶子作用域收集，避免 HomeScreen 及其静态子组件重组。
            val initialProcessingSummary = remember(processingViewModel) {
                processingViewModel.uiState.value.withoutTaskForHomeSummary()
            }
            val processingSummaryFlow = remember(processingViewModel) {
                processingViewModel.uiState.toHomeLowFrequencySummary()
            }
            val processingUiState by processingSummaryFlow.collectAsStateWithLifecycle(
                initialValue = initialProcessingSummary
            )
            val connectionState by deviceViewModel.connectionState.collectAsStateWithLifecycle()
            val connectedEndpoint by deviceViewModel.connectedEndpoint.collectAsStateWithLifecycle()
            val remoteFallbackMessage by processingViewModel.remoteFallbackMessage.collectAsStateWithLifecycle()
            var hasBackupAvailable by rememberSaveable { mutableStateOf(false) }

            LaunchedEffect(mainUiState.selectedImagePath, mainUiState.processNestedFolders) {
                val path = mainUiState.selectedImagePath
                hasBackupAvailable = if (path != null) {
                    processingViewModel.hasBackupFor(path, mainUiState.processNestedFolders)
                } else {
                    false
                }
            }

            // 处理完成后清空主页 hero（已选图片）：按 taskId 消费一次，
            // 旋转/返回重放不再清掉用户新选的图；在 LaunchedEffect 内直接收集，
            // 不在组合阶段读取 task 字段。
            var lastClearedTaskId by rememberSaveable { mutableStateOf<String?>(null) }
            LaunchedEffect(processingViewModel, mainViewModel) {
                processingViewModel.uiState
                    .map { state -> state.task?.let { task -> task.id to task.status } }
                    .distinctUntilChanged()
                    .collect { taskSnapshot ->
                        if (taskSnapshot != null &&
                            taskSnapshot.second == ProcessingStatus.COMPLETED &&
                            lastClearedTaskId != taskSnapshot.first
                        ) {
                            lastClearedTaskId = taskSnapshot.first
                            mainViewModel.clearSelectedImage()
                        }
                    }
            }

            val hasInvalidOutputSizingState = remember { mutableStateOf(false) }

            val homeCallbacks = remember(
                context,
                mainViewModel,
                processingViewModel,
                modelsViewModel,
                inputSelection,
                logRepository,
                scope,
                navController,
                hasInvalidOutputSizingState
            ) {
                HomeCallbacks(
                    onClearRemoteFallbackMessage = processingViewModel::clearRemoteFallbackMessage,
                    onSelectModel = mainViewModel::selectModel,
                    onSelectScale = mainViewModel::selectModelByScale,
                    onSelectImages = inputSelection::pickImages,
                    onSelectImageFolder = inputSelection::pickImageFolder,
                    onClearInputSources = {
                        mainViewModel.clearSelectedImage()
                        processingViewModel.clearBatchQueue()
                    },
                    onRemoveInputSource = { source ->
                        mainViewModel.removeInputSource(source)
                        processingViewModel.removeQueuedBatchesBySource(source)
                    },
                    onSelectOutputFolder = inputSelection::pickOutputFolder,
                    onToggleOverwriteOriginal = mainViewModel::setOverwriteOriginalImage,
                    onToggleBackupOriginal = mainViewModel::setBackupOriginalImage,
                    onToggleProcessNestedFolders = mainViewModel::setProcessNestedFolders,
                    onToggleSkipSrMarkedInputs = mainViewModel::setSkipSrMarkedInputs,
                    onSelectOutputFormat = mainViewModel::setOutputImageFormat,
                    onRefreshRemoteModels = modelsViewModel::refreshRemoteModels,
                    onDownloadRemoteModel = modelsViewModel::downloadRemoteModel,
                    onDismissDownloadError = modelsViewModel::dismissDownloadError,
                    onStartProcessing = { onOpenModelDownload ->
                        startProcessing(
                            context = context,
                            mainUiState = mainViewModel.uiState.value,
                            processingUiState = processingViewModel.uiState.value,
                            processingViewModel = processingViewModel,
                            logRepository = logRepository,
                            startQueueWithWritePermissionCheck = inputSelection::startQueueWithWritePermissionCheck,
                            onOpenModelDownload = onOpenModelDownload,
                            hasInvalidOutputSizing = hasInvalidOutputSizingState.value
                        )
                    },
                    onStartBatchQueue = {
                        val currentMainState = mainViewModel.uiState.value
                        if (
                            isOutputSizingInvalid(
                                mainUiState = currentMainState,
                                hasInvalidOutputSizing = hasInvalidOutputSizingState.value
                            )
                        ) {
                            notifyInvalidOutputSize(context, logRepository)
                        } else {
                            processingViewModel.syncPendingQueueDefaults(
                                distributedMode = currentMainState.useRemote,
                                outputDirectoryUri = currentMainState.selectedOutputDirectoryUri,
                                overwriteOriginal = currentMainState.overwriteOriginalImage,
                                backupOriginal = currentMainState.backupOriginalImage,
                                processNestedFolders = currentMainState.processNestedFolders,
                                skipSrMarkedInputs = currentMainState.skipSrMarkedInputs,
                                modelName = currentMainState.selectedModel?.name
                            )
                            inputSelection.startQueueWithWritePermissionCheck(null)
                        }
                    },
                    onPauseBatchQueue = processingViewModel::pauseBatchQueue,
                    onRetryQueuedBatch = { batchId ->
                        processingViewModel.retryQueuedBatch(batchId, autoStart = true)
                    },
                    onRetryQueuedBatchFailedOnly = { batchId ->
                        processingViewModel.retryQueuedBatchFailedOnly(batchId, autoStart = true)
                    },
                    onOpenQueuedBatchOutput = { batchId ->
                        openQueuedBatchOutput(
                            context = context,
                            batchId = batchId,
                            processingViewModel = processingViewModel,
                            logRepository = logRepository,
                            scope = scope
                        )
                    },
                    onShareQueuedBatchOutput = { batchId ->
                        shareQueuedBatchOutput(
                            context = context,
                            batchId = batchId,
                            processingViewModel = processingViewModel,
                            logRepository = logRepository,
                            scope = scope
                        )
                    },
                    onShareImageSource = { source ->
                        shareImageSource(
                            context = context,
                            rawSource = source,
                            logRepository = logRepository,
                            scope = scope
                        )
                    },
                    onShareImageSources = { sources ->
                        shareImageSources(
                            context = context,
                            rawSources = sources,
                            logRepository = logRepository,
                            scope = scope
                        )
                    },
                    onRemoveQueuedBatch = { batchId ->
                        removeQueuedBatch(
                            batchId = batchId,
                            mainViewModel = mainViewModel,
                            processingViewModel = processingViewModel
                        )
                    },
                    onClearBatchQueue = {
                        clearBatchQueue(
                            mainUiState = mainViewModel.uiState.value,
                            mainViewModel = mainViewModel,
                            processingViewModel = processingViewModel
                        )
                    },
                    onCancelProcessing = processingViewModel::cancelProcessing,
                    onResumeProcessing = processingViewModel::resumeLastProcessing,
                    onRetryFailedItems = processingViewModel::retryFailedItems,
                    onResumePendingItem = processingViewModel::resumePendingItem,
                    onRetryFailedItem = processingViewModel::retryFailedItem,
                    onDiscardCheckpoint = processingViewModel::discardCheckpoint,
                    onRestoreBackup = {
                        restoreBackup(
                            context = context,
                            mainUiState = mainViewModel.uiState.value,
                            processingViewModel = processingViewModel,
                            scope = scope,
                            onBackupAvailabilityChanged = { hasBackupAvailable = it }
                        )
                    },
                    onCancelDownload = modelsViewModel::cancelDownload,
                    onResolveQueuedBatchOutputUri = processingViewModel::outputUriForQueuedBatch,
                    onResolveQueuedBatchOutputUris = processingViewModel::outputUrisForQueuedBatch,
                    onResolveQueuedBatchPreviewPair = processingViewModel::previewPairForQueuedBatch,
                    onResolveQueuedBatchCompareSources = processingViewModel::compareBeforeSourcesForQueuedBatch,
                    onOpenHelp = {
                        navController.navigate(AppScreen.Help.route)
                    },
                    onDismissLastRunOutcome = processingViewModel::dismissLastRunOutcome,
                    onClearAutoUploadError = mainViewModel::clearAutoUploadError,
                    onSelectOutputSizeMode = mainViewModel::setOutputSizeMode,
                    onSelectOutputScale = mainViewModel::setOutputScale,
                    onChangeOutputDimensions = mainViewModel::setOutputDimensions,
                    onSelectResizeFilter = mainViewModel::setResizeFilter,
                    onSelectModelSource = modelsViewModel::selectModelSource,
                    onToggleTtaMode = mainViewModel::setTtaMode,
                    onToggleDoubleUpscale = mainViewModel::setDoubleUpscale,
                    onRefreshRemoteModelsIfEmpty = {
                        if (modelsViewModel.uiState.value.remoteModels.isEmpty()) {
                            modelsViewModel.refreshRemoteModels()
                        }
                    },
                    onOutputSizingInvalidChanged = { invalid ->
                        hasInvalidOutputSizingState.value = invalid
                    }
                )
            }

            DestinationContainer {
                HomeScreen(
                    state = mainUiState,
                    processingUiState = processingUiState,
                    connectionState = connectionState,
                    connectedEndpoint = connectedEndpoint,
                    remoteFallbackMessage = remoteFallbackMessage,
                    hasBackupAvailable = hasBackupAvailable,
                    countFolderImages = processingViewModel::countFolderImages,
                    callbacks = homeCallbacks,
                    taskFlow = processingViewModel.taskFlow,
                    remoteUiStateFlow = modelsViewModel.uiState
                )
            }
        }
        composable(AppScreen.Devices.route) {
            val deviceUiState by deviceViewModel.uiState.collectAsStateWithLifecycle()
            val connectionState by deviceViewModel.connectionState.collectAsStateWithLifecycle()
            val connectedEndpoint by deviceViewModel.connectedEndpoint.collectAsStateWithLifecycle()
            DestinationContainer {
                ConnectionScreen(
                    state = deviceUiState,
                    connectionState = connectionState,
                    connectedEndpoint = connectedEndpoint,
                    onDisconnect = deviceViewModel::disconnect,
                    onCancelConnect = deviceViewModel::cancelConnection,
                    onShowManualConnectDialog = deviceViewModel::showManualConnectDialog,
                    onManualConnect = deviceViewModel::connectManual,
                    onConnectByQr = deviceViewModel::connectByQrPayload,
                    onClearConnectionError = deviceViewModel::clearConnectionError,
                    onConfirmFingerprint = deviceViewModel::confirmFingerprintAndConnect,
                    onCancelFingerprint = deviceViewModel::cancelFingerprintConfirm
                )
            }
        }
        composable(AppScreen.Settings.route) {
            DestinationContainer {
                SettingsScreen(
                    onOpenModels = {
                        navController.navigate(AppScreen.SettingsModels.route)
                    },
                    onOpenLogs = {
                        navController.navigate(AppScreen.SettingsLogs.route)
                    },
                    onOpenHelp = {
                        navController.navigate(AppScreen.Help.route)
                    },
                    onOpenEncoder = {
                        navController.navigate(AppScreen.SettingsEncoder.route)
                    },
                    qualityEnhancementSettings = mainUiState.qualityEnhancementSettings,
                    onToggleTtaMode = mainViewModel::setTtaMode,
                    onToggleDoubleUpscale = mainViewModel::setDoubleUpscale,
                    detailPaneContent = { detail ->
                        // medium+ 双栏 detail pane 直接嵌入子页：按 detail 分支按需收集，
                        // 避免 compact 单栏或切至其它子页时被高频流触发后台重组。
                        when (detail) {
                            SettingsDetail.MODELS -> ModelsRouteContent(
                                mainUiState = mainUiState,
                                mainViewModel = mainViewModel,
                                modelsViewModel = modelsViewModel,
                                onImportModels = inputSelection::importModels
                            )
                            SettingsDetail.LOGS -> LogsRouteContent(
                                logRepository = logRepository
                            )
                            SettingsDetail.HELP -> HelpRouteContent(
                                mainUiState = mainUiState,
                                modelsViewModel = modelsViewModel
                            )
                            SettingsDetail.ENCODER -> EncoderRouteContent(
                                mainUiState = mainUiState,
                                mainViewModel = mainViewModel
                            )
                        }
                    }
                )
            }
        }
        composable(AppScreen.SettingsModels.route) {
            SecondaryScreenScaffold(
                titleRes = AppScreen.SettingsModels.titleRes,
                onBack = { navController.popBackStack() }
            ) {
                ModelsRouteContent(
                    mainUiState = mainUiState,
                    mainViewModel = mainViewModel,
                    modelsViewModel = modelsViewModel,
                    onImportModels = inputSelection::importModels
                )
            }
        }
        composable(AppScreen.SettingsLogs.route) {
            SecondaryScreenScaffold(
                titleRes = AppScreen.SettingsLogs.titleRes,
                onBack = { navController.popBackStack() }
            ) {
                LogsRouteContent(
                    logRepository = logRepository
                )
            }
        }
        composable(AppScreen.SettingsEncoder.route) {
            SecondaryScreenScaffold(
                titleRes = AppScreen.SettingsEncoder.titleRes,
                onBack = { navController.popBackStack() }
            ) {
                EncoderRouteContent(
                    mainUiState = mainUiState,
                    mainViewModel = mainViewModel
                )
            }
        }
        composable(AppScreen.Help.route) {
            SecondaryScreenScaffold(
                titleRes = AppScreen.Help.titleRes,
                onBack = { navController.popBackStack() }
            ) {
                HelpRouteContent(
                    mainUiState = mainUiState,
                    modelsViewModel = modelsViewModel
                )
            }
        }
    }
}

@Composable
private fun ModelsRouteContent(
    mainUiState: MainUiState,
    mainViewModel: MainViewModel,
    modelsViewModel: ModelsViewModel,
    onImportModels: () -> Unit
) {
    val modelsUiState by modelsViewModel.uiState.collectAsStateWithLifecycle()
    val phoneModelNames = remember(mainUiState.models) {
        mainUiState.models.mapTo(HashSet(mainUiState.models.size)) { it.name }
    }
    ModelsScreen(
        library = mainUiState.library,
        phoneModelNames = phoneModelNames,
        pcConnected = mainUiState.useRemote,
        onRefreshModels = mainViewModel::refreshModels,
        onImportModels = onImportModels,
        onDeleteModel = mainViewModel::deleteModel,
        modelDirectoryPath = mainUiState.modelDirectoryPath,
        uploadingToPc = mainUiState.uploadingToPc,
        downloadingFromPc = mainUiState.downloadingFromPc,
        onUploadToPc = mainViewModel::uploadModelToPc,
        onDownloadFromPc = mainViewModel::downloadModelFromPc,
        pcSyncErrors = mainUiState.pcSyncErrors,
        onDismissPcSyncError = mainViewModel::clearPcSyncError,
        remoteUiState = modelsUiState,
        onRefreshRemoteModels = modelsViewModel::refreshRemoteModels,
        onDownloadRemoteModel = modelsViewModel::downloadRemoteModel,
        onDismissDownloadError = modelsViewModel::dismissDownloadError,
        onCancelDownload = modelsViewModel::cancelDownload,
        onSelectModelSource = modelsViewModel::selectModelSource
    )
}

@Composable
private fun LogsRouteContent(
    logRepository: LogRepository
) {
    val logs by logRepository.logs.collectAsStateWithLifecycle()
    LogsScreen(
        logs = logs,
        onClearLogs = logRepository::clear
    )
}

@Composable
private fun EncoderRouteContent(
    mainUiState: MainUiState,
    mainViewModel: MainViewModel
) {
    val encoderSettings by mainViewModel.encoderSettings.collectAsStateWithLifecycle()
    EncoderSettingsPane(
        settings = encoderSettings,
        showAvif = mainUiState.avifEncodeCapable,
        onChange = mainViewModel::setEncoderSettings
    )
}

@Composable
private fun HelpRouteContent(
    mainUiState: MainUiState,
    modelsViewModel: ModelsViewModel
) {
    var showRemoteModelsSheet by rememberSaveable { mutableStateOf(false) }
    val modelsUiState by modelsViewModel.uiState.collectAsStateWithLifecycle()

    LaunchedEffect(showRemoteModelsSheet) {
        if (showRemoteModelsSheet && modelsUiState.remoteModels.isEmpty()) {
            modelsViewModel.refreshRemoteModels()
        }
    }

    HelpScreen(
        onDownloadModels = { showRemoteModelsSheet = true }
    )

    if (showRemoteModelsSheet) {
        val installedModelNames = remember(mainUiState.models) {
            mainUiState.models.mapTo(HashSet(mainUiState.models.size)) { it.name }
        }
        RemoteModelsSheet(
            remoteModels = modelsUiState.remoteModels,
            installedModelNames = installedModelNames,
            downloads = modelsUiState.downloads,
            isLoading = modelsUiState.isLoadingRemote,
            errorMessage = modelsUiState.remoteError,
            onRefresh = modelsViewModel::refreshRemoteModels,
            onDownload = modelsViewModel::downloadRemoteModel,
            onDismiss = { showRemoteModelsSheet = false },
            selectedSource = modelsUiState.selectedSource,
            onSelectSource = modelsViewModel::selectModelSource,
            onDismissError = modelsViewModel::dismissDownloadError,
            onCancelDownload = modelsViewModel::cancelDownload
        )
    }
}

@Composable
private fun DestinationContainer(content: @Composable () -> Unit) {
    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(MaterialTheme.colorScheme.background)
    ) {
        content()
    }
}

internal fun ProcessingUiState.withoutTaskForHomeSummary(): ProcessingUiState {
    val canceling = isCanceling || (isProcessing && task?.status == ProcessingStatus.CANCELING)
    return if (task == null && isCanceling == canceling) {
        this
    } else {
        copy(task = null, isCanceling = canceling)
    }
}

internal fun Flow<ProcessingUiState>.toHomeLowFrequencySummary(): Flow<ProcessingUiState> =
    map { state -> state.withoutTaskForHomeSummary() }.distinctUntilChanged()
