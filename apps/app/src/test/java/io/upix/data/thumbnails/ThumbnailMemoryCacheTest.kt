package io.upix.data.thumbnails

import android.graphics.Bitmap
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Before
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner

@RunWith(RobolectricTestRunner::class)
class ThumbnailMemoryCacheTest {

    @Before
    fun setUp() {
        ThumbnailMemoryCache.evictAll()
    }

    @After
    fun tearDown() {
        ThumbnailMemoryCache.evictAll()
    }

    private fun createTestBitmap(width: Int = 64, height: Int = 64): ImageBitmap =
        Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888).asImageBitmap()

    @Test
    fun trimToSize_evictsOldestEntriesFromBothCaches() {
        // Each 64x64 ARGB_8888 bitmap is 16 KB -> 4 entries = 64 KB.
        for (i in 1..4) {
            ThumbnailMemoryCache.putThumbnail("thumb-$i", createTestBitmap())
            ThumbnailMemoryCache.putSourceCandidates("src-$i", listOf("cand-$i"))
        }
        assertEquals(64, ThumbnailMemoryCache.thumbnailSizeKb())
        assertEquals(4, ThumbnailMemoryCache.sourceCandidateSize())

        // Trim to half: oldest 2 entries evicted, newest 2 retained.
        ThumbnailMemoryCache.trimToSize(maxThumbnailKb = 32, maxSourceCandidates = 2)

        assertEquals(32, ThumbnailMemoryCache.thumbnailSizeKb())
        assertEquals(2, ThumbnailMemoryCache.sourceCandidateSize())
        assertNull(ThumbnailMemoryCache.getThumbnail("thumb-1"))
        assertNull(ThumbnailMemoryCache.getThumbnail("thumb-2"))
        assertNotNull(ThumbnailMemoryCache.getThumbnail("thumb-3"))
        assertNotNull(ThumbnailMemoryCache.getThumbnail("thumb-4"))
        assertNull(ThumbnailMemoryCache.getSourceCandidates("src-1"))
        assertNull(ThumbnailMemoryCache.getSourceCandidates("src-2"))
        assertNotNull(ThumbnailMemoryCache.getSourceCandidates("src-3"))
        assertNotNull(ThumbnailMemoryCache.getSourceCandidates("src-4"))
    }

    @Test
    fun trimToSize_zeroOrNegativeClearsBothCaches() {
        ThumbnailMemoryCache.putThumbnail("thumb-1", createTestBitmap())
        ThumbnailMemoryCache.putSourceCandidates("src-1", listOf("cand-1"))

        ThumbnailMemoryCache.trimToSize(maxThumbnailKb = 0, maxSourceCandidates = -5)

        assertEquals(0, ThumbnailMemoryCache.thumbnailSizeKb())
        assertEquals(0, ThumbnailMemoryCache.sourceCandidateSize())
        assertNull(ThumbnailMemoryCache.getThumbnail("thumb-1"))
        assertNull(ThumbnailMemoryCache.getSourceCandidates("src-1"))
    }

    @Test
    fun evictAll_clearsBothThumbnailAndSourceCandidateCaches() {
        for (i in 1..3) {
            ThumbnailMemoryCache.putThumbnail("thumb-$i", createTestBitmap())
            ThumbnailMemoryCache.putSourceCandidates("src-$i", listOf("cand-$i"))
        }

        ThumbnailMemoryCache.evictAll()

        assertEquals(0, ThumbnailMemoryCache.thumbnailSizeKb())
        assertEquals(0, ThumbnailMemoryCache.sourceCandidateSize())
        for (i in 1..3) {
            assertNull(ThumbnailMemoryCache.getThumbnail("thumb-$i"))
            assertNull(ThumbnailMemoryCache.getSourceCandidates("src-$i"))
        }
    }
}
