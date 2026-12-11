#!/bin/bash
# Runs one remote_ack_probe against a freshly started synthetic host.
# $1 = paint fps (0 = acknowledge every frame), $2 = seconds, $3 = label.
set -u
cd /home/zwy/dev/molink-cc-window || exit 1
rm -rf .functmp500/logs && mkdir -p .functmp500/logs
MOLINK_CONFIG_DIR=$PWD/.functmp500/config \
MOLINK_DIAG_LOG_DIR=$PWD/.functmp500/logs \
MOLINK_DIAG_DEBUG=1 \
  ./backend/build-vp9/molink-core --port 28601 --http3-port 28602 \
  --quic-port 28603 --tcp-data-port 28604 --udp-port 28605 \
  --no-capture --no-input --capture-fps 30 --web-root frontend/dist \
  > .functmp500/core.log 2>&1 &
CORE=$!
sleep 4
TOKEN=$(curl -s -X POST -H "Authorization: Bearer ackprobe0c0ffee5a5a5a5a5a5a5a5a5" \
  http://127.0.0.1:28601/api/login | sed 's/.*"session_token":"\([^"]*\)".*/\1/')
/usr/bin/python3 tools/remote_ack_probe.py ws://127.0.0.1:28601/ws/session \
  --code ackprobe0c0ffee5a5a5a5a5a5a5a5a5 --api http://127.0.0.1:28601 \
  --api-token "$TOKEN" --paint-fps "$1" --seconds "$2" 2>&1 \
  | grep -E "seconds=|codecs=|inflight_frames|frame bytes|stats samples"
cp .functmp500/logs/molink-*.log ".functmp500/log-$3.txt"
kill $CORE 2>/dev/null
wait $CORE 2>/dev/null
