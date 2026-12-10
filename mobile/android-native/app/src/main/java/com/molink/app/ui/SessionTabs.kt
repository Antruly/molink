package com.molink.app.ui

/// The two tabs a session shows: the live picture and the host's files.
///
/// The file page is not a modal over the desktop any more: the session reads
/// as a page with two tabs. The picture tab is a switch away from the file
/// page; the socket, decoder and toolbar survive because the session owns
/// them, not the panel.
enum class SessionTab(val label: String) {
    Picture("画面"),
    Files("文件");

    fun other(): SessionTab = if (this == Picture) Files else Picture
}

/// Selection rules for the tab row, kept apart from Compose so the cheap part
/// can be tested on the JVM.
object SessionTabs {

    /// True when tapping @p target leaves the current page: tapping the tab
    /// the user is already on must not flicker or rebuild the file list.
    fun switches(current: SessionTab, target: SessionTab): Boolean = current != target

    /// The tabs a session can show. A host that grants no file capability has
    /// no 文件 tab, and the picture tab is then the only one -- the row is
    /// hidden rather than drawn with a dead half.
    fun available(files: Boolean): List<SessionTab> =
        if (files) listOf(SessionTab.Picture, SessionTab.Files)
        else listOf(SessionTab.Picture)

    /// Which tab a transfer result should land on. A finished or failed file
    /// is *about* files, so it opens 文件; everything else stays on the
    /// picture.
    fun forFilesRequest(requested: Boolean): SessionTab =
        if (requested) SessionTab.Files else SessionTab.Picture
}
