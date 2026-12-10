package com.molink.app.net

/**
 * A physical mouse (OTG or Bluetooth) as Android reports it.
 *
 * The touch path cannot express this device: a mouse moves the pointer without
 * pressing, its wheel is a discrete scroll, and it has right and middle
 * buttons. Android delivers those three as generic motion events, so they are
 * translated here into the host's `move` / `wheel` / `button` messages.
 *
 * `MotionEvent.AXIS_VSCROLL` is positive when the wheel turns away from the
 * user (the page scrolls up) and `AXIS_HSCROLL` is positive to the right. The
 * host follows the browser convention -- positive `dy` is down, positive `dx`
 * is right -- and takes whole notches. Precision wheels report in 1/120 of a
 * notch, so the fraction is carried into the next event: rounding each event
 * on its own would turn a slow turn into no scroll at all.
 */
class MouseWheel {
    private var horizontal = 0f
    private var vertical = 0f

    data class Notches(val dx: Int, val dy: Int) {
        val empty: Boolean get() = dx == 0 && dy == 0
    }

    fun take(axisH: Float, axisV: Float): Notches {
        if (axisH.isFinite()) horizontal += axisH
        if (axisV.isFinite()) vertical += axisV
        val dx = wholeNotches(horizontal).also { horizontal -= it }
        // A wheel turned up scrolls the picture up, which is a negative dy.
        val dy = -wholeNotches(vertical).also { vertical -= it }
        return Notches(
            dx.coerceIn(-MAX_PER_EVENT, MAX_PER_EVENT),
            dy.coerceIn(-MAX_PER_EVENT, MAX_PER_EVENT),
        )
    }

    /// Truncates towards zero and leaves the remainder in the accumulator.
    private fun wholeNotches(value: Float): Int = when {
        value >= 1f -> value.toInt()
        value <= -1f -> -((-value).toInt())
        else -> 0
    }

    private companion object {
        /// One spin of a free-wheeling mouse can report dozens of notches in a
        /// single event; the host only needs to know it was a fast scroll.
        const val MAX_PER_EVENT = 8
    }
}

/// The host numbers its buttons the X11 way (1 left, 2 middle, 3 right), while
/// Android reports the button that changed as a `MotionEvent.BUTTON_*` bit.
object MouseButtons {
    fun hostButton(actionButton: Int): Int? = when (actionButton) {
        BUTTON_PRIMARY -> Molk.BUTTON_LEFT
        BUTTON_SECONDARY -> Molk.BUTTON_RIGHT
        BUTTON_TERTIARY -> Molk.BUTTON_MIDDLE
        else -> null
    }

    // MotionEvent.BUTTON_* values, kept as literals so this file stays a plain
    // JVM type that the unit tests can load.
    const val BUTTON_PRIMARY = 1
    const val BUTTON_SECONDARY = 2
    const val BUTTON_TERTIARY = 4
}
