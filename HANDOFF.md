# Handoff notes (state as of 2026-11-25)

Read in this order:
1. **README.md**: what it is, setup, daily use, how it works, every option.
2. This file: current state, open threads, working agreements.
3. **ROADMAP.md**: prioritised improvements and portability notes.
4. **PLAN.md** (full history and the measurement behind each decision) and **bench/RESULTS.md** (iMac
   benchmarks), when you need the why.

## What exists
An Early 2003 17″ iMac G4 (Leopard 10.5.9) works as a second display for an Apple Silicon MacBook, over
a direct Ethernet cable. Protocol **v9**; everything is on `main`, pushed to the private GitHub remote
`origin`.

| Area | State |
| :--- | :--- |
| Text/UI | Native 1440×900, lossless RGB565, re-encoded for the iMac's measured display gamma 1.8 |
| Scrolling | Vertical copy ops + exposed rows; 60 fps |
| Moved windows | 2D copy ops (pointer deltas, last vector, small search; exact matches only) |
| Video | Detected region → one JPEG per picture (vImage Lanczos downscale + ImageIO on the Mac, libjpeg-turbo/AltiVec on the iMac), GPU-scaled. Default "sharp": ≤30 pictures/s, sized to the measured frame rate (25 fps full screen ≈ 736×460, 30 fps ≈ 592×370). `--video-fps 60` = old 480×300 at 60 |
| Heavy motion | 1/2 and 1/4 tiles; even 60/30/20 fps cadence when the iMac falls behind |
| Sound | All Mac audio through a **muted** Core Audio process tap (MacBook speakers silent while bridging), 48 kHz PCM, iMac real-time Audio Unit, ~90 ms buffer, smooth ±0.5% drift correction |
| Correctness | Rolling drift check (PKT_VERIFY), 0 mismatches in every run so far |
| Lifecycle | Host quits → `PKT_BYE` → iMac quits at once. Mac sleep → iMac dims and waits; host detects the gap, restarts capture, repaints. iMac client runs detached (nohup). Host retries a transient "no route" |
| Tools | Menu-bar app (`G4BridgeMenu.app`), `tools/run-screen.sh`, live dashboard (`tools/dashboard.py`, 127.0.0.1:8765) |

**Confirmed by the user on screen:**
- the text pipeline is fine (native 1x)
- the cache flush fixed the horizontal-row artifacts
- video mode is "really nice"
- drags were fine again after the detection fix
- the pointer looks good
- the menu app's Start/Stop works
- audio works (before the latest fixes)

**Changed recently, not yet judged by the user:**
- **Display gamma 1.8 correction:** should make text look closer to Leopard's own rendering.
- **Moved-window copies:** dragged windows should stay sharp.
- **Audio rework:** muted tap plus click-free playback. Logs are clean: real capture showed 0 underruns,
  0 gaps, ~98 ms buffer, +0.05% speed.

## Open threads (pick up here)
1. **The iMac goes to sleep mid-session: found, not yet fixed.**
   - The iMac's Energy Saver is set to sleep after 10 min and dim the display after 10 min (`pmset -g`).
   - Input forwarding is off, so the iMac never sees user activity. This is the likely cause of a session
     that died with "no route to host" mid-run.
   - **Proposed fix, offered and not yet approved:** while frames arrive, the client calls
     `UpdateSystemActivity(UsrActivity)` (or an IOPM assertion) about every 30 s. That keeps the iMac and
     its display awake only while bridging, and changes no settings.
2. **Free CPU on the iMac:** quit iTunes, iStat and Activity Monitor while bridging; optionally turn off
   Spotlight indexing. Suggested to the user; not done; it's their machine.
3. **Roadmap item 1, resilience:** a client that waits as a `launchd` agent, and reconnect after link
   drops and Mac sleep. Fixing 1 above removes one common cause.
4. **Questions answered (no action):**
   - Switching the iMac to 10.2.8 wouldn't run without a port, and likely wouldn't be faster.
   - Overclocking is advised against: SMD resistor mods, heat, memory-bound workload.

## Known gotchas (learned the hard way)
- **After rebuilding G4Bridge.app**, macOS briefly refuses Local Network ("No route to host"). The host
  retries for 15 s. If it persists, the user toggles G4Bridge in Privacy & Security → Local Network.
- **The process tap** needs the HAL to have its own run loop (`kAudioHardwarePropertyRunLoop = NULL`).
  Otherwise the aggregate device never starts, because the host creates it before the main run loop runs.
  Permission is "System Audio Recording Only" (checked/requested via private TCC calls in `audiotap.m`).
- **libjpeg-turbo's "big-endian" RGB565 output is byte-swapped.** The local patch
  (`G4BRIDGE_NATIVE_RGB565`) is only used by `--video-565`, which is off by default (no SIMD there).
- **CMake 4's Mach-O reader segfaults on ppc binaries.** `toolchain/ppc-darwin9.cmake` uses
  `CMAKE_SYSTEM_NAME Generic`. Extra flags go through `G4_EXTRA_CFLAGS`, because `-DCMAKE_C_FLAGS` would
  drop the toolchain's flags.
- **Demo video needs its grain:** a pure pan is (correctly) treated as a moved window, not as video.
- **Timed runs' `--snapshot`** causes a one-second hitch, which can push the auto cadence to 30 fps for
  the rest of a short test. Interpret test runs with that in mind.
- **Check video-detection changes with `--demo drag` and `--demo dragvideo`.** A too-eager detector once
  turned window drags into blurry JPEG.

## Working agreements with the user
- Ask before anything that captures or affects their real screen. Only the virtual display is captured,
  and frames are never written to disk outside explicit debug options.
- **Capturing all Mac audio was chosen by the user,** including muting the Mac's speakers while bridging.
  Don't play sounds on their Mac for testing; use `--audio-tone`, which plays only on the iMac.
- **Input capture is off** at their request: no `--inject`, no `--input`, no `SYNTH`/`inputsynth`.
- **They often run their own bridge session.** Check before using the iMac:
  - `pgrep -fl G4Bridge.app/Contents/MacOS/G4Bridge`
  - `ssh imac "ps -axo pid,command | grep '[.]/client'"`
  - Stop it for benchmarks (they asked for that) and tell them.
- Don't claim a visual or audible problem is fixed from logs or snapshots; ask them to look or listen.
- Research prior art before building infrastructure. Report results honestly, failures included.
- **Ask before changing settings on either machine** (Energy Saver, font smoothing, keychain, …).
- **Git:**
  - Commit with the Co-Authored-By trailer.
  - Remote: private GitHub `origin`, branch `main`.
  - **Keep personal details out of tracked files:** names, emails, home paths, usernames, machine names.
    History was scrubbed before the first push; re-check with `git grep` before pushing new docs.

## Access and build
- `ssh imac`: 192.168.2.3, direct cable, OpenSSH 5.2, RSA key. The iMac stays offline.
- Leopard has no `pkill`/`pgrep`: use `ps -axo pid,command | grep '[.]/client'`.
- `make` builds everything, including libjpeg-turbo via CMake. `make deploy` copies the iMac binaries.
  The host app is signed with the self-signed "G4Bridge Local Signing" certificate, which keeps macOS
  permissions across rebuilds.
- Logs: `build/logs/{host,client,menu}.log`.
