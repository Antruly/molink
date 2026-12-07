#pragma once

/// Keep the local display and the machine awake while a remote viewer is
/// connected.
///
/// This is the one place that talks to the OS power-management API, so the
/// capture pipeline no longer needs to know whether it runs on Windows,
/// macOS or Linux. Associated with the platform layer by design: it is an
/// OS facility, not a capture detail.
namespace molink::platform {

/// Request (or drop) the "viewer connected" state.
///
/// Idempotent in the sense that the caller may repeat the same value on every
/// viewer attach/detach: the platform side only creates one assertion, and a
/// repeated call never leaves a second one behind. Windows additionally asks
/// the monitor to power back on, because ES_DISPLAY_REQUIRED alone does not
/// wake a panel that is already off.
void keep_display_awake(bool awake);

/// True when the most recent call asked for the display to stay awake. Used
/// by diagnostics and tests; it reports the request, not the OS state.
bool display_awake_requested();

}  // namespace molink::platform
