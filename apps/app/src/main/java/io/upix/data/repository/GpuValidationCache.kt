package io.upix.data.repository

import android.content.Context
import java.io.File
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json

@Serializable
internal enum class GpuValidationVerdict {
    PASS,
    FAIL
}

internal data class GpuValidationCacheKey(
    val hardwareId: String,
    val appVersionCode: Long,
    val modelBasePath: String,
    val paramSize: Long,
    val paramLastModified: Long,
    val binSize: Long,
    val binLastModified: Long
) {
    fun toKeyString(): String {
        return buildString {
            append(appVersionCode)
            append('|')
            append(hardwareId.length)
            append(':')
            append(hardwareId)
            append('|')
            append(modelBasePath.length)
            append(':')
            append(modelBasePath)
            append('|')
            append(paramSize)
            append('|')
            append(paramLastModified)
            append('|')
            append(binSize)
            append('|')
            append(binLastModified)
        }
    }

    companion object {
        fun fromModelFiles(
            hardwareId: String,
            appVersionCode: Long,
            modelBasePath: String
        ): GpuValidationCacheKey? {
            val trimmedHardwareId = hardwareId.trim()
            if (trimmedHardwareId.isEmpty() || modelBasePath.isBlank()) {
                return null
            }
            val paramFile = File("$modelBasePath.param")
            val binFile = File("$modelBasePath.bin")
            if (!paramFile.isFile || !binFile.isFile) {
                return null
            }
            return GpuValidationCacheKey(
                hardwareId = trimmedHardwareId,
                appVersionCode = appVersionCode,
                modelBasePath = modelBasePath,
                paramSize = paramFile.length(),
                paramLastModified = paramFile.lastModified(),
                binSize = binFile.length(),
                binLastModified = binFile.lastModified()
            )
        }
    }
}

@Serializable
internal data class GpuValidationCacheEntry(
    val verdict: GpuValidationVerdict,
    val modelBasePath: String,
    val validatedAtEpochMs: Long,
    val schemaVersion: Int = GPU_VALIDATION_CACHE_SCHEMA_VERSION
)

@Serializable
internal data class GpuValidationCacheSnapshot(
    val schemaVersion: Int = GPU_VALIDATION_CACHE_SCHEMA_VERSION,
    val entries: Map<String, GpuValidationCacheEntry> = emptyMap()
)

internal class GpuValidationCache(
    cacheFile: File,
    private val logRepository: LogRepository,
    private val clockMs: () -> Long = System::currentTimeMillis,
    private val maxEntries: Int = DEFAULT_MAX_ENTRIES
) {
    constructor(
        context: Context,
        logRepository: LogRepository,
        clockMs: () -> Long = System::currentTimeMillis
    ) : this(
        cacheFile = File(context.applicationContext.filesDir, CACHE_FILE_NAME),
        logRepository = logRepository,
        clockMs = clockMs
    )

    private val snapshotFile = AtomicSnapshotFile(cacheFile)
    private val lock = Any()
    private val json = Json {
        encodeDefaults = true
        ignoreUnknownKeys = true
    }

    private var loaded = false
    private val entries = LinkedHashMap<String, GpuValidationCacheEntry>()

    fun get(key: GpuValidationCacheKey): GpuValidationVerdict? {
        synchronized(lock) {
            ensureLoadedLocked()
            val entry = entries[key.toKeyString()] ?: return null
            if (entry.schemaVersion != GPU_VALIDATION_CACHE_SCHEMA_VERSION) {
                return null
            }
            return entry.verdict
        }
    }

    fun put(key: GpuValidationCacheKey, verdict: GpuValidationVerdict) {
        synchronized(lock) {
            ensureLoadedLocked()
            entries[key.toKeyString()] = GpuValidationCacheEntry(
                verdict = verdict,
                modelBasePath = key.modelBasePath,
                validatedAtEpochMs = clockMs(),
                schemaVersion = GPU_VALIDATION_CACHE_SCHEMA_VERSION
            )
            pruneLocked(protectedKey = key.toKeyString())
            persistLocked()
        }
    }

    fun evict(key: GpuValidationCacheKey): Boolean {
        synchronized(lock) {
            ensureLoadedLocked()
            val removed = entries.remove(key.toKeyString()) != null
            if (removed) {
                persistLocked()
            }
            return removed
        }
    }

    private fun ensureLoadedLocked() {
        if (loaded) return
        loaded = true
        entries.clear()

        val raw = try {
            snapshotFile.readText()
        } catch (throwable: Throwable) {
            logRepository.warning(
                TAG,
                "Failed to read GPU validation cache; falling back to validation: ${throwable.message}"
            )
            return
        } ?: return

        if (raw.isBlank()) return

        val snapshot = runCatching {
            json.decodeFromString<GpuValidationCacheSnapshot>(raw)
        }.getOrElse { throwable ->
            logRepository.warning(
                TAG,
                "Corrupted GPU validation cache; ignoring cached verdicts: ${throwable.message}"
            )
            return
        }

        if (snapshot.schemaVersion != GPU_VALIDATION_CACHE_SCHEMA_VERSION) {
            logRepository.info(
                TAG,
                "GPU validation cache schema mismatch (found=${snapshot.schemaVersion}, " +
                    "expected=$GPU_VALIDATION_CACHE_SCHEMA_VERSION); ignoring stale cache"
            )
            return
        }

        for ((key, entry) in snapshot.entries) {
            if (entry.schemaVersion == GPU_VALIDATION_CACHE_SCHEMA_VERSION) {
                entries[key] = entry
            }
        }
    }

    private fun pruneLocked(protectedKey: String) {
        val iterator = entries.entries.iterator()
        while (iterator.hasNext()) {
            val (key, entry) = iterator.next()
            if (key == protectedKey) continue
            val paramExists = File("${entry.modelBasePath}.param").isFile
            val binExists = File("${entry.modelBasePath}.bin").isFile
            if (!paramExists || !binExists) {
                iterator.remove()
            }
        }

        val limit = maxEntries.coerceAtLeast(1)
        if (entries.size > limit) {
            val keysToRemove = entries.entries
                .asSequence()
                .filter { it.key != protectedKey }
                .sortedBy { it.value.validatedAtEpochMs }
                .take(entries.size - limit)
                .map { it.key }
                .toList()
            for (key in keysToRemove) {
                entries.remove(key)
            }
        }
    }

    private fun persistLocked() {
        val snapshot = GpuValidationCacheSnapshot(
            schemaVersion = GPU_VALIDATION_CACHE_SCHEMA_VERSION,
            entries = entries.toMap()
        )
        runCatching {
            snapshotFile.writeText(json.encodeToString(snapshot))
        }.onFailure { throwable ->
            logRepository.warning(
                TAG,
                "Failed to persist GPU validation cache: ${throwable.message}"
            )
        }
    }

    companion object {
        private const val TAG = "GpuValidationCache"
        internal const val CACHE_FILE_NAME = "gpu_validation_cache.json"
        internal const val DEFAULT_MAX_ENTRIES = 64
    }
}

internal const val GPU_VALIDATION_CACHE_SCHEMA_VERSION = 1
