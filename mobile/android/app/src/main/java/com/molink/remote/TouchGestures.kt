package com.molink.remote

import kotlin.math.abs
import kotlin.math.sqrt

/**
 * One pointer/keyboard action the gesture recogniser asks the page to
 * synthesise. Coordinates are CSS pixels inside the remote picture; buttons
 * use the browser numbering (`0` left, `2` right), so the JavaScript side can
 * pass them straight to a `PointerEvent`.
 */
sealed interface TouchAction {
    data class Move(val x: Float, val y: Float) : TouchAction
    data class Click(val x: Float, val y: Float, val button: Int) : TouchAction
    data class ButtonDown(val x: Float, val y: Float, val button: Int) : TouchAction
    data class ButtonUp(val x: Float, val y: Float, val button: Int) : TouchAction
    data class Wheel(val x: Float, val y: Float, val dx: Int, val dy: Int) : TouchAction
    data class Control(val down: Boolean) : TouchAction
}

/**
 * Touchpad gesture recogniser for the remote picture.
 *
 * Touches are recognised here (in Kotlin, so the mapping is unit-tested) and
 * the JavaScript bridge only synthesises the resulting pointer events. The
 * mapping is the touchpad one:
 *
 *  - one-finger tap: left click
 *  - one-finger drag: pointer move (no button held)
 *  - long press, then drag: left button held for a drag
 *  - two-finger tap: right click
 *  - two-finger swipe: wheel
 *  - two-finger pinch: Ctrl + wheel (host-side zoom)
 *
 * Raw touches are never forwarded as-is: the Web UI treats a touch as a held
 * left button, so a plain finger drag would drag the remote instead of moving
 * its pointer. Synthesising pointer events keeps pointer semantics while the
 * page's own React handlers still receive exactly the events they expect.
 *
 * The class is deliberately free of Android types; [down]/[move]/[up] take an
 * explicit timestamp so tests can drive time.
 */
class TouchGestures(
    private val longPressMs: Long = 500L,
    private val moveThresholdPx: Float = 8f,
    private val scrollStepPx: Float = 20f,
    private val pinchRatio: Float = 0.12f,
) {

    private enum class Mode { IDLE, PENDING, HOVER, DRAG, TWO, PINCH }

    private class Point(var x: Float, var y: Float)

    private val points = LinkedHashMap<Int, Point>()
    private var mode = Mode.IDLE

    private var startX = 0f
    private var startY = 0f
    private var startedAt = 0L

    private var twoStartedAt = 0L
    private var twoStartX = 0f
    private var twoStartY = 0f
    private var twoTapCandidate = false
    private var twoMoved = false

    private var scrollAccX = 0f
    private var scrollAccY = 0f
    private var lastX = 0f
    private var lastY = 0f

    private var pinchStart = 0f
    private var pinchNotches = 0
    private var ctrlHeld = false

    /** The first finger went down on the picture. */
    fun down(id: Int, x: Float, y: Float, now: Long): List<TouchAction> {
        val out = mutableListOf<TouchAction>()
        if (points.isEmpty()) {
            points[id] = Point(x, y)
            mode = Mode.PENDING
            startX = x
            startY = y
            startedAt = now
            twoTapCandidate = false
            twoMoved = false
            scrollAccX = 0f
            scrollAccY = 0f
            lastX = x
            lastY = y
            return out
        }

        val multi = mode == Mode.TWO || mode == Mode.PINCH
        if (mode == Mode.DRAG) {
            // A second finger ends a one-finger drag; never leave a button
            // held while the gesture turns into a scroll or pinch.
            out.add(TouchAction.ButtonUp(lastX, lastY, BUTTON_LEFT))
        }
        points[id] = Point(x, y)
        if (multi) {
            // Third finger: keep the existing gesture, only refresh the
            // centroid so scroll/pinch continue smoothly.
            val center = centroid()
            lastX = center.x
            lastY = center.y
            return out
        }

        val wasPending = mode == Mode.PENDING
        mode = Mode.TWO
        twoStartedAt = now
        val center = centroid()
        twoStartX = center.x
        twoStartY = center.y
        twoTapCandidate = wasPending
        twoMoved = false
        scrollAccX = 0f
        scrollAccY = 0f
        lastX = center.x
        lastY = center.y
        // The pinch baseline is the distance between the two fingers as they
        // landed, so the first move compares against it.
        pinchStart = span()
        pinchNotches = 0
        return out
    }

    fun move(id: Int, x: Float, y: Float): List<TouchAction> {
        val point = points[id] ?: return emptyList()
        point.x = x
        point.y = y
        return when (mode) {
            Mode.PENDING -> {
                val dx = x - startX
                val dy = y - startY
                if (dx * dx + dy * dy > moveThresholdPx * moveThresholdPx) {
                    mode = Mode.HOVER
                    listOf(TouchAction.Move(x, y))
                } else {
                    emptyList()
                }
            }
            Mode.HOVER, Mode.DRAG -> listOf(TouchAction.Move(x, y))
            Mode.TWO, Mode.PINCH -> {
                if (points.size < 2) {
                    // One finger of a two-finger gesture is still down. It
                    // must not become cursor movement, and moving it means
                    // the gesture was not a two-finger tap.
                    twoMoved = true
                    emptyList()
                } else {
                    multiTouch()
                }
            }
            Mode.IDLE -> emptyList()
        }
    }

    fun up(id: Int, x: Float, y: Float, now: Long): List<TouchAction> {
        val point = points[id] ?: return emptyList()
        point.x = x
        point.y = y
        val out = mutableListOf<TouchAction>()
        when (mode) {
            Mode.PENDING -> {
                points.remove(id)
                mode = Mode.IDLE
                if (now - startedAt <= longPressMs) {
                    out.add(TouchAction.Click(x, y, BUTTON_LEFT))
                }
            }
            Mode.HOVER -> {
                points.remove(id)
                mode = Mode.IDLE
            }
            Mode.DRAG -> {
                points.remove(id)
                mode = Mode.IDLE
                out.add(TouchAction.ButtonUp(x, y, BUTTON_LEFT))
            }
            Mode.TWO, Mode.PINCH -> {
                points.remove(id)
                if (points.isNotEmpty()) {
                    // Keep the two-finger gesture alive until the last finger
                    // lifts; the remaining finger must not become a tap or a
                    // cursor. Release Ctrl as soon as the pinch is over. The
                    // centroid is left alone so a two-finger tap still clicks
                    // at the middle of both fingers.
                    if (ctrlHeld) {
                        ctrlHeld = false
                        out.add(TouchAction.Control(false))
                    }
                    return out
                }
                if (ctrlHeld) {
                    ctrlHeld = false
                    out.add(TouchAction.Control(false))
                }
                if (mode == Mode.TWO && twoTapCandidate && !twoMoved &&
                    now - twoStartedAt <= longPressMs
                ) {
                    out.add(TouchAction.Click(lastX, lastY, BUTTON_RIGHT))
                }
                mode = Mode.IDLE
                twoTapCandidate = false
                twoMoved = false
                pinchStart = 0f
                pinchNotches = 0
            }
            Mode.IDLE -> {
                points.remove(id)
            }
        }
        return out
    }

    /** The finger did not move for [longPressMs]: hold the left button. */
    fun longPress(now: Long): List<TouchAction> {
        if (now - startedAt < longPressMs) return emptyList()
        if (mode != Mode.PENDING || points.size != 1) return emptyList()
        val point = points.values.first()
        mode = Mode.DRAG
        lastX = point.x
        lastY = point.y
        return listOf(TouchAction.ButtonDown(point.x, point.y, BUTTON_LEFT))
    }

    /**
     * The page lost the pointer (Android cancels a gesture when the WebView
     * loses focus, for example). Release anything still held.
     */
    fun cancel(): List<TouchAction> {
        // A cancel covers the whole gesture; even one cancelled finger means
        // the gesture as a whole is broken, so release it all.
        return reset()
    }

    /** Release held buttons/keys and forget the gesture. */
    fun reset(): List<TouchAction> {
        val out = mutableListOf<TouchAction>()
        if (mode == Mode.DRAG) {
            out.add(TouchAction.ButtonUp(lastX, lastY, BUTTON_LEFT))
        }
        if (ctrlHeld) {
            ctrlHeld = false
            out.add(TouchAction.Control(false))
        }
        points.clear()
        mode = Mode.IDLE
        twoTapCandidate = false
        twoMoved = false
        pinchStart = 0f
        pinchNotches = 0
        scrollAccX = 0f
        scrollAccY = 0f
        return out
    }

    private fun multiTouch(): List<TouchAction> {
        if (points.size < 2) return emptyList()
        val out = mutableListOf<TouchAction>()
        val center = centroid()

        if (mode == Mode.TWO) {
            if (pinchStart <= 0f) pinchStart = span()
            val ratio = if (pinchStart > 0f) span() / pinchStart else 1f
            if (pinchStart > 0f && abs(ratio - 1f) > pinchRatio) {
                mode = Mode.PINCH
                twoMoved = true
                if (!ctrlHeld) {
                    ctrlHeld = true
                    out.add(TouchAction.Control(true))
                }
                // The host zooms at the cursor; put it under the pinch centre.
                out.add(TouchAction.Move(center.x, center.y))
                pinchNotches = 0
                return out
            }

            val dx = center.x - lastX
            val dy = center.y - lastY
            lastX = center.x
            lastY = center.y
            val fromStartX = center.x - twoStartX
            val fromStartY = center.y - twoStartY
            if (fromStartX * fromStartX + fromStartY * fromStartY >
                moveThresholdPx * moveThresholdPx
            ) {
                twoMoved = true
            }
            scrollAccX += dx
            scrollAccY += dy
            val notchesX = (scrollAccX / scrollStepPx).toInt()
            val notchesY = (scrollAccY / scrollStepPx).toInt()
            scrollAccX -= notchesX * scrollStepPx
            scrollAccY -= notchesY * scrollStepPx
            if (notchesX != 0 || notchesY != 0) {
                // Fingers moving down scroll the remote view up.
                out.add(
                    TouchAction.Wheel(
                        center.x,
                        center.y,
                        if (notchesX == 0) 0 else -notchesX,
                        if (notchesY == 0) 0 else -notchesY,
                    ),
                )
            }
            return out
        }

        if (mode == Mode.PINCH) {
            val ratio = if (pinchStart > 0f) span() / pinchStart else 1f
            val notches = ((ratio - 1f) * 10f).toInt()
            if (notches != pinchNotches) {
                val delta = notches - pinchNotches
                pinchNotches = notches
                if (delta != 0) {
                    out.add(TouchAction.Wheel(center.x, center.y, 0, -delta))
                }
            }
        }
        return out
    }

    private fun centroid(): Point {
        if (points.isEmpty()) return Point(0f, 0f)
        var x = 0f
        var y = 0f
        for (point in points.values) {
            x += point.x
            y += point.y
        }
        return Point(x / points.size, y / points.size)
    }

    private fun span(): Float {
        val iterator = points.values.iterator()
        if (!iterator.hasNext()) return 0f
        val first = iterator.next()
        if (!iterator.hasNext()) return 0f
        val second = iterator.next()
        val dx = first.x - second.x
        val dy = first.y - second.y
        return sqrt(dx * dx + dy * dy)
    }

    companion object {
        const val BUTTON_LEFT = 0
        const val BUTTON_RIGHT = 2
    }
}
