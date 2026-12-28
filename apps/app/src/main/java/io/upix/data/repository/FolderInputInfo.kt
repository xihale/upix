package io.upix.data.repository

import android.content.Context
import android.provider.DocumentsContract
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import androidx.core.net.toUri

/**
 * 文件夹输入源的轻量查询：给 UI 的「这是整个文件夹」标识（舞台角标、
 * 预览信息栏）用。「添加文件夹」选入的源是 SAF 树 URI；与处理时的完整
 * 解析（InputSourceRepository，逐图解码探测）不同，这里只按 MIME/扩展名
 * 枚举计数、不做解码探测，大文件夹也能即时刷新。
 */
object FolderInputInfo {

    /** 源是否为「添加文件夹」选入的 SAF 树 URI。 */
    fun isFolderSource(source: String): Boolean {
        val uri = runCatching { source.trim().toUri() }.getOrNull() ?: return false
        return uri.scheme?.lowercase() == "content" && DocumentsContract.isTreeUri(uri)
    }

    /**
     * 统计文件夹内可处理的图片数，复用 [InputSourceRepository] 的共享 SAF 树枚举路径。
     * 非文件夹源、无权限或枚举失败返回 null，UI 回退为不带计数的「文件夹」文案。
     */
    suspend fun countImages(
        context: Context,
        source: String,
        nested: Boolean = true,
        inputSourceResolver: InputSourceResolver? = null
    ): Int? {
        if (!isFolderSource(source)) {
            return null
        }
        return withContext(Dispatchers.IO) {
            val resolver = inputSourceResolver ?: InputSourceRepository(
                context = context.applicationContext,
                logRepository = LogRepository()
            )
            resolver.countFolderImages(source = source, nested = nested)
        }
    }
}
