package com.molink.remote

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class TouchGesturesTest {

    private fun gestures() = TouchGestures()

    @Test
    fun tapIsALeftClick() {
        val g = gestures()
        assertTrue(g.down(1, 100f, 120f, 0).isEmpty())
        assertEquals(
            listOf(TouchAction.Click(100f, 120f, TouchGestures.BUTTON_LEFT)),
            g.up(1, 100f, 120f, 120),
        )
    }

    @Test
    fun aSlowReleaseIsNotATap() {
        val g = gestures()
        g.down(1, 100f, 120f, 0)
        assertTrue(g.up(1, 100f, 120f, 900).isEmpty())
    }

    @Test
    fun oneFingerDragMovesWithoutHoldingAButton() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        assertEquals(listOf(TouchAction.Move(130f, 100f)), g.move(1, 130f, 100f))
        assertEquals(listOf(TouchAction.Move(160f, 130f)), g.move(1, 160f, 130f))
        assertTrue(g.up(1, 160f, 130f, 200).isEmpty())
    }

    @Test
    fun tinyJitterStillTaps() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        assertTrue(g.move(1, 103f, 103f).isEmpty())
        assertEquals(
            listOf(TouchAction.Click(103f, 103f, TouchGestures.BUTTON_LEFT)),
            g.up(1, 103f, 103f, 100),
        )
    }

    @Test
    fun longPressThenDragHoldsTheLeftButton() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        assertEquals(
            listOf(TouchAction.ButtonDown(100f, 100f, TouchGestures.BUTTON_LEFT)),
            g.longPress(520),
        )
        assertEquals(listOf(TouchAction.Move(180f, 140f)), g.move(1, 180f, 140f))
        assertEquals(
            listOf(TouchAction.ButtonUp(180f, 140f, TouchGestures.BUTTON_LEFT)),
            g.up(1, 180f, 140f, 700),
        )
    }

    @Test
    fun movementDisarmsTheLongPress() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        g.move(1, 130f, 100f)
        assertTrue(g.longPress(520).isEmpty())
    }

    @Test
    fun twoFingerTapIsARightClick() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        g.down(2, 200f, 100f, 20)
        assertTrue(g.up(1, 100f, 100f, 100).isEmpty())
        assertEquals(
            listOf(TouchAction.Click(150f, 100f, TouchGestures.BUTTON_RIGHT)),
            g.up(2, 200f, 100f, 140),
        )
    }

    @Test
    fun twoFingerSwipeIsAWheelAndNotAClick() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        g.down(2, 200f, 100f, 10)
        // Both fingers move 25 px down; the centroid travels half that each
        // time, so the second move crosses the 20 px notch.
        assertTrue(g.move(1, 100f, 125f).isEmpty())
        val actions = g.move(2, 200f, 125f)
        assertEquals(
            listOf(TouchAction.Wheel(150f, 125f, 0, -1)),
            actions,
        )
        assertTrue(g.up(1, 100f, 125f, 300).isEmpty())
        assertTrue(g.up(2, 200f, 125f, 320).isEmpty())
    }

    @Test
    fun aTwoFingerGestureThatMovedDoesNotRightClick() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        g.down(2, 200f, 100f, 10)
        // Both fingers move together in small steps so the span stays inside
        // the pinch threshold: this is a scroll, not a pinch or a tap.
        for (step in 1..4) {
            g.move(1, 100f + step * 10f, 100f)
            g.move(2, 200f + step * 10f, 100f)
        }
        assertTrue(g.up(1, 140f, 100f, 200).isEmpty())
        assertTrue(g.up(2, 240f, 100f, 220).isEmpty())
    }

    @Test
    fun draggingTheRemainingFingerAfterATwoFingerTapIsNotAClick() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        g.down(2, 200f, 100f, 10)
        assertTrue(g.up(1, 100f, 100f, 100).isEmpty())
        // The second finger moves instead of lifting straight away.
        assertTrue(g.move(2, 300f, 100f).isEmpty())
        assertTrue(g.up(2, 300f, 100f, 140).isEmpty())
    }

    @Test
    fun pinchHoldsCtrlAndReleasesIt() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        g.down(2, 200f, 100f, 10)
        // 100 px -> 200 px span: the pinch threshold is crossed.
        val start = g.move(2, 300f, 100f)
        assertEquals(TouchAction.Control(true), start.first())
        assertEquals(TouchAction.Move(200f, 100f), start.last())

        val zoom = g.move(2, 340f, 100f)
        assertEquals(1, zoom.size)
        val wheel = zoom.first() as TouchAction.Wheel
        assertEquals(0, wheel.dx)
        assertTrue(wheel.dy < 0)

        // Lifting one finger ends the pinch and must not leave Ctrl held.
        assertEquals(
            listOf(TouchAction.Control(false)),
            g.up(1, 100f, 100f, 400),
        )
        // The last finger lifting is not a right click after a pinch.
        assertTrue(g.up(2, 340f, 100f, 420).isEmpty())
    }

    @Test
    fun secondFingerEndsAHeldDrag() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        g.longPress(520)
        assertEquals(
            listOf(TouchAction.ButtonUp(100f, 100f, TouchGestures.BUTTON_LEFT)),
            g.down(2, 200f, 100f, 600),
        )
    }

    @Test
    fun cancelReleasesEverything() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        g.longPress(520)
        assertEquals(
            listOf(TouchAction.ButtonUp(100f, 100f, TouchGestures.BUTTON_LEFT)),
            g.cancel(),
        )
        // Nothing is left over for the next gesture.
        assertTrue(g.down(2, 10f, 10f, 700).isEmpty())
    }

    @Test
    fun thirdFingerDoesNotResetTheScrollGesture() {
        val g = gestures()
        g.down(1, 100f, 100f, 0)
        g.down(2, 200f, 100f, 10)
        assertTrue(g.down(3, 300f, 100f, 20).isEmpty())
        // The centroid now includes the third finger; the gesture is still
        // alive and a swipe still scrolls.
        val actions = g.move(3, 300f, 200f)
        assertTrue(actions.all { it is TouchAction.Wheel || it is TouchAction.Move })
    }
}
