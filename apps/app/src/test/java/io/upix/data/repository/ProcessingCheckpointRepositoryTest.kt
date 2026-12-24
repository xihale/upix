package io.upix.data.repository

import android.content.Context
import io.upix.data.model.LogLevel
import java.io.File
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment

@RunWith(RobolectricTestRunner::class)
class ProcessingCheckpointRepositoryTest {
    private lateinit var context: Context
    private lateinit var checkpointFile: File
    private lateinit var stagingFile: File
    private lateinit var backupFile: File
    private lateinit var journalFile: File
    private lateinit var logRepository: LogRepository
    private lateinit var repository: ProcessingCheckpointRepository

    @Before
    fun setUp() {
        context = RuntimeEnvironment.getApplication()
        checkpointFile = File(context.filesDir, CHECKPOINT_FILE_NAME)
        stagingFile = File(context.filesDir, "$CHECKPOINT_FILE_NAME.new")
        backupFile = File(context.filesDir, "$CHECKPOINT_FILE_NAME.bak")
        journalFile = File(context.filesDir, CHECKPOINT_JOURNAL_FILE_NAME)
        checkpointFile.delete()
        stagingFile.deleteRecursively()
        backupFile.delete()
        journalFile.delete()
        logRepository = LogRepository()
        repository = ProcessingCheckpointRepository(context, logRepository, Dispatchers.Unconfined)
    }

    @After
    fun tearDown() {
        checkpointFile.delete()
        stagingFile.deleteRecursively()
        backupFile.delete()
        journalFile.delete()
    }

    @Test
    fun queueIdentityRoundTripsAndLegacyCheckpointDefaultsToNull() = runBlocking {
        val queuedCheckpoint = checkpoint(queueItemId = "queue-row-7")
        repository.persistCheckpoint(queuedCheckpoint)
        assertEquals("queue-row-7", repository.loadCheckpoint()?.queueItemId)

        checkpointFile.writeText(
            """{"taskId":"legacy-task","source":"content://source/a","modelName":"model","distributedMode":false,"totalItems":1,"completedItems":0,"outputDirectory":"/out","createdAtEpochMs":1,"updatedAtEpochMs":2}"""
        )
        assertFalse(journalFile.exists())
        val legacy = repository.loadCheckpoint()
        assertNotNull(legacy)
        assertEquals("legacy-task", legacy?.taskId)
        assertNull(legacy?.queueItemId)
    }

    @Test
    fun failedCheckpointWriteKeepsDiskAndObservableCheckpointUnchanged() = runBlocking {
        val original = checkpoint(queueItemId = null)
        repository.persistCheckpoint(original)
        val committedPayload = checkpointFile.readText()
        assertTrue(stagingFile.mkdir())

        val failure = runCatching {
            repository.persistCheckpoint(original.copy(taskId = "replacement-task"))
        }.exceptionOrNull()

        assertTrue(failure != null)
        assertEquals(committedPayload, checkpointFile.readText())
        assertEquals(original, repository.checkpoint.value)
    }

    @Test
    fun clearingCheckpointRemovesPrimaryJournalAndRecoveryFiles() = runBlocking {
        repository.persistCheckpoint(checkpoint(queueItemId = "queue-row"))
        repository.appendCheckpointDelta(
            ProcessingCheckpointDelta(
                taskId = "task-1",
                completedUris = listOf("content://images/1.jpg"),
                updatedAtEpochMs = 10L
            )
        )
        assertTrue(journalFile.exists())
        backupFile.writeText("stale backup")
        stagingFile.writeText("stale staging")

        repository.clearCheckpoint()

        assertNull(repository.checkpoint.value)
        assertFalse(journalFile.exists())
        assertFalse(checkpointFile.exists())
        assertFalse(backupFile.exists())
        assertFalse(stagingFile.exists())
    }

    @Test
    fun journalReplaysCompletionsAndFailuresAcrossReload() = runBlocking {
        val base = checkpoint(
            queueItemId = "queue-1",
            totalItems = 4,
            completedItems = 0,
            pendingItems = listOf(
                ProcessingPendingItem("content://images/a.jpg", "a.jpg", attempts = 0),
                ProcessingPendingItem("content://images/b.jpg", "b.jpg", attempts = 0),
                ProcessingPendingItem("content://images/c.jpg", "c.jpg", attempts = 0),
                ProcessingPendingItem("content://images/d.jpg", "d.jpg", attempts = 0)
            )
        )
        repository.persistCheckpoint(base)
        repository.appendCheckpointDelta(
            ProcessingCheckpointDelta(
                taskId = "task-1",
                completedUris = listOf("content://images/a.jpg"),
                updatedAtEpochMs = 10L
            )
        )
        repository.appendCheckpointDelta(
            ProcessingCheckpointDelta(
                taskId = "task-1",
                failedItems = listOf(
                    ProcessingFailureDetail(
                        uri = "content://images/c.jpg",
                        displayName = "c.jpg",
                        errorMessage = "decode failed",
                        attempts = 1
                    )
                ),
                lastErrorMessage = "decode failed",
                updatedAtEpochMs = 20L
            )
        )
        repository.appendCheckpointDelta(
            ProcessingCheckpointDelta(
                taskId = "task-1",
                completedUris = listOf("content://images/b.jpg"),
                failedItems = listOf(
                    ProcessingFailureDetail(
                        uri = "content://images/d.jpg",
                        displayName = "d.jpg",
                        errorMessage = "disk full",
                        attempts = 2
                    )
                ),
                lastErrorMessage = "disk full",
                updatedAtEpochMs = 30L
            )
        )

        val reloadedRepo = ProcessingCheckpointRepository(context, LogRepository(), Dispatchers.Unconfined)
        val merged = reloadedRepo.loadCheckpoint()

        assertNotNull(merged)
        assertEquals(2, merged?.completedItems)
        assertEquals(30L, merged?.updatedAtEpochMs)
        assertEquals("disk full", merged?.lastErrorMessage)
        assertEquals(
            listOf(
                ProcessingPendingItem("content://images/c.jpg", "c.jpg", attempts = 1),
                ProcessingPendingItem("content://images/d.jpg", "d.jpg", attempts = 2)
            ),
            merged?.pendingItems
        )
        assertEquals(
            listOf(
                ProcessingFailureDetail("content://images/c.jpg", "c.jpg", "decode failed", attempts = 1),
                ProcessingFailureDetail("content://images/d.jpg", "d.jpg", "disk full", attempts = 2)
            ),
            merged?.failureDetails
        )
    }

    @Test
    fun truncatedTrailingJournalLineIsSkippedWithWarning() = runBlocking {
        val base = checkpoint(
            queueItemId = null,
            totalItems = 2,
            completedItems = 0,
            pendingItems = listOf(
                ProcessingPendingItem("content://images/1.jpg", "1.jpg", attempts = 0),
                ProcessingPendingItem("content://images/2.jpg", "2.jpg", attempts = 0)
            )
        )
        repository.persistCheckpoint(base)
        repository.appendCheckpointDelta(
            ProcessingCheckpointDelta(
                taskId = "task-1",
                completedUris = listOf("content://images/1.jpg"),
                updatedAtEpochMs = 15L
            )
        )
        // Simulate power loss mid-write on the trailing journal line.
        journalFile.appendText("""{"taskId":"task-1","completedUris":["content://images/2.jp""")

        val loaded = repository.loadCheckpoint()

        assertNotNull(loaded)
        assertEquals(1, loaded?.completedItems)
        assertEquals(listOf("content://images/2.jpg"), loaded?.pendingItems?.map { it.uri })
        assertTrue(
            logRepository.logs.value.any { entry ->
                entry.level == LogLevel.WARNING && entry.message.contains("journal line 2")
            }
        )
    }

    @Test
    fun replayIsIdempotentAfterBaseRewriteAndIgnoresMismatchedTaskId() = runBlocking {
        val rewrittenBase = checkpoint(
            queueItemId = null,
            totalItems = 3,
            completedItems = 1,
            updatedAtEpochMs = 50L,
            lastErrorMessage = "newer error",
            pendingItems = listOf(
                ProcessingPendingItem("content://images/2.jpg", "2.jpg", attempts = 2),
                ProcessingPendingItem("content://images/3.jpg", "3.jpg", attempts = 0)
            ),
            failureDetails = listOf(
                ProcessingFailureDetail("content://images/2.jpg", "2.jpg", "newer error", attempts = 2)
            )
        )
        repository.persistCheckpoint(rewrittenBase)
        // Simulate a stale journal left behind after a snapshot swap, plus a foreign taskId.
        repository.appendCheckpointDelta(
            ProcessingCheckpointDelta(
                taskId = "task-1",
                completedUris = listOf("content://images/1.jpg"),
                failedItems = listOf(
                    ProcessingFailureDetail("content://images/1.jpg", "1.jpg", "already done", attempts = 1),
                    ProcessingFailureDetail("content://images/2.jpg", "2.jpg", "older error", attempts = 1)
                ),
                lastErrorMessage = "older error",
                updatedAtEpochMs = 20L
            )
        )
        repository.appendCheckpointDelta(
            ProcessingCheckpointDelta(
                taskId = "other-task",
                completedUris = listOf("content://images/3.jpg"),
                lastErrorMessage = "wrong task error",
                updatedAtEpochMs = 999L
            )
        )

        val loaded = repository.loadCheckpoint()

        assertNotNull(loaded)
        assertEquals(1, loaded?.completedItems)
        assertEquals(50L, loaded?.updatedAtEpochMs)
        assertEquals("newer error", loaded?.lastErrorMessage)
        assertEquals(listOf("content://images/2.jpg", "content://images/3.jpg"), loaded?.pendingItems?.map { it.uri })
        assertEquals(
            listOf(ProcessingFailureDetail("content://images/2.jpg", "2.jpg", "newer error", attempts = 2)),
            loaded?.failureDetails
        )
    }

    @Test
    fun persistCheckpointCompactsAndDeletesJournal() = runBlocking {
        val base = checkpoint(
            queueItemId = null,
            totalItems = 2,
            completedItems = 0,
            pendingItems = listOf(
                ProcessingPendingItem("content://images/1.jpg", "1.jpg", attempts = 0),
                ProcessingPendingItem("content://images/2.jpg", "2.jpg", attempts = 0)
            )
        )
        repository.persistCheckpoint(base)
        repository.appendCheckpointDelta(
            ProcessingCheckpointDelta(
                taskId = "task-1",
                completedUris = listOf("content://images/1.jpg"),
                updatedAtEpochMs = 10L
            )
        )
        assertTrue(journalFile.exists())

        val compacted = base.copy(
            completedItems = 1,
            updatedAtEpochMs = 20L,
            pendingItems = listOf(ProcessingPendingItem("content://images/2.jpg", "2.jpg", attempts = 0))
        )
        repository.persistCheckpoint(compacted)

        assertFalse(journalFile.exists())
        assertEquals(compacted, repository.loadCheckpoint())
    }

    @Test
    fun periodicSyncHandlesAppendCountAndElapsedTimeThresholds() = runBlocking {
        var nowMs = 1_000L
        val timedRepo = ProcessingCheckpointRepository(
            context = context,
            logRepository = logRepository,
            ioDispatcher = Dispatchers.Unconfined,
            clockMs = { nowMs }
        )
        val pending = (1..20).map { idx ->
            ProcessingPendingItem("content://images/$idx.jpg", "$idx.jpg", attempts = 0)
        }
        timedRepo.persistCheckpoint(
            checkpoint(queueItemId = null, totalItems = 20, completedItems = 0, pendingItems = pending)
        )
        // 16 appends trigger the count-based sync; advancing clock by 5s triggers the time-based sync.
        for (idx in 1..17) {
            if (idx == 17) {
                nowMs += ProcessingCheckpointRepository.JOURNAL_SYNC_INTERVAL_MS
            }
            timedRepo.appendCheckpointDelta(
                ProcessingCheckpointDelta(
                    taskId = "task-1",
                    completedUris = listOf("content://images/$idx.jpg"),
                    updatedAtEpochMs = nowMs
                )
            )
        }

        val loaded = timedRepo.loadCheckpoint()
        assertNotNull(loaded)
        assertEquals(17, loaded?.completedItems)
        assertEquals(3, loaded?.pendingItems?.size)
        assertEquals(17, journalFile.readLines().size)
    }

    private fun checkpoint(
        queueItemId: String?,
        totalItems: Int = 1,
        completedItems: Int = 0,
        updatedAtEpochMs: Long = 2L,
        lastErrorMessage: String? = null,
        pendingItems: List<ProcessingPendingItem> = emptyList(),
        failureDetails: List<ProcessingFailureDetail> = emptyList()
    ) = ProcessingCheckpoint(
        taskId = "task-1",
        source = "content://source/a",
        modelName = "model",
        distributedMode = false,
        totalItems = totalItems,
        completedItems = completedItems,
        outputDirectory = "/out",
        createdAtEpochMs = 1L,
        updatedAtEpochMs = updatedAtEpochMs,
        lastErrorMessage = lastErrorMessage,
        pendingItems = pendingItems,
        failureDetails = failureDetails,
        queueItemId = queueItemId
    )

    companion object {
        private const val CHECKPOINT_FILE_NAME = "processing_checkpoint.json"
        private const val CHECKPOINT_JOURNAL_FILE_NAME = "processing_checkpoint.journal"
    }
}
