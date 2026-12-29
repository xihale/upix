package io.upix.service

import android.content.Context
import android.content.Intent
import android.os.Build
import android.os.PowerManager
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows
import org.robolectric.shadows.ShadowPowerManager

@RunWith(RobolectricTestRunner::class)
class DevicePowerMonitorTest {

    private lateinit var context: Context
    private lateinit var powerManager: PowerManager

    @Before
    fun setUp() {
        ShadowPowerManager.reset()
        context = RuntimeEnvironment.getApplication()
        powerManager = context.getSystemService(Context.POWER_SERVICE) as PowerManager
    }

    @After
    fun tearDown() {
        ShadowPowerManager.reset()
    }

    @Test
    fun resolveTierMapsThermalStatusBatterySaverAndHeadroomCorrectly() {
        assertEquals(
            DevicePowerTier.NORMAL,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = false,
                thermalStatus = PowerManager.THERMAL_STATUS_NONE
            )
        )
        assertEquals(
            DevicePowerTier.NORMAL,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = false,
                thermalStatus = PowerManager.THERMAL_STATUS_LIGHT
            )
        )
        assertEquals(
            DevicePowerTier.CONSERVE,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = true,
                thermalStatus = PowerManager.THERMAL_STATUS_NONE
            )
        )
        assertEquals(
            DevicePowerTier.CONSERVE,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = false,
                thermalStatus = PowerManager.THERMAL_STATUS_MODERATE
            )
        )
        assertEquals(
            DevicePowerTier.COOLING,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = false,
                thermalStatus = PowerManager.THERMAL_STATUS_SEVERE
            )
        )
        assertEquals(
            DevicePowerTier.COOLING,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = false,
                thermalStatus = PowerManager.THERMAL_STATUS_LIGHT,
                thermalHeadroom = 1.0f
            )
        )
        assertEquals(
            DevicePowerTier.NORMAL,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = false,
                thermalStatus = PowerManager.THERMAL_STATUS_LIGHT,
                thermalHeadroom = 0.85f
            )
        )
        assertEquals(
            DevicePowerTier.NORMAL,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = false,
                thermalStatus = PowerManager.THERMAL_STATUS_NONE,
                thermalHeadroom = Float.NaN
            )
        )
        assertEquals(
            DevicePowerTier.CRITICAL,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = false,
                thermalStatus = PowerManager.THERMAL_STATUS_CRITICAL
            )
        )
        assertEquals(
            DevicePowerTier.CRITICAL,
            DevicePowerMonitor.resolveTier(
                isPowerSaveMode = true,
                thermalStatus = PowerManager.THERMAL_STATUS_EMERGENCY,
                thermalHeadroom = 1.5f
            )
        )
    }

    @Test
    fun sdk28TracksBatterySaverBroadcastsSkipsThermalApisAndUnregistersOnClose() {
        val shadowPm = Shadows.shadowOf(powerManager)
        shadowPm.setIsPowerSaveMode(false)
        shadowPm.setCurrentThermalStatus(PowerManager.THERMAL_STATUS_SEVERE)

        var headroomSamples = 0
        val monitor = DevicePowerMonitor(
            context = context,
            sdkInt = Build.VERSION_CODES.P,
            powerManager = powerManager,
            thermalHeadroomSampler = {
                headroomSamples += 1
                1.2f
            }
        )

        val handle = monitor.startMonitoring()
        try {
            // API 28 skips API 29+ thermal status and API 30+ headroom.
            assertEquals(DevicePowerTier.NORMAL, monitor.powerTier.value)
            assertEquals(DevicePowerTier.NORMAL, monitor.sampleBetweenItems())
            assertEquals(0, headroomSamples)

            // Enabling Battery Saver + broadcast updates tier to CONSERVE.
            shadowPm.setIsPowerSaveMode(true)
            context.sendBroadcast(Intent(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED))
            Shadows.shadowOf(context.mainLooper).idle()
            assertEquals(DevicePowerTier.CONSERVE, monitor.powerTier.value)
        } finally {
            handle.close()
        }

        // After closing, broadcast receiver is unregistered and tier resets to NORMAL.
        assertEquals(DevicePowerTier.NORMAL, monitor.powerTier.value)
        shadowPm.setIsPowerSaveMode(true)
        context.sendBroadcast(Intent(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED))
        Shadows.shadowOf(context.mainLooper).idle()
        assertEquals(DevicePowerTier.NORMAL, monitor.powerTier.value)
    }

    @Test
    fun sdk29TracksThermalStatusListenerAndUnregistersOnClose() {
        val shadowPm = Shadows.shadowOf(powerManager)
        shadowPm.setIsPowerSaveMode(false)
        shadowPm.setCurrentThermalStatus(PowerManager.THERMAL_STATUS_NONE)

        var headroomSamples = 0
        val monitor = DevicePowerMonitor(
            context = context,
            sdkInt = Build.VERSION_CODES.Q,
            powerManager = powerManager,
            thermalHeadroomSampler = {
                headroomSamples += 1
                1.1f
            }
        )

        val handle = monitor.startMonitoring()
        try {
            assertEquals(DevicePowerTier.NORMAL, monitor.powerTier.value)

            shadowPm.setCurrentThermalStatus(PowerManager.THERMAL_STATUS_MODERATE)
            assertEquals(DevicePowerTier.CONSERVE, monitor.powerTier.value)

            shadowPm.setCurrentThermalStatus(PowerManager.THERMAL_STATUS_SEVERE)
            assertEquals(DevicePowerTier.COOLING, monitor.powerTier.value)

            shadowPm.setCurrentThermalStatus(PowerManager.THERMAL_STATUS_CRITICAL)
            assertEquals(DevicePowerTier.CRITICAL, monitor.powerTier.value)

            // API 29 skips API 30+ headroom sampling.
            shadowPm.setCurrentThermalStatus(PowerManager.THERMAL_STATUS_NONE)
            assertEquals(DevicePowerTier.NORMAL, monitor.sampleBetweenItems())
            assertEquals(0, headroomSamples)
        } finally {
            handle.close()
        }

        // Closing unregisters thermal listener so further status changes do not mutate state.
        shadowPm.setCurrentThermalStatus(PowerManager.THERMAL_STATUS_CRITICAL)
        assertEquals(DevicePowerTier.NORMAL, monitor.powerTier.value)
        assertFalse(monitor.powerTier.value == DevicePowerTier.CRITICAL)
    }

    @Test
    fun sdk30SamplesThermalHeadroomBetweenItemsAndIgnoresNaN() {
        val shadowPm = Shadows.shadowOf(powerManager)
        shadowPm.setIsPowerSaveMode(false)
        shadowPm.setCurrentThermalStatus(PowerManager.THERMAL_STATUS_LIGHT)

        var nextHeadroom = 1.05f
        var headroomSamples = 0
        val monitor = DevicePowerMonitor(
            context = context,
            sdkInt = Build.VERSION_CODES.R,
            powerManager = powerManager,
            thermalHeadroomSampler = {
                headroomSamples += 1
                nextHeadroom
            }
        )

        val handle = monitor.startMonitoring()
        try {
            assertEquals(DevicePowerTier.NORMAL, monitor.powerTier.value)
            assertEquals(0, headroomSamples)

            // Headroom >= 1.0f escalates to COOLING even while thermal status is LIGHT.
            assertEquals(DevicePowerTier.COOLING, monitor.sampleBetweenItems())
            assertEquals(DevicePowerTier.COOLING, monitor.powerTier.value)
            assertEquals(1, headroomSamples)

            // Headroom dropping below 1.0f updates powerTier back to NORMAL via sampleBetweenItems().
            nextHeadroom = 0.75f
            assertEquals(DevicePowerTier.NORMAL, monitor.sampleBetweenItems())
            assertEquals(DevicePowerTier.NORMAL, monitor.powerTier.value)
            assertEquals(2, headroomSamples)

            // Re-entering COOLING and then receiving NaN headroom (rate-limited or unsupported) does not hold COOLING.
            nextHeadroom = 1.05f
            assertEquals(DevicePowerTier.COOLING, monitor.sampleBetweenItems())
            assertEquals(DevicePowerTier.COOLING, monitor.powerTier.value)
            nextHeadroom = Float.NaN
            assertEquals(DevicePowerTier.NORMAL, monitor.sampleBetweenItems())
            assertEquals(DevicePowerTier.NORMAL, monitor.powerTier.value)
            assertTrue(headroomSamples == 4)
        } finally {
            handle.close()
        }
    }
}
