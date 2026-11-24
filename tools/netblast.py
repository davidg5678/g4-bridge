#!/usr/bin/python3 -I
"""Mac-side UDP sender/pinger for bench/netbench.c, using Apple's /usr/bin/python3.

macOS Local Network privacy blocks unapproved third-party binaries from reaching
192.168.2.x ("No route to host"); Apple's platform binaries are allowed, so this
stands in for `netbench blast` / `netbench ping` until the host app is approved.

  netblast.py blast HOST PORT MBPS SECS SIZE
  netblast.py ping  HOST PORT COUNT SIZE
"""
import socket, struct, sys, time

END_SEQ = 0xFFFFFFFF


def blast(host, port, mbps, secs, size):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 20)
    payload = bytearray((i * 31) & 0xFF for i in range(size))
    interval = size * 8.0 / (mbps * 1e6)          # seconds per packet
    n = int(secs / interval)
    clock = time.perf_counter
    t0 = clock(); nxt = t0; full = 0
    for i in range(n):
        while clock() < nxt:
            pass
        struct.pack_into("!II", payload, 0, i, n)
        while True:
            try:
                s.sendto(payload, (host, port)); break
            except (BlockingIOError, OSError) as e:
                if getattr(e, "errno", None) not in (55, 35):   # ENOBUFS, EAGAIN
                    raise
                full += 1
        nxt += interval
    dur = clock() - t0
    time.sleep(0.1)
    for _ in range(5):
        s.sendto(struct.pack("!II", END_SEQ, n), (host, port)); time.sleep(0.02)
    print("blast: %d x %d B at target %.1f Mbit/s -> actual %.1f Mbit/s (%.2f MB/s) over %.2fs%s" %
          (n, size, mbps, n * size * 8 / dur / 1e6, n * size / dur / 1e6, dur,
           " (send buffer full at times)" if full else ""))


def ping(host, port, count, size):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(0.5)
    buf = bytearray(size)
    rtts, lost = [], 0
    for i in range(count):
        struct.pack_into("!II", buf, 0, i, count)
        t0 = time.perf_counter()
        s.sendto(buf, (host, port))
        while True:
            try:
                data = s.recv(65536)
            except socket.timeout:
                lost += 1; break
            if struct.unpack_from("!I", data)[0] == i:
                rtts.append((time.perf_counter() - t0) * 1e6); break
        time.sleep(0.002)
    rtts.sort()
    if rtts:
        k = len(rtts)
        print("ping %4d B: %d ok, %d lost; RTT min %.0f  p50 %.0f  p90 %.0f  p99 %.0f  max %.0f us" %
              (size, k, lost, rtts[0], rtts[k // 2], rtts[int(k * .9)], rtts[int(k * .99)], rtts[-1]))
    else:
        print("ping %d B: all %d lost" % (size, lost))


if __name__ == "__main__":
    a = sys.argv
    if len(a) >= 7 and a[1] == "blast":
        blast(a[2], int(a[3]), float(a[4]), float(a[5]), int(a[6]))
    elif len(a) >= 6 and a[1] == "ping":
        ping(a[2], int(a[3]), int(a[4]), int(a[5]))
    else:
        sys.exit(__doc__)
