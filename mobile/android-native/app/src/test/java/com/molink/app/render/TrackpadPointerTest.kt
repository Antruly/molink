package com.molink.app.render

import org.junit.Assert.assertEquals
import org.junit.Test

/// The cursor is what the user aims at, so the step has to be proportional to
/// the picture's size and has to stop at its edges.
class TrackpadPointerTest {
    @Test
    fun aStepAcrossThePictureCrossesTheWholeDesktop() {
        // 1080 px wide picture on screen: a 270 px swipe is a quarter of it.
        val (x, y) = TrackpadPointer.step(0.5f, 0.5f, 270f, 0f, 1080f, 607.5f)
        assertEquals(0.75f, x, 0.0001f)
        assertEquals(0.5f, y, 0.0001f)
    }

    @Test
    fun verticalStepsUseThePictureHeight() {
        val (x, y) = TrackpadPointer.step(0.5f, 0.5f, 0f, 303.75f, 1080f, 607.5f)
        assertEquals(0.5f, x, 0.0001f)
        assertEquals(1.0f, y, 0.0001f)
    }

    @Test
    fun theCursorStopsAtTheEdges() {
        val (x, y) = TrackpadPointer.step(0.9f, 0.1f, 500f, -500f, 1080f, 607.5f)
        assertEquals(1.0f, x, 0.0001f)
        assertEquals(0.0f, y, 0.0001f)
    }

    @Test
    fun anUnlaidOutPictureKeepsTheCursor() {
        val (x, y) = TrackpadPointer.step(0.4f, 0.6f, 100f, 100f, 0f, 0f)
        assertEquals(0.4f, x, 0.0001f)
        assertEquals(0.6f, y, 0.0001f)
    }
}
