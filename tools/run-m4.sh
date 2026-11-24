#!/bin/sh
# Input forwarding test: client full-screen on the iMac, host echoing input (demo "input"),
# and synthetic mouse/keyboard input posted on the iMac.
#   [HOST_ARGS=...] tools/run-m4.sh [seconds] [demo]
set -e
cd "$(dirname "$0")/.."
SECS=${1:-12}; DEMO=${2:-input}
case "$SECS" in ''|*[!0-9]*|0) echo "seconds must be a positive integer" >&2; exit 1;; esac
mkdir -p build/logs; rm -f build/logs/host.log build/logs/client.log build/logs/synth.log
ssh imac "cd bridge && ./client --seconds $((SECS + 4)) --snapshot $((SECS - 2)) /tmp/g4snap.ppm" > build/logs/client.log 2>&1 &
CLIENT=$!
sleep 3
open -n --stdout "$PWD/build/logs/host.log" --stderr "$PWD/build/logs/host.log" \
  build/host/G4Bridge.app --args --demo "$DEMO" --seconds "$SECS" $HOST_ARGS
sleep 2
ssh imac "cd bridge && ./inputsynth $((SECS - 4))" > build/logs/synth.log 2>&1 || true
wait $CLIENT || true
sleep 1
echo "== host =="; cat build/logs/host.log
echo "== synth =="; cat build/logs/synth.log
echo "== iMac client =="; cat build/logs/client.log
scp -q imac:/tmp/g4snap.ppm build/logs/ 2>/dev/null && magick build/logs/g4snap.ppm build/logs/g4snap-$DEMO.png && echo "snapshot: build/logs/g4snap-$DEMO.png"
