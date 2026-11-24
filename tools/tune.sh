#!/bin/sh
# Live text tuning: streams the test window (with its text specimen) to the iMac using
# tools/g4bridge.conf, which G4Bridge re-reads whenever it changes.
#   tools/tune.sh [native|gray|subpixel] [seconds] [ui-scale]
#   native   = macOS renders at the iMac's 1440x900 (crispest in tests)
#   gray     = 2x HiDPI render, resampled (smoother, softer)
#   subpixel = 2x HiDPI render, RGB-stripe subpixel resampling
set -e
cd "$(dirname "$0")/.."
MODE=${1:-native}; SECS=${2:-300}; SCALE=${3:-1.0}
HOST_ARGS="--test-window --aa $MODE --ui-scale $SCALE --config $PWD/tools/g4bridge.conf" tools/run-screen.sh "$SECS"
