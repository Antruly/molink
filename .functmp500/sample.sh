#!/bin/bash
# Samples /api/stats once per 1.5 s: pipeline kbps/fps and the viewer block.
# $1 = number of samples.
TOKEN=0e3195ce2b7bd96fd56417496d9eb4ed
N=${1:-12}
for i in $(seq 1 "$N"); do
  curl -s -H "Authorization: Bearer $TOKEN" http://127.0.0.1:28601/api/stats | /usr/bin/python3 -c 'import json,sys
d=json.load(sys.stdin)
p=d.get("pipeline",{})
s={}
for sess in d.get("sessions",[]):
    v=sess.get("viewer") or {}
    if v:
        s=v
        break
print(round(p.get("kbps",0),1), "enc_fps=", p.get("encode_fps"), "inflight=", s.get("inflight_frames"), "paint=", s.get("paint_fps"), "ack=", s.get("ack_seq"))' 2>/dev/null
  sleep 1.5
done
