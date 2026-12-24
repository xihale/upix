package io.upix.ui.navigation

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import io.upix.data.model.ProcessingStatus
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
import io.upix.viewmodel.MainViewModel
import io.upix.viewmodel.ModelsViewModel
import io.upix.viewmodel.ProcessingViewModel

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
    incomingShareBatch: IncomingShareBatch? = null,
    onIncomingShareConsumed: (Long) -> Unit = {},
    modifier: Modifier = Modifier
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
            // 高频流在目的地内收集：处理进度/下载进度/连接状态只失效本目的地。
            val processingUiState by processingViewModel.uiState.collectAsStateWithLifecycle()
            val modelsUiState by modelsViewModel.uiState.collectAsStateWithLifecycle()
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
            // 旋转/返回重放不再清掉用户新选的图。
            var lastClearedTaskId by rememberSaveable { mutableStateOf<String?>(null) }
            LaunchedEffect(processingUiState.task?.id, processingUiState.task?.status) {
                val task = processingUiState.task
                if (task?.status == ProcessingStatus.COMPLETED && lastClearedTaskId != task.id) {
                    lastClearedTaskId = task.id
                    mainViewModel.clearSelectedImage()
                }
            }

            DestinationContainer {
                HomeScreen(
                    state = mainUiState,
                    processingUiState = processingUiState,
                    connectionState = connectionState,
                    connectedEndpoint = connectedEndpoint,
                    remoteFallbackMessage = remoteFallbackMessage,
                    remoteUiState = modelsUiState,
                    hasBackupAvailable = hasBackupAvailable,
                    callbacks = HomeCallbacks(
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
                                mainUiState = mainUiState,
                                processingUiState = processingUiState,
                                processingViewModel = processingViewModel,
                                logRepository = logRepository,
                                startQueueWithWritePermissionCheck = inputSelection::startQueueWithWritePermissionCheck,
                                onOpenModelDownload = onOpenModelDownload
                            )
                        },
                        onStartBatchQueue = {
                            processingViewModel.syncPendingQueueDefaults(
                                distributedMode = mainUiState.useRemote,
                                outputDirectoryUri = mainUiState.selectedOutputDirectoryUri,
                                overwriteOriginal = mainUiState.overwriteOriginalImage,
                                backupOriginal = mainUiState.backupOriginalImage,
                                processNestedFolders = mainUiState.processNestedFolders,
                                skipSrMarkedInputs = mainUiState.skipSrMarkedInputs,
                                modelName = mainUiState.selectedModel?.name
                            )
                            inputSelection.startQueueWithWritePermissionCheck(null)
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
                                mainUiState = mainUiState,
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
                                mainUiState = mainUiState,
                                processingViewModel = processingViewModel,
                                scope = scope,
                                onBackupAvailabilityChanged = { hasBackupAvailable = it }
                            )
                        },
                        onCancelDownload = modelsViewModel::cancelDownload,
                        onResolveQueuedBatchOutputUri = processingViewModel::outputUriForQueuedBatch,
                        onResolveQueuedBatchOutputUris = processingViewModel::outputUrisForQueuedBatch,
                        onResolveQueuedBatchPreviewPair = processingViewModel::previewPairForQueuedBatch,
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
                        onToggleDoubleUpscale = mainViewModel::setDoubleUpscale
                    )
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
                            SettingsDetail.MODELS -> {
                                val modelsUiState by modelsViewModel.uiState.collectAsStateWithLifecycle()
                                val phoneModelNames = remember(mainUiState.models) {
                                    mainUiState.models.mapTo(HashSet(mainUiState.models.size)) { it.name }
                                }
                                ModelsScreen(
                                    library = mainUiState.library,
                                    phoneModelNames = phoneModelNames,
                                    pcConnected = mainUiState.useRemote,
                                    onRefreshModels = mainViewModel::refreshModels,
                                    onImportModels = inputSelection::importModels,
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
                            SettingsDetail.LOGS -> {
                                val logs by logRepository.logs.collectAsStateWithLifecycle()
                                LogsScreen(
                                    logs = logs,
                                    onClearLogs = logRepository::clear
                                )
                            }
                            SettingsDetail.HELP -> HelpRouteContent(
                                mainUiState = mainUiState,
                                modelsViewModel = modelsViewModel
                            )
                            SettingsDetail.ENCODER -> {
                                val encoderSettings by mainViewModel.encoderSettings.collectAsStateWithLifecycle()
                                EncoderSettingsPane(
                                    settings = encoderSettings,
                                    showAvif = mainUiState.avifEncodeCapable,
                                    onChange = mainViewModel::setEncoderSettings
                                )
                            }
                        }
                    }
                )
            }
        }
        composable(AppScreen.SettingsModels.route) {
            val modelsUiState by modelsViewModel.uiState.collectAsStateWithLifecycle()
            val phoneModelNames = remember(mainUiState.models) {
                mainUiState.models.mapTo(HashSet(mainUiState.models.size)) { it.name }
            }
            SecondaryScreenScaffold(
                titleRes = AppScreen.SettingsModels.titleRes,
                onBack = { navController.popBackStack() }
            ) {
                ModelsScreen(
                    library = mainUiState.library,
                    phoneModelNames = phoneModelNames,
                    pcConnected = mainUiState.useRemote,
                    onRefreshModels = mainViewModel::refreshModels,
                    onImportModels = inputSelection::importModels,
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
        }
        composable(AppScreen.SettingsLogs.route) {
            val logs by logRepository.logs.collectAsStateWithLifecycle()
            SecondaryScreenScaffold(
                titleRes = AppScreen.SettingsLogs.titleRes,
                onBack = { navController.popBackStack() }
            ) {
                LogsScreen(
                    logs = logs,
                    onClearLogs = logRepository::clear
                )
            }
        }
        composable(AppScreen.SettingsEncoder.route) {
            val encoderSettings by mainViewModel.encoderSettings.collectAsStateWithLifecycle()
            SecondaryScreenScaffold(
                titleRes = AppScreen.SettingsEncoder.titleRes,
                onBack = { navController.popBackStack() }
            ) {
                EncoderSettingsPane(
                    settings = encoderSettings,
                    showAvif = mainUiState.avifEncodeCapable,
                    onChange = mainViewModel::setEncoderSettings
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
private fun HelpRouteContent(
    mainUiState: io.upix.viewmodel.MainUiState,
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
