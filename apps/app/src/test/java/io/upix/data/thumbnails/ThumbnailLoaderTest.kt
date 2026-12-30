package io.upix.data.thumbnails

import android.content.ContentProvider
import android.content.ContentValues
import android.content.Context
import android.content.pm.ProviderInfo
import android.database.Cursor
import android.database.MatrixCursor
import android.graphics.Bitmap
import android.graphics.Color
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.provider.DocumentsContract
import androidx.compose.ui.graphics.asAndroidBitmap
import androidx.compose.ui.unit.IntSize
import androidx.exifinterface.media.ExifInterface
import io.upix.data.repository.InputSourceSpec
import java.io.File
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicInteger
import kotlin.concurrent.thread
import kotlin.math.abs
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.GraphicsMode
import org.robolectric.shadows.ShadowContentResolver

@RunWith(RobolectricTestRunner::class)
@GraphicsMode(GraphicsMode.Mode.NATIVE)
class ThumbnailLoaderTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun calculateInSampleSize_normalAndDownsampledSizes() {
        assertEquals(2, calculateInSampleSize(3024, 4032, 1080))
        assertEquals(1, calculateInSampleSize(800, 600, 1080))
        assertEquals(8, calculateInSampleSize(3024, 4032, 192))
    }

    @Test
    fun calculateInSampleSize_respectsQuadraticPixelBudgetForLongImages() {
        assertEquals(2, calculateInSampleSize(1080, 20_000, 1080))
        assertEquals(4, calculateInSampleSize(2000, 40_000, 1080))
        assertEquals(8, calculateInSampleSize(10_000, 20_000, 1080))
    }

    @Test
    fun calculateInSampleSize_guardsInvalidDimensions() {
        assertEquals(1, calculateInSampleSize(0, 1080, 192))
        assertEquals(1, calculateInSampleSize(1080, 0, 192))
        assertEquals(1, calculateInSampleSize(-100, 1080, 192))
        assertEquals(1, calculateInSampleSize(1080, -100, 192))
        assertEquals(1, calculateInSampleSize(0, 0, 0))
        assertEquals(
            calculateInSampleSize(3024, 4032, 1),
            calculateInSampleSize(3024, 4032, 0)
        )
        assertEquals(
            calculateInSampleSize(3024, 4032, 1),
            calculateInSampleSize(3024, 4032, -10)
        )
    }

    @Test
    fun seekableContentUri_decodesWithSingleOpenFileDescriptorAndArgb8888() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.thumb.seekable"
        val imageFile = createGridJpeg("seekable.jpg", ExifInterface.ORIENTATION_NORMAL)
        val openFileCalls = AtomicInteger(0)

        registerProvider(
            context = context,
            authority = authority,
            onOpenFile = { _ ->
                openFileCalls.incrementAndGet()
                ParcelFileDescriptor.open(imageFile, ParcelFileDescriptor.MODE_READ_ONLY)
            }
        )

        val uri = Uri.parse("content://$authority/seekable.jpg")
        val decoded = runBlocking {
            decodeQueueThumbnailWithLimit(context = context, source = uri.toString(), targetSizePx = 192)
        }

        assertNotNull(decoded)
        val androidBitmap = decoded!!.asAndroidBitmap()
        assertEquals(Bitmap.Config.ARGB_8888, androidBitmap.config)
        assertEquals(24, androidBitmap.width)
        assertEquals(16, androidBitmap.height)
        assertEquals(
            "Seekable SAF thumbnail should open exactly one file descriptor",
            1,
            openFileCalls.get()
        )
    }

    @Test
    fun seekableContentUri_appliesExifRotationWithSingleOpenFileDescriptor() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.thumb.exif"
        val imageFile = createGridJpeg("rotated90.jpg", ExifInterface.ORIENTATION_ROTATE_90)
        val openFileCalls = AtomicInteger(0)

        registerProvider(
            context = context,
            authority = authority,
            onOpenFile = { _ ->
                openFileCalls.incrementAndGet()
                ParcelFileDescriptor.open(imageFile, ParcelFileDescriptor.MODE_READ_ONLY)
            }
        )

        val uri = Uri.parse("content://$authority/rotated90.jpg")
        val decoded = runBlocking {
            decodeQueueThumbnailWithLimit(context = context, source = uri.toString(), targetSizePx = 192)
        }

        assertNotNull(decoded)
        val androidBitmap = decoded!!.asAndroidBitmap()
        assertEquals(Bitmap.Config.ARGB_8888, androidBitmap.config)
        // 3x2 grid (24x16) rotated 90 degrees clockwise -> 2x3 grid (16x24)
        assertEquals(16, androidBitmap.width)
        assertEquals(24, androidBitmap.height)
        assertEquals(
            "Seekable EXIF-rotated thumbnail should open exactly one file descriptor",
            1,
            openFileCalls.get()
        )
        // Source (0,0) red rotates to top-right (1,0); source (0,1) yellow rotates to top-left (0,0)
        assertColorClose(Color.rgb(255, 255, 0), androidBitmap.getPixel(4, 4))
        assertColorClose(Color.rgb(255, 0, 0), androidBitmap.getPixel(12, 4))
    }

    @Test
    fun nonSeekablePipe_fallsBackToStreamDecodingWithExifRotation() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.thumb.pipe"
        val imageBytes = createGridJpeg("pipe_rotated90.jpg", ExifInterface.ORIENTATION_ROTATE_90).readBytes()
        val openFileCalls = AtomicInteger(0)

        registerProvider(
            context = context,
            authority = authority,
            onOpenFile = { _ ->
                val callIdx = openFileCalls.incrementAndGet()
                val fifo = File(tempFolder.root, "thumb-pipe-$callIdx.fifo")
                val mkfifoExit = ProcessBuilder("mkfifo", fifo.absolutePath).start().waitFor()
                assertEquals("mkfifo should succeed", 0, mkfifoExit)
                thread(start = true, isDaemon = true) {
                    runCatching {
                        fifo.outputStream().use { out ->
                            out.write(imageBytes)
                        }
                    }
                }
                ParcelFileDescriptor.open(fifo, ParcelFileDescriptor.MODE_READ_ONLY)
            }
        )

        val uri = Uri.parse("content://$authority/pipe_rotated90.jpg")
        val decoded = runBlocking {
            decodeQueueThumbnailWithLimit(context = context, source = uri.toString(), targetSizePx = 192)
        }

        assertNotNull(decoded)
        val androidBitmap = decoded!!.asAndroidBitmap()
        assertEquals(16, androidBitmap.width)
        assertEquals(24, androidBitmap.height)
        assertColorClose(Color.rgb(255, 255, 0), androidBitmap.getPixel(4, 4))
        assertColorClose(Color.rgb(255, 0, 0), androidBitmap.getPixel(12, 4))
        assertTrue(
            "Non-seekable pipe should fall back to stream opens, got ${openFileCalls.get()}",
            openFileCalls.get() >= 4
        )
    }

    @Test
    fun nullOpenFileDescriptor_fallsBackToInputStreamWithExifRotation() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.thumb.nullfd"
        val imageFile = createGridJpeg("null_fd_rotated90.jpg", ExifInterface.ORIENTATION_ROTATE_90)
        val openCalls = AtomicInteger(0)

        registerProvider(
            context = context,
            authority = authority,
            onOpenFile = { _ ->
                if (openCalls.incrementAndGet() == 1) {
                    null
                } else {
                    ParcelFileDescriptor.open(imageFile, ParcelFileDescriptor.MODE_READ_ONLY)
                }
            }
        )

        val uri = Uri.parse("content://$authority/image.jpg")
        val decoded = runBlocking {
            decodeQueueThumbnailWithLimit(context = context, source = uri.toString(), targetSizePx = 192)
        }

        assertNotNull(decoded)
        val androidBitmap = decoded!!.asAndroidBitmap()
        assertEquals(16, androidBitmap.width)
        assertEquals(24, androidBitmap.height)
        assertColorClose(Color.rgb(255, 255, 0), androidBitmap.getPixel(4, 4))
        assertColorClose(Color.rgb(255, 0, 0), androidBitmap.getPixel(12, 4))
        assertEquals(
            "Expected 1 null openFileDescriptor attempt plus 3 fallback stream opens",
            4,
            openCalls.get()
        )
    }

    @Test
    fun multiFolderBatch_queriesOnlyFirstFolderWhenFirstFolderHasImage() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.thumb.lazy.first"
        val imageFile = createGridJpeg("folder1_img.jpg", ExifInterface.ORIENTATION_NORMAL)
        val queryCalls = AtomicInteger(0)
        val queriedUris = CopyOnWriteArrayList<String>()
        val openFileCalls = AtomicInteger(0)

        registerProvider(
            context = context,
            authority = authority,
            onQuery = { uri ->
                queryCalls.incrementAndGet()
                queriedUris.add(uri.toString())
                MatrixCursor(
                    arrayOf(
                        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                        DocumentsContract.Document.COLUMN_MIME_TYPE,
                        DocumentsContract.Document.COLUMN_DISPLAY_NAME
                    )
                ).apply {
                    when {
                        uri.toString().contains("folder1") ->
                            addRow(arrayOf("folder1/photo1.jpg", "image/jpeg", "photo1.jpg"))
                        uri.toString().contains("folder2") ->
                            addRow(arrayOf("folder2/photo2.jpg", "image/jpeg", "photo2.jpg"))
                        uri.toString().contains("folder3") ->
                            addRow(arrayOf("folder3/photo3.jpg", "image/jpeg", "photo3.jpg"))
                    }
                }
            },
            onOpenFile = { _ ->
                openFileCalls.incrementAndGet()
                ParcelFileDescriptor.open(imageFile, ParcelFileDescriptor.MODE_READ_ONLY)
            }
        )

        val tree1 = DocumentsContract.buildTreeDocumentUri(authority, "folder1")
        val tree2 = DocumentsContract.buildTreeDocumentUri(authority, "folder2")
        val tree3 = DocumentsContract.buildTreeDocumentUri(authority, "folder3")
        val batchSource = InputSourceSpec.encode(listOf(tree1.toString(), tree2.toString(), tree3.toString()))!!

        val firstDecode = runBlocking {
            decodeQueueThumbnailWithLimit(context = context, source = batchSource, targetSizePx = 192)
        }
        assertNotNull(firstDecode)
        assertEquals("Should query only the first folder", 1, queryCalls.get())
        assertTrue(queriedUris.single().contains("folder1"))
        assertEquals(1, openFileCalls.get())

        // Subsequent decode at a larger target size should reuse the cached winning candidate without re-querying.
        val secondDecode = runBlocking {
            decodeQueueThumbnailWithLimit(context = context, source = batchSource, targetSizePx = 640)
        }
        assertNotNull(secondDecode)
        assertEquals("Subsequent size decode should not re-query tree folders", 1, queryCalls.get())
        assertEquals(2, openFileCalls.get())
    }

    @Test
    fun multiFolderBatch_advancesLazilyWhenFirstFolderHasNoImage() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.thumb.lazy.second"
        val imageFile = createGridJpeg("folder2_img.jpg", ExifInterface.ORIENTATION_NORMAL)
        val queryCalls = AtomicInteger(0)
        val openFileCalls = AtomicInteger(0)

        registerProvider(
            context = context,
            authority = authority,
            onQuery = { uri ->
                queryCalls.incrementAndGet()
                MatrixCursor(
                    arrayOf(
                        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                        DocumentsContract.Document.COLUMN_MIME_TYPE,
                        DocumentsContract.Document.COLUMN_DISPLAY_NAME
                    )
                ).apply {
                    when {
                        uri.toString().contains("folder1") ->
                            addRow(arrayOf("folder1/notes.txt", "text/plain", "notes.txt"))
                        uri.toString().contains("folder2") ->
                            addRow(arrayOf("folder2/photo2.jpg", "image/jpeg", "photo2.jpg"))
                        uri.toString().contains("folder3") ->
                            addRow(arrayOf("folder3/photo3.jpg", "image/jpeg", "photo3.jpg"))
                    }
                }
            },
            onOpenFile = { uri ->
                if (uri.toString().contains("photo2.jpg")) {
                    openFileCalls.incrementAndGet()
                    ParcelFileDescriptor.open(imageFile, ParcelFileDescriptor.MODE_READ_ONLY)
                } else {
                    null
                }
            }
        )

        val tree1 = DocumentsContract.buildTreeDocumentUri(authority, "folder1")
        val tree2 = DocumentsContract.buildTreeDocumentUri(authority, "folder2")
        val tree3 = DocumentsContract.buildTreeDocumentUri(authority, "folder3")
        val batchSource = InputSourceSpec.encode(listOf(tree1.toString(), tree2.toString(), tree3.toString()))!!

        val firstDecode = runBlocking {
            decodeQueueThumbnailWithLimit(context = context, source = batchSource, targetSizePx = 192)
        }
        assertNotNull(firstDecode)
        assertEquals("Should stop after second folder succeeds without querying third", 2, queryCalls.get())
        assertEquals(1, openFileCalls.get())

        val secondDecode = runBlocking {
            decodeQueueThumbnailWithLimit(context = context, source = batchSource, targetSizePx = 640)
        }
        assertNotNull(secondDecode)
        assertEquals("Winning candidate should be cached for later size decodes", 2, queryCalls.get())
        assertEquals(2, openFileCalls.get())
    }

    private fun registerProvider(
        context: Context,
        authority: String,
        onQuery: (Uri) -> Cursor? = { null },
        onOpenFile: (Uri) -> ParcelFileDescriptor? = { null }
    ) {
        val provider = object : ContentProvider() {
            override fun onCreate(): Boolean = true

            override fun query(
                uri: Uri,
                projection: Array<out String>?,
                selection: String?,
                selectionArgs: Array<out String>?,
                sortOrder: String?
            ): Cursor? = onQuery(uri)

            override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor? = onOpenFile(uri)

            override fun getType(uri: Uri): String = "image/jpeg"
            override fun insert(uri: Uri, values: ContentValues?): Uri? = null
            override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
            override fun update(
                uri: Uri,
                values: ContentValues?,
                selection: String?,
                selectionArgs: Array<out String>?
            ): Int = 0
        }
        provider.attachInfo(
            context,
            ProviderInfo().apply {
                this.authority = authority
                exported = true
            }
        )
        ShadowContentResolver.registerProviderInternal(authority, provider)
    }

    private fun createGridJpeg(name: String, orientation: Int): File {
        val cellSize = 8
        val gridWidth = 3
        val gridHeight = 2
        val colors = listOf(
            Color.rgb(255, 0, 0), Color.rgb(0, 255, 0), Color.rgb(0, 0, 255),
            Color.rgb(255, 255, 0), Color.rgb(255, 0, 255), Color.rgb(0, 255, 255)
        )
        val bitmap = Bitmap.createBitmap(
            gridWidth * cellSize,
            gridHeight * cellSize,
            Bitmap.Config.ARGB_8888
        )
        for (y in 0 until gridHeight) {
            for (x in 0 until gridWidth) {
                val color = colors[y * gridWidth + x]
                for (py in 0 until cellSize) {
                    for (px in 0 until cellSize) {
                        bitmap.setPixel(x * cellSize + px, y * cellSize + py, color)
                    }
                }
            }
        }
        val file = tempFolder.newFile(name)
        file.outputStream().use { out ->
            bitmap.compress(Bitmap.CompressFormat.JPEG, 100, out)
        }
        bitmap.recycle()
        ExifInterface(file.absolutePath).apply {
            setAttribute(ExifInterface.TAG_ORIENTATION, orientation.toString())
            saveAttributes()
        }
        return file
    }

    @Test
    fun decodeQueueThumbnailWithBoundsLimit_returnsTrueDimensionsWhenDownsampled() {
        val context = RuntimeEnvironment.getApplication()
        val file = createSolidJpeg("large_landscape.jpg", 640, 480, ExifInterface.ORIENTATION_NORMAL)
        ThumbnailMemoryCache.evictAll()

        val decoded = runBlocking {
            decodeQueueThumbnailWithBoundsLimit(
                context = context,
                source = Uri.fromFile(file).toString(),
                targetSizePx = 160
            )
        }

        assertNotNull(decoded)
        assertTrue(
            "Expected downsampled bitmap width < 640, got ${decoded!!.bitmap.width}",
            decoded.bitmap.width < 640
        )
        assertEquals(IntSize(640, 480), decoded.sourceSize)
    }

    @Test
    fun decodeQueueThumbnailWithBoundsLimit_appliesExifRotationToTrueSourceSize() {
        val context = RuntimeEnvironment.getApplication()
        val file = createSolidJpeg("large_rotated90.jpg", 640, 480, ExifInterface.ORIENTATION_ROTATE_90)
        ThumbnailMemoryCache.evictAll()

        val decoded = runBlocking {
            decodeQueueThumbnailWithBoundsLimit(
                context = context,
                source = Uri.fromFile(file).toString(),
                targetSizePx = 160
            )
        }

        assertNotNull(decoded)
        assertTrue(
            "Expected downsampled bitmap width < 480, got ${decoded!!.bitmap.width}",
            decoded.bitmap.width < 480
        )
        assertEquals(IntSize(480, 640), decoded.sourceSize)
    }

    @Test
    fun readImageDimensionsWithLimit_fallsBackToAvifSniffDimensions() {
        val context = RuntimeEnvironment.getApplication()
        val avifFile = tempFolder.newFile("upscaled_4k.avif").apply {
            writeBytes(avifStub(width = 3840, height = 2160))
        }
        ThumbnailMemoryCache.evictAll()

        val dimensions = runBlocking {
            readImageDimensionsWithLimit(
                context = context,
                source = Uri.fromFile(avifFile).toString()
            )
        }

        assertEquals(IntSize(3840, 2160), dimensions)
    }

    @Test
    fun readImageDimensionsWithLimit_seekableExifRotatedContentUri_usesSingleOpenFileDescriptor() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.dims.seekable.exif"
        val imageFile = createGridJpeg("dims_rotated90.jpg", ExifInterface.ORIENTATION_ROTATE_90)
        val openFileCalls = AtomicInteger(0)
        ThumbnailMemoryCache.evictAll()

        registerProvider(
            context = context,
            authority = authority,
            onOpenFile = { _ ->
                openFileCalls.incrementAndGet()
                ParcelFileDescriptor.open(imageFile, ParcelFileDescriptor.MODE_READ_ONLY)
            }
        )

        val uri = Uri.parse("content://$authority/dims_rotated90.jpg")
        val dimensions = runBlocking {
            readImageDimensionsWithLimit(context = context, source = uri.toString())
        }

        assertEquals(IntSize(16, 24), dimensions)
        assertEquals(
            "Seekable EXIF-rotated dimension read should open exactly one file descriptor",
            1,
            openFileCalls.get()
        )
    }

    @Test
    fun readImageDimensionsWithLimit_nonSeekablePipe_fallsBackToStreamsWithExifRotation() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.dims.pipe.exif"
        val imageBytes = createGridJpeg("dims_pipe_rotated90.jpg", ExifInterface.ORIENTATION_ROTATE_90).readBytes()
        val openFileCalls = AtomicInteger(0)
        ThumbnailMemoryCache.evictAll()

        registerProvider(
            context = context,
            authority = authority,
            onOpenFile = { _ ->
                val callIdx = openFileCalls.incrementAndGet()
                val fifo = File(tempFolder.root, "dims-pipe-$callIdx.fifo")
                val mkfifoExit = ProcessBuilder("mkfifo", fifo.absolutePath).start().waitFor()
                assertEquals("mkfifo should succeed", 0, mkfifoExit)
                thread(start = true, isDaemon = true) {
                    runCatching {
                        fifo.outputStream().use { out ->
                            out.write(imageBytes)
                        }
                    }
                }
                ParcelFileDescriptor.open(fifo, ParcelFileDescriptor.MODE_READ_ONLY)
            }
        )

        val uri = Uri.parse("content://$authority/dims_pipe_rotated90.jpg")
        val dimensions = runBlocking {
            readImageDimensionsWithLimit(context = context, source = uri.toString())
        }

        assertEquals(IntSize(16, 24), dimensions)
        assertTrue(
            "Non-seekable pipe dimension read should fall back to stream opens, got ${openFileCalls.get()}",
            openFileCalls.get() >= 3
        )
    }

    @Test
    fun readImageDimensionsWithLimit_nullOpenFileDescriptor_fallsBackToStreamsWithExifRotation() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.dims.nullfd.exif"
        val imageFile = createGridJpeg("dims_nullfd_rotated90.jpg", ExifInterface.ORIENTATION_ROTATE_90)
        val openCalls = AtomicInteger(0)
        ThumbnailMemoryCache.evictAll()

        registerProvider(
            context = context,
            authority = authority,
            onOpenFile = { _ ->
                if (openCalls.incrementAndGet() == 1) {
                    null
                } else {
                    ParcelFileDescriptor.open(imageFile, ParcelFileDescriptor.MODE_READ_ONLY)
                }
            }
        )

        val uri = Uri.parse("content://$authority/dims_nullfd_rotated90.jpg")
        val dimensions = runBlocking {
            readImageDimensionsWithLimit(context = context, source = uri.toString())
        }

        assertEquals(IntSize(16, 24), dimensions)
        assertEquals(
            "Expected 1 null openFileDescriptor attempt plus 2 fallback stream opens",
            3,
            openCalls.get()
        )
    }

    private fun createSolidJpeg(name: String, width: Int, height: Int, orientation: Int): File {
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888).apply {
            eraseColor(Color.rgb(42, 128, 200))
        }
        val file = tempFolder.newFile(name)
        file.outputStream().use { out ->
            bitmap.compress(Bitmap.CompressFormat.JPEG, 90, out)
        }
        bitmap.recycle()
        ExifInterface(file.absolutePath).apply {
            setAttribute(ExifInterface.TAG_ORIENTATION, orientation.toString())
            saveAttributes()
        }
        return file
    }

    private fun avifStub(width: Int, height: Int): ByteArray {
        val out = ArrayList<Byte>()
        fun u32(value: Int) {
            out += (value ushr 24).toByte()
            out += (value ushr 16).toByte()
            out += (value ushr 8).toByte()
            out += value.toByte()
        }
        fun fourcc(text: String) {
            text.forEach { out += it.code.toByte() }
        }
        u32(20); fourcc("ftyp"); fourcc("avif"); u32(0); fourcc("avif")
        u32(48); fourcc("meta"); u32(0)
        u32(36); fourcc("iprp")
        u32(28); fourcc("ipco")
        u32(20); fourcc("ispe"); u32(0); u32(width); u32(height)
        return out.toByteArray()
    }

    private fun assertColorClose(expected: Int, actual: Int) {
        assertTrue(
            "Red mismatch: expected=${Color.red(expected)} actual=${Color.red(actual)}",
            abs(Color.red(expected) - Color.red(actual)) <= 40
        )
        assertTrue(
            "Green mismatch: expected=${Color.green(expected)} actual=${Color.green(actual)}",
            abs(Color.green(expected) - Color.green(actual)) <= 40
        )
        assertTrue(
            "Blue mismatch: expected=${Color.blue(expected)} actual=${Color.blue(actual)}",
            abs(Color.blue(expected) - Color.blue(actual)) <= 40
        )
    }
}
