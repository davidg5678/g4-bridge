#!/bin/sh
# Real capture run: G4Bridge creates the virtual display and streams it to the iMac.
#   [HOST_ARGS="--test-window --inject"] [SYNTH=seconds] tools/run-screen.sh [seconds]
set -e
cd "$(dirname "$0")/.."
SECS=${1:-15}
case "$SECS" in ''|*[!0-9]*|0) echo "seconds must be a positive integer" >&2; exit 1;; esac
mkdir -p build/logs; rm -f build/logs/host.log build/logs/client.log
caffeinate -i -d -t $((SECS + 20)) &   # keep the Mac awake for this run only (sleep killed earlier runs)
ssh imac "cd bridge && ./client --seconds $((SECS + 6)) --snapshot $((SECS - 2)) /tmp/g4snap.ppm $CLIENT_ARGS" > build/logs/client.log 2>&1 &
CLIENT=$!
sleep 3
open -n --stdout "$PWD/build/logs/host.log" --stderr "$PWD/build/logs/host.log" \
  build/host/G4Bridge.app --args --source screen --seconds "$SECS" $HOST_ARGS
if [ -n "$SYNTH" ]; then   # SYNTH=N: synthetic mouse/keyboard on the iMac for N seconds
  sleep 4; ssh imac "cd bridge && ./inputsynth $SYNTH" > build/logs/synth.log 2>&1 || true
fi
wait $CLIENT || true
sleep 1
echo "== host =="; cat build/logs/host.log
echo "== iMac client =="; cat build/logs/client.log
scp -q "imac:/tmp/g4snap.ppm*" build/logs/ 2>/dev/null && magick build/logs/g4snap.ppm build/logs/g4snap-screen.png && echo "snapshot: build/logs/g4snap-screen.png"
