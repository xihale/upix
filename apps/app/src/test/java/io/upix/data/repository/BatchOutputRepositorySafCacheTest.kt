package io.upix.data.repository

import android.content.ContentProvider
import android.content.ContentValues
import android.content.Intent
import android.content.pm.ProviderInfo
import android.database.Cursor
import android.database.CursorWrapper
import android.database.MatrixCursor
import android.net.Uri
import android.os.Bundle
import android.os.ParcelFileDescriptor
import android.provider.DocumentsContract
import androidx.core.os.BundleCompat
import java.io.File
import java.io.FileNotFoundException
import java.util.concurrent.Callable
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows
import org.robolectric.shadows.ShadowContentResolver

@RunWith(RobolectricTestRunner::class)
class BatchOutputRepositorySafCacheTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private lateinit var provider: CountingSafProvider

    @Before
    fun setUp() {
        val app = RuntimeEnvironment.getApplication()
        val storageDir = tempFolder.newFolder("saf_backing")
        provider = CountingSafProvider(AUTHORITY, storageDir)
        val providerInfo = ProviderInfo().apply {
            authority = AUTHORITY
            packageName = app.packageName
            name = CountingSafProvider::class.java.name
            exported = true
            grantUriPermissions = true
        }
        provider.attachInfo(app, providerInfo)
        ShadowContentResolver.registerProviderInternal(AUTHORITY, provider)

        // Register PROVIDER_INTERFACE intent so DocumentsContract.isDocumentUri() returns true.
        val shadowPm = Shadows.shadowOf(app.packageManager)
        shadowPm.addOrUpdateProvider(providerInfo)
        val resolveInfo = android.content.pm.ResolveInfo().apply {
            this.providerInfo = providerInfo
        }
        shadowPm.addResolveInfoForIntent(Intent(DocumentsContract.PROVIDER_INTERFACE), resolveInfo)
    }

    @Test
    fun queryReductionRegression100ImagesAtMostOneQueryPerUniqueFolder() {
        val count = 100
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)

        // 1. Planning (isOutputReady) + firstReadyOutputUri
        val planDirId = "primary:reg_plan"
        provider.ensureDirectory(planDirId)
        val planDirUri = dirUri(planDirId)
        for (i in 0 until 50) {
            provider.addFile(planDirId, "img_%03d.png".format(i), "image/png", byteArrayOf(1, 2))
        }
        val planInputs = (0 until count).map { i ->
            ResolvedImageInput(
                uri = Uri.parse("file:///tmp/img_%03d.png".format(i)),
                displayName = "img_%03d.png".format(i)
            )
        }
        val planOutDir = BatchOutputDirectory(
            batchId = "reg_plan",
            displayPath = planDirUri.toString(),
            outputDirectoryUri = planDirUri.toString(),
            overwriteOriginal = false
        )

        provider.resetCounters()
        repo.beginDirectoryIndexScope().use {
            val ready = planInputs.count { repo.isOutputReady(planOutDir, it) }
            assertEquals(50, ready)
            val firstReady = repo.firstReadyOutputUri(planOutDir, planInputs)
            assertEquals(
                DocumentsContract.buildDocumentUriUsingTree(planDirUri, "$planDirId/img_000.png").toString(),
                firstReady
            )
        }
        assertEquals(1, provider.queryCountFor(planDirId))
        assertEquals(1, provider.directoryQueryCount.get())

        // 2. Committing 100 new outputs into a SAF folder
        val commitDirId = "primary:reg_commit"
        provider.ensureDirectory(commitDirId)
        val commitDirUri = dirUri(commitDirId)
        val commitOutDir = BatchOutputDirectory(
            batchId = "reg_commit",
            displayPath = commitDirUri.toString(),
            outputDirectoryUri = commitDirUri.toString(),
            overwriteOriginal = false
        )
        val payload = byteArrayOf(10, 20, 30, 40)

        provider.resetCounters()
        repo.beginDirectoryIndexScope().use {
            for (i in 0 until count) {
                val tempFile = File(tempFolder.root, "reg_commit_$i.png").apply { writeBytes(payload) }
                val res = repo.commitOutput(commitOutDir, planInputs[i], tempFile)
                assertTrue("commitOutput failed at $i: ${res.exceptionOrNull()}", res.isSuccess)
                assertTrue(repo.isOutputReady(commitOutDir, planInputs[i]))
            }
        }
        assertEquals(1, provider.queryCountFor(commitDirId))
        assertEquals(1, provider.directoryQueryCount.get())

        // 3. Overwrite backup for 100 SAF images (2 unique folders: source + .bak)
        val overwriteDirId = "primary:reg_overwrite"
        provider.ensureDirectory(overwriteDirId)
        val overwriteTreeUri = DocumentsContract.buildTreeDocumentUri(AUTHORITY, overwriteDirId)
        val overwriteInputs = (0 until count).map { i ->
            val name = "photo_%03d.jpg".format(i)
            val docId = provider.addFile(overwriteDirId, name, "image/jpeg", byteArrayOf(i.toByte()))
            ResolvedImageInput(
                uri = DocumentsContract.buildDocumentUriUsingTree(overwriteTreeUri, docId),
                displayName = name
            )
        }
        val overwriteOutDir = BatchOutputDirectory(
            batchId = "reg_overwrite",
            displayPath = overwriteTreeUri.toString(),
            outputDirectoryUri = overwriteTreeUri.toString(),
            overwriteOriginal = true,
            backupOriginal = true
        )

        provider.resetCounters()
        repo.beginDirectoryIndexScope().use {
            for (i in 0 until count) {
                val tempFile = File(tempFolder.root, "reg_ow_$i.jpg").apply { writeBytes(payload) }
                val res = repo.commitOutput(overwriteOutDir, overwriteInputs[i], tempFile)
                assertTrue("overwrite failed at $i: ${res.exceptionOrNull()}", res.isSuccess)
            }
        }
        assertEquals(1, provider.queryCountFor(overwriteDirId))
        assertEquals(1, provider.queryCountFor("$overwriteDirId/.bak"))
        assertEquals(2, provider.directoryQueryCount.get())

        // 4. Backup check + restore for 100 SAF images in a fresh scope
        provider.resetCounters()
        repo.beginDirectoryIndexScope().use {
            for (input in overwriteInputs) {
                assertTrue(repo.hasBackup(input))
                val restored = repo.restoreBackup(input)
                assertTrue("restore failed for ${input.displayName}: ${restored.exceptionOrNull()}", restored.isSuccess)
                assertFalse(repo.hasBackup(input))
            }
        }
        assertEquals(1, provider.queryCountFor(overwriteDirId))
        assertEquals(1, provider.queryCountFor("$overwriteDirId/.bak"))
        assertEquals(2, provider.directoryQueryCount.get())

        // Verify original bytes were restored
        for (i in 0 until count) {
            val restoredBytes = provider.readFileBytes("$overwriteDirId/photo_%03d.jpg".format(i))
            assertArrayEquals(byteArrayOf(i.toByte()), restoredBytes)
        }
    }

    @Test
    fun conflictRetrySuffixesPhoto1ThroughPhoto99PreserveExactNaming() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)
        val dirId = "primary:conflicts"
        provider.ensureDirectory(dirId)
        val parentUri = dirUri(dirId)

        // Occupy photo.jpg and photo_1.jpg..photo_98.jpg with directories so createDocument
        // throws EEXIST for each until photo_99.jpg succeeds.
        provider.addSubDirectory(dirId, "photo.jpg")
        for (attempt in 1..98) {
            provider.addSubDirectory(dirId, "photo_$attempt.jpg")
        }

        val outDir = BatchOutputDirectory(
            batchId = "conflicts",
            displayPath = parentUri.toString(),
            outputDirectoryUri = parentUri.toString(),
            overwriteOriginal = false
        )
        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/photo.jpg"), displayName = "photo.jpg")
        val tempFile = File(tempFolder.root, "conflict_out.jpg").apply { writeBytes(byteArrayOf(42, 43)) }

        val result = repo.commitOutput(outDir, input, tempFile)
        assertTrue("Expected photo_99.jpg to succeed: ${result.exceptionOrNull()}", result.isSuccess)
        val expectedUri = DocumentsContract.buildDocumentUriUsingTree(parentUri, "$dirId/photo_99.jpg").toString()
        assertEquals(expectedUri, result.getOrNull())
        assertArrayEquals(byteArrayOf(42, 43), provider.readFileBytes("$dirId/photo_99.jpg"))

        // If photo_99.jpg is ALSO occupied by a directory, attempt limit (99) is exhausted and commit fails.
        provider.deleteExternal("$dirId/photo_99.jpg")
        provider.addSubDirectory(dirId, "photo_99.jpg")
        repo.invalidateDirectoryIndex()
        val tempFile2 = File(tempFolder.root, "conflict_out_fail.jpg").apply { writeBytes(byteArrayOf(1)) }
        val failedResult = repo.commitOutput(outDir, input, tempFile2)
        assertTrue(failedResult.isFailure)
    }

    @Test
    fun alternateBackupRestoreSelectsEarliestPristineOriginalAndUpdatesCache() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)
        val dirId = "primary:alt_bak"
        provider.ensureDirectory(dirId)
        val treeUri = DocumentsContract.buildTreeDocumentUri(AUTHORITY, dirId)
        val origDocId = provider.addFile(dirId, "shot.jpg", "image/jpeg", "upscaled".toByteArray())
        val bakDirId = provider.addSubDirectory(dirId, ".bak")

        // Create multiple alternate backups with different timestamps; shot_2.jpg is oldest (pristine original).
        provider.addFile(bakDirId, "shot_1.jpg", "image/jpeg", "second_run".toByteArray(), lastModifiedMs = 2_000L)
        provider.addFile(bakDirId, "shot_2.jpg", "image/jpeg", "pristine_original".toByteArray(), lastModifiedMs = 1_000L)
        provider.addFile(bakDirId, "shot_3.jpg", "image/jpeg", "third_run".toByteArray(), lastModifiedMs = 3_000L)
        provider.addFile(bakDirId, "other_1.jpg", "image/jpeg", "unrelated".toByteArray(), lastModifiedMs = 500L)

        val input = ResolvedImageInput(
            uri = DocumentsContract.buildDocumentUriUsingTree(treeUri, origDocId),
            displayName = "shot.jpg"
        )

        provider.resetCounters()
        repo.beginDirectoryIndexScope().use {
            assertTrue(repo.hasBackup(input))
            val restore1 = repo.restoreBackup(input)
            assertTrue(restore1.isSuccess)
            assertArrayEquals("pristine_original".toByteArray(), provider.readFileBytes(origDocId))
            assertFalse(provider.hasNode("$bakDirId/shot_2.jpg"))

            // Cache removed shot_2.jpg in place; next restore picks shot_1.jpg without re-querying SAF.
            assertTrue(repo.hasBackup(input))
            val restore2 = repo.restoreBackup(input)
            assertTrue(restore2.isSuccess)
            assertArrayEquals("second_run".toByteArray(), provider.readFileBytes(origDocId))
            assertFalse(provider.hasNode("$bakDirId/shot_1.jpg"))

            // Next restore picks shot_3.jpg, then hasBackup becomes false.
            assertTrue(repo.hasBackup(input))
            assertTrue(repo.restoreBackup(input).isSuccess)
            assertArrayEquals("third_run".toByteArray(), provider.readFileBytes(origDocId))
            assertFalse(repo.hasBackup(input))
        }
        assertEquals(1, provider.queryCountFor(dirId))
        assertEquals(1, provider.queryCountFor(bakDirId))
    }

    @Test
    fun staleCacheRecoversOnExternalFileCreationConflict() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)
        val dirId = "primary:stale_create"
        provider.ensureDirectory(dirId)
        val parentUri = dirUri(dirId)
        val outDir = BatchOutputDirectory(
            batchId = "stale_create",
            displayPath = parentUri.toString(),
            outputDirectoryUri = parentUri.toString(),
            overwriteOriginal = false
        )
        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/pic.png"), displayName = "pic.png")

        // Warm cache while folder is empty.
        assertFalse(repo.isOutputReady(outDir, input))
        assertEquals(1, provider.queryCountFor(dirId))

        // External process creates pic.png behind our cache's back.
        provider.addFile(dirId, "pic.png", "image/png", "external_old".toByteArray())

        // commitOutput hits stale cache -> createDocument throws EEXIST -> invalidates & refreshes once -> succeeds!
        val tempFile = File(tempFolder.root, "new_pic.png").apply { writeBytes("fresh_upscaled".toByteArray()) }
        val result = repo.commitOutput(outDir, input, tempFile)
        assertTrue("Expected stale-create recovery to succeed: ${result.exceptionOrNull()}", result.isSuccess)
        assertEquals(
            DocumentsContract.buildDocumentUriUsingTree(parentUri, "$dirId/pic.png").toString(),
            result.getOrNull()
        )
        assertArrayEquals("fresh_upscaled".toByteArray(), provider.readFileBytes("$dirId/pic.png"))
        assertEquals(2, provider.queryCountFor(dirId))
    }

    @Test
    fun staleCacheRecoversWhenCachedFileIsExternallyDeletedBeforeCommit() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)
        val dirId = "primary:stale_delete"
        provider.ensureDirectory(dirId)
        val parentUri = dirUri(dirId)
        provider.addFile(dirId, "pic.png", "image/png", "old".toByteArray())

        val outDir = BatchOutputDirectory(
            batchId = "stale_delete",
            displayPath = parentUri.toString(),
            outputDirectoryUri = parentUri.toString(),
            overwriteOriginal = false
        )
        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/pic.png"), displayName = "pic.png")

        // Warm cache so pic.png is cached.
        assertTrue(repo.isOutputReady(outDir, input))
        assertEquals(1, provider.queryCountFor(dirId))

        // External process deletes pic.png behind our cache's back.
        provider.deleteExternal("$dirId/pic.png")

        // commitOutput tries cached URI -> openDocumentOutputStream fails -> invalidates, refreshes, recreates!
        val tempFile = File(tempFolder.root, "recreated_pic.png").apply { writeBytes("recreated".toByteArray()) }
        val result = repo.commitOutput(outDir, input, tempFile)
        assertTrue("Expected stale-delete recovery to succeed: ${result.exceptionOrNull()}", result.isSuccess)
        assertArrayEquals("recreated".toByteArray(), provider.readFileBytes("$dirId/pic.png"))
        assertEquals(2, provider.queryCountFor(dirId))
    }

    @Test
    fun staleCacheRecoversWhenBackupFileIsExternallyDeletedBeforeRestore() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)
        val dirId = "primary:stale_restore"
        provider.ensureDirectory(dirId)
        val treeUri = DocumentsContract.buildTreeDocumentUri(AUTHORITY, dirId)
        val origDocId = provider.addFile(dirId, "img.jpg", "image/jpeg", "upscaled".toByteArray())
        val bakDirId = provider.addSubDirectory(dirId, ".bak")
        provider.addFile(bakDirId, "img.jpg", "image/jpeg", "exact_bak".toByteArray(), lastModifiedMs = 2_000L)
        provider.addFile(bakDirId, "img_1.jpg", "image/jpeg", "fallback_bak".toByteArray(), lastModifiedMs = 1_000L)

        val input = ResolvedImageInput(
            uri = DocumentsContract.buildDocumentUriUsingTree(treeUri, origDocId),
            displayName = "img.jpg"
        )

        // Warm cache.
        assertTrue(repo.hasBackup(input))
        assertEquals(1, provider.queryCountFor(bakDirId))

        // External process deletes exact backup img.jpg, leaving img_1.jpg.
        provider.deleteExternal("$bakDirId/img.jpg")

        // restoreBackup fails to open stale img.jpg -> invalidates .bak -> refreshes -> restores img_1.jpg!
        val result = repo.restoreBackup(input)
        assertTrue("Expected restore stale recovery to succeed: ${result.exceptionOrNull()}", result.isSuccess)
        assertArrayEquals("fallback_bak".toByteArray(), provider.readFileBytes(origDocId))
        assertEquals(2, provider.queryCountFor(bakDirId))
    }

    @Test
    fun lruEvictionAndIdleTtlBoundCacheMemoryAndFreshness() {
        val app = RuntimeEnvironment.getApplication()
        var nowMs = 1_000L
        val repo = BatchOutputRepository(
            context = app,
            clockMs = { nowMs },
            maxCachedDirectories = 2,
            cacheIdleTtlMs = 5_000L
        )

        val dirA = "primary:lru_a"
        val dirB = "primary:lru_b"
        val dirC = "primary:lru_c"
        provider.ensureDirectory(dirA)
        provider.ensureDirectory(dirB)
        provider.ensureDirectory(dirC)

        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/a.png"), displayName = "a.png")
        fun outDir(id: String) = BatchOutputDirectory(
            batchId = id,
            displayPath = dirUri(id).toString(),
            outputDirectoryUri = dirUri(id).toString()
        )

        // Populate A then B.
        repo.isOutputReady(outDir(dirA), input)
        repo.isOutputReady(outDir(dirB), input)
        assertEquals(1, provider.queryCountFor(dirA))
        assertEquals(1, provider.queryCountFor(dirB))

        // Touch A so B becomes least recently used.
        repo.isOutputReady(outDir(dirA), input)
        assertEquals(1, provider.queryCountFor(dirA))

        // Populate C -> evicts B (maxCachedDirectories = 2).
        repo.isOutputReady(outDir(dirC), input)
        assertEquals(1, provider.queryCountFor(dirC))

        // A is still cached; B was evicted and re-queries.
        repo.isOutputReady(outDir(dirA), input)
        assertEquals(1, provider.queryCountFor(dirA))
        repo.isOutputReady(outDir(dirB), input)
        assertEquals(2, provider.queryCountFor(dirB))

        // Advance clock within TTL (4_000ms) -> B stays cached and refreshes lastAccessedMs.
        nowMs += 4_000L
        repo.isOutputReady(outDir(dirB), input)
        assertEquals(2, provider.queryCountFor(dirB))

        // Advance clock past TTL (6_000ms > 5_000ms) -> B expires and re-queries SAF.
        nowMs += 6_000L
        repo.isOutputReady(outDir(dirB), input)
        assertEquals(3, provider.queryCountFor(dirB))
    }

    @Test
    fun nestedScopesKeepCacheWarmUntilOutermostScopeCloses() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)
        val dirId = "primary:scope_test"
        provider.ensureDirectory(dirId)
        val outDir = BatchOutputDirectory(
            batchId = "scope_test",
            displayPath = dirUri(dirId).toString(),
            outputDirectoryUri = dirUri(dirId).toString()
        )
        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/x.png"), displayName = "x.png")

        repo.beginDirectoryIndexScope().use {
            repo.isOutputReady(outDir, input)
            assertEquals(1, provider.queryCountFor(dirId))

            // Nested scope should not clear outer scope's cache on enter or exit.
            repo.beginDirectoryIndexScope().use {
                repo.isOutputReady(outDir, input)
                assertEquals(1, provider.queryCountFor(dirId))
            }

            repo.isOutputReady(outDir, input)
            assertEquals(1, provider.queryCountFor(dirId))
        }

        // After outermost scope closes, cache is cleared so next lookup queries SAF fresh.
        repo.isOutputReady(outDir, input)
        assertEquals(2, provider.queryCountFor(dirId))
    }

    @Test
    fun concurrentCommitsAndBackupChecksAreThreadSafe() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)
        val dirId = "primary:concurrent_dir"
        provider.ensureDirectory(dirId)
        val treeUri = DocumentsContract.buildTreeDocumentUri(AUTHORITY, dirId)
        val parentUri = dirUri(dirId)
        val outDir = BatchOutputDirectory(
            batchId = "concurrent",
            displayPath = parentUri.toString(),
            outputDirectoryUri = parentUri.toString(),
            overwriteOriginal = false
        )

        val itemCount = 40
        val inputs = (0 until itemCount).map { i ->
            val name = "c_%02d.png".format(i)
            val docId = provider.addFile(dirId, "src_$name", "image/png", byteArrayOf(i.toByte()))
            ResolvedImageInput(
                uri = DocumentsContract.buildDocumentUriUsingTree(treeUri, docId),
                displayName = name
            )
        }

        val executor = Executors.newFixedThreadPool(4)
        try {
            repo.beginDirectoryIndexScope().use {
                val tasks = (0 until itemCount).map { i ->
                    Callable {
                        val temp = File(tempFolder.root, "conc_$i.png").apply { writeBytes(byteArrayOf(i.toByte())) }
                        val commitRes = repo.commitOutput(outDir, inputs[i], temp)
                        assertTrue("concurrent commit failed at $i: ${commitRes.exceptionOrNull()}", commitRes.isSuccess)
                        // Interleave UI backup checks on the same parent directory.
                        assertFalse(repo.hasBackup(inputs[i]))
                        assertTrue(repo.isOutputReady(outDir, inputs[i]))
                    }
                }
                executor.invokeAll(tasks).forEach { it.get() }
            }
        } finally {
            executor.shutdownNow()
        }

        assertEquals(1, provider.queryCountFor(dirId))
    }

    @Test
    fun benchmarkSafBatchWorkflow500Images() {
        val count = 500
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)

        // 1. Planning (isOutputReady) on 500 images where 250 outputs already exist
        val planDirId = "primary:bench_plan"
        provider.ensureDirectory(planDirId)
        val planDirUri = dirUri(planDirId)
        for (i in 0 until count / 2) {
            provider.addFile(planDirId, "img_%04d.png".format(i), "image/png", byteArrayOf(1, 2, 3))
        }
        val planInputs = (0 until count).map { i ->
            ResolvedImageInput(
                uri = Uri.parse("file:///tmp/img_%04d.png".format(i)),
                displayName = "img_%04d.png".format(i)
            )
        }
        val planOutDir = BatchOutputDirectory(
            batchId = "bench_plan",
            displayPath = planDirUri.toString(),
            outputDirectoryUri = planDirUri.toString(),
            overwriteOriginal = false
        )

        provider.resetCounters()
        val planStartNs = System.nanoTime()
        var readyCount = 0
        repo.beginDirectoryIndexScope().use {
            for (input in planInputs) {
                if (repo.isOutputReady(planOutDir, input)) {
                    readyCount++
                }
            }
        }
        val planElapsedMs = (System.nanoTime() - planStartNs) / 1_000_000.0
        val planQueries = provider.directoryQueryCount.get()
        val planRows = provider.cursorRowReadCount.get()
        assertEquals(count / 2, readyCount)
        assertEquals(1, planQueries)

        // 2. Output commit (commitToContentUri) for 500 images into an empty SAF output folder
        val commitDirId = "primary:bench_commit"
        provider.ensureDirectory(commitDirId)
        val commitDirUri = dirUri(commitDirId)
        val commitOutDir = BatchOutputDirectory(
            batchId = "bench_commit",
            displayPath = commitDirUri.toString(),
            outputDirectoryUri = commitDirUri.toString(),
            overwriteOriginal = false
        )
        val payload = ByteArray(64) { 0x2A }
        val commitTempFiles = (0 until count).map { i ->
            File(tempFolder.root, "commit_%04d.png".format(i)).apply { writeBytes(payload) }
        }

        provider.resetCounters()
        val commitStartNs = System.nanoTime()
        repo.beginDirectoryIndexScope().use {
            for (i in 0 until count) {
                val result = repo.commitOutput(commitOutDir, planInputs[i], commitTempFiles[i])
                assertTrue("commitOutput failed at $i: ${result.exceptionOrNull()}", result.isSuccess)
            }
        }
        val commitElapsedMs = (System.nanoTime() - commitStartNs) / 1_000_000.0
        val commitQueries = provider.directoryQueryCount.get()
        val commitRows = provider.cursorRowReadCount.get()
        assertEquals(1, commitQueries)

        // 3. Overwrite backup (backupOriginalInput) for 500 SAF images
        val overwriteDirId = "primary:bench_overwrite"
        provider.ensureDirectory(overwriteDirId)
        val overwriteTreeUri = DocumentsContract.buildTreeDocumentUri(AUTHORITY, overwriteDirId)
        val overwriteInputs = (0 until count).map { i ->
            val name = "photo_%04d.jpg".format(i)
            val docId = provider.addFile(overwriteDirId, name, "image/jpeg", byteArrayOf(7, 8, 9))
            ResolvedImageInput(
                uri = DocumentsContract.buildDocumentUriUsingTree(overwriteTreeUri, docId),
                displayName = name
            )
        }
        val overwriteOutDir = BatchOutputDirectory(
            batchId = "bench_overwrite",
            displayPath = overwriteTreeUri.toString(),
            outputDirectoryUri = overwriteTreeUri.toString(),
            overwriteOriginal = true,
            backupOriginal = true
        )
        val overwriteTempFiles = (0 until count).map { i ->
            File(tempFolder.root, "ow_%04d.jpg".format(i)).apply { writeBytes(payload) }
        }

        provider.resetCounters()
        val backupStartNs = System.nanoTime()
        repo.beginDirectoryIndexScope().use {
            for (i in 0 until count) {
                val result = repo.commitOutput(overwriteOutDir, overwriteInputs[i], overwriteTempFiles[i])
                assertTrue("overwrite commit failed at $i: ${result.exceptionOrNull()}", result.isSuccess)
            }
        }
        val backupElapsedMs = (System.nanoTime() - backupStartNs) / 1_000_000.0
        val backupQueries = provider.directoryQueryCount.get()
        val backupRows = provider.cursorRowReadCount.get()
        assertEquals(2, backupQueries)

        // 4. Backup restore (restoreBackup) for 500 SAF images in a fresh scope
        provider.resetCounters()
        val restoreStartNs = System.nanoTime()
        repo.beginDirectoryIndexScope().use {
            for (i in 0 until count) {
                val result = repo.restoreBackup(overwriteInputs[i])
                assertTrue("restoreBackup failed at $i: ${result.exceptionOrNull()}", result.isSuccess)
            }
        }
        val restoreElapsedMs = (System.nanoTime() - restoreStartNs) / 1_000_000.0
        val restoreQueries = provider.directoryQueryCount.get()
        val restoreRows = provider.cursorRowReadCount.get()
        assertEquals(2, restoreQueries)

        println(
            """
            |=== SAF N=$count BENCHMARK ===
            |planning (isOutputReady):      queries=$planQueries, cursorRows=$planRows, elapsedMs=${"%.2f".format(planElapsedMs)}
            |commit (commitToContentUri):   queries=$commitQueries, cursorRows=$commitRows, elapsedMs=${"%.2f".format(commitElapsedMs)}
            |backup (backupOriginalInput):  queries=$backupQueries, cursorRows=$backupRows, elapsedMs=${"%.2f".format(backupElapsedMs)}
            |restore (restoreBackup):       queries=$restoreQueries, cursorRows=$restoreRows, elapsedMs=${"%.2f".format(restoreElapsedMs)}
            """.trimMargin()
        )
    }

    @Test
    fun firstReadyOutputPairShortCircuitsLazilyAndReadyOutputUrisPreservesDistinctOrder() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)

        // Overwrite branch: two SAF folders; first input has a backup in dir1, second is in dir2.
        // firstReadyOutputPair must short-circuit on input 0 without querying dir2 at all.
        val dir1 = "primary:lazy_dir1"
        val dir2 = "primary:lazy_dir2"
        provider.ensureDirectory(dir1)
        provider.ensureDirectory(dir2)
        val tree1 = DocumentsContract.buildTreeDocumentUri(AUTHORITY, dir1)
        val tree2 = DocumentsContract.buildTreeDocumentUri(AUTHORITY, dir2)
        val orig1 = provider.addFile(dir1, "a.png", "image/png", byteArrayOf(1))
        val orig2 = provider.addFile(dir2, "b.png", "image/png", byteArrayOf(2))
        val bak1Dir = provider.addSubDirectory(dir1, ".bak")
        val bak2Dir = provider.addSubDirectory(dir2, ".bak")
        val bak1Doc = provider.addFile(bak1Dir, "a.png", "image/png", byteArrayOf(9))
        val bak2Doc = provider.addFile(bak2Dir, "b.png", "image/png", byteArrayOf(8))

        val input1 = ResolvedImageInput(
            uri = DocumentsContract.buildDocumentUriUsingTree(tree1, orig1),
            displayName = "a.png"
        )
        val input2 = ResolvedImageInput(
            uri = DocumentsContract.buildDocumentUriUsingTree(tree2, orig2),
            displayName = "b.png"
        )
        val overwriteOutDir = BatchOutputDirectory(
            batchId = "lazy_overwrite",
            displayPath = tree1.toString(),
            outputDirectoryUri = tree1.toString(),
            overwriteOriginal = true,
            backupOriginal = true
        )

        provider.resetCounters()
        val firstPair = repo.firstReadyOutputPair(overwriteOutDir, listOf(input1, input2))
        assertEquals(
            ReadyOutputPair(
                inputUri = DocumentsContract.buildDocumentUriUsingTree(tree1, bak1Doc).toString(),
                outputUri = input1.uri.toString()
            ),
            firstPair
        )
        assertEquals(1, provider.queryCountFor(dir1))
        assertEquals(1, provider.queryCountFor(bak1Dir))
        assertEquals(0, provider.queryCountFor(dir2))
        assertEquals(0, provider.queryCountFor(bak2Dir))

        // Distinct ordering across duplicate inputs in overwrite branch
        val overwritePairs = repo.readyOutputPairs(overwriteOutDir, listOf(input1, input1, input2))
        assertEquals(
            listOf(
                ReadyOutputPair(
                    inputUri = DocumentsContract.buildDocumentUriUsingTree(tree1, bak1Doc).toString(),
                    outputUri = input1.uri.toString()
                ),
                ReadyOutputPair(
                    inputUri = DocumentsContract.buildDocumentUriUsingTree(tree2, bak2Doc).toString(),
                    outputUri = input2.uri.toString()
                )
            ),
            overwritePairs
        )
        assertEquals(
            listOf(input1.uri.toString(), input2.uri.toString()),
            repo.readyOutputUris(overwriteOutDir, listOf(input1, input1, input2))
        )

        // SAF output branch: distinct ordering and firstReadyOutputPair consistency
        val safOutDirId = "primary:ready_saf"
        provider.ensureDirectory(safOutDirId)
        val safOutDirUri = dirUri(safOutDirId)
        val outA = provider.addFile(safOutDirId, "a.png", "image/png", byteArrayOf(1))
        val outB = provider.addFile(safOutDirId, "b.png", "image/png", byteArrayOf(2))
        val safOutDir = BatchOutputDirectory(
            batchId = "ready_saf",
            displayPath = safOutDirUri.toString(),
            outputDirectoryUri = safOutDirUri.toString(),
            overwriteOriginal = false
        )
        val safInputs = listOf(
            ResolvedImageInput(uri = Uri.parse("file:///tmp/1/a.png"), displayName = "a.png"),
            ResolvedImageInput(uri = Uri.parse("file:///tmp/2/a.png"), displayName = "a.png"),
            ResolvedImageInput(uri = Uri.parse("file:///tmp/1/missing.png"), displayName = "missing.png"),
            ResolvedImageInput(uri = Uri.parse("file:///tmp/1/b.png"), displayName = "b.png")
        )
        val expectedOutAUri = DocumentsContract.buildDocumentUriUsingTree(safOutDirUri, outA).toString()
        val expectedOutBUri = DocumentsContract.buildDocumentUriUsingTree(safOutDirUri, outB).toString()

        assertEquals(
            ReadyOutputPair(inputUri = "file:///tmp/1/a.png", outputUri = expectedOutAUri),
            repo.firstReadyOutputPair(safOutDir, safInputs)
        )
        assertEquals(
            listOf(expectedOutAUri, expectedOutBUri),
            repo.readyOutputUris(safOutDir, safInputs)
        )
    }

    @Test
    fun prepareOutputDirectoryCoversAllFourBranchesWithConsistentBatchFields() {
        val app = RuntimeEnvironment.getApplication()
        val repo = BatchOutputRepository(app)

        val prefDirId = "primary:pref_root"
        provider.ensureDirectory(prefDirId)
        val prefTreeUri = DocumentsContract.buildTreeDocumentUri(AUTHORITY, prefDirId)
        val resumeUri = dirUri(prefDirId).toString()

        // 1. resumeOutputDirectoryUri branch
        val fromResumeUri = repo.prepareOutputDirectory(
            source = "file:///tmp/sample.png",
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = true,
            processNestedFolders = false,
            resumeOutputDirectory = "Custom Display",
            resumeOutputDirectoryUri = resumeUri,
            resumeOverwriteOriginal = true,
            resumeBackupOriginal = false
        )
        assertEquals("Custom Display", fromResumeUri.displayPath)
        assertEquals(resumeUri, fromResumeUri.outputDirectoryUri)
        assertNull(fromResumeUri.internalDirectory)
        assertTrue(fromResumeUri.overwriteOriginal)
        assertFalse(fromResumeUri.backupOriginal)
        assertFalse(fromResumeUri.processNestedFolders)

        // 2. resumeOutputDirectory content:// branch
        val fromResumeContentDir = repo.prepareOutputDirectory(
            source = "file:///tmp/sample.png",
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = true,
            backupOriginal = true,
            processNestedFolders = true,
            resumeOutputDirectory = resumeUri,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertEquals(fromResumeUri.batchId, fromResumeContentDir.batchId)
        assertEquals(resumeUri, fromResumeContentDir.displayPath)
        assertEquals(resumeUri, fromResumeContentDir.outputDirectoryUri)
        assertNull(fromResumeContentDir.internalDirectory)
        assertTrue(fromResumeContentDir.overwriteOriginal)
        assertTrue(fromResumeContentDir.backupOriginal)
        assertTrue(fromResumeContentDir.processNestedFolders)

        // 3. preferredTreeUri branch
        val fromPreferredTree = repo.prepareOutputDirectory(
            source = "file:///tmp/sample.png",
            modelName = "realesrgan",
            preferredTreeUri = prefTreeUri.toString(),
            overwriteOriginal = false,
            backupOriginal = true,
            processNestedFolders = false,
            resumeOutputDirectory = null,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        val expectedRootDocUri = DocumentsContract.buildDocumentUriUsingTree(prefTreeUri, prefDirId).toString()
        assertEquals(fromResumeUri.batchId, fromPreferredTree.batchId)
        assertEquals(expectedRootDocUri, fromPreferredTree.displayPath)
        assertEquals(expectedRootDocUri, fromPreferredTree.outputDirectoryUri)
        assertNull(fromPreferredTree.internalDirectory)
        assertFalse(fromPreferredTree.overwriteOriginal)
        assertFalse(fromPreferredTree.backupOriginal)
        assertFalse(fromPreferredTree.processNestedFolders)

        // 4. internalDirectory fallback branch
        val fallbackDir = File(tempFolder.root, "prepared_internal")
        val fromInternalFallback = repo.prepareOutputDirectory(
            source = "file:///tmp/sample.png",
            modelName = "realesrgan",
            preferredTreeUri = null,
            overwriteOriginal = false,
            backupOriginal = true,
            processNestedFolders = true,
            resumeOutputDirectory = fallbackDir.absolutePath,
            resumeOutputDirectoryUri = null,
            resumeOverwriteOriginal = null,
            resumeBackupOriginal = null
        )
        assertEquals(fromResumeUri.batchId, fromInternalFallback.batchId)
        assertEquals(fallbackDir.absolutePath, fromInternalFallback.displayPath)
        assertNull(fromInternalFallback.outputDirectoryUri)
        assertEquals(fallbackDir, fromInternalFallback.internalDirectory)
        assertTrue(fallbackDir.exists())
        assertFalse(fromInternalFallback.overwriteOriginal)
        assertFalse(fromInternalFallback.backupOriginal)
        assertTrue(fromInternalFallback.processNestedFolders)
    }

    @Test
    fun safDirectoryIndexRecordCreatedAndDeletedIgnoreExpiredEntriesWithoutThrowing() {
        val app = RuntimeEnvironment.getApplication()
        var nowMs = 1_000L
        val repo = BatchOutputRepository(
            context = app,
            clockMs = { nowMs },
            maxCachedDirectories = 4,
            cacheIdleTtlMs = 2_000L
        )

        val dirId = "primary:ttl_record"
        provider.ensureDirectory(dirId)
        val parentUri = dirUri(dirId)
        val outDir = BatchOutputDirectory(
            batchId = "ttl_record",
            displayPath = parentUri.toString(),
            outputDirectoryUri = parentUri.toString(),
            overwriteOriginal = false
        )
        val input = ResolvedImageInput(uri = Uri.parse("file:///tmp/new.png"), displayName = "new.png")

        // Warm cache at t=1000.
        assertFalse(repo.isOutputReady(outDir, input))
        assertEquals(1, provider.queryCountFor(dirId))

        // Expire entry (t=5000 > 1000 + 2000), then commitOutput (triggers getOrLoad + createAndRecordChildDocument).
        nowMs = 5_000L
        val tempFile = File(tempFolder.root, "ttl_new.png").apply { writeBytes(byteArrayOf(7, 8)) }
        val commitRes = repo.commitOutput(outDir, input, tempFile)
        assertTrue(commitRes.isSuccess)
        assertEquals(2, provider.queryCountFor(dirId))

        // Immediately within TTL, isOutputReady sees the recorded child without re-querying SAF.
        assertTrue(repo.isOutputReady(outDir, input))
        assertEquals(2, provider.queryCountFor(dirId))
    }

    private fun dirUri(documentId: String): Uri {
        val treeUri = DocumentsContract.buildTreeDocumentUri(AUTHORITY, documentId)
        return DocumentsContract.buildDocumentUriUsingTree(treeUri, documentId)
    }

    /**
     * In-memory SAF DocumentsProvider test double backed by real temp files for streams,
     * with atomic counters for directory queries and cursor row reads.
     */
    internal class CountingSafProvider(
        private val authority: String,
        private val storageDir: File
    ) : ContentProvider() {

        data class Node(
            val documentId: String,
            val parentId: String?,
            val displayName: String,
            val mimeType: String,
            val lastModifiedMs: Long,
            val backingFile: File?
        ) {
            val isDirectory: Boolean get() = mimeType == DocumentsContract.Document.MIME_TYPE_DIR
        }

        private val lock = Any()
        private val nodesById = LinkedHashMap<String, Node>()
        private val childrenByParent = LinkedHashMap<String, MutableList<String>>()
        private val fileSeq = AtomicInteger(0)

        val directoryQueryCount = AtomicInteger(0)
        val cursorRowReadCount = AtomicLong(0)
        val queriesByParentId = ConcurrentHashMap<String, AtomicInteger>()

        fun resetCounters() {
            directoryQueryCount.set(0)
            cursorRowReadCount.set(0)
            queriesByParentId.clear()
        }

        fun queryCountFor(parentId: String): Int = queriesByParentId[parentId]?.get() ?: 0

        fun ensureDirectory(documentId: String, displayName: String = documentId.substringAfterLast('/')): String {
            synchronized(lock) {
                if (nodesById.containsKey(documentId)) return documentId
                val parentId = deriveParentId(documentId)
                nodesById[documentId] = Node(
                    documentId = documentId,
                    parentId = parentId,
                    displayName = displayName,
                    mimeType = DocumentsContract.Document.MIME_TYPE_DIR,
                    lastModifiedMs = System.currentTimeMillis(),
                    backingFile = null
                )
                childrenByParent.getOrPut(documentId) { mutableListOf() }
                if (parentId != null && nodesById.containsKey(parentId)) {
                    childrenByParent.getOrPut(parentId) { mutableListOf() }.add(documentId)
                }
                return documentId
            }
        }

        fun addFile(
            parentId: String,
            displayName: String,
            mimeType: String,
            bytes: ByteArray = ByteArray(0),
            lastModifiedMs: Long = System.currentTimeMillis()
        ): String {
            synchronized(lock) {
                val docId = childDocumentId(parentId, displayName)
                val backing = File(storageDir, "f_${fileSeq.incrementAndGet()}.bin").apply {
                    writeBytes(bytes)
                }
                nodesById[docId] = Node(
                    documentId = docId,
                    parentId = parentId,
                    displayName = displayName,
                    mimeType = mimeType,
                    lastModifiedMs = lastModifiedMs,
                    backingFile = backing
                )
                val list = childrenByParent.getOrPut(parentId) { mutableListOf() }
                if (!list.contains(docId)) {
                    list.add(docId)
                }
                return docId
            }
        }

        fun addSubDirectory(
            parentId: String,
            displayName: String,
            lastModifiedMs: Long = System.currentTimeMillis()
        ): String {
            synchronized(lock) {
                val docId = childDocumentId(parentId, displayName)
                nodesById[docId] = Node(
                    documentId = docId,
                    parentId = parentId,
                    displayName = displayName,
                    mimeType = DocumentsContract.Document.MIME_TYPE_DIR,
                    lastModifiedMs = lastModifiedMs,
                    backingFile = null
                )
                childrenByParent.getOrPut(docId) { mutableListOf() }
                val list = childrenByParent.getOrPut(parentId) { mutableListOf() }
                if (!list.contains(docId)) {
                    list.add(docId)
                }
                return docId
            }
        }

        fun deleteExternal(documentId: String) {
            synchronized(lock) {
                val node = nodesById.remove(documentId) ?: return
                node.parentId?.let { parentId ->
                    childrenByParent[parentId]?.remove(documentId)
                }
                childrenByParent.remove(documentId)
                node.backingFile?.delete()
            }
        }

        fun readFileBytes(documentId: String): ByteArray? {
            synchronized(lock) {
                return nodesById[documentId]?.backingFile?.takeIf { it.exists() }?.readBytes()
            }
        }

        fun hasNode(documentId: String): Boolean = synchronized(lock) { nodesById.containsKey(documentId) }

        override fun onCreate(): Boolean = true

        override fun query(
            uri: Uri,
            projection: Array<out String>?,
            selection: String?,
            selectionArgs: Array<out String>?,
            sortOrder: String?
        ): Cursor? {
            val segments = uri.pathSegments
            val childrenIdx = segments.indexOf("children")
            if (childrenIdx > 0) {
                val parentId = segments[childrenIdx - 1]
                directoryQueryCount.incrementAndGet()
                queriesByParentId.computeIfAbsent(parentId) { AtomicInteger(0) }.incrementAndGet()

                val cols = projection ?: arrayOf(
                    DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                    DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                    DocumentsContract.Document.COLUMN_MIME_TYPE,
                    DocumentsContract.Document.COLUMN_LAST_MODIFIED
                )
                val snapshot = synchronized(lock) {
                    if (!nodesById.containsKey(parentId)) {
                        return null
                    }
                    childrenByParent[parentId].orEmpty().mapNotNull { nodesById[it] }
                }
                val cursor = MatrixCursor(cols)
                for (node in snapshot) {
                    val row = Array<Any?>(cols.size) { idx ->
                        when (cols[idx]) {
                            DocumentsContract.Document.COLUMN_DOCUMENT_ID -> node.documentId
                            DocumentsContract.Document.COLUMN_DISPLAY_NAME -> node.displayName
                            DocumentsContract.Document.COLUMN_MIME_TYPE -> node.mimeType
                            DocumentsContract.Document.COLUMN_LAST_MODIFIED -> node.lastModifiedMs
                            else -> null
                        }
                    }
                    cursor.addRow(row)
                }
                return CountingCursorWrapper(cursor, cursorRowReadCount)
            }
            return null
        }

        override fun call(method: String, arg: String?, extras: Bundle?): Bundle? {
            return when (method) {
                "android:createDocument" -> {
                    val parentUri = extras?.let { BundleCompat.getParcelable(it, "uri", Uri::class.java) }
                        ?: throw IllegalArgumentException("Missing parent uri")
                    val parentId = DocumentsContract.getDocumentId(parentUri)
                    val mimeType = extras.getString(DocumentsContract.Document.COLUMN_MIME_TYPE)
                        ?: "application/octet-stream"
                    val displayName = extras.getString(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
                        ?: throw IllegalArgumentException("Missing display name")

                    val createdId = synchronized(lock) {
                        if (!nodesById.containsKey(parentId)) {
                            throw FileNotFoundException("Parent does not exist: $parentId")
                        }
                        val existingChildren = childrenByParent[parentId].orEmpty().mapNotNull { nodesById[it] }
                        if (existingChildren.any { it.displayName == displayName }) {
                            throw IllegalStateException("EEXIST: Document already exists: $displayName")
                        }
                        if (mimeType == DocumentsContract.Document.MIME_TYPE_DIR) {
                            addSubDirectory(parentId, displayName)
                        } else {
                            addFile(parentId, displayName, mimeType)
                        }
                    }
                    val createdUri = DocumentsContract.buildDocumentUriUsingTree(parentUri, createdId)
                    Bundle().apply { putParcelable("uri", createdUri) }
                }
                "android:deleteDocument" -> {
                    val docUri = extras?.let { BundleCompat.getParcelable(it, "uri", Uri::class.java) }
                        ?: throw IllegalArgumentException("Missing document uri")
                    val docId = DocumentsContract.getDocumentId(docUri)
                    synchronized(lock) {
                        if (!nodesById.containsKey(docId)) {
                            throw FileNotFoundException("Document does not exist: $docId")
                        }
                        deleteExternal(docId)
                    }
                    Bundle()
                }
                else -> super.call(method, arg, extras)
            }
        }

        override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
            val docId = DocumentsContract.getDocumentId(uri)
            val file = synchronized(lock) {
                val node = nodesById[docId]
                    ?: throw FileNotFoundException("Document not found: $docId")
                node.backingFile ?: throw FileNotFoundException("Document is a directory: $docId")
            }
            val pfdMode = ParcelFileDescriptor.parseMode(mode)
            return ParcelFileDescriptor.open(file, pfdMode)
        }

        override fun getType(uri: Uri): String? {
            val docId = runCatching { DocumentsContract.getDocumentId(uri) }.getOrNull() ?: return null
            return synchronized(lock) { nodesById[docId]?.mimeType }
        }

        override fun insert(uri: Uri, values: ContentValues?): Uri? = null
        override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
        override fun update(uri: Uri, values: ContentValues?, selection: String?, selectionArgs: Array<out String>?): Int = 0

        private fun childDocumentId(parentId: String, displayName: String): String {
            return if (parentId.endsWith(':')) "$parentId$displayName" else "$parentId/$displayName"
        }

        private fun deriveParentId(documentId: String): String? {
            if (!documentId.contains(':')) return null
            val root = documentId.substringBefore(':')
            val path = documentId.substringAfter(':')
            if (path.isEmpty()) return null
            return if (!path.contains('/')) "$root:" else "$root:${path.substringBeforeLast('/')}"
        }
    }

    private class CountingCursorWrapper(
        delegate: Cursor,
        private val rowReadCounter: AtomicLong
    ) : CursorWrapper(delegate) {
        override fun moveToNext(): Boolean {
            val moved = super.moveToNext()
            if (moved) {
                rowReadCounter.incrementAndGet()
            }
            return moved
        }
    }

    companion object {
        private const val AUTHORITY = "io.upix.test.saf"
    }
}
