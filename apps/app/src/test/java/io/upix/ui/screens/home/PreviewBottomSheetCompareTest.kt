package io.upix.ui.screens.home

import android.graphics.Bitmap
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.semantics.SemanticsActions
import androidx.compose.ui.semantics.SemanticsProperties
import androidx.compose.ui.test.SemanticsMatcher
import androidx.compose.ui.test.assert
import androidx.compose.ui.test.assertIsDisplayed
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.performSemanticsAction
import androidx.compose.ui.test.performTouchInput
import io.upix.ui.theme.UpixTheme
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config

@RunWith(RobolectricTestRunner::class)
@Config(qualifiers = "w411dp-h891dp-xhdpi")
class PreviewBottomSheetCompareTest {

    @get:Rule
    val composeRule = createComposeRule()

    private fun testBitmap(width: Int, height: Int): ImageBitmap =
        Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888).asImageBitmap()

    @Test
    fun compareModeShowsLabelsDividerAndHoldOriginalButton() {
        val after = testBitmap(200, 300)
        val before = testBitmap(100, 150)

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                PreviewSheetContent(
                    source = "content://outputs/portrait_042.png",
                    afterBitmap = after,
                    beforeBitmap = before,
                    settled = true,
                    isCorrupted = false,
                    onShare = {},
                    onDismiss = {}
                )
            }
        }

        composeRule.onNodeWithTag(PREVIEW_TAG_LABEL_ORIGINAL).assertIsDisplayed()
        composeRule.onNodeWithTag(PREVIEW_TAG_LABEL_UPSCALED).assertIsDisplayed()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assertIsDisplayed()
        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL).assertIsDisplayed()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assert(
            SemanticsMatcher.expectValue(SemanticsProperties.StateDescription, "50% original")
        )
    }

    @Test
    fun singleImageFallbackHidesComparisonControlsWhenBeforeBitmapMissing() {
        val after = testBitmap(200, 300)

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                PreviewSheetContent(
                    source = "content://inputs/portrait_042.png",
                    afterBitmap = after,
                    beforeBitmap = null,
                    settled = true,
                    isCorrupted = false,
                    onShare = {},
                    onDismiss = {}
                )
            }
        }

        composeRule.onNodeWithTag(PREVIEW_TAG_LABEL_ORIGINAL).assertDoesNotExist()
        composeRule.onNodeWithTag(PREVIEW_TAG_LABEL_UPSCALED).assertDoesNotExist()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assertDoesNotExist()
        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL).assertDoesNotExist()
    }

    @Test
    fun folderSourceFallsBackToSingleImagePreviewWithoutComparisonChrome() {
        val after = testBitmap(200, 300)
        val before = testBitmap(100, 150)

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                PreviewSheetContent(
                    source = "content://com.android.externalstorage.documents/tree/primary%3APictures",
                    afterBitmap = after,
                    beforeBitmap = before,
                    settled = true,
                    isCorrupted = false,
                    onShare = {},
                    onDismiss = {}
                )
            }
        }

        composeRule.onNodeWithTag(PREVIEW_TAG_LABEL_ORIGINAL).assertDoesNotExist()
        composeRule.onNodeWithTag(PREVIEW_TAG_LABEL_UPSCALED).assertDoesNotExist()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assertDoesNotExist()
        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL).assertDoesNotExist()
    }

    @Test
    fun holdOriginalTemporarilyHidesUpscaledChromeAndRestoresOnRelease() {
        val after = testBitmap(200, 300)
        val before = testBitmap(100, 150)

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                PreviewSheetContent(
                    source = "content://outputs/portrait_042.png",
                    afterBitmap = after,
                    beforeBitmap = before,
                    settled = true,
                    isCorrupted = false,
                    onShare = {},
                    onDismiss = {}
                )
            }
        }

        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL).performTouchInput {
            down(center)
        }
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_LABEL_ORIGINAL).assertIsDisplayed()
        composeRule.onNodeWithTag(PREVIEW_TAG_LABEL_UPSCALED).assertDoesNotExist()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assertDoesNotExist()

        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL).performTouchInput {
            up()
        }
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_LABEL_UPSCALED).assertIsDisplayed()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assertIsDisplayed()
    }

    @Test
    fun draggingSplitHandleUpdatesSplitPositionState() {
        val after = testBitmap(200, 300)
        val before = testBitmap(100, 150)

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                PreviewSheetContent(
                    source = "content://outputs/portrait_042.png",
                    afterBitmap = after,
                    beforeBitmap = before,
                    settled = true,
                    isCorrupted = false,
                    onShare = {},
                    onDismiss = {}
                )
            }
        }

        composeRule.onNodeWithTag(PREVIEW_TAG_VIEWPORT).performTouchInput {
            val start = Offset(centerX, centerY)
            val end = Offset(width * 0.8f, centerY)
            down(start)
            moveTo(end)
            up()
        }
        composeRule.waitForIdle()

        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assert(
            SemanticsMatcher.expectValue(SemanticsProperties.StateDescription, "80% original")
        )
    }

    @Test
    fun accessibilityClickTogglesOriginalView() {
        val after = testBitmap(200, 300)
        val before = testBitmap(100, 150)

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                PreviewSheetContent(
                    source = "content://outputs/portrait_042.png",
                    afterBitmap = after,
                    beforeBitmap = before,
                    settled = true,
                    isCorrupted = false,
                    onShare = {},
                    onDismiss = {}
                )
            }
        }

        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL)
            .performSemanticsAction(SemanticsActions.OnClick)
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assertDoesNotExist()
        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL).assert(
            SemanticsMatcher.expectValue(SemanticsProperties.StateDescription, "Showing original")
        )

        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL)
            .performSemanticsAction(SemanticsActions.OnClick)
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assertIsDisplayed()
        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL).assert(
            SemanticsMatcher.expectValue(SemanticsProperties.StateDescription, "Showing split comparison")
        )
    }
}
