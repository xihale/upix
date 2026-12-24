package io.upix.ui.components

import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.test.assertIsDisplayed
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithText
import androidx.compose.ui.test.performClick
import io.upix.data.model.RemoteModel
import io.upix.ui.theme.UpixTheme
import io.upix.viewmodel.RemoteModelDownloadState
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(qualifiers = "w411dp-h891dp-xhdpi")
class RemoteModelsSheetTest {

    @get:Rule
    val composeRule = createComposeRule()

    private val sampleModel = RemoteModel(
        name = "Real-ESRGANv3-anime-x2",
        scale = 2,
        sizeBytes = 1_500_000L,
        sha256 = "0123456789abcdef",
        url = "https://example.com/model.zip"
    )

    @Test
    fun offlineErrorRendersRetryCardInsteadOfEmptyCatalogAndRecoversOnRetry() {
        var models by mutableStateOf<List<RemoteModel>>(emptyList())
        var isLoading by mutableStateOf(false)
        var errorMessage by mutableStateOf<String?>("Check your internet connection and try again.")
        var refreshCalls = 0

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                RemoteModelsSheetContent(
                    remoteModels = models,
                    installedModelNames = emptySet(),
                    downloads = emptyMap(),
                    isLoading = isLoading,
                    errorMessage = errorMessage,
                    onRefresh = {
                        refreshCalls++
                        isLoading = true
                        errorMessage = null
                    },
                    onDownload = {}
                )
            }
        }

        composeRule.onNodeWithText("Couldn't load model catalog").assertIsDisplayed()
        composeRule.onNodeWithText("Check your internet connection and try again.").assertIsDisplayed()
        composeRule.onNodeWithText("Retry").assertIsDisplayed()
        composeRule.onNodeWithText("Remote model catalog is empty").assertDoesNotExist()

        composeRule.onNodeWithText("Retry").performClick()
        assertEquals(1, refreshCalls)
        composeRule.onNodeWithText("Fetching model catalog…").assertIsDisplayed()

        composeRule.runOnIdle {
            isLoading = false
            models = listOf(sampleModel)
        }
        composeRule.onNodeWithText("anime-x2").assertIsDisplayed()
        composeRule.onNodeWithText("Couldn't load model catalog").assertDoesNotExist()
    }

    @Test
    fun refreshErrorWithPopulatedModelsShowsInlineNoticeAndKeepsListAccessible() {
        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                RemoteModelsSheetContent(
                    remoteModels = listOf(sampleModel),
                    installedModelNames = emptySet(),
                    downloads = mapOf(
                        sampleModel.name to RemoteModelDownloadState(
                            failed = true,
                            errorMessage = "Downloaded file failed verification. Please try again."
                        )
                    ),
                    isLoading = false,
                    errorMessage = "Connection timed out. Check your internet connection and try again.",
                    onRefresh = {},
                    onDownload = {}
                )
            }
        }

        composeRule.onNodeWithText("Connection timed out. Check your internet connection and try again.")
            .assertIsDisplayed()
        composeRule.onNodeWithText("anime-x2").assertIsDisplayed()
        composeRule.onNodeWithText("Downloaded file failed verification. Please try again.")
            .assertIsDisplayed()
        composeRule.onNodeWithText("Couldn't load model catalog").assertDoesNotExist()
    }

    @Test
    @Config(qualifiers = "zh-rCN-w411dp-h891dp-xhdpi")
    fun offlineErrorRendersLocalizedChineseCopy() {
        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                RemoteModelsSheetContent(
                    remoteModels = emptyList(),
                    installedModelNames = emptySet(),
                    downloads = emptyMap(),
                    isLoading = false,
                    errorMessage = "请检查网络连接后重试。",
                    onRefresh = {},
                    onDownload = {}
                )
            }
        }

        composeRule.onNodeWithText("无法加载模型目录").assertIsDisplayed()
        composeRule.onNodeWithText("请检查网络连接后重试。").assertIsDisplayed()
        composeRule.onNodeWithText("重试").assertIsDisplayed()
        composeRule.onNodeWithText("远程模型列表为空").assertDoesNotExist()
    }
}
