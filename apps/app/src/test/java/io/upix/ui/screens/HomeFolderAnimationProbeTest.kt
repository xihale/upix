package io.upix.ui.screens

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.provider.DocumentsContract
import io.upix.data.repository.OutputImageFormat
import io.upix.data.repository.willFlattenAnimation
import java.io.ByteArrayInputStream
import java.io.File
import java.util.concurrent.ConcurrentHashMap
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

    private fun registerFakeMimeProvider(
        authority: String,
        mimeByUri: Map<Uri, String?>
    ) {
        val context = RuntimeEnvironment.getApplication()
        val provider = object : ContentProvider() {
            override fun onCreate(): Boolean = true
            override fun query(
                uri: Uri,
                projection: Array<out String>?,
                selection: String?,
                selectionArgs: Array<out String>?,
                sortOrder: String?
            ): Cursor? = null

            override fun getType(uri: Uri): String? = mimeByUri[uri]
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
    }

    @Test
    fun directStaticLocalFilesSkipProbingWhileAnimatedAndExtensionlessProbe() {
        val context = RuntimeEnvironment.getApplication()
        val tempDir = File(context.cacheDir, "anim-probe-direct-local-${System.nanoTime()}").apply {
            mkdirs()
        }
        try {
            // Write animated GIF bytes under static extensions to prove mayBeAnimatedFormat skips stream open.
            val fakePng = File(tempDir, "photo.png").apply { writeBytes(animatedGifBytes()) }
            val fakeJpg = File(tempDir, "photo.jpg").apply { writeBytes(animatedGifBytes()) }
            val realGif = File(tempDir, "loop.gif").apply { writeBytes(animatedGifBytes()) }
            val extensionless = File(tempDir, "blob_no_ext").apply { writeBytes(animatedWebpBytes()) }

            assertFalse(
                hasAnyAnimatedInput(
                    context = context,
                    rawSources = listOf(fakePng.absolutePath, fakeJpg.toURI().toString())
                )
            )
            assertTrue(
                hasAnyAnimatedInput(
                    context = context,
                    rawSources = listOf(fakePng.absolutePath, realGif.absolutePath)
                )
            )
            assertTrue(
                hasAnyAnimatedInput(
                    context = context,
                    rawSources = listOf(extensionless.absolutePath)
                )
            )
        } finally {
            tempDir.deleteRecursively()
        }
    }

    @Test
    fun directStaticContentUriSkipsStreamOpenAndOpaqueContentUriFallsBackToStreamProbe() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.direct.content"
        val staticJpegUri = Uri.parse("content://$authority/media/101")
        val opaqueNullMimeUri = Uri.parse("content://$authority/media/102")
        val opaqueOctetMimeUri = Uri.parse("content://$authority/media/103")

        registerFakeMimeProvider(
            authority = authority,
            mimeByUri = mapOf(
                staticJpegUri to "image/jpeg",
                opaqueNullMimeUri to null,
                opaqueOctetMimeUri to "application/octet-stream"
            )
        )

        val staticReads = AtomicInteger(0)
        val opaqueNullReads = AtomicInteger(0)
        val opaqueOctetReads = AtomicInteger(0)
        val resolverShadow = shadowOf(context.contentResolver)
        resolverShadow.registerInputStream(
            staticJpegUri,
            object : ByteArrayInputStream(animatedGifBytes()) {
                override fun read(b: ByteArray, off: Int, len: Int): Int {
                    staticReads.incrementAndGet()
                    return super.read(b, off, len)
                }
            }
        )
        resolverShadow.registerInputStream(
            opaqueNullMimeUri,
            object : ByteArrayInputStream(animatedGifBytes()) {
                override fun read(b: ByteArray, off: Int, len: Int): Int {
                    opaqueNullReads.incrementAndGet()
                    return super.read(b, off, len)
                }
            }
        )
        resolverShadow.registerInputStream(
            opaqueOctetMimeUri,
            object : ByteArrayInputStream(animatedWebpBytes()) {
                override fun read(b: ByteArray, off: Int, len: Int): Int {
                    opaqueOctetReads.incrementAndGet()
                    return super.read(b, off, len)
                }
            }
        )

        assertFalse(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(staticJpegUri.toString())
            )
        )
        assertEquals(0, staticReads.get())

        assertTrue(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(opaqueNullMimeUri.toString())
            )
        )
        assertTrue(opaqueNullReads.get() > 0)

        assertTrue(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(opaqueOctetMimeUri.toString())
            )
        )
        assertTrue(opaqueOctetReads.get() > 0)
    }

    @Test
    fun probeCacheReusesDirectAndFolderResultsAndPrunesDeselectedSources() {
        val context = RuntimeEnvironment.getApplication()
        val directAuthority = "io.upix.test.cache.direct"
        val firstGifUri = Uri.parse("content://$directAuthority/items/first.gif")
        val secondGifUri = Uri.parse("content://$directAuthority/items/second.gif")
        registerFakeMimeProvider(
            authority = directAuthority,
            mimeByUri = mapOf(
                firstGifUri to "image/gif",
                secondGifUri to "image/gif"
            )
        )

        val firstReads = AtomicInteger(0)
        val secondReads = AtomicInteger(0)
        val resolverShadow = shadowOf(context.contentResolver)
        fun registerDirectStreams(firstAnimated: Boolean = false) {
            resolverShadow.registerInputStream(
                firstGifUri,
                object : ByteArrayInputStream(if (firstAnimated) animatedGifBytes() else staticGifBytes()) {
                    override fun read(b: ByteArray, off: Int, len: Int): Int {
                        firstReads.incrementAndGet()
                        return super.read(b, off, len)
                    }
                }
            )
            resolverShadow.registerInputStream(
                secondGifUri,
                object : ByteArrayInputStream(staticGifBytes()) {
                    override fun read(b: ByteArray, off: Int, len: Int): Int {
                        secondReads.incrementAndGet()
                        return super.read(b, off, len)
                    }
                }
            )
        }

        val cache = ConcurrentHashMap<String, Boolean>()
        registerDirectStreams()

        assertFalse(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf("  ${firstGifUri}  "),
                probeCache = cache
            )
        )
        val readsAfterFirstProbe = firstReads.get()
        assertTrue(readsAfterFirstProbe > 0)
        assertEquals(1, cache.size)

        // Adding a second source must reuse the cached result for firstGifUri without re-reading it.
        assertFalse(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(firstGifUri.toString(), secondGifUri.toString()),
                probeCache = cache
            )
        )
        assertEquals(readsAfterFirstProbe, firstReads.get())
        assertTrue(secondReads.get() > 0)
        assertEquals(2, cache.size)

        // Removing firstGifUri must prune it from the cache so re-selecting it probes fresh content.
        assertFalse(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(secondGifUri.toString()),
                probeCache = cache
            )
        )
        assertFalse(cache.containsKey(firstGifUri.toString()))
        assertEquals(1, cache.size)

        registerDirectStreams(firstAnimated = true)
        assertTrue(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(firstGifUri.toString(), secondGifUri.toString()),
                probeCache = cache
            )
        )
        assertTrue(firstReads.get() > readsAfterFirstProbe)
    }

    @Test
    fun probeCacheKeysFoldersByProcessNestedFoldersAndPrunesOnRemoval() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.cache.folder"
        val treeUri = registerFakeTreeProvider(
            authority = authority,
            childrenByParentId = mapOf(
                "root" to listOf(
                    FakeDocRow("doc_static", "image/gif", "static.gif"),
                    FakeDocRow("sub_dir", DocumentsContract.Document.MIME_TYPE_DIR, "nested")
                ),
                "sub_dir" to listOf(
                    FakeDocRow("doc_nested", "image/webp", "nested.webp")
                )
            )
        )

        val rootReads = AtomicInteger(0)
        val nestedReads = AtomicInteger(0)
        val resolverShadow = shadowOf(context.contentResolver)
        fun registerFolderStreams() {
            resolverShadow.registerInputStream(
                DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc_static"),
                object : ByteArrayInputStream(staticGifBytes()) {
                    override fun read(b: ByteArray, off: Int, len: Int): Int {
                        rootReads.incrementAndGet()
                        return super.read(b, off, len)
                    }
                }
            )
            resolverShadow.registerInputStream(
                DocumentsContract.buildDocumentUriUsingTree(treeUri, "doc_nested"),
                object : ByteArrayInputStream(animatedWebpBytes()) {
                    override fun read(b: ByteArray, off: Int, len: Int): Int {
                        nestedReads.incrementAndGet()
                        return super.read(b, off, len)
                    }
                }
            )
        }

        val cache = ConcurrentHashMap<String, Boolean>()
        registerFolderStreams()

        assertFalse(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(treeUri.toString()),
                processNestedFolders = false,
                probeCache = cache
            )
        )
        val rootReadsAfterFlat = rootReads.get()
        assertTrue(rootReadsAfterFlat > 0)
        assertEquals(0, nestedReads.get())

        // Toggling processNestedFolders = true uses a distinct cache key and probes the subfolder.
        registerFolderStreams()
        assertTrue(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(treeUri.toString()),
                processNestedFolders = true,
                probeCache = cache
            )
        )
        val rootReadsAfterNested = rootReads.get()
        val nestedReadsAfterNested = nestedReads.get()
        assertTrue(nestedReadsAfterNested > 0)

        // Toggling back to false and true hits the cache without re-reading streams.
        assertFalse(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(treeUri.toString()),
                processNestedFolders = false,
                probeCache = cache
            )
        )
        assertTrue(
            hasAnyAnimatedInput(
                context = context,
                rawSources = listOf(treeUri.toString()),
                processNestedFolders = true,
                probeCache = cache
            )
        )
        assertEquals(rootReadsAfterNested, rootReads.get())
        assertEquals(nestedReadsAfterNested, nestedReads.get())

        // Clearing selection prunes both folder mode keys.
        assertFalse(
            hasAnyAnimatedInput(
                context = context,
                rawSources = emptyList(),
                processNestedFolders = true,
                probeCache = cache
            )
        )
        assertTrue(cache.isEmpty())
    }

    @Test
    fun willFlattenAnimationGatesProbingForRemotePcPreservingFormats() {
        // Remote PC preserves animation for FOLLOW, WEBP, and GIF -> probing can be skipped.
        assertFalse(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.FOLLOW))
        assertFalse(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.WEBP))
        assertFalse(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.GIF))

        // Remote PC still flattens to static formats -> probing is required.
        assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.PNG))
        assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.JPG))
        assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = true, requested = OutputImageFormat.AVIF))

        // Local inference always flattens animated inputs regardless of requested format.
        OutputImageFormat.entries.forEach { format ->
            assertTrue(willFlattenAnimation(isAnimated = true, useRemotePc = false, requested = format))
        }
    }
}
