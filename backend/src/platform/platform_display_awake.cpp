#include "platform/display_awake.h"

#include <atomic>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <IOKit/pwr_mgt/IOPMLib.h>
#endif

namespace molink::platform {
namespace {

/// Last value handed to keep_display_awake(). Mirrors what the caller asked
/// for, so a viewer that reconnects mid-session can read it back without
/// querying the OS.
std::atomic<bool> g_awake{false};

#if defined(_WIN32)

/// Per-thread execution state: ES_CONTINUOUS keeps the flags in force until
/// the same thread clears them, which is enough because the capture session
/// thread outlives every viewer connection.
void apply_awake(bool awake) {
  if (awake) {
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED |
                            ES_SYSTEM_REQUIRED);
    // ES_DISPLAY_REQUIRED only prevents a sleep; the monitor may already be
    // off. A monitor-power -1 broadcast turns it back on.
    SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, -1);
  } else {
    SetThreadExecutionState(ES_CONTINUOUS);
  }
}

#elif defined(__APPLE__)

/// Power assertions are global handles: one lives for as long as the viewer
/// session, and the "no display sleep" type also blocks the screen saver.
IOPMAssertionID g_assertion = kIOPMNullAssertionID;

void apply_awake(bool awake) {
  if (awake) {
    if (g_assertion == kIOPMNullAssertionID) {
      IOPMAssertionCreateWithName(
          kIOPMAssertionTypeNoDisplaySleep, kIOPMAssertionLevelOn,
          CFSTR("moLink viewer connected"), &g_assertion);
    }
    // The assertion prevents a future sleep; a panel that is already dark
    // needs declared user activity to come back.
    IOPMAssertionID activity = kIOPMNullAssertionID;
    IOPMAssertionDeclareUserActivity(CFSTR("moLink viewer connected"),
                                     kIOPMUserActiveLocal, &activity);
    if (activity != kIOPMNullAssertionID) IOPMAssertionRelease(activity);
  } else if (g_assertion != kIOPMNullAssertionID) {
    IOPMAssertionRelease(g_assertion);
    g_assertion = kIOPMNullAssertionID;
  }
}

#else

/// No portable call exists for the Linux desktops moLink targets: keeping the
/// session from idling would mean a D-Bus client (org.freedesktop.ScreenSaver
/// / the GNOME session manager) inside the core. Until that dependency is
/// opted in, the request is recorded and the desktop policy is left alone.
void apply_awake(bool) {}

#endif

}  // namespace

void keep_display_awake(bool awake) {
  g_awake.store(awake);
  apply_awake(awake);
}

bool display_awake_requested() { return g_awake.load(); }

}  // namespace molink::platform
