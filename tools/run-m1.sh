#!/bin/sh
# End-to-end run: client full-screen on the iMac, demo host on this Mac.
#   [HOST_ARGS="--no-scale --no-copy --no-flow"] [CLIENT_ARGS=...] tools/run-m1.sh [ui|static|video] [seconds]
set -e
cd "$(dirname "$0")/.."
DEMO=${1:-ui}; SECS=${2:-20}
case "$SECS" in ''|*[!0-9]*|0) echo "seconds must be a positive integer" >&2; exit 1;; esac
mkdir -p build/logs
rm -f build/logs/host.log build/logs/client.log   # open --stdout appends
ssh imac "cd bridge && ./client --seconds $((SECS + 4)) --snapshot $((SECS / 2 + 3)) /tmp/g4snap.ppm $CLIENT_ARGS" > build/logs/client.log 2>&1 &
CLIENT=$!
sleep 3
# Launch via LaunchServices so G4Bridge is its own app for privacy prompts.
open -n -W --stdout "$PWD/build/logs/host.log" --stderr "$PWD/build/logs/host.log" \
  build/host/G4Bridge.app --args --demo "$DEMO" --seconds "$SECS" $HOST_ARGS || true
wait $CLIENT || true
echo "== host =="; cat build/logs/host.log
echo "== iMac client =="; cat build/logs/client.log
scp -q imac:/tmp/g4snap.ppm build/logs/ 2>/dev/null && magick build/logs/g4snap.ppm build/logs/g4snap-$DEMO.png && echo "snapshot: build/logs/g4snap-$DEMO.png"
