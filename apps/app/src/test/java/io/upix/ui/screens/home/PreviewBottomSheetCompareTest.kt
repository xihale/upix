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
import androidx.compose.ui.test.doubleClick
import androidx.compose.ui.test.junit4.v2.createComposeRule
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.performSemanticsAction
import androidx.compose.ui.test.performTouchInput
import androidx.compose.ui.test.pinch
import io.upix.ui.theme.UpixTheme
import org.junit.Assert.assertEquals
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

    @Test
    fun draggingSplitHandleToZeroAndOneBoundariesClampsAndRecovers() {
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

        // Drag from 50% to 0% boundary (and slightly past left edge to verify clamping).
        composeRule.onNodeWithTag(PREVIEW_TAG_VIEWPORT).performTouchInput {
            down(Offset(centerX, centerY))
            moveTo(Offset(-20f, centerY))
            up()
        }
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assert(
            SemanticsMatcher.expectValue(SemanticsProperties.StateDescription, "0% original")
        )

        // Drag from 0% boundary to 100% boundary (and slightly past right edge to verify clamping).
        composeRule.onNodeWithTag(PREVIEW_TAG_VIEWPORT).performTouchInput {
            down(Offset(0f, centerY))
            moveTo(Offset(width + 20f, centerY))
            up()
        }
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assert(
            SemanticsMatcher.expectValue(SemanticsProperties.StateDescription, "100% original")
        )

        // Drag back from 100% boundary to 25%.
        composeRule.onNodeWithTag(PREVIEW_TAG_VIEWPORT).performTouchInput {
            down(Offset((width - 1).toFloat(), centerY))
            moveTo(Offset(width * 0.25f, centerY))
            up()
        }
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assert(
            SemanticsMatcher.expectValue(SemanticsProperties.StateDescription, "25% original")
        )
    }

    @Test
    fun holdOriginalPreservesDraggedSplitPositionOnRelease() {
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
            down(Offset(centerX, centerY))
            moveTo(Offset(width * 0.75f, centerY))
            up()
        }
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assert(
            SemanticsMatcher.expectValue(SemanticsProperties.StateDescription, "75% original")
        )

        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL).performTouchInput {
            down(center)
        }
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assertDoesNotExist()

        composeRule.onNodeWithTag(PREVIEW_TAG_HOLD_ORIGINAL).performTouchInput {
            up()
        }
        composeRule.waitForIdle()
        composeRule.onNodeWithTag(PREVIEW_TAG_SPLIT_HANDLE).assert(
            SemanticsMatcher.expectValue(SemanticsProperties.StateDescription, "75% original")
        )
    }

    @Test
    fun doubleTapEmitsZoomThresholdTransitions() {
        val after = testBitmap(200, 300)
        val before = testBitmap(100, 150)
        val zoomedEvents = mutableListOf<Boolean>()

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                PreviewImageViewport(
                    source = "content://outputs/portrait_042.png",
                    afterBitmap = after,
                    beforeBitmap = before,
                    settled = true,
                    isCorrupted = false,
                    isCompareMode = true,
                    isHoldingOriginal = false,
                    onZoomedChanged = { zoomedEvents.add(it) }
                )
            }
        }

        composeRule.waitForIdle()
        assertEquals(listOf(false), zoomedEvents)

        composeRule.onNodeWithTag(PREVIEW_TAG_VIEWPORT).performTouchInput {
            doubleClick(center)
        }
        composeRule.waitForIdle()
        assertEquals(listOf(false, true), zoomedEvents)

        composeRule.onNodeWithTag(PREVIEW_TAG_VIEWPORT).performTouchInput {
            doubleClick(center)
        }
        composeRule.waitForIdle()
        assertEquals(listOf(false, true, false), zoomedEvents)
    }

    @Test
    fun pinchZoomDeduplicatesZoomThresholdCallbacksAcrossFrames() {
        val after = testBitmap(200, 300)
        val before = testBitmap(100, 150)
        val zoomedEvents = mutableListOf<Boolean>()

        composeRule.setContent {
            UpixTheme(darkTheme = true) {
                PreviewImageViewport(
                    source = "content://outputs/portrait_042.png",
                    afterBitmap = after,
                    beforeBitmap = before,
                    settled = true,
                    isCorrupted = false,
                    isCompareMode = true,
                    isHoldingOriginal = false,
                    onZoomedChanged = { zoomedEvents.add(it) }
                )
            }
        }

        composeRule.waitForIdle()
        assertEquals(listOf(false), zoomedEvents)

        // Pinch out across multiple steps: should emit true exactly once.
        composeRule.onNodeWithTag(PREVIEW_TAG_VIEWPORT).performTouchInput {
            pinch(
                start0 = Offset(centerX - 40f, centerY),
                end0 = Offset(centerX - 180f, centerY),
                start1 = Offset(centerX + 40f, centerY),
                end1 = Offset(centerX + 180f, centerY),
                durationMillis = 200L
            )
        }
        composeRule.waitForIdle()
        assertEquals(listOf(false, true), zoomedEvents)

        // Further pinch out while already zoomed: should not emit duplicate true.
        composeRule.onNodeWithTag(PREVIEW_TAG_VIEWPORT).performTouchInput {
            pinch(
                start0 = Offset(centerX - 60f, centerY),
                end0 = Offset(centerX - 160f, centerY),
                start1 = Offset(centerX + 60f, centerY),
                end1 = Offset(centerX + 160f, centerY),
                durationMillis = 150L
            )
        }
        composeRule.waitForIdle()
        assertEquals(listOf(false, true), zoomedEvents)

        // Pinch back in to 1x: should emit false once.
        composeRule.onNodeWithTag(PREVIEW_TAG_VIEWPORT).performTouchInput {
            pinch(
                start0 = Offset(centerX - 200f, centerY),
                end0 = Offset(centerX - 10f, centerY),
                start1 = Offset(centerX + 200f, centerY),
                end1 = Offset(centerX + 10f, centerY),
                durationMillis = 200L
            )
        }
        composeRule.waitForIdle()
        assertEquals(listOf(false, true, false), zoomedEvents)
    }
}
