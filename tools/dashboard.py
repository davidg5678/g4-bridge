#!/usr/bin/env python3
"""Live dashboard for the iMac G4 bridge: serves tools/dashboard.html and the two live logs.

    python3 tools/dashboard.py [port]      then open http://127.0.0.1:8765

The bridge already writes its per-second stats to build/logs/client.log (the iMac, via ssh)
and build/logs/host.log (this Mac). The page asks for new bytes since its last offset and
parses them itself. Listens on 127.0.0.1 only; nothing leaves this Mac.
"""
import http.server, os, sys, urllib.parse

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOGS = {"client": os.path.join(ROOT, "build/logs/client.log"), "host": os.path.join(ROOT, "build/logs/host.log")}
PAGE = os.path.join(ROOT, "tools/dashboard.html")


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def send(self, code, body, ctype):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        if u.path in ("/", "/index.html"):
            with open(PAGE, "rb") as f:
                return self.send(200, f.read(), "text/html; charset=utf-8")
        if u.path.startswith("/log/") and u.path[5:] in LOGS:
            q = urllib.parse.parse_qs(u.query)
            off = int(q.get("offset", ["0"])[0])
            path = LOGS[u.path[5:]]
            try:
                size = os.path.getsize(path)
            except OSError:
                return self.send(200, b"0\n", "text/plain")          # no log yet
            if off > size:
                off = 0                                              # a new run truncated it
            with open(path, "rb") as f:
                f.seek(off)
                data = f.read(2_000_000)
            return self.send(200, str(off + len(data)).encode() + b"\n" + data, "text/plain; charset=utf-8")
        self.send(404, b"not found", "text/plain")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
    try:
        srv = http.server.ThreadingHTTPServer(("127.0.0.1", port), Handler)
    except OSError as e:
        if e.errno == 48:   # EADDRINUSE: most likely a dashboard is already serving
            print(f"Port {port} is busy: a dashboard is probably already running at http://127.0.0.1:{port}")
            print(f"(or pick another port: python3 tools/dashboard.py {port + 1})")
            sys.exit(1)
        raise
    print(f"G4 bridge dashboard: http://127.0.0.1:{port}  (Ctrl-C to stop)")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
