package io.upix.data.repository

import android.content.ContentResolver
import android.content.ContentUris
import android.content.Context
import android.content.ContentValues
import android.media.MediaScannerConnection
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import android.provider.DocumentsContract
import androidx.annotation.RequiresApi
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.io.OutputStream
import java.security.MessageDigest
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicBoolean
import androidx.core.net.toUri

data class BatchOutputDirectory(
    val batchId: String,
    val displayPath: String,
    val outputDirectoryUri: String? = null,
    val internalDirectory: File? = null,
    val overwriteOriginal: Boolean = false,
    val backupOriginal: Boolean = true,
    val processNestedFolders: Boolean = true,
    val mediaStoreRelativePath: String? = null
)

class BatchOutputRepository internal constructor(
    private val context: Context,
    private val clockMs: () -> Long = { System.nanoTime() / 1_000_000L },
    private val maxCachedDirectories: Int = DEFAULT_MAX_CACHED_DIRECTORIES,
    private val cacheIdleTtlMs: Long = DEFAULT_CACHE_IDLE_TTL_MS,
    private val openFileOutputStream: (File) -> OutputStream = { FileOutputStream(it) },
    private val openContentOutputStream: (ContentResolver, Uri, String) -> OutputStream? = { resolver, uri, mode ->
        resolver.openOutputStream(uri, mode)
    }
) : BatchOutputStore {
    constructor(context: Context) : this(
        context = context,
        clockMs = { System.nanoTime() / 1_000_000L },
        maxCachedDirectories = DEFAULT_MAX_CACHED_DIRECTORIES,
        cacheIdleTtlMs = DEFAULT_CACHE_IDLE_TTL_MS
    )

    private val appContext = context.applicationContext
    private val contentResolver = appContext.contentResolver
    private val safDirectoryIndex = SafDirectoryIndex(
        clockMs = clockMs,
        maxCachedDirectories = maxCachedDirectories.coerceAtLeast(1),
        cacheIdleTtlMs = cacheIdleTtlMs
    )
    private val mediaStoreDirectoryIndex = MediaStoreDirectoryIndex(
        clockMs = clockMs,
        maxCachedDirectories = maxCachedDirectories.coerceAtLeast(1),
        cacheIdleTtlMs = cacheIdleTtlMs
    )
    private val fallbackRootOutputDir by lazy {
        appContext.getExternalFilesDir(Environment.DIRECTORY_PICTURES)
            ?.let { directory -> File(directory, OUTPUT_ROOT_DIR) }
            ?: File(appContext.filesDir, OUTPUT_ROOT_DIR)
    }
    private val tempOutputRootDir by lazy {
        File(appContext.cacheDir, TEMP_OUTPUT_ROOT_DIR)
    }

    /**
     * 输出格式设置：由设置层（MainViewModel）写入，生成输出文件名时读取。
     * 输出名在处理时逐项生成，因此设置变更对已入队未处理的项同样生效；
     * 覆盖原图模式下输出写回原路径，该设置被忽略（见 [outputNameFor]）。
     */
    @Volatile
    var requestedOutputFormat: OutputImageFormat = OutputImageFormat.FOLLOW

    @Volatile
    private var writeAvif: Boolean = false

    @Volatile
    private var writeGif: Boolean = false

    override fun outputFormatSetting(): OutputImageFormat = requestedOutputFormat

    override fun setWriteAvif(enabled: Boolean) {
        writeAvif = enabled
    }

    override fun setWriteGif(enabled: Boolean) {
        writeGif = enabled
    }

    override fun beginDirectoryIndexScope(): AutoCloseable {
        val safScope = safDirectoryIndex.beginScope()
        val mediaStoreScope = mediaStoreDirectoryIndex.beginScope()
        val closed = AtomicBoolean(false)
        return AutoCloseable {
            if (closed.compareAndSet(false, true)) {
                try {
                    safScope.close()
                } finally {
                    mediaStoreScope.close()
                }
            }
        }
    }

    override fun invalidateDirectoryIndex() {
        safDirectoryIndex.invalidateAll()
        mediaStoreDirectoryIndex.invalidateAll()
    }

    override fun prepareOutputDirectory(
        source: String,
        modelName: String,
        preferredTreeUri: String?,
        overwriteOriginal: Boolean,
        backupOriginal: Boolean,
        processNestedFolders: Boolean,
        resumeOutputDirectory: String?,
        resumeOutputDirectoryUri: String?,
        resumeOverwriteOriginal: Boolean?,
        resumeBackupOriginal: Boolean?
    ): BatchOutputDirectory {
        val batchId = batchIdFor(source = source, modelName = modelName)
        val sourceFolderName = sourceFolderName(source)
        val resolvedOverwrite = resumeOverwriteOriginal ?: overwriteOriginal
        val resolvedBackup = if (resolvedOverwrite) (resumeBackupOriginal ?: backupOriginal) else false
        fun buildDirectory(
            displayPath: String,
            outputDirectoryUri: String? = null,
            internalDirectory: File? = null,
            mediaStoreRelativePath: String? = null
        ) = BatchOutputDirectory(
            batchId = batchId,
            displayPath = displayPath,
            outputDirectoryUri = outputDirectoryUri,
            internalDirectory = internalDirectory,
            overwriteOriginal = resolvedOverwrite,
            backupOriginal = resolvedBackup,
            processNestedFolders = processNestedFolders,
            mediaStoreRelativePath = mediaStoreRelativePath
        )

        val normalizedResumeUri = resumeOutputDirectoryUri.orEmpty().trim()
        if (normalizedResumeUri.isNotBlank()) {
            val parsedResumeUri = parseUri(normalizedResumeUri)
            if (parsedResumeUri != null && !parsedResumeUri.scheme.isNullOrBlank()) {
                val displayPath = resumeOutputDirectory?.takeIf { it.isNotBlank() } ?: parsedResumeUri.toString()
                return buildDirectory(
                    displayPath = displayPath,
                    outputDirectoryUri = parsedResumeUri.toString()
                )
            }
        }

        val normalizedResumeDirectory = resumeOutputDirectory.orEmpty().trim()
        if (normalizedResumeDirectory.startsWith(CONTENT_SCHEME_PREFIX, ignoreCase = true)) {
            val parsedResumeDirectoryUri = parseUri(normalizedResumeDirectory)
            if (parsedResumeDirectoryUri != null && !parsedResumeDirectoryUri.scheme.isNullOrBlank()) {
                return buildDirectory(
                    displayPath = normalizedResumeDirectory,
                    outputDirectoryUri = parsedResumeDirectoryUri.toString()
                )
            }
        }

        val preferredUri = parseUri(preferredTreeUri.orEmpty().trim())
        if (preferredUri != null) {
            val outputDirectoryUri = when (sourceFolderName) {
                null -> rootDocumentUriFromTreeUri(preferredUri)
                else -> ensureSubDirectory(
                    rootTreeUri = preferredUri,
                    directoryName = sourceFolderName
                )
            }
            if (outputDirectoryUri != null) {
                return buildDirectory(
                    displayPath = outputDirectoryUri.toString(),
                    outputDirectoryUri = outputDirectoryUri.toString()
                )
            }
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            val mediaStoreRelativePath = resolveMediaStoreRelativePath(
                resumeDirectory = normalizedResumeDirectory,
                sourceFolderName = sourceFolderName
            )
            if (mediaStoreRelativePath != null) {
                return buildDirectory(
                    displayPath = mediaStoreRelativePath,
                    mediaStoreRelativePath = mediaStoreRelativePath
                )
            }
        }

        val baseInternalDirectory = when {
            normalizedResumeDirectory.isBlank() -> defaultOutputRootDir()
            else -> File(normalizedResumeDirectory)
        }
        val internalDirectory = when (sourceFolderName) {
            null -> baseInternalDirectory
            else -> File(baseInternalDirectory, sourceFolderName)
        }
        if (!internalDirectory.exists()) {
            internalDirectory.mkdirs()
        }
        return buildDirectory(
            displayPath = internalDirectory.absolutePath,
            internalDirectory = internalDirectory
        )
    }

    override fun outputFileFor(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput
    ): File = stagingFileFor(
        outputDirectory = outputDirectory,
        input = input,
        createDirectory = true
    )

    override fun stagingFileFor(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput,
        createDirectory: Boolean
    ): File {
        val outputName = outputNameFor(outputDirectory, input)
        val tempDir = File(tempOutputRootDir, outputDirectory.batchId)
        if (createDirectory && !tempDir.exists()) {
            tempDir.mkdirs()
        }
        return File(tempDir, outputName)
    }

    override fun isOutputReady(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput
    ): Boolean {
        if (outputDirectory.overwriteOriginal) {
            return false
        }
        val outputName = outputNameFor(outputDirectory, input)
        val outputDirectoryUri = outputDirectory.outputDirectoryUri.orEmpty()
        if (outputDirectoryUri.isBlank()) {
            val mediaStoreRelativePath = outputDirectory.mediaStoreRelativePath
                ?.takeIf { it.isNotBlank() }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && mediaStoreRelativePath != null) {
                return findMediaStoreOutputUri(
                    relativePath = mediaStoreRelativePath,
                    displayName = outputName
                ) != null
            }
            val internalDirectory = outputDirectory.internalDirectory ?: return false
            return File(internalDirectory, outputName).exists()
        }
        val directoryUri = parseUri(outputDirectoryUri) ?: return false
        return findChildDocumentUri(
            parentDocumentUri = directoryUri,
            displayName = outputName,
            expectDirectory = false
        ) != null
    }

    override fun firstReadyOutputUri(
        outputDirectory: BatchOutputDirectory,
        inputs: List<ResolvedImageInput>
    ): String? = firstReadyOutputPair(outputDirectory, inputs)?.outputUri

    override fun firstReadyOutputPair(
        outputDirectory: BatchOutputDirectory,
        inputs: List<ResolvedImageInput>
    ): ReadyOutputPair? = readyOutputPairSequence(outputDirectory, inputs).firstOrNull()

    override fun readyOutputPairs(
        outputDirectory: BatchOutputDirectory,
        inputs: List<ResolvedImageInput>
    ): List<ReadyOutputPair> =
        readyOutputPairSequence(outputDirectory, inputs)
            .distinctBy { it.outputUri }
            .toList()

    override fun readyOutputUris(
        outputDirectory: BatchOutputDirectory,
        inputs: List<ResolvedImageInput>
    ): List<String> = readyOutputPairs(outputDirectory, inputs).map { it.outputUri }

    private fun readyOutputPairSequence(
        outputDirectory: BatchOutputDirectory,
        inputs: List<ResolvedImageInput>
    ): Sequence<ReadyOutputPair> {
        if (inputs.isEmpty()) {
            return emptySequence()
        }
        if (outputDirectory.overwriteOriginal) {
            return inputs.asSequence().mapNotNull { input ->
                val backupUri = readableBackupUriForInput(input) ?: return@mapNotNull null
                ReadyOutputPair(inputUri = backupUri, outputUri = input.uri.toString())
            }
        }

        val outputDirectoryUri = outputDirectory.outputDirectoryUri.orEmpty()
        if (outputDirectoryUri.isBlank()) {
            val mediaStoreRelativePath = outputDirectory.mediaStoreRelativePath
                ?.takeIf { it.isNotBlank() }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && mediaStoreRelativePath != null) {
                return inputs.asSequence().mapNotNull { input ->
                    val outputUri = findMediaStoreOutputUri(
                        relativePath = mediaStoreRelativePath,
                        displayName = outputNameFor(outputDirectory, input)
                    ) ?: return@mapNotNull null
                    ReadyOutputPair(
                        inputUri = input.uri.toString(),
                        outputUri = outputUri.toString()
                    )
                }
            }
            val internalDirectory = outputDirectory.internalDirectory ?: return emptySequence()
            return inputs.asSequence().mapNotNull { input ->
                val outputFile = File(internalDirectory, outputNameFor(outputDirectory, input))
                if (!outputFile.exists()) {
                    return@mapNotNull null
                }
                ReadyOutputPair(
                    inputUri = input.uri.toString(),
                    outputUri = Uri.fromFile(outputFile).toString()
                )
            }
        }

        val parsedDirectoryUri = parseUri(outputDirectoryUri) ?: return emptySequence()
        return inputs.asSequence().mapNotNull { input ->
            val outputUri = findChildDocumentUri(
                parentDocumentUri = parsedDirectoryUri,
                displayName = outputNameFor(outputDirectory, input),
                expectDirectory = false
            ) ?: return@mapNotNull null
            ReadyOutputPair(
                inputUri = input.uri.toString(),
                outputUri = outputUri.toString()
            )
        }
    }

    /** Where the .bak backup of [input] lives: file system or SAF documents. */
    private sealed interface BackupTarget {
        /** file:// input: original file plus its sibling .bak directory. */
        data class FileSystem(val sourceFile: File, val backupDir: File) : BackupTarget

        /** SAF document input: the parent document holding the .bak directory. */
        data class Documents(val parentUri: Uri) : BackupTarget
    }

    /**
     * Single place that derives the backup location for an input: file:// URIs
     * back up into a sibling `.bak` directory next to the original; SAF document
     * URIs back up into a `.bak` child of the parent document. Everything else
     * (simple content URIs) has no addressable backup location and returns null.
     */
    private fun backupTargetFor(input: ResolvedImageInput): BackupTarget? {
        return when {
            input.uri.scheme.equals("file", ignoreCase = true) -> {
                val sourceFile = File(
                    requireNotNull(input.uri.path) { "Invalid file uri: ${input.uri}" }
                )
                val parentFile = sourceFile.parentFile ?: return null
                BackupTarget.FileSystem(
                    sourceFile = sourceFile,
                    backupDir = File(parentFile, BACKUP_DIR_NAME)
                )
            }
            DocumentsContract.isDocumentUri(context, input.uri) -> {
                BackupTarget.Documents(
                    parentUri = findParentDocumentUri(input.uri) ?: return null
                )
            }
            else -> null
        }
    }

    private fun hasBackupForInput(input: ResolvedImageInput): Boolean {
        val target = backupTargetFor(input) ?: return false
        return findBackupMatch(target, input.displayName) != null
    }

    private fun readableBackupUriForInput(input: ResolvedImageInput): String? {
        val target = backupTargetFor(input) ?: return null
        return when (val match = findBackupMatch(target, input.displayName)) {
            is BackupMatch.FileSystem -> if (match.file.canRead()) Uri.fromFile(match.file).toString() else null
            is BackupMatch.Document -> match.uri.toString()
            null -> null
        }
    }

    /** A backup located by [findBackupMatch]: a plain file or a SAF document. */
    private sealed interface BackupMatch {
        data class FileSystem(val file: File) : BackupMatch
        data class Document(val uri: Uri, val parentDirUri: Uri) : BackupMatch
    }

    /**
     * 备份查找：先按精确 displayName 匹配；无命中再按写入侧冲突命名规则
     * `<base>_<N>.<ext>`（[outputNameWithRetrySuffix] 生成的 `name_1.ext`）
     * 在同一备份容器内枚举。多次破坏性处理会产生 `photo.jpg` / `photo_1.jpg`
     * / `photo_2.jpg` … 多份备份，多命中时取最早修改的 —— pristine original
     * 语义：恢复用户最初的原件而不是上一轮的输出。File 与 SAF 路径都实现。
     */
    private fun findBackupMatch(target: BackupTarget, displayName: String): BackupMatch? {
        return when (target) {
            is BackupTarget.FileSystem -> findFileSystemBackup(target, displayName)
            is BackupTarget.Documents -> findDocumentBackup(target, displayName)
        }
    }

    private fun findFileSystemBackup(
        target: BackupTarget.FileSystem,
        displayName: String
    ): BackupMatch.FileSystem? {
        if (!target.backupDir.exists() || !target.backupDir.isDirectory) {
            return null
        }
        val exactFile = File(target.backupDir, displayName)
        if (exactFile.exists() && exactFile.isFile) {
            return BackupMatch.FileSystem(exactFile)
        }
        val alternatePattern = backupAlternateNamePattern(displayName) ?: return null
        val files = target.backupDir.listFiles() ?: return null
        return files
            .filter { file -> file.isFile && alternatePattern.matches(file.name) }
            .minByOrNull { file -> file.lastModified() }
            ?.let { BackupMatch.FileSystem(it) }
    }

    private fun findDocumentBackup(
        target: BackupTarget.Documents,
        displayName: String
    ): BackupMatch.Document? {
        val bakDirUri = findChildDocumentUri(
            parentDocumentUri = target.parentUri,
            displayName = BACKUP_DIR_NAME,
            expectDirectory = true
        ) ?: return null
        val bakEntry = safDirectoryIndex.getOrLoad(bakDirUri, ::listChildDocuments) ?: return null
        bakEntry.findChildUri(
            displayName = displayName,
            expectDirectory = false
        )?.let { return BackupMatch.Document(uri = it, parentDirUri = bakDirUri) }

        val alternatePattern = backupAlternateNamePattern(displayName) ?: return null
        return bakEntry.findEarliestMatchingFile(alternatePattern)
            ?.let { BackupMatch.Document(uri = it.uri, parentDirUri = bakDirUri) }
    }

    /**
     * 与写入侧冲突命名（[outputNameWithRetrySuffix] → `name_1.ext`）完全同源
     * 的匹配规则：按最后一个 "." 拆 base 与扩展名（含点），N 为纯数字。
     */
    private fun backupAlternateNamePattern(displayName: String): Regex? {
        val dotIndex = displayName.lastIndexOf('.')
        val base: String
        val extension: String
        if (dotIndex <= 0 || dotIndex == displayName.lastIndex) {
            base = displayName
            extension = ""
        } else {
            base = displayName.substring(0, dotIndex)
            extension = displayName.substring(dotIndex)
        }
        if (base.isEmpty()) {
            return null
        }
        return Regex("${Regex.escape(base)}_(\\d+)${Regex.escape(extension)}")
    }

    /** One child document under a SAF parent, with the metadata restore matching needs. */
    private data class ChildDocument(
        val uri: Uri,
        val displayName: String,
        val lastModifiedMs: Long,
        val isDirectory: Boolean
    )

    /** Enumerates the children of a SAF document (findChildDocumentUri 的枚举版). */
    private fun listChildDocuments(parentDocumentUri: Uri): List<ChildDocument>? {
        return runCatching {
            val parentDocumentId = DocumentsContract.getDocumentId(parentDocumentUri)
            val childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(
                parentDocumentUri,
                parentDocumentId
            )
            val projection = arrayOf(
                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_MIME_TYPE,
                DocumentsContract.Document.COLUMN_LAST_MODIFIED
            )
            contentResolver.query(childrenUri, projection, null, null, null)?.use { cursor ->
                val idIndex = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_DOCUMENT_ID)
                val nameIndex = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
                val typeIndex = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_MIME_TYPE)
                if (idIndex == -1 || nameIndex == -1 || typeIndex == -1) {
                    return@use null
                }
                val modifiedIndex = cursor.getColumnIndex(DocumentsContract.Document.COLUMN_LAST_MODIFIED)
                buildList<ChildDocument> {
                    while (cursor.moveToNext()) {
                        val childId = cursor.getString(idIndex) ?: continue
                        val childName = cursor.getString(nameIndex) ?: continue
                        val childMime = cursor.getString(typeIndex)
                        // COLUMN_LAST_MODIFIED 在部分 provider 上可能缺失或为 null，
                        // 缺失按 0 处理（视为“最早”，偏向 pristine original）。
                        val lastModified = if (modifiedIndex >= 0 && !cursor.isNull(modifiedIndex)) {
                            cursor.getLong(modifiedIndex)
                        } else {
                            0L
                        }
                        add(
                            ChildDocument(
                                uri = DocumentsContract.buildDocumentUriUsingTree(parentDocumentUri, childId),
                                displayName = childName,
                                lastModifiedMs = lastModified,
                                isDirectory = childMime == DocumentsContract.Document.MIME_TYPE_DIR
                            )
                        )
                    }
                }
            }
        }.getOrNull()
    }

    override fun hasBackup(input: ResolvedImageInput): Boolean {
        return hasBackupForInput(input)
    }

    override fun restoreBackup(input: ResolvedImageInput): Result<Unit> {
        return runCatching {
            val target = backupTargetFor(input)
                ?: throw UnsupportedOperationException(
                    "Restore not supported for scheme: ${input.uri.scheme}"
                )
            val match = findBackupMatch(target, input.displayName)
                ?: throw IOException("No backup found for ${input.displayName}")

            when (match) {
                is BackupMatch.FileSystem -> {
                    // findBackupMatch located a file backup, so the target is
                    // the FileSystem variant; cast for sourceFile/backupDir.
                    val fsTarget = target as BackupTarget.FileSystem
                    // Copy backup over original
                    match.file.copyTo(fsTarget.sourceFile, overwrite = true)
                    // Delete backup after restore
                    match.file.delete()

                    // Cleanup .bak folder if empty
                    if (fsTarget.backupDir.list()?.isEmpty() == true) {
                        fsTarget.backupDir.delete()
                    }
                }
                is BackupMatch.Document -> {
                    val docTarget = target as BackupTarget.Documents
                    var activeMatch = match
                    var sourceStream = runCatching {
                        contentResolver.openInputStream(activeMatch.uri)
                    }.getOrNull()
                    if (sourceStream == null) {
                        // Cached backup entry may have been removed or replaced externally:
                        // invalidate parent directory index and re-resolve once from SAF.
                        safDirectoryIndex.invalidate(activeMatch.parentDirUri)
                        activeMatch = findDocumentBackup(docTarget, input.displayName)
                            ?: throw IOException("No backup found for ${input.displayName}")
                        sourceStream = contentResolver.openInputStream(activeMatch.uri)
                            ?: throw IOException("Failed to read backup file")
                    }

                    // Copy backup over original
                    sourceStream.use { stream ->
                        contentResolver.openOutputStream(input.uri, "wt")?.use { sinkStream ->
                            stream.copyTo(sinkStream)
                        } ?: throw IOException("Failed to write to original file")
                    }

                    // Delete backup after restore
                    val deleted = DocumentsContract.deleteDocument(contentResolver, activeMatch.uri)
                    if (deleted) {
                        safDirectoryIndex.recordDeleted(
                            parentDocumentUri = activeMatch.parentDirUri,
                            childUri = activeMatch.uri
                        )
                    } else {
                        safDirectoryIndex.invalidate(activeMatch.parentDirUri)
                    }

                    // Directory cleanup is harder with SAF without extra queries, skip for now
                }
            }
        }
    }

    private sealed interface CommitPayload {
        fun writeTo(outputStream: OutputStream)
        fun cleanupAfterCommit()

        class FromFile(private val file: File) : CommitPayload {
            override fun writeTo(outputStream: OutputStream) {
                file.inputStream().use { inputStream ->
                    inputStream.copyTo(outputStream)
                }
            }

            override fun cleanupAfterCommit() {
                file.delete()
            }
        }

        class FromBytes(private var bytes: ByteArray?) : CommitPayload {
            override fun writeTo(outputStream: OutputStream) {
                val data = requireNotNull(bytes) { "Encoded output bytes already released" }
                require(data.isNotEmpty()) { "Output image buffer is empty" }
                outputStream.write(data)
            }

            override fun cleanupAfterCommit() {
                bytes = null
            }
        }
    }

    override fun commitOutput(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput,
        outputFile: File
    ): Result<String> {
        return commitPayload(
            outputDirectory = outputDirectory,
            input = input,
            payload = CommitPayload.FromFile(outputFile)
        )
    }

    override fun commitOutputBytes(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput,
        encodedBytes: ByteArray
    ): Result<String> {
        if (encodedBytes.isEmpty()) {
            return Result.failure(IllegalArgumentException("Output image buffer is empty"))
        }
        val payload = CommitPayload.FromBytes(encodedBytes)
        return try {
            commitPayload(
                outputDirectory = outputDirectory,
                input = input,
                payload = payload
            )
        } finally {
            payload.cleanupAfterCommit()
        }
    }

    private fun commitPayload(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput,
        payload: CommitPayload
    ): Result<String> {
        if (outputDirectory.overwriteOriginal) {
            return commitOverwriteOriginal(outputDirectory = outputDirectory, input = input, payload = payload)
        }
        return commitAsNewOutput(
            outputDirectory = outputDirectory,
            outputName = outputNameFor(outputDirectory, input),
            payload = payload
        )
    }

    /**
     * Saves [payload] as a new entry in the output directory: SAF document
     * target when an output URI is configured, plain filesystem otherwise.
     */
    private fun commitAsNewOutput(
        outputDirectory: BatchOutputDirectory,
        outputName: String,
        payload: CommitPayload
    ): Result<String> {
        val outputDirectoryUri = outputDirectory.outputDirectoryUri.orEmpty()
        if (outputDirectoryUri.isBlank()) {
            return commitToFilesystem(
                outputDirectory = outputDirectory,
                outputName = outputName,
                payload = payload
            )
        }
        val parsedDirectoryUri = parseUri(outputDirectoryUri)
            ?: return Result.failure(IllegalArgumentException("Invalid output URI: $outputDirectoryUri"))
        return commitToContentUri(
            parentDirectoryUri = parsedDirectoryUri,
            outputName = outputName,
            payload = payload
        )
    }

    private fun commitToFilesystem(
        outputDirectory: BatchOutputDirectory,
        outputName: String,
        payload: CommitPayload
    ): Result<String> {
        return runCatching {
            val mediaStoreRelativePath = outputDirectory.mediaStoreRelativePath
                ?.takeIf { it.isNotBlank() }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && mediaStoreRelativePath != null) {
                // MediaStore 后端不依赖 File API：目录由 MediaProvider 创建，且厂商
                // ROM 上对公共 Pictures 的 exists/mkdirs 会失败，这里不得做 File 门禁；
                // 私有目录（或 Q 以下）才走传统 File 写。
                val mediaStoreUri = commitToMediaStore(
                    relativePath = normalizeMediaStoreRelativePath(mediaStoreRelativePath),
                    outputName = outputName,
                    payload = payload
                )
                payload.cleanupAfterCommit()
                return@runCatching mediaStoreUri.toString()
            }

            val targetDirectory = requireNotNull(outputDirectory.internalDirectory) {
                "Internal output directory is missing for ${outputDirectory.batchId}"
            }
            if (targetDirectory.exists() && !targetDirectory.isDirectory) {
                throw IOException("Output parent is not directory: ${targetDirectory.absolutePath}")
            }
            if (!targetDirectory.exists() && !targetDirectory.mkdirs()) {
                throw IOException("Failed to create output directory: ${targetDirectory.absolutePath}")
            }

            val targetFile = resolveAvailableTargetFile(
                targetDirectory = targetDirectory,
                outputName = outputName
            )
            if (targetFile.exists() && targetFile.isDirectory) {
                if (!targetFile.deleteRecursively()) {
                    throw IOException("Output target is directory and cannot be removed: ${targetFile.absolutePath}")
                }
            }

            writePayloadToTarget(payload = payload, targetFile = targetFile)
            payload.cleanupAfterCommit()
            notifyMediaScanner(targetFile)
            targetFile.absolutePath
        }
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    private fun commitToMediaStore(
        relativePath: String,
        outputName: String,
        payload: CommitPayload
    ): Uri {
        var lastError: Throwable? = null
        for (attempt in 0..MAX_CREATE_DOCUMENT_RETRIES) {
            val candidateName = if (attempt == 0) outputName else outputNameWithRetrySuffix(outputName, attempt)
            val insertedUri = runCatching {
                val values = ContentValues().apply {
                    put(MediaStore.Images.Media.DISPLAY_NAME, candidateName)
                    put(MediaStore.Images.Media.MIME_TYPE, mimeTypeForOutputName(candidateName))
                    put(MediaStore.Images.Media.RELATIVE_PATH, relativePath)
                    put(MediaStore.Images.Media.IS_PENDING, 1)
                }
                contentResolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, values)
            }.onFailure { throwable ->
                lastError = throwable
            }.getOrNull() ?: continue

            try {
                copyAndFlush(payload = payload) {
                    openContentOutputStream(contentResolver, insertedUri, "w")
                        ?: throw IOException("Unable to open MediaStore output stream: $insertedUri")
                }

                val publishValues = ContentValues().apply {
                    put(MediaStore.Images.Media.IS_PENDING, 0)
                }
                contentResolver.update(insertedUri, publishValues, null, null)
                mediaStoreDirectoryIndex.recordPublished(
                    normalizedRelativePath = normalizeMediaStoreRelativePath(relativePath),
                    displayName = candidateName,
                    uri = insertedUri
                )
                return insertedUri
            } catch (throwable: Throwable) {
                lastError = throwable
                runCatching {
                    contentResolver.delete(insertedUri, null, null)
                }
            }
        }
        throw IOException("Failed to commit output via MediaStore: $outputName", lastError)
    }

    private fun notifyMediaScanner(file: File) {
        runCatching {
            MediaScannerConnection.scanFile(
                appContext,
                arrayOf(file.absolutePath),
                null,
                null
            )
        }
    }

    /**
     * Streams [payload] (either a staged temp file or validated in-memory bytes)
     * into the stream opened by [open], then flushes the stream before closing.
     * Shared by every commit path.
     */
    private inline fun copyAndFlush(payload: CommitPayload, open: () -> OutputStream) {
        open().use { outputStream ->
            payload.writeTo(outputStream)
            outputStream.flush()
        }
    }

    private fun writePayloadToTarget(
        payload: CommitPayload,
        targetFile: File
    ) {
        try {
            copyAndFlush(payload = payload) { openFileOutputStream(targetFile) }
        } catch (throwable: Throwable) {
            if (!isExistsConflict(throwable)) {
                throw throwable
            }

            if (targetFile.exists() && !targetFile.delete()) {
                targetFile.deleteRecursively()
            }

            copyAndFlush(payload = payload) { openFileOutputStream(targetFile) }
        }
    }

    override fun discardOutputFile(outputFile: File) {
        if (outputFile.exists()) {
            outputFile.delete()
        }
    }

    private fun batchIdFor(
        source: String,
        modelName: String
    ): String {
        return "batch_${shortHash("$modelName|$source")}"
    }

    private fun shortHash(value: String): String {
        val digest = MessageDigest.getInstance("SHA-256").digest(value.toByteArray(Charsets.UTF_8))
        return digest.take(8).joinToString("") { byte -> "%02x".format(byte) }
    }

    private fun outputNameFor(outputDirectory: BatchOutputDirectory, input: ResolvedImageInput): String {
        val baseName = input.displayName.substringBeforeLast('.', input.displayName)
            .replace(Regex("[^A-Za-z0-9._-]"), "_")
            .take(64)
            .ifBlank { "image" }
        val extension = resolveOutputExtension(
            displayName = input.displayName,
            requested = requestedOutputFormat,
            overwriteOriginal = outputDirectory.overwriteOriginal,
            writeAvif = writeAvif,
            writeGif = writeGif
        )
        return "$baseName.$extension"
    }

    internal fun mimeTypeForOutputName(outputName: String): String {
        return when (outputName.substringAfterLast('.', "").lowercase()) {
            "jpg", "jpeg" -> JPEG_MIME_TYPE
            "webp" -> WEBP_MIME_TYPE
            "gif" -> GIF_MIME_TYPE
            "avif" -> AVIF_MIME_TYPE
            else -> PNG_MIME_TYPE
        }
    }

    private fun commitOverwriteOriginal(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput,
        payload: CommitPayload
    ): Result<String> {
        var targetUri = input.uri

        // Check for read-only URIs first (like Photo Picker)
        if (isPhotoPickerUri(targetUri)) {
            val realUri = resolveRealUriFromPicker(targetUri)
            if (realUri != null) {
                // We successfully found the real underlying URI, so we can try to overwrite it.
                targetUri = realUri
            } else {
                // Photo Picker URIs are read-only and cannot be overwritten.
                // Fallback to saving as a new file in the output directory.
                return commitAsNewOutput(
                    outputDirectory = outputDirectory,
                    outputName = outputNameFor(outputDirectory, input),
                    payload = payload
                )
            }
        }

        return runCatching {
            if (outputDirectory.backupOriginal) {
                // Backup reads from the original input.uri, which is always readable (even if it's from Picker)
                backupOriginalInput(outputDirectory = outputDirectory, input = input)
            }
            if (targetUri.scheme.equals("file", ignoreCase = true)) {
                val targetFile = File(requireNotNull(targetUri.path) { "Invalid file uri: $targetUri" })
                writePayloadToTarget(payload = payload, targetFile = targetFile)
                payload.cleanupAfterCommit()
                targetFile.absolutePath
            } else if (isMediaStoreUri(targetUri)) {
                commitOverwriteMediaStore(targetUri, payload)
                payload.cleanupAfterCommit()
                targetUri.toString()
            } else {
                copyAndFlush(payload = payload) {
                    openDocumentOutputStream(targetUri)
                }
                payload.cleanupAfterCommit()
                targetUri.toString()
            }
        }
    }

    private fun resolveRealUriFromPicker(pickerUri: Uri): Uri? {
        var displayName: String? = null
        var sizeBytes: Long? = null
        var mimeType: String? = null
        runCatching {
            val pickerProjection = arrayOf(
                MediaStore.MediaColumns.DISPLAY_NAME,
                MediaStore.MediaColumns.SIZE,
                MediaStore.MediaColumns.MIME_TYPE
            )
            contentResolver.query(pickerUri, pickerProjection, null, null, null)?.use { cursor ->
                if (cursor.moveToFirst()) {
                    val nameIndex = cursor.getColumnIndex(MediaStore.MediaColumns.DISPLAY_NAME)
                    if (nameIndex != -1 && !cursor.isNull(nameIndex)) {
                        displayName = cursor.getString(nameIndex)
                    }
                    val sizeIndex = cursor.getColumnIndex(MediaStore.MediaColumns.SIZE)
                    if (sizeIndex != -1 && !cursor.isNull(sizeIndex)) {
                        sizeBytes = cursor.getLong(sizeIndex)
                    }
                    val mimeIndex = cursor.getColumnIndex(MediaStore.MediaColumns.MIME_TYPE)
                    if (mimeIndex != -1 && !cursor.isNull(mimeIndex)) {
                        mimeType = cursor.getString(mimeIndex)
                    }
                }
            }
        }

        val resolvedName = displayName?.takeIf { it.isNotBlank() } ?: return null
        val resolvedSize = sizeBytes?.takeIf { it >= 0L } ?: return null
        val resolvedMimeType = mimeType?.takeIf { it.isNotBlank() }

        return runCatching {
            val projection = arrayOf(MediaStore.Images.Media._ID)
            val selection: String
            val selectionArgs: Array<String>
            if (resolvedMimeType != null) {
                selection =
                    "${MediaStore.Images.Media.DISPLAY_NAME} = ? " +
                        "AND ${MediaStore.Images.Media.SIZE} = ? " +
                        "AND ${MediaStore.Images.Media.MIME_TYPE} = ?"
                selectionArgs = arrayOf(resolvedName, resolvedSize.toString(), resolvedMimeType)
            } else {
                selection =
                    "${MediaStore.Images.Media.DISPLAY_NAME} = ? " +
                        "AND ${MediaStore.Images.Media.SIZE} = ?"
                selectionArgs = arrayOf(resolvedName, resolvedSize.toString())
            }
            contentResolver.query(
                MediaStore.Images.Media.EXTERNAL_CONTENT_URI,
                projection,
                selection,
                selectionArgs,
                null
            )?.use { cursor ->
                val idColumn = cursor.getColumnIndex(MediaStore.Images.Media._ID)
                if (idColumn == -1 || !cursor.moveToFirst()) {
                    return@use null
                }
                val matchedId = cursor.getLong(idColumn)
                if (cursor.moveToNext()) {
                    return@use null
                }
                ContentUris.withAppendedId(MediaStore.Images.Media.EXTERNAL_CONTENT_URI, matchedId)
            }
        }.getOrNull()
    }

    private fun isPhotoPickerUri(uri: Uri): Boolean {
        // Photo Picker authority is often "com.android.providers.media.photopicker".
        // However, on some systems (like MIUI/HyperOS), the authority might be "media"
        // while the path contains "photopicker" or starts with "/picker".
        val authority = uri.authority
        val path = uri.path
        return authority?.contains("photopicker", ignoreCase = true) == true ||
                path?.contains("photopicker", ignoreCase = true) == true ||
                path?.startsWith("/picker") == true
    }

    private fun isMediaStoreUri(uri: Uri): Boolean {
        // Regular MediaStore authority is "media".
        // We ensure it's specifically the media authority and NOT photopicker.
        return uri.authority == MediaStore.AUTHORITY && !isPhotoPickerUri(uri)
    }

    private fun commitToContentUri(
        parentDirectoryUri: Uri,
        outputName: String,
        payload: CommitPayload
    ): Result<String> {
        return runCatching {
            val mimeType = mimeTypeForOutputName(outputName)
            val resolved = findOrCreateChildDocument(
                parentDocumentUri = parentDirectoryUri,
                displayName = outputName,
                mimeType = mimeType,
                expectDirectory = false
            )
            var outputDocumentUri = resolved.uri
            val outputStream = try {
                openDocumentOutputStream(outputDocumentUri)
            } catch (openFailure: Throwable) {
                if (!resolved.fromCache) {
                    throw openFailure
                }
                safDirectoryIndex.invalidate(parentDirectoryUri)
                outputDocumentUri = findOrCreateChildDocument(
                    parentDocumentUri = parentDirectoryUri,
                    displayName = outputName,
                    mimeType = mimeType,
                    expectDirectory = false
                ).uri
                openDocumentOutputStream(outputDocumentUri)
            }

            copyAndFlush(payload = payload) { outputStream }

            payload.cleanupAfterCommit()
            outputDocumentUri.toString()
        }
    }

    private fun commitOverwriteMediaStore(uri: Uri, payload: CommitPayload) {
        val values = ContentValues().apply {
            put(MediaStore.Images.Media.IS_PENDING, 1)
        }

        try {
            contentResolver.update(uri, values, null, null)
        } catch (e: Exception) {
            // Ignore if IS_PENDING update fails (e.g. on older Android versions or read-only items)
        }

        try {
            copyAndFlush(payload = payload) {
                openContentOutputStream(contentResolver, uri, "wt")
                    ?: throw IOException("Unable to open output stream: $uri (pending=1)")
            }
        } finally {
            values.clear()
            values.put(MediaStore.Images.Media.IS_PENDING, 0)
            try {
                contentResolver.update(uri, values, null, null)
            } catch (e: Exception) {
                // Ignore failure to clear IS_PENDING
            }
        }
    }

    private fun backupOriginalInput(
        outputDirectory: BatchOutputDirectory,
        input: ResolvedImageInput
    ) {
        when (val target = backupTargetFor(input)) {
            is BackupTarget.FileSystem -> {
                if (!target.sourceFile.exists()) {
                    throw IOException(
                        "Source file does not exist for backup: ${target.sourceFile.absolutePath}"
                    )
                }
                if (!target.backupDir.exists() && !target.backupDir.mkdirs()) {
                    throw IOException("Failed to create backup directory: ${target.backupDir.absolutePath}")
                }
                val backupFile = resolveAvailableTargetFile(
                    targetDirectory = target.backupDir,
                    outputName = input.displayName
                )
                target.sourceFile.copyTo(backupFile, overwrite = false)
            }
            is BackupTarget.Documents -> {
                // For SAF (like tree selections)
                var bakDir = findOrCreateChildDocument(
                    parentDocumentUri = target.parentUri,
                    displayName = BACKUP_DIR_NAME,
                    mimeType = DocumentsContract.Document.MIME_TYPE_DIR,
                    expectDirectory = true,
                    allowAlternateNameOnConflict = false
                )
                val mimeType = contentResolver.getType(input.uri) ?: "application/octet-stream"
                var backupDoc = try {
                    findOrCreateChildDocument(
                        parentDocumentUri = bakDir.uri,
                        displayName = input.displayName,
                        mimeType = mimeType,
                        expectDirectory = false,
                        allowAlternateNameOnConflict = true
                    )
                } catch (createFailure: Throwable) {
                    if (!bakDir.fromCache) {
                        throw createFailure
                    }
                    safDirectoryIndex.invalidate(target.parentUri)
                    safDirectoryIndex.invalidate(bakDir.uri)
                    bakDir = findOrCreateChildDocument(
                        parentDocumentUri = target.parentUri,
                        displayName = BACKUP_DIR_NAME,
                        mimeType = DocumentsContract.Document.MIME_TYPE_DIR,
                        expectDirectory = true,
                        allowAlternateNameOnConflict = false
                    )
                    findOrCreateChildDocument(
                        parentDocumentUri = bakDir.uri,
                        displayName = input.displayName,
                        mimeType = mimeType,
                        expectDirectory = false,
                        allowAlternateNameOnConflict = true
                    )
                }
                val source = contentResolver.openInputStream(input.uri)
                    ?: throw IOException("Unable to read original file for backup: ${input.uri}")
                source.use { inputStream ->
                    var sink = runCatching {
                        contentResolver.openOutputStream(backupDoc.uri)
                    }.getOrNull()
                    if (sink == null && backupDoc.fromCache) {
                        safDirectoryIndex.invalidate(bakDir.uri)
                        backupDoc = findOrCreateChildDocument(
                            parentDocumentUri = bakDir.uri,
                            displayName = input.displayName,
                            mimeType = mimeType,
                            expectDirectory = false,
                            allowAlternateNameOnConflict = true
                        )
                        sink = contentResolver.openOutputStream(backupDoc.uri)
                    }
                    val resolvedSink = sink
                        ?: throw IOException("Unable to open backup file for writing: ${backupDoc.uri}")
                    resolvedSink.use { output ->
                        inputStream.copyTo(output)
                    }
                }
            }
            null -> {
                // Fallback for simple content URIs
                val backupBaseRootDir = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    fallbackRootOutputDir
                } else {
                    defaultOutputRootDir()
                }
                val backupOutputRootDir = File(backupBaseRootDir, BACKUP_ROOT_DIR)
                val backupDir = File(backupOutputRootDir, outputDirectory.batchId)
                if (!backupDir.exists() && !backupDir.mkdirs()) {
                    throw IOException("Failed to create backup directory: ${backupDir.absolutePath}")
                }
                val backupFile = resolveAvailableTargetFile(targetDirectory = backupDir, outputName = input.displayName)

                val source = contentResolver.openInputStream(input.uri)
                    ?: throw IOException("Unable to read original file for backup: ${input.uri}")
                source.use { inputStream ->
                    backupFile.outputStream().use { sink ->
                        inputStream.copyTo(sink)
                    }
                }
            }
        }
    }

    private fun findParentDocumentUri(childUri: Uri): Uri? {
        return runCatching {
            // Document IDs look like "treeId:path/to/file.ext"
            val documentId = DocumentsContract.getDocumentId(childUri)
            if (!documentId.contains(':')) return null
            val root = documentId.substringBefore(':')
            val path = documentId.substringAfter(':')

            // If it's directly in the root, the parent is the root
            if (!path.contains('/')) {
                return DocumentsContract.buildDocumentUriUsingTree(childUri, "$root:")
            }

            val parentPath = path.substringBeforeLast('/')
            val parentDocumentId = "$root:$parentPath"
            return DocumentsContract.buildDocumentUriUsingTree(childUri, parentDocumentId)
        }.getOrNull()
    }

    private fun ensureSubDirectory(
        rootTreeUri: Uri,
        directoryName: String
    ): Uri? {
        return runCatching {
            val rootDocumentId = DocumentsContract.getTreeDocumentId(rootTreeUri)
            val rootDocumentUri = DocumentsContract.buildDocumentUriUsingTree(rootTreeUri, rootDocumentId)
            findOrCreateChildDocumentUri(
                parentDocumentUri = rootDocumentUri,
                displayName = directoryName,
                mimeType = DocumentsContract.Document.MIME_TYPE_DIR,
                expectDirectory = true,
                allowAlternateNameOnConflict = false
            )
        }.getOrNull()
    }

    private fun rootDocumentUriFromTreeUri(rootTreeUri: Uri): Uri? {
        return runCatching {
            val rootDocumentId = DocumentsContract.getTreeDocumentId(rootTreeUri)
            DocumentsContract.buildDocumentUriUsingTree(rootTreeUri, rootDocumentId)
        }.getOrNull()
    }

    private fun sourceFolderName(source: String): String? {
        val decodedSources = InputSourceSpec.decode(source)
        if (decodedSources != null) {
            return null
        }

        val parsedUri = parseUri(source.trim())
        if (parsedUri != null && !parsedUri.scheme.isNullOrBlank()) {
            if (DocumentsContract.isTreeUri(parsedUri)) {
                val documentId = runCatching {
                    DocumentsContract.getTreeDocumentId(parsedUri)
                }.getOrNull().orEmpty()
                val treeName = documentId.substringAfter(':', documentId)
                    .substringAfterLast('/')
                return sanitizeFolderName(treeName)
            }

            if (parsedUri.scheme.equals("file", ignoreCase = true)) {
                val directory = parsedUri.path?.let { path -> File(path) }
                if (directory != null && directory.isDirectory) {
                    return sanitizeFolderName(directory.name)
                }
            }

            return null
        }

        val sourceFile = File(source)
        if (!sourceFile.isDirectory) {
            return null
        }
        return sanitizeFolderName(sourceFile.name)
    }

    private fun sanitizeFolderName(rawName: String): String? {
        val normalized = rawName
            .trim()
            .replace(Regex("[\\\\/:*?\"<>|]"), "_")
            .take(80)
        return normalized.ifBlank { null }
    }

    private fun resolveAvailableTargetFile(
        targetDirectory: File,
        outputName: String
    ): File {
        val directTarget = File(targetDirectory, outputName)
        if (!directTarget.exists()) {
            return directTarget
        }
        if (directTarget.isDirectory) {
            return directTarget
        }

        for (attempt in 1..MAX_CREATE_DOCUMENT_RETRIES) {
            val candidate = File(targetDirectory, outputNameWithRetrySuffix(outputName, attempt))
            if (!candidate.exists()) {
                return candidate
            }
            if (candidate.isDirectory) {
                return candidate
            }
        }

        return File(targetDirectory, outputNameWithRetrySuffix(outputName, MAX_CREATE_DOCUMENT_RETRIES + 1))
    }

    private data class ResolvedChildDocument(
        val uri: Uri,
        val fromCache: Boolean
    )

    private fun findOrCreateChildDocumentUri(
        parentDocumentUri: Uri,
        displayName: String,
        mimeType: String,
        expectDirectory: Boolean,
        allowAlternateNameOnConflict: Boolean = true
    ): Uri = findOrCreateChildDocument(
        parentDocumentUri = parentDocumentUri,
        displayName = displayName,
        mimeType = mimeType,
        expectDirectory = expectDirectory,
        allowAlternateNameOnConflict = allowAlternateNameOnConflict
    ).uri

    private fun findOrCreateChildDocument(
        parentDocumentUri: Uri,
        displayName: String,
        mimeType: String,
        expectDirectory: Boolean,
        allowAlternateNameOnConflict: Boolean = true
    ): ResolvedChildDocument {
        findChildDocumentUri(
            parentDocumentUri = parentDocumentUri,
            displayName = displayName,
            expectDirectory = expectDirectory
        )?.let { existingUri ->
            return ResolvedChildDocument(uri = existingUri, fromCache = true)
        }

        var createFailure: Throwable? = null
        createAndRecordChildDocument(
            parentDocumentUri = parentDocumentUri,
            displayName = displayName,
            mimeType = mimeType,
            isDirectory = expectDirectory,
            onFailure = { createFailure = it }
        )?.let { createdUri ->
            return ResolvedChildDocument(uri = createdUri, fromCache = false)
        }

        // Creation failed (e.g. external conflict / stale cache): invalidate and refresh once from SAF.
        val refreshedEntry = safDirectoryIndex.refresh(parentDocumentUri, ::listChildDocuments)
        refreshedEntry?.findChildUri(
            displayName = displayName,
            expectDirectory = expectDirectory
        )?.let { existingUri ->
            return ResolvedChildDocument(uri = existingUri, fromCache = false)
        }

        val conflictByName = createFailure?.message?.let { message ->
            message.contains("EEXIST", ignoreCase = true) ||
                message.contains("exists", ignoreCase = true)
        } == true
        if (allowAlternateNameOnConflict && !expectDirectory && conflictByName) {
            for (attempt in 1..MAX_CREATE_DOCUMENT_RETRIES) {
                val candidateName = outputNameWithRetrySuffix(displayName, attempt)
                findChildDocumentUri(
                    parentDocumentUri = parentDocumentUri,
                    displayName = candidateName,
                    expectDirectory = false
                )?.let { existingUri ->
                    return ResolvedChildDocument(uri = existingUri, fromCache = true)
                }
                createAndRecordChildDocument(
                    parentDocumentUri = parentDocumentUri,
                    displayName = candidateName,
                    mimeType = mimeType,
                    isDirectory = false
                )?.let { candidateUri ->
                    return ResolvedChildDocument(uri = candidateUri, fromCache = false)
                }
            }
        }

        val messageSuffix = createFailure?.message?.let { message -> ": $message" }.orEmpty()
        throw IOException("Failed to create output document: $displayName$messageSuffix", createFailure)
    }

    private fun createAndRecordChildDocument(
        parentDocumentUri: Uri,
        displayName: String,
        mimeType: String,
        isDirectory: Boolean,
        onFailure: ((Throwable) -> Unit)? = null
    ): Uri? {
        val createdUri = runCatching {
            DocumentsContract.createDocument(
                contentResolver,
                parentDocumentUri,
                mimeType,
                displayName
            )
        }.onFailure { throwable ->
            onFailure?.invoke(throwable)
        }.getOrNull() ?: return null

        safDirectoryIndex.recordCreated(
            parentDocumentUri = parentDocumentUri,
            child = ChildDocument(
                uri = createdUri,
                displayName = displayName,
                lastModifiedMs = System.currentTimeMillis(),
                isDirectory = isDirectory
            )
        )
        return createdUri
    }

    private fun outputNameWithRetrySuffix(
        outputName: String,
        attempt: Int
    ): String {
        val dotIndex = outputName.lastIndexOf('.')
        if (dotIndex <= 0 || dotIndex == outputName.lastIndex) {
            return "${outputName}_$attempt"
        }
        val base = outputName.substring(0, dotIndex)
        val extension = outputName.substring(dotIndex)
        return "${base}_$attempt$extension"
    }

    private fun openDocumentOutputStream(documentUri: Uri): OutputStream {
        // Prefer "wt" (Write + Truncate) for overwriting behavior.
        // Some providers might not support it, so we fallback.
        val modes = arrayOf("wt", "rwt", "w")
        var lastError: Throwable? = null
        for (mode in modes) {
            val stream = runCatching {
                openContentOutputStream(contentResolver, documentUri, mode)
            }.onFailure { throwable ->
                lastError = throwable
            }.getOrNull()
            if (stream != null) {
                return stream
            }
        }
        throw IOException("Failed to open document output stream for $documentUri", lastError)
    }

    private fun findChildDocumentUri(
        parentDocumentUri: Uri,
        displayName: String,
        expectDirectory: Boolean
    ): Uri? {
        val entry = safDirectoryIndex.getOrLoad(parentDocumentUri, ::listChildDocuments) ?: return null
        return entry.findChildUri(
            displayName = displayName,
            expectDirectory = expectDirectory
        )
    }

    /**
     * Thread-safe, bounded LRU + idle-TTL in-memory index of SAF directory children,
     * keyed by parent directory URI string.
     *
     * Lock hierarchy (strictly ordered to prevent deadlocks):
     *   per-directory lock (dirLocks) -> cacheLock -> DirectoryIndexEntry monitor
     */
    private class SafDirectoryIndex(
        private val clockMs: () -> Long,
        private val maxCachedDirectories: Int,
        private val cacheIdleTtlMs: Long
    ) {
        private val cacheLock = Any()
        private val dirLocks = ConcurrentHashMap<String, Any>()
        private val entries = object : LinkedHashMap<String, DirectoryIndexEntry>(16, 0.75f, true) {
            override fun removeEldestEntry(
                eldest: MutableMap.MutableEntry<String, DirectoryIndexEntry>
            ): Boolean = size > maxCachedDirectories
        }
        private var activeScopeCount = 0
        private var clearGeneration = 0L

        fun beginScope(): AutoCloseable {
            synchronized(cacheLock) {
                if (activeScopeCount == 0) {
                    entries.clear()
                    clearGeneration++
                }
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

        fun invalidate(parentDocumentUri: Uri) {
            val parentKey = parentDocumentUri.toString()
            val dirLock = dirLocks.computeIfAbsent(parentKey) { Any() }
            synchronized(dirLock) {
                synchronized(cacheLock) {
                    entries.remove(parentKey)
                }
            }
        }

        fun getOrLoad(
            parentDocumentUri: Uri,
            loader: (Uri) -> List<ChildDocument>?
        ): DirectoryIndexEntry? {
            val parentKey = parentDocumentUri.toString()
            val now = clockMs()
            synchronized(cacheLock) {
                getOrEvictLocked(parentKey, now)?.let { return it }
            }

            val dirLock = dirLocks.computeIfAbsent(parentKey) { Any() }
            synchronized(dirLock) {
                val nowAfterLock = clockMs()
                val genBeforeLoad: Long
                synchronized(cacheLock) {
                    getOrEvictLocked(parentKey, nowAfterLock)?.let { return it }
                    genBeforeLoad = clearGeneration
                }
                return loadAndStore(parentKey, parentDocumentUri, genBeforeLoad, loader)
            }
        }

        fun refresh(
            parentDocumentUri: Uri,
            loader: (Uri) -> List<ChildDocument>?
        ): DirectoryIndexEntry? {
            val parentKey = parentDocumentUri.toString()
            val dirLock = dirLocks.computeIfAbsent(parentKey) { Any() }
            synchronized(dirLock) {
                val genBeforeLoad = synchronized(cacheLock) {
                    entries.remove(parentKey)
                    clearGeneration
                }
                return loadAndStore(parentKey, parentDocumentUri, genBeforeLoad, loader)
            }
        }

        fun recordCreated(parentDocumentUri: Uri, child: ChildDocument) {
            findActiveEntry(parentDocumentUri)?.putChild(child)
        }

        fun recordDeleted(parentDocumentUri: Uri, childUri: Uri) {
            findActiveEntry(parentDocumentUri)?.removeByUri(childUri)
        }

        private fun getOrEvictLocked(parentKey: String, nowMs: Long): DirectoryIndexEntry? {
            val existing = entries[parentKey] ?: return null
            if (!isExpired(existing, nowMs)) {
                existing.lastAccessedMs = nowMs
                return existing
            }
            entries.remove(parentKey)
            return null
        }

        private fun loadAndStore(
            parentKey: String,
            parentDocumentUri: Uri,
            genBeforeLoad: Long,
            loader: (Uri) -> List<ChildDocument>?
        ): DirectoryIndexEntry? {
            val children = loader(parentDocumentUri) ?: return null
            val loadedAt = clockMs()
            val newEntry = DirectoryIndexEntry.from(children, loadedAt)
            synchronized(cacheLock) {
                if (clearGeneration == genBeforeLoad) {
                    entries[parentKey] = newEntry
                }
            }
            return newEntry
        }

        private fun findActiveEntry(parentDocumentUri: Uri): DirectoryIndexEntry? {
            val parentKey = parentDocumentUri.toString()
            val now = clockMs()
            return synchronized(cacheLock) {
                val existing = entries[parentKey]
                if (existing != null && !isExpired(existing, now)) {
                    existing.lastAccessedMs = now
                    existing
                } else {
                    null
                }
            }
        }

        private fun isExpired(entry: DirectoryIndexEntry, nowMs: Long): Boolean {
            return cacheIdleTtlMs > 0L && (nowMs - entry.lastAccessedMs) > cacheIdleTtlMs
        }
    }

    private class DirectoryIndexEntry(
        var lastAccessedMs: Long
    ) {
        private val filesByName = HashMap<String, MutableList<ChildDocument>>()
        private val dirsByName = HashMap<String, MutableList<ChildDocument>>()

        @Synchronized
        fun findChildUri(displayName: String, expectDirectory: Boolean): Uri? {
            val map = if (expectDirectory) dirsByName else filesByName
            return map[displayName]?.firstOrNull()?.uri
        }

        @Synchronized
        fun findEarliestMatchingFile(pattern: Regex): ChildDocument? {
            var earliest: ChildDocument? = null
            for (bucket in filesByName.values) {
                for (child in bucket) {
                    if (!pattern.matches(child.displayName)) {
                        continue
                    }
                    if (earliest == null || child.lastModifiedMs < earliest.lastModifiedMs) {
                        earliest = child
                    }
                }
            }
            return earliest
        }

        @Synchronized
        fun putChild(child: ChildDocument) {
            val map = if (child.isDirectory) dirsByName else filesByName
            val bucket = map.getOrPut(child.displayName) { mutableListOf() }
            val existingIndex = bucket.indexOfFirst { it.uri == child.uri }
            if (existingIndex >= 0) {
                bucket[existingIndex] = child
            } else {
                bucket.add(child)
            }
        }

        @Synchronized
        fun removeByUri(uri: Uri): Boolean {
            return removeFromMap(filesByName, uri) || removeFromMap(dirsByName, uri)
        }

        private fun removeFromMap(
            map: HashMap<String, MutableList<ChildDocument>>,
            uri: Uri
        ): Boolean {
            val iterator = map.entries.iterator()
            while (iterator.hasNext()) {
                val entry = iterator.next()
                val bucket = entry.value
                val removed = bucket.removeAll { it.uri == uri }
                if (removed) {
                    if (bucket.isEmpty()) {
                        iterator.remove()
                    }
                    return true
                }
            }
            return false
        }

        companion object {
            fun from(children: List<ChildDocument>, loadedAtMs: Long): DirectoryIndexEntry {
                val entry = DirectoryIndexEntry(lastAccessedMs = loadedAtMs)
                for (child in children) {
                    entry.putChild(child)
                }
                return entry
            }
        }
    }

    /**
     * Thread-safe, bounded LRU + idle-TTL in-memory index of MediaStore directory outputs,
     * keyed by normalized [MediaStore.Images.Media.RELATIVE_PATH].
     *
     * Lock hierarchy (strictly ordered to prevent deadlocks):
     *   per-path lock (pathLocks) -> cacheLock -> MediaStoreDirectoryEntry monitor
     */
    private class MediaStoreDirectoryIndex(
        private val clockMs: () -> Long,
        private val maxCachedDirectories: Int,
        private val cacheIdleTtlMs: Long
    ) {
        private val cacheLock = Any()
        private val pathLocks = ConcurrentHashMap<String, Any>()
        private val entries = object : LinkedHashMap<String, MediaStoreDirectoryEntry>(16, 0.75f, true) {
            override fun removeEldestEntry(
                eldest: MutableMap.MutableEntry<String, MediaStoreDirectoryEntry>
            ): Boolean = size > maxCachedDirectories
        }
        private var activeScopeCount = 0
        private var clearGeneration = 0L

        fun beginScope(): AutoCloseable {
            synchronized(cacheLock) {
                if (activeScopeCount == 0) {
                    entries.clear()
                    clearGeneration++
                }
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

        fun getOrLoad(
            normalizedRelativePath: String,
            loader: (String) -> Map<String, Uri>?
        ): MediaStoreDirectoryEntry? {
            if (normalizedRelativePath.isBlank()) {
                return null
            }
            val now = clockMs()
            synchronized(cacheLock) {
                getOrEvictLocked(normalizedRelativePath, now)?.let { return it }
            }

            val pathLock = pathLocks.computeIfAbsent(normalizedRelativePath) { Any() }
            synchronized(pathLock) {
                val nowAfterLock = clockMs()
                val genBeforeLoad: Long
                synchronized(cacheLock) {
                    getOrEvictLocked(normalizedRelativePath, nowAfterLock)?.let { return it }
                    genBeforeLoad = clearGeneration
                }
                val loaded = loader(normalizedRelativePath) ?: return null
                val loadedAt = clockMs()
                val newEntry = MediaStoreDirectoryEntry.from(loaded, loadedAt)
                synchronized(cacheLock) {
                    if (clearGeneration == genBeforeLoad) {
                        entries[normalizedRelativePath] = newEntry
                    }
                }
                return newEntry
            }
        }

        fun recordPublished(
            normalizedRelativePath: String,
            displayName: String,
            uri: Uri
        ) {
            if (normalizedRelativePath.isBlank() || displayName.isBlank()) {
                return
            }
            findActiveEntry(normalizedRelativePath)?.putFile(displayName, uri)
        }

        private fun getOrEvictLocked(
            normalizedRelativePath: String,
            nowMs: Long
        ): MediaStoreDirectoryEntry? {
            val existing = entries[normalizedRelativePath] ?: return null
            if (!isExpired(existing, nowMs)) {
                existing.lastAccessedMs = nowMs
                return existing
            }
            entries.remove(normalizedRelativePath)
            return null
        }

        private fun findActiveEntry(normalizedRelativePath: String): MediaStoreDirectoryEntry? {
            val now = clockMs()
            return synchronized(cacheLock) {
                val existing = entries[normalizedRelativePath]
                if (existing != null && !isExpired(existing, now)) {
                    existing.lastAccessedMs = now
                    existing
                } else {
                    null
                }
            }
        }

        private fun isExpired(entry: MediaStoreDirectoryEntry, nowMs: Long): Boolean {
            return cacheIdleTtlMs > 0L && (nowMs - entry.lastAccessedMs) > cacheIdleTtlMs
        }
    }

    private class MediaStoreDirectoryEntry(
        var lastAccessedMs: Long
    ) {
        private val filesByName = HashMap<String, Uri>()

        @Synchronized
        fun findUri(displayName: String): Uri? = filesByName[displayName]

        @Synchronized
        fun putFile(displayName: String, uri: Uri) {
            filesByName[displayName] = uri
        }

        companion object {
            fun from(files: Map<String, Uri>, loadedAtMs: Long): MediaStoreDirectoryEntry {
                val entry = MediaStoreDirectoryEntry(lastAccessedMs = loadedAtMs)
                entry.filesByName.putAll(files)
                return entry
            }
        }
    }

    private fun parseUri(rawValue: String): Uri? {
        if (rawValue.isBlank()) {
            return null
        }
        return runCatching { rawValue.toUri() }.getOrNull()
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    private fun findMediaStoreOutputUri(
        relativePath: String,
        displayName: String
    ): Uri? {
        val normalizedRelativePath = normalizeMediaStoreRelativePath(relativePath)
        if (normalizedRelativePath.isBlank()) {
            return null
        }
        val entry = mediaStoreDirectoryIndex.getOrLoad(
            normalizedRelativePath = normalizedRelativePath,
            loader = ::listMediaStoreDirectoryOutputs
        ) ?: return null
        return entry.findUri(displayName)
    }

    @RequiresApi(Build.VERSION_CODES.Q)
    private fun listMediaStoreDirectoryOutputs(normalizedRelativePath: String): Map<String, Uri>? {
        if (normalizedRelativePath.isBlank()) {
            return null
        }
        val trimmedRelativePath = normalizedRelativePath.trimEnd('/')
        return runCatching {
            val projection = arrayOf(
                MediaStore.Images.Media._ID,
                MediaStore.Images.Media.DISPLAY_NAME,
                MediaStore.Images.Media.IS_PENDING
            )
            val selection =
                "${MediaStore.Images.Media.RELATIVE_PATH} = ? OR ${MediaStore.Images.Media.RELATIVE_PATH} = ?"
            val selectionArgs = arrayOf(normalizedRelativePath, trimmedRelativePath)
            contentResolver.query(
                MediaStore.Images.Media.EXTERNAL_CONTENT_URI,
                projection,
                selection,
                selectionArgs,
                null
            )?.use { cursor ->
                val idColumn = cursor.getColumnIndex(MediaStore.Images.Media._ID)
                val nameColumn = cursor.getColumnIndex(MediaStore.Images.Media.DISPLAY_NAME)
                if (idColumn == -1 || nameColumn == -1) {
                    return@use null
                }
                val pendingColumn = cursor.getColumnIndex(MediaStore.Images.Media.IS_PENDING)
                val outputs = HashMap<String, Uri>()
                while (cursor.moveToNext()) {
                    if (pendingColumn != -1 && !cursor.isNull(pendingColumn) && cursor.getInt(pendingColumn) != 0) {
                        continue
                    }
                    val displayName = cursor.getString(nameColumn)
                    if (displayName.isNullOrBlank()) {
                        continue
                    }
                    val uri = ContentUris.withAppendedId(
                        MediaStore.Images.Media.EXTERNAL_CONTENT_URI,
                        cursor.getLong(idColumn)
                    )
                    outputs.putIfAbsent(displayName, uri)
                }
                outputs
            }
        }.getOrNull()
    }

    private fun resolveMediaStoreRelativePath(
        resumeDirectory: String,
        sourceFolderName: String?
    ): String? {
        if (resumeDirectory.isBlank()) {
            return buildMediaStoreRelativePath(sourceFolderName)
        }
        val rootPrefix = "${Environment.DIRECTORY_PICTURES}/$OUTPUT_ROOT_DIR"
        val trimmed = resumeDirectory.trim().trimEnd('/')
        val legacyMarker = "/$rootPrefix/"
        val subPath = when {
            trimmed == rootPrefix -> ""
            trimmed.startsWith("$rootPrefix/") -> trimmed.removePrefix("$rootPrefix/").trim('/')
            trimmed.endsWith("/$rootPrefix") -> ""
            trimmed.contains(legacyMarker) -> trimmed.substringAfter(legacyMarker).trim('/')
            else -> return null
        }
        return if (subPath.isNotBlank()) {
            buildMediaStoreRelativePath(subPath)
        } else {
            buildMediaStoreRelativePath(sourceFolderName)
        }
    }

    private fun buildMediaStoreRelativePath(subPath: String?): String {
        val cleanedSubPath = subPath?.trim()?.trim('/')
        return buildString {
            append(Environment.DIRECTORY_PICTURES)
            append('/')
            append(OUTPUT_ROOT_DIR)
            append('/')
            if (!cleanedSubPath.isNullOrBlank()) {
                append(cleanedSubPath)
                append('/')
            }
        }
    }

    private fun normalizeMediaStoreRelativePath(relativePath: String): String {
        val trimmed = relativePath.trim().trim('/')
        return if (trimmed.isEmpty()) "" else "$trimmed/"
    }

    @Suppress("DEPRECATION")
    private fun legacyPublicRootOutputDir(): File? {
        return if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            File(
                Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_PICTURES),
                OUTPUT_ROOT_DIR
            )
        } else {
            null
        }
    }

    private fun defaultOutputRootDir(): File {
        // Q 以下无 MediaStore RELATIVE_PATH，仍走传统 File 写（权限仅申请到 P）。
        val publicDir = legacyPublicRootOutputDir()
        if (publicDir != null) {
            val publicReady = runCatching {
                publicDir.exists() || publicDir.mkdirs()
            }.getOrDefault(false)
            if (publicReady) {
                return publicDir
            }
        }

        val fallbackReady = runCatching {
            fallbackRootOutputDir.exists() || fallbackRootOutputDir.mkdirs()
        }.getOrDefault(false)
        if (fallbackReady) {
            return fallbackRootOutputDir
        }

        return publicDir ?: fallbackRootOutputDir
    }

    companion object {
        private const val OUTPUT_ROOT_DIR = "Upix"
        private const val BACKUP_ROOT_DIR = "original_backups"
        private const val BACKUP_DIR_NAME = ".bak"
        private const val TEMP_OUTPUT_ROOT_DIR = "outputs_temp"
        private const val PNG_MIME_TYPE = "image/png"
        private const val JPEG_MIME_TYPE = "image/jpeg"
        private const val WEBP_MIME_TYPE = "image/webp"
        private const val GIF_MIME_TYPE = "image/gif"
        private const val AVIF_MIME_TYPE = "image/avif"
        private const val CONTENT_SCHEME_PREFIX = "content://"
        private const val MAX_CREATE_DOCUMENT_RETRIES = 99
        private const val DEFAULT_MAX_CACHED_DIRECTORIES = 64
        private const val DEFAULT_CACHE_IDLE_TTL_MS = 30_000L
    }
}
