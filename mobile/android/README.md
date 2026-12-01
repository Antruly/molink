# moLink Android shell (M1 / M1.5)

A Kotlin + WebView **control-side** client. It loads the existing moLink Web UI
from a host's core (`http://<host>:<port>/`) and adds the parts a browser cannot
do by itself: touchpad-style gestures, the system file picker, downloads into
`Download/`, a recent-host list, a foreground keep-alive service, an on-screen
key strip and a clipboard bridge.

This is stage A of the mobile plan (roadmap §7): no native decoder, no
`MediaCodec`, and the phone is not a host. The Web UI's existing tile/stream
renderer is used as-is.

```
mobile/android/
  settings.gradle.kts          Aliyun Maven mirrors first
  build.gradle.kts             AGP 8.5.2 / Kotlin 1.9.24
  gradle/wrapper/              Gradle 8.7, Tencent mirror
  app/src/main/
    AndroidManifest.xml
    java/com/molink/remote/
      HostSetupActivity.kt     address + verification code + recent hosts
      MainActivity.kt          WebView activity, file chooser, downloads,
                               foreground service, key strip
      SessionView.kt           WebView config + JS gesture/clipboard bridges
      HostTarget.kt            host:port parsing / URL building
      RecentHosts.kt           recent-host rules + SharedPreferences JSON
      ModifierKeys.kt          key-strip modifiers -> molinkKeys() call
      SessionService.kt        dataSync foreground service + notification
      ClipboardBridge.kt       MolinkClipboard JSON protocol
      Downloads.kt             Download/ writer (MediaStore + legacy)
    res/                       layouts, English + Chinese strings, theme, icon
```

## Requirements

- JDK 17 (Temurin 17 is what this was built with).
- Android SDK with:
  - `platforms;android-34`
  - `build-tools;34.0.0`
  - `platform-tools`
- Network access to the Tencent Gradle mirror and the Aliyun Maven mirrors.
  They are configured in `gradle/wrapper/gradle-wrapper.properties` and
  `settings.gradle.kts`; no extra setup is needed.

Installing the SDK without Android Studio:

```bash
export ANDROID_HOME="$HOME/.local/android-sdk"
mkdir -p "$ANDROID_HOME"
# commandline-tools zip from https://developer.android.com/studio#command-tools
unzip commandlinetools-linux-*.zip -d "$ANDROID_HOME/cmdline-tools"
mv "$ANDROID_HOME/cmdline-tools/cmdline-tools" "$ANDROID_HOME/cmdline-tools/latest"
yes | "$ANDROID_HOME/cmdline-tools/latest/bin/sdkmanager" --licenses
"$ANDROID_HOME/cmdline-tools/latest/bin/sdkmanager" \
  "platform-tools" "platforms;android-34" "build-tools;34.0.0"
```

Also export `JAVA_HOME` to a JDK 17 installation. AGP finds the SDK through
`ANDROID_HOME`; a `local.properties` with `sdk.dir=...` works too but is not
needed (and is git-ignored).

## Build

```bash
cd mobile/android
export JAVA_HOME=/path/to/jdk-17
export ANDROID_HOME=/path/to/android-sdk
./gradlew :app:assembleDebug
```

The first run downloads Gradle 8.7 from the Tencent mirror and the Android
Gradle plugin / AndroidX artifacts from Aliyun. The APK ends up at:

```
app/build/outputs/apk/debug/app-debug.apk
```

`compileSdk 34`, `minSdk 24`, `targetSdk 34`, application id
`com.molink.remote`.

## Install

With USB debugging enabled:

```bash
"$ANDROID_HOME/platform-tools/adb" install -r app/build/outputs/apk/debug/app-debug.apk
```

Or copy the APK to the phone and open it (allow installation from unknown
sources for the file manager). The launcher entry is **moLink Remote**.

## Using it

1. On the host, enable **remote access** (`allow_remote_access`) **and** the
   **web client** (`allow_web_client`) in **Security**. The phone loads the
   host's own Web UI, so a non-loopback page must be allowed. Note the address
   (`IP:port`, usually `:28418`) and the current verification code. Without
   these two switches the WebView receives HTTP 403 and the app says so.
2. In the app enter `192.168.1.10:28418` (the port defaults to 28418) and the
   code, then tap **Connect**.
3. The shell opens the host UI's **popout session entry point**:
   `http://<host>:<port>/?popout=1&host=...&port=...&token=<code>`.
   That is the same URL the desktop shell uses for a session window: it skips
   the host home screen and the login form and creates one desktop session
   immediately, so the picture appears without typing the address and code a
   second time. (The plain root `/` is only the host's home screen; it first
   asks for the code and then still needs a connect form submission.)
4. The top bar has **Keyboard** (focus the remote IME input and show the system
   keyboard), **Reload**, and **Host** (back to the address screen).
5. The address screen lists the last 12 hosts, most recent first. Tapping one
   fills the address field; long-pressing removes it. Only the address, port
   and (once known) device name are stored — never the verification code.
6. The collapsible **Keys** strip at the bottom toggles Ctrl/Alt/Shift/Win and
   sends Esc/Tab/arrows/Enter/Backspace plus Ctrl+C/V/X/Z, Alt+Tab and
   Ctrl+Shift+Esc. Each press goes through `window.molinkKeys(modifiers, key)`
   in the page, which dispatches the same keydown/keyup sequence a physical
   keyboard would.
7. A live session runs a `dataSync` foreground service with a low-priority
   `Controlling <host>` notification. Leaving the app or locking the screen
   does not pause the WebView; closing the activity (Host button, back, task
   removal) stops the service.

The Web UI's layout and touch handling are not changed. Everything it already
supports (session control, file drawer, clipboard panel, virtual keyboard
button, quality panel, ...) stays available and uses normal touch input. The
page gains one small shell hook (`window.molinkKeys` for the native key strip)
and looks for the native `window.MolinkClipboard` object on its clipboard
buttons.

The app does not need (and cannot obtain) the host's per-launch `client`
token. `/api/device` serves it to loopback peers only, so a phone is never
allowed to read it; non-loopback UI access is governed by the host's
`allow_web_client` + `allow_remote_access` switches instead.

### Optional `?client=` token

The client token only gates the host's UI for a **loopback** page. If you are
testing with the host and the phone on the same machine (adb port forwarding,
an emulator), pass it when starting the setup activity:

```bash
adb shell am start -n com.molink.remote/.HostSetupActivity \
  --es client_token <token> --es host 192.168.1.10 --ei port 28418 --es code 123456
```

The token is added as `&client=` to the popout URL. Without it the popout URL
carries no `client` parameter.

## Gestures

All gestures apply **only on the remote picture**. Touches on toolbars,
dialogs, the file drawer and the page's own mobile dock go to the WebView
normally.

| Gesture | Remote action |
| --- | --- |
| One-finger tap | left click |
| One-finger drag | `mousemove` (no button held) |
| Long press, then drag | left button held for a drag |
| Two-finger tap | right click |
| Two-finger swipe | wheel (20 px of finger travel = one notch) |
| Two-finger pinch | Ctrl held + wheel (host zoom, no local WebView zoom) |

The pinch puts the remote cursor at the pinch centre first, so the host zooms
where the fingers are.

### How it is implemented

The gesture decisions live in `TouchGestures.kt` — plain Kotlin with no
Android types, covered by JVM unit tests (`TouchGesturesTest`). The WebView
side is a thin JavaScript bridge injected on both `onPageStarted` and
`onPageFinished` (it is idempotent). The bridge:

1. Installs **capture-phase** `pointerdown/move/up/cancel` listeners on
   `window`.
2. Recognises the remote picture by its stable Tailwind markers
   `touch-none select-none outline-none`; a touch that starts anywhere else is
   not consumed, so the normal UI keeps working. Overlays that live inside the
   picture (`data-local-input`, buttons, the draggable call/quick handles) are
   treated as local too.
3. Consumes the raw touch pointer events (`preventDefault`,
   `stopImmediatePropagation`) so React never sees the touch as a held left
   button.
4. Forwards pointer id/position/time to `MoLinkTouch` (`@JavascriptInterface`)
   and applies the returned action list by dispatching **synthetic**
   `PointerEvent`s (`pointerType: 'touch'`, `pointerId: 1`) straight at the
   picture element. React's delegated handlers turn those into the existing
   `{k:"move"}` / `{k:"button"}` input messages.
5. Dispatches synthetic `WheelEvent`s (`deltaMode: 0`, 100 px per notch) on the
   picture; the Web UI's existing wheel listener sends `{k:"wheel"}`.
6. For pinch, dispatches synthetic `KeyboardEvent`s for `ControlLeft` around
   the wheel events, so the host receives Ctrl+wheel. The Ctrl key is released
   when the gesture ends or is cancelled.

Why not `WebView.dispatchTouchEvent`? Forwarding raw touches produces real
touch/pointer events, and the page interprets a touch as button-down drag and
two fingers as its own pinch/scroll paths. That is not the touchpad mapping.
Dispatching our own pointer events gives exact control and keeps non-picture UI
untouched. The only compatibility shim needed is a no-op wrapper around
`Element.setPointerCapture`/`releasePointerCapture`: a synthesised pointer has
no active pointer id, and Chromium would otherwise throw before the page's
button-down code runs.

Three-finger gestures and physical mice/keyboards are **not** implemented in
M1.

## Keyboard, clipboard, files

- **Keyboard**: `windowSoftInputMode="adjustResize"`. Tapping the remote
  picture focuses the page's hidden IME input (the Web UI's normal touch
  behaviour); the top-bar **Keyboard** button does the same explicitly and
  shows the system IME.
- **Clipboard**: the page is served over plain `http://`, which is not a secure
  context, so `navigator.clipboard` is usually unavailable. The shell adds
  `window.MolinkClipboard` (`getText()` / `setText()` returning JSON); the Web
  UI's "copy from remote" and "paste to remote" buttons use it when present and
  keep the old browser path otherwise. Reads are only attempted while the
  activity is resumed. Android 10+ may return an empty clipboard on the first
  read (the page then asks the user to copy something on the phone first);
  automatic phone→host clipboard polling still uses `navigator.clipboard` and
  therefore stays inactive inside the WebView. Text only — files are unchanged.
- **Upload**: `WebChromeClient.onShowFileChooser` opens `ACTION_OPEN_DOCUMENT`
  with the page's MIME filters and multiple selection when requested.
- **Download**:
  - `http(s)://` → `DownloadManager`, destination
    `Environment.DIRECTORY_DOWNLOADS`.
  - `data:` → decoded and written to `Download/` directly.
  - `blob:` → the page's blob is renderer-local, so the injected bridge reads
    it and streams 192 KiB base64 chunks over a `JavascriptInterface`; the
    native side writes them to `Download/`.
  - Before Android 10 the app asks for `WRITE_EXTERNAL_STORAGE` on the first
    download (declared with `maxSdkVersion=28`).
  - Folder upload (`webkitdirectory`) is not mapped to
    `ACTION_OPEN_DOCUMENT_TREE`; it falls back to a normal file picker.

## Status / limitations

Verified on the build machine (no emulator or physical device was available):

- `./gradlew :app:assembleDebug` succeeds and produces an installable APK.
- `./gradlew :app:testDebugUnitTest` passes the JVM tests for URL building,
  the gesture recogniser, recent-host ordering/dedup/limit, the modifier→key
  mapping and the clipboard JSON envelope.
- `aapt2 dump badging` on the debug APK reports `com.molink.remote` 0.12.46,
  minSdk 24 / targetSdk 34, and the foreground-service permissions. The merged
  manifest declares `.SessionService` with `foregroundServiceType="dataSync"`
  (`0x1`).

Not verified on hardware:

- **Connecting to a real host and seeing a picture.** The popout URL, the
  session handshake, the touch gestures, IME show/hide, the file chooser, and
  downloads are implemented and unit/compile verified, but no phone or
  emulator was available to exercise them end to end.
- **Foreground keep-alive, the key strip and the clipboard bridge.** They
  compile and their pure logic is unit-tested, but no device confirmed that
  the service survives a locked screen, that the synthetic key events reach
  the host, or that `MolinkClipboard` reads/writes the real clipboard.

Not implemented yet:

- Native decoding / `MediaCodec` (stage B), `SurfaceView` rendering.
- Phone-as-host (screen capture / input injection, stage C).
- Stopping the service on a mid-session disconnect: the page has no "session
  ended" signal to the shell yet, so the service runs until the activity is
  destroyed or the task is removed.
- Camera/microphone `onPermissionRequest` handling (the Web UI's voice call
  will not get microphone permission yet).
- Pop-out windows (`window.open`): the mobile Web UI uses tabs.
- Self-signed HTTPS: the shell talks plain HTTP; a host with a self-signed
  certificate would show a WebView certificate error.
- Physical mouse/keyboard (OTG) mapping and an orientation lock.
