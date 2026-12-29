package io.upix.data.repository

import android.content.Context
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.util.LinkedHashMap
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.withContext
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json

@Serializable
data class ProcessingPendingItem(
    val uri: String,
    val displayName: String,
    val attempts: Int = 0
)

@Serializable
data class ProcessingFailureDetail(
    val uri: String,
    val displayName: String,
    val errorMessage: String,
    val attempts: Int = 1
)

@Serializable
data class ProcessingCheckpoint(
    val taskId: String,
    val source: String,
    val modelName: String,
    val distributedMode: Boolean,
    val totalItems: Int,
    val completedItems: Int,
    val outputDirectory: String,
    val outputDirectoryUri: String? = null,
    val overwriteOriginal: Boolean = false,
    val backupOriginal: Boolean = true,
    val processNestedFolders: Boolean = true,
    // 断点续跑跟随创建 run 时的跳过开关（旧 checkpoint 缺键时默认 true）。
    val skipSrMarkedInputs: Boolean = true,
    val createdAtEpochMs: Long,
    val updatedAtEpochMs: Long,
    val lastErrorMessage: String? = null,
    val pendingItems: List<ProcessingPendingItem> = emptyList(),
    val failureDetails: List<ProcessingFailureDetail> = emptyList(),
    val queueItemId: String? = null,
    val pausedThermal: Boolean = false
)

@Serializable
data class ProcessingCheckpointDelta(
    val taskId: String,
    val completedUris: List<String> = emptyList(),
    val failedItems: List<ProcessingFailureDetail> = emptyList(),
    val lastErrorMessage: String? = null,
    val updatedAtEpochMs: Long
)

class ProcessingCheckpointRepository(
    context: Context,
    private val logRepository: LogRepository,
    // 可注入 IO 调度器（单测注入 TestDispatcher）
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val clockMs: () -> Long = System::currentTimeMillis
) : ProcessingCheckpointStore {
    private val appContext = context.applicationContext
    private val checkpointFile by lazy {
        AtomicSnapshotFile(File(appContext.filesDir, CHECKPOINT_FILE_NAME))
    }
    private val journalFile by lazy {
        File(appContext.filesDir, CHECKPOINT_JOURNAL_FILE_NAME)
    }
    private val persistenceLock = Any()
    private var unsyncedJournalAppends = 0
    private var lastJournalSyncMs = 0L
    private val _checkpoint = MutableStateFlow<ProcessingCheckpoint?>(null)
    override val checkpoint: StateFlow<ProcessingCheckpoint?> = _checkpoint.asStateFlow()

    // Tolerant config: unknown/missing keys decode to defaults so older cache
    // files stay readable; nullables are omitted on write like the old format.
    private val json by lazy {
        Json {
            ignoreUnknownKeys = true
            explicitNulls = false
        }
    }

    override suspend fun persistCheckpoint(checkpoint: ProcessingCheckpoint) {
        withContext(ioDispatcher) {
            val coroutineContext = currentCoroutineContext()
            synchronized(persistenceLock) {
                coroutineContext.ensureActive()
                try {
                    checkpointFile.writeText(json.encodeToString(ProcessingCheckpoint.serializer(), checkpoint))
                    if (journalFile.exists() && !journalFile.delete()) {
                        logRepository.warning(
                            "ProcessingCheckpointRepository",
                            "Failed to delete compacted checkpoint journal: ${journalFile.name}"
                        )
                    }
                    unsyncedJournalAppends = 0
                    lastJournalSyncMs = clockMs()
                    _checkpoint.value = checkpoint
                } catch (exception: Exception) {
                    logRepository.error("ProcessingCheckpointRepository", "Failed to save checkpoint: ${exception.message}")
                    throw exception
                }
            }
        }
    }

    override suspend fun appendCheckpointDelta(delta: ProcessingCheckpointDelta) {
        withContext(ioDispatcher) {
            val coroutineContext = currentCoroutineContext()
            synchronized(persistenceLock) {
                coroutineContext.ensureActive()
                try {
                    val line = json.encodeToString(ProcessingCheckpointDelta.serializer(), delta) + "\n"
                    val now = clockMs()
                    if (unsyncedJournalAppends == 0 && lastJournalSyncMs == 0L) {
                        lastJournalSyncMs = now
                    }
                    val nextUnsynced = unsyncedJournalAppends + 1
                    val shouldSync = nextUnsynced >= JOURNAL_SYNC_INTERVAL_APPENDS ||
                        (now - lastJournalSyncMs) >= JOURNAL_SYNC_INTERVAL_MS
                    FileOutputStream(journalFile, true).use { stream ->
                        stream.write(line.toByteArray(Charsets.UTF_8))
                        if (shouldSync) {
                            stream.fd.sync()
                        }
                    }
                    if (shouldSync) {
                        unsyncedJournalAppends = 0
                        lastJournalSyncMs = now
                    } else {
                        unsyncedJournalAppends = nextUnsynced
                    }
                } catch (exception: Exception) {
                    logRepository.error(
                        "ProcessingCheckpointRepository",
                        "Failed to append checkpoint delta: ${exception.message}"
                    )
                    throw exception
                }
            }
        }
    }

    override suspend fun loadCheckpoint(): ProcessingCheckpoint? = withContext(ioDispatcher) {
        val coroutineContext = currentCoroutineContext()
        synchronized(persistenceLock) {
            coroutineContext.ensureActive()
            val loadedCheckpoint = try {
                loadCheckpointFromDisk()
            } catch (exception: Exception) {
                logRepository.error(
                    "ProcessingCheckpointRepository",
                    "Failed to load checkpoint: ${exception.message}"
                )
                return@synchronized _checkpoint.value
            }
            _checkpoint.value = loadedCheckpoint
            loadedCheckpoint
        }
    }

    override suspend fun clearCheckpoint() {
        withContext(ioDispatcher) {
            val coroutineContext = currentCoroutineContext()
            synchronized(persistenceLock) {
                coroutineContext.ensureActive()
                try {
                    if (journalFile.exists() && !journalFile.delete()) {
                        throw IOException("Failed to delete ${journalFile.name}")
                    }
                    unsyncedJournalAppends = 0
                    lastJournalSyncMs = 0L
                    checkpointFile.delete()
                    _checkpoint.value = null
                } catch (exception: Exception) {
                    logRepository.error("ProcessingCheckpointRepository", "Failed to clear checkpoint: ${exception.message}")
                    throw exception
                }
            }
        }
    }

    private fun loadCheckpointFromDisk(): ProcessingCheckpoint? {
        val payload = checkpointFile.readText() ?: return null
        val base = json.decodeFromString(ProcessingCheckpoint.serializer(), payload)
        if (!journalFile.exists()) {
            return base
        }
        val deltas = readJournalDeltas()
        return applyDeltas(base, deltas)
    }

    private fun readJournalDeltas(): List<ProcessingCheckpointDelta> {
        val deltas = mutableListOf<ProcessingCheckpointDelta>()
        journalFile.bufferedReader(Charsets.UTF_8).use { reader ->
            var lineNumber = 0
            while (true) {
                val line = reader.readLine() ?: break
                lineNumber += 1
                if (line.isBlank()) {
                    continue
                }
                try {
                    deltas += json.decodeFromString(ProcessingCheckpointDelta.serializer(), line)
                } catch (exception: Exception) {
                    logRepository.warning(
                        "ProcessingCheckpointRepository",
                        "Skipping truncated or invalid checkpoint journal line $lineNumber: ${exception.message}"
                    )
                }
            }
        }
        return deltas
    }

    companion object {
        private const val CHECKPOINT_FILE_NAME = "processing_checkpoint.json"
        private const val CHECKPOINT_JOURNAL_FILE_NAME = "processing_checkpoint.journal"
        internal const val JOURNAL_SYNC_INTERVAL_APPENDS = 16
        internal const val JOURNAL_SYNC_INTERVAL_MS = 5_000L

        internal fun applyDeltas(
            base: ProcessingCheckpoint,
            deltas: List<ProcessingCheckpointDelta>
        ): ProcessingCheckpoint {
            if (deltas.isEmpty()) {
                return base
            }
            val pendingByUri = LinkedHashMap<String, ProcessingPendingItem>(base.pendingItems.size)
            for (item in base.pendingItems) {
                pendingByUri[item.uri] = item
            }
            val failureByUri = LinkedHashMap<String, ProcessingFailureDetail>(base.failureDetails.size)
            for (failure in base.failureDetails) {
                failureByUri[failure.uri] = failure
            }

            var completedItems = base.completedItems
            var updatedAtEpochMs = base.updatedAtEpochMs
            var lastErrorMessage = base.lastErrorMessage
            var appliedAny = false

            for (delta in deltas) {
                if (delta.taskId != base.taskId) {
                    continue
                }
                appliedAny = true
                for (uri in delta.completedUris) {
                    if (pendingByUri.remove(uri) != null) {
                        completedItems += 1
                    }
                    failureByUri.remove(uri)
                }
                for (failure in delta.failedItems) {
                    val existingPending = pendingByUri[failure.uri] ?: continue
                    val existingAttempts = failureByUri[failure.uri]?.attempts ?: existingPending.attempts
                    if (failure.attempts >= existingAttempts) {
                        failureByUri[failure.uri] = failure
                        pendingByUri[failure.uri] = existingPending.copy(attempts = failure.attempts)
                    }
                }
                if (delta.lastErrorMessage != null && delta.updatedAtEpochMs >= updatedAtEpochMs) {
                    lastErrorMessage = delta.lastErrorMessage
                }
                if (delta.updatedAtEpochMs > updatedAtEpochMs) {
                    updatedAtEpochMs = delta.updatedAtEpochMs
                }
            }

            if (!appliedAny) {
                return base
            }

            val orderedFailures = if (failureByUri.isEmpty()) {
                emptyList()
            } else {
                failureByUri.values.sortedWith(compareBy({ it.displayName.lowercase() }, { it.uri }))
            }
            return base.copy(
                completedItems = completedItems,
                updatedAtEpochMs = updatedAtEpochMs,
                lastErrorMessage = lastErrorMessage,
                pendingItems = pendingByUri.values.toList(),
                failureDetails = orderedFailures
            )
        }
    }
}
