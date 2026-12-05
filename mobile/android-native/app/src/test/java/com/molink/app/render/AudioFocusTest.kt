package com.molink.app.render

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/// The audio focus rules: a remote desktop must not talk over a call, must not
/// stop for a beep, and must not restart itself after another app took audio.
class AudioFocusTest {
    private fun decide(
        change: FocusChange,
        playing: Boolean = true,
        suspended: Boolean = false,
        ducked: Boolean = false,
    ) = AudioFocusPolicy.decide(change, playing, suspended, ducked)

    @Test
    fun gainOnAnUninterruptedStreamDoesNothing() {
        assertEquals(FocusAction.None, decide(FocusChange.Gain))
    }

    @Test
    fun gainAfterATransientPauseResumes() {
        assertEquals(
            FocusAction.Resume,
            decide(FocusChange.Gain, suspended = true),
        )
    }

    @Test
    fun gainAfterADuckRestoresTheVolume() {
        assertEquals(
            FocusAction.Resume,
            decide(FocusChange.Gain, ducked = true),
        )
    }

    @Test
    fun permanentLossStopsAPlayingStream() {
        assertEquals(FocusAction.PauseForGood, decide(FocusChange.Loss))
    }

    @Test
    fun permanentLossOnASilentPlayerIsIgnored() {
        assertEquals(
            FocusAction.None,
            decide(FocusChange.Loss, playing = false),
        )
    }

    @Test
    fun transientLossPausesOnce() {
        assertEquals(FocusAction.Pause, decide(FocusChange.LossTransient))
        assertEquals(
            FocusAction.None,
            decide(FocusChange.LossTransient, suspended = true),
        )
    }

    @Test
    fun canDuckLowersInsteadOfStopping() {
        assertEquals(
            FocusAction.Duck,
            decide(FocusChange.LossTransientCanDuck),
        )
        assertEquals(
            FocusAction.None,
            decide(FocusChange.LossTransientCanDuck, suspended = true),
        )
    }

    @Test
    fun permanentLabelExplainsHowToComeBack() {
        assertTrue(AudioFocusPolicy.pauseLabel(permanent = true).contains("关闭再打开开关"))
        assertTrue(AudioFocusPolicy.pauseLabel(permanent = false).contains("自动继续"))
    }
}
