# Session handoff: iMac G4 display bridge (2026-11-24)

Read this first, then `PLAN.md` (full milestone history and measurements) and `bench/RESULTS.md` (Phase 2 hardware numbers).

## Goal
Turn an Early 2003 17" iMac G4 (1 GHz G4, GeForce4 MX, 1440×900 LCD, 1 GB RAM) into a low-latency secondary display for this Apple Silicon MacBook, over a direct Ethernet cable. The original brief is `project_goals_architecture_summary.md`.

## Machines and access
- **iMac:** Mac OS X **10.5.9** (build 9L31b, genuinely 10.5.9), `ssh imac`, which is 192.168.2.3.
  - OpenSSH 5.2: RSA key only. The `~/.ssh/config` entry has ControlMaster and `+ssh-rsa`.
  - It also dual-boots 10.2.8; don't touch that.
  - No `pkill`/`pgrep` on Leopard; use `ps -axo pid,command | grep '[.]/client'`.
  - Window listing (`CGWindowListCopyWindowInfo`) doesn't work from SSH.
- **Network:** LAN-only, no internet for the iMac (user requirement). Mac `en8` 192.168.2.1 ↔ iMac 192.168.2.3; no router, no DNS, Internet Sharing off.
- **iMac background load:** iTunes is often playing, and iStat is running.

## Toolchain (works)
- `toolchain/prefix/bin/powerpc-apple-darwin9-gcc`: GCC 14.3 + darwin-xtools ld64-253.9, sysroot `toolchain/sysroot/MacOSX10.5.sdk` (from the Xcode 3.1.4 dmg in the repo folder).
- Patches for Apple Silicon's 16 KB pages are in `toolchain/patches/`; rebuild with `toolchain/build-*.sh`. See `toolchain/README.md`.
- Flags: `-mcpu=7450 -maltivec -mmacosx-version-min=10.5 -static-libgcc`.
- Leopard has no `posix_memalign` (use `valloc`), and it silently refuses large `SO_RCVBUF` values (step down until one sticks).

## Repo and git
- Local git only, no remote. Commit with the Co-Authored-By trailer.
- `main` = through Milestone 4. Current branch: **`text-quality`** (it contains `milestone-5-capture`). Neither is merged into main yet; the user approves merges.
- `.gitignore` excludes the toolchain build, the SDK and the dmg (Apple's, not redistributable), and `build/`.
- Layout:
  - `proto/bridge_proto.h`: wire protocol, v6 (PKT_VIDEO).
  - `client/client.c`: iMac, ppc.
  - `host/`: Mac app. `host.c`, `capture.m` (virtual display + ScreenCaptureKit), `aa.c` (text pipeline), `bundle/Info.plist`.
  - `bench/`: benchmarks, `inputsynth`, `winlist`.
  - `tools/`: run scripts.

## Build and run
- `make` builds `build/ppc/*` and `build/host/G4Bridge.app` (signed with the self-signed "G4Bridge Local Signing" cert in the login keychain, so macOS approvals survive rebuilds). `make deploy` rsyncs to `imac:bridge/`.
- `tools/run-screen.sh [SECS]`: real capture; without SECS it runs until you quit (either side exits a few seconds after the other stops).
  - Env vars: `HOST_ARGS`, `CLIENT_ARGS`, `SYNTH` (don't use `SYNTH`).
  - It keeps the Mac awake with `caffeinate` during the run.
  - Logs go to `build/logs/{host,client}.log`.
  - The client snapshot `build/logs/g4snap-screen.png` is fine for static content only; it misleads for intermittent artifacts.
- `tools/tune.sh native|gray|subpixel SECS`: live text tuning via `tools/g4bridge.conf`, which the host re-reads on change.
- `tools/run-m1.sh DEMO SECS`: demo frames (`ui`/`static`/`video`/`input`), no capture.
- **After launching, always check `build/logs/host.log`.** Failures seen so far:
  - "screen capture not available": the Screen Recording permission was off.
  - "could not create virtual display": transient after rapid restarts; the host now retries.
  - Mac sleep kills runs.
- Stop everything: `pkill -f G4Bridge.app/Contents/MacOS/G4Bridge`, then kill `./client` on the iMac via ssh.

## How it works now
- **Host:**
  - Creates a 1440×900 virtual display (private `CGVirtualDisplay` API; `--aa gray|subpixel` = 2× HiDPI).
  - Captures *only that display* with ScreenCaptureKit and sends one frame per captured frame.
  - Converts to RGB565 big-endian with neutral-grey rounding.
  - Diffs 64×64 tiles against a model of the client.
  - Scroll detection (row hashes) sends copy ops; motion tiles are downscaled only when over the byte budget; LZ4.
  - 8872-byte UDP datagrams (IP-fragmented; 90% → 52% iMac receive CPU), paced at 90 Mbit/s.
  - Flow control: ≤ 2 frames in flight (PKT_FEEDBACK).
  - PKT_VERIFY checksums every 60 frames detect drift. So far always 0 mismatches.
- **Client:**
  - Threads: receive (real-time), decode, display (full-screen CGL on the captured display), input (off unless `--input`).
  - Tile memory is the texture: AGP client storage, 12 atlas textures, no `glTexSubImage`.
  - **Four copies of tile memory:** the GPU only reads the front copy, which fixed the notched/torn edges (user confirmed). Finished frames queue as a jitter buffer.
  - Draws only when a frame is ready, and only changed tiles, onto a preserved back buffer (`kCGLPFABackingStore`). This also fixed the menu-bar flicker (user confirmed).
  - Control-Option-Command-Q quits.

## User decisions and preferences (also in memory)
- **Privacy:**
  - Capture only the virtual display; frames are never written to disk (`--dump-frame` is debug only).
  - Ask before anything that captures or affects their real screen.
- **Input capture is OFF at the user's request.** No `--inject`, no `SYNTH`/`inputsynth`, no client `--input` unless they re-enable it. They may have switched off Accessibility for G4Bridge.
- **Text:** the user judged **native** (1×) best on the real LCD. 2× gray/subpixel looked softer and are slow (~26–31 ms/frame pipeline). Sharpen made no visible difference (default 0). **Dither looks bad with motion** (keep off).
- They want prior art researched before building infrastructure, and honest reporting. **Don't claim an artifact is fixed from snapshots;** ask them to look.

## Scrolling jitter: largely fixed (2026-11-24), awaiting the user's visual check
See the "Scrolling jitter" section of `PLAN.md`. In short: lazy buffer sync, real-time decoder and display by default, and a rolling PKT_VERIFY (protocol v5). The once-per-second full checksum was what made the display miss refreshes. With the test window, most seconds are 60 new frames, 0 repeats, 0 skips, with 0 verify mismatches.

Client flags for comparison: `--no-lazy-sync`, `--decoder-prio 0`, `--display-normal`, `--no-verify`. `--snapshot` itself causes a hitch in the second it runs.

Ideas still open if the user sees judder:
- GPU-side scroll with `glCopyPixels` on the preserved back buffer (cuts the AGP fetch of scrolled tiles).
- Allowing more frames in flight.
- Checking real-app scrolling (e.g. Safari) rather than the test window.

## Other known limits
- **Input latency:** ~35 ms input-to-screen in echo mode. In screen mode the metric excludes app redraw + capture.
- **Scaled tiles:** a faint 64 px grid where they meet (would need a 1-px apron).
- **Video:** full-screen video is 1/4 resolution at ~60 fps when the bandwidth budget forces it.
- **CPU:** ~70% on the iMac with the test window. The buffer sync is the big cost.
