#!/bin/sh
# Real capture run: G4Bridge creates the virtual display and streams it to the iMac.
#   [HOST_ARGS=...] [CLIENT_ARGS=...] tools/run-screen.sh [seconds]
# Without seconds (or 0) it runs until you quit: Control-Option-Command-Q on the iMac, or
# Ctrl-C here. When the Mac sleeps (lid closed on battery) the iMac dims and waits, and the
# picture comes back on wake. Timed runs
# also take a client snapshot 2 s before the end (it causes a one-refresh hitch).
set -e
cd "$(dirname "$0")/.."
SECS=${1:-0}
case "$SECS" in ''|*[!0-9]*) echo "seconds must be a whole number (0 = until you quit)" >&2; exit 1;; esac
mkdir -p build/logs; rm -f build/logs/host.log build/logs/client.log
caffeinate -i -d & CAF=$!                 # keep the Mac awake for this run only (sleep killed earlier runs)
HOSTPAT="G4Bridge.app/Contents/MacOS/G4Bridge"
TAIL=""
# The iMac client runs detached (nohup), so a dropped ssh connection (a long Mac sleep) doesn't
# kill it; it waits with a dimmed picture until the host is back, and quits when the host says
# goodbye (PKT_BYE). Its log is mirrored into build/logs/client.log, reconnecting as needed.
stop_client() { ssh -o ConnectTimeout=3 imac "ps -axo pid,command | grep '[.]/client' | awk '{print \$1}' | xargs kill 2>/dev/null" 2>/dev/null || true; }
cleanup() {
  kill $CAF 2>/dev/null || true
  pkill -f "$HOSTPAT" 2>/dev/null || true          # SIGTERM: the host says goodbye to the iMac
  sleep 1; stop_client                              # in case the goodbye was lost
  [ -n "$TAIL" ] && { pkill -P $TAIL 2>/dev/null; kill $TAIL 2>/dev/null; } || true
}
trap cleanup EXIT INT TERM
if [ "$SECS" -gt 0 ]; then
  CSECS="--seconds $((SECS + 6)) --snapshot $((SECS - 2)) /tmp/g4snap.ppm"
else
  CSECS=""
fi
stop_client                                         # a client left over from an earlier run
ssh imac "cd bridge && (nohup ./client $CSECS $CLIENT_ARGS > client.log 2>&1 < /dev/null &)"
( ssh imac "tail -n +1 -F bridge/client.log" 2>/dev/null
  while sleep 2; do ssh -o ConnectTimeout=3 imac "tail -n 0 -F bridge/client.log" 2>/dev/null; done ) > build/logs/client.log &
TAIL=$!
sleep 3
open -n -W --stdout "$PWD/build/logs/host.log" --stderr "$PWD/build/logs/host.log" \
  build/host/G4Bridge.app --args --source screen --seconds "$SECS" $HOST_ARGS &
HOSTOPEN=$!
[ "$SECS" -gt 0 ] || echo "running until you quit (Control-Option-Command-Q on the iMac, or Ctrl-C here); logs in build/logs/"
wait $HOSTOPEN || true                              # the host exits when told to, or when the iMac quits
sleep 1
echo "== host =="; cat build/logs/host.log
echo "== iMac client =="; cat build/logs/client.log
if [ "$SECS" -gt 0 ]; then
  scp -q "imac:/tmp/g4snap.ppm*" build/logs/ 2>/dev/null && magick build/logs/g4snap.ppm build/logs/g4snap-screen.png && echo "snapshot: build/logs/g4snap-screen.png"
fi
true
