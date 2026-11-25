# Phase 2 benchmark results: iMac G4 (2026-11-24)

**Machine:** 1 GHz G4 (7450), 133 MHz bus, 256 KB L2, 1 GB RAM, GeForce4 MX, Mac OS X 10.5.9 (Darwin 9.8.0), display 1440×900 @ 59.93 Hz.

**Load during the runs:** iTunes was **playing** and iStat was running, about 15% CPU in total. The numbers are for "realistic use with music on", probably 5–15% below an idle machine.

**Test frames:** generated stand-ins, not a capture of the real screen.
- `code`: an editor-like frame rendered from source text (grey text on dark grey, so very little colour).
- `photo`: a synthetic fractal photo, the worst case for compression.

Reproduce with `make cpu`, `make gl`, and `RT=1 make net`.

## 1. Memory bandwidth is the G4's binding limit

| | MB/s |
| :--- | ---: |
| `memcpy` | 317 |
| plain AltiVec load/store copy | 209 |

Apple's `memcpy` uses cache-line tricks. A naive AltiVec loop is *slower*, so streaming code must use `dcbz`/`dst` prefetch or just call `memcpy`.

Every full-frame pass over memory has a cost: ARGB32 (5 MB) is about 16 ms, and 2-byte pixels (2.5 MB) about 8 ms. **Use 2 bytes/pixel and as few passes as possible.**

## 2. LZ4 per 64×64 tile (all 345 tiles = one full frame)

| frame | format | compressed | ratio | decompress ms/frame | full repaints/s the wire allows (11.8 MB/s) |
| :--- | :--- | ---: | ---: | ---: | ---: |
| code | argb32 | 238 KB | 21.3× | 8.6 | 48 |
| code | **rgb565** | 145 KB | 17.4× | **3.9** | **79** |
| code | 2vuy 4:2:2 | 143 KB | 17.7× | 4.4 | 81 |
| code | yuv 4:2:0 | 103 KB | 18.4× | 4.3 | 112 |
| photo | argb32 | 4442 KB | 1.1× | 38.8 | 2.6 |
| photo | **rgb565** | 1295 KB | 2.0× | 36.2 | **8.9** |
| photo | 2vuy 4:2:2 | 2030 KB | 1.2× | 19.3 | 5.7 |
| photo | yuv 4:2:0 | 1343 KB | 1.4× | 22.7 | 8.6 |

On photo content, RGB565 compresses as well as 4:2:0. Full-frame video at native resolution is limited to about 9 fps by the wire whatever the format, so **video tiles must be downscaled (0.5× gives about 4× fewer bytes)**, as the goals doc planned.

## 3. Colour conversion (full 1440×900 frame)

| | scalar | AltiVec |
| :--- | ---: | ---: |
| YUV 4:2:0 → ARGB32 | 44–52 ms | **15.0 ms** (bit-exact) |
| YUV 4:2:0 → 2vuy 4:2:2 | 13–18 ms | **10.4 ms** (bit-exact, memory-bound) |

## 4. GPU: texture update + full-screen draw, vsync off

Times are ms per frame for the `code` frame, updating the whole frame in one call. "Error" is the mean absolute colour error of the displayed result against the source.

| format | plain `glTexSubImage` | client storage, cached | client storage, shared (AGP) | error (0–255) |
| :--- | ---: | ---: | ---: | ---: |
| ARGB32 BGRA/8888_REV | 22.7 | 12.1 | 16.6 | 0.40 |
| **RGB565** | 12.5 | **7.0** | 10.8 | 4.29 |
| 2vuy YCBCR_422 / `8_8_REV` | 46.5 (driver converts in software) | 11.0 | 11.0 | 1.10 |
| 2vuy YCBCR_422 / `8_8` | — | — | — | 87 (**wrong byte order on PPC**) |

**Partial updates** (about 10% of tiles, 35 calls):
- **Plain:** RGB565 takes **3.0 ms** and ARGB 4.7 ms, roughly proportional to the dirty area.
- **Client storage:** about 7 ms (565) / 12 ms (ARGB) *regardless of how much changed*. With client storage, this driver re-DMAs the whole texture whenever it's touched.

Per-call overhead is small: 345 tile calls versus 1 call adds about 5 ms on the plain path.

**Vsync:** 16.69 ms mean, standard deviation 0.3–0.5 ms. Rock solid.

**Update → GPU finished** (whole frame, client+shared): 565 10.8 ms, 2vuy 12.2 ms, ARGB 16.3 ms.

## 5. Network: direct 100BASE-TX, 1472-byte UDP, Mac → iMac

| target rate | loss | delivered |
| ---: | ---: | ---: |
| 20–95 Mbit/s | **0%** | up to **11.86 MB/s** |
| 100 Mbit/s (line rate) | 0.7% | 11.96 MB/s |

That's with `SO_RCVBUF` = 3.5 MB. Leopard *silently* refused the 4 MB request and left the buffer at 42 KB, which lost 7–17% of packets.

| receiver thread | worst arrival gap | RTT p50 / p99 (32 B) |
| :--- | ---: | ---: |
| normal | 98–125 ms | 1.34 / 10.2 ms |
| **real-time** (`THREAD_TIME_CONSTRAINT_POLICY`) | **2.5–3.4 ms** | 1.32 / **3.2 ms** |

The RTT minimum is 0.4 ms. The 1.3 ms median is mostly on the Mac's side: a Python sender, plus the Internet Sharing bridge (`bridge100`) that this test ran through.

**Rerun after switching to LAN-only** (Internet Sharing off; static 192.168.2.1 ↔ 192.168.2.3; real-time receiver; iTunes still playing):

| | via Internet Sharing bridge | direct LAN-only |
| :--- | ---: | ---: |
| throughput / loss at 95 Mbit/s | 11.88 MB/s / 0% | 11.88 MB/s / 0% |
| worst arrival gap (20–100 Mbit/s) | 2.5–3.4 ms | 1.3–3.0 ms |
| RTT p50 / p99, 32 B | 1.32 / 3.19 ms | **0.80 / 3.83 ms** |
| RTT p50 / p99, 1472 B | 1.52 / 4.03 ms | **1.13 / 3.72 ms** |

Removing the bridge cut median RTT by about 0.4–0.5 ms. What remains is the wire (1472 B takes about 0.12 ms each way at 100 Mbit/s), the Python sender, and Leopard's network stack.

## Design decisions these numbers support
1. **Wire and texture format: RGB565, not YCbCr 4:2:0.**
   - It needs no conversion pass on the G4, which saves 10–15 ms of a ~300 MB/s memory budget.
   - It's the fastest GPU path (7.0 ms full frame).
   - It compresses as well as 4:2:0 on photos.
   - The cost is quality: about 4/255 average error and banding on gradients. The host can dither, and the 2vuy/`8_8_REV` path stays available for video tiles if banding is objectionable.
2. **Dirty-tile updates use plain `glTexSubImage2D`.** It costs in proportion to the dirty area, and 10% of the screen is about 3 ms including the draw. Switch to client storage + cached hint (7 ms flat) only when most of the frame changed. The crossover is somewhere around 40–60% dirty; measure it in Milestone 2.
3. **Decompress LZ4 straight into the texture's backing buffer.** No intermediate copies.
4. **The receive thread must use real-time thread policy and a large socket buffer.** Without the first, iTunes-level background activity causes 100 ms stalls.
5. **Video:** downscale motion tiles on the host (0.5× or 0.25×) and let the GPU's `GL_LINEAR` scale them up. Full-res photo content can't exceed about 9 fps on the wire.
6. **Latency budget looks like** about 1 ms network + 4 ms decompress + 3–7 ms GPU + 0–16.7 ms vsync wait, plus the host's capture and encode time. A sub-1-frame path from network to GPU is achievable; glass-to-glass depends mainly on capture latency on the Mac.

## Leopard / environment gotchas found
- `posix_memalign` doesn't exist before 10.6; use `valloc` (page-aligned).
- `SO_RCVBUF` requests near `kern.ipc.maxsockbuf` fail silently unless the return value is checked.
- **macOS Local Network privacy (on the modern Mac)** blocks unapproved third-party binaries from reaching 192.168.2.x (`No route to host`). Apple's own binaries are allowed, so the Mac side of the net test used `/usr/bin/python3` (`tools/netblast.py`). The real host app will need the user's one-time Local Network approval.

## 6. JPEG video frames and one video rectangle (2026-11-24, iMac otherwise idle, bridge stopped)

**Test frames:** the macOS "Sonoma" wallpaper (colour profile stripped, see below) and the synthetic fractal, scaled to video sizes, JPEG 4:2:0. Made with ImageMagick into `build/jpegtest/`.

**Size per frame** (q75): 1440×900 39–74 KB, 720×450 16–28 KB, 480×300 9–15 KB, 360×225 10 KB. Today's 1/4-scale LZ4 video is ~145 KB/frame. So JPEG uses ~1 MB/s at 30–60 fps, a tenth of the wire.

**Decode with Leopard's ImageIO** (`jpegbench`, into a 32-bit bitmap): 1440×900 ~62 ms, 720×450 17–23 ms, 480×300 ~9 ms, 360×225 ~6 ms. Quality barely matters.
- **Strip colour profiles.** A JPEG with an embedded ICC profile decoded 3–4× slower (colour matching every pixel).

**Pipeline** (`rectbench`): a real-time decoder thread decodes into triple-buffered client-storage BGRA textures, and the display draws the newest one as one full-screen GL_LINEAR quad, vsync on.

| video | fps (paced) | shown | each frame held | decoder CPU |
| :--- | ---: | ---: | :--- | ---: |
| 360×225 | 60 | 59.8/s | 1 refresh, all | 36% |
| **480×300** | **60** | 59.9/s | 1 refresh, all | **54%** |
| **720×450** | **30** | 29.9/s | 2 refreshes, all | **52%** |
| 720×450 | 40 | 20/s | uneven | 71%: CPU saturated, display starved |
| 1440×900, no decode | max | 30/s | 2 | the GPU's 5 MB/frame texture DMA alone |

Unpaced decoding with a real-time thread starves the display (4 fps shown), so a video decoder must be paced to its target rate. One scaled quad has no tile seams.

**libjpeg-turbo 3.2.1** (AltiVec SIMD, cross-built with `toolchain/ppc-darwin9.cmake`), `jpegbench -t`, decoding to ARGB:

| | ImageIO | libjpeg-turbo | fast DCT + upsampling |
| :--- | ---: | ---: | ---: |
| 1440×900 | ~62 ms | 27.5 ms | 24.9 ms |
| 720×450 | 17.1 ms | **7.5 ms** | 6.9 ms |
| 480×300 | 8.6 ms | **3.7 ms** | 3.2 ms |

That's 2.3× faster. The fast options gain little, so they're off.

**In the bridge** (demo video, full screen, 45 s):
- **480×300 at 60 fps:** 43 of 45 seconds a perfect 60, every picture shown once. Decode 4.4 ms, iMac CPU ~63%, 17 KB/frame (~1 MB/s).
- **ImageIO at the same settings:** 15 of 45 seconds perfect, ~85% CPU, cadence swinging 60↔30.
- **720×450 at 60 fps:** didn't hold (9 ms decode plus 1.3 MB/frame of texture for the GPU). It runs as an even 30, so the host uses it only for `--video-fps 30`.
