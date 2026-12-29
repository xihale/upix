package io.upix

import android.content.Context
import android.util.Log
import androidx.annotation.VisibleForTesting
import io.upix.data.repository.AppSettingsRepository
import io.upix.data.repository.BatchOutputRepository
import io.upix.data.repository.DeviceRepository
import io.upix.data.repository.InputSourceRepository
import io.upix.data.repository.LogRepository
import io.upix.data.repository.ModelReleaseRepository
import io.upix.data.repository.ModelRepository
import io.upix.data.repository.NativeImageProcessingRepository
import io.upix.data.repository.PairingRepository
import io.upix.data.repository.ProcessingCheckpointRepository
import io.upix.data.repository.ProcessingQueueRepository
import io.upix.nativelib.NCNNEngine
import io.upix.nativelib.NativeWorker
import io.upix.network.CoordinatorClient
import io.upix.service.DevicePowerMonitor
import io.upix.service.ProcessingForegroundCoordinator
import io.upix.util.StringProvider
import java.io.File
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch

class AppContainer(context: Context) {
    val appContext = context.applicationContext

    /** 容器统一的 IO 调度器：所有仓库的文件 IO 注入点，单测可整体替换。 */
    val ioDispatcher: CoroutineDispatcher = Dispatchers.IO

    private val appScope = CoroutineScope(SupervisorJob() + ioDispatcher)
    private val identityLock = Any()

    @Volatile
    private var identityLoaded = false

    val logRepository = LogRepository()
    val stringProvider = StringProvider { resId, formatArgs ->
        io.upix.util.AppLocale.localizedContext(appContext).getString(resId, *formatArgs)
    }
    val appSettingsRepository by lazy { AppSettingsRepository(appContext) }
    val modelRepository by lazy { ModelRepository(appContext, logRepository) }
    val modelReleaseRepository by lazy { ModelReleaseRepository(logRepository) }
    val deviceRepository by lazy { DeviceRepository(logRepository) }
    val pairingRepository by lazy { PairingRepository(appContext, logRepository) }
    val inputSourceRepository by lazy { InputSourceRepository(appContext, logRepository) }
    val batchOutputRepository by lazy { BatchOutputRepository(appContext) }
    val processingCheckpointRepository by lazy {
        ProcessingCheckpointRepository(appContext, logRepository, ioDispatcher)
    }
    val processingQueueRepository by lazy {
        ProcessingQueueRepository(appContext, logRepository, ioDispatcher)
    }
    val gpuIdleReleaseScheduler: GpuIdleReleaseScheduler by lazy {
        GpuIdleReleaseScheduler(
            scope = appScope,
            ioDispatcher = ioDispatcher
        )
    }
    val nativeImageProcessingRepository by lazy {
        NativeImageProcessingRepository(
            context = appContext,
            logRepository = logRepository,
            gpuIdleReleaseScheduler = gpuIdleReleaseScheduler
        )
    }
    val coordinatorClient by lazy {
        CoordinatorClient(appContext, logRepository, ::ensureNativeIdentityLoaded)
    }

    // 批处理前台保活协调器：ProcessingViewModel 推进度进来，
    // ProcessingKeepAliveService 收集同一 StateFlow 渲染通知（见 service/ 包）。
    val processingForegroundCoordinator by lazy { ProcessingForegroundCoordinator(appContext) }

    // 设备电源与热状态监视器：本地批处理期间监测省电模式与温控等级，驱动批间降速与冷却暂停。
    val devicePowerMonitor by lazy { DevicePowerMonitor(appContext) }

    @Volatile
    private var customMemoryTrimCoordinator: AppMemoryTrimCoordinator? = null

    private val defaultMemoryTrimCoordinator by lazy {
        AppMemoryTrimCoordinator(
            scope = appScope,
            ioDispatcher = ioDispatcher,
            gpuIdleReleaseScheduler = gpuIdleReleaseScheduler
        )
    }

    val memoryTrimCoordinator: AppMemoryTrimCoordinator
        get() = customMemoryTrimCoordinator ?: defaultMemoryTrimCoordinator

    @VisibleForTesting
    internal fun setMemoryTrimCoordinatorForTesting(coordinator: AppMemoryTrimCoordinator?) {
        customMemoryTrimCoordinator = coordinator
    }

    /**
     * 幂等加载/创建 Ed25519 长效身份密钥（存于 app 私有 filesDir/identity）。
     * 必须在任何 coordinator/worker 握手前完成；启动时异步预热，首次连接前兜底等待。
     */
    fun ensureNativeIdentityLoaded(): Boolean {
        if (identityLoaded) {
            return true
        }
        synchronized(identityLock) {
            if (identityLoaded) {
                return true
            }
            val identityFile = File(appContext.filesDir, "identity")
            val loaded = runCatching {
                NativeWorker.nativeLoadIdentity(identityFile.absolutePath)
            }.getOrDefault(false)
            if (loaded) {
                identityLoaded = true
                return true
            }
            // 身份缺失意味着后续所有配对/握手都会失败，必须留下明确线索。
            val lastError = runCatching {
                NCNNEngine.nativeGetLastError()
            }.getOrNull()?.trim().orEmpty()
            Log.e(
                TAG,
                "Failed to load/create native identity at ${identityFile.absolutePath}" +
                    (lastError.takeIf { it.isNotBlank() }?.let { ": $it" } ?: "")
            )
            return false
        }
    }

    fun warmUpNativeIdentityAsync() {
        appScope.launch {
            ensureNativeIdentityLoaded()
        }
    }

    private companion object {
        private const val TAG = "Upix"
    }
}
