package com.molink.app.render

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/// The picture rectangle is shared by drawing, the video surface and the
/// pointer mapping. A fill mode that cropped off-centre, or a rect that does
/// not match the fit aspect ratio, would put every tap at the wrong pixel.
class PictureGeometryTest {
    @Test
    fun fitLetterboxesSymmetricBars() {
        // 1920x1080 host on a 1080x2340 portrait phone: width-bound.
        val r = PictureGeometry.rect(1080f, 2340f, 1920, 1080, fill = false)!!
        assertEquals(1080f, r.width, 0.01f)
        assertEquals(607.5f, r.height, 0.01f)
        assertEquals(r.left, 1080f - r.right, 0.01f)
        assertEquals(r.top, 2340f - r.bottom, 0.01f)
        assertEquals(1920f / 1080f, r.width / r.height, 0.001f)
    }

    @Test
    fun fillCropsButKeepsTheAspectRatio() {
        val r = PictureGeometry.rect(1080f, 2340f, 1920, 1080, fill = true)!!
        // Height-bound now: the picture covers the screen and overflows left
        // and right by the same amount.
        assertEquals(2340f, r.height, 0.01f)
        assertEquals(4160f, r.width, 0.5f)
        assertEquals(r.left, 1080f - r.right, 0.01f)
        assertEquals(1920f / 1080f, r.width / r.height, 0.001f)
        assertTrue(r.left < 0f)
        assertTrue(r.contains(540f, 1170f))
    }

    @Test
    fun landscapeFillCropsVertically() {
        val r = PictureGeometry.rect(2340f, 1080f, 1920, 1080, fill = true)!!
        assertEquals(2340f, r.width, 0.01f)
        assertEquals(r.top, 1080f - r.bottom, 0.01f)
        assertTrue(r.top < 0f)
    }

    @Test
    fun emptyInputHasNoPicture() {
        assertNull(PictureGeometry.rect(0f, 0f, 0, 0, fill = false))
        assertNull(PictureGeometry.rect(1080f, 2340f, 0, 1080, fill = true))
    }
}
