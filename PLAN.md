# iMac G4 Display Bridge — Build & Bring-up Plan

## Decision: target Mac OS X 10.5.8 (Leopard), not 10.2.8 — CONFIRMED by user 2026-11-24

(The iMac reports 10.5.9, build 9L31b — later than the last public 10.5.8; binaries built against the 10.5 SDK run on it.)

The usual worry about Leopard is that it costs more CPU and RAM. The client will take over the display (`CGDisplayCapture` plus a full-screen GL context), which bypasses the window server's compositing, so both OSes would spend about the same per frame. What's left of the overhead is background daemons. We can turn off Spotlight indexing, Dashboard, Time Machine and similar to recover most of it. **Leopard's real advantages:**

| Concern | 10.2.8 Jaguar | 10.5.8 Leopard |
| :--- | :--- | :--- |
| Cross-toolchain from Apple Silicon | Very hard. Modern GCC's Darwin support starts around 10.4/10.5, and Jaguar has its own crt/dyld/libgcc quirks | Well supported. FSF GCC targets `powerpc-apple-darwin9`, and the 10.5 SDK includes ppc |
| `GL_APPLE_texture_range` (AGP DMA hint used with client_storage) | Not available (arrived in a later release) | Yes |
| `GL_APPLE_client_storage`, rectangle textures, `GL_APPLE_ycbcr_422` | Partial or older drivers | Yes, with the most mature GeForce4 MX drivers |
| Profiling AltiVec and latency | Old CHUD at best | Shark (CHUD), DTrace, gdb 6.3 (Xcode 3.1.4) |
| SSH from a modern Mac | OpenSSH 3.4: needs dh-group1, ssh-dss, CBC ciphers | OpenSSH 5.x: needs only `+ssh-rsa` |
| VNC for me | Needs a third-party server (OSXvnc) | Built-in Screen Sharing |
| `kqueue`, modern pthreads and sockets | No kqueue (added in 10.3) | Yes |

**`GL_APPLE_ycbcr_422` could matter a lot.** The GeForce4 MX can convert YCbCr 4:2:2 to RGB in hardware as it samples the texture. The G4 would then only expand 4:2:0 to 4:2:2 (cheap AltiVec work, or none if we send 4:2:2 for video tiles) and skip a full RGB conversion on the CPU. Phase 2 benchmarks will check this.

Keep the 10.2.8 partition untouched. If we later want to compare, the client is plain C, so a Jaguar build could be done natively on the iMac with its own GCC 3.3. It isn't on the critical path.

---

## Phase 0 — Access & recon (needs you)
1. **You provide:** the iMac's IP on the direct link, a username, and booting it into 10.5.8. Turn on Remote Login and Screen Sharing. Set up auto-login so GUI apps can launch into the console session over SSH.
2. I add a `~/.ssh/config` entry (`HostKeyAlgorithms +ssh-rsa`, `PubkeyAcceptedAlgorithms +ssh-rsa`) and install a key. Static IPs on the direct cable, e.g. Mac `10.42.0.1`, iMac `10.42.0.2`.
3. Recon over SSH: `system_profiler` (RAM, VRAM, Xcode present?), OS build, and a small GL tool to dump the extension list and max texture size. Check whether `/Developer/SDKs/MacOSX10.5.sdk` is there (Xcode 3.1.x).
4. Slim Leopard down: disable Spotlight (`mdutil -a -i off`), Dashboard, Time Machine and unneeded launch agents.

## Phase 1 — Cross-toolchain on Apple Silicon
Goal: from the Mac, `make client` produces a ppc Mach-O binary that runs on the iMac.

- **Sysroot:** copy `/Developer/SDKs/MacOSX10.5.sdk` straight off the iMac with `rsync`. If Xcode isn't installed there, use the SDK from an Xcode 3.1.4 dmg, which you'd need to download from Apple Developer.
- **Linker/assembler:** a ppc-capable ld64 and `as`, built natively for arm64. Modern Apple ld64 and LLVM lld can't link PPC Mach-O, so this has to be an older ld64/cctools that still has ppc (cctools-port's older tags, or the ld64 line used by the legacy-PPC GCC projects). I'll verify which builds cleanly.
- **Compiler:** FSF GCC configured `--target=powerpc-apple-darwin9 --with-sysroot=…`, C only, with AltiVec (`-maltivec -mcpu=7450`). Iain Sandoe maintains Darwin PPC support upstream. Install under `toolchain/prefix/`, with scripts in `toolchain/` so it's reproducible.
- **Fallback A:** native build on the iMac over SSH: `rsync` the sources, then `make` with Xcode's gcc 4.2. A few thousand lines of C compiles in seconds on the G4, so this is fine for development even though it's slower than cross-compiling.
- **Fallback B:** run the cross GCC as `distccd` on the Mac. Xcode 3 on the iMac has distcc built in, so it would hand compiles to the Mac and link locally.
- **Acceptance:** cross-built hello, pthread, AltiVec and OpenGL test binaries all run on the iMac.

## Phase 2 — Deploy loop & G4 benchmarks (before building the protocol)
- `make deploy run`: `rsync` the binary, launch it in the console GUI session over SSH, stream stdout/stderr back, and grab `screencapture` over SSH so I can check the screen without VNC. VNC is the backup.
- Microbenchmarks on the G4, which decide the design:
  - memcpy and AltiVec bandwidth
  - `glTexSubImage2D` MB/s and Mpx/s: BGRA 8888_REV vs 565 vs `ycbcr_422`, with and without client_storage plus texture_range, tile sizes 64 vs 128 vs full-row strips
  - LZ4 decompress MB/s, scalar
  - AltiVec 4:2:0 → RGB vs → 4:2:2
  - UDP receive at about 8–10k packets/s (1472 B) on a high-priority pthread: drop rate and jitter
  - vsync-locked swap timing
- A matching sender benchmark on the Mac, with raw UDP blast + receive timestamps, to measure the real wire ceiling and one-way latency.

## Phase 2 status — DONE 2026-11-24 (see bench/RESULTS.md)
Changes to the original goals-doc design that the measurements force:
- **RGB565 on the wire and in VRAM, not YCbCr 4:2:0**: zero conversion on the G4, fastest GL path (7 ms full frame), compresses as well as 4:2:0 on photos. 2vuy via `GL_YCBCR_422_APPLE` + `GL_UNSIGNED_SHORT_8_8_REV_APPLE` (the correct order on PPC) kept as a fallback for video tiles.
- **Dirty tiles via plain glTexSubImage2D**; client storage re-DMAs the whole texture on any change on this driver, so use it only for mostly-dirty frames.
- **Receive thread: THREAD_TIME_CONSTRAINT_POLICY + ~3.5 MB SO_RCVBUF**: 0% loss to 95 Mbit/s and ≤3.4 ms worst gap; without it, 100 ms stalls.
- Host app will need the user's **Local Network** approval (and Screen Recording, scoped to the virtual display).
- Network is LAN-only since 2026-11-24: Mac en8 192.168.2.1 ↔ iMac 192.168.2.3, Internet Sharing off, no DNS (RTT p50 0.8 ms).

## Phase 3 — Milestones from the goals doc, built on the measured numbers
1. **M1:** Wire protocol header (`proto/`, shared C header). Host: ScreenCaptureKit on a `CGVirtualDisplay` 1440×900, 64×64 dirty tiles, raw RGB565 over UDP. Client: GL full-screen, tile uploads.
2. **M2:** LZ4, the colour-format fast path chosen in Phase 2, client_storage plus texture_range.
3. **M3:** CopyRect/scroll detection, per-tile adaptive downscaling, a rate controller held to the bandwidth budget.
4. **M4:** Input capture on the iMac (Carbon/CG event tap or the GL window's events) → UDP → `CGEventPost` on the Mac.
5. **M5:** FireWire (optional).

## Milestone 1 status: working (2026-11-24)
Run it with `make m1 DEMO=ui|static|video SECS=20`. The host uses demo frames only; there is no screen capture yet.

| demo | host | iMac presents | wire | tiles dropped |
| :--- | :--- | :--- | :--- | :--- |
| static (counter only) | 60 fps, 3 dirty + 6 refresh tiles/frame | 60 fps | 0.2 MB/s | 0 |
| ui (scrolling panel, box, cursor, counter; ~22% of screen changing) | 60 fps, ~70 dirty tiles/frame | 57–60 fps | ~4 MB/s | 0 |
| video (full-screen photo pan) | 9 fps (wire-limited, 12 MB/s) | ~38 fps, decoder starved | 11 MB/s | most |

- The protocol, LZ4 RGB565 tiles, packing, pacing and refresh-based loss repair all work. The client's snapshot (`build/logs/g4snap-*.png`) matches the source pixel for pixel in layout and colour.
- **Full-resolution video overloads the G4, not just the wire.** Receiving ~8k packets/s costs ~40% CPU in the kernel; decoding barely-compressible tiles ~33%; GPU uploads ~20%.
  - **Milestone 2:** try larger (IP-fragmented) datagrams to cut per-packet syscalls; fix upload stalls (upload time swings 175–660 ms/s).
  - **Milestone 3:** downscale motion tiles, and drive host rate control from client feedback (decode-queue depth and drops).
- **Thread priorities:**
  - Receive: real-time, no decoding.
  - Display: normal priority. As a real-time thread, its vblank wait starved the decoder.
  - Decode: precedence −4.
- **Local Network approval for the ad-hoc-signed G4Bridge.app survived a rebuild.** The binary may have been identical, so this isn't proven yet.

## Milestone 2 status: done (2026-11-24, branch `milestone-2`)
The goals doc's AltiVec/YCbCr work was dropped, because Phase 2 showed RGB565 needs no conversion. Milestone 2 went after what Milestone 1 measured instead: receive cost, copies, and upload stalls.

| change | effect (measured on the iMac, iTunes playing) |
| :--- | :--- |
| **8872-byte datagrams** (IP-fragmented into 6 Ethernet frames) instead of 1472 | Receiving 11 MB/s: 90% → 52% system CPU (`tools/netsize.sh`) |
| **Buffer pool + tile-major framebuffer**: LZ4 decodes straight into the tile's final memory; no queue copy, no framebuffer copy | — |
| **Zero-copy display (protocol v2)**: tiles padded to 64×64; 12 client-storage atlas textures with `GL_STORAGE_SHARED_APPLE`; the GPU reads tile memory over AGP; no `glTexSubImage` | ui demo: upload stalls (~13 ms blocked waiting on the GPU) gone, 0 frames over 8 ms; system CPU 66–84% → 51–61% |

| demo | Milestone 1 | Milestone 2 |
| :--- | :--- | :--- |
| ui, iMac presents | 57–60 fps; uploads 175–660 ms/s | 59–60 fps; uploads ≈ 0; CPU 51–61% |
| video, tiles decoded/s (host sends ~3,100) | 250–340 | 1,450–1,970 |
| video, iMac presents | ~38 fps | 56–58 fps |

Full-resolution video still pins the G4 at 100% CPU and gets about half the tiles through. That's Milestone 3: downscale motion tiles on the host, and drive the host's rate from client feedback (pool/queue depth, drops).

`--upload copy` keeps the Milestone 1 upload path for comparison.

## Milestone 3 status: done (2026-11-24, branch `milestone-3`)
Protocol v3 adds 1/2 and 1/4 tiles, scroll copy ops, and per-frame client feedback. Every feature can be switched off on the host (`--no-flow`, `--no-scale`, `--no-copy`).

| demo | M3 features off | M3 features on |
| :--- | :--- | :--- |
| ui (scrolling panel, bouncing box) | 65 tiles/frame, 3.4–4.4 MB/s, iMac CPU 37–45% | **20–23 tiles/frame, 0.8–1.0 MB/s**, CPU 32–35%; 5–7 copy ops move ~3,100 rows/frame; scrolling text stays sharp |
| video (full-screen pan) | M2: ~half the tiles dropped | **60 fps, 0 dropped**, all tiles at 1/4 (145 KB/frame, 9 MB/s), CPU ~70%, client lag 2 frames |
| static | 0.2 MB/s | 0.2 MB/s (the ticking counter goes at 1/2) |

How it works and what was learned:
- **Flow control:** the client sends PKT_FEEDBACK at each frame end and the host keeps at most 2 frames in flight. Overload now slows the frame rate instead of dropping tiles.
- **Motion scaling:** tiles that changed in 3 of the last 4 frames are motion tiles. All of them get *one* scale per frame (1/2 if the estimate fits the byte budget, else 1/4), because mixed scales left visible steps. They're re-sent sharp after 3 static frames. Scaled tiles are drawn with a half-texel inset so GL_LINEAR never samples the neighbouring atlas slot.
- **Scroll copies** need a full-resolution tile on the client, so scrolling wins over scaling:
  - Tiles in a detected scroll are never treated as motion, and scaled ones are re-sent sharp so copying can start.
  - Detection votes on unique rows per strip, then also tries the frame-wide winning shift. Without that, sparse strips (blank space past the ends of text lines) were missed and went blurry.
- **Tearing:** the GPU reads tile memory over AGP while it draws, so a copy applied mid-draw tore the screen into a jagged band. The display thread now applies copies itself, after `glFinishFenceAPPLE` and before the next draw. A first attempt that had the decoder wait for an idle window starved it (the vblank wait spins).
- **Local Network approval:** ad-hoc rebuilds lost it. G4Bridge.app is now signed with a self-signed "G4Bridge Local Signing" certificate (`tools/make-signing-cert.sh`).

Known limits:
- A faint 64-px grid where scaled tiles meet, because tile edges can't blend with neighbours. Fixing it needs a 1-px apron per tile.
- Occasional 1-px specks when a tile lands mid-draw.
- The video policy prefers 60 fps at 1/4 over ~30 fps at 1/2; this should become a knob.

## Milestone 4 status: input forwarding works, in echo mode (2026-11-24, branch `milestone-4`)
Protocol v4 adds `PKT_INPUT` (each event carries a sequence number, and every datagram repeats the last 3 events so a lost datagram can't leave a key stuck). `PKT_FRAME_END` now names the newest input that frame reflects.

- **iMac client:**
  - A session-level `CGEventTap` intercepts keyboard, mouse buttons, movement, scrolling and modifiers, and swallows them so local apps (Finder, iTunes) don't react. This works because "access for assistive devices" was already on.
  - The local hardware cursor stays visible, so pointer feedback is instant.
  - Control-Option-Command-Q quits; Esc is now forwarded.
- **Host:** echoes input into the frame (a ring at the iMac's pointer, plus last key and typed text via CoreText), and starts a frame early when input arrives. `--inject` posts the events with `CGEventPost`. It's off and untested: it needs Accessibility permission for G4Bridge, and until there's a virtual display the clicks would land on the real main screen.
- **Test:** `tools/run-m4.sh` drives synthetic HID input on the iMac (`bench/inputsynth.c`: pointer circling at 60 Hz, clicks, typing "hello g4").

| | result |
| :--- | :--- |
| input events forwarded | 55–57/s, 0 lost (typed text echoes exactly) |
| **input-to-screen latency** (iMac clock: event intercepted → frame showing it is on screen) | **avg ~35 ms, min ~24, max ~49** |
| ui demo after "scale only when over budget" | all tiles sharp, 0.95–1.2 MB/s |

Where the ~35 ms goes (estimated):
- Network and host: ~5 ms (host frame start, render, encode, send).
- Decode: ~1 ms.
- Vsync pipeline: 17–33 ms. A decoded tile waits for the next draw (just after a vblank), then the swap waits for the following vblank.

The doc's "< 5 ms round-trip feel" holds only for the pointer, which is drawn locally. Possible improvements:
- Draw just before vblank instead of just after (~8 ms saved on average).
- Turn vsync off (tearing).

**Policy change:** motion tiles are downscaled only when sending them sharp would exceed the frame budget. Previously anything changing in 3 of 4 frames was scaled, which blurred small text updates.

## Milestone 5 status: real capture works (2026-11-24, branch `milestone-5-capture`)
`G4Bridge --source screen` streams a real macOS display to the iMac.

- **Virtual display:** a 1440×900 @ 60 Hz display, "iMac G4 (G4Bridge)", created with the private `CGVirtualDisplay` API (same as DeskPad and BetterDisplay; checked present at runtime). macOS placed it left of the main screen. It exists only while G4Bridge runs.
- **Capture:** ScreenCaptureKit captures *only that display* (the content filter names it), BGRA → big-endian RGB565 in memory, no cursor (the iMac draws its own), nothing written to disk. Idle frames are skipped.
- **Permissions:** Screen Recording for G4Bridge (granted by the user 2026-11-24) and Local Network. Both survive rebuilds thanks to the self-signed certificate.
- **Verified with `--test-window`** (an animated AppKit window on the virtual display: counter, clock, moving box, scrolling log):
  - The iMac shows the virtual display, menu bar included, at ~60 fps with 0 drops.
  - ~20 tiles/frame, 0.43 MB/s. Scroll copies cover the log panel (~6,400 rows/frame), so the text stays sharp.
  - With `--no-copy`, the same panel exceeds the budget and goes to 1/2 resolution, which shows why copies matter.
- **Seen once each, transient:** single-row glitches in scrolling text, and comb-edged moving box edges. Neither reappeared in later snapshots. Most likely tearing from tile writes landing while the GPU reads AGP memory.

**Injection works** (Accessibility for G4Bridge granted by the user 2026-11-24). The iMac's synthetic input (`SYNTH=9 HOST_ARGS="--test-window --inject" tools/run-screen.sh`) reached the focused test window on the virtual display. It showed "keys received: hello g4 hello g4 hello g4 he" and the clicks, and the iMac displayed it.

To keep injected keys out of the user's apps, in injection runs the test window activates G4Bridge and makes itself the key window.

**Correctness tooling:** `PKT_VERIFY`. Every 60 frames the client checksums all 345 tile slots right after applying a frame; the host compares them with its model for that frame. Results:
- ui demo, real capture, scroll copies and injection: **0 mismatched tiles** across every check. The iMac's memory is bit-exact with the host's model.
- The notched rows on moving edges were therefore not drift. A one-frame dump of the host's captured frame (`--dump-frame N --dump-path P`, debug only) was clean too.
- The cause is the client drawing a half-applied frame: tiles written while the GPU reads that memory, or a frame's copies visible without its tiles.
- **First fix, insufficient:** wait (capped at 4 ms) while the decoder is mid-frame. I wrongly called the notches "gone" based on a few snapshots. The user still saw them on the real screen; snapshots sample single instants and can't prove an intermittent artifact is absent.
- **Second fix, by construction:** the client **double-buffers** tile memory. The GPU draws only from the front copy. The decoder writes the back copy, copies included. The display swaps right after the GPU fence, and the decoder then syncs the tiles it changed into the other copy. When behind, it coalesces up to 3 frames per swap.
- **Cost:** ~7,000 tiles/s synced in the test-window run (each scroll copy touches the whole log panel), iMac CPU 63–67% vs ~45–50%. It could be trimmed by replaying copy ops on the other copy instead of syncing whole tiles.
- **Result:** the user confirmed the box edges look good.

**Scrolling judder** (user: "a different kind of flicker"). Each stage was measured, and each had its own cause:
- **Source:** the host resampled captures on its own 60 Hz clock, so frames were sent twice or skipped (scroll steps of 0 and 4 px). The test window animated on an NSTimer, and `minimumFrameInterval` = 1/60 dropped early frames. Fixed: one host frame per captured frame, the test window on a display link, interval 1/120. Every frame now steps exactly 2 px.
- **iMac, double buffering:** the decoder waited for each swap (~500 ms/s idle), so frames bunched up (49–53 swaps/s).
  - Triple buffering removed the wait, but the display then missed refreshes (54 fps). Redrawing all 345 tiles made the GPU fetch the whole screen over AGP (~11 ms), and the decoder now competed for memory bandwidth.
  - Fixed: draw only when a new frame is ready, and only the tiles that changed, onto a preserved back buffer (`kCGLPFABackingStore`). Now 58–60 swaps/s, 0–1 frames superseded/s, 0 drift mismatches.
- **Cost:** iMac CPU ~70% on the test window, mostly syncing the 3 copies. Each scroll copy marks the whole panel changed.
- **Status:** awaiting the user's visual check.

**Menu bar flicker** (reported by the user): the captured frames' top tile row changes only 0–4 tiles/s and never reverts to a recent state, so it isn't in the source. To be confirmed whether it was the iMac (tearing, which double buffering addresses) or the Mac's own menu bar.

**Input capture:** turned off at the user's request (2026-11-24). The client's input forwarding is now opt-in (`--input`); don't run `--inject` or the synthesizer unless the user re-enables it.

**Latency caveat:** in screen mode, "input-to-screen" (~45–50 ms) runs only until the first frame the host sent *after receiving* the input. The app's redraw and ScreenCaptureKit's capture (typically 1–2 more frames) aren't included yet. Measuring the true end-to-end figure needs the effect detected in the captured frames.

## Text quality (2026-11-24, branch `text-quality`)
User feedback on the double-buffered stream:
- Box edges: good.
- Menu bar flicker: "pretty much fixed". Most likely caused by full-screen redraws contending for the memory bus, which changed-tile drawing removed.
- Scrolling: good enough, with slight remaining jitter. Likely from the 60.00 Hz source vs the iMac's 59.93 Hz refresh, plus arrival jitter.

Then: "make text crisper on the G4 LCD; maybe UI scaling."

- **`host/aa.c` pipeline** (in the capture callback):
  - area resampling from any capture size;
  - optional RGB-stripe subpixel rendering with a 5-tap fringe filter;
  - resampling gamma (text weight);
  - unsharp sharpening;
  - ordered dither;
  - 565 quantization with rounding that keeps near-greys neutral (truncation darkened everything and tinted text edges).
- **`--aa native|gray|subpixel`:** gray and subpixel make the virtual display HiDPI (macOS renders 2880×1800), and the pipeline resamples to 1440×900.
- **`--ui-scale`:** "looks like" size.
- **`--config FILE`:** re-read on change, for live tuning (`tools/tune.sh`, `tools/g4bridge.conf`). The test window now has a static text specimen.

**Comparison on the iMac** (static specimen, so snapshots are fair here):
- Native is crispest. **Native + sharpen 0.5** is slightly firmer still.
- 2× greyscale and 2× subpixel look smoother and bolder but softer: strokes no longer land on the pixel grid. Subpixel adds colour fringes.
- The 2× pipeline costs ~26 ms/frame in plain C (too slow for 60 fps; the iMac presented ~35 fps). Optimize it only if the user prefers a 2× mode; native costs ~3–8 ms.

## Scrolling jitter (2026-11-24, branch `text-quality`)
Test window scrolling 2 px/frame, 25 s runs, client judder lines (repeats = a refresh with no new frame).

| Change | Repeats/s | Notes |
|---|---|---|
| Before (normal priorities, eager sync) | 3–23 | buffer sync ~250 ms/s of decoder time; decoder off-CPU up to ~100 ms |
| Lazy buffer sync | 0–7 | sync ~22 ms/s (synced tiles 7.5k/s → 2.5k/s); stalls remain (off-CPU) |
| + real-time decoder and display | steady ~2 (+~2 skips) | eager sync with the same priorities: bursts of 5–19/s |
| + rolling PKT_VERIFY (protocol v5) | ~0 | most seconds 60 new frames, 0 repeats, 0 skips |

- **Lazy sync:** tiles the last frame changed are left stale in the new back copy; a copy op reads them from the previous finished copy, and a full-res tile overwrites them. Anything still stale is copied at the frame end. `--no-lazy-sync` restores the eager copy.
- **Real time is now the default** for the decoder and display threads (`--decoder-prio 0`, `--display-normal` revert). This works now because memory traffic is lower.
- **The steady ~2/s was the drift check:** checksumming all 2.8 MB of tile memory every 60 frames. The verify now covers 1/60 of the tiles per frame (~6 tiles), still a full pass per second. 0 mismatches in all runs.
- **Model fix:** the host's model assumed the client starts black, but the client starts with a checkerboard. A tile that was black on the Mac from the start was never sent until the trickle refresh. Both sides now share `start_color()`.
- Remaining blemishes are test artifacts: the startup second, and the second with `--snapshot` (glReadPixels on the display thread). **Not yet confirmed by eye.**

### Video smoothness (2026-11-24)
- **Scaled tiles no longer sync whole slots.** A 1/4 or 1/2 tile writes only its corner, and nothing reads the rest. With full-screen demo video, the client was copying 16,000 whole tiles a second (~130 MB/s), starving the GPU of memory bandwidth. Presented fps went from **7–13 to a steady 58**, every frame held 1 refresh, decoder 520 → 200 ms/s.
- **Cadence (`--cadence auto|1|2|3`, host).** While there's motion, frames go out on an even grid at 60/30/20 fps. Auto steps down when the iMac falls behind: it showed under 90% of the frames sent, or flow wait exceeded 150 ms/s, for 2 s. It steps back up after 5 s of headroom, doubling the hold (up to 60 s) when a step up quickly fails. Frames without recent motion are never held back. `--cadence 2` on demo video: every frame held exactly 2 refreshes.
- The client's judder line now has a histogram of how many refreshes each frame stayed up.

### Video as one JPEG rectangle (2026-11-24, protocol v6)
- **Host:** finds a region that keeps changing (tiles changing in ≥6 of the last 8 frames, scrolls excluded, the same box for 8 frames) and sends it as one downscaled JPEG per frame (PKT_VIDEO, ImageIO, profile segments stripped). Tiles under it aren't sent; when it stops, they're re-sent sharp.
  - Sizes: 480×300 at 60 fps (default), 720×450 with `--video-fps 30`.
  - `--no-video` turns it off; `--video-quality` (ImageIO scale, default 0.5 ≈ JPEG q78).
- **Client:** a real-time thread decodes with **libjpeg-turbo** (vendored in `third_party/libjpeg-turbo`, built by the Makefile via CMake) into four client-storage BGRA textures. A small queue shows one picture per refresh. Drawn as one GL_LINEAR quad over the tiles, so no seams.
- **Result** (full-screen demo video): perfect 60 fps nearly every second, ~63% iMac CPU, ~1 MB/s. The old path was 1/4-scale tiles at ~7 MB/s.
- **Cursor:** without `--inject`, the Mac's pointer is captured into the frames and the iMac hides its own idle cursor.
- **Not yet tested:** real video playback on the bridge display, and the cursor on the real screen.

### Follow-ups (2026-11-24, late)
- **Row artifacts (user report: short horizontal rows that appear and later vanish).** The drift check stayed at 0 mismatches through ~500 real-use passes, so tile memory was right; the GPU was reading stale data. Likely cause: the GPU reads tile memory over AGP straight from RAM, while the decoder's writes can sit in the G4's write-back caches (32-byte lines = 16 pixels of a row). Fix: `dcbst` every slot written for a frame before queueing it, and video pictures after decoding. Costs ~1 ms decoder time per scrolling frame; `--no-cache-flush` turns it off. **Confirmed by the user: the rows are gone.**
- **Faster switch to video:** tiles changed in each of the last 5 frames, no scroll in the last second, box stable 3 frames (~0.13 s, was ~0.23 s).
  - A 3-frame version took the test window (scrolling log + animations) for video. Inside a video region scroll copies stop, so it stayed video and fell to 30 fps. Hence the scroll memory.
- **Pixel-exact video rectangle:** trimmed to the pixels that change (accumulated over 15 frames). Tiles partly covered are sent sharp when their outside part changes, and the client redraws the picture over them. FrameEnd carries the active rectangle, so a late picture never covers fresh tiles.
- **RGB565 video (`--video-565`, off by default):** needed a libjpeg-turbo patch (its big-endian 565 output is byte-swapped, which looked "deep fried"; see `third_party/libjpeg-turbo/G4BRIDGE-PATCHES.md`). It didn't help: 565 conversion isn't SIMD, so 480×300 cost 68% vs 63% CPU, and 720×450 at 60 still didn't hold (~12.5 ms decode).
- **Auto-exit:** the host exits after 5 s without client packets (6 s measured), and the client after 10 s without host packets (11 s measured). `tools/run-screen.sh` without seconds runs until you quit, with no snapshot. Quitting on the iMac now cleans up the Mac side at once.

### Video detection vs dragged windows (2026-11-24, late)
User: dragging windows got bad after the faster switch, though video was good. The 3-frame, ±1-tile box check accepted a slowly dragged window.
- **Entry now needs:** the largest 8-connected cluster of tiles changing in each of the last 5 frames, no scroll there in the last second, ≥24 tiles filling half its box. The changed area's edges must stay within 3 px for 6 frames, about 0.18 s.
  - Edges come from per-column/per-row change counts; columns or rows under a quarter of the busiest are ignored, so a nearby counter, clock or pointer doesn't move them.
- **Exit:** at once when both opposite edges move for 2 frames (a dragged video window), else after 5 quiet frames (was 15).
- **Demo sources for testing:** `--demo drag` (fast, then 1 px/frame drag, then still) is never taken for video. `--demo dragvideo` (a video window held still, then dragged) enters video when still, leaves within 2 frames of a drag, and re-enters when still.
- `--video-debug` prints the detector's state every 20 frames.
- **Host retries on EHOSTUNREACH for 15 s.** The first launch after each rebuild was briefly refused Local Network access by macOS.

### Moved windows, cheap wins, dashboard (2026-11-25)
- **Moved windows (protocol v7: CopyOp gains dx):** the host tries candidate vectors on every changed tile and copies tiles whose new pixels exactly equal the model shifted by one, like VNC's CopyRect.
  - Candidates: pointer deltas over 1–3 frames, last frame's vector, and a ±96 px search for 3 textured tiles.
  - The client gathers and scatters rows across tiles for dx ≠ 0.
  - `--demo drag`: ~4,400 tiles/s copied at a steady 60 fps (before: ¼-scale tiles, iMac CPU ~95%). `--no-moves` turns it off.
- **Demo video gained a 1-bit changing grain.** A pure pan is (correctly) a moved window, while real video never matches exactly.
- **Video JPEG quality:** ImageIO 0.6 (~q86).
- **libjpeg memory backend in the client caches freed blocks.** Plain malloc faulted in fresh pages for every picture.
- **Fixed:** a video candidate could never restart on a box remembered from before.
- **Live dashboard:** `python3 tools/dashboard.py`, then http://127.0.0.1:8765. It reads the live logs; local only.
- **A user run ended with "no route to host" mid-session**, a link drop rather than a rebuild. Both sides exited by themselves as designed.

## Repo layout
```
host/       Swift/ObjC sender (built natively, arm64)
client/     C99 receiver for ppc (gcc-4.2-compatible C)
proto/      shared packet definitions
bench/      G4 + host microbenchmarks
toolchain/  scripts to build the cross toolchain + sysroot
Makefile    client / deploy / run / bench targets
```

## Reality checks to keep in mind
- A raw 1440×900 frame is about 1.9 MB even at 4:2:0, so 100 Mbit carries only about 6 full frames/s. Full-motion video at 30–60 fps depends entirely on downscaling plus compression. LZ4 compresses UI content well but video poorly. Expect video tiles at 0.5×/0.25×.
- 10–15 ms glass-to-glass is tight. ScreenCaptureKit adds roughly a frame of capture latency, and the G4 adds up to a frame of vsync wait. ~20–35 ms is more realistic. Phase 2 will measure each stage.
