package com.molink.app.ui

/// Where the 画面 panel splits into two columns.
///
/// A phone in landscape has roughly 390 dp of height; the panel's own header
/// (network, the host's acknowledgement, the 连接详情 row) then leaves the body
/// under 200 dp, so a single column pushed the quality tiers -- the panel's main
/// content -- out of sight behind a long scroll. Two columns are only used when
/// the screen is short *and* each column still gets a readable width: a phone in
/// portrait, a tablet, or a small landscape window keeps one column.
object PanelLayout {
    /// Height at or above which one column already shows a whole section without
    /// scrolling (portrait phones, tablets, an unfolded foldable).
    const val TALL_SCREEN_DP = 600

    /// The narrowest width a column of tier rows can use without wrapping labels
    /// into unreadable fragments.
    const val MIN_COLUMN_DP = 320

    fun twoColumns(widthDp: Int, heightDp: Int): Boolean =
        heightDp < TALL_SCREEN_DP && widthDp >= MIN_COLUMN_DP * 2
}
