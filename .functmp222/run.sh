#!/bin/bash
# Runs one remote_ack_probe against a freshly started synthetic host (0.12.222).
set -u
cd /home/zwy/dev/molink-cc-window || exit 1
rm -rf .functmp222/logs && mkdir -p .functmp222/logs
MOLINK_CONFIG_DIR=$PWD/.functmp222/config \
MOLINK_DIAG_LOG_DIR=$PWD/.functmp222/logs \
MOLINK_DIAG_DEBUG=1 \
  ./backend/build-vp9/molink-core --port 28611 --http3-port 28612 \
  --quic-port 28613 --tcp-data-port 28614 --udp-port 28615 \
  --no-capture --no-input --capture-fps 30 --web-root frontend/dist \
  > .functmp222/core.log 2>&1 &
CORE=$!
sleep 4
TOKEN=$(curl -s -X POST -H "Authorization: Bearer ackpro...a5a5" \
  http://127.0.0.1:28611/api/login | sed 's/.*"session_token":"\([^"]*\)".*/\1/')
echo "token=${TOKEN:0:8}"
/usr/bin/python3 tools/remote_ack_probe.py ws://127.0.0.1:28611/ws/session \
  --code ackprobe0c0ffee5a5a5a5a5a5a5a5a5 --api http://127.0.0.1:28611 \
  --api-token "$TOKEN" --paint-fps "$1" --seconds "$2" 2>&1 \
  | grep -E "seconds=|codecs=|inflight_frames|ack_interval|ack_window|frame bytes|stats samples"
cp .functmp222/logs/molink-*.log ".functmp222/log-$3.txt" 2>/dev/null
kill $CORE 2>/dev/null
wait $CORE 2>/dev/null
