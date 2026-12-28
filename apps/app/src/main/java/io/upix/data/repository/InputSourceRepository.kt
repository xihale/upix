package io.upix.data.repository

import android.content.Context
import android.graphics.BitmapFactory
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import java.io.File
import java.util.LinkedHashMap
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
import androidx.core.net.toUri

data class ResolvedImageInput(
    val uri: Uri,
    val displayName: String,
    val mimeType: String? = null,
    val sizeBytes: Long? = null
)

class InputSourceRepository internal constructor(
    private val context: Context,
    private val logRepository: LogRepository,
    private val clockMs: () -> Long = { System.nanoTime() / 1_000_000L },
    private val maxCachedTrees: Int = DEFAULT_MAX_CACHED_TREES,
    private val cacheTtlMs: Long = DEFAULT_CACHE_TTL_MS,
    private val maxValidatedSources: Int = DEFAULT_MAX_VALIDATED_SOURCES
) : InputSourceResolver {
    constructor(
        context: Context,
        logRepository: LogRepository
    ) : this(
        context = context,
        logRepository = logRepository,
        clockMs = { System.nanoTime() / 1_000_000L },
        maxCachedTrees = DEFAULT_MAX_CACHED_TREES,
        cacheTtlMs = DEFAULT_CACHE_TTL_MS,
        maxValidatedSources = DEFAULT_MAX_VALIDATED_SOURCES
    )

    private val treeEnumerationCache = SafTreeEnumerationCache(
        clockMs = clockMs,
        maxCachedTrees = maxCachedTrees.coerceAtLeast(1),
        cacheTtlMs = cacheTtlMs
    )

    private val validatedSourcesLock = Any()
    private val validatedSources = object : LinkedHashMap<String, Boolean>(
        maxValidatedSources.coerceAtLeast(1) + 1,
        0.75f,
        true
    ) {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, Boolean>?): Boolean {
            return size > maxValidatedSources.coerceAtLeast(1)
        }
    }

    override fun resolveImageInputs(
        source: String,
        nested: Boolean
    ): List<ResolvedImageInput> {
        return resolveImageInputsInternal(
            source = source,
            nested = nested,
            validateDecodable = true,
            visitedSources = mutableSetOf()
        )
    }

    override fun enumerateImageInputs(
        source: String,
        nested: Boolean
    ): List<ResolvedImageInput> {
        return resolveImageInputsInternal(
            source = source,
            nested = nested,
            validateDecodable = false,
            visitedSources = mutableSetOf()
        )
    }

    override fun countFolderImages(
        source: String,
        nested: Boolean
    ): Int? {
        if (!FolderInputInfo.isFolderSource(source)) {
            return null
        }
        val treeUri = runCatching { source.trim().toUri() }.getOrNull() ?: return null
        return enumerateTreeImagesOrNull(treeUri = treeUri, nested = nested)?.size
    }

    override fun beginEnumerationCacheScope(): AutoCloseable {
        return treeEnumerationCache.beginScope()
    }

    override fun invalidateEnumerationCache(source: String?) {
        if (source == null) {
            treeEnumerationCache.invalidateAll()
        } else {
            val normalized = normalizeSourceKey(source)
            if (normalized.isNotBlank()) {
                treeEnumerationCache.invalidateSource(normalized)
            }
        }
    }

    override fun markSourceValidated(source: String) {
        val normalized = normalizeSourceKey(source)
        if (normalized.isBlank()) {
            return
        }
        synchronized(validatedSourcesLock) {
            validatedSources[normalized] = true
            if (normalized.startsWith("/")) {
                validatedSources[Uri.fromFile(File(normalized)).toString()] = true
            } else {
                val parsed = runCatching { normalized.toUri() }.getOrNull()
                if (parsed != null && parsed.scheme.equals("file", ignoreCase = true)) {
                    parsed.path?.takeIf { it.isNotBlank() }?.let { path ->
                        validatedSources[path] = true
                    }
                }
            }
        }
    }

    override fun peekCachedEnumeration(
        source: String,
        nested: Boolean
    ): List<ResolvedImageInput>? {
        val normalized = normalizeSourceKey(source)
        if (normalized.isBlank()) {
            return null
        }
        return treeEnumerationCache.peek(TreeCacheKey(source = normalized, nested = nested))
    }

    private fun isSourceValidated(source: String, uri: Uri): Boolean {
        val normalizedSource = normalizeSourceKey(source)
        val uriKey = uri.toString()
        val filePath = if (uri.scheme.equals("file", ignoreCase = true)) uri.path else null
        synchronized(validatedSourcesLock) {
            return validatedSources.containsKey(normalizedSource) ||
                validatedSources.containsKey(uriKey) ||
                (filePath != null && validatedSources.containsKey(filePath))
        }
    }

    private fun normalizeSourceKey(source: String): String {
        val trimmed = source.trim()
        if (trimmed.isBlank()) {
            return ""
        }
        val parsed = runCatching { trimmed.toUri() }.getOrNull()
        return if (parsed != null && !parsed.scheme.isNullOrBlank()) {
            parsed.toString()
        } else {
            trimmed
        }
    }

    private fun resolveImageInputsInternal(
        source: String,
        nested: Boolean,
        validateDecodable: Boolean,
        visitedSources: MutableSet<String>
    ): List<ResolvedImageInput> {
        if (source.isBlank()) {
            return emptyList()
        }
        if (!visitedSources.add(source)) {
            return emptyList()
        }

        val multiSources = InputSourceSpec.decode(source)
        if (multiSources != null) {
            val mergedInputs = LinkedHashMap<String, ResolvedImageInput>()
            multiSources.forEach { subSource ->
                resolveImageInputsInternal(
                    source = subSource,
                    nested = nested,
                    validateDecodable = validateDecodable,
                    visitedSources = visitedSources
                ).forEach { input ->
                    mergedInputs.putIfAbsent(input.uri.toString(), input)
                }
            }
            return mergedInputs.values.toList()
        }

        val parsedUri = runCatching { source.toUri() }.getOrNull()
        if (parsedUri != null && !parsedUri.scheme.isNullOrBlank()) {
            return resolveUriSource(
                rawSource = source,
                uri = parsedUri,
                nested = nested,
                validateDecodable = validateDecodable
            )
        }

        val file = File(source)
        if (!file.exists()) {
            logRepository.warning("InputSourceRepository", "Input source does not exist: $source")
            return emptyList()
        }
        if (file.isFile) {
            if (!isImageMimeOrName(mimeType = null, name = file.name)) {
                return emptyList()
            }
            val fileUri = Uri.fromFile(file)
            if (validateDecodable &&
                !isSourceValidated(source, fileUri) &&
                !isDecodableImage(uri = fileUri, displayName = file.name)
            ) {
                logRepository.warning("InputSourceRepository", "Corrupted image skipped: ${file.absolutePath}")
                return emptyList()
            }
            return listOf(
                ResolvedImageInput(
                    uri = fileUri,
                    displayName = file.name,
                    sizeBytes = runCatching { file.length() }.getOrNull()?.takeIf { it >= 0L }
                )
            )
        }

        if (!file.isDirectory) {
            return emptyList()
        }

        val fileSequence = if (nested) {
            file.walkTopDown()
        } else {
            file.listFiles()?.asSequence() ?: emptySequence()
        }

        // Folder items skip upfront BitmapFactory bounds decoding during planning;
        // corrupted files fail cleanly during ImageRgb.decodeRgb.
        return fileSequence
            .filter { it.isFile }
            .filter { isImageMimeOrName(mimeType = null, name = it.name) }
            .map { path ->
                ResolvedImageInput(
                    uri = Uri.fromFile(path),
                    displayName = path.name,
                    sizeBytes = runCatching { path.length() }.getOrNull()?.takeIf { it >= 0L }
                )
            }
            .sortedWith(resolvedImageComparator())
            .toList()
    }

    private fun resolveUriSource(
        rawSource: String,
        uri: Uri,
        nested: Boolean,
        validateDecodable: Boolean
    ): List<ResolvedImageInput> {
        if (DocumentsContract.isTreeUri(uri)) {
            return enumerateTreeImagesOrNull(
                treeUri = uri,
                nested = nested
            ).orEmpty()
        }
        return resolveSingleUriImage(
            rawSource = rawSource,
            uri = uri,
            validateDecodable = validateDecodable
        )
    }

    private fun resolveSingleUriImage(
        rawSource: String,
        uri: Uri,
        validateDecodable: Boolean
    ): List<ResolvedImageInput> {
        val contentResolver = context.contentResolver
        val mimeType = runCatching { contentResolver.getType(uri) }.getOrNull()?.takeIf { it.isNotBlank() }
        val metadata = queryOpenableMetadata(uri)
        val displayName = metadata.displayName ?: uri.lastPathSegment ?: uri.toString()
        if (!isImageMimeOrName(mimeType = mimeType, name = displayName)) {
            return emptyList()
        }
        if (validateDecodable &&
            !isSourceValidated(rawSource, uri) &&
            !isDecodableImage(uri = uri, displayName = displayName)
        ) {
            logRepository.warning("InputSourceRepository", "Corrupted image skipped: $displayName")
            return emptyList()
        }
        return listOf(
            ResolvedImageInput(
                uri = uri,
                displayName = displayName,
                mimeType = mimeType,
                sizeBytes = metadata.sizeBytes
            )
        )
    }

    private fun enumerateTreeImagesOrNull(
        treeUri: Uri,
        nested: Boolean
    ): List<ResolvedImageInput>? {
        val key = TreeCacheKey(source = treeUri.toString(), nested = nested)
        return treeEnumerationCache.getOrLoad(key) {
            walkTreeImagesOrNull(treeUri = treeUri, nested = nested)
        }
    }

    private fun walkTreeImagesOrNull(
        treeUri: Uri,
        nested: Boolean
    ): List<ResolvedImageInput>? {
        val documentId = runCatching { DocumentsContract.getTreeDocumentId(treeUri) }.getOrNull()
            ?: return null
        val pendingDocumentIds = ArrayDeque<String>()
        pendingDocumentIds.add(documentId)
        val images = mutableListOf<ResolvedImageInput>()
        val contentResolver = context.contentResolver

        while (pendingDocumentIds.isNotEmpty()) {
            val currentDocumentId = pendingDocumentIds.removeFirst()
            val childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, currentDocumentId)
            val projection = arrayOf(
                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_MIME_TYPE,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_SIZE
            )

            try {
                val cursor = contentResolver.query(childrenUri, projection, null, null, null)
                    ?: return null
                cursor.use {
                    val documentIdIndex = it.getColumnIndex(DocumentsContract.Document.COLUMN_DOCUMENT_ID)
                    val mimeTypeIndex = it.getColumnIndex(DocumentsContract.Document.COLUMN_MIME_TYPE)
                    val displayNameIndex = it.getColumnIndex(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
                    val sizeIndex = it.getColumnIndex(DocumentsContract.Document.COLUMN_SIZE)
                    while (it.moveToNext()) {
                        if (documentIdIndex == -1 || mimeTypeIndex == -1) {
                            continue
                        }
                        val childDocumentId = it.getString(documentIdIndex) ?: continue
                        val mimeType = it.getString(mimeTypeIndex)
                        val displayName = if (displayNameIndex >= 0) {
                            it.getString(displayNameIndex)
                        } else {
                            null
                        } ?: childDocumentId.substringAfterLast(':', childDocumentId)

                        if (mimeType == DocumentsContract.Document.MIME_TYPE_DIR) {
                            if (nested) {
                                pendingDocumentIds.addLast(childDocumentId)
                            }
                            continue
                        }
                        if (!isImageMimeOrName(mimeType = mimeType, name = displayName)) {
                            continue
                        }
                        val sizeBytes = if (sizeIndex >= 0 && !it.isNull(sizeIndex)) {
                            it.getLong(sizeIndex).takeIf { size -> size >= 0L }
                        } else {
                            null
                        }
                        val imageUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, childDocumentId)
                        images.add(
                            ResolvedImageInput(
                                uri = imageUri,
                                displayName = displayName,
                                mimeType = mimeType?.takeIf { type -> type.isNotBlank() },
                                sizeBytes = sizeBytes
                            )
                        )
                    }
                }
            } catch (securityException: SecurityException) {
                logRepository.error(
                    "InputSourceRepository",
                    "Failed to read folder URI due to missing permission: ${securityException.message}"
                )
                return null
            } catch (illegalArgumentException: IllegalArgumentException) {
                logRepository.error(
                    "InputSourceRepository",
                    "Failed to parse folder URI: ${illegalArgumentException.message}"
                )
                return null
            }
        }

        return images.sortedWith(resolvedImageComparator())
    }

    private data class OpenableMetadata(
        val displayName: String? = null,
        val sizeBytes: Long? = null
    )

    private fun queryOpenableMetadata(uri: Uri): OpenableMetadata {
        return try {
            context.contentResolver.query(
                uri,
                arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE),
                null,
                null,
                null
            )?.use { cursor ->
                if (!cursor.moveToFirst()) {
                    return@use OpenableMetadata()
                }
                val displayNameColumn = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                val sizeColumn = cursor.getColumnIndex(OpenableColumns.SIZE)
                val displayName = if (displayNameColumn >= 0 && !cursor.isNull(displayNameColumn)) {
                    cursor.getString(displayNameColumn)
                } else {
                    null
                }
                val sizeBytes = if (sizeColumn >= 0 && !cursor.isNull(sizeColumn)) {
                    cursor.getLong(sizeColumn).takeIf { it >= 0L }
                } else {
                    null
                }
                OpenableMetadata(displayName = displayName, sizeBytes = sizeBytes)
            } ?: OpenableMetadata()
        } catch (_: SecurityException) {
            OpenableMetadata()
        }
    }

    private fun isDecodableImage(
        uri: Uri,
        displayName: String
    ): Boolean {
        return runCatching {
            context.contentResolver.openInputStream(uri)?.use { stream ->
                val boundsOptions = BitmapFactory.Options().apply {
                    inJustDecodeBounds = true
                }
                BitmapFactory.decodeStream(stream, null, boundsOptions)
                boundsOptions.outWidth > 0 && boundsOptions.outHeight > 0
            } == true
        }.onFailure { throwable ->
            val avifHint = if (isAvifName(displayName)) {
                " (${avifDecodeErrorMessage(displayName, context)})"
            } else {
                ""
            }
            logRepository.warning(
                "InputSourceRepository",
                "Failed to decode image $displayName: ${throwable.message}$avifHint"
            )
        }.getOrDefault(false)
    }

    private fun resolvedImageComparator(): Comparator<ResolvedImageInput> {
        return compareBy(
            { input -> input.displayName.lowercase(Locale.US) },
            { input -> input.uri.toString() }
        )
    }

    private data class TreeCacheKey(
        val source: String,
        val nested: Boolean
    )

    private data class TreeCacheEntry(
        val inputs: List<ResolvedImageInput>,
        val loadedAtMs: Long
    )

    private class SafTreeEnumerationCache(
        private val clockMs: () -> Long,
        private val maxCachedTrees: Int,
        private val cacheTtlMs: Long
    ) {
        private val cacheLock = Any()
        private val loadLockStripes = Array(LOAD_LOCK_STRIPE_COUNT) { Any() }
        private val entries = object : LinkedHashMap<TreeCacheKey, TreeCacheEntry>(
            maxCachedTrees + 1,
            0.75f,
            true
        ) {
            override fun removeEldestEntry(eldest: MutableMap.MutableEntry<TreeCacheKey, TreeCacheEntry>?): Boolean {
                return size > maxCachedTrees
            }
        }
        private var activeScopeCount: Int = 0
        private var clearGeneration: Long = 0L

        fun beginScope(): AutoCloseable {
            synchronized(cacheLock) {
                activeScopeCount++
            }
            val closed = AtomicBoolean(false)
            return AutoCloseable {
                if (closed.compareAndSet(false, true)) {
                    synchronized(cacheLock) {
                        if (activeScopeCount > 0) {
                            activeScopeCount--
                        }
                        if (activeScopeCount == 0) {
                            entries.clear()
                            clearGeneration++
                        }
                    }
                }
            }
        }

        fun invalidateAll() {
            synchronized(cacheLock) {
                entries.clear()
                clearGeneration++
            }
        }

        fun invalidateSource(source: String) {
            synchronized(cacheLock) {
                entries.remove(TreeCacheKey(source = source, nested = true))
                entries.remove(TreeCacheKey(source = source, nested = false))
                clearGeneration++
            }
        }

        fun peek(key: TreeCacheKey): List<ResolvedImageInput>? {
            val now = clockMs()
            synchronized(cacheLock) {
                val existing = entries[key] ?: return null
                if (!isExpired(existing, now)) {
                    return existing.inputs
                }
                entries.remove(key)
                return null
            }
        }

        fun getOrLoad(
            key: TreeCacheKey,
            loader: () -> List<ResolvedImageInput>?
        ): List<ResolvedImageInput>? {
            val now = clockMs()
            synchronized(cacheLock) {
                val existing = entries[key]
                if (existing != null) {
                    if (!isExpired(existing, now)) {
                        return existing.inputs
                    }
                    entries.remove(key)
                }
            }

            val stripeLock = loadLockStripes[(key.hashCode() and 0x7fffffff) % loadLockStripes.size]
            synchronized(stripeLock) {
                val nowAfterLock = clockMs()
                val genBeforeLoad: Long
                synchronized(cacheLock) {
                    val existing = entries[key]
                    if (existing != null) {
                        if (!isExpired(existing, nowAfterLock)) {
                            return existing.inputs
                        }
                        entries.remove(key)
                    }
                    genBeforeLoad = clearGeneration
                }
                val loaded = loader() ?: return null
                val loadedAt = clockMs()
                synchronized(cacheLock) {
                    if (clearGeneration == genBeforeLoad) {
                        entries[key] = TreeCacheEntry(inputs = loaded, loadedAtMs = loadedAt)
                    }
                }
                return loaded
            }
        }

        private fun isExpired(entry: TreeCacheEntry, nowMs: Long): Boolean {
            return cacheTtlMs > 0L && (nowMs - entry.loadedAtMs) > cacheTtlMs
        }

        companion object {
            private const val LOAD_LOCK_STRIPE_COUNT = 16
        }
    }

    companion object {
        private const val DEFAULT_MAX_CACHED_TREES = 8
        private const val DEFAULT_CACHE_TTL_MS = 30_000L
        private const val DEFAULT_MAX_VALIDATED_SOURCES = 512
    }
}

/** 可处理图片判定：MIME 前缀或已知扩展名（文件夹角标计数与完整解析共用同一语义）。 */
internal fun isImageMimeOrName(
    mimeType: String?,
    name: String
): Boolean {
    val lowerMime = mimeType?.lowercase(Locale.US)
    if (lowerMime != null && lowerMime.startsWith("image/")) {
        return true
    }
    val lowerName = name.lowercase(Locale.US)
    return ImageExtensions.any { extension -> lowerName.endsWith(extension) }
}

private val ImageExtensions = setOf(
    ".jpg",
    ".jpeg",
    ".png",
    ".webp",
    ".bmp",
    ".gif",
    ".tif",
    ".tiff",
    // HEIF/HEIC 照片（部分机型默认格式）
    ".heic",
    ".heif",
    ".avif"
)
