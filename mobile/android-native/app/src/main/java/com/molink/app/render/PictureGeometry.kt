package com.molink.app.render

/// Where the remote picture sits inside the view. One rectangle is used for
/// drawing the tile bitmap, for placing the video surface and for inverting a
/// touch, so a tap always lands where it looks.
data class PictureBounds(
    val left: Float,
    val top: Float,
    val right: Float,
    val bottom: Float,
) {
    val width: Float get() = right - left
    val height: Float get() = bottom - top

    fun contains(x: Float, y: Float): Boolean =
        x >= left && x <= right && y >= top && y <= bottom
}

object PictureGeometry {
    /// `fit` letterboxes: the largest rectangle with the host's aspect ratio,
    /// bars on the short side. `fill` covers the view instead, cropping the
    /// overflow evenly on both sides -- the desktop is never stretched, since
    /// a stretched picture makes every pointer coordinate wrong.
    /// The rectangle is centred in both modes, so the cropping is symmetric.
    fun rect(viewW: Float, viewH: Float, imageW: Int, imageH: Int, fill: Boolean): PictureBounds? {
        if (imageW <= 0 || imageH <= 0 || viewW <= 0f || viewH <= 0f) return null
        val scaleX = viewW / imageW
        val scaleY = viewH / imageH
        val scale = if (fill) maxOf(scaleX, scaleY) else minOf(scaleX, scaleY)
        val width = imageW * scale
        val height = imageH * scale
        val left = (viewW - width) / 2f
        val top = (viewH - height) / 2f
        return PictureBounds(left, top, left + width, top + height)
    }
}
