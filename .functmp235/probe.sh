#!/bin/bash
# Runs one remote_ack_probe against a freshly started synthetic host (0.12.235).
set -u
ROOT=/home/zwy/dev/molink-cc-window
OUT=$ROOT/.functmp235
cd "$ROOT" || exit 1
rm -rf "$OUT/logs" && mkdir -p "$OUT/logs"
MOLINK_CONFIG_DIR="$OUT/config" \
MOLINK_DIAG_LOG_DIR="$OUT/logs" \
MOLINK_DIAG_DEBUG=1 MOLINK_STREAM_LOG=1 \
  /home/zwy/dev/molink-pushdiag/backend/build-vp9/molink-core --port 28701 --http3-port 28702 \
  --quic-port 28703 --tcp-data-port 28704 --udp-port 28705 \
  --no-capture --no-input --capture-fps 30 --web-root frontend/dist \
  > "$OUT/core.log" 2>&1 &
CORE=$!
sleep 4
/usr/bin/python3 tools/remote_ack_probe.py ws://127.0.0.1:28701/ws/session \
  --code ackprobe0c0ffee5a5a5a5a5a5a5a5a5 --api http://127.0.0.1:28701 \
  --paint-fps "${1:-4}" --seconds "${2:-20}" 2>&1 \
  | grep -E "seconds=|codecs=|inflight|ack_interval|ack_window|frame bytes|stats samples|painted="
cp "$OUT"/logs/molink-*.log "$OUT/log-$3.txt" 2>/dev/null
kill $CORE 2>/dev/null
wait $CORE 2>/dev/null
