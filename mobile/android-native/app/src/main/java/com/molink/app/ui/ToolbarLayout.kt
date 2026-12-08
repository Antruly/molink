package com.molink.app.ui

/// Where the session toolbar puts its host label and its status lines.
///
/// The toolbar's first row is the host and seven 36 dp buttons; on a portrait
/// phone (360-430 dp wide) that leaves the text column about 92 dp. The address
/// `10.0.2.2:40701` fits there at the default font size, but with the system
/// font at 1.3x the label measured ~134 dp and drew as `10.0....  :40701` --
/// the part that tells two hosts apart was the part clipped away, and the
/// latency line lost its number as well.
///
/// Word-for-word the same problem as [PanelLayout]: the fix is a second row,
/// decided from a pure size test instead of from the label's content. A screen
/// wide enough for the single row (landscape, tablets) keeps it, so the toolbar
/// does not grow where it never had to.
object ToolbarLayout {
    /// A phone held upright is at most ~430 dp wide, so this keeps the second
    /// row for exactly the case that overflows and leaves landscape untouched.
    const val TWO_ROW_BELOW_DP: Float = 480f

    /// Below 1.1x the label column still fits `address:port` at 14 sp; the
    /// clipping starts once the system font is enlarged past that.
    const val LARGE_FONT_SCALE: Float = 1.1f

    fun twoRows(widthDp: Float, fontScale: Float): Boolean =
        widthDp < TWO_ROW_BELOW_DP && fontScale >= LARGE_FONT_SCALE

    /// In the two-row shape the label column keeps the same ~92 dp, so the
    /// port moves under the address instead of ellipsizing the address.
    fun stackLabelPort(twoRows: Boolean, hasPort: Boolean): Boolean = twoRows && hasPort

    /// The toolbar gained an eighth icon (「只看不控」). On a portrait phone the
    /// old seven 36 dp buttons already left the host name ~92 dp; a 36 dp
    /// eighth box would take that to ~56 dp, where `10.0.2.2:40701` no longer
    /// fits. The narrower box keeps the address readable, at the same kind of
    /// below-48 dp target the other toolbar buttons already have. Wide screens
    /// (landscape, tablets) keep the larger visual size.
    fun compactButtons(widthDp: Float): Boolean = widthDp < TWO_ROW_BELOW_DP
}
