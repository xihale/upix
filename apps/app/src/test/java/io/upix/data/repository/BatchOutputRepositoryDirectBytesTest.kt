package io.upix.data.repository

import android.content.ContentProvider
import android.content.ContentUris
import android.content.ContentValues
import android.content.pm.ProviderInfo
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.provider.DocumentsContract
import android.provider.MediaStore
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileDescriptor
import java.io.FileNotFoundException
import java.io.FileOutputStream
import java.io.OutputStream
import java.io.SyncFailedException
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.annotation.Config
import org.robolectric.shadows.ShadowContentResolver

@RunWith(RobolectricTestRunner::class)
class BatchOutputRepositoryDirectBytesTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    @Config(sdk = [28])
    fun commitOutputBytes_filesystem_matchesCommitOutputAndWritesZeroCacheStagingFiles() {
        val app = RuntimeEnvironment.getApplication()
        val tempRoot = File(app.cacheDir, "outputs_temp").apply { deleteRecursively() }
        val repo = BatchOutputRepository(app)

        val directDir = tempFolder.newFolder("fs_direct")
        val legacyDir = tempFolder.newFolder("fs_legacy")
        val payload = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x42, 0x77)
        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/photo.png"), displayName = "photo.png")

        val directOutDir = BatchOutputDirectory(
            batchId = "batch_fs_direct",
            displayPath = directDir.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = directDir
        )
        val directResult = repo.commitOutputBytes(directOutDir, input, payload)
        assertTrue("commitOutputBytes failed: ${directResult.exceptionOrNull()}", directResult.isSuccess)
        val directFile = File(directResult.getOrThrow())
        assertTrue(directFile.exists())
        assertArrayEquals(payload, directFile.readBytes())
        assertFalse("commitOutputBytes must not create tempOutputRootDir", tempRoot.exists())

        val legacyOutDir = BatchOutputDirectory(
            batchId = "batch_fs_legacy",
            displayPath = legacyDir.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = legacyDir
        )
        val stagingFile = tempFolder.newFile("staging_photo.png").apply { writeBytes(payload) }
        val legacyResult = repo.commitOutput(legacyOutDir, input, stagingFile)
        assertTrue(legacyResult.isSuccess)
        assertArrayEquals(File(legacyResult.getOrThrow()).readBytes(), directFile.readBytes())
    }

    @Test
    @Config(sdk = [30])
    fun commitOutputBytes_mediaStore_matchesCommitOutputPreservesIsPendingAndSkipsStaging() {
        val app = RuntimeEnvironment.getApplication()
        val tempRoot = File(app.cacheDir, "outputs_temp").apply { deleteRecursively() }
        val backingDir = tempFolder.newFolder("mediastore_backing")
        val provider = FakeMediaStoreProvider(backingDir)
        registerProvider(MediaStore.AUTHORITY, provider)

        val repo = BatchOutputRepository(app)
        val outDir = BatchOutputDirectory(
            batchId = "batch_ms_direct",
            displayPath = "Pictures/Upix/",
            outputDirectoryUri = null,
            internalDirectory = null,
            mediaStoreRelativePath = "Pictures/Upix/"
        )
        val payload = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x11, 0x22, 0x33, 0x44)
        val input1 = ResolvedImageInput(uri = Uri.parse("content://media/external/images/media/1"), displayName = "a.png")
        val input2 = ResolvedImageInput(uri = Uri.parse("content://media/external/images/media/2"), displayName = "b.png")

        val directRes = repo.commitOutputBytes(outDir, input1, payload)
        assertTrue("MediaStore commitOutputBytes failed: ${directRes.exceptionOrNull()}", directRes.isSuccess)
        assertFalse("commitOutputBytes must not create tempOutputRootDir", tempRoot.exists())

        val directUri = Uri.parse(directRes.getOrThrow())
        val directRow = provider.rowFor(directUri)
        assertEquals(0, directRow.isPending)
        assertEquals("a.png", directRow.displayName)
        assertEquals("image/png", directRow.mimeType)
        assertArrayEquals(payload, directRow.file.readBytes())

        val staging = tempFolder.newFile("b_staging.png").apply { writeBytes(payload) }
        val legacyRes = repo.commitOutput(outDir, input2, staging)
        assertTrue(legacyRes.isSuccess)
        val legacyRow = provider.rowFor(Uri.parse(legacyRes.getOrThrow()))
        assertArrayEquals(legacyRow.file.readBytes(), directRow.file.readBytes())
    }

    @Test
    @Config(sdk = [30])
    fun commitOutputBytes_safContentUri_matchesCommitOutputAndSkipsStaging() {
        val app = RuntimeEnvironment.getApplication()
        val tempRoot = File(app.cacheDir, "outputs_temp").apply { deleteRecursively() }
        val backingDir = tempFolder.newFolder("saf_backing")
        val authority = "io.upix.test.saf.direct"
        val provider = FakeSafProvider(authority, backingDir)
        registerProvider(authority, provider)

        val treeUri = DocumentsContract.buildTreeDocumentUri(authority, "root")
        val parentDocUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, "root")
        val repo = BatchOutputRepository(app)
        val outDir = BatchOutputDirectory(
            batchId = "batch_saf_direct",
            displayPath = parentDocUri.toString(),
            outputDirectoryUri = parentDocUri.toString(),
            internalDirectory = null
        )

        val payload = byteArrayOf(0xFF.toByte(), 0xD8.toByte(), 0xFF.toByte(), 0xE0.toByte(), 0x55, 0x66)
        val inputDirect = ResolvedImageInput(uri = Uri.parse("content://src/1"), displayName = "saf_direct.jpg")
        val inputLegacy = ResolvedImageInput(uri = Uri.parse("content://src/2"), displayName = "saf_legacy.jpg")

        val directRes = repo.commitOutputBytes(outDir, inputDirect, payload)
        assertTrue("SAF commitOutputBytes failed: ${directRes.exceptionOrNull()}", directRes.isSuccess)
        assertFalse("commitOutputBytes must not create tempOutputRootDir", tempRoot.exists())
        val directBytes = provider.bytesFor(Uri.parse(directRes.getOrThrow()))
        assertArrayEquals(payload, directBytes)

        val staging = tempFolder.newFile("saf_legacy.jpg").apply { writeBytes(payload) }
        val legacyRes = repo.commitOutput(outDir, inputLegacy, staging)
        assertTrue(legacyRes.isSuccess)
        val legacyBytes = provider.bytesFor(Uri.parse(legacyRes.getOrThrow()))
        assertArrayEquals(legacyBytes, directBytes)
    }

    @Test
    @Config(sdk = [30])
    fun commitOutputBytes_overwriteOriginal_preservesBackupMediaStoreAndPhotoPickerFallback() {
        val app = RuntimeEnvironment.getApplication()
        val tempRoot = File(app.cacheDir, "outputs_temp").apply { deleteRecursively() }
        val backingDir = tempFolder.newFolder("overwrite_ms_backing")
        val provider = FakeMediaStoreProvider(backingDir)
        registerProvider(MediaStore.AUTHORITY, provider)

        val repo = BatchOutputRepository(app)

        // 1) File overwrite with backup
        val originalBytes = byteArrayOf(1, 2, 3, 4)
        val upscaledBytes = byteArrayOf(9, 8, 7, 6, 5, 4)
        val originalFile = tempFolder.newFile("orig.png").apply { writeBytes(originalBytes) }
        val fileInput = ResolvedImageInput(uri = Uri.fromFile(originalFile), displayName = "orig.png")
        val overwriteFileDir = BatchOutputDirectory(
            batchId = "batch_ow_file",
            displayPath = originalFile.parentFile!!.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = originalFile.parentFile,
            overwriteOriginal = true,
            backupOriginal = true
        )
        val fileRes = repo.commitOutputBytes(overwriteFileDir, fileInput, upscaledBytes)
        assertTrue("File overwrite commitOutputBytes failed: ${fileRes.exceptionOrNull()}", fileRes.isSuccess)
        assertArrayEquals(upscaledBytes, originalFile.readBytes())
        assertTrue("Original backup must be created before overwrite", repo.hasBackup(fileInput))
        assertFalse(tempRoot.exists())

        // 2) MediaStore URI overwrite
        val msUri = provider.seedRow("ms_orig.png", "image/png", "Pictures/Upix/", originalBytes)
        val msInput = ResolvedImageInput(uri = msUri, displayName = "ms_orig.png")
        val overwriteMsDir = BatchOutputDirectory(
            batchId = "batch_ow_ms",
            displayPath = "Pictures/Upix/",
            outputDirectoryUri = null,
            internalDirectory = null,
            overwriteOriginal = true,
            backupOriginal = false,
            mediaStoreRelativePath = "Pictures/Upix/"
        )
        val msRes = repo.commitOutputBytes(overwriteMsDir, msInput, upscaledBytes)
        assertTrue("MediaStore overwrite commitOutputBytes failed: ${msRes.exceptionOrNull()}", msRes.isSuccess)
        assertEquals(msUri.toString(), msRes.getOrThrow())
        assertEquals(0, provider.rowFor(msUri).isPending)
        assertArrayEquals(upscaledBytes, provider.rowFor(msUri).file.readBytes())

        // 3) Read-only Photo Picker URI falls back to commitAsNewOutput
        val pickerUri = Uri.parse("content://com.android.providers.media.photopicker/media/999")
        val pickerInput = ResolvedImageInput(uri = pickerUri, displayName = "picked.png")
        val pickerRes = repo.commitOutputBytes(overwriteMsDir, pickerInput, upscaledBytes)
        assertTrue("Photo Picker fallback failed: ${pickerRes.exceptionOrNull()}", pickerRes.isSuccess)
        val fallbackUri = Uri.parse(pickerRes.getOrThrow())
        assertArrayEquals(upscaledBytes, provider.rowFor(fallbackUri).file.readBytes())
        assertFalse(tempRoot.exists())
    }

    @Test
    fun commitOutputBytes_rejectsEmptyByteArray() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)
        val dir = tempFolder.newFolder("empty_test")
        val outDir = BatchOutputDirectory(
            batchId = "batch_empty",
            displayPath = dir.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = dir
        )
        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/empty.png"), displayName = "empty.png")

        val res = repo.commitOutputBytes(outDir, input, ByteArray(0))
        assertTrue(res.isFailure)
        assertTrue(res.exceptionOrNull() is IllegalArgumentException)
    }

    @Test
    @Config(sdk = [30])
    fun commitOutputBytes_filesystemMediaStoreAndSaf_flushStreamsWithoutCallingFdSync() {
        val app = RuntimeEnvironment.getApplication()
        val payload = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x33, 0x44)

        // Confirm that calling fd.sync() on TrackingNoSyncFileOutputStream throws SyncFailedException,
        // so any accidental fd.sync() call in copyAndFlush will fail the commit.
        val probeStream = TrackingNoSyncFileOutputStream(ByteArrayOutputStream(), AtomicInteger(0))
        var syncFailed = false
        try {
            probeStream.fd.sync()
        } catch (_: SyncFailedException) {
            syncFailed = true
        } finally {
            probeStream.close()
        }
        assertTrue("Expected fd.sync() on TrackingNoSyncFileOutputStream to throw SyncFailedException", syncFailed)

        // 1) Filesystem commit writes complete bytes and flushes stream without calling fd.sync()
        val fsFlushCount = AtomicInteger(0)
        val fsDir = tempFolder.newFolder("fs_flush_check")
        val fsRepo = BatchOutputRepository(
            context = app,
            openFileOutputStream = { file ->
                TrackingNoSyncFileOutputStream(FileOutputStream(file), fsFlushCount)
            }
        )
        val fsOutDir = BatchOutputDirectory(
            batchId = "batch_fs_flush",
            displayPath = fsDir.absolutePath,
            outputDirectoryUri = null,
            internalDirectory = fsDir
        )
        val fsInput = ResolvedImageInput(uri = Uri.parse("file:///tmp/fs_flush.png"), displayName = "fs_flush.png")
        val fsRes = fsRepo.commitOutputBytes(fsOutDir, fsInput, payload)
        assertTrue("Filesystem commit should succeed without fd.sync(): ${fsRes.exceptionOrNull()}", fsRes.isSuccess)
        assertEquals(1, fsFlushCount.get())
        assertArrayEquals(payload, File(fsRes.getOrThrow()).readBytes())

        // 2) MediaStore commit writes complete bytes, publishes IS_PENDING = 0, and flushes without calling fd.sync()
        val msFlushCount = AtomicInteger(0)
        val msProvider = FakeMediaStoreProvider(tempFolder.newFolder("ms_flush_backing"))
        registerProvider(MediaStore.AUTHORITY, msProvider)
        val msRepo = BatchOutputRepository(
            context = app,
            openContentOutputStream = { resolver, uri, mode ->
                resolver.openOutputStream(uri, mode)?.let { delegate ->
                    TrackingNoSyncFileOutputStream(delegate, msFlushCount)
                }
            }
        )
        val msOutDir = BatchOutputDirectory(
            batchId = "batch_ms_flush",
            displayPath = "Pictures/Upix/",
            outputDirectoryUri = null,
            internalDirectory = null,
            mediaStoreRelativePath = "Pictures/Upix/"
        )
        val msInput = ResolvedImageInput(uri = Uri.parse("content://media/external/images/media/10"), displayName = "ms_flush.png")
        val msRes = msRepo.commitOutputBytes(msOutDir, msInput, payload)
        assertTrue("MediaStore commit should succeed without fd.sync(): ${msRes.exceptionOrNull()}", msRes.isSuccess)
        val msUri = Uri.parse(msRes.getOrThrow())
        val msRow = msProvider.rowFor(msUri)
        assertEquals(0, msRow.isPending)
        assertEquals(1, msFlushCount.get())
        assertArrayEquals(payload, msRow.file.readBytes())

        // 3) SAF commit writes complete bytes and flushes without calling fd.sync()
        val safFlushCount = AtomicInteger(0)
        val safAuthority = "io.upix.test.saf.flush"
        val safProvider = FakeSafProvider(safAuthority, tempFolder.newFolder("saf_flush_backing"))
        registerProvider(safAuthority, safProvider)
        val safRepo = BatchOutputRepository(
            context = app,
            openContentOutputStream = { resolver, uri, mode ->
                resolver.openOutputStream(uri, mode)?.let { delegate ->
                    TrackingNoSyncFileOutputStream(delegate, safFlushCount)
                }
            }
        )
        val treeUri = DocumentsContract.buildTreeDocumentUri(safAuthority, "root")
        val parentDocUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, "root")
        val safOutDir = BatchOutputDirectory(
            batchId = "batch_saf_flush",
            displayPath = parentDocUri.toString(),
            outputDirectoryUri = parentDocUri.toString(),
            internalDirectory = null
        )
        val safInput = ResolvedImageInput(uri = Uri.parse("content://src/saf_flush"), displayName = "saf_flush.jpg")
        val safRes = safRepo.commitOutputBytes(safOutDir, safInput, payload)
        assertTrue("SAF commit should succeed without fd.sync(): ${safRes.exceptionOrNull()}", safRes.isSuccess)
        assertEquals(1, safFlushCount.get())
        assertArrayEquals(payload, safProvider.bytesFor(Uri.parse(safRes.getOrThrow())))
    }

    private class TrackingNoSyncFileOutputStream(
        private val delegate: OutputStream,
        private val flushCount: AtomicInteger
    ) : FileOutputStream(FileDescriptor()) {
        override fun write(b: Int) {
            delegate.write(b)
        }

        override fun write(b: ByteArray) {
            delegate.write(b)
        }

        override fun write(b: ByteArray, off: Int, len: Int) {
            delegate.write(b, off, len)
        }

        override fun flush() {
            flushCount.incrementAndGet()
            delegate.flush()
        }

        override fun close() {
            delegate.close()
        }
    }

    private fun registerProvider(authority: String, provider: ContentProvider) {
        val info = ProviderInfo().apply { this.authority = authority }
        provider.attachInfo(RuntimeEnvironment.getApplication(), info)
        ShadowContentResolver.registerProviderInternal(authority, provider)
    }

    private class FakeMediaStoreProvider(private val backingDir: File) : ContentProvider() {
        data class Row(
            val id: Long,
            val displayName: String,
            val mimeType: String,
            val relativePath: String,
            var isPending: Int,
            val file: File
        )

        private val idSeq = AtomicLong(10L)
        private val rows = LinkedHashMap<Long, Row>()

        fun seedRow(displayName: String, mimeType: String, relativePath: String, initialBytes: ByteArray): Uri {
            val id = idSeq.incrementAndGet()
            val file = File(backingDir, "ms_$id-$displayName").apply { writeBytes(initialBytes) }
            rows[id] = Row(id, displayName, mimeType, relativePath, 0, file)
            return ContentUris.withAppendedId(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, id)
        }

        fun rowFor(uri: Uri): Row = requireNotNull(rows[ContentUris.parseId(uri)]) { "No row for $uri" }

        override fun onCreate(): Boolean = true

        override fun insert(uri: Uri, values: ContentValues?): Uri {
            val id = idSeq.incrementAndGet()
            val name = values?.getAsString(MediaStore.Images.Media.DISPLAY_NAME) ?: "item_$id.png"
            val mime = values?.getAsString(MediaStore.Images.Media.MIME_TYPE) ?: "image/png"
            val rel = values?.getAsString(MediaStore.Images.Media.RELATIVE_PATH) ?: ""
            val pending = values?.getAsInteger(MediaStore.Images.Media.IS_PENDING) ?: 0
            val file = File(backingDir, "ms_$id-$name").apply { createNewFile() }
            rows[id] = Row(id, name, mime, rel, pending, file)
            return ContentUris.withAppendedId(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, id)
        }

        override fun update(uri: Uri, values: ContentValues?, selection: String?, selectionArgs: Array<out String>?): Int {
            val id = ContentUris.parseId(uri)
            val row = rows[id] ?: return 0
            if (values?.containsKey(MediaStore.Images.Media.IS_PENDING) == true) {
                row.isPending = values.getAsInteger(MediaStore.Images.Media.IS_PENDING)
            }
            return 1
        }

        override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int {
            val id = ContentUris.parseId(uri)
            val removed = rows.remove(id) ?: return 0
            removed.file.delete()
            return 1
        }

        override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
            val row = rows[ContentUris.parseId(uri)] ?: throw FileNotFoundException("Not found: $uri")
            val pfdMode = when {
                mode.contains("w") -> ParcelFileDescriptor.MODE_WRITE_ONLY or
                    ParcelFileDescriptor.MODE_CREATE or
                    ParcelFileDescriptor.MODE_TRUNCATE
                else -> ParcelFileDescriptor.MODE_READ_ONLY
            }
            return ParcelFileDescriptor.open(row.file, pfdMode)
        }

        override fun query(
            uri: Uri,
            projection: Array<out String>?,
            selection: String?,
            selectionArgs: Array<out String>?,
            sortOrder: String?
        ): Cursor = MatrixCursor(projection ?: arrayOf(MediaStore.Images.Media._ID))

        override fun getType(uri: Uri): String = "image/png"
    }

    private class FakeSafProvider(
        private val authority: String,
        private val backingDir: File
    ) : ContentProvider() {
        private val docs = LinkedHashMap<String, Pair<String, File>>()
        private val seq = AtomicLong(1L)

        fun bytesFor(uri: Uri): ByteArray {
            val docId = DocumentsContract.getDocumentId(uri)
            return requireNotNull(docs[docId]).second.readBytes()
        }

        override fun onCreate(): Boolean = true

        override fun query(
            uri: Uri,
            projection: Array<out String>?,
            selection: String?,
            selectionArgs: Array<out String>?,
            sortOrder: String?
        ): Cursor {
            val cols = projection ?: arrayOf(
                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_MIME_TYPE
            )
            val cursor = MatrixCursor(cols)
            docs.forEach { (docId, pair) ->
                val row = cols.map { col ->
                    when (col) {
                        DocumentsContract.Document.COLUMN_DOCUMENT_ID -> docId
                        DocumentsContract.Document.COLUMN_DISPLAY_NAME -> pair.first
                        DocumentsContract.Document.COLUMN_MIME_TYPE -> "image/jpeg"
                        else -> null
                    }
                }.toTypedArray()
                cursor.addRow(row)
            }
            return cursor
        }

        override fun call(method: String, arg: String?, extras: android.os.Bundle?): android.os.Bundle? {
            if (method == "android:createDocument") {
                val displayName = extras?.getString(DocumentsContract.Document.COLUMN_DISPLAY_NAME) ?: "doc"
                @Suppress("DEPRECATION")
                val parentUri = extras?.getParcelable<Uri>("uri")
                    ?: DocumentsContract.buildTreeDocumentUri(authority, "root")
                val docId = "doc_${seq.incrementAndGet()}"
                val file = File(backingDir, "$docId-$displayName").apply { createNewFile() }
                docs[docId] = displayName to file
                val createdUri = DocumentsContract.buildDocumentUriUsingTree(parentUri, docId)
                return android.os.Bundle().apply { putParcelable("uri", createdUri) }
            }
            return super.call(method, arg, extras)
        }

        override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
            val docId = DocumentsContract.getDocumentId(uri)
            val entry = docs[docId] ?: throw FileNotFoundException("No doc $docId")
            val pfdMode = if (mode.contains("w")) {
                ParcelFileDescriptor.MODE_WRITE_ONLY or
                    ParcelFileDescriptor.MODE_CREATE or
                    ParcelFileDescriptor.MODE_TRUNCATE
            } else {
                ParcelFileDescriptor.MODE_READ_ONLY
            }
            return ParcelFileDescriptor.open(entry.second, pfdMode)
        }

        override fun getType(uri: Uri): String = "image/jpeg"
        override fun insert(uri: Uri, values: ContentValues?): Uri? = null
        override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
        override fun update(uri: Uri, values: ContentValues?, selection: String?, selectionArgs: Array<out String>?): Int = 0
    }
}
