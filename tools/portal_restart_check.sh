#!/usr/bin/env bash
# 连续重启 moLink 后，采集必须仍然是 wayland-portal。
#
# 症状（0.12.278 之前）：core 被 kill / 崩溃后没有机会 Close 它建的门户会话，
# xdg-desktop-portal（GNOME 后端）会一直拒绝下一次 CreateSession：
#   molink portal: session start failed: CreateSession failed: the portal rejected the request
# core 随即回落 XWayland，/healthz 的 services.capture 变成 x11-shm；在原生
# Wayland 桌面上 XWayland 看不到东西，观众拿到的是空白画面。一次正常重启看不
# 出来（systemctl restart 走 SIGTERM，main 的 shutdown 会 Close 会话），所以
# 这里连续重启三次，每次都从 /healthz 读回采后端的名字并断言。
#
# 0.12.278 起 CreateSession 第一次被拒会等 300 ms 用新 token 重试一次；仍然
# 被拒时错误文本里会提示手动重启门户后端。这个脚本就是那条修复的回归闸门。
#
# Usage: tools/portal_restart_check.sh [options]
#   --unit <name>    要重启的 systemd --user 单元（默认 molink-dev.service）
#   --runs <n>       重启次数（默认 3）
#   --wait <seconds> 每次重启后等多久再读 /healthz（默认 8）
#   --url <base>     core 的 HTTP 基地址（默认从单元的 --port 推导，
#                    推导不到时用 http://127.0.0.1:28418）
#   --expect <name>  期望的采集后端（默认 wayland-portal）
#
# 成功时每次运行在 stdout 打一行 `capture=wayland-portal`，退出码 0。
# 失败时在 stdout 打 `capture=<实际值>`，再打该次 invocation 的所有
# `portal:` 日志行，退出码 1（第一次失败就停，日志还是热的）。
set -uo pipefail

unit=molink-dev.service
runs=3
wait_seconds=8
url=
expect=wayland-portal

die() { echo "portal_restart_check: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
  case "$1" in
    --unit) unit=${2:?--unit needs a value}; shift 2 ;;
    --runs) runs=${2:?--runs needs a value}; shift 2 ;;
    --wait) wait_seconds=${2:?--wait needs a value}; shift 2 ;;
    --url) url=${2:?--url needs a value}; shift 2 ;;
    --expect) expect=${2:?--expect needs a value}; shift 2 ;;
    -h|--help) sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) die "unknown argument: $1 (try --help)" ;;
  esac
done

case "$runs" in ''|*[!0-9]*) die "--runs must be a positive integer" ;; esac
case "$wait_seconds" in ''|*[!0-9]*) die "--wait must be a non-negative integer" ;; esac
[ "$runs" -gt 0 ] || die "--runs must be at least 1"

command -v systemctl >/dev/null || die "systemctl not found"
command -v curl >/dev/null || die "curl not found"
command -v python3 >/dev/null || die "python3 not found"

[ "$(systemctl --user show -p LoadState --value "$unit" 2>/dev/null)" = loaded ] ||
  die "$unit is not a loaded systemd --user unit"

# The HTTP port lives in the unit rather than in a config file; follow the
# unit's own argv so a renamed or re-ported dev service still gets probed
# where it actually listens. Fall back to the core's built-in default.
if [ -z "$url" ]; then
  port=$(systemctl --user show -p ExecStart --value "$unit" 2>/dev/null |
           grep -oE -- '--port[= ][0-9]+' | head -1 | grep -oE '[0-9]+$' || true)
  url="http://127.0.0.1:${port:-28418}"
fi
url=${url%/}

# One request per run: the backend name, plus the version so an acceptance
# paste says which build answered.
read_health() {
  local body capture version parsed
  if ! body=$(curl --noproxy '*' -fsS --max-time 5 "$url/healthz" 2>/dev/null); then
    capture="<no-response>"
    version="?"
  else
    parsed=$(printf '%s' "$body" | python3 -c '
import json, sys
try:
    doc = json.load(sys.stdin)
except Exception:
    print("<\tinvalid-json\t>")
    raise SystemExit
services = doc.get("services")
if not isinstance(services, dict):
    services = {}
print("%s\t%s" % (services.get("capture", "<missing>"),
                  doc.get("version", "?")))
' 2>/dev/null) || parsed="<parse-failed>	?"
    capture=${parsed%%$'\t'*}
    version=${parsed#*$'\t'}
  fi
  printf '%s\t%s\n' "$capture" "$version"
}

dump_journal() {
  local invocation=$1
  echo "journal ($unit, invocation ${invocation:-unknown}):"
  if ! command -v journalctl >/dev/null; then
    echo "  (journalctl not found)"
    return
  fi
  local lines
  if [ -n "$invocation" ]; then
    lines=$(journalctl --user -u "$unit" \
              _SYSTEMD_INVOCATION_ID="$invocation" --no-pager -o cat 2>/dev/null |
              grep -F 'portal:' || true)
  else
    lines=$(journalctl --user -u "$unit" --since "-2min" --no-pager -o cat 2>/dev/null |
              grep -F 'portal:' || true)
  fi
  if [ -z "$lines" ]; then
    echo "  (no portal: lines)"
  else
    printf '%s\n' "$lines" | sed 's/^/  /'
  fi
}

for ((run = 1; run <= runs; ++run)); do
  # Measure from this restart's invocation so the failure dump can only show
  # the startup that produced the bad backend, not the previous run's.
  if ! systemctl --user restart "$unit"; then
    echo "capture=<restart-failed>"
    echo "portal_restart_check: run $run/$runs: systemctl --user restart $unit failed" >&2
    exit 1
  fi
  invocation=$(systemctl --user show -p InvocationID --value "$unit" 2>/dev/null)
  sleep "$wait_seconds"

  IFS=$'\t' read -r capture version < <(read_health)
  echo "[run $run/$runs] url=$url version=${version:-?} invocation=${invocation:-?}" >&2

  if [ "$capture" = "$expect" ]; then
    echo "capture=$capture"
    continue
  fi

  echo "capture=$capture"
  echo "portal_restart_check: run $run/$runs expected capture=$expect, got capture=$capture" >&2
  dump_journal "$invocation"
  exit 1
done
