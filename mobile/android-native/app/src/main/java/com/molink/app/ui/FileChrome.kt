package com.molink.app.ui

/// Layout decisions for the file panel that depend only on the space it has.
///
/// Every panel is drawn inside the session page's IME padding, so a keyboard
/// takes its height out of the panel rather than covering it. On a landscape
/// screen that leaves the file panel roughly a fifth of the display: its title
/// row, path row and search row are fixed-height siblings of a weighted list,
/// Compose measures them in order against the remaining height, and the search
/// field -- the one control the keyboard exists for -- was measured at 3 px, so
/// the user could not see what was being typed.
object FileChrome {

    /// Height below which the panel keeps only what filtering needs: the field,
    /// the match count and the matches themselves. A landscape screen with the
    /// keyboard up lands near 110 dp; the same screen without the keyboard is
    /// about 350 dp, and a portrait screen keeps 480 dp even with the keyboard
    /// up, so neither drops its navigation rows.
    const val COMPACT_HEIGHT_DP = 260f

    fun compact(availableHeightDp: Float): Boolean = availableHeightDp < COMPACT_HEIGHT_DP
}
