package io.upix.viewmodel

import androidx.compose.runtime.Immutable
import io.upix.data.model.ProcessingStatus
import io.upix.data.model.ProcessingTask
import io.upix.data.repository.BatchOutputDirectory
import io.upix.data.repository.PersistedQueueItemStatus
import io.upix.data.repository.ProcessingFailureDetail
import io.upix.data.repository.ResolvedImageInput

// List fields are treated as immutable by convention (never mutated after
// construction), which keeps these states skippable for Compose.

@Immutable
data class PairedPreviewUris(
    val outputUri: String,
    val inputUri: String? = null
)

@Immutable
data class LastRunOutcome(
    val taskId: String,
    val batchId: String?,
    val status: ProcessingStatus,
    val modelName: String,
    val completedItems: Int,
    val totalItems: Int,
    val failedItems: Int,
    val pendingItems: Int = (totalItems - completedItems).coerceAtLeast(0),
    val outputUri: String?,
    val inputUri: String? = null,
    val outputUris: List<String> = emptyList(),
    val outputInputUris: Map<String, String> = emptyMap(),
    val lastErrorMessage: String?,
    val failureDetails: List<ProcessingFailureDetail> = emptyList()
) {
    val resolvedOutputUris: List<String>
        get() = outputUris.ifEmpty { listOfNotNull(outputUri?.takeIf { it.isNotBlank() }) }

    val resolvedCompareBeforeSources: Map<String, String>
        get() {
            if (outputInputUris.isNotEmpty()) {
                return outputInputUris
            }
            val out = outputUri?.trim()?.ifBlank { null } ?: return emptyMap()
            val inp = inputUri?.trim()?.ifBlank { null }?.takeUnless { it == out } ?: return emptyMap()
            return mapOf(out to inp)
        }
}

@Immutable
data class ProcessingUiState(
    val task: ProcessingTask? = null,
    val isProcessing: Boolean = false,
    val isCanceling: Boolean = false,
    val checkpointSummary: ProcessingCheckpointSummary? = null,
    val canRetryFailedOnly: Boolean = false,
    val queueItems: List<ProcessingQueueItemSummary> = emptyList(),
    val isQueueRunning: Boolean = false,
    val lastRunOutcome: LastRunOutcome? = null
)

@Immutable
data class ProcessingQueueItemSummary(
    val id: String,
    val source: String,
    val modelName: String,
    val distributedMode: Boolean,
    val retryFailedOnly: Boolean = false,
    val outputDirectoryUri: String? = null,
    val overwriteOriginal: Boolean = false,
    val backupOriginal: Boolean = true,
    val processNestedFolders: Boolean = true,
    val skipSrMarkedInputs: Boolean = true,
    val createdAtEpochMs: Long,
    val expectedItems: Int? = null,
    val status: PersistedQueueItemStatus = PersistedQueueItemStatus.PENDING,
    val attempts: Int = 0,
    val lastErrorMessage: String? = null,
    val lastOutputUri: String? = null,
    val lastInputUri: String? = null,
    val outputUris: List<String> = emptyList(),
    val outputInputUris: Map<String, String> = emptyMap()
) {
    val resolvedOutputUris: List<String>
        get() = outputUris.ifEmpty { listOfNotNull(lastOutputUri?.takeIf { it.isNotBlank() }) }

    val resolvedCompareBeforeSources: Map<String, String>
        get() {
            if (outputInputUris.isNotEmpty()) {
                return outputInputUris
            }
            val out = lastOutputUri?.trim()?.ifBlank { null } ?: return emptyMap()
            val inp = lastInputUri?.trim()?.ifBlank { null }?.takeUnless { it == out } ?: return emptyMap()
            return mapOf(out to inp)
        }
}

@Immutable
data class ProcessingCheckpointSummary(
    val taskId: String,
    val source: String,
    val modelName: String,
    val distributedMode: Boolean,
    val outputDirectory: String,
    val outputDirectoryUri: String?,
    val updatedAtEpochMs: Long,
    val totalItems: Int,
    val completedItems: Int,
    val pendingItems: Int,
    val failedItems: Int,
    val deferredItems: Int,
    val statusLabel: String,
    val lastErrorMessage: String?,
    val pendingItemDetails: List<ProcessingCheckpointItemSummary> = emptyList(),
    val pausedThermal: Boolean = false
)

@Immutable
data class ProcessingCheckpointItemSummary(
    val uri: String,
    val displayName: String,
    val attempts: Int,
    val isFailed: Boolean,
    val lastErrorMessage: String?
)

// Visible for the viewmodel package only. Held as a local value in
// ProcessingRunPlanner.buildRunSetup and consumed by ProcessingRunEngine.
internal data class ProcessingRunSetup(
    val allImages: List<ResolvedImageInput>,
    val runImages: List<ResolvedImageInput>,
    val pendingImages: List<ResolvedImageInput>,
    val completedItems: Int,
    val totalItems: Int,
    /** Inputs skipped because they carry this tool's own SR marker. */
    val skippedItems: Int = 0,
    val outputDirectory: BatchOutputDirectory,
    val failureDetails: MutableMap<String, ProcessingFailureDetail>
)
