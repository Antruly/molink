#!/bin/bash
# Starts a synthetic host, a 4 fps probe, samples /api/stats mid-run.
set -u
ROOT=/home/zwy/dev/molink-cc-window
OUT=$ROOT/.functmp230
cd "$ROOT" || exit 1
rm -rf "$OUT/logs2" && mkdir -p "$OUT/logs2"
MOLINK_CONFIG_DIR="$OUT/config" \
MOLINK_DIAG_LOG_DIR="$OUT/logs2" \
MOLINK_DIAG_DEBUG=1 \
  /home/zwy/dev/molink-runtime/build/molink-core --port 28701 --http3-port 28702 \
  --quic-port 28703 --tcp-data-port 28704 --udp-port 28705 \
  --no-capture --no-input --capture-fps 30 --web-root frontend/dist \
  > "$OUT/core2.log" 2>&1 &
CORE=$!
sleep 4
TOKEN=$(curl -s -X POST -H "Authorization: Bearer ackprobe0c0ffee5a5a5a5a5a5a5a5a5" \
  http://127.0.0.1:28701/api/login | sed 's/.*"session_token":"\([^"]*\)".*/\1/')
echo "token=${TOKEN:0:8}"
/usr/bin/python3 tools/remote_ack_probe.py ws://127.0.0.1:28701/ws/session \
  --code ackprobe0c0ffee5a5a5a5a5a5a5a5a5 --paint-fps 4 --seconds 20 \
  > "$OUT/probe2.txt" 2>&1 &
PROBE=$!
sleep 8
echo "=== stats @8s"
curl -s -H "Authorization: Bearer $TOKEN" http://127.0.0.1:28701/api/stats \
  | /usr/bin/python3 -c 'import json,sys; d=json.load(sys.stdin); print(json.dumps([{k:s.get(k) for k in ("id","frames_sent","stream_frames","viewer")} for s in d.get("sessions",[])], indent=1)); print("pipeline", json.dumps({k:d.get("pipeline",{}).get(k) for k in ("frames_captured","frames_sent","queue_depth")}))'
sleep 7
echo "=== stats @15s"
curl -s -H "Authorization: Bearer $TOKEN" http://127.0.0.1:28701/api/stats \
  | /usr/bin/python3 -c 'import json,sys; d=json.load(sys.stdin); print(json.dumps([{k:s.get(k) for k in ("id","frames_sent","stream_frames","viewer")} for s in d.get("sessions",[])], indent=1)); print("pipeline", json.dumps({k:d.get("pipeline",{}).get(k) for k in ("frames_captured","frames_sent","queue_depth")}))'
wait $PROBE
tail -6 "$OUT/probe2.txt"
cp "$OUT"/logs2/molink-*.log "$OUT/log-4fps-b.txt" 2>/dev/null
kill $CORE 2>/dev/null
wait $CORE 2>/dev/null
