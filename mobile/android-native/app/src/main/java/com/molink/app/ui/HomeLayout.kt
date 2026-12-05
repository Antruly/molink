package com.molink.app.ui

/// How the home page arranges its two jobs: connecting (address, code, button)
/// and watching (sessions, recents).
///
/// A phone in portrait is 360-430 dp wide, so two panes would each be narrower
/// than the address field and every host name would ellipsize; the page stays
/// one scrolling column. A phone on its side is 800-900 dp wide and a tablet
/// starts around 800 dp, which is room for the form beside the list instead of
/// under it -- in landscape the single column pushed the session cards below
/// the fold, so a second host was invisible until the user scrolled.
///
/// The rule is width only, not orientation: a small tablet held upright gets
/// the same split as a phone turned on its side, and a phone in a freeform
/// window follows the window it was given.
object HomeLayout {

    /// Below this the two panes would each be narrower than a phone's form.
    const val TWO_PANE_MIN_WIDTH_DP: Float = 720f

    /// The form is the page's first task but needs less width than the cards.
    const val FORM_WEIGHT: Float = 1f
    const val LIST_WEIGHT: Float = 1.15f

    fun twoPane(widthDp: Float): Boolean = widthDp >= TWO_PANE_MIN_WIDTH_DP
}
