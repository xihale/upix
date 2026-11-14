package io.upix.data.thumbnails

import org.junit.Assert.assertEquals
import org.junit.Test

class ThumbnailLoaderTest {
    @Test
    fun calculateInSampleSize_normalAndDownsampledSizes() {
        assertEquals(2, calculateInSampleSize(3024, 4032, 1080))
        assertEquals(1, calculateInSampleSize(800, 600, 1080))
        assertEquals(8, calculateInSampleSize(3024, 4032, 192))
    }

    @Test
    fun calculateInSampleSize_respectsQuadraticPixelBudgetForLongImages() {
        assertEquals(2, calculateInSampleSize(1080, 20_000, 1080))
        assertEquals(4, calculateInSampleSize(2000, 40_000, 1080))
        assertEquals(8, calculateInSampleSize(10_000, 20_000, 1080))
    }

    @Test
    fun calculateInSampleSize_guardsInvalidDimensions() {
        assertEquals(1, calculateInSampleSize(0, 1080, 192))
        assertEquals(1, calculateInSampleSize(1080, 0, 192))
        assertEquals(1, calculateInSampleSize(-100, 1080, 192))
        assertEquals(1, calculateInSampleSize(1080, -100, 192))
        assertEquals(1, calculateInSampleSize(0, 0, 0))
        assertEquals(
            calculateInSampleSize(3024, 4032, 1),
            calculateInSampleSize(3024, 4032, 0)
        )
        assertEquals(
            calculateInSampleSize(3024, 4032, 1),
            calculateInSampleSize(3024, 4032, -10)
        )
    }
}
