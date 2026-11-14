package io.upix.macrobenchmark

import androidx.benchmark.macro.BaselineProfileMode
import androidx.benchmark.macro.CompilationMode
import androidx.benchmark.macro.FrameTimingMetric
import androidx.benchmark.macro.StartupMode
import androidx.benchmark.macro.StartupTimingMetric
import androidx.benchmark.macro.junit4.MacrobenchmarkRule
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.uiautomator.By
import androidx.test.uiautomator.Direction
import androidx.test.uiautomator.Until
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith

@RunWith(AndroidJUnit4::class)
class UpixMacrobenchmark {
    @get:Rule
    val benchmarkRule = MacrobenchmarkRule()

    @Test
    fun startupColdCompilationNone() {
        benchmarkRule.measureRepeated(
            packageName = PACKAGE_NAME,
            metrics = listOf(StartupTimingMetric()),
            compilationMode = CompilationMode.None(),
            startupMode = StartupMode.COLD,
            iterations = 5,
            setupBlock = {
                pressHome()
            }
        ) {
            startActivityAndWait()
            checkNotNull(device.wait(Until.findObject(By.res("home_scroll")), WAIT_TIMEOUT_MS))
        }
    }

    @Test
    fun startupColdBaselineProfile() {
        benchmarkRule.measureRepeated(
            packageName = PACKAGE_NAME,
            metrics = listOf(StartupTimingMetric()),
            compilationMode = CompilationMode.Partial(BaselineProfileMode.UseIfAvailable),
            startupMode = StartupMode.COLD,
            iterations = 5,
            setupBlock = {
                pressHome()
            }
        ) {
            startActivityAndWait()
            checkNotNull(device.wait(Until.findObject(By.res("home_scroll")), WAIT_TIMEOUT_MS))
        }
    }

    @Test
    fun navigationAndScrollFrameTiming() {
        benchmarkRule.measureRepeated(
            packageName = PACKAGE_NAME,
            metrics = listOf(FrameTimingMetric()),
            compilationMode = CompilationMode.Partial(BaselineProfileMode.UseIfAvailable),
            iterations = 4,
            setupBlock = {
                pressHome()
                startActivityAndWait()
                checkNotNull(device.wait(Until.findObject(By.res("home_scroll")), WAIT_TIMEOUT_MS))
                device.findObject(By.res("nav_home"))?.click()
                device.waitForIdle()
            }
        ) {
            checkNotNull(device.wait(Until.findObject(By.res("param_advanced_row")), WAIT_TIMEOUT_MS)).click()
            device.waitForIdle()

            val homeScroll = checkNotNull(device.wait(Until.findObject(By.res("home_scroll")), WAIT_TIMEOUT_MS))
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
