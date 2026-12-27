package io.upix.data.repository

import io.upix.data.model.RemoteModel
import java.io.File
import java.io.InputStream
import java.io.IOException
import java.net.HttpURLConnection
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.MalformedURLException
import java.net.Socket
import java.net.SocketTimeoutException
import java.net.URI
import java.net.URISyntaxException
import java.net.URL
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.security.MessageDigest
import java.util.Locale
import java.util.TimeZone
import java.util.zip.ZipInputStream
import javax.net.ssl.HttpsURLConnection
import javax.net.ssl.SSLSocket
import javax.net.ssl.SSLSocketFactory
import kotlin.coroutines.coroutineContext
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext
import org.json.JSONException
import org.json.JSONObject

/** Typed failure categories for remote catalog fetches and model downloads. */
enum class ModelReleaseFailureReason {
    NETWORK_TIMEOUT,
    NETWORK_ERROR,
    HTTP_STATUS,
    INVALID_MANIFEST,
    CHECKSUM_MISMATCH,
    INVALID_ARCHIVE,
    STORAGE_ERROR
}

/**
 * Structured failure thrown by [ModelReleaseRepository].
 *
 * Extends [IOException] so diagnostic messages remain logged verbatim in [LogRepository]
 * while callers map [reason] / [httpStatus] to localized user-facing copy without exposing
 * URLs, filesystem paths, or SHA-256 digests.
 */
class ModelReleaseException(
    val reason: ModelReleaseFailureReason,
    val httpStatus: Int? = null,
    diagnosticMessage: String,
    cause: Throwable? = null
) : IOException(diagnosticMessage, cause)

/**
 * Shared 3-source model mirror contract matching `share/core/model_downloader.{hpp,cpp}`.
 */
enum class ModelSource(
    val id: String,
    val baseUrl: String
) {
    HF_MIRROR(
        id = "hf-mirror",
        baseUrl = "https://hf-mirror.com/xihale/upix-models/resolve/main"
    ),
    HUGGING_FACE(
        id = "hf",
        baseUrl = "https://huggingface.co/xihale/upix-models/resolve/main"
    ),
    GITHUB(
        id = "github",
        baseUrl = "https://github.com/xihale/upix/releases/download/models"
    );

    fun manifestUrl(): String = "$baseUrl/manifest.json"

    fun modelZipUrl(modelName: String): String = "$baseUrl/$modelName.zip"

    /** Ordered primary -> fallback chain matching `upix::model_source_chain`. */
    fun fallbackChain(): List<ModelSource> = when (this) {
        HF_MIRROR -> listOf(HF_MIRROR, HUGGING_FACE, GITHUB)
        HUGGING_FACE -> listOf(HUGGING_FACE, GITHUB)
        GITHUB -> listOf(GITHUB, HUGGING_FACE)
    }

    companion object {
        fun fromId(id: String?): ModelSource? {
            val normalized = id?.trim()?.lowercase(Locale.ROOT) ?: return null
            return when (normalized) {
                "hf-mirror" -> HF_MIRROR
                "hf", "huggingface" -> HUGGING_FACE
                "github" -> GITHUB
                else -> null
            }
        }

        fun isChinaLocale(
            locale: Locale = Locale.getDefault(),
            timeZoneId: String = TimeZone.getDefault().id
        ): Boolean {
            if (isChinaTimeZone(timeZoneId)) return true
            if (locale.country.equals("CN", ignoreCase = true)) return true
            val tag = locale.toLanguageTag()
            return tag.contains("zh-CN", ignoreCase = true) ||
                tag.contains("zh-Hans", ignoreCase = true)
        }

        fun defaultForLocale(
            locale: Locale = Locale.getDefault(),
            timeZoneId: String = TimeZone.getDefault().id
        ): ModelSource = if (isChinaLocale(locale, timeZoneId)) HF_MIRROR else HUGGING_FACE

        fun isOfficialModelUrl(url: String): Boolean =
            url.isBlank() || entries.any { url.startsWith(it.baseUrl) }

        private fun isChinaTimeZone(tz: String): Boolean =
            tz.contains("Asia/Shanghai", ignoreCase = true) ||
                tz.contains("Asia/Chongqing", ignoreCase = true) ||
                tz.contains("Asia/Harbin", ignoreCase = true) ||
                tz.contains("Asia/Urumqi", ignoreCase = true) ||
                tz.contains("/PRC", ignoreCase = true) ||
                tz.equals("PRC", ignoreCase = true)
    }
}

/**
 * 多源模型发布客户端：支持 HF-Mirror / Hugging Face / GitHub 自动回退，
 * 拉取 manifest.json 并下载/校验/安装模型。
 *
 * 与核心实现 (share/core/model_downloader.cpp) 共享同一发布布局：
 *   manifest.json          — {"version":1,"models":[{name,scale,size_bytes,sha256,url}]}
 *   <model-name>.zip       — DEFLATE zip：<name>.param + <name>.bin
 *
 * 网络策略：
 *   - HF-Mirror 与 Hugging Face 走标准 Android HttpsURLConnection（完整系统 TLS 校验）；
 *   - GitHub 端点优先走 RawHttpsFetcher（固定 IP + SNI 剥离以绕过国内阻断，仍保留完整
 *     证书链与 HostnameVerifier 校验），失败时自动回退标准 HttpsURLConnection；
 *   - 任意主源失败时沿 ModelSource.fallbackChain() 自动切换到下一镜像。
 *
 * 下载流式写入 models 目录下的 .part 临时文件，校验 sha256 后解压到 .part
 * 暂存名，成对校验通过才改名就位。就位时旧文件先在同目录内改名成 .bak 备份，
 * 换新失败即把备份放回原位——要么整套新模型、要么整套旧模型。任一步失败都
 * 清理本次事务自己创建的临时/暂存文件并返回错误信息（取消例外：
 * CancellationException 清理 .part 后向上抛出，供调用方协程走标准取消路径）。
 * 临时/暂存/备份名都按模型名派生（发布 zip 的条目名即 `<name>.param`/`<name>.bin`），
 * 故同一模型的下载必须由调用方串行化——现有调用方 ModelsViewModel 已用
 * per-model 门闩（downloads/downloadJobs）保证，不同模型之间互不干扰。
 */
open class ModelReleaseRepository internal constructor(
    private val logRepository: LogRepository,
    private val sourceBaseUrlOverride: ((ModelSource) -> String)? = null
) {
    constructor(logRepository: LogRepository) : this(logRepository, null)

    /** 按主源及回退链拉取 manifest.json；全部镜像失败时返回 [ModelReleaseException] 供上层映射本地化文案。 */
    open suspend fun fetchRemoteModels(
        primarySource: ModelSource = ModelSource.defaultForLocale()
    ): Result<List<RemoteModel>> = withContext(Dispatchers.IO) {
        runCatching {
            var lastError: Throwable? = null
            for (source in primarySource.fallbackChain()) {
                coroutineContext.ensureActive()
                val url = "${baseUrlFor(source)}/manifest.json"
                try {
                    val body = httpGetText(url, source)
                    val models = try {
                        parseManifest(body)
                    } catch (throwable: Throwable) {
                        if (throwable is ModelReleaseException) throw throwable
                        throw ModelReleaseException(
                            reason = ModelReleaseFailureReason.INVALID_MANIFEST,
                            diagnosticMessage = throwable.message ?: "invalid manifest",
                            cause = throwable
                        )
                    }
                    logRepository.info(
                        "ModelReleaseRepository",
                        "Manifest fetched from ${source.id}"
                    )
                    return@runCatching models
                } catch (ce: CancellationException) {
                    throw ce
                } catch (throwable: Throwable) {
                    val classified = classifyNetworkFailure(throwable)
                    lastError = classified
                    logRepository.debug(
                        "ModelReleaseRepository",
                        "Manifest fetch from ${source.id} failed: ${classified.message}"
                    )
                }
            }
            throw lastError ?: ModelReleaseException(
                reason = ModelReleaseFailureReason.NETWORK_ERROR,
                diagnosticMessage = "failed to fetch manifest"
            )
        }.onFailure { throwable ->
            if (throwable is CancellationException) throw throwable
            logRepository.error("ModelReleaseRepository", "Fetch manifest failed: ${throwable.message}")
        }
    }

    /**
     * 下载并安装一个远程模型到 modelsDirectory。onProgress 收到
     * (已下载字节, 总字节或 0)，节流为总量已知的 ≥1% 步进或 ≥100ms 间隔
     * （总量未知仅按时间），循环结束后校验前补发一次最终值。协程取消时
     * 抛 CancellationException（.part 已清理）。成功返回安装后的模型名。
     */
    open suspend fun downloadModel(
        model: RemoteModel,
        modelsDirectory: File,
        primarySource: ModelSource = ModelSource.defaultForLocale(),
        onProgress: (Long, Long) -> Unit
    ): Result<String> = withContext(Dispatchers.IO) {
        runCatching {
            if (!modelsDirectory.exists() && !modelsDirectory.mkdirs()) {
                throw ModelReleaseException(
                    reason = ModelReleaseFailureReason.STORAGE_ERROR,
                    diagnosticMessage = "cannot create ${modelsDirectory.absolutePath}"
                )
            }
            return@runCatching downloadAndInstall(model, modelsDirectory, primarySource, onProgress)
        }.onFailure { throwable ->
            // 取消不是下载失败：让 CancellationException 穿透 Result 边界重新抛出，
            // 调用方协程才能走标准取消清理（.part 已在 downloadAndInstall 内删除）。
            if (throwable is CancellationException) throw throwable
            logRepository.error("ModelReleaseRepository", "Download ${model.name} failed: ${throwable.message}")
        }
    }

    private fun baseUrlFor(source: ModelSource): String =
        sourceBaseUrlOverride?.invoke(source) ?: source.baseUrl

    private fun isOfficialOrOverriddenUrl(url: String): Boolean {
        if (ModelSource.isOfficialModelUrl(url)) return true
        val override = sourceBaseUrlOverride ?: return false
        return ModelSource.entries.any { url.startsWith(override(it)) }
    }

    /** 失败路径专用：删除本次事务创建的暂存文件；文件不存在时 delete 返回 false，无副作用。 */
    private fun deleteStagingFiles(staged: List<Pair<File, File>>) {
        staged.forEach { (stagingFile, _) -> stagingFile.delete() }
    }

    /** 下载（支持镜像回退）→sha256 校验→解压→就位，任一步失败抛异常并清理本次事务的临时/暂存文件（就位阶段还会回滚旧文件）。 */
    private suspend fun downloadAndInstall(
        model: RemoteModel,
        modelsDirectory: File,
        primarySource: ModelSource,
        onProgress: (Long, Long) -> Unit
    ): String {
        val candidates: List<Pair<ModelSource, String>> = if (isOfficialOrOverriddenUrl(model.url)) {
            primarySource.fallbackChain().map { source ->
                source to "${baseUrlFor(source)}/${model.name}.zip"
            }
        } else {
            listOf(primarySource to model.url)
        }

        // 1 & 2. 按镜像链流式下载到 .part 临时文件并校验 sha256；失败自动回退下一镜像。
        val zipFile = File(modelsDirectory, "${model.name}.zip.part")
        val expected = model.sha256.lowercase(Locale.ROOT)
        var lastError: Throwable? = null
        var downloadedOk = false

        for ((source, candidateUrl) in candidates) {
            coroutineContext.ensureActive()
            val digest = MessageDigest.getInstance("SHA-256")
            var downloaded = 0L
            var total = 0L
            try {
                openUrl(parseUrl(candidateUrl), source).use { response ->
                    if (response.status != HttpURLConnection.HTTP_OK) {
                        throw ModelReleaseException(
                            reason = ModelReleaseFailureReason.HTTP_STATUS,
                            httpStatus = response.status,
                            diagnosticMessage = "HTTP ${response.status} for $candidateUrl"
                        )
                    }
                    total = response.contentLength
                    response.body.use { input ->
                        val output = try {
                            zipFile.outputStream()
                        } catch (storageFailure: IOException) {
                            throw ModelReleaseException(
                                reason = ModelReleaseFailureReason.STORAGE_ERROR,
                                diagnosticMessage = storageFailure.message
                                    ?: "cannot open ${zipFile.absolutePath}",
                                cause = storageFailure
                            )
                        }
                        output.use { out ->
                            val buffer = ByteArray(DOWNLOAD_BUFFER_BYTES)
                            var lastEmittedBytes = 0L
                            var lastEmitNanos = System.nanoTime()
                            while (true) {
                                // 协作式取消：让 cancelDownload 能中止阻塞读取；抛出后
                                // 由下方 catch 删除 .part 再向上传播。
                                coroutineContext.ensureActive()
                                val read = input.read(buffer)
                                if (read < 0) break
                                try {
                                    out.write(buffer, 0, read)
                                } catch (storageFailure: IOException) {
                                    throw ModelReleaseException(
                                        reason = ModelReleaseFailureReason.STORAGE_ERROR,
                                        diagnosticMessage = storageFailure.message
                                            ?: "failed writing ${zipFile.absolutePath}",
                                        cause = storageFailure
                                    )
                                }
                                digest.update(buffer, 0, read)
                                downloaded += read
                                // 进度节流：总量已知时累计 ≥1% 才上报；总量未知（无
                                // Content-Length，total==0）仅按时间间隔上报。避免每个
                                // 64KB 块都触发调用方的整表状态更新。
                                val now = System.nanoTime()
                                val percentReached = total > 0L &&
                                    (downloaded - lastEmittedBytes) * 100L >= total
                                val intervalReached = now - lastEmitNanos >= PROGRESS_EMIT_INTERVAL_NS
                                if (percentReached || intervalReached) {
                                    onProgress(downloaded, total)
                                    lastEmittedBytes = downloaded
                                    lastEmitNanos = now
                                }
                            }
                        }
                    }
                }

                // 收尾上报：节流可能吞掉最后一次更新，循环结束后强制补发最终值（校验前），
                // 保证进度条走到头。
                onProgress(downloaded, total)

                // sha256 校验（与 manifest 互验，manifest 由发布脚本生成）。
                val actual = digest.digest().toHexString()
                if (actual != expected) {
                    zipFile.delete()
                    throw ModelReleaseException(
                        reason = ModelReleaseFailureReason.CHECKSUM_MISMATCH,
                        diagnosticMessage = "sha256 mismatch: expected $expected, got $actual"
                    )
                }

                downloadedOk = true
                break
            } catch (ce: CancellationException) {
                zipFile.delete()
                throw ce
            } catch (throwable: Throwable) {
                zipFile.delete()
                val classified = classifyNetworkFailure(throwable)
                if (classified.reason == ModelReleaseFailureReason.STORAGE_ERROR) {
                    throw classified
                }
                lastError = classified
                logRepository.debug(
                    "ModelReleaseRepository",
                    "Download ${model.name} from ${source.id} failed: ${classified.message}"
                )
            }
        }

        if (!downloadedOk) {
            throw lastError ?: ModelReleaseException(
                reason = ModelReleaseFailureReason.NETWORK_ERROR,
                diagnosticMessage = "download failed for ${model.name}"
            )
        }

        // 3. 先解压到 .part 暂存名，两组文件都写全、且同名成对后再改名就位。
        // 解压中途失败（IO 错误 / 取消 / 磁盘满 / zip 数据损坏）既不会在模型
        // 目录里留下半截 .param/.bin（discoverModels 只认 .param 结尾，重名
        // 配对后会把截断的模型交给 native 引擎），也不会覆盖正在使用的旧模型。
        val staged = mutableListOf<Pair<File, File>>()
        try {
            ZipInputStream(zipFile.inputStream().buffered()).use { zip ->
                val buffer = ByteArray(DOWNLOAD_BUFFER_BYTES)
                var entry = zip.nextEntry
                while (entry != null) {
                    val name = entry.name.replace('\\', '/').trim('/')
                    if (!entry.isDirectory &&
                        !name.contains("..") &&
                        (name.endsWith(".param") || name.endsWith(".bin"))
                    ) {
                        val base = name.substringAfterLast('/')
                        val stagingFile = File(modelsDirectory, "$base$STAGING_SUFFIX")
                        // 先登记再写：写中途失败（磁盘满、zip 截断）时，失败路径
                        // 才知道该删哪个文件——否则刚写的半截暂存会留在目录里。
                        staged += stagingFile to File(modelsDirectory, base)
                        val output = try {
                            stagingFile.outputStream()
                        } catch (storageFailure: IOException) {
                            throw ModelReleaseException(
                                reason = ModelReleaseFailureReason.STORAGE_ERROR,
                                diagnosticMessage = storageFailure.message
                                    ?: "cannot open ${stagingFile.absolutePath}",
                                cause = storageFailure
                            )
                        }
                        output.use { out ->
                            while (true) {
                                val read = zip.read(buffer)
                                if (read < 0) break
                                try {
                                    out.write(buffer, 0, read)
                                } catch (storageFailure: IOException) {
                                    throw ModelReleaseException(
                                        reason = ModelReleaseFailureReason.STORAGE_ERROR,
                                        diagnosticMessage = storageFailure.message
                                            ?: "failed writing ${stagingFile.absolutePath}",
                                        cause = storageFailure
                                    )
                                }
                            }
                        }
                    }
                    zip.closeEntry()
                    entry = zip.nextEntry
                }
            }
        } catch (extractionFailure: Throwable) {
            deleteStagingFiles(staged)
            if (extractionFailure is CancellationException || extractionFailure is ModelReleaseException) {
                throw extractionFailure
            }
            throw ModelReleaseException(
                reason = ModelReleaseFailureReason.INVALID_ARCHIVE,
                diagnosticMessage = extractionFailure.message ?: "failed to extract model archive",
                cause = extractionFailure
            )
        } finally {
            zipFile.delete()
        }
        val paramCount = staged.count { (_, installedFile) -> installedFile.name.endsWith(".param") }
        val binCount = staged.count { (_, installedFile) -> installedFile.name.endsWith(".bin") }
        // 同名才成对：A.param + B.bin 条目数是 1+1，但装上去 discoverModels
        // 按同名配对，只会得到一个永远配不上的孤儿 .param。
        val pairedNameCount = staged
            .map { (_, installedFile) -> installedFile.name.substringBeforeLast('.') }
            .toSet()
            .size
        if (staged.size != 2 || paramCount != 1 || binCount != 1 || pairedNameCount != 1) {
            deleteStagingFiles(staged)
            throw ModelReleaseException(
                reason = ModelReleaseFailureReason.INVALID_ARCHIVE,
                diagnosticMessage =
                    "zip did not contain one .param + one .bin with the same name " +
                        "(got ${staged.size} entries: ${staged.map { (_, installedFile) -> installedFile.name }})"
            )
        }

        // 4. 就位：旧文件先在同目录内改名成 backup（rename，不复制数据），换新
        // 全部成功后才删备份；任一步失败即把备份按原路放回，保证“要么整套新
        // 模型、要么整套旧模型”，不会留下新 .param + 旧 .bin 的错配。
        val backups = mutableListOf<Pair<File, File>>()
        try {
            staged.forEach { (stagingFile, installedFile) ->
                if (installedFile.exists()) {
                    if (!installedFile.isFile) {
                        // 非普通文件（目录等）不能改名当备份：它会挡住 install，
                        // 就算成功挪走也会作为备份残留在目录里。
                        throw ModelReleaseException(
                            reason = ModelReleaseFailureReason.STORAGE_ERROR,
                            diagnosticMessage =
                                "cannot install ${installedFile.name}: occupied by a non-regular file"
                        )
                    }
                    val backupFile = File(modelsDirectory, "${installedFile.name}$BACKUP_SUFFIX")
                    Files.move(
                        installedFile.toPath(),
                        backupFile.toPath(),
                        StandardCopyOption.REPLACE_EXISTING
                    )
                    backups += backupFile to installedFile
                }
                Files.move(
                    stagingFile.toPath(),
                    installedFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING
                )
            }
        } catch (installFailure: Throwable) {
            // 回滚：逆序把备份放回原位（覆盖刚换上的新文件）。放回失败就保留
            // 备份文件——它是旧内容唯一完好的副本，只是暂时换个名字。
            backups.asReversed().forEach { (backupFile, installedFile) ->
                try {
                    Files.move(
                        backupFile.toPath(),
                        installedFile.toPath(),
                        StandardCopyOption.REPLACE_EXISTING
                    )
                } catch (restoreFailure: Throwable) {
                    installFailure.addSuppressed(restoreFailure)
                }
            }
            deleteStagingFiles(staged)
            if (installFailure is CancellationException || installFailure is ModelReleaseException) {
                throw installFailure
            }
            throw ModelReleaseException(
                reason = ModelReleaseFailureReason.STORAGE_ERROR,
                diagnosticMessage = installFailure.message ?: "failed to install model files",
                cause = installFailure
            )
        }
        backups.forEach { (backupFile, _) -> backupFile.delete() }

        logRepository.info(
            "ModelReleaseRepository",
            "Downloaded ${model.name} (${model.sizeBytes} bytes) into ${modelsDirectory.absolutePath}"
        )
        return model.name
    }

    private fun httpGetText(url: String, source: ModelSource): String {
        openUrl(parseUrl(url), source).use { response ->
            if (response.status != HttpURLConnection.HTTP_OK) {
                throw ModelReleaseException(
                    reason = ModelReleaseFailureReason.HTTP_STATUS,
                    httpStatus = response.status,
                    diagnosticMessage = "HTTP ${response.status} for $url"
                )
            }
            return response.body.bufferedReader().use { it.readText() }
        }
    }

    private fun classifyNetworkFailure(throwable: Throwable): ModelReleaseException =
        when (throwable) {
            is ModelReleaseException -> throwable
            is SocketTimeoutException -> ModelReleaseException(
                reason = ModelReleaseFailureReason.NETWORK_TIMEOUT,
                diagnosticMessage = throwable.message ?: "network timeout",
                cause = throwable
            )
            else -> ModelReleaseException(
                reason = ModelReleaseFailureReason.NETWORK_ERROR,
                diagnosticMessage = throwable.message ?: throwable::class.simpleName.orEmpty(),
                cause = throwable
            )
        }

    /**
     * 按镜像源选择传输通道：
     *   - HF_MIRROR / HUGGING_FACE 始终使用标准 Android HttpsURLConnection（完整系统 TLS 校验）；
     *   - GITHUB 的 https 端点优先使用 RawHttpsFetcher（固定 IP + SNI 剥离），失败后自动回退标准 HTTPS。
     */
    private fun openUrl(url: URL, source: ModelSource): HttpResponse {
        if (source == ModelSource.GITHUB && url.protocol == "https") {
            return try {
                RawHttpsFetcher().get(url)
            } catch (rawFailure: IOException) {
                logRepository.debug(
                    "ModelReleaseRepository",
                    "RawHttpsFetcher failed for $url, falling back to standard HTTPS: ${rawFailure.message}"
                )
                StandardHttpsFetcher().get(url)
            }
        }
        return StandardHttpsFetcher().get(url)
    }

    private interface HttpResponse : AutoCloseable {
        val status: Int
        val contentLength: Long
        val body: InputStream
    }

    /**
     * 标准 Android HttpsURLConnection 客户端（保留完整系统证书链与 HostnameVerifier 校验）。
     * 手动跟随 3xx 重定向以支持跨主机跳转并在每一跳强制校检协议。
     */
    private class StandardHttpsFetcher {
        class Response(
            override val status: Int,
            override val contentLength: Long,
            override val body: InputStream,
            private val connection: HttpURLConnection
        ) : HttpResponse {
            override fun close() {
                runCatching { body.close() }
                runCatching { connection.disconnect() }
            }
        }

        fun get(url: URL, redirectsLeft: Int = MAX_REDIRECTS): Response {
            if (redirectsLeft < 0) throw IOException("too many redirects for $url")
            val host = requireNotNull(url.host)
            val loopbackHttp = url.protocol != "https" &&
                (host == "127.0.0.1" || host == "localhost" || host == "[::1]" || host == "::1")
            if (!loopbackHttp && url.protocol != "https") {
                throw IllegalArgumentException("only https is supported: $url")
            }

            val connection = (url.openConnection() as HttpURLConnection).apply {
                requestMethod = "GET"
                connectTimeout = CONNECT_TIMEOUT_MS
                readTimeout = READ_TIMEOUT_MS
                instanceFollowRedirects = false
                setRequestProperty("User-Agent", "upix-android/0.1")
                setRequestProperty("Accept", "*/*")
            }

            try {
                val status = connection.responseCode
                if (status in 300..399) {
                    val location = connection.getHeaderField("Location")
                        ?: throw IOException("redirect without Location ($status)")
                    connection.disconnect()
                    return get(resolveRedirectUrl(url, location), redirectsLeft - 1)
                }
                val contentLength = connection.contentLengthLong.takeIf { it > 0L } ?: 0L
                val stream = if (status in 200..299) {
                    connection.inputStream
                } else {
                    connection.errorStream ?: java.io.ByteArrayInputStream(ByteArray(0))
                }
                return Response(status, contentLength, stream, connection)
            } catch (throwable: Throwable) {
                runCatching { connection.disconnect() }
                throw throwable
            }
        }

        private companion object {
            const val MAX_REDIRECTS = 5
        }
    }

    /**
     * GitHub 专用裸 HTTPS 客户端。绕过 HttpURLConnection 的原因：其内部 TLS 升级会按
     * 真实主机名回填 SNI，GFW 据此掐断连接（表现为超时），自定义
     * SSLSocketFactory 无法阻止。这里自己完成 TCP→TLS→HTTP：
     *   - TCP 直连固定 IP 表地址（绕过 DNS 污染）；
     *   - 以 InetAddress 建 TLS 连接，默认不携带 SNI；若 CDN 因此返回
     *     错误默认证书，再携 SNI 重试（证书校验始终完整执行）；
     *   - 握手后用平台默认 HostnameVerifier 核对证书与目标域名；
     *   - 手动跟随 3xx 重定向。
     */
    private class RawHttpsFetcher {
        class Response(
            override val status: Int,
            val headers: Map<String, String>,
            override val body: InputStream,
            private val socket: Socket
        ) : HttpResponse {
            override val contentLength: Long
                get() = header("content-length")?.toLongOrNull() ?: 0L

            override fun close() {
                runCatching { body.close() }
                runCatching { socket.close() }
            }

            fun header(name: String): String? = headers[name.lowercase(Locale.ROOT)]
        }

        fun get(url: URL, redirectsLeft: Int = MAX_REDIRECTS): Response {
            if (redirectsLeft < 0) throw IOException("too many redirects for $url")
            val host = requireNotNull(url.host)
            val port = if (url.port > 0) url.port else url.defaultPort
            // 生产路径只接受 https；仅明文 http 的回环地址放行，专供本地测试桩。
            val loopbackHttp = url.protocol != "https" &&
                (host == "127.0.0.1" || host == "localhost" || host == "[::1]" || host == "::1")
            if (!loopbackHttp && url.protocol != "https") {
                throw IllegalArgumentException("only https is supported: $url")
            }

            val socket: Socket = if (loopbackHttp) {
                // 明文回环连接：跳过固定 IP/TLS，直接 TCP。
                Socket().apply {
                    soTimeout = READ_TIMEOUT_MS
                    connect(
                        InetSocketAddress(InetAddress.getByName(host), port),
                        CONNECT_TIMEOUT_MS
                    )
                }
            } else {
                val ip = fixedIpFor(host) ?: InetAddress.getByName(host)
                try {
                    connectTls(ip, port, host, sendSni = false)
                } catch (verifyFailure: IOException) {
                    if (verifyFailure.message?.startsWith("hostname verification") == true) {
                        connectTls(ip, port, host, sendSni = true)
                    } else {
                        throw verifyFailure
                    }
                }
            }

            try {
                val request = buildString {
                    append("GET ").append(url.file.ifEmpty { "/" }).append(" HTTP/1.1\r\n")
                    append("Host: ").append(host).append("\r\n")
                    append("User-Agent: upix-android/0.1\r\n")
                    append("Accept: */*\r\n")
                    append("Connection: close\r\n\r\n")
                }
                socket.getOutputStream().write(request.toByteArray(Charsets.US_ASCII))
                socket.getOutputStream().flush()

                // 头部与正文必须共用同一个输入流：若用 BufferedReader 解析头部，
                // 其预读缓冲会吞掉正文首字节（小响应常整包进缓冲），再从裸
                // socket.getInputStream() 读正文只会得到空流（sha256 必然失配）。
                val input = socket.getInputStream().buffered()
                val statusLine = readIsoLine(input)
                    ?: throw IOException("empty response from $host")
                val status = statusLine.split(" ").getOrNull(1)?.toIntOrNull()
                    ?: throw IOException("malformed status line: $statusLine")
                val headers = mutableMapOf<String, String>()
                while (true) {
                    val line = readIsoLine(input) ?: break
                    if (line.isEmpty()) break
                    val idx = line.indexOf(':')
                    if (idx > 0) {
                        headers[line.substring(0, idx).trim().lowercase(Locale.ROOT)] =
                            line.substring(idx + 1).trim()
                    }
                }

                if (status in 300..399) {
                    val location = headers["location"]
                        ?: throw IOException("redirect without Location ($status)")
                    socket.close()
                    return get(resolveRedirectUrl(url, location), redirectsLeft - 1)
                }

                val body = if (headers["transfer-encoding"]?.equals("chunked", true) == true) {
                    ChunkedInputStream(input)
                } else {
                    input
                }
                return Response(status, headers, body, socket)
            } catch (throwable: Throwable) {
                runCatching { socket.close() }
                throw throwable
            }
        }

        /** TCP 直连固定 IP → TLS 握手（可选 SNI）→ 平台默认校验器核对证书域名。 */
        private fun connectTls(ip: InetAddress, port: Int, host: String, sendSni: Boolean): SSLSocket {
            val plain = Socket()
            try {
                plain.connect(InetSocketAddress(ip, port), CONNECT_TIMEOUT_MS)
                plain.soTimeout = READ_TIMEOUT_MS
                val factory = SSLSocketFactory.getDefault() as SSLSocketFactory
                // InetAddress 重载：TLS ClientHello 默认不携带 SNI。
                val s = factory.createSocket(plain, ip.hostAddress, port, true) as SSLSocket
                if (sendSni) {
                    // Conscrypt 专有 API，反射调用以避免编译期依赖。
                    runCatching {
                        s.javaClass.methods.firstOrNull { it.name == "setHostname" }
                            ?.invoke(s, host)
                    }
                }
                s.startHandshake()
                val verified = HttpsURLConnection.getDefaultHostnameVerifier()
                    .verify(host, s.session)
                if (!verified) {
                    runCatching { s.close() }
                    throw IOException("hostname verification failed for $host via $ip")
                }
                return s
            } catch (throwable: Throwable) {
                runCatching { plain.close() }
                throw throwable
            }
        }

        private companion object {
            const val MAX_REDIRECTS = 5
        }
    }

    /** RFC 7230 chunked 传输解码流（最小实现，仅覆盖本客户端场景）。 */
    private class ChunkedInputStream(private val input: InputStream) : InputStream() {
        private var remaining = 0L
        private var done = false

        override fun read(): Int = read(ByteArray(1), 0, 1).let { if (it < 0) -1 else it }

        override fun read(buffer: ByteArray, offset: Int, length: Int): Int {
            if (done) return -1
            if (remaining <= 0) {
                remaining = readChunkSize()
                if (remaining == 0L) {
                    // 尾随头部直到空行。
                    while (readIsoLine(input)?.isNotEmpty() == true) { /* drain trailers */ }
                    done = true
                    return -1
                }
            }
            val n = input.read(buffer, offset, minOf(length.toLong(), remaining).toInt())
            if (n < 0) throw IOException("truncated chunked body")
            remaining -= n
            if (remaining == 0L) {
                val cr = input.read()
                val lf = input.read()
                if (cr != '\r'.code || lf != '\n'.code) {
                    throw IOException("malformed chunk terminator")
                }
            }
            return n
        }

        private fun readChunkSize(): Long {
            val sizeLine = readIsoLine(input) ?: throw IOException("missing chunk size")
            val rawSize = sizeLine.substringBefore(';').trim()
            // 非法 hex（恶意/损坏响应）统一包装成 IOException，与该流的其它
            // 解析错误同型，交给上层既有的 IOException 处理路径。
            return try {
                rawSize.toLong(16)
            } catch (e: NumberFormatException) {
                throw IOException("malformed chunk size: \"$rawSize\"", e)
            }
        }
    }

    private fun ByteArray.toHexString(): String =
        joinToString("") { "%02x".format(it) }

    private companion object {
        const val CONNECT_TIMEOUT_MS = 8_000
        const val READ_TIMEOUT_MS = 15_000
        const val DOWNLOAD_BUFFER_BYTES = 64 * 1024

        /**
         * 解压暂存后缀：`X.param.part` / `X.bin.part`。模型发现按扩展名
         * `.param` 匹配，暂存名不会被扫描到（见 ModelRepository.discoverModels）。
         */
        const val STAGING_SUFFIX = ".part"

        /**
         * 就位期间的旧文件备份后缀：`X.param.bak` / `X.bin.bak`（同目录 rename，
         * 不复制数据，成功即删、失败即回滚）。扩展名同样不是 .param/.bin，
         * 不会被模型扫描到。
         */
        const val BACKUP_SUFFIX = ".bak"

        /** 进度上报的时间下限（100ms）：总量未知时唯一的节流依据。 */
        const val PROGRESS_EMIT_INTERVAL_NS = 100_000_000L
    }
}

/**
 * GitHub 固定 IP 表（绕过 DNS 污染）。键带 "*" 前缀表示后缀通配：
 * "*github.com" 匹配 github.com 及其全部子域。查询精确优先、通配其次。
 */
private val GITHUB_FIXED_IPS: Map<String, String> = mapOf(
    "api.github.com" to "20.205.243.168",
    "codeload.github.com" to "20.205.243.165",
    "community.github.com" to "140.82.114.17",
    "docs.github.com" to "185.199.110.154",
    "objects-origin.githubusercontent.com" to "140.82.113.22",
    "resources.github.com" to "185.199.108.133",
    "services.github.com" to "140.82.113.18",
    "support.github.com" to "185.199.108.133",
    "*github.com" to "20.27.177.113",
    "*githubusercontent.com" to "185.199.108.133"
)

/** 固定 IP 表查询：精确匹配优先，其次 "*" 后缀通配（须以 "." 分界）；未命中返回 null。 */
private fun fixedIpFor(host: String): InetAddress? {
    GITHUB_FIXED_IPS[host]?.let { return InetAddress.getByName(it) }
    return GITHUB_FIXED_IPS.entries.firstOrNull { (pattern, _) ->
        val suffix = pattern.removePrefix("*")
        pattern.startsWith("*") && (host == suffix || host.endsWith(".$suffix"))
    }?.let { (_, ip) -> InetAddress.getByName(ip) }
}

/** 单行上限：正常头部/chunk 行远小于此，超限视为恶意或损坏的响应。 */
private const val ISO_LINE_MAX_LENGTH = 64 * 1024

/**
 * 按字节读一行（ISO-8859-1 的 byte→char 恒等解码），LF 结束并剥掉尾部 CR；
 * 边界 EOF 时返回 null。不做任何超前缓冲：调用方在头部解析结束后，
 * 同一流原样作为响应正文继续读取。行长超过 [ISO_LINE_MAX_LENGTH] 时抛
 * IOException，避免恶意响应用无 LF 的超长行把内存吃光。
 */
internal fun readIsoLine(input: InputStream): String? {
    val sb = StringBuilder()
    while (true) {
        val b = input.read()
        if (b == -1) return if (sb.isEmpty()) null else sb.toString()
        if (b == '\n'.code) return sb.toString().removeSuffix("\r")
        sb.append(b.toChar())
        if (sb.length > ISO_LINE_MAX_LENGTH) {
            throw IOException("line exceeds $ISO_LINE_MAX_LENGTH bytes without LF")
        }
    }
}

/** Parse an absolute URL via [URI] so callers avoid deprecated [URL] constructors. */
internal fun parseUrl(raw: String): URL =
    try {
        URI(raw).toURL()
    } catch (e: URISyntaxException) {
        throw MalformedURLException(e.message ?: "invalid URL: $raw").apply { initCause(e) }
    } catch (e: IllegalArgumentException) {
        throw MalformedURLException(e.message ?: "invalid URL: $raw").apply { initCause(e) }
    }

/** Resolve a redirect Location header against [base] via [URI], throwing [MalformedURLException] on failure. */
internal fun resolveRedirectUrl(base: URL, location: String): URL =
    try {
        base.toURI().resolve(location).toURL()
    } catch (e: URISyntaxException) {
        throw MalformedURLException(e.message ?: "invalid redirect URL: $location").apply { initCause(e) }
    } catch (e: IllegalArgumentException) {
        throw MalformedURLException(e.message ?: "invalid redirect URL: $location").apply { initCause(e) }
    }

/** 解析 manifest.json 文本；版本不支持或字段缺失时抛 [ModelReleaseException]。 */
internal fun parseManifest(body: String): List<RemoteModel> {
    val root = try {
        JSONObject(body)
    } catch (e: JSONException) {
        throw ModelReleaseException(
            reason = ModelReleaseFailureReason.INVALID_MANIFEST,
            diagnosticMessage = e.message ?: "malformed manifest json",
            cause = e
        )
    }
    val version = root.optInt("version", 0)
    if (version != 1) {
        throw ModelReleaseException(
            reason = ModelReleaseFailureReason.INVALID_MANIFEST,
            diagnosticMessage = "unsupported manifest version $version (this build understands version 1)"
        )
    }
    return try {
        root.getJSONArray("models").let { array ->
            List(array.length()) { index ->
                val entry = array.getJSONObject(index)
                RemoteModel(
                    name = entry.getString("name"),
                    scale = entry.optInt("scale", 2),
                    sizeBytes = entry.optLong("size_bytes", 0L),
                    sha256 = entry.getString("sha256"),
                    url = entry.getString("url")
                )
            }
        }
    } catch (e: JSONException) {
        throw ModelReleaseException(
            reason = ModelReleaseFailureReason.INVALID_MANIFEST,
            diagnosticMessage = e.message ?: "missing required manifest field",
            cause = e
        )
    }
}
