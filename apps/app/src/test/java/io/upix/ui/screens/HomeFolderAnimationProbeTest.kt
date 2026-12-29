package io.upix.ui.screens

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.provider.DocumentsContract
import java.io.ByteArrayInputStream
import java.util.concurrent.atomic.AtomicInteger
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.Shadows.shadowOf
import org.robolectric.shadows.ShadowContentResolver

@RunWith(RobolectricTestRunner::class)
class HomeFolderAnimationProbeTest {

    private fun animatedGifBytes(): ByteArray = byteArrayOf(
        0x47, 0x49, 0x46, 0x38, 0x39, 0x61,
        0x02, 0x00, 0x02, 0x00,
        0x80.toByte(), 0x00, 0x00,
        0x00, 0x00, 0x00, 0xFF.toByte(), 0xFF.toByte(), 0xFF.toByte(),
        0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
        0x02, 0x02, 0x4C, 0x01, 0x00,
        0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
        0x02, 0x02, 0x4C, 0x01, 0x00,
        0x3B
    )

    private fun staticGifBytes(): ByteArray = byteArrayOf(
        0x47, 0x49, 0x46, 0x38, 0x39, 0x61,
        0x02, 0x00, 0x02, 0x00,
        0x80.toByte(), 0x00, 0x00,
        0x00, 0x00, 0x00, 0xFF.toByte(), 0xFF.toByte(), 0xFF.toByte(),
        0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00,
        0x02, 0x02, 0x4C, 0x01, 0x00,
        0x3B
    )

    private fun animatedWebpBytes(): ByteArray {
        val buf = ByteArray(30 + 32)
        buf[0] = 0x52; buf[1] = 0x49; buf[2] = 0x46; buf[3] = 0x46
        buf[4] = (buf.size - 8).toByte()
        buf[8] = 0x57; buf[9] = 0x45; buf[10] = 0x42; buf[11] = 0x50
        buf[12] = 0x56; buf[13] = 0x50; buf[14] = 0x38; buf[15] = 0x58
        buf[16] = 10
        buf[20] = 0x02
        buf[30] = 0x41; buf[31] = 0x4E; buf[32] = 0x4D; buf[33] = 0x46
        buf[34] = 8
        buf[46] = 0x41; buf[47] = 0x4E; buf[48] = 0x4D; buf[49] = 0x46
        buf[50] = 8
        return buf
    }

    private data class FakeDocRow(
        val docId: String,
        val mimeType: String,
        val displayName: String
    )

    private fun registerFakeTreeProvider(
        authority: String,
        childrenByParentId: Map<String, List<FakeDocRow>>
    ): Uri {
        val context = RuntimeEnvironment.getApplication()
        val provider = object : ContentProvider() {
            override fun onCreate(): Boolean = true

            override fun query(
                uri: Uri,
                projection: Array<out String>?,
                selection: String?,
                selectionArgs: Array<out String>?,
                sortOrder: String?
            ): Cursor {
                val cursor = MatrixCursor(
                    arrayOf(
                        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                        DocumentsContract.Document.COLUMN_MIME_TYPE,
                        DocumentsContract.Document.COLUMN_DISPLAY_NAME
                    )
                )
                val parentId = uri.pathSegments.getOrNull(uri.pathSegments.indexOf("document") + 1)
                childrenByParentId[parentId].orEmpty().forEach { row ->
                    cursor.addRow(arrayOf<Any>(row.docId, row.mimeType, row.displayName))
                }
                return cursor
            }

            override fun getType(uri: Uri): String? = null
            override fun insert(uri: Uri, values: ContentValues?): Uri? = null
            override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
            override fun update(
                uri: Uri,
                values: ContentValues?,
                selection: String?,
                selectionArgs: Array<out String>?
            ): Int = 0
        }
        provider.attachInfo(context, null)
        ShadowContentResolver.registerProviderInternal(authority, provider)
        return DocumentsContract.buildTreeDocumentUri(authority, "root")
    }

    @Test
    fun treeFolderProbesAnimatedGifStopsEarlyAndSkipsStaticPngStreams() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.saf.anim.early"
        val treeUri = registerFakeTreeProvider(
            authority = authority,
            childrenByParentId = mapOf(
                "root" to listOf(
                    FakeDocRow("doc_png", "image/png", "photo.png"),
                    FakeDocRow("doc_anim", "image/gif", "loop.gif"),
                    FakeDocRow("doc_after", "image/gif", "after.gif")
                )
            )
        )

        val pngReads = AtomicInteger(0)
        val afterReads = AtomicInteger(0)
        val resolverShadow = shadowOf(context.contentResolver)
        resolverShadow.registerInputStream(
            DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc_png"),
            object : ByteArrayInputStream(byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47)) {
                override fun read(b: ByteArray, off: Int, len: Int): Int {
                    pngReads.incrementAndGet()
                    return super.read(b, off, len)
                }
            }
        )
        resolverShadow.registerInputStream(
            DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc_anim"),
            ByteArrayInputStream(animatedGifBytes())
        )
        resolverShadow.registerInputStream(
            DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc_after"),
            object : ByteArrayInputStream(staticGifBytes()) {
                override fun read(b: ByteArray, off: Int, len: Int): Int {
                    afterReads.incrementAndGet()
                    return super.read(b, off, len)
                }
            }
        )

        assertTrue(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(treeUri.toString()),
                processNestedFolders = false
            )
        )
        assertEquals(0, pngReads.get())
        assertEquals(0, afterReads.get())
    }

    @Test
    fun treeFolderRespectsProcessNestedFoldersForSubfolderAnimatedWebp() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.saf.anim.nested"
        val treeUri = registerFakeTreeProvider(
            authority = authority,
            childrenByParentId = mapOf(
                "root" to listOf(
                    FakeDocRow("doc_static", "image/gif", "static.gif"),
                    FakeDocRow("sub_dir", DocumentsContract.Document.MIME_TYPE_DIR, "nested")
                ),
                "sub_dir" to listOf(
                    FakeDocRow("doc_nested_webp", "image/webp", "nested.webp")
                )
            )
        )

        val resolverShadow = shadowOf(context.contentResolver)
        resolverShadow.registerInputStream(
            DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc_static"),
            ByteArrayInputStream(staticGifBytes())
        )
        resolverShadow.registerInputStream(
            DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc_nested_webp"),
            ByteArrayInputStream(animatedWebpBytes())
        )

        assertFalse(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(treeUri.toString()),
                processNestedFolders = false
            )
        )

        // Re-register fresh streams for the nested pass.
        resolverShadow.registerInputStream(
            DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc_static"),
            ByteArrayInputStream(staticGifBytes())
        )
        resolverShadow.registerInputStream(
            DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc_nested_webp"),
            ByteArrayInputStream(animatedWebpBytes())
        )

        assertTrue(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(treeUri.toString()),
                processNestedFolders = true
            )
        )
    }

    @Test
    fun treeFolderProbingStopsAtBoundedFileLimit() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.saf.anim.cap"
        val treeUri = registerFakeTreeProvider(
            authority = authority,
            childrenByParentId = mapOf(
                "root" to listOf(
                    FakeDocRow("doc1", "image/png", "1.png"),
                    FakeDocRow("doc2", "image/png", "2.png"),
                    FakeDocRow("doc3", "image/png", "3.png"),
                    FakeDocRow("doc4", "image/gif", "4_anim.gif")
                )
            )
        )

        val resolverShadow = shadowOf(context.contentResolver)
        resolverShadow.registerInputStream(
            DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc4"),
            ByteArrayInputStream(animatedGifBytes())
        )

        assertFalse(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(treeUri.toString()),
                processNestedFolders = false,
                maxFolderFilesToProbe = 3
            )
        )

        resolverShadow.registerInputStream(
            DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc4"),
            ByteArrayInputStream(animatedGifBytes())
        )

        assertTrue(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(treeUri.toString()),
                processNestedFolders = false,
                maxFolderFilesToProbe = 4
            )
        )
    }
}
