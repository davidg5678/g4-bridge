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
  - `proto/bridge_proto.h`: wire protocol, v4.
  - `client/client.c`: iMac, ppc.
  - `host/`: Mac app. `host.c`, `capture.m` (virtual display + ScreenCaptureKit), `aa.c` (text pipeline), `bundle/Info.plist`.
  - `bench/`: benchmarks, `inputsynth`, `winlist`.
  - `tools/`: run scripts.

## Build and run
- `make` builds `build/ppc/*` and `build/host/G4Bridge.app` (signed with the self-signed "G4Bridge Local Signing" cert in the login keychain, so macOS approvals survive rebuilds). `make deploy` rsyncs to `imac:bridge/`.
- `tools/run-screen.sh SECS`: real capture.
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

## Open problem: scrolling jitter (current task)
The test window (`HOST_ARGS="--test-window --config $PWD/tools/g4bridge.conf"`) scrolls a log panel 2 px per frame. The client prints per second:
- `judder:` repeated refreshes, split into "no frame ready" vs "display overran", plus skipped frames;
- `frame ends:` arrival gaps and decode lag;
- `worst frame:` wall vs CPU time, with the split between copies, tiles and sync;
- `thread CPU`, `vm`.

The host prints capture/send cadence and flow wait.

**Findings:**
1. Mac-side source judder is fixed: one frame per capture, test window on a display link, capture interval 1/120. Every frame steps exactly 2 px.
2. With normal priorities and the jitter buffer: ~3 repeats/s, ~1 skip/s.
   - Seconds with 0 host flow wait are perfect: 60 new frames, 0 repeats.
   - Bad seconds: the decoder is **off-CPU ~40 ms** on a frame (e.g. 50 ms wall vs 7 ms CPU; not page faults, not the display thread). Normal-priority decay probably lets other iMac processes win. The host's flow control then waits and skips captures.
3. Real-time decoder (`--decoder-prio rt`, `--decoder-budget ms`, optional `--display-rt`): decoder stalls gone, but the display then **misses vblank ~4–5/s**. Likely **memory-bus contention**: a scrolling frame moves ~5 MB (copy op 1.6 MB, buffer sync 2.1 MB, GPU AGP fetch 1.1 MB), roughly at the G4's ~300 MB/s.
4. `--bus-courtesy` (the decoder pauses while the GPU draws) is flawed: the fence after the draw also waits for the previous swap blit, so the decoder is held off most of each frame. Off by default.
5. `--hz 59.93` made no measurable difference (virtual displays report 0 Hz, so it's unverified).
6. The last runs may have been disturbed by the laptop sleeping (caffeinate now prevents that).

Current defaults: decoder precedence 0, display normal priority, jitter buffer on, bus courtesy off.

**Ideas for next steps:**
- (a) **Cut memory traffic.**
  - GPU-side scroll: replay copy ops with `glCopyPixels` in VRAM on the preserved back buffer instead of redrawing scrolled tiles from AGP (fall back to a full redraw when presenting more than one frame at once).
  - Cheaper buffer sync: fewer copies, or replay ops instead of copying whole tiles.
- (b) Raise the decoder above normal apps without starving the display, e.g. real-time decoder plus fence/flush timing that excludes the swap.
- (c) Allow more frames in flight so a transient decoder stall doesn't block the host.

Measure each change with the judder lines over about 20 s, then ask the user to look.

## Other known limits
- **Input latency:** ~35 ms input-to-screen in echo mode. In screen mode the metric excludes app redraw + capture.
- **Scaled tiles:** a faint 64 px grid where they meet (would need a 1-px apron).
- **Video:** full-screen video is 1/4 resolution at ~60 fps when the bandwidth budget forces it.
- **CPU:** ~70% on the iMac with the test window. The buffer sync is the big cost.
