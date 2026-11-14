package io.upix.macrobenchmark

import android.os.Build
import androidx.benchmark.macro.junit4.BaselineProfileRule
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import androidx.test.uiautomator.By
import androidx.test.uiautomator.Direction
import androidx.test.uiautomator.Until
import org.junit.Assume
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith

@RunWith(AndroidJUnit4::class)
class BaselineProfileGenerator {
    @get:Rule
    val rule = BaselineProfileRule()

    @Test
    fun generate() {
        val generateRequested = InstrumentationRegistry.getArguments()
            .getString("upix.generateBaselineProfile")
            ?.toBoolean() == true
        Assume.assumeTrue(
            "BaselineProfileRule requires API 33+ and -Pandroid.testInstrumentationRunnerArguments.upix.generateBaselineProfile=true",
            Build.VERSION.SDK_INT >= 33 && generateRequested
        )
        rule.collect(
            packageName = PACKAGE_NAME,
            maxIterations = 6,
            stableIterations = 2
        ) {
            pressHome()
            startActivityAndWait()

            val homeScroll = checkNotNull(device.wait(Until.findObject(By.res("home_scroll")), WAIT_TIMEOUT_MS))
            checkNotNull(device.wait(Until.findObject(By.res("param_advanced_row")), WAIT_TIMEOUT_MS)).click()
            device.waitForIdle()
            homeScroll.setGestureMargin(device.displayWidth / 5)
            homeScroll.scroll(Direction.DOWN, 0.8f)
            device.waitForIdle()
            homeScroll.scroll(Direction.UP, 0.8f)
            device.waitForIdle()

            checkNotNull(device.wait(Until.findObject(By.res("nav_devices")), WAIT_TIMEOUT_MS)).click()
            device.waitForIdle()

            checkNotNull(device.wait(Until.findObject(By.res("nav_settings")), WAIT_TIMEOUT_MS)).click()
            checkNotNull(device.wait(Until.findObject(By.res("settings_scroll")), WAIT_TIMEOUT_MS))

            checkNotNull(device.wait(Until.findObject(By.res("settings_models_row")), WAIT_TIMEOUT_MS)).click()
            device.waitForIdle()
            device.pressBack()
            checkNotNull(device.wait(Until.findObject(By.res("settings_scroll")), WAIT_TIMEOUT_MS))

            checkNotNull(device.wait(Until.findObject(By.res("settings_encoder_row")), WAIT_TIMEOUT_MS)).click()
            device.waitForIdle()
            device.pressBack()
            checkNotNull(device.wait(Until.findObject(By.res("settings_scroll")), WAIT_TIMEOUT_MS))

            checkNotNull(device.wait(Until.findObject(By.res("nav_home")), WAIT_TIMEOUT_MS)).click()
            checkNotNull(device.wait(Until.findObject(By.res("home_scroll")), WAIT_TIMEOUT_MS))
        }
    }

    private companion object {
        const val PACKAGE_NAME = "io.upix"
        const val WAIT_TIMEOUT_MS = 5_000L
    }
}
