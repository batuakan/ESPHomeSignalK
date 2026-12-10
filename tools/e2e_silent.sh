#!/usr/bin/env bash
# End-to-end test of a server that doesn't answer: builds tests/e2e/silent_host.yaml for the host, a device
# without a token, and points it at a port that accepts connections but never replies. The access request
# must not block the main loop: the device's heartbeat goes on and ESPHome reports no long operation of
# signalk. (On the ESP32 the blocked main loop tripped the task watchdog, so a device without a token
# restarted over and over while its server was away.) Then a throwaway signalk-server takes the port, and
# the device's access request must reach it.
# Needs: signalk-server on PATH, esphome (ESPHOME=/path/to/esphome), ixwebsocket for the host build, curl,
# jq, python3.
set -euo pipefail
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ESPHOME="${ESPHOME:-esphome}"
PORT=3320
BASE="http://127.0.0.1:$PORT"
WORK="$(mktemp -d)"
PIDS=()
cleanup() {
  for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  rm -rf "$WORK"
}
trap cleanup EXIT

echo "== building device"
"$ESPHOME" compile "$ROOT_DIR/tests/e2e/silent_host.yaml" >"$WORK/build.log" 2>&1 || { tail -40 "$WORK/build.log"; exit 1; }
BIN="$ROOT_DIR/tests/e2e/.esphome/build/sk-silent-e2e/.pioenvs/sk-silent-e2e/program"

echo "== a server that accepts and never answers, on $PORT"
python3 -I -c '
import socket, sys, time
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", int(sys.argv[1]))); s.listen(16)
held = []
while True:
    c, _ = s.accept(); held.append(c)  # keep it open, say nothing
' "$PORT" &
SILENT_PID=$!
PIDS+=("$SILENT_PID")
sleep 0.5

echo "== device without a token"
ESPHOME_PREFDIR="$WORK/prefs" "$BIN" >"$WORK/device.log" 2>&1 &
PIDS+=($!)
sleep 10

fail=0
check() {  # check DESCRIPTION COMMAND...
  local what="$1"
  shift
  if "$@"; then echo "ok   $what"; else echo "FAIL $what"; fail=1; fi
}
requests=$(grep -c "Trying to request access" "$WORK/device.log" || true)
check "the access request went to the silent server" test "$requests" -ge 1
# The heartbeat is logged every 500 ms; after the request it must go on.
after=$(sed -n '/Trying to request access/,$p' "$WORK/device.log" | grep -c "heartbeat" || true)
check "the main loop kept running while the request waited ($after heartbeats after it)" test "$after" -ge 12
check "no long operation of signalk" bash -c "! grep -q 'signalk took a long time' '$WORK/device.log'"

echo "== a signalk-server takes the port"
kill "$SILENT_PID" 2>/dev/null || true
wait "$SILENT_PID" 2>/dev/null || true
mkdir -p "$WORK/sk"
cat >"$WORK/sk/settings.json" <<JSON
{"interfaces": {"nmea-tcp": false, "tcp": false, "mdns": false}, "mdns": false, "pipedProviders": [],
 "security": {"strategy": "./tokensecurity"}}
JSON
echo '{}' >"$WORK/sk/package.json"
SIGNALK_NODE_CONFIG_DIR="$WORK/sk" PORT=$PORT ADMINUSER=admin:e2e-secret signalk-server >"$WORK/server.log" 2>&1 &
PIDS+=($!)
for _ in $(seq 60); do curl -sf "$BASE/signalk" >/dev/null && break; sleep 1; done
ADMIN=$(curl -sf -X POST -H 'Content-Type: application/json' -d '{"username":"admin","password":"e2e-secret"}' \
  "$BASE/signalk/v1/auth/login" | jq -r .token)
pending=0
for _ in $(seq 30); do
  pending=$(curl -sf -H "Authorization: Bearer $ADMIN" "$BASE/skServer/security/access/requests" | jq 'length' || echo 0)
  [[ "$pending" -ge 1 ]] && break
  sleep 1
done
check "the device's access request reached the server once it answered" test "$pending" -ge 1
check "the device logged it as pending" bash -c "grep -q 'Access request is pending approval' '$WORK/device.log'"
check "still no long operation of signalk" bash -c "! grep -q 'signalk took a long time' '$WORK/device.log'"

if [[ $fail -ne 0 ]]; then
  echo "--- device log (tail)"
  tail -40 "$WORK/device.log"
  exit 1
fi
echo "all silent-server end-to-end checks passed"
