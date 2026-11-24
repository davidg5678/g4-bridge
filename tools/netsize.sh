#!/bin/sh
# iMac receive cost vs datagram size at a fixed ~88 Mbit/s (sizes > 1472 are IP-fragmented).
set -e
cd "$(dirname "$0")/.."
IMAC_IP=192.168.2.3; PORT=47000; H="/usr/bin/python3 -I tools/netblast.py"
ssh imac "cd bridge && RT=1 ./netbench sink $PORT 45" > build/logs/netsize.log 2>&1 &
SINK=$!
sleep 4
for size in 1472 2944 4416 8832 16384 32768; do
  $H blast $IMAC_IP $PORT 88 4 $size > /dev/null
  sleep 1
done
wait $SINK || true
cat build/logs/netsize.log
