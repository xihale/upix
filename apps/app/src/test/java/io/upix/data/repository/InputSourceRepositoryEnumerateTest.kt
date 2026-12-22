package io.upix.data.repository

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import java.io.ByteArrayInputStream
import java.io.File
import java.util.concurrent.atomic.AtomicInteger
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows.shadowOf
import org.robolectric.shadows.ShadowContentResolver

@RunWith(RobolectricTestRunner::class)
class InputSourceRepositoryEnumerateTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun enumerateImageInputsOnLocalDirectoryMatchesExtensionsWithoutDecodeProbing() {
        val rootDir = tempFolder.newFolder("batch")
        val subDir = File(rootDir, "nested").apply { mkdirs() }

        File(rootDir, "b.png").writeText("dummy-png")
        File(rootDir, "a.jpg").writeText("dummy-jpg")
        File(rootDir, "readme.txt").writeText("ignored")
        File(subDir, "c.webp").writeText("dummy-webp")
        File(subDir, "d.avif").writeText("dummy-avif")

        val repository = InputSourceRepository(
            context = RuntimeEnvironment.getApplication(),
            logRepository = LogRepository()
        )

        val flat = repository.enumerateImageInputs(source = rootDir.absolutePath, nested = false)
        assertEquals(listOf("a.jpg", "b.png"), flat.map { it.displayName })

        val nested = repository.enumerateImageInputs(source = rootDir.absolutePath, nested = true)
        assertEquals(listOf("a.jpg", "b.png", "c.webp", "d.avif"), nested.map { it.displayName })
    }

    @Test
    fun enumerateImageInputsOnSafTreeTriggersZeroStreamReadsUnlikeResolveImageInputs() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.saf.enumerate"
        val streamReads = AtomicInteger(0)

        val provider = object : ContentProvider() {
            override fun onCreate(): Boolean = true

            override fun query(
                uri: Uri,
                projection: Array<out String>?,
                selection: String?,
                selectionArgs: Array<out String>?,
                sortOrder: String?
            ): Cursor {
                val cursor = MatrixCursor(
                    arrayOf(
                        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                        DocumentsContract.Document.COLUMN_MIME_TYPE,
                        DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                        OpenableColumns.DISPLAY_NAME
                    )
                )
                if (uri.toString().contains("/children")) {
                    cursor.addRow(arrayOf("doc1", "image/jpeg", "photo1.jpg", "photo1.jpg"))
                    cursor.addRow(arrayOf("doc2", "image/png", "photo2.png", "photo2.png"))
                    cursor.addRow(arrayOf("doc3", "text/plain", "notes.txt", "notes.txt"))
                }
                return cursor
            }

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
        provider.attachInfo(context, null)
        ShadowContentResolver.registerProviderInternal(authority, provider)

        val treeUri = DocumentsContract.buildTreeDocumentUri(authority, "root")
        val doc1Uri = DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc1")
        val doc2Uri = DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc2")

        fun countingStream() = object : ByteArrayInputStream(ByteArray(32) { 0x11 }) {
            override fun read(): Int {
                streamReads.incrementAndGet()
                return super.read()
            }

            override fun read(b: ByteArray, off: Int, len: Int): Int {
                streamReads.incrementAndGet()
                return super.read(b, off, len)
            }
        }
        shadowOf(context.contentResolver).registerInputStream(doc1Uri, countingStream())
        shadowOf(context.contentResolver).registerInputStream(doc2Uri, countingStream())

        val repository = InputSourceRepository(
            context = context,
            logRepository = LogRepository()
        )

        val enumerated = repository.enumerateImageInputs(source = treeUri.toString(), nested = true)
        assertEquals(listOf("photo1.jpg", "photo2.png"), enumerated.map { it.displayName })
        assertEquals(
            "enumerateImageInputs must not open/read streams or call BitmapFactory.decodeStream",
            0,
            streamReads.get()
        )

        // Contrast with resolveImageInputs: opens and decodes bounds from each image stream.
        repository.resolveImageInputs(source = treeUri.toString(), nested = true)
        assertTrue(
            "resolveImageInputs should read streams for isDecodableImage",
            streamReads.get() > 0
        )
    }

    @Test
    fun enumerateImageInputsHandlesSingleFileAndMultiSourceSpec() {
        val img1 = tempFolder.newFile("one.png").apply { writeText("dummy") }
        val img2 = tempFolder.newFile("two.jpg").apply { writeText("dummy") }
        val ignored = tempFolder.newFile("notes.md").apply { writeText("dummy") }

        val repository = InputSourceRepository(
            context = RuntimeEnvironment.getApplication(),
            logRepository = LogRepository()
        )

        val single = repository.enumerateImageInputs(source = img1.absolutePath, nested = false)
        assertEquals(listOf("one.png"), single.map { it.displayName })

        val nonImage = repository.enumerateImageInputs(source = ignored.absolutePath, nested = false)
        assertTrue(nonImage.isEmpty())

        val multiSpec = requireNotNull(
            InputSourceSpec.encode(listOf(img1.absolutePath, img2.absolutePath, ignored.absolutePath))
        )
        val multi = repository.enumerateImageInputs(source = multiSpec, nested = false)
        assertEquals(listOf("one.png", "two.jpg"), multi.map { it.displayName })
    }
}
