package com.molink.app.net

/// What the host's welcome says this session may do.
///
/// The host answers `welcome.capabilities` with one boolean per bit (screen,
/// input, clipboard_read, clipboard_write, files_read, files_write, audio,
/// chat, logs, restart) and keeps `welcome.input` / `files` / `clipboard` /
/// `audio` as the older summary fields. A host running with the
/// `view_only` or `assist` access policy therefore tells the phone up front
/// which controls would be refused, instead of leaving the user to tap dead
/// buttons.
///
/// A core that predates the object sends neither; the missing value keeps the
/// historical "everything allowed" answer, so an old host never makes the app
/// hide working controls.
data class SessionCaps(
    val screen: Boolean = true,
    val input: Boolean = true,
    val clipboardRead: Boolean = true,
    val clipboardWrite: Boolean = true,
    val filesRead: Boolean = true,
    val filesWrite: Boolean = true,
    val audio: Boolean = true,
    val chat: Boolean = true,
    val logs: Boolean = true,
    val restart: Boolean = true,
) {
    /// The host shows the picture but refuses keyboard and pointer: a
    /// monitoring session. The page says so once instead of sending input the
    /// host would answer with `forbidden`.
    val viewOnly: Boolean get() = !input

    /// The file page is worth opening when either half is granted: browsing
    /// needs read, uploading needs write.
    val files: Boolean get() = filesRead || filesWrite

    /// The clipboard panel is worth opening when either direction is granted.
    val clipboard: Boolean get() = clipboardRead || clipboardWrite

    companion object {
        val all = SessionCaps()

        /// Builds the capability set from the flat `name -> allowed` map the
        /// welcome parser produces. Unknown keys are ignored and missing ones
        /// stay `true`, which is what a client older than this field expects.
        fun of(values: Map<String, Boolean>): SessionCaps = SessionCaps(
            screen = values["screen"] ?: true,
            input = values["input"] ?: true,
            clipboardRead = values["clipboard_read"] ?: true,
            clipboardWrite = values["clipboard_write"] ?: true,
            filesRead = values["files_read"] ?: true,
            filesWrite = values["files_write"] ?: true,
            audio = values["audio"] ?: true,
            chat = values["chat"] ?: true,
            logs = values["logs"] ?: true,
            restart = values["restart"] ?: true,
        )
    }
}
