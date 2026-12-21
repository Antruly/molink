#!/usr/bin/env bash
# Runs inside reactivecircus/android-emulator-runner's script step.
#
# That action feeds the script to `sh` one line at a time, so a multi-line
# command with backslash continuations falls apart ("\: not found"). Keeping
# the logic in a real file also means the same steps can be replayed by hand.
set -euo pipefail

host_dir="${RUNNER_TEMP:-/tmp}/host"
mkdir -p "$host_dir"
printf 'allow_remote_access=1\nallow_web_client=1\nterminal_enabled=1\n' > "$host_dir/settings"

web_root="$GITHUB_WORKSPACE/frontend/dist"
if [ ! -f "$web_root/index.html" ]; then
  echo "no web client at $web_root: the Android shell loads the host's page" >&2
  exit 1
fi

# The host captures a real X11 display: the stream rungs (VP9/VP8) are built by
# the X11 source, the synthetic fallback never constructs the second encoder.
Xvfb :99 -screen 0 1280x800x24 -nolisten tcp > "$host_dir/xvfb.log" 2>&1 &
xvfb_pid=$!
export DISPLAY=:99

MOLINK_CONFIG_DIR="$host_dir" DISPLAY=:99 XDG_SESSION_TYPE=x11 \
  "$GITHUB_WORKSPACE/backend/build/molink-core" --port 28418 \
  --web-root "$web_root" > "$host_dir/core.log" 2>&1 &
host_pid=$!
trap 'kill "$host_pid" "$xvfb_pid" 2>/dev/null || true' EXIT

ready=0
for _ in $(seq 1 60); do
  if curl -fsS http://127.0.0.1:28418/healthz > /dev/null; then
    ready=1
    break
  fi
  sleep 0.5
done
if [ "$ready" != 1 ]; then
  echo "host core did not answer /healthz" >&2
  tail -20 "$host_dir/core.log" >&2 || true
  exit 1
fi
echo "host core is up on 28418"

cd "$GITHUB_WORKSPACE"
apk=mobile/android/app/build/outputs/apk/debug/app-debug.apk
python3 tools/android_functional.py --apk "$apk" --host 10.0.2.2 --port 28418

# Android as a concurrent viewer on a stream rung beside a VP8/VP9 protocol
# viewer. This starts its own host (stream mode, auto codec) on the same Xvfb
# display and reaches it through `adb reverse`, so the WebView page runs on
# 127.0.0.1 and its WebCodecs decoders are available.
python3 tools/android_viewer_probe.py --self-test
python3 tools/android_viewer_probe.py --apk "$apk" --display :99 \
  --out android-viewer.png
