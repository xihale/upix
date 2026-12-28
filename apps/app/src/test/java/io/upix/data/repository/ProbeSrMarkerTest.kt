package io.upix.data.repository

import android.content.ContentResolver
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.provider.OpenableColumns
import java.io.ByteArrayInputStream
import java.io.File
import java.io.InputStream
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.channels.SeekableByteChannel
import java.nio.charset.StandardCharsets
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.RuntimeEnvironment
import org.robolectric.shadows.ShadowContentResolver

@RunWith(RobolectricTestRunner::class)
class ProbeSrMarkerTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun functionalEquivalenceAcrossPngJpegWebpAndAvifLargerThan256KiB() {
        val resolver = RuntimeEnvironment.getApplication().contentResolver
        val payloadSize = 300 * 1024 // > 256 KiB
        val xmp = buildXmp("Real-ESRGANv3-anime-x2", scale = 2, ts = 1_735_000_123L)
        val expected = SrMarkerInfo("Real-ESRGANv3-anime-x2", 2, 1_735_000_123L)

        val cases = listOf(
            // PNG: iTXt right after IHDR (head)
            "marked.png" to buildSyntheticImage(payloadSize, headPayload = xmp) to expected,
            "unmarked.png" to buildSyntheticImage(payloadSize) to null,
            // JPEG: APP1 right after SOI (head)
            "marked.jpg" to buildSyntheticImage(payloadSize, headPayload = xmp) to expected,
            "unmarked.jpg" to buildSyntheticImage(payloadSize) to null,
            // WebP: trailing XMP chunk appended at file tail
            "marked.webp" to buildSyntheticImage(payloadSize, tailPayload = xmp) to expected,
            "unmarked.webp" to buildSyntheticImage(payloadSize) to null,
            // AVIF: XMP in metadata box at head or tail
            "marked_head.avif" to buildSyntheticImage(payloadSize, headPayload = xmp) to expected,
            "marked_tail.avif" to buildSyntheticImage(payloadSize, tailPayload = xmp) to expected,
            "unmarked.avif" to buildSyntheticImage(payloadSize) to null
        )

        for ((fileSpec, expectedMarker) in cases) {
            val (name, bytes) = fileSpec
            val file = tempFolder.newFile(name).apply { writeBytes(bytes) }
            val errors = mutableListOf<String>()

            val fullFileRaw = jvmProbeSrMarker(bytes)
            val fullFileResult = fullFileRaw?.split('|')?.let {
                SrMarkerInfo(it[0], it[1].toInt(), it[2].toLong())
            }
            assertEquals("Reference probe mismatch for $name", expectedMarker, fullFileResult)

            val boundedResult = probeSrMarker(
                resolver = resolver,
                uri = Uri.fromFile(file),
                displayName = name,
                probeBytes = ::jvmProbeSrMarker,
                onError = { errors.add(it) }
            )
            assertEquals("Bounded probe mismatch for $name", fullFileResult, boundedResult)
            assertTrue("Unexpected errors for $name: $errors", errors.isEmpty())
        }
    }

    @Test
    fun nonSeekableStreamDetectsMarkerAcross64KiBChunkBoundary() {
        val xmp = buildXmp("RealESRGAN-x4", scale = 4, ts = 1_735_111_222L)
        val xmpBytes = xmp.toByteArray(StandardCharsets.UTF_8)
        // Place marker so it straddles the 64 KiB boundary (starts 20 bytes before 64 KiB)
        val totalSize = 300 * 1024
        val data = ByteArray(totalSize) { 0x42 }
        val boundaryOffset = SR_MARKER_PROBE_WINDOW_BYTES - 20
        System.arraycopy(xmpBytes, 0, data, boundaryOffset, xmpBytes.size)

        val countingStream = CountingInputStream(ByteArrayInputStream(data))
        val errors = mutableListOf<String>()
        val maxBufferSeen = AtomicInteger(0)

        val result = probeSrMarkerFromStream(
            stream = countingStream,
            displayName = "stream_boundary.webp",
            probeBytes = { slice ->
                maxBufferSeen.accumulateAndGet(slice.size, ::maxOf)
                jvmProbeSrMarker(slice)
            },
            onError = { errors.add(it) }
        )

        assertEquals(SrMarkerInfo("RealESRGAN-x4", 4, 1_735_111_222L), result)
        assertTrue("Unexpected errors: $errors", errors.isEmpty())
        // Should stop immediately after second 64 KiB chunk without reading the entire 300 KiB
        assertTrue(
            "Expected early stop after finding marker, read=${countingStream.bytesRead}",
            countingStream.bytesRead <= 2L * SR_MARKER_PROBE_WINDOW_BYTES
        )
        assertTrue(
            "Probe buffer exceeded 65 KiB: ${maxBufferSeen.get()}",
            maxBufferSeen.get() <= SR_MARKER_PROBE_WINDOW_BYTES + SR_MARKER_STREAM_OVERLAP_BYTES
        )
    }

    @Test
    fun rejectsDeclaredSizeExceedingMaxWithoutOpeningStream() {
        val context = RuntimeEnvironment.getApplication()
        val uri = Uri.parse("content://io.upix.test.oversized/huge.png")
        val openCalls = AtomicInteger(0)

        val provider = object : android.content.ContentProvider() {
            override fun onCreate(): Boolean = true
            override fun query(
                uri: Uri,
                projection: Array<out String>?,
                selection: String?,
                selectionArgs: Array<out String>?,
                sortOrder: String?
            ): Cursor {
                return MatrixCursor(arrayOf(OpenableColumns.SIZE)).apply {
                    addRow(arrayOf(MAX_ENCODED_INPUT_BYTES + 1L))
                }
            }

            override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor? {
                openCalls.incrementAndGet()
                return null
            }

            override fun getType(uri: Uri): String = "image/png"
            override fun insert(uri: Uri, values: android.content.ContentValues?): Uri? = null
            override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
            override fun update(
                uri: Uri,
                values: android.content.ContentValues?,
                selection: String?,
                selectionArgs: Array<out String>?
            ): Int = 0
        }
        provider.attachInfo(context, null)
        ShadowContentResolver.registerProviderInternal("io.upix.test.oversized", provider)

        val errors = mutableListOf<String>()
        val probeCalls = AtomicInteger(0)
        val result = probeSrMarker(
            resolver = context.contentResolver,
            uri = uri,
            displayName = "huge.png",
            probeBytes = {
                probeCalls.incrementAndGet()
                null
            },
            onError = { errors.add(it) }
        )

        assertNull(result)
        assertEquals(1, errors.size)
        assertTrue("Expected size limit error, got: ${errors.first()}", errors.first().contains("256 MB"))
        assertEquals("Should not open FD/stream when declared size exceeds cap", 0, openCalls.get())
        assertEquals("Should not invoke native probe when declared size exceeds cap", 0, probeCalls.get())
    }

    @Test
    fun rejectsStreamedSizeExceedingLimitWithoutFullFileAllocation() {
        val limit = 256L * 1024L
        val maxBufferSeen = AtomicInteger(0)
        val errors = mutableListOf<String>()
        // Virtual stream emitting 1 MB of zeros without holding 1 MB in memory
        val virtualStream = object : InputStream() {
            private var remaining = 1024L * 1024L
            override fun read(): Int {
                if (remaining <= 0L) return -1
                remaining -= 1
                return 0
            }

            override fun read(b: ByteArray, off: Int, len: Int): Int {
                if (remaining <= 0L) return -1
                val toRead = minOf(len.toLong(), remaining).toInt()
                java.util.Arrays.fill(b, off, off + toRead, 0.toByte())
                remaining -= toRead
                return toRead
            }
        }

        val result = probeSrMarkerFromStream(
            stream = virtualStream,
            displayName = "oversized_stream.png",
            maxBytes = limit,
            probeBytes = { slice ->
                maxBufferSeen.accumulateAndGet(slice.size, ::maxOf)
                null
            },
            onError = { errors.add(it) }
        )

        assertNull(result)
        assertEquals(1, errors.size)
        assertTrue("Expected size limit error, got: ${errors.first()}", errors.first().contains("exceeds"))
        assertTrue(
            "Expected bounded buffer <= 65 KiB, got ${maxBufferSeen.get()}",
            maxBufferSeen.get() <= SR_MARKER_PROBE_WINDOW_BYTES + SR_MARKER_STREAM_OVERLAP_BYTES
        )
    }

    @Test
    fun regressionGuardReadsAtMost132KiBFrom4MiBUnmarkedSeekableFile() {
        val fourMiB = 4 * 1024 * 1024
        val file = tempFolder.newFile("large_unmarked_4mb.jpg")
        RandomAccessFile(file, "rw").use { raf ->
            raf.setLength(fourMiB.toLong())
        }

        val errors = mutableListOf<String>()
        val probeInvocations = AtomicInteger(0)
        val maxSliceSize = AtomicInteger(0)

        RandomAccessFile(file, "r").use { raf ->
            val countingChannel = CountingSeekableByteChannel(raf.channel)
            val result = probeSrMarkerFromChannel(
                channel = countingChannel,
                displayName = file.name,
                probeBytes = { slice ->
                    probeInvocations.incrementAndGet()
                    maxSliceSize.accumulateAndGet(slice.size, ::maxOf)
                    jvmProbeSrMarker(slice)
                },
                onError = { errors.add(it) }
            )

            assertNull(result)
            assertTrue("Unexpected errors: $errors", errors.isEmpty())
            assertEquals("Expected head + tail probe calls", 2, probeInvocations.get())
            assertEquals(SR_MARKER_PROBE_WINDOW_BYTES, maxSliceSize.get())
            assertTrue(
                "Regression: read ${countingChannel.bytesRead} bytes from 4 MiB file (limit 132 KiB)",
                countingChannel.bytesRead <= 132L * 1024L
            )
            assertEquals(128L * 1024L, countingChannel.bytesRead)
        }
    }

    @Test
    fun seekableChannelRejectsSizeExceedingMaxBytesWithoutReading() {
        val file = tempFolder.newFile("small.png").apply { writeBytes(ByteArray(1024)) }
        val errors = mutableListOf<String>()
        RandomAccessFile(file, "r").use { raf ->
            val countingChannel = CountingSeekableByteChannel(raf.channel)
            val result = probeSrMarkerFromChannel(
                channel = countingChannel,
                displayName = file.name,
                maxBytes = 512L,
                probeBytes = { null },
                onError = { errors.add(it) }
            )
            assertNull(result)
            assertEquals(1, errors.size)
            assertEquals(0L, countingChannel.bytesRead)
        }
    }

    @Test
    fun probeSrMarkerSkipsSizeQueryWhenSizeBytesIsAlreadyProvided() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.probe.presized"
        val uri = Uri.parse("content://$authority/sample.png")
        val queryCalls = AtomicInteger(0)
        val openCalls = AtomicInteger(0)
        val file = tempFolder.newFile("presized_sample.png").apply {
            writeBytes(buildSyntheticImage(1024))
        }

        val provider = object : android.content.ContentProvider() {
            override fun onCreate(): Boolean = true
            override fun query(
                uri: Uri,
                projection: Array<out String>?,
                selection: String?,
                selectionArgs: Array<out String>?,
                sortOrder: String?
            ): Cursor {
                queryCalls.incrementAndGet()
                return MatrixCursor(arrayOf(OpenableColumns.SIZE)).apply {
                    addRow(arrayOf(1024L))
                }
            }

            override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
                openCalls.incrementAndGet()
                return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY)
            }

            override fun getType(uri: Uri): String = "image/png"
            override fun insert(uri: Uri, values: android.content.ContentValues?): Uri? = null
            override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
            override fun update(
                uri: Uri,
                values: android.content.ContentValues?,
                selection: String?,
                selectionArgs: Array<out String>?
            ): Int = 0
        }
        provider.attachInfo(
            context,
            android.content.pm.ProviderInfo().apply { this.authority = authority }
        )
        ShadowContentResolver.registerProviderInternal(authority, provider)

        val errors = mutableListOf<String>()
        val result = probeSrMarker(
            resolver = context.contentResolver,
            uri = uri,
            displayName = "sample.png",
            sizeBytes = 1024L,
            probeBytes = ::jvmProbeSrMarker,
            onError = { errors.add(it) }
        )
        assertNull(result)
        assertTrue("Unexpected errors: $errors", errors.isEmpty())
        assertEquals("Should skip OpenableColumns.SIZE query when sizeBytes is present", 0, queryCalls.get())
        assertEquals("Should open FD at most once", 1, openCalls.get())

        // Still rejects oversized inputs via provided sizeBytes without querying or opening
        val oversizedErrors = mutableListOf<String>()
        val oversizedResult = probeSrMarker(
            resolver = context.contentResolver,
            uri = uri,
            displayName = "sample.png",
            sizeBytes = MAX_ENCODED_INPUT_BYTES + 1L,
            probeBytes = ::jvmProbeSrMarker,
            onError = { oversizedErrors.add(it) }
        )
        assertNull(oversizedResult)
        assertEquals(1, oversizedErrors.size)
        assertEquals(0, queryCalls.get())
        assertEquals(1, openCalls.get())
    }

    @Test
    fun decodeRgbSkipsContentResolverGetTypeWhenMimeTypeIsSupplied() {
        val context = RuntimeEnvironment.getApplication()
        val authority = "io.upix.test.decode.premime"
        val uri = Uri.parse("content://$authority/photo")
        val getTypeCalls = AtomicInteger(0)

        val provider = object : android.content.ContentProvider() {
            override fun onCreate(): Boolean = true
            override fun query(
                uri: Uri,
                projection: Array<out String>?,
                selection: String?,
                selectionArgs: Array<out String>?,
                sortOrder: String?
            ): Cursor? = null

            override fun getType(uri: Uri): String {
                getTypeCalls.incrementAndGet()
                return "image/png"
            }

            override fun insert(uri: Uri, values: android.content.ContentValues?): Uri? = null
            override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
            override fun update(
                uri: Uri,
                values: android.content.ContentValues?,
                selection: String?,
                selectionArgs: Array<out String>?
            ): Int = 0
        }
        provider.attachInfo(context, null)
        ShadowContentResolver.registerProviderInternal(authority, provider)

        decodeRgb(
            resolver = context.contentResolver,
            uri = uri,
            displayName = "photo",
            mimeType = "image/png",
            sizeBytes = 64L,
            context = context
        ) { _ -> }

        assertEquals(
            "decodeRgb must skip ContentResolver.getType when mimeType is already supplied",
            0,
            getTypeCalls.get()
        )
    }

    private class CountingInputStream(private val delegate: InputStream) : InputStream() {
        private val count = AtomicLong(0L)
        val bytesRead: Long get() = count.get()

        override fun read(): Int {
            val v = delegate.read()
            if (v >= 0) count.incrementAndGet()
            return v
        }

        override fun read(b: ByteArray, off: Int, len: Int): Int {
            val n = delegate.read(b, off, len)
            if (n > 0) count.addAndGet(n.toLong())
            return n
        }

        override fun close() = delegate.close()
    }

    private class CountingSeekableByteChannel(
        private val delegate: SeekableByteChannel
    ) : SeekableByteChannel by delegate {
        private val count = AtomicLong(0L)
        val bytesRead: Long get() = count.get()

        override fun read(dst: ByteBuffer): Int {
            val n = delegate.read(dst)
            if (n > 0) count.addAndGet(n.toLong())
            return n
        }
    }

    companion object {
        private const val NAMESPACE_URN = "urn:upix:sr:1"
        private const val ATTRIBUTE_WINDOW_BYTES = 512

        fun buildXmp(model: String, scale: Int, ts: Long): String {
            return "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF " +
                "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">" +
                "<rdf:Description xmlns:cs=\"$NAMESPACE_URN\" " +
                "cs:model=\"$model\" cs:scale=\"$scale\" cs:ts=\"$ts\"/>" +
                "</rdf:RDF></x:xmpmeta>"
        }

        fun buildSyntheticImage(
            totalSize: Int,
            headPayload: String? = null,
            tailPayload: String? = null
        ): ByteArray {
            val data = ByteArray(totalSize) { 0x5A }
            if (headPayload != null) {
                val headBytes = headPayload.toByteArray(StandardCharsets.UTF_8)
                System.arraycopy(headBytes, 0, data, 32, headBytes.size)
            }
            if (tailPayload != null) {
                val tailBytes = tailPayload.toByteArray(StandardCharsets.UTF_8)
                System.arraycopy(tailBytes, 0, data, totalSize - tailBytes.size - 16, tailBytes.size)
            }
            return data
        }

        /** Faithful JVM mirror of upix::sr_marker::probe in share/utils/sr_marker.cpp:L96-L132. */
        fun jvmProbeSrMarker(data: ByteArray): String? {
            if (data.size < NAMESPACE_URN.length) return null
            val text = String(data, StandardCharsets.ISO_8859_1)
            val urnPos = text.indexOf(NAMESPACE_URN)
            if (urnPos < 0) return null
            val windowEnd = minOf(text.length, urnPos + ATTRIBUTE_WINDOW_BYTES)
            val window = text.substring(urnPos, windowEnd)

            fun findAttr(name: String): String? {
                val key = "cs:$name=\""
                val keyPos = window.indexOf(key)
                if (keyPos < 0) return null
                val valuePos = keyPos + key.length
                val endPos = window.indexOf('"', valuePos)
                if (endPos < 0) return null
                return window.substring(valuePos, endPos)
            }

            val model = findAttr("model").orEmpty()
            val scale = findAttr("scale")?.toIntOrNull() ?: return null
            val ts = findAttr("ts")?.toLongOrNull() ?: return null
            return "$model|$scale|$ts"
        }
    }
}
