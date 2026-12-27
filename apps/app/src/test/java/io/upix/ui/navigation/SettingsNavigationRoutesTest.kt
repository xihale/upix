package io.upix.ui.navigation

import androidx.compose.ui.test.assertIsDisplayed
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithContentDescription
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import androidx.navigation.NavHostController
import androidx.navigation.compose.rememberNavController
import io.upix.AppContainer
import io.upix.R
import io.upix.data.model.LogLevel
import io.upix.ui.theme.UpixTheme
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
class SettingsNavigationRoutesTest {

    @get:Rule
    val composeRule = createComposeRule()

    private val appContext get() = RuntimeEnvironment.getApplication()

    @Test
    @Config(qualifiers = "w411dp-h891dp-xhdpi")
    fun compactSettingsRoutesRenderSharedSubScreenContent() {
        val container = AppContainer(appContext)
        container.logRepository.log(LogLevel.INFO, "NavTest", "Compact log entry")
        lateinit var navController: NavHostController

        composeRule.setContent {
            navController = rememberNavController()
            UpixTheme(darkTheme = true) {
                UpixNavigation(
                    container = container,
                    navController = navController
                )
            }
        }

        composeRule.runOnIdle {
            navController.navigate(AppScreen.Settings.route)
        }
        composeRule.waitForIdle()

        // Models compact route
        composeRule.onNodeWithTag("settings_models_row").performClick()
        composeRule.waitForIdle()
        assertEquals(AppScreen.SettingsModels.route, navController.currentDestination?.route)
        composeRule.onNodeWithText(appContext.getString(R.string.models_import)).assertIsDisplayed()

        // Back to Settings, then Logs compact route
        composeRule.onNodeWithContentDescription(appContext.getString(R.string.cd_back)).performClick()
        composeRule.waitForIdle()
        composeRule.onNodeWithTag("settings_logs_row").performClick()
        composeRule.waitForIdle()
        assertEquals(AppScreen.SettingsLogs.route, navController.currentDestination?.route)
        composeRule.onNodeWithText("Compact log entry", substring = true).assertIsDisplayed()

        // Back to Settings, then Encoder compact route
        composeRule.onNodeWithContentDescription(appContext.getString(R.string.cd_back)).performClick()
        composeRule.waitForIdle()
        composeRule.onNodeWithTag("settings_encoder_row").performClick()
        composeRule.waitForIdle()
        assertEquals(AppScreen.SettingsEncoder.route, navController.currentDestination?.route)
        composeRule.onNodeWithText(appContext.getString(R.string.settings_encoder_quality_hint))
            .assertIsDisplayed()
    }

    @Test
    @Config(qualifiers = "w900dp-h891dp-xhdpi")
    fun adaptiveSettingsDetailPaneRendersSharedSubScreenContent() {
        val container = AppContainer(appContext)
        container.logRepository.log(LogLevel.INFO, "NavTest", "Adaptive log entry")
        lateinit var navController: NavHostController

        composeRule.setContent {
            navController = rememberNavController()
            UpixTheme(darkTheme = true) {
                UpixNavigation(
                    container = container,
                    navController = navController
                )
            }
        }

        composeRule.runOnIdle {
            navController.navigate(AppScreen.Settings.route)
        }
        composeRule.waitForIdle()

        // Models detail pane
        composeRule.onNodeWithTag("settings_models_row").performClick()
        composeRule.waitForIdle()
        assertEquals(AppScreen.Settings.route, navController.currentDestination?.route)
        composeRule.onNodeWithText(appContext.getString(R.string.models_import)).assertIsDisplayed()

        // Logs detail pane
        composeRule.onNodeWithTag("settings_logs_row").performClick()
        composeRule.waitForIdle()
        assertEquals(AppScreen.Settings.route, navController.currentDestination?.route)
        composeRule.onNodeWithText("Adaptive log entry", substring = true).assertIsDisplayed()

        // Encoder detail pane
        composeRule.onNodeWithTag("settings_encoder_row").performClick()
        composeRule.waitForIdle()
        assertEquals(AppScreen.Settings.route, navController.currentDestination?.route)
        composeRule.onNodeWithText(appContext.getString(R.string.settings_encoder_quality_hint))
            .assertIsDisplayed()
    }
}
