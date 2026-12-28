package io.upix.service

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.Build
import android.os.PowerManager
import androidx.annotation.RequiresApi
import androidx.core.content.ContextCompat
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * Coarse power/thermal tier used to pace local on-device upscaling batches.
 *
 * - [NORMAL]: full speed, concurrent CPU decode-ahead prefetch enabled.
 * - [CONSERVE]: Battery Saver active or moderate thermal pressure; disable
 *   overlapping CPU prefetch and insert a short inter-image pause.
 * - [COOLING]: severe thermal pressure or exhausted thermal headroom (>= 1.0);
 *   pause between images until cooled or a bounded cooldown window elapses.
 * - [CRITICAL]: critical/emergency thermal status; persist checkpoint and stop
 *   the local batch cleanly so the user can resume later.
 */
enum class DevicePowerTier {
    NORMAL,
    CONSERVE,
    COOLING,
    CRITICAL
}

/**
 * Abstraction over [DevicePowerMonitor] so [io.upix.viewmodel.ProcessingRunEngine]
 * can be unit-tested deterministically without system PowerManager state.
 */
interface DevicePowerSource {
    val powerTier: StateFlow<DevicePowerTier>

    /**
     * Begins observing system power/thermal callbacks for an active local run.
     * Callers must close the returned handle in a `finally` block.
     */
    fun startMonitoring(): AutoCloseable

    /**
     * Refreshes power/thermal signals (including API 30+ thermal headroom when
     * supported) between local batch items and returns the updated tier.
     */
    fun sampleBetweenItems(): DevicePowerTier
}

/**
 * Monitors Android [PowerManager] Battery Saver and thermal signals during
 * active local upscaling batches.
 *
 * System broadcast receivers and thermal status listeners are registered only
 * while at least one local batch holds a monitoring handle from
 * [startMonitoring], and unregistered as soon as the last handle closes.
 */
class DevicePowerMonitor(
    context: Context,
    private val sdkInt: Int = Build.VERSION.SDK_INT,
    private val powerManager: PowerManager? =
        context.applicationContext.getSystemService(Context.POWER_SERVICE) as? PowerManager,
    private val headroomForecastSeconds: Int = DEFAULT_HEADROOM_FORECAST_SECONDS,
    private val thermalHeadroomSampler: ((Int) -> Float)? = null
) : DevicePowerSource {

    private val appContext = context.applicationContext
    private val lock = Any()

    private val _powerTier = MutableStateFlow(DevicePowerTier.NORMAL)
    override val powerTier: StateFlow<DevicePowerTier> = _powerTier.asStateFlow()

    private var activeMonitors = 0
    private var powerSaveReceiver: BroadcastReceiver? = null
    private var thermalStatusListener: Any? = null
    private var lastThermalStatus: Int = THERMAL_STATUS_NONE
    private var lastThermalHeadroom: Float = Float.NaN

    override fun startMonitoring(): AutoCloseable {
        synchronized(lock) {
            if (activeMonitors == 0) {
                registerCallbacksLocked()
            }
            activeMonitors += 1
            refreshStateLocked(sampleHeadroom = false)
        }
        val closed = AtomicBoolean(false)
        return AutoCloseable {
            if (closed.compareAndSet(false, true)) {
                stopMonitoring()
            }
        }
    }

    override fun sampleBetweenItems(): DevicePowerTier = synchronized(lock) {
        refreshStateLocked(sampleHeadroom = true)
    }

    private fun stopMonitoring() {
        synchronized(lock) {
            if (activeMonitors <= 0) {
                return
            }
            activeMonitors -= 1
            if (activeMonitors == 0) {
                unregisterCallbacksLocked()
                lastThermalStatus = THERMAL_STATUS_NONE
                lastThermalHeadroom = Float.NaN
                _powerTier.value = DevicePowerTier.NORMAL
            }
        }
    }

    private fun registerCallbacksLocked() {
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(context: Context?, intent: Intent?) {
                if (intent?.action == PowerManager.ACTION_POWER_SAVE_MODE_CHANGED) {
                    synchronized(lock) {
                        if (activeMonitors > 0) {
                            refreshStateLocked(sampleHeadroom = false)
                        }
                    }
                }
            }
        }
        val registered = runCatching {
            ContextCompat.registerReceiver(
                appContext,
                receiver,
                IntentFilter(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED),
                ContextCompat.RECEIVER_NOT_EXPORTED
            )
            true
        }.getOrDefault(false)
        powerSaveReceiver = if (registered) receiver else null

        if (sdkInt >= Build.VERSION_CODES.Q && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            registerThermalListenerApi29Locked()
        }
    }

    private fun unregisterCallbacksLocked() {
        powerSaveReceiver?.let { receiver ->
            runCatching { appContext.unregisterReceiver(receiver) }
        }
        powerSaveReceiver = null

        if (sdkInt >= Build.VERSION_CODES.Q && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            unregisterThermalListenerApi29Locked()
        } else {
            thermalStatusListener = null
        }
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    private fun registerThermalListenerApi29Locked() {
        val pm = powerManager ?: return
        val listener = PowerManager.OnThermalStatusChangedListener { status ->
            synchronized(lock) {
                if (activeMonitors > 0) {
                    lastThermalStatus = status
                    if (status < PowerManager.THERMAL_STATUS_SEVERE) {
                        lastThermalHeadroom = Float.NaN
                    }
                    _powerTier.value = resolveTier(
                        isPowerSaveMode = isPowerSaveModeSafe(),
                        thermalStatus = lastThermalStatus,
                        thermalHeadroom = lastThermalHeadroom
                    )
                }
            }
        }
        val added = runCatching {
            pm.addThermalStatusListener(listener)
            true
        }.getOrDefault(false)
        thermalStatusListener = if (added) listener else null
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    private fun unregisterThermalListenerApi29Locked() {
        val listener = thermalStatusListener as? PowerManager.OnThermalStatusChangedListener
        thermalStatusListener = null
        if (listener != null) {
            runCatching { powerManager?.removeThermalStatusListener(listener) }
        }
    }

    private fun refreshStateLocked(sampleHeadroom: Boolean): DevicePowerTier {
        val isPowerSave = isPowerSaveModeSafe()
        val thermalStatus = readCurrentThermalStatusSafe()
        lastThermalStatus = thermalStatus
        if (sampleHeadroom) {
            lastThermalHeadroom = readThermalHeadroomSafe()
        }
        val tier = resolveTier(
            isPowerSaveMode = isPowerSave,
            thermalStatus = thermalStatus,
            thermalHeadroom = lastThermalHeadroom
        )
        _powerTier.value = tier
        return tier
    }

    private fun isPowerSaveModeSafe(): Boolean =
        runCatching { powerManager?.isPowerSaveMode == true }.getOrDefault(false)

    private fun readCurrentThermalStatusSafe(): Int {
        if (sdkInt >= Build.VERSION_CODES.Q && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            return readCurrentThermalStatusApi29()
        }
        return THERMAL_STATUS_NONE
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    private fun readCurrentThermalStatusApi29(): Int =
        runCatching { powerManager?.currentThermalStatus ?: THERMAL_STATUS_NONE }
            .getOrDefault(THERMAL_STATUS_NONE)

    private fun readThermalHeadroomSafe(): Float {
        if (sdkInt >= Build.VERSION_CODES.R && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val customSampler = thermalHeadroomSampler
            if (customSampler != null) {
                return runCatching { customSampler(headroomForecastSeconds) }.getOrDefault(Float.NaN)
            }
            return readThermalHeadroomApi30()
        }
        return Float.NaN
    }

    @RequiresApi(Build.VERSION_CODES.R)
    private fun readThermalHeadroomApi30(): Float =
        runCatching { powerManager?.getThermalHeadroom(headroomForecastSeconds) ?: Float.NaN }
            .getOrDefault(Float.NaN)

    companion object {
        internal const val DEFAULT_HEADROOM_FORECAST_SECONDS = 10
        internal const val THERMAL_HEADROOM_COOLING_THRESHOLD = 1.0f

        // Mirror PowerManager.THERMAL_STATUS_* integer constants so pure tier
        // mapping works identically on API 26-28 without referencing API 29+ fields.
        internal const val THERMAL_STATUS_NONE = 0
        internal const val THERMAL_STATUS_MODERATE = 2
        internal const val THERMAL_STATUS_SEVERE = 3
        internal const val THERMAL_STATUS_CRITICAL = 4

        internal fun resolveTier(
            isPowerSaveMode: Boolean,
            thermalStatus: Int,
            thermalHeadroom: Float = Float.NaN
        ): DevicePowerTier = when {
            thermalStatus >= THERMAL_STATUS_CRITICAL -> DevicePowerTier.CRITICAL
            thermalStatus >= THERMAL_STATUS_SEVERE -> DevicePowerTier.COOLING
            !thermalHeadroom.isNaN() && thermalHeadroom >= THERMAL_HEADROOM_COOLING_THRESHOLD ->
                DevicePowerTier.COOLING
            isPowerSaveMode || thermalStatus >= THERMAL_STATUS_MODERATE -> DevicePowerTier.CONSERVE
            else -> DevicePowerTier.NORMAL
        }
    }
}
