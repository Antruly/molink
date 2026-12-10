package com.molink.app.render

/// 触控板 mapping: a finger's movement over the picture becomes a relative
/// movement of a cursor that lives in picture coordinates (0..1). The step is
/// divided by the picture's size on screen, so the same finger travel moves
/// the host pointer across the whole desktop whether the picture fills the
/// phone or is letterboxed, and the cursor stops at the edges instead of
/// disappearing.
object TrackpadPointer {
    fun step(x: Float, y: Float, dx: Float, dy: Float, width: Float, height: Float): Pair<Float, Float> {
        // A picture that has not been laid out yet (or a zero-size rect in a
        // collapsed window) has no scale to divide by; leave the cursor where
        // it is rather than producing NaN.
        if (width <= 0f || height <= 0f) return x to y
        val nx = (x + dx / width).coerceIn(0f, 1f)
        val ny = (y + dy / height).coerceIn(0f, 1f)
        return nx to ny
    }
}
