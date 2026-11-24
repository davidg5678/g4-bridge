#!/bin/sh
# Runs the UDP link benchmark: iMac sinks/echoes, this Mac sends.
set -e
cd "$(dirname "$0")/.."
IMAC_IP=192.168.2.3; PORT=47000
RTENV=${RT:+RT=$RT}   # RT=1 tools/netbench.sh -> real-time receiver thread
H="/usr/bin/python3 -I tools/netblast.py"  # see netblast.py: Local Network privacy
echo "== throughput: 1472-byte datagrams, Mac -> iMac =="
ssh imac "cd bridge && $RTENV ./netbench sink $PORT 40" > build/sink.log 2>&1 &
SINK=$!
sleep 3
for rate in 20 50 80 90 95 100; do
  $H blast $IMAC_IP $PORT $rate 4 1472
  sleep 1
done
wait $SINK || true
cat build/sink.log
echo "== round-trip latency (iMac echoes) =="
ssh imac "cd bridge && $RTENV ./netbench echo $PORT 25" > build/echo.log 2>&1 &
ECHO=$!
sleep 3
for size in 32 512 1472; do $H ping $IMAC_IP $PORT 500 $size; done
wait $ECHO || true
