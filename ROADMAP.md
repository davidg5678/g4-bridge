# Roadmap: room for improvement

Written 2026-11-25, after protocol v7, the menu-bar app and the gamma 1.8 correction. Roughly in order of
how much each would matter in daily use. Effort: S = an hour or two, M = a session, L = several sessions.

**Recommended order:** 1 (resilience), then 10 (regression test), then 4 if video sharpness matters.
2, 3 and 5 depend on what bothers you in daily use.

## Things you'd notice

### 1. A bridge that survives hiccups (M, biggest everyday win)
The bridge survives a Mac sleep since protocol v9. A link drop (seen once: "no route to host"
mid-session) or quitting either side still ends the run.
- **iMac:** run the client permanently as a `launchd` agent that waits for the Mac. No ssh is needed to
  start, and it takes the screen when frames arrive and gives it back when they stop.
- **Mac:** reconnect by itself after a cable blip.
- **Done when:** unplugging the cable for 10 s brings the picture back without touching anything.

### 2. Cursor as an overlay (M, optional)
The pointer is currently part of the captured picture, so it moves at the frame rate and with the
frame's delay.
- Send its position and shape separately, and have the iMac draw it on top at every refresh.
- That makes it snappier, and moving the mouse would cost no picture updates.
- The pointer already feels fine in daily use.

### 3. Dragging a playing video (M, niche)
Video mode switches off while a video window moves; the content changes as it moves, so it can't be
copied. It drops to an even 30 fps until the window stops. The fix is to move the video rectangle with
the window (using the move vector) instead.

### 4. Sharper video at 60 fps (M–L, needs a benchmark first)
Partly superseded (2026-11-25): real use showed video at 24–27 fps, so the default is now a sharp mode
capped at 30 pictures/s and sized to the measured rate. The YUV idea below would still raise that size:
decoding to planar YUV is ~30% cheaper, if the GPU does the colour conversion (NV_register_combiners;
packing to 2vuy costs the saving back).
720×450 at 60 fps failed: decoding takes ~9–12 ms, plus the GPU's 1.3 MB/frame texture fetch.
- **Idea:** have libjpeg-turbo output YUV (skipping its colour conversion), pack it to 2vuy, and let the
  GeForce convert YCbCr→RGB in hardware. `bench/RESULTS.md` §4 shows the 2vuy client-storage path works.
- **Benchmark it first** with `rectbench`/`jpegbench` before changing the bridge.

### 5. Text weight (S, a matter of taste)
First, judge the gamma 1.8 correction by eye. If text still looks lighter than Leopard's own rendering,
macOS's font smoothing (stem darkening, `defaults -currentHost write -g AppleFontSmoothing`) would make
strokes heavier. It's a global macOS setting, so the bridge shouldn't change it by itself.

## Smoothness under heavy load

### 6. Zoom and resize animations (L, no cheap fix)
Mission Control, window opening and zooming are neither translations (copies) nor steady regions
(video), so they fall back to downscaled tiles at high iMac CPU. The realistic improvement is a smarter
choice between 1/2-scale tiles and the even-30 fps lock.

### 7. Occasional Mac-side capture slowdowns (S to investigate)
One run captured only ~32–41 fps from the virtual display, so the whole display ran at half speed. A
repeat was fine. If it recurs, look at ScreenCaptureKit settings and process priority, and check
"new captures" in the host log.

### 8. End-to-end latency (M)
Only part of the path is measured: ~35 ms input-to-screen in echo mode. In screen mode, the app's redraw
and ScreenCaptureKit's capture aren't included, and the jitter buffer can add up to one refresh.
- Measure glass-to-glass with a camera or a light sensor.
- Then decide whether the jitter buffer should switch off when frames arrive steadily.

## Housekeeping

### 9. Keep the iMac awake while bridging (S)
The bridge doesn't count as user activity, so the iMac's Energy Saver can put it to sleep mid-session.
- **Idea:** while frames arrive, the client calls `UpdateSystemActivity(UsrActivity)` about every 30 s. That
  keeps the iMac and its display awake only while bridging, and changes no settings.
- **Until then:** turn off sleep in the iMac's Energy Saver settings.

### 10. Automated regression test (S–M)
`make test`: run the demo suite (`video`, `drag`, `dragvideo`, the scrolling test window) and check:
- frames shown and repeats
- that video mode engages for video and never for drags
- zero drift mismatches

This would have caught the drag regression introduced by the faster video switch. It needs the iMac, with
no user session running.

### 11. Code cleanup (M)
- Remove dead experiment flags (`--bus-courtesy`, `--decoder-budget`; maybe the `--video-565` path and
  its libjpeg-turbo patch).
- Split the ~1,400-line `host/host.c` into modules: model and tiles, scroll and move detection, video,
  packetizer, frame loop.

### 12. Menu app: start at login (S)
Register `G4BridgeMenu.app` as a login item (`SMAppService`), with a menu checkbox.

## Portability: other iMacs and Macs

Nothing beyond the Early 2003 17″ iMac G4 (1 GHz, GeForce4 MX) has been tested. This is an assessment from
what the code assumes and from the hardware specs.

### What the code assumes today
- **A 1440×900 screen.** This is the main blocker. `FB_W`/`FB_H` are compile-time constants on both sides:
  the 345-tile grid, the protocol, buffers, and the Mac's virtual display.
- **A G4 or G5 with AltiVec, running Leopard (10.5).** The client is built `-mcpu=7450 -maltivec`;
  libjpeg-turbo's SIMD needs AltiVec.
- **A big-endian PowerPC.** RGB565 travels big-endian and goes straight to the GPU.
- **Apple's client-storage texture path** (the GPU reads tile memory over AGP), tuned only on the
  GeForce4 MX.

### By machine

| Machine | Likelihood | Notes |
| :--- | :--- | :--- |
| Late 2003 17″ iMac G4 (1.25 GHz, GeForce FX 5200 Ultra, 1440×900) | Very likely, no code changes | Same screen and CPU family; a faster CPU and memory bus mean more headroom. Re-measure gamma (`gammaq`) and re-tune. |
| iMac G5 17″ (1440×900) | Likely | Big-endian, AltiVec, runs Leopard. Rev B and later have ATI GPUs, so check client storage. The cache flush is still correct with the G5's 128-byte lines. |
| 20″ iMac G4 / G5 (1680×1050) | Needs the resolution change | Otherwise should carry over. |
| Late 2003 15″ iMac G4 (1 GHz, GeForce4 MX 32 MB, 1024×768) | Likely, with the resolution change | A CPU as fast as the tested model's, a faster memory bus (167 MHz) and ~40% fewer pixels. |
| eMac, iBook G4, PowerBook G4 | Needs the resolution change | Often ATI GPUs (untested). Smaller screens are easier on bandwidth. |
| Power Mac G4/G5 | Likely, with the resolution change | Often gigabit Ethernet, which removes the ~11.8 MB/s ceiling. |
| Older iMac G4s (700/800 MHz, 15″ and 17″) | Probably too slow for the full experience; untested | The hardware is the main doubt. The GPU reads the picture straight from memory, and these have AGP 2X (the 1 GHz model has 4X), a 100 MHz memory bus instead of 133, a 20–30% slower CPU, and a GeForce2 MX (15″) or GeForce4 MX (17″) with 32 MB. The 1 GHz model already spends ~63% of its CPU on 480×300 video at 60 fps. The 15″ models' 1024×768 screen has ~40% fewer pixels, so they'd be easier to drive than the 17″. They'd also need Tiger (P4), since Leopard officially requires 867 MHz, and the 15″ needs the resolution change (P1). |
| G3 Macs (iMac G3, iBook G3) | No | No AltiVec and no Leopard. They would need a non-SIMD Tiger port. |
| Early Intel Macs on 10.5/10.6 | Possible with a port | Little-endian, so pixels need byte-swapping. 2009–2014 iMacs have Target Display Mode anyway. |

### Steps, in order

#### P1. Resolution from the client (M)
At startup, the iMac reports its screen size. The host then sizes its virtual display, tile grid,
buffers and model to match (edge tiles already handle partial tiles). This is a protocol change. It
opens up most other G4 and G5 Macs.

#### P2. Automatic display gamma (S)
The client reports its profile's gamma (the `bench/gammaq.c` code), and the host uses it instead of the
fixed 1.8.

#### P3. ATI GPU check (S, needs the hardware)
- Confirm client-storage textures behave (no stale reads, no per-frame re-upload stalls).
- Run the demo suite and the drift check.
- `glbench` and `rectbench` cover the texture paths.

#### P4. Tiger build for pre-867 MHz G4s (M)
- Build against the MacOSX10.4u SDK from the same Xcode 3.1.4 image, with `-mmacosx-version-min=10.4`.
- The client uses nothing Leopard-only that matters: full-screen CGL, client storage, real-time threads,
  and the event tap all exist in 10.4. `gammaq`'s `CGDisplayCopyColorSpace` is 10.5+.
- Untested.

## Bigger directions

Ideas only: nothing here has been started or tested.

### Windows and Linux senders (L)
The iMac client needs no changes: it only sees the UDP protocol in `proto/bridge_proto.h`.
- **Could carry over:** the frame loop's logic in `host/host.c` (the model of the iMac's screen, scroll and move
  detection, video detection, flow control), the colour pipeline in `host/aa.c`, and LZ4. `host.c` calls macOS
  APIs in places, so split it first (item 11).
- **Needs replacing on each system:**
  - the virtual display
  - screen capture
  - system sound capture
  - JPEG encoding and scaling (libjpeg-turbo could do the encoding everywhere)
  - the start scripts and menu app
- **Hardest part:** probably the virtual display. Windows needs an indirect display driver; on Linux it
  depends on the desktop and on X11 or Wayland. Mirroring an existing 1440×900 screen would be an easier
  first step.

### Buffered video: an old iMac as an AirPlay-style screen (L)
Send the iMac any video (a file, a stream, a capture card) instead of a desktop, buffer a few seconds and
ignore latency. This means the experience of AirPlay, not Apple's protocol: appearing in the AirPlay menu
would need a separate receiver on the modern computer that passes the video on.
- **What buffering buys:** today each picture has to arrive and decode just in time. With seconds in hand,
  slow pictures and network hiccups stop showing, lost packets can be sent again, and sound can be
  matched to the picture exactly.
- **Target: 720p (1280×720) at 24–30 fps,** YouTube for example. The G4 still has to keep up on average, and the
  benchmarks in `bench/RESULTS.md` suggest it can:

  | Picture | Decoding (libjpeg-turbo) | Time per picture at 24 / 30 fps |
  | :--- | :--- | :--- |
  | 1280×720 | ~20–21 ms (scaled from the sizes measured) | 42 / 33 ms |
  | 1440×900 | 27.5 ms (measured) | 42 / 33 ms |

  Decoding took about 20% longer inside the bridge than alone, and the GPU's texture transfer also takes time:
  at 1440×900 it topped out at 30 pictures/s with no decoding at all. So 720p at 24 fps looks comfortable
  enough, 30 fps tighter, full resolution borderline, and 60 fps out of reach at these sizes.
- **What it needs:**
  - a sender that takes the source (a file, or a video playing on the modern computer) and re-encodes it
    for the iMac
  - timestamps on sound and pictures, so the iMac can play them in sync, and resending of lost packets
  - a buffer of compressed pictures on the iMac: 10 s at 3 MB/s is only 30 MB
  - pause, seek and stop
- **Compare with existing players first.** People report 720p H.264 playing on G4s around 1 GHz in CorePlayer or
  VLC, with results that depend on the file. If a modern Mac converts the video to something light (MPEG-2, or
  simple H.264) and MPlayer or VLC plays it well on the iMac, that beats a custom JPEG player.
- **First step:** play the same 720p clip both ways: in MPlayer or VLC, and as a loop of 1280×720 JPEGs from
  the iMac's memory. See which holds 24 and 30 fps, and which looks better.
- It has no need for a virtual display, so it could also be the simplest route to Windows and Linux.
