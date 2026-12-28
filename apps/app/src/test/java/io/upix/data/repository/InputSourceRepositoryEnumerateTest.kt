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
import java.util.concurrent.atomic.AtomicLong
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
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
        assertTrue(nested.all { (it.sizeBytes ?: 0L) > 0L })
    }

    @Test
    fun safTreeWalkIsSharedAcrossCountEnumerateAndResolveWithZeroStreamReadsAndMetadata() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.saf.enumerate.shared"
        val queryCount = AtomicInteger(0)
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
                queryCount.incrementAndGet()
                val cursor = MatrixCursor(
                    arrayOf(
                        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                        DocumentsContract.Document.COLUMN_MIME_TYPE,
                        DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                        DocumentsContract.Document.COLUMN_SIZE
                    )
                )
                if (uri.toString().contains("/children")) {
                    cursor.addRow(arrayOf<Any>("doc1", "image/jpeg", "photo1.jpg", 12_345L))
                    cursor.addRow(arrayOf<Any>("doc2", "image/png", "photo2.png", 67_890L))
                    cursor.addRow(arrayOf<Any>("doc3", "text/plain", "notes.txt", 100L))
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

        val count = repository.countFolderImages(source = treeUri.toString(), nested = true)
        assertEquals(2, count)

        val enumerated = repository.enumerateImageInputs(source = treeUri.toString(), nested = true)
        assertEquals(listOf("photo1.jpg", "photo2.png"), enumerated.map { it.displayName })
        assertEquals(listOf("image/jpeg", "image/png"), enumerated.map { it.mimeType })
        assertEquals(listOf(12_345L, 67_890L), enumerated.map { it.sizeBytes })

        val resolved = repository.resolveImageInputs(source = treeUri.toString(), nested = true)
        assertEquals(enumerated, resolved)

        assertEquals(
            "SAF tree should be walked exactly once across count, enumerate, and resolve",
            1,
            queryCount.get()
        )
        assertEquals(
            "Folder planning must not open/read streams for BitmapFactory.decodeStream",
            0,
            streamReads.get()
        )
    }

    @Test
    fun safTreeCacheInvalidatesOnRepickScopeCloseTtlAndLruEviction() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.saf.cache.lifecycle"
        val queryCount = AtomicInteger(0)
        val nowMs = AtomicLong(1_000L)

        val provider = object : ContentProvider() {
            override fun onCreate(): Boolean = true

            override fun query(
                uri: Uri,
                projection: Array<out String>?,
                selection: String?,
                selectionArgs: Array<out String>?,
                sortOrder: String?
            ): Cursor {
                queryCount.incrementAndGet()
                val cursor = MatrixCursor(
                    arrayOf(
                        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                        DocumentsContract.Document.COLUMN_MIME_TYPE,
                        DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                        DocumentsContract.Document.COLUMN_SIZE
                    )
                )
                if (uri.toString().contains("/children")) {
                    cursor.addRow(arrayOf<Any>("doc1", "image/jpeg", "photo1.jpg", 2048L))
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

        val treeA = DocumentsContract.buildTreeDocumentUri(authority, "folderA").toString()
        val treeB = DocumentsContract.buildTreeDocumentUri(authority, "folderB").toString()
        val treeC = DocumentsContract.buildTreeDocumentUri(authority, "folderC").toString()

        val repository = InputSourceRepository(
            context = context,
            logRepository = LogRepository(),
            clockMs = { nowMs.get() },
            maxCachedTrees = 2,
            cacheTtlMs = 5_000L
        )

        // 1. Initial load + cache hit
        assertEquals(1, repository.enumerateImageInputs(treeA, nested = true).size)
        assertEquals(1, repository.resolveImageInputs(treeA, nested = true).size)
        assertEquals(1, queryCount.get())
        assertNotNull(repository.peekCachedEnumeration(treeA, nested = true))
        assertNull(repository.peekCachedEnumeration(treeA, nested = false))

        // 2. Re-pick invalidation forces reload
        repository.invalidateEnumerationCache(treeA)
        assertNull(repository.peekCachedEnumeration(treeA, nested = true))
        assertEquals(1, repository.enumerateImageInputs(treeA, nested = true).size)
        assertEquals(2, queryCount.get())

        // 3. Scope entry preserves cached entry, scope close invalidates
        val scope = repository.beginEnumerationCacheScope()
        assertEquals(1, repository.resolveImageInputs(treeA, nested = true).size)
        assertEquals(2, queryCount.get())
        scope.close()
        assertNull(repository.peekCachedEnumeration(treeA, nested = true))
        assertEquals(1, repository.enumerateImageInputs(treeA, nested = true).size)
        assertEquals(3, queryCount.get())

        // 4. TTL expiration forces reload
        nowMs.addAndGet(5_001L)
        assertNull(repository.peekCachedEnumeration(treeA, nested = true))
        assertEquals(1, repository.enumerateImageInputs(treeA, nested = true).size)
        assertEquals(4, queryCount.get())

        // 5. Bounded LRU eviction (maxCachedTrees = 2)
        assertEquals(1, repository.enumerateImageInputs(treeB, nested = true).size)
        assertEquals(5, queryCount.get())
        assertEquals(1, repository.enumerateImageInputs(treeC, nested = true).size)
        assertEquals(6, queryCount.get())
        assertNull("Oldest treeA should have been evicted", repository.peekCachedEnumeration(treeA, nested = true))
        assertNotNull(repository.peekCachedEnumeration(treeB, nested = true))
        assertNotNull(repository.peekCachedEnumeration(treeC, nested = true))
    }

    @Test
    fun validatedSingleAndMultiImageUrisBypassRedundantDecodeStreamDuringResolve() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.single.validated"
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
                val cursor = MatrixCursor(arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE))
                cursor.addRow(arrayOf<Any>("picked.jpg", 4_096L))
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

        val uri1 = Uri.parse("content://$authority/picked1.jpg")
        val uri2 = Uri.parse("content://$authority/picked2.jpg")
        fun countingStream() = object : ByteArrayInputStream(ByteArray(32) { 0x22 }) {
            override fun read(): Int {
                streamReads.incrementAndGet()
                return super.read()
            }

            override fun read(b: ByteArray, off: Int, len: Int): Int {
                streamReads.incrementAndGet()
                return super.read(b, off, len)
            }
        }
        shadowOf(context.contentResolver).registerInputStream(uri1, countingStream())
        shadowOf(context.contentResolver).registerInputStream(uri2, countingStream())

        val repository = InputSourceRepository(
            context = context,
            logRepository = LogRepository()
        )

        repository.markSourceValidated(uri1.toString())
        repository.markSourceValidated(uri2.toString())
        val multiSpec = requireNotNull(InputSourceSpec.encode(listOf(uri1.toString(), uri2.toString())))

        val resolved = repository.resolveImageInputs(source = multiSpec, nested = true)
        assertEquals(2, resolved.size)
        assertEquals("image/jpeg", resolved[0].mimeType)
        assertEquals(4_096L, resolved[0].sizeBytes)
        assertEquals(
            "Validated URIs must not be reopened for BitmapFactory.decodeStream during resolve",
            0,
            streamReads.get()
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
