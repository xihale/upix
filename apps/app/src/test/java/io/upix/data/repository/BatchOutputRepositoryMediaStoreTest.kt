package io.upix.data.repository

import android.content.ContentProvider
import android.content.ContentUris
import android.content.ContentValues
import android.content.pm.ProviderInfo
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.os.Environment
import android.os.ParcelFileDescriptor
import android.provider.MediaStore
import java.io.File
import java.io.FileNotFoundException
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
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
class BatchOutputRepositoryMediaStoreTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    @Config(sdk = [30])
    fun prepareOutputDirectory_api29Plus_defaultSetsMediaStoreRelativePathAndSkipsPublicFile() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)

        val singleOut = repo.prepareOutputDirectory(
            source = "content://media/external/images/media/1",
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertEquals("Pictures/Upix/", singleOut.mediaStoreRelativePath)
        assertEquals("Pictures/Upix/", singleOut.displayPath)
        assertNull(singleOut.internalDirectory)
        assertNull(singleOut.outputDirectoryUri)

        val folderDir = tempFolder.newFolder("vacation")
        val folderOut = repo.prepareOutputDirectory(
            source = folderDir.absolutePath,
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertEquals("Pictures/Upix/vacation/", folderOut.mediaStoreRelativePath)
        assertEquals("Pictures/Upix/vacation/", folderOut.displayPath)
        assertNull(folderOut.internalDirectory)
        assertNull(folderOut.outputDirectoryUri)
    }

    @Test
    @Config(sdk = [30])
    fun prepareOutputDirectory_api29Plus_mapsNewAndLegacyCheckpointsToMediaStoreRelativePath() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)
        val folderDir = tempFolder.newFolder("trip")

        val resumedNewRoot = repo.prepareOutputDirectory(
            source = "content://media/external/images/media/1",
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = "Pictures/Upix/",
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertEquals("Pictures/Upix/", resumedNewRoot.mediaStoreRelativePath)
        assertEquals("Pictures/Upix/", resumedNewRoot.displayPath)
        assertNull(resumedNewRoot.internalDirectory)

        val resumedNewFolder = repo.prepareOutputDirectory(
            source = folderDir.absolutePath,
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = "Pictures/Upix/trip/",
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertEquals("Pictures/Upix/trip/", resumedNewFolder.mediaStoreRelativePath)
        assertEquals("Pictures/Upix/trip/", resumedNewFolder.displayPath)
        assertNull(resumedNewFolder.internalDirectory)

        val resumedLegacyRoot = repo.prepareOutputDirectory(
            source = "content://media/external/images/media/1",
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = "/storage/emulated/0/Pictures/Upix",
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertEquals("Pictures/Upix/", resumedLegacyRoot.mediaStoreRelativePath)
        assertEquals("Pictures/Upix/", resumedLegacyRoot.displayPath)
        assertNull(resumedLegacyRoot.internalDirectory)

        val resumedLegacyFolder = repo.prepareOutputDirectory(
            source = folderDir.absolutePath,
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = "/storage/emulated/0/Pictures/Upix/trip",
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertEquals("Pictures/Upix/trip/", resumedLegacyFolder.mediaStoreRelativePath)
        assertEquals("Pictures/Upix/trip/", resumedLegacyFolder.displayPath)
        assertNull(resumedLegacyFolder.internalDirectory)

        // Non-public app-private resume path should remain on internalDirectory.
        val privateDir = tempFolder.newFolder("private_resume")
        val resumedPrivate = repo.prepareOutputDirectory(
            source = "content://media/external/images/media/1",
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = privateDir.absolutePath,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertNull(resumedPrivate.mediaStoreRelativePath)
        assertEquals(privateDir.absolutePath, resumedPrivate.internalDirectory?.absolutePath)
    }

    @Test
    @Config(sdk = [30])
    fun commitAndReadiness_api29Plus_writesAndQueriesMediaStoreByRelativePathAndDisplayName() {
        val app = RuntimeEnvironment.getApplication()
        val mediaProvider = registerFakeMediaStoreProvider(app)
        val repo = BatchOutputRepository(app)

        val folderDir = tempFolder.newFolder("album")
        val outDir = repo.prepareOutputDirectory(
            source = folderDir.absolutePath,
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )

        val input1 = ResolvedImageInput(uri = Uri.parse("file:///tmp/one.png"), displayName = "one.png")
        val input2 = ResolvedImageInput(uri = Uri.parse("file:///tmp/two.jpg"), displayName = "two.jpg")
        val input3 = ResolvedImageInput(uri = Uri.parse("file:///tmp/three.png"), displayName = "three.png")

        // Pending row should not be treated as ready.
        mediaProvider.addRow(
            displayName = "three.png",
            relativePath = "Pictures/Upix/album/",
            mimeType = "image/png",
            bytes = byteArrayOf(9),
            isPending = 1
        )
        assertFalse(repo.isOutputReady(outDir, input1))
        assertFalse(repo.isOutputReady(outDir, input3))

        val temp1 = File(tempFolder.root, "out1.png").apply { writeBytes(byteArrayOf(1, 2, 3)) }
        val commit1 = repo.commitOutput(outDir, input1, temp1)
        assertTrue("commit1 failed: ${commit1.exceptionOrNull()}", commit1.isSuccess)
        val uri1 = commit1.getOrThrow()
        assertTrue(uri1.startsWith("content://media/external/images/media/"))

        val row1 = mediaProvider.findByUri(Uri.parse(uri1))
        assertNotNull(row1)
        assertEquals("Pictures/Upix/album/", row1?.relativePath)
        assertEquals("one.png", row1?.displayName)
        assertEquals("image/png", row1?.mimeType)
        assertEquals(0, row1?.isPending)
        assertArrayEquals(byteArrayOf(1, 2, 3), row1?.backingFile?.readBytes())

        val temp2 = File(tempFolder.root, "out2.jpg").apply { writeBytes(byteArrayOf(4, 5, 6, 7)) }
        val commit2 = repo.commitOutput(outDir, input2, temp2)
        assertTrue("commit2 failed: ${commit2.exceptionOrNull()}", commit2.isSuccess)
        val uri2 = commit2.getOrThrow()

        assertTrue(repo.isOutputReady(outDir, input1))
        assertTrue(repo.isOutputReady(outDir, input2))
        assertFalse(repo.isOutputReady(outDir, input3))

        val firstPair = repo.firstReadyOutputPair(outDir, listOf(input3, input1, input2))
        assertEquals(ReadyOutputPair(inputUri = input1.uri.toString(), outputUri = uri1), firstPair)

        val pairs = repo.readyOutputPairs(outDir, listOf(input1, input3, input2))
        assertEquals(
            listOf(
                ReadyOutputPair(inputUri = input1.uri.toString(), outputUri = uri1),
                ReadyOutputPair(inputUri = input2.uri.toString(), outputUri = uri2)
            ),
            pairs
        )
        assertEquals(listOf(uri1, uri2), repo.readyOutputUris(outDir, listOf(input1, input3, input2)))
    }

    @Test
    @Config(sdk = [30])
    fun overwriteOriginal_api29Plus_simpleContentUriBacksUpUnderFallbackRoot() {
        val app = RuntimeEnvironment.getApplication()
        val mediaProvider = registerFakeMediaStoreProvider(app)
        val repo = BatchOutputRepository(app)

        val originalBytes = "original_content".toByteArray()
        val upscaledBytes = "upscaled_content".toByteArray()
        val row = mediaProvider.addRow(
            displayName = "sample.png",
            relativePath = "Pictures/Camera/",
            mimeType = "image/png",
            bytes = originalBytes,
            isPending = 0
        )
        val input = ResolvedImageInput(uri = row.uri, displayName = "sample.png")
        val outDir = repo.prepareOutputDirectory(
            source = row.uri.toString(),
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = true,
            backupOriginal = true,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )

        val tempOut = File(tempFolder.root, "upscaled.png").apply { writeBytes(upscaledBytes) }
        val result = repo.commitOutput(outDir, input, tempOut)
        assertTrue("overwrite failed: ${result.exceptionOrNull()}", result.isSuccess)
        assertEquals(row.uri.toString(), result.getOrNull())
        assertArrayEquals(upscaledBytes, row.backingFile.readBytes())

        val expectedFallbackBase = app.getExternalFilesDir(Environment.DIRECTORY_PICTURES)
            ?.let { File(it, "Upix") }
            ?: File(app.filesDir, "Upix")
        val expectedBackupFile = File(
            File(File(expectedFallbackBase, "original_backups"), outDir.batchId),
            "sample.png"
        )
        assertTrue("Expected backup under fallback root: $expectedBackupFile", expectedBackupFile.exists())
        assertArrayEquals(originalBytes, expectedBackupFile.readBytes())
    }

    @Test
    @Config(sdk = [28])
    fun prepareAndCommit_api28_usesLegacyFilesystemDirectory() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)

        val outDir = repo.prepareOutputDirectory(
            source = "file:///tmp/photo.png",
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertNull(outDir.mediaStoreRelativePath)
        assertNotNull(outDir.internalDirectory)
        assertEquals(outDir.internalDirectory?.absolutePath, outDir.displayPath)

        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/photo.png"), displayName = "photo.png")
        val tempFile = File(tempFolder.root, "legacy_out.png").apply { writeBytes(byteArrayOf(7, 8, 9)) }
        val commitResult = repo.commitOutput(outDir, input, tempFile)
        assertTrue("API 28 commit failed: ${commitResult.exceptionOrNull()}", commitResult.isSuccess)
        val committedFile = File(commitResult.getOrThrow())
        assertTrue(committedFile.exists())
        assertArrayEquals(byteArrayOf(7, 8, 9), committedFile.readBytes())
        assertTrue(repo.isOutputReady(outDir, input))
        assertEquals(listOf(Uri.fromFile(committedFile).toString()), repo.readyOutputUris(outDir, listOf(input)))
    }

    @Test
    @Config(sdk = [30])
    fun overwriteOriginal_photoPickerUniqueMatch_resolvesWithoutDataColumnAndOverwritesMediaStore() {
        val app = RuntimeEnvironment.getApplication()
        val mediaProvider = registerFakeMediaStoreProvider(app)
        val pickerProvider = registerFakePickerProvider(app)
        val repo = BatchOutputRepository(app)

        val originalBytes = "picker_original_bytes".toByteArray()
        val upscaledBytes = "picker_upscaled_bytes".toByteArray()
        val mediaRow = mediaProvider.addRow(
            displayName = "portrait.jpg",
            relativePath = "DCIM/Camera/",
            mimeType = "image/jpeg",
            bytes = originalBytes,
            isPending = 0
        )
        val pickerUri = pickerProvider.addPickerItem(
            displayName = "portrait.jpg",
            sizeBytes = originalBytes.size.toLong(),
            mimeType = "image/jpeg",
            bytes = originalBytes
        )

        val outDir = repo.prepareOutputDirectory(
            source = pickerUri.toString(),
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = true,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        val input = ResolvedImageInput(uri = pickerUri, displayName = "portrait.jpg")
        val tempFile = File(tempFolder.root, "portrait_out.jpg").apply { writeBytes(upscaledBytes) }

        val result = repo.commitOutput(outDir, input, tempFile)
        assertTrue("Expected unique picker overwrite to succeed: ${result.exceptionOrNull()}", result.isSuccess)
        assertEquals(mediaRow.uri.toString(), result.getOrNull())
        assertArrayEquals(upscaledBytes, mediaRow.backingFile.readBytes())
        assertFalse("Picker query must not request deprecated _data column", pickerProvider.requestedDataColumn)
        assertFalse("MediaStore query must not request deprecated _data column", mediaProvider.requestedDataColumn)
    }

    @Test
    @Config(sdk = [30])
    fun overwriteOriginal_photoPickerZeroOrAmbiguousMatches_fallsBackToNewMediaStoreOutput() {
        val app = RuntimeEnvironment.getApplication()
        val mediaProvider = registerFakeMediaStoreProvider(app)
        val pickerProvider = registerFakePickerProvider(app)
        val repo = BatchOutputRepository(app)

        // Case 1: Zero matches in MediaStore -> falls back to new output under Pictures/Upix/.
        val zeroBytes = "no_match".toByteArray()
        val zeroPickerUri = pickerProvider.addPickerItem(
            displayName = "orphan.png",
            sizeBytes = zeroBytes.size.toLong(),
            mimeType = "image/png",
            bytes = zeroBytes
        )
        val outDir = repo.prepareOutputDirectory(
            source = zeroPickerUri.toString(),
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = true,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        val zeroTemp = File(tempFolder.root, "zero_out.png").apply { writeBytes("new_copy_1".toByteArray()) }
        val zeroResult = repo.commitOutput(
            outDir,
            ResolvedImageInput(uri = zeroPickerUri, displayName = "orphan.png"),
            zeroTemp
        )
        assertTrue("Expected zero-match fallback to succeed: ${zeroResult.exceptionOrNull()}", zeroResult.isSuccess)
        val zeroRow = mediaProvider.findByUri(Uri.parse(zeroResult.getOrThrow()))
        assertNotNull(zeroRow)
        assertEquals("Pictures/Upix/", zeroRow?.relativePath)
        assertEquals("orphan.png", zeroRow?.displayName)

        // Case 2: Ambiguous matches (2 rows with identical DISPLAY_NAME, SIZE, MIME_TYPE) -> falls back to new output.
        val dupBytes = "duplicate_original".toByteArray()
        val dupRow1 = mediaProvider.addRow(
            displayName = "dup.jpg",
            relativePath = "DCIM/Camera/",
            mimeType = "image/jpeg",
            bytes = dupBytes,
            isPending = 0
        )
        val dupRow2 = mediaProvider.addRow(
            displayName = "dup.jpg",
            relativePath = "Download/",
            mimeType = "image/jpeg",
            bytes = dupBytes,
            isPending = 0
        )
        val dupPickerUri = pickerProvider.addPickerItem(
            displayName = "dup.jpg",
            sizeBytes = dupBytes.size.toLong(),
            mimeType = "image/jpeg",
            bytes = dupBytes
        )
        val dupTemp = File(tempFolder.root, "dup_out.jpg").apply { writeBytes("new_copy_2".toByteArray()) }
        val dupResult = repo.commitOutput(
            outDir,
            ResolvedImageInput(uri = dupPickerUri, displayName = "dup.jpg"),
            dupTemp
        )
        assertTrue("Expected ambiguous fallback to succeed: ${dupResult.exceptionOrNull()}", dupResult.isSuccess)
        val createdUri = dupResult.getOrThrow()
        assertTrue(createdUri != dupRow1.uri.toString())
        assertTrue(createdUri != dupRow2.uri.toString())
        assertArrayEquals(dupBytes, dupRow1.backingFile.readBytes())
        assertArrayEquals(dupBytes, dupRow2.backingFile.readBytes())
        val createdRow = mediaProvider.findByUri(Uri.parse(createdUri))
        assertEquals("Pictures/Upix/", createdRow?.relativePath)
        assertArrayEquals("new_copy_2".toByteArray(), createdRow?.backingFile?.readBytes())
    }

    @Test
    @Config(sdk = [30])
    fun scopedMediaStoreIndex_isOutputReadyAndReadyOutputPairsForNImagesIssuesSingleQuery() {
        val app = RuntimeEnvironment.getApplication()
        val mediaProvider = registerFakeMediaStoreProvider(app)
        val repo = BatchOutputRepository(app)

        val folderDir = tempFolder.newFolder("scoped_batch")
        val outDir = repo.prepareOutputDirectory(
            source = folderDir.absolutePath,
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )

        val total = 50
        val existingCount = 25
        val expectedUrisByName = LinkedHashMap<String, String>()
        for (i in 0 until existingCount) {
            val name = "img_%03d.png".format(i)
            val row = mediaProvider.addRow(
                displayName = name,
                relativePath = "Pictures/Upix/scoped_batch/",
                mimeType = "image/png",
                bytes = byteArrayOf(1, 2, 3),
                isPending = 0
            )
            expectedUrisByName[name] = row.uri.toString()
        }
        val inputs = (0 until total).map { i ->
            val name = "img_%03d.png".format(i)
            ResolvedImageInput(uri = Uri.parse("file:///tmp/$name"), displayName = name)
        }

        mediaProvider.resetQueryCount()
        repo.beginDirectoryIndexScope().use {
            val readyCount = inputs.count { repo.isOutputReady(outDir, it) }
            assertEquals(existingCount, readyCount)

            val pairs = repo.readyOutputPairs(outDir, inputs)
            assertEquals(existingCount, pairs.size)
            for (i in 0 until existingCount) {
                val name = "img_%03d.png".format(i)
                assertEquals(
                    ReadyOutputPair(
                        inputUri = "file:///tmp/$name",
                        outputUri = expectedUrisByName.getValue(name)
                    ),
                    pairs[i]
                )
            }
        }
        assertEquals(1, mediaProvider.queryCount.get())
    }

    @Test
    @Config(sdk = [30])
    fun commitToMediaStore_updatesActiveIndexSoSubsequentLookupsIssueZeroAdditionalQueries() {
        val app = RuntimeEnvironment.getApplication()
        val mediaProvider = registerFakeMediaStoreProvider(app)
        val repo = BatchOutputRepository(app)

        val folderDir = tempFolder.newFolder("commit_update")
        val outDir = repo.prepareOutputDirectory(
            source = folderDir.absolutePath,
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )

        val existingRow = mediaProvider.addRow(
            displayName = "existing.png",
            relativePath = "Pictures/Upix/commit_update/",
            mimeType = "image/png",
            bytes = byteArrayOf(1),
            isPending = 0
        )
        val inputExisting = ResolvedImageInput(uri = Uri.parse("file:///tmp/existing.png"), displayName = "existing.png")
        val inputNew1 = ResolvedImageInput(uri = Uri.parse("file:///tmp/new1.png"), displayName = "new1.png")
        val inputNew2 = ResolvedImageInput(uri = Uri.parse("file:///tmp/new2.jpg"), displayName = "new2.jpg")
        val allInputs = listOf(inputExisting, inputNew1, inputNew2)

        mediaProvider.resetQueryCount()
        repo.beginDirectoryIndexScope().use {
            // Planning warms the MediaStore index with 1 query.
            assertTrue(repo.isOutputReady(outDir, inputExisting))
            assertFalse(repo.isOutputReady(outDir, inputNew1))
            assertFalse(repo.isOutputReady(outDir, inputNew2))
            assertEquals(1, mediaProvider.queryCount.get())

            // Commit new outputs; each publish updates the active index entry in place.
            val temp1 = File(tempFolder.root, "new1.png").apply { writeBytes(byteArrayOf(2, 3)) }
            val uri1 = repo.commitOutput(outDir, inputNew1, temp1).getOrThrow()
            val temp2 = File(tempFolder.root, "new2.jpg").apply { writeBytes(byteArrayOf(4, 5)) }
            val uri2 = repo.commitOutput(outDir, inputNew2, temp2).getOrThrow()

            // Subsequent readiness and readyOutputPairs resolve all outputs with 0 extra queries.
            assertTrue(repo.isOutputReady(outDir, inputNew1))
            assertTrue(repo.isOutputReady(outDir, inputNew2))
            val pairs = repo.readyOutputPairs(outDir, allInputs)
            assertEquals(
                listOf(
                    ReadyOutputPair(inputExisting.uri.toString(), existingRow.uri.toString()),
                    ReadyOutputPair(inputNew1.uri.toString(), uri1),
                    ReadyOutputPair(inputNew2.uri.toString(), uri2)
                ),
                pairs
            )
            assertEquals(1, mediaProvider.queryCount.get())
        }
    }

    @Test
    @Config(sdk = [30])
    fun scopedMediaStoreIndex_excludesPendingRowsAndClearsOnScopeCloseAndInvalidate() {
        val app = RuntimeEnvironment.getApplication()
        val mediaProvider = registerFakeMediaStoreProvider(app)
        val repo = BatchOutputRepository(app)

        val folderDir = tempFolder.newFolder("pending_scope")
        val outDir = repo.prepareOutputDirectory(
            source = folderDir.absolutePath,
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = false,
            processNestedFolders = true,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )

        val pendingRow = mediaProvider.addRow(
            displayName = "pending.png",
            relativePath = "Pictures/Upix/pending_scope/",
            mimeType = "image/png",
            bytes = byteArrayOf(7),
            isPending = 1
        )
        val readyRow = mediaProvider.addRow(
            displayName = "ready.png",
            relativePath = "Pictures/Upix/pending_scope/",
            mimeType = "image/png",
            bytes = byteArrayOf(8),
            isPending = 0
        )
        val pendingInput = ResolvedImageInput(uri = Uri.parse("file:///tmp/pending.png"), displayName = "pending.png")
        val readyInput = ResolvedImageInput(uri = Uri.parse("file:///tmp/ready.png"), displayName = "ready.png")

        mediaProvider.resetQueryCount()
        repo.beginDirectoryIndexScope().use {
            assertFalse(repo.isOutputReady(outDir, pendingInput))
            assertTrue(repo.isOutputReady(outDir, readyInput))
            assertEquals(1, mediaProvider.queryCount.get())

            // Nested scope preserves warm cache until outermost scope closes.
            repo.beginDirectoryIndexScope().use {
                assertTrue(repo.isOutputReady(outDir, readyInput))
                assertEquals(1, mediaProvider.queryCount.get())
            }
            assertTrue(repo.isOutputReady(outDir, readyInput))
            assertEquals(1, mediaProvider.queryCount.get())
        }

        // Simulate external gallery change: pending row becomes published, ready row is deleted.
        pendingRow.isPending = 0
        mediaProvider.delete(readyRow.uri, null, null)

        // Closing the outermost scope cleared cached entries, so next query observes fresh state.
        assertTrue(repo.isOutputReady(outDir, pendingInput))
        assertFalse(repo.isOutputReady(outDir, readyInput))
        assertEquals(2, mediaProvider.queryCount.get())

        // Explicit invalidateDirectoryIndex also clears cached entries.
        repo.invalidateDirectoryIndex()
        assertTrue(repo.isOutputReady(outDir, pendingInput))
        assertEquals(3, mediaProvider.queryCount.get())
    }

    @Test
    @Config(sdk = [30])
    fun mediaStoreIndex_enforcesLruEvictionAndIdleTtl() {
        val app = RuntimeEnvironment.getApplication()
        val mediaProvider = registerFakeMediaStoreProvider(app)
        var nowMs = 1_000L
        val repo = BatchOutputRepository(
            context = app,
            clockMs = { nowMs },
            maxCachedDirectories = 2,
            cacheIdleTtlMs = 5_000L
        )

        fun outDirFor(folderName: String) = BatchOutputDirectory(
            batchId = folderName,
            displayPath = "Pictures/Upix/$folderName/",
            mediaStoreRelativePath = "Pictures/Upix/$folderName/"
        )

        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/a.png"), displayName = "a.png")
        val dirA = outDirFor("lru_a")
        val dirB = outDirFor("lru_b")
        val dirC = outDirFor("lru_c")

        mediaProvider.resetQueryCount()
        repo.isOutputReady(dirA, input)
        repo.isOutputReady(dirB, input)
        assertEquals(2, mediaProvider.queryCount.get())

        // Touch A so B is least recently used, then load C -> evicts B.
        repo.isOutputReady(dirA, input)
        repo.isOutputReady(dirC, input)
        assertEquals(3, mediaProvider.queryCount.get())

        // A stays cached (no query), B was evicted (1 query).
        repo.isOutputReady(dirA, input)
        assertEquals(3, mediaProvider.queryCount.get())
        repo.isOutputReady(dirB, input)
        assertEquals(4, mediaProvider.queryCount.get())

        // Within idle TTL -> B stays cached.
        nowMs += 4_000L
        repo.isOutputReady(dirB, input)
        assertEquals(4, mediaProvider.queryCount.get())

        // Past idle TTL -> B expires and re-queries.
        nowMs += 6_000L
        repo.isOutputReady(dirB, input)
        assertEquals(5, mediaProvider.queryCount.get())
    }

    private fun registerFakeMediaStoreProvider(app: android.app.Application): FakeMediaStoreProvider {
        val provider = FakeMediaStoreProvider(tempFolder.newFolder("mediastore_backing"))
        val info = ProviderInfo().apply {
            authority = MediaStore.AUTHORITY
            packageName = app.packageName
            name = FakeMediaStoreProvider::class.java.name
            exported = true
        }
        provider.attachInfo(app, info)
        ShadowContentResolver.registerProviderInternal(MediaStore.AUTHORITY, provider)
        return provider
    }

    private fun registerFakePickerProvider(app: android.app.Application): FakePickerProvider {
        val provider = FakePickerProvider(tempFolder.newFolder("picker_backing"))
        val info = ProviderInfo().apply {
            authority = PICKER_AUTHORITY
            packageName = app.packageName
            name = FakePickerProvider::class.java.name
            exported = true
        }
        provider.attachInfo(app, info)
        ShadowContentResolver.registerProviderInternal(PICKER_AUTHORITY, provider)
        return provider
    }

    private class FakeMediaStoreProvider(
        private val storageDir: File
    ) : ContentProvider() {

        data class Row(
            val id: Long,
            val uri: Uri,
            var displayName: String,
            var relativePath: String,
            var mimeType: String,
            var isPending: Int,
            val backingFile: File
        )

        private val idGen = AtomicLong(100L)
        private val rows = LinkedHashMap<Long, Row>()
        val queryCount = AtomicInteger(0)
        @Volatile
        var requestedDataColumn: Boolean = false

        fun resetQueryCount() {
            queryCount.set(0)
        }

        fun addRow(
            displayName: String,
            relativePath: String,
            mimeType: String,
            bytes: ByteArray,
            isPending: Int
        ): Row {
            val id = idGen.incrementAndGet()
            val uri = ContentUris.withAppendedId(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, id)
            val file = File(storageDir, "ms_$id.bin").apply { writeBytes(bytes) }
            val row = Row(
                id = id,
                uri = uri,
                displayName = displayName,
                relativePath = relativePath,
                mimeType = mimeType,
                isPending = isPending,
                backingFile = file
            )
            rows[id] = row
            return row
        }

        fun findByUri(uri: Uri): Row? {
            val id = runCatching { ContentUris.parseId(uri) }.getOrNull() ?: return null
            return rows[id]
        }

        override fun onCreate(): Boolean = true

        override fun insert(uri: Uri, values: ContentValues?): Uri {
            val id = idGen.incrementAndGet()
            val insertedUri = ContentUris.withAppendedId(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, id)
            val file = File(storageDir, "ms_$id.bin").apply { writeBytes(ByteArray(0)) }
            rows[id] = Row(
                id = id,
                uri = insertedUri,
                displayName = values?.getAsString(MediaStore.Images.Media.DISPLAY_NAME).orEmpty(),
                relativePath = values?.getAsString(MediaStore.Images.Media.RELATIVE_PATH).orEmpty(),
                mimeType = values?.getAsString(MediaStore.Images.Media.MIME_TYPE).orEmpty(),
                isPending = values?.getAsInteger(MediaStore.Images.Media.IS_PENDING) ?: 0,
                backingFile = file
            )
            return insertedUri
        }

        override fun update(
            uri: Uri,
            values: ContentValues?,
            selection: String?,
            selectionArgs: Array<out String>?
        ): Int {
            val row = findByUri(uri) ?: return 0
            values?.getAsInteger(MediaStore.Images.Media.IS_PENDING)?.let { row.isPending = it }
            return 1
        }

        override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int {
            val id = runCatching { ContentUris.parseId(uri) }.getOrNull() ?: return 0
            val removed = rows.remove(id) ?: return 0
            removed.backingFile.delete()
            return 1
        }

        override fun query(
            uri: Uri,
            projection: Array<out String>?,
            selection: String?,
            selectionArgs: Array<out String>?,
            sortOrder: String?
        ): Cursor {
            if (projection?.any { it == "_data" } == true || selection?.contains("_data") == true) {
                requestedDataColumn = true
            }
            queryCount.incrementAndGet()
            val cols = projection ?: arrayOf(MediaStore.Images.Media._ID)
            val cursor = MatrixCursor(cols)
            val args = selectionArgs.orEmpty()
            val matched = rows.values.filter { row ->
                when {
                    selection.isNullOrBlank() -> true
                    selection.contains(MediaStore.Images.Media.RELATIVE_PATH) &&
                        selection.contains(MediaStore.Images.Media.DISPLAY_NAME) -> {
                        val relWithSlash = args.getOrNull(0)
                        val relNoSlash = args.getOrNull(1)
                        val name = args.getOrNull(2)
                        (row.relativePath == relWithSlash || row.relativePath == relNoSlash) &&
                            row.displayName == name
                    }
                    selection.contains(MediaStore.Images.Media.RELATIVE_PATH) -> {
                        val relWithSlash = args.getOrNull(0)
                        val relNoSlash = args.getOrNull(1)
                        row.relativePath == relWithSlash || row.relativePath == relNoSlash
                    }
                    selection.contains(MediaStore.Images.Media.DISPLAY_NAME) &&
                        selection.contains(MediaStore.Images.Media.SIZE) &&
                        selection.contains(MediaStore.Images.Media.MIME_TYPE) -> {
                        row.displayName == args.getOrNull(0) &&
                            row.backingFile.length().toString() == args.getOrNull(1) &&
                            row.mimeType == args.getOrNull(2)
                    }
                    selection.contains(MediaStore.Images.Media.DISPLAY_NAME) &&
                        selection.contains(MediaStore.Images.Media.SIZE) -> {
                        row.displayName == args.getOrNull(0) &&
                            row.backingFile.length().toString() == args.getOrNull(1)
                    }
                    else -> false
                }
            }
            for (row in matched) {
                val values = Array<Any?>(cols.size) { index ->
                    when (cols[index]) {
                        MediaStore.Images.Media._ID -> row.id
                        MediaStore.Images.Media.DISPLAY_NAME -> row.displayName
                        MediaStore.Images.Media.RELATIVE_PATH -> row.relativePath
                        MediaStore.Images.Media.MIME_TYPE -> row.mimeType
                        MediaStore.Images.Media.SIZE -> row.backingFile.length()
                        MediaStore.Images.Media.IS_PENDING -> row.isPending
                        else -> null
                    }
                }
                cursor.addRow(values)
            }
            return cursor
        }

        override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
            val row = findByUri(uri) ?: throw FileNotFoundException("Unknown MediaStore uri: $uri")
            val pfdMode = when {
                mode.contains("w") && mode.contains("t") ->
                    ParcelFileDescriptor.MODE_WRITE_ONLY or ParcelFileDescriptor.MODE_TRUNCATE or ParcelFileDescriptor.MODE_CREATE
                mode.contains("w") ->
                    ParcelFileDescriptor.MODE_WRITE_ONLY or ParcelFileDescriptor.MODE_CREATE
                else -> ParcelFileDescriptor.MODE_READ_ONLY
            }
            return ParcelFileDescriptor.open(row.backingFile, pfdMode)
        }

        override fun getType(uri: Uri): String? = findByUri(uri)?.mimeType
    }

    private class FakePickerProvider(
        private val storageDir: File
    ) : ContentProvider() {

        data class PickerItem(
            val uri: Uri,
            val displayName: String,
            val sizeBytes: Long,
            val mimeType: String?,
            val backingFile: File
        )

        private val idGen = AtomicLong(1L)
        private val items = LinkedHashMap<String, PickerItem>()
        @Volatile
        var requestedDataColumn: Boolean = false

        fun addPickerItem(
            displayName: String,
            sizeBytes: Long,
            mimeType: String?,
            bytes: ByteArray
        ): Uri {
            val id = idGen.incrementAndGet()
            val uri = Uri.parse("content://$PICKER_AUTHORITY/picker/0/com.android.providers.media.photopicker/media/$id")
            val file = File(storageDir, "picker_$id.bin").apply { writeBytes(bytes) }
            items[uri.toString()] = PickerItem(
                uri = uri,
                displayName = displayName,
                sizeBytes = sizeBytes,
                mimeType = mimeType,
                backingFile = file
            )
            return uri
        }

        override fun onCreate(): Boolean = true

        override fun query(
            uri: Uri,
            projection: Array<out String>?,
            selection: String?,
            selectionArgs: Array<out String>?,
            sortOrder: String?
        ): Cursor {
            if (projection?.any { it == "_data" } == true) {
                requestedDataColumn = true
            }
            val item = items[uri.toString()]
            val cols = projection ?: arrayOf(
                MediaStore.MediaColumns.DISPLAY_NAME,
                MediaStore.MediaColumns.SIZE,
                MediaStore.MediaColumns.MIME_TYPE
            )
            val cursor = MatrixCursor(cols)
            if (item != null) {
                val values = Array<Any?>(cols.size) { index ->
                    when (cols[index]) {
                        MediaStore.MediaColumns.DISPLAY_NAME -> item.displayName
                        MediaStore.MediaColumns.SIZE -> item.sizeBytes
                        MediaStore.MediaColumns.MIME_TYPE -> item.mimeType
                        else -> null
                    }
                }
                cursor.addRow(values)
            }
            return cursor
        }

        override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
            val item = items[uri.toString()] ?: throw FileNotFoundException("Unknown picker uri: $uri")
            return ParcelFileDescriptor.open(item.backingFile, ParcelFileDescriptor.MODE_READ_ONLY)
        }

        override fun getType(uri: Uri): String? = items[uri.toString()]?.mimeType
        override fun insert(uri: Uri, values: ContentValues?): Uri? = null
        override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
        override fun update(
            uri: Uri,
            values: ContentValues?,
            selection: String?,
            selectionArgs: Array<out String>?
        ): Int = 0
    }

    companion object {
        private const val PICKER_AUTHORITY = "com.android.providers.media.photopicker"
    }
}
