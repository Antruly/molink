import json, sys

for path in sys.argv[1:]:
    with open(path) as f:
        d = json.load(f)
    sessions = d.get("sessions") or []
    print(path, "sessions:", len(sessions))
    for s in sessions:
        v = s.get("viewer") or {}
        print(" ", s.get("id"), s.get("name"), "addr", s.get("addr"),
              "ack_seq", v.get("ack_seq"), "interval", v.get("ack_interval_ms"),
              "window", v.get("ack_window"), "inflight", v.get("inflight_frames"),
              "dropped", v.get("dropped"))
    p = d.get("pipeline") or {}
    print("  pipeline fps", p.get("encode_fps"), "kbps", p.get("kbps"),
          "sent", p.get("frames_sent"))
