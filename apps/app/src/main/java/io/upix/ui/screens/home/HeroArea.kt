package io.upix.ui.screens.home

import androidx.compose.animation.animateContentSize
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.pager.HorizontalPager
import androidx.compose.foundation.pager.rememberPagerState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.AddPhotoAlternate
import androidx.compose.material.icons.outlined.ChevronLeft
import androidx.compose.material.icons.outlined.ChevronRight
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.CreateNewFolder
import androidx.compose.material.icons.outlined.DeleteSweep
import androidx.compose.material.icons.outlined.FolderOpen
import androidx.compose.material.icons.outlined.Share
import androidx.compose.material.icons.outlined.Visibility
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.gestures.waitForUpOrCancellation
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.width
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.State
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshotFlow
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.Outline
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.Shape
import androidx.compose.ui.graphics.drawscope.clipRect
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.PointerInputChange
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.layout.layout
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalResources
import androidx.compose.ui.platform.LocalWindowInfo
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.res.pluralStringResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.CustomAccessibilityAction
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.customActions
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.stateDescription
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Density
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import io.upix.R
import io.upix.data.repository.FolderInputInfo
import io.upix.data.thumbnails.decodeQueueThumbnailWithBoundsLimit
import io.upix.data.thumbnails.decodeQueueThumbnailWithLimit
import io.upix.data.thumbnails.readImageDimensionsWithLimit
import io.upix.ui.components.UpixModalBottomSheet
import io.upix.ui.screens.LocalHomeRecompositionCounters
import io.upix.ui.theme.ExpandSizeSpec
import io.upix.ui.theme.Spacing
import io.upix.ui.theme.ValueMono
import io.upix.ui.theme.pressable
import io.upix.ui.theme.valueStyleFor
import kotlin.math.abs
import kotlin.math.roundToInt
import androidx.core.net.toUri
import kotlinx.coroutines.flow.distinctUntilChanged

// 320dp 舞台 / 全屏预览 sheet 的解码目标：默认 192px 缩略图在放大 3-5 倍后
// 明显发糊；按展示区域给更高的解码尺寸（缓存 key 已含尺寸，互不污染）。
private const val STAGE_THUMBNAIL_TARGET_SIZE_PX = 640
private const val PREVIEW_THUMBNAIL_TARGET_SIZE_PX = 960

/**
 * 缩略图解码结果：settled=false 表示解码中（渲染空背景，避免占位文案闪一下），
 * settled=true 且 bitmap=null 表示确实无图，才展示回退文案。
 */
internal data class ThumbnailResult(val bitmap: ImageBitmap?, val settled: Boolean)

/**
 * 图片舞台：超分工具的唯一视觉焦点。
 * 空态只留两个显式入口；已选态大图铺满；
 * 处理中由调用方通过 [overlay] 叠加遮罩进度。
 */
@Composable
internal fun ImageStage(
    selectedInputs: List<String>,
    corruptedSources: Set<String>,
    isProcessing: Boolean,
    processNestedFolders: Boolean = true,
    countFolderImages: (suspend (String, Boolean) -> Int?)? = null,
    onAddImage: () -> Unit,
    onAddFolder: () -> Unit,
    onClearInput: () -> Unit,
    onRemoveInput: (String) -> Unit,
    onPreviewInput: (String) -> Unit,
    overlay: (@Composable BoxScope.() -> Unit)? = null
) {
    LocalHomeRecompositionCounters.current?.let { counters ->
        SideEffect { counters.imageStage++ }
    }
    Column(verticalArrangement = Arrangement.spacedBy(Spacing.md)) {
        Surface(
            modifier = Modifier
                .fillMaxWidth()
                .height(if (selectedInputs.isEmpty()) 180.dp else 320.dp)
                // 空态/已选态高度切换（180↔320dp）做尺寸动画，避免舞台跳变。
                .animateContentSize(ExpandSizeSpec),
            shape = MaterialTheme.shapes.large,
            color = MaterialTheme.colorScheme.surfaceContainer
        ) {
            Box(modifier = Modifier.fillMaxSize()) {
                if (selectedInputs.isEmpty()) {
                    EmptyStage(
                        onAddImage = onAddImage,
                        onAddFolder = onAddFolder
                    )
                } else {
                    SelectedStage(
                        selectedInputs = selectedInputs,
                        processNestedFolders = processNestedFolders,
                        countFolderImages = countFolderImages
                    )
                }
                overlay?.invoke(this)
            }
        }

        if (selectedInputs.isNotEmpty()) {
            ThumbnailRow(
                selectedInputs = selectedInputs,
                corruptedSources = corruptedSources,
                onAddImage = onAddImage,
                onAddFolder = onAddFolder,
                onClearInput = onClearInput,
                onRemoveInput = onRemoveInput,
                onPreviewInput = onPreviewInput
            )
        }
    }
}

/** 1/e：斜线上下端点在顶/底边框上的位置比例。 */
private const val INV_E = 0.36787944f

/** 斜线分割形状：斜线左侧（图片区）。 */
private val ImageZoneShape = SlashSideShape(isLeft = true)

/** 斜线分割形状：斜线右侧（文件夹区）。 */
private val FolderZoneShape = SlashSideShape(isLeft = false)

/**
 * 斜线单侧区域：下端点在底边自左 1/e 处，上端点在顶边自右 1/e 处（关于中心对称）；
 * isLeft 取线左侧四边形，否则取右侧。
 */
private class SlashSideShape(private val isLeft: Boolean) : Shape {
    override fun createOutline(
        size: Size,
        layoutDirection: LayoutDirection,
        density: Density
    ): Outline {
        val topX = size.width * (1f - INV_E)
        val bottomX = size.width * INV_E
        val path = Path()
        if (isLeft) {
            path.moveTo(0f, 0f)
            path.lineTo(topX, 0f)
            path.lineTo(bottomX, size.height)
            path.lineTo(0f, size.height)
        } else {
            path.moveTo(topX, 0f)
            path.lineTo(size.width, 0f)
            path.lineTo(size.width, size.height)
            path.lineTo(bottomX, size.height)
        }
        path.close()
        return Outline.Generic(path)
    }
}

/** 左侧梯形重心（W/4, H/2）对齐，避免 BoxWithConstraints 子组合。 */
private object LeftZoneAlignment : Alignment {
    override fun align(
        size: IntSize,
        space: IntSize,
        layoutDirection: LayoutDirection
    ): IntOffset = IntOffset(
        x = space.width / 4 - size.width / 2,
        y = (space.height - size.height) / 2
    )
}

/** 右侧梯形重心（3W/4, H/2）对齐，避免 BoxWithConstraints 子组合。 */
private object RightZoneAlignment : Alignment {
    override fun align(
        size: IntSize,
        space: IntSize,
        layoutDirection: LayoutDirection
    ): IntOffset = IntOffset(
        x = (space.width * 3) / 4 - size.width / 2,
        y = (space.height - size.height) / 2
    )
}

/**
 * 空态：一条 "/" 细线安静地分割舞台（端点位于上下边框 1/e 处），
 * 左侧=图片、右侧=文件夹，点按对应区域触发相应选择。
 */
@Composable
private fun EmptyStage(
    onAddImage: () -> Unit,
    onAddFolder: () -> Unit
) {
    Box(modifier = Modifier.fillMaxSize()) {
        Box(
            modifier = Modifier
                .fillMaxSize()
                .clip(ImageZoneShape)
                .clickable(role = Role.Button, onClick = onAddImage),
            contentAlignment = LeftZoneAlignment
        ) {
            Column(
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(Spacing.sm)
            ) {
                Icon(
                    imageVector = Icons.Outlined.AddPhotoAlternate,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(36.dp)
                )
                Text(
                    text = stringResource(R.string.hero_add_image_cd),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
        }

        Box(
            modifier = Modifier
                .fillMaxSize()
                .clip(FolderZoneShape)
                .clickable(role = Role.Button, onClick = onAddFolder),
            contentAlignment = RightZoneAlignment
        ) {
            Column(
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(Spacing.sm)
            ) {
                Icon(
                    imageVector = Icons.Outlined.CreateNewFolder,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(36.dp)
                )
                Text(
                    text = stringResource(R.string.hero_add_folder_cd),
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
        }

        val lineColor = MaterialTheme.colorScheme.outlineVariant
        Canvas(modifier = Modifier.fillMaxSize()) {
            drawLine(
                color = lineColor,
                start = Offset(size.width * INV_E, size.height),
                end = Offset(size.width * (1f - INV_E), 0f),
                strokeWidth = 1.dp.toPx()
            )
        }
    }
}

@Composable
private fun SelectedStage(
    selectedInputs: List<String>,
    processNestedFolders: Boolean = true,
    countFolderImages: (suspend (String, Boolean) -> Int?)? = null
) {
    val context = LocalContext.current
    val firstSource = selectedInputs.firstOrNull()
    val stageResult by produceState(
        initialValue = ThumbnailResult(bitmap = null, settled = false),
        firstSource
    ) {
        value = ThumbnailResult(
            bitmap = firstSource?.let { source ->
                runCatching {
                    decodeQueueThumbnailWithLimit(
                        context = context,
                        source = source,
                        targetSizePx = STAGE_THUMBNAIL_TARGET_SIZE_PX
                    )
                }.getOrNull()
            },
            settled = true
        )
    }

    Box(modifier = Modifier.fillMaxSize()) {
        val result = stageResult
        when {
            // 解码中：安静的 surfaceContainerHigh 占位井（规范：加载态不用动效骨架）。
            !result.settled -> Box(
                modifier = Modifier
                    .fillMaxSize()
                    .background(MaterialTheme.colorScheme.surfaceContainerHigh)
            )
            result.bitmap != null -> Image(
                bitmap = result.bitmap,
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize()
            )
            // 解码失败（极少数损坏源）：安静回退文案，不阻断继续选图。
            else -> Text(
                text = stringResource(R.string.hero_no_preview),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.align(Alignment.Center)
            )
        }
        // 文件夹源（封面是该文件夹第一张图）：左上角角标明示「整个文件夹 · N 张」，
        // 否则用户会把封面单图误读为只选中了一张。
        if (firstSource?.let(FolderInputInfo::isFolderSource) == true) {
            FolderCountBadge(
                source = firstSource,
                processNestedFolders = processNestedFolders,
                countFolderImages = countFolderImages,
                modifier = Modifier
                    .align(Alignment.TopStart)
                    .padding(Spacing.md)
            )
        }
    }
}

/** 文件夹图片计数（异步枚举，不阻塞封面解码）；null = 还没解析出或枚举失败。 */
@Composable
private fun produceFolderImageCount(
    source: String,
    nested: Boolean = true,
    countFolderImages: (suspend (String, Boolean) -> Int?)? = null
): State<Int?> {
    val context = LocalContext.current
    return produceState<Int?>(initialValue = null, source, nested, countFolderImages) {
        if (!FolderInputInfo.isFolderSource(source)) {
            value = null
            return@produceState
        }
        value = runCatching {
            if (countFolderImages != null) {
                countFolderImages(source, nested)
            } else {
                FolderInputInfo.countImages(context = context, source = source, nested = nested)
            }
        }.getOrNull()
    }
}

/**
 * 文件夹角标：明示当前选中是整个文件夹而非封面单图。
 * 计数解析中/失败只显示「文件夹」；不透明 surfaceContainerHighest 芯片
 * （半透明纪律：舞台只允许遮罩 surface@55%）。
 */
@Composable
private fun FolderCountBadge(
    source: String,
    modifier: Modifier = Modifier,
    processNestedFolders: Boolean = true,
    countFolderImages: (suspend (String, Boolean) -> Int?)? = null
) {
    val folderCount by produceFolderImageCount(
        source = source,
        nested = processNestedFolders,
        countFolderImages = countFolderImages
    )
    Surface(
        modifier = modifier,
        shape = MaterialTheme.shapes.small,
        color = MaterialTheme.colorScheme.surfaceContainerHighest
    ) {
        Row(
            modifier = Modifier.padding(horizontal = Spacing.sm, vertical = Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(Spacing.xs)
        ) {
            Icon(
                imageVector = Icons.Outlined.FolderOpen,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.size(14.dp)
            )
            Text(
                text = folderCount?.let { count ->
                    pluralStringResource(R.plurals.hero_folder_badge_count, count, count)
                } ?: stringResource(R.string.hero_folder_badge),
                style = MaterialTheme.typography.labelMedium,
                color = MaterialTheme.colorScheme.onSurface
            )
        }
    }
}

/**
 * 缩略图行：单击 = 预览，右上角 X = 删除；
 * 行尾收敛三个动作入口（加图 / 加文件夹 / 清空）。
 */
@Composable
private fun ThumbnailRow(
    selectedInputs: List<String>,
    corruptedSources: Set<String>,
    onAddImage: () -> Unit,
    onAddFolder: () -> Unit,
    onClearInput: () -> Unit,
    onRemoveInput: (String) -> Unit,
    onPreviewInput: (String) -> Unit
) {
    LazyRow(
        horizontalArrangement = Arrangement.spacedBy(Spacing.sm),
        contentPadding = androidx.compose.foundation.layout.PaddingValues(
            horizontal = Spacing.xs,
            vertical = Spacing.xs
        )
    ) {
        // 混排两种条目：contentType 让 Lazy 复用同类型槽位，key 保持不变。
        items(
            items = selectedInputs,
            key = { source -> source },
            contentType = { "stage-thumb" }
        ) { source ->
            StageThumbnail(
                source = source,
                isCorrupted = source in corruptedSources,
                onDelete = { onRemoveInput(source) },
                onPreview = { onPreviewInput(source) }
            )
        }
        item(key = "stage-add-image", contentType = "stage-action") {
            StageActionTile(
                icon = Icons.Outlined.AddPhotoAlternate,
                contentDescriptionRes = R.string.hero_add_image_cd,
                onClick = onAddImage
            )
        }
        item(key = "stage-add-folder", contentType = "stage-action") {
            StageActionTile(
                icon = Icons.Outlined.CreateNewFolder,
                contentDescriptionRes = R.string.hero_add_folder_cd,
                onClick = onAddFolder
            )
        }
        item(key = "stage-clear", contentType = "stage-action") {
            StageActionTile(
                icon = Icons.Outlined.DeleteSweep,
                contentDescriptionRes = R.string.hero_clear_all_cd,
                onClick = onClearInput
            )
        }
    }
}

@Composable
private fun StageThumbnail(
    source: String,
    isCorrupted: Boolean,
    onDelete: () -> Unit,
    onPreview: () -> Unit
) {
    Box(modifier = Modifier.size(72.dp)) {
        ThumbnailCell(
            source = source,
            size = 72.dp,
            persistentWell = true,
            modifier = Modifier.fillMaxSize(),
            onClick = onPreview
        ) {
            Text(
                text = if (isCorrupted) {
                    stringResource(R.string.hero_thumbnail_corrupted)
                } else {
                    stringResource(R.string.hero_thumbnail_preview)
                },
                style = MaterialTheme.typography.labelSmall,
                color = if (isCorrupted) {
                    MaterialTheme.colorScheme.error
                } else {
                    MaterialTheme.colorScheme.onSurfaceVariant
                }
            )
        }
        // 文件夹源瓦片：左下角小徽标点明这一格代表整个文件夹。
        if (FolderInputInfo.isFolderSource(source)) {
            Box(
                modifier = Modifier
                    .align(Alignment.BottomStart)
                    .padding(4.dp)
                    .clip(CircleShape)
                    .background(MaterialTheme.colorScheme.surfaceContainerHighest)
                    .padding(3.dp)
            ) {
                Icon(
                    imageVector = Icons.Outlined.FolderOpen,
                    contentDescription = stringResource(R.string.hero_thumbnail_folder_cd),
                    tint = MaterialTheme.colorScheme.onSurface,
                    modifier = Modifier.size(11.dp)
                )
            }
        }
        // 视觉 22dp 圆标，命中区由外层 48dp Box 承担 clickable（MD3 最小触控要求）：
        // clickable 挂在 22dp 内圈会把命中区压回 22dp，48dp 占位必须整体可点。
        Box(
            modifier = Modifier
                .align(Alignment.TopEnd)
                .offset(x = 3.dp, y = (-3).dp)
                .size(48.dp)
                .clip(CircleShape)
                .clickable(role = Role.Button, onClick = onDelete),
            contentAlignment = Alignment.Center
        ) {
            Box(
                modifier = Modifier
                    .size(22.dp)
                    .clip(CircleShape)
                    .background(MaterialTheme.colorScheme.surfaceContainerHighest)
                    .border(1.dp, MaterialTheme.colorScheme.outlineVariant, CircleShape),
                contentAlignment = Alignment.Center
            ) {
                Icon(
                    imageVector = Icons.Outlined.Close,
                    contentDescription = stringResource(R.string.hero_thumbnail_remove_cd),
                    tint = MaterialTheme.colorScheme.onSurface,
                    modifier = Modifier.size(13.dp)
                )
            }
        }
    }
}

@Composable
private fun StageActionTile(
    icon: androidx.compose.ui.graphics.vector.ImageVector,
    contentDescriptionRes: Int,
    onClick: () -> Unit
) {
    Box(
        modifier = Modifier
            .size(72.dp)
            .clip(MaterialTheme.shapes.small)
            .background(MaterialTheme.colorScheme.surfaceContainerLowest)
            .border(1.dp, MaterialTheme.colorScheme.outlineVariant, MaterialTheme.shapes.small)
            .pressable(onClick = onClick),
        contentAlignment = Alignment.Center
    ) {
        Icon(
            imageVector = icon,
            contentDescription = stringResource(contentDescriptionRes),
            tint = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.size(22.dp)
        )
    }
}

private data class PreviewCompareBitmaps(
    val after: ImageBitmap?,
    val before: ImageBitmap?,
    val settled: Boolean,
    val afterDimensions: IntSize? = null
)

private enum class PreviewGestureMode {
    UNDECIDED,
    SPLIT_DRAG,
    TRANSFORM,
    PASS_THROUGH
}

private val SPLIT_DIVIDER_HIT_SLOP = 28.dp
private val SPLIT_HANDLE_SIZE = 40.dp
private const val SPLIT_A11Y_STEP = 0.1f

internal const val PREVIEW_TAG_LABEL_ORIGINAL = "preview_compare_label_original"
internal const val PREVIEW_TAG_LABEL_UPSCALED = "preview_compare_label_upscaled"
internal const val PREVIEW_TAG_SPLIT_HANDLE = "preview_compare_split_handle"
internal const val PREVIEW_TAG_HOLD_ORIGINAL = "preview_compare_hold_original"
internal const val PREVIEW_TAG_VIEWPORT = "preview_compare_viewport"

@Composable
internal fun PreviewBottomSheet(
    sources: List<String>,
    initialIndex: Int = 0,
    compareBeforeSources: Map<String, String> = emptyMap(),
    corruptedSources: Set<String> = emptySet(),
    processNestedFolders: Boolean = true,
    countFolderImages: (suspend (String, Boolean) -> Int?)? = null,
    onShare: ((String) -> Unit)? = null,
    onDismiss: () -> Unit
) {
    if (sources.isEmpty()) {
        return
    }
    // 全出血铺满屏宽：固定 960px 档会被拉伸发糊，解码目标至少取窗口物理宽度。
    val previewTargetPx = maxOf(
        PREVIEW_THUMBNAIL_TARGET_SIZE_PX,
        LocalWindowInfo.current.containerSize.width
    )
    val safeInitialIndex = initialIndex.coerceIn(0, sources.lastIndex)
    val pagerState = rememberPagerState(
        initialPage = safeInitialIndex,
        pageCount = { sources.size }
    )
    val zoomedPages = remember(sources) { mutableStateMapOf<Int, Boolean>() }
    val splitDraggingPages = remember(sources) { mutableStateMapOf<Int, Boolean>() }
    val comparePages = remember(sources, compareBeforeSources) { mutableStateMapOf<Int, Boolean>() }
    val decodedDimensions = remember(sources) { mutableStateMapOf<String, IntSize>() }
    val currentPage = if (sources.size > 1) {
        pagerState.currentPage.coerceIn(0, sources.lastIndex)
    } else {
        0
    }
    val currentSource = sources[currentPage]
    val currentIsCorrupted = currentSource in corruptedSources
    val isCurrentPageZoomed = zoomedPages[currentPage] == true
    val isCurrentPageSplitDragging = splitDraggingPages[currentPage] == true
    val isCurrentPageCompareMode = comparePages[currentPage] == true
    var isHoldingOriginal by remember(currentPage, currentSource, isCurrentPageCompareMode) {
        mutableStateOf(false)
    }

    UpixModalBottomSheet(onDismissRequest = onDismiss) {
        Column(modifier = Modifier.fillMaxWidth()) {
            Box(modifier = Modifier.fillMaxWidth()) {
                if (sources.size > 1) {
                    HorizontalPager(
                        state = pagerState,
                        userScrollEnabled = !isCurrentPageZoomed && !isCurrentPageSplitDragging,
                        modifier = Modifier
                            .fillMaxWidth()
                            .testTag("preview_pager")
                    ) { page ->
                        val pageSource = sources[page]
                        PreviewImagePage(
                            source = pageSource,
                            compareBeforeSource = compareBeforeSources[pageSource],
                            isCorrupted = pageSource in corruptedSources,
                            previewTargetPx = previewTargetPx,
                            isHoldingOriginal = page == currentPage && isHoldingOriginal,
                            onZoomedChanged = { zoomed -> zoomedPages[page] = zoomed },
                            onSplitDragActiveChanged = { dragging -> splitDraggingPages[page] = dragging },
                            onCompareModeChanged = { compare -> comparePages[page] = compare },
                            onDimensionsDecoded = { dims -> decodedDimensions[pageSource] = dims }
                        )
                    }
                    val pageIndicatorCd = stringResource(
                        R.string.preview_page_indicator_cd,
                        currentPage + 1,
                        sources.size
                    )
                    Surface(
                        shape = CircleShape,
                        color = MaterialTheme.colorScheme.scrim.copy(alpha = 0.65f),
                        modifier = Modifier
                            .align(if (isCurrentPageCompareMode) Alignment.TopCenter else Alignment.TopEnd)
                            .padding(Spacing.md)
                            .semantics { contentDescription = pageIndicatorCd }
                            .testTag("preview_page_indicator")
                    ) {
                        Text(
                            text = "${currentPage + 1}/${sources.size}",
                            style = ValueMono,
                            color = MaterialTheme.colorScheme.inverseOnSurface,
                            modifier = Modifier.padding(horizontal = Spacing.sm, vertical = Spacing.xs)
                        )
                    }
                } else {
                    PreviewImagePage(
                        source = currentSource,
                        compareBeforeSource = compareBeforeSources[currentSource],
                        isCorrupted = currentIsCorrupted,
                        previewTargetPx = previewTargetPx,
                        isHoldingOriginal = isHoldingOriginal,
                        onZoomedChanged = { zoomed -> zoomedPages[0] = zoomed },
                        onSplitDragActiveChanged = { dragging -> splitDraggingPages[0] = dragging },
                        onCompareModeChanged = { compare -> comparePages[0] = compare },
                        onDimensionsDecoded = { dims -> decodedDimensions[currentSource] = dims }
                    )
                }
            }
            PreviewSheetFooter(
                source = currentSource,
                dimensions = decodedDimensions[currentSource],
                isFolderSource = FolderInputInfo.isFolderSource(currentSource),
                processNestedFolders = processNestedFolders,
                countFolderImages = countFolderImages,
                isCorrupted = currentIsCorrupted,
                isCompareMode = isCurrentPageCompareMode,
                isHoldingOriginal = isHoldingOriginal,
                onHoldingOriginalChanged = { isHoldingOriginal = it },
                onShare = onShare,
                onDismiss = onDismiss
            )
        }
    }
}

@Composable
internal fun PreviewSheetContent(
    source: String,
    afterBitmap: ImageBitmap?,
    beforeBitmap: ImageBitmap?,
    settled: Boolean,
    isCorrupted: Boolean,
    afterDimensions: IntSize? = afterBitmap?.let { IntSize(it.width, it.height) },
    processNestedFolders: Boolean = true,
    countFolderImages: (suspend (String, Boolean) -> Int?)? = null,
    onSplitDragActiveChanged: (Boolean) -> Unit = {},
    onShare: ((String) -> Unit)? = null,
    onDismiss: () -> Unit
) {
    val isFolderSource = FolderInputInfo.isFolderSource(source)
    val isCompareMode = afterBitmap != null && beforeBitmap != null && !isFolderSource
    var isHoldingOriginal by remember(source, isCompareMode) { mutableStateOf(false) }

    Column(modifier = Modifier.fillMaxWidth()) {
        PreviewImageViewport(
            source = source,
            afterBitmap = afterBitmap,
            beforeBitmap = beforeBitmap,
            settled = settled,
            isCorrupted = isCorrupted,
            isCompareMode = isCompareMode,
            isHoldingOriginal = isHoldingOriginal,
            onZoomedChanged = {},
            onSplitDragActiveChanged = onSplitDragActiveChanged
        )
        PreviewSheetFooter(
            source = source,
            dimensions = afterDimensions,
            isFolderSource = isFolderSource,
            processNestedFolders = processNestedFolders,
            countFolderImages = countFolderImages,
            isCorrupted = isCorrupted,
            isCompareMode = isCompareMode,
            isHoldingOriginal = isHoldingOriginal,
            onHoldingOriginalChanged = { isHoldingOriginal = it },
            onShare = onShare,
            onDismiss = onDismiss
        )
    }
}

@Composable
internal fun PreviewImageViewport(
    source: String,
    afterBitmap: ImageBitmap?,
    beforeBitmap: ImageBitmap?,
    settled: Boolean,
    isCorrupted: Boolean,
    isCompareMode: Boolean,
    isHoldingOriginal: Boolean,
    onZoomedChanged: (Boolean) -> Unit,
    onSplitDragActiveChanged: (Boolean) -> Unit = {}
) {
    // 照片查看器：图片铺满 sheet 宽，视口高度封顶；双指缩放（1-6x）+
    // 拖动平移 + 双击切换放大。长图（高 > 视口）在 1x 即可上下滑动查看。
    var scale by remember(source, isCompareMode) { mutableFloatStateOf(1f) }
    var offset by remember(source, isCompareMode) { mutableStateOf(Offset.Zero) }
    var viewport by remember(source, isCompareMode) { mutableStateOf(IntSize.Zero) }
    var contentSize by remember(source, isCompareMode) { mutableStateOf(IntSize.Zero) }
    var splitFraction by remember(source, isCompareMode) { mutableFloatStateOf(0.5f) }
    val density = LocalDensity.current
    val resources = LocalResources.current
    val splitHandleHitSlopPx = with(density) { SPLIT_DIVIDER_HIT_SLOP.toPx() }
    val currentOnZoomedChanged by rememberUpdatedState(onZoomedChanged)
    val currentOnSplitDragActiveChanged by rememberUpdatedState(onSplitDragActiveChanged)
    val currentIsHoldingOriginal by rememberUpdatedState(isHoldingOriginal)

    LaunchedEffect(source, isCompareMode) {
        snapshotFlow { scale > 1f }
            .distinctUntilChanged()
            .collect { zoomed -> currentOnZoomedChanged(zoomed) }
    }

    // 平移夹取：内容缩放尺寸超出视口的范围内才允许偏移。
    fun clampOffset(candidate: Offset): Offset {
        if (afterBitmap == null || viewport.width == 0 || viewport.height == 0) {
            return Offset.Zero
        }
        val maxX = (((contentSize.width * scale) - viewport.width) / 2f).coerceAtLeast(0f)
        val maxY = (((contentSize.height * scale) - viewport.height) / 2f).coerceAtLeast(0f)
        return Offset(
            x = candidate.x.coerceIn(-maxX, maxX),
            y = candidate.y.coerceIn(-maxY, maxY)
        )
    }

    val originalLabel = stringResource(R.string.preview_compare_original)
    val upscaledLabel = stringResource(R.string.preview_compare_upscaled)
    val dividerCd = stringResource(R.string.preview_compare_divider_cd)
    val moveLeftLabel = stringResource(R.string.preview_compare_move_left)
    val moveRightLabel = stringResource(R.string.preview_compare_move_right)
    val resetSplitLabel = stringResource(R.string.preview_compare_reset_split)

    Box(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = 240.dp, max = 520.dp)
            .testTag(PREVIEW_TAG_VIEWPORT)
            .clipToBounds()
            .background(
                if (isCompareMode) {
                    MaterialTheme.colorScheme.surfaceContainerLowest
                } else {
                    MaterialTheme.colorScheme.surfaceContainerHighest
                }
            )
            .onSizeChanged { viewport = it }
            .pointerInput(source, isCompareMode, splitHandleHitSlopPx) {
                // detectTransformGestures 的按需消费版本：原实现从第一个 move
                // 起就消费全部事件，sheet 的下滑关闭与 pager 横向翻页永远拿不到手势。
                // 这里仅当「未放大（scale ≤ 1）且单指且不在对比线滑块上横向拖拽」时完全不消费，
                // 把纯拖拽让渡给 pager / sheet；滑块水平拖拽、捏合缩放与放大后平移照旧消费。
                val touchSlop = viewConfiguration.touchSlop
                awaitEachGesture {
                    val firstDown = awaitFirstDown(requireUnconsumed = false)
                    val viewportWidth = viewport.width.toFloat()
                    val splitX = viewportWidth * splitFraction
                    val startedNearSplit = isCompareMode &&
                        !currentIsHoldingOriginal &&
                        viewportWidth > 0f &&
                        abs(firstDown.position.x - splitX) <= splitHandleHitSlopPx
                    var splitDragLockActive = false
                    if (startedNearSplit) {
                        splitDragLockActive = true
                        currentOnSplitDragActiveChanged(true)
                    }
                    var gestureMode = PreviewGestureMode.UNDECIDED
                    var zoom = 1f
                    var pan = Offset.Zero
                    var pastTouchSlop = false
                    try {
                        while (true) {
                            val event = awaitPointerEvent()
                            val changes = event.changes
                            var anyConsumed = false
                            var pressedCount = 0
                            var sumDeltaX = 0f
                            var sumDeltaY = 0f
                            var firstPressed: PointerInputChange? = null
                            var secondPressed: PointerInputChange? = null
                            for (i in changes.indices) {
                                val change = changes[i]
                                if (change.isConsumed) {
                                    anyConsumed = true
                                    break
                                }
                                if (change.pressed) {
                                    if (pressedCount == 0) {
                                        firstPressed = change
                                    } else if (pressedCount == 1) {
                                        secondPressed = change
                                    }
                                    pressedCount++
                                    sumDeltaX += change.position.x - change.previousPosition.x
                                    sumDeltaY += change.position.y - change.previousPosition.y
                                }
                            }
                            if (anyConsumed || pressedCount == 0) {
                                break
                            }
                            val primaryPressed = firstPressed ?: break
                            val secondaryPressed = secondPressed
                            val multiTouch = pressedCount >= 2 && secondaryPressed != null
                            if (multiTouch) {
                                gestureMode = PreviewGestureMode.TRANSFORM
                                if (splitDragLockActive) {
                                    splitDragLockActive = false
                                    currentOnSplitDragActiveChanged(false)
                                }
                            }
                            val panChange = Offset(
                                x = sumDeltaX / pressedCount,
                                y = sumDeltaY / pressedCount
                            )
                            val spread = if (multiTouch) {
                                (primaryPressed.position - secondaryPressed.position).getDistance()
                            } else {
                                0f
                            }
                            val zoomChange = if (multiTouch) {
                                val previousSpread = (
                                    primaryPressed.previousPosition -
                                        secondaryPressed.previousPosition
                                    ).getDistance()
                                if (previousSpread > 0f) spread / previousSpread else 1f
                            } else {
                                1f
                            }
                            if (!pastTouchSlop) {
                                zoom *= zoomChange
                                pan += panChange
                                // 与 detectTransformGestures 相同的触达判定。
                                val zoomMotion = abs(1f - zoom) * spread
                                if (zoomMotion > touchSlop || pan.getDistance() > touchSlop) {
                                    pastTouchSlop = true
                                    if (gestureMode == PreviewGestureMode.UNDECIDED) {
                                        gestureMode = when {
                                            multiTouch -> PreviewGestureMode.TRANSFORM
                                            startedNearSplit && abs(pan.x) >= abs(pan.y) ->
                                                PreviewGestureMode.SPLIT_DRAG
                                            scale > 1f -> PreviewGestureMode.TRANSFORM
                                            else -> PreviewGestureMode.PASS_THROUGH
                                        }
                                        if (gestureMode != PreviewGestureMode.SPLIT_DRAG && splitDragLockActive) {
                                            splitDragLockActive = false
                                            currentOnSplitDragActiveChanged(false)
                                        }
                                    }
                                }
                            }
                            when (gestureMode) {
                                PreviewGestureMode.SPLIT_DRAG -> {
                                    if (viewportWidth > 0f) {
                                        splitFraction = (primaryPressed.position.x / viewportWidth)
                                            .coerceIn(0f, 1f)
                                    }
                                    for (i in changes.indices) {
                                        val change = changes[i]
                                        if (change.position != change.previousPosition) {
                                            change.consume()
                                        }
                                    }
                                }
                                PreviewGestureMode.TRANSFORM -> {
                                    if (pastTouchSlop) {
                                        if (zoomChange != 1f) {
                                            scale = (scale * zoomChange).coerceIn(1f, 6f)
                                        }
                                        if (panChange != Offset.Zero) {
                                            offset = clampOffset(offset + panChange)
                                        }
                                    }
                                    for (i in changes.indices) {
                                        val change = changes[i]
                                        if (change.position != change.previousPosition) {
                                            change.consume()
                                        }
                                    }
                                }
                                PreviewGestureMode.UNDECIDED -> {
                                    // 触达阈值前对多指/已放大/对比滑块保持消费：否则 pager/sheet
                                    // 可能在捏合、放大平移或滑块拖拽越过阈值之前先抢占指针。
                                    if (multiTouch || scale > 1f || startedNearSplit) {
                                        for (i in changes.indices) {
                                            val change = changes[i]
                                            if (change.position != change.previousPosition) {
                                                change.consume()
                                            }
                                        }
                                    }
                                }
                                PreviewGestureMode.PASS_THROUGH -> {
                                    // 不消费也不更新图片状态，pager / sheet 自行决定是否翻页或下滑关闭。
                                }
                            }
                        }
                    } finally {
                        if (splitDragLockActive) {
                            currentOnSplitDragActiveChanged(false)
                        }
                    }
                }
            }
            .pointerInput(source, isCompareMode) {
                detectTapGestures(
                    onDoubleTap = {
                        if (scale > 1f) {
                            scale = 1f
                            offset = Offset.Zero
                        } else {
                            scale = 2.5f
                            offset = clampOffset(Offset.Zero)
                        }
                    }
                )
            },
        contentAlignment = Alignment.Center
    ) {
        when {
            // 解码中：只留背景，避免「暂无预览」闪现。
            !settled -> Unit
            afterBitmap != null -> {
                val infiniteHeightLayoutModifier = Modifier.layout { measurable, constraints ->
                    // 无限高测子项：长图拿到完整固有高度布局，居中放入
                    // 视口，溢出由外层 clipToBounds 裁掉。否则父级
                    // heightIn(max) 会把布局压到 520dp，绘制区与平移夹取
                    // 不一致，滑动尽头露出井底色。
                    val placeable = measurable.measure(
                        constraints.copy(minHeight = 0, maxHeight = Constraints.Infinity)
                    )
                    val reported = minOf(placeable.height, constraints.maxHeight)
                    layout(constraints.maxWidth, reported) {
                        // 居中放置：clampOffset 按「内容中心对称 ± 视口」
                        // 夹取，放置也必须围绕同一中心，否则平移窗口会
                        // 滑出位图边界（露灰）或永远看不到某端。
                        placeable.placeRelative(
                            (constraints.maxWidth - placeable.width) / 2,
                            (reported - placeable.height) / 2
                        )
                    }
                }
                // Base layer: Upscaled (or single-image preview).
                // Keep in the composition tree so onSizeChanged continues sizing compareBeforeBitmap,
                // while clipping/skipping occluded pixels in viewport coordinates.
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .heightIn(min = 240.dp)
                        .drawWithContent {
                            if (!isCompareMode) {
                                drawContent()
                            } else {
                                val fraction = if (isHoldingOriginal) 1f else splitFraction
                                when {
                                    fraction >= 1f -> Unit
                                    fraction <= 0f -> drawContent()
                                    else -> {
                                        val verticalPad = viewport.height.toFloat()
                                        clipRect(
                                            left = size.width * fraction,
                                            top = -verticalPad,
                                            right = size.width,
                                            bottom = size.height + verticalPad
                                        ) {
                                            this@drawWithContent.drawContent()
                                        }
                                    }
                                }
                            }
                        },
                    contentAlignment = Alignment.Center
                ) {
                    Image(
                        bitmap = afterBitmap,
                        contentDescription = null,
                        modifier = infiniteHeightLayoutModifier
                            .onSizeChanged { contentSize = it }
                            .graphicsLayer {
                                scaleX = scale
                                scaleY = scale
                                translationX = offset.x
                                translationY = offset.y
                            },
                        contentScale = ContentScale.FillWidth
                    )
                }
                if (isCompareMode) {
                    val compareBeforeBitmap = checkNotNull(beforeBitmap)
                    // Overlay layer: Original scaled to match the upscaled aspect box,
                    // transformed identically and clipped in viewport coordinates.
                    Box(
                        modifier = Modifier
                            .matchParentSize()
                            .drawWithContent {
                                val fraction = if (isHoldingOriginal) 1f else splitFraction
                                when {
                                    fraction <= 0f -> Unit
                                    fraction >= 1f -> drawContent()
                                    else -> clipRect(right = size.width * fraction) {
                                        this@drawWithContent.drawContent()
                                    }
                                }
                            },
                        contentAlignment = Alignment.Center
                    ) {
                        Image(
                            bitmap = compareBeforeBitmap,
                            contentDescription = null,
                            modifier = Modifier
                                .layout { measurable, constraints ->
                                    val targetWidth = if (contentSize.width > 0) {
                                        contentSize.width
                                    } else {
                                        constraints.maxWidth
                                    }
                                    val targetHeight = if (contentSize.height > 0) {
                                        contentSize.height
                                    } else {
                                        constraints.maxHeight
                                    }
                                    val placeable = measurable.measure(
                                        Constraints.fixed(targetWidth, targetHeight)
                                    )
                                    val reported = minOf(placeable.height, constraints.maxHeight)
                                    layout(constraints.maxWidth, reported) {
                                        placeable.placeRelative(
                                            (constraints.maxWidth - placeable.width) / 2,
                                            (reported - placeable.height) / 2
                                        )
                                    }
                                }
                                .graphicsLayer {
                                    scaleX = scale
                                    scaleY = scale
                                    translationX = offset.x
                                    translationY = offset.y
                                },
                            contentScale = ContentScale.FillBounds
                        )
                    }

                    // Top-left pill: Original
                    PreviewCompareLabelPill(
                        text = originalLabel,
                        textColor = MaterialTheme.colorScheme.onSurface,
                        modifier = Modifier
                            .align(Alignment.TopStart)
                            .padding(Spacing.md)
                            .testTag(PREVIEW_TAG_LABEL_ORIGINAL)
                    )

                    // Top-right pill: Upscaled (hidden while holding Original)
                    if (!isHoldingOriginal) {
                        PreviewCompareLabelPill(
                            text = upscaledLabel,
                            textColor = MaterialTheme.colorScheme.primary,
                            modifier = Modifier
                                .align(Alignment.TopEnd)
                                .padding(Spacing.md)
                                .testTag(PREVIEW_TAG_LABEL_UPSCALED)
                        )
                    }

                    // Vertical split divider & centered teal drag handle
                    if (!isHoldingOriginal && viewport.width > 0) {
                        val handleHalfPx = with(density) { (SPLIT_HANDLE_SIZE / 2).roundToPx() }
                        val lineHalfPx = with(density) { 1.dp.roundToPx() }
                        Box(
                            modifier = Modifier
                                .align(Alignment.CenterStart)
                                .fillMaxHeight()
                                .offset {
                                    val dividerX = (viewport.width * splitFraction).roundToInt()
                                    IntOffset(x = dividerX - lineHalfPx, y = 0)
                                }
                                .width(2.dp)
                                .background(MaterialTheme.colorScheme.primary)
                        )
                        Surface(
                            modifier = Modifier
                                .align(Alignment.CenterStart)
                                .offset {
                                    val dividerX = (viewport.width * splitFraction).roundToInt()
                                    IntOffset(x = dividerX - handleHalfPx, y = 0)
                                }
                                .size(SPLIT_HANDLE_SIZE)
                                .testTag(PREVIEW_TAG_SPLIT_HANDLE)
                                .semantics {
                                    contentDescription = dividerCd
                                    stateDescription = resources.getString(
                                        R.string.preview_compare_divider_state,
                                        (splitFraction * 100f).roundToInt()
                                    )
                                    customActions = listOf(
                                        CustomAccessibilityAction(moveLeftLabel) {
                                            splitFraction = (splitFraction - SPLIT_A11Y_STEP)
                                                .coerceIn(0f, 1f)
                                            true
                                        },
                                        CustomAccessibilityAction(moveRightLabel) {
                                            splitFraction = (splitFraction + SPLIT_A11Y_STEP)
                                                .coerceIn(0f, 1f)
                                            true
                                        },
                                        CustomAccessibilityAction(resetSplitLabel) {
                                            splitFraction = 0.5f
                                            true
                                        }
                                    )
                                },
                            shape = CircleShape,
                            color = MaterialTheme.colorScheme.primary,
                            contentColor = MaterialTheme.colorScheme.onPrimary
                        ) {
                            Row(
                                modifier = Modifier.fillMaxSize(),
                                horizontalArrangement = Arrangement.Center,
                                verticalAlignment = Alignment.CenterVertically
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.ChevronLeft,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp)
                                )
                                Icon(
                                    imageVector = Icons.Outlined.ChevronRight,
                                    contentDescription = null,
                                    modifier = Modifier.size(16.dp)
                                )
                            }
                        }
                    }
                }
            }
            else -> Text(
                text = if (isCorrupted) {
                    stringResource(R.string.hero_image_corrupted)
                } else {
                    stringResource(R.string.hero_no_preview)
                },
                style = MaterialTheme.typography.bodyMedium,
                color = if (isCorrupted) {
                    MaterialTheme.colorScheme.error
                } else {
                    MaterialTheme.colorScheme.onSurfaceVariant
                }
            )
        }
    }
}

@Composable
private fun PreviewSheetFooter(
    source: String,
    dimensions: IntSize?,
    isFolderSource: Boolean,
    processNestedFolders: Boolean = true,
    countFolderImages: (suspend (String, Boolean) -> Int?)? = null,
    isCorrupted: Boolean,
    isCompareMode: Boolean,
    isHoldingOriginal: Boolean,
    onHoldingOriginalChanged: (Boolean) -> Unit,
    onShare: ((String) -> Unit)?,
    onDismiss: () -> Unit
) {
    val originalLabel = stringResource(R.string.preview_compare_original)
    val holdOriginalCd = stringResource(R.string.preview_compare_hold_original_cd)
    val showingOriginalState = stringResource(R.string.preview_compare_showing_original)
    val showingSplitState = stringResource(R.string.preview_compare_showing_split)

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(start = Spacing.xl, end = Spacing.sm, top = Spacing.sm, bottom = Spacing.md),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(Spacing.sm)
    ) {
        Column(modifier = Modifier.weight(1f)) {
            // 文件夹源：信息栏明示「文件夹 · N 张图片」（封面图只是首图），
            // 不再展示首图文件名与尺寸造成「只选了一张」的误读。
            val folderCount by produceFolderImageCount(
                source = source,
                nested = processNestedFolders,
                countFolderImages = countFolderImages
            )
            val infoText = if (isFolderSource) {
                folderCount?.let { count ->
                    pluralStringResource(R.plurals.hero_folder_badge_count, count, count)
                } ?: stringResource(R.string.hero_folder_badge)
            } else {
                previewDisplayName(source)
            }
            Text(
                text = infoText,
                style = valueStyleFor(infoText),
                color = MaterialTheme.colorScheme.onSurface,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis
            )
            if (dimensions != null && !isFolderSource) {
                Text(
                    text = "${dimensions.width} \u00d7 ${dimensions.height}",
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
        }
        if (isCompareMode) {
            Surface(
                modifier = Modifier
                    .height(40.dp)
                    .clip(CircleShape)
                    .testTag(PREVIEW_TAG_HOLD_ORIGINAL)
                    .pointerInput(Unit) {
                        awaitEachGesture {
                            awaitFirstDown(requireUnconsumed = false)
                            onHoldingOriginalChanged(true)
                            try {
                                waitForUpOrCancellation()
                            } finally {
                                onHoldingOriginalChanged(false)
                            }
                        }
                    }
                    .semantics(mergeDescendants = true) {
                        contentDescription = holdOriginalCd
                        stateDescription = if (isHoldingOriginal) {
                            showingOriginalState
                        } else {
                            showingSplitState
                        }
                        onClick(label = holdOriginalCd) {
                            onHoldingOriginalChanged(!isHoldingOriginal)
                            true
                        }
                    },
                shape = CircleShape,
                color = if (isHoldingOriginal) {
                    MaterialTheme.colorScheme.primaryContainer
                } else {
                    MaterialTheme.colorScheme.surfaceContainerHigh
                },
                contentColor = if (isHoldingOriginal) {
                    MaterialTheme.colorScheme.onPrimaryContainer
                } else {
                    MaterialTheme.colorScheme.onSurface
                }
            ) {
                Row(
                    modifier = Modifier.padding(horizontal = Spacing.md),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(Spacing.xs)
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Visibility,
                        contentDescription = null,
                        modifier = Modifier.size(18.dp),
                        tint = if (isHoldingOriginal) {
                            MaterialTheme.colorScheme.onPrimaryContainer
                        } else {
                            MaterialTheme.colorScheme.onSurfaceVariant
                        }
                    )
                    Text(
                        text = originalLabel,
                        style = MaterialTheme.typography.labelLarge,
                        maxLines = 1
                    )
                }
            }
        }
        if (!isFolderSource && !isCorrupted && onShare != null) {
            IconButton(onClick = { onShare(source) }) {
                Icon(
                    imageVector = Icons.Outlined.Share,
                    contentDescription = stringResource(R.string.common_share)
                )
            }
        }
        IconButton(onClick = onDismiss) {
            Icon(
                imageVector = Icons.Outlined.Close,
                // 这是预览 sheet 的关闭按钮（不是队列 sheet）：用通用
                // 「关闭」，此前借用 queue_close_cd（"关闭队列"）会让
                // TalkBack 读出错误的操作对象。
                contentDescription = stringResource(R.string.common_close)
            )
        }
    }
}

@Composable
private fun PreviewCompareLabelPill(
    text: String,
    textColor: androidx.compose.ui.graphics.Color,
    modifier: Modifier = Modifier
) {
    Surface(
        modifier = modifier,
        shape = CircleShape,
        color = MaterialTheme.colorScheme.surfaceContainerLowest.copy(alpha = 0.78f),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant)
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.labelSmall,
            color = textColor,
            modifier = Modifier.padding(horizontal = Spacing.md, vertical = Spacing.xs)
        )
    }
}

@Composable
private fun PreviewImagePage(
    source: String,
    compareBeforeSource: String?,
    isCorrupted: Boolean,
    previewTargetPx: Int,
    isHoldingOriginal: Boolean,
    onZoomedChanged: (Boolean) -> Unit,
    onSplitDragActiveChanged: (Boolean) -> Unit = {},
    onCompareModeChanged: (Boolean) -> Unit,
    onDimensionsDecoded: (IntSize) -> Unit
) {
    val context = LocalContext.current
    val effectiveCompareSource = remember(source, compareBeforeSource) {
        val trimmedSource = source.trim()
        val trimmedBefore = compareBeforeSource?.trim()?.ifBlank { null }
        if (trimmedBefore == null ||
            trimmedBefore == trimmedSource ||
            FolderInputInfo.isFolderSource(trimmedSource) ||
            FolderInputInfo.isFolderSource(trimmedBefore)
        ) {
            null
        } else {
            trimmedBefore
        }
    }
    val previewBitmaps by produceState(
        initialValue = PreviewCompareBitmaps(after = null, before = null, settled = false, afterDimensions = null),
        source,
        effectiveCompareSource
    ) {
        val afterDecoded = runCatching {
            decodeQueueThumbnailWithBoundsLimit(
                context = context,
                source = source,
                targetSizePx = previewTargetPx
            )
        }.getOrNull()
        val afterBitmap = afterDecoded?.bitmap
        val afterDimensions = afterDecoded?.sourceSize
            ?: runCatching {
                readImageDimensionsWithLimit(context = context, source = source)
            }.getOrNull()
        val beforeBitmap = if (afterBitmap != null && effectiveCompareSource != null) {
            runCatching {
                decodeQueueThumbnailWithLimit(
                    context = context,
                    source = effectiveCompareSource,
                    targetSizePx = previewTargetPx
                )
            }.getOrNull()
        } else {
            null
        }
        value = PreviewCompareBitmaps(
            after = afterBitmap,
            before = beforeBitmap,
            settled = true,
            afterDimensions = afterDimensions
        )
    }
    val isFolderSource = FolderInputInfo.isFolderSource(source)
    val isCompareMode = previewBitmaps.after != null && previewBitmaps.before != null && !isFolderSource

    LaunchedEffect(source, isCompareMode) {
        onCompareModeChanged(isCompareMode)
    }
    LaunchedEffect(source, previewBitmaps.afterDimensions) {
        previewBitmaps.afterDimensions?.let { dims ->
            onDimensionsDecoded(dims)
        }
    }

    PreviewImageViewport(
        source = source,
        afterBitmap = previewBitmaps.after,
        beforeBitmap = previewBitmaps.before,
        settled = previewBitmaps.settled,
        isCorrupted = isCorrupted,
        isCompareMode = isCompareMode,
        isHoldingOriginal = isHoldingOriginal,
        onZoomedChanged = onZoomedChanged,
        onSplitDragActiveChanged = onSplitDragActiveChanged
    )
}

/** 预览信息栏的显示名：URI 取最后段并 URL 解码，路径取文件名，失败回落「image」。 */
private fun previewDisplayName(source: String): String {
    val raw = runCatching { source.trim().toUri().lastPathSegment }
        .getOrNull()
        ?: source.trim().substringAfterLast('/')
    return runCatching { java.net.URLDecoder.decode(raw, "UTF-8") }
        .getOrDefault(raw)
        .ifBlank { "image" }
}
