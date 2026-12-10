package com.molink.app.render

/// What the phone's audio focus did, reduced to the four cases the player
/// reacts to. The framework constants are mapped in [SessionAudio], so this
/// stays a plain value the JVM tests can drive.
enum class FocusChange {
    /// Focus is ours again (a call ended, the other app stopped).
    Gain,

    /// Another app took audio for good: the phone must not keep playing.
    Loss,

    /// A call or another brief interruption: pause, then resume.
    LossTransient,

    /// A short sound (a beep, a notification): lower the volume instead of
    /// stopping the host's audio.
    LossTransientCanDuck,
}

/// What playback should do for one focus change.
enum class FocusAction {
    None,

    /// Pause the track but keep the stream: focus gain resumes it where it
    /// stopped. Nothing is torn down, so no reconnect and no host round trip.
    Pause,

    /// Another app now owns audio. Pause, stop asking the host for sound and
    /// tell the user; the panel's switch or coming back to the page restarts
    /// it.
    PauseForGood,

    /// Duck to [AudioFocusPolicy.DUCK_VOLUME] instead of stopping.
    Duck,

    /// Undo whichever pause the phone applied for focus.
    Resume,
}

/// The rules that keep desktop audio polite on a phone. Kept free of Android
/// types so `testDebugUnitTest` can prove every branch without a device.
object AudioFocusPolicy {
    /// `playing` means the host stream is running, `suspended` means this
    /// player already paused itself for focus, `ducked` means it lowered its
    /// own volume. A gain only counts when there is something to undo.
    fun decide(
        change: FocusChange,
        playing: Boolean,
        suspended: Boolean,
        ducked: Boolean,
    ): FocusAction = when (change) {
        FocusChange.Gain ->
            if (suspended || ducked) FocusAction.Resume else FocusAction.None
        FocusChange.Loss ->
            if (playing) FocusAction.PauseForGood else FocusAction.None
        FocusChange.LossTransient ->
            if (playing && !suspended) FocusAction.Pause else FocusAction.None
        FocusChange.LossTransientCanDuck ->
            if (playing && !suspended) FocusAction.Duck else FocusAction.None
    }

    /// Loud enough to tell there is something playing, quiet enough to sit
    /// under the beep or notification that caused the duck.
    const val DUCK_VOLUME = 0.2f

    /// Full volume, restored on gain.
    const val FULL_VOLUME = 1.0f

    /// The panel sentence for a focus pause. A permanent loss stops the host
    /// stream, so the copy says how to bring it back.
    fun pauseLabel(permanent: Boolean): String =
        if (permanent) "已暂停 · 其它应用正在使用声音，关闭再打开开关即可恢复。"
        else "已暂停 · 有来电或其它提示音，结束后自动继续。"
}
