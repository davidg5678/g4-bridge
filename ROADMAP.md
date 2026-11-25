# Roadmap: room for improvement

Written 2026-11-25, after protocol v7, the menu-bar app and the gamma 1.8 correction. Roughly in order of
how much each would matter in daily use. Effort: S = an hour or two, M = a session, L = several sessions.

**Recommended order:** 1 (resilience), then 10 (regression test), then 4 if video sharpness matters.
2, 3 and 5 depend on what bothers you in daily use.

## Things you'd notice

### 1. A bridge that survives hiccups (M, biggest everyday win)
Today a link drop (seen once: "no route to host" mid-session), a Mac sleep, or quitting either side ends
the run.
- **iMac:** run the client permanently as a `launchd` agent that waits for the Mac. No ssh is needed to
  start, and it takes the screen when frames arrive and gives it back when they stop.
- **Mac:** reconnect by itself after a cable blip or a wake from sleep.
- **Done when:** unplugging the cable for 10 s, or sleeping and waking the Mac, brings the picture back
  without touching anything.

### 2. Cursor as an overlay (M, optional)
The pointer is currently part of the captured picture, so it moves at the frame rate and with the
frame's delay.
- Send its position and shape separately, and have the iMac draw it on top at every refresh.
- That makes it snappier, and moving the mouse would cost no picture updates.
- The user said the pointer feels fine today.

### 3. Dragging a playing video (M, niche)
Video mode switches off while a video window moves; the content changes as it moves, so it can't be
copied. It drops to an even 30 fps until the window stops. The fix is to move the video rectangle with
the window (using the move vector) instead.

### 4. Sharper video at 60 fps (M–L, needs a benchmark first)
720×450 at 60 fps failed: decoding takes ~9–12 ms, plus the GPU's 1.3 MB/frame texture fetch.
- **Idea:** have libjpeg-turbo output YUV (skipping its colour conversion), pack it to 2vuy, and let the
  GeForce convert YCbCr→RGB in hardware. `bench/RESULTS.md` §4 shows the 2vuy client-storage path works.
- **Benchmark it first** with `rectbench`/`jpegbench` before changing the bridge.

### 5. Text weight (S, the user's decision)
First, judge the gamma 1.8 correction by eye. If text still looks lighter than Leopard's own rendering,
macOS's font smoothing (stem darkening, `defaults -currentHost write -g AppleFontSmoothing`) would make
strokes heavier. It's a global setting on the user's Mac, so ask first.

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

### 9. Off-machine backup (S, the user's decision)
The repo has no remote: all the work exists only on the MacBook. A private GitHub repository would
protect it. That sends the code off this machine, so it's the user's call.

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
