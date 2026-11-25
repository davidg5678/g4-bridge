#!/bin/sh
# Real capture run: G4Bridge creates the virtual display and streams it to the iMac.
#   [HOST_ARGS=...] [CLIENT_ARGS=...] tools/run-screen.sh [seconds]
# Without seconds (or 0) it runs until you quit: Control-Option-Command-Q on the iMac, or
# Ctrl-C here. Either side exits by itself a few seconds after the other stops. Timed runs
# also take a client snapshot 2 s before the end (it causes a one-refresh hitch).
set -e
cd "$(dirname "$0")/.."
SECS=${1:-0}
case "$SECS" in ''|*[!0-9]*) echo "seconds must be a whole number (0 = until you quit)" >&2; exit 1;; esac
mkdir -p build/logs; rm -f build/logs/host.log build/logs/client.log
caffeinate -i -d & CAF=$!                 # keep the Mac awake for this run only (sleep killed earlier runs)
HOSTPAT="G4Bridge.app/Contents/MacOS/G4Bridge"
CLIENT=""
cleanup() { kill $CAF 2>/dev/null || true; pkill -f "$HOSTPAT" 2>/dev/null || true; [ -n "$CLIENT" ] && kill $CLIENT 2>/dev/null || true; }
trap cleanup EXIT INT TERM
if [ "$SECS" -gt 0 ]; then
  CSECS="--seconds $((SECS + 6)) --snapshot $((SECS - 2)) /tmp/g4snap.ppm"
else
  CSECS=""
fi
ssh imac "cd bridge && ./client $CSECS $CLIENT_ARGS" > build/logs/client.log 2>&1 &
CLIENT=$!
sleep 3
open -n --stdout "$PWD/build/logs/host.log" --stderr "$PWD/build/logs/host.log" \
  build/host/G4Bridge.app --args --source screen --seconds "$SECS" $HOST_ARGS
[ "$SECS" -gt 0 ] || echo "running until you quit (Control-Option-Command-Q on the iMac, or Ctrl-C here); logs in build/logs/"
wait $CLIENT || true
sleep 1
echo "== host =="; cat build/logs/host.log
echo "== iMac client =="; cat build/logs/client.log
if [ "$SECS" -gt 0 ]; then
  scp -q "imac:/tmp/g4snap.ppm*" build/logs/ 2>/dev/null && magick build/logs/g4snap.ppm build/logs/g4snap-screen.png && echo "snapshot: build/logs/g4snap-screen.png"
fi
true
