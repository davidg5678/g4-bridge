# G4 Bridge: an iMac G4 as a second display for a modern Mac

G4 Bridge turns an **Early 2003 17″ iMac G4** (1 GHz PowerPC G4, GeForce4 MX, 1440×900 LCD) into a
low-latency secondary display for an Apple Silicon MacBook, over a direct Ethernet cable. The Mac
creates a 1440×900 virtual display, captures it, and streams it. The iMac, running Mac OS X 10.5
Leopard, shows it full-screen.

It isn't VNC or a video codec. It's a custom pipeline built around what the 2003 hardware can do:
- 100 Mbit Ethernet (~11.8 MB/s)
- ~300 MB/s of memory bandwidth
- a G4 with AltiVec but no video decoder
- a GPU that can scale textures for free

What it does today:

| Content | Result on the iMac |
| :--- | :--- |
| Text, UI, terminals | Native 1440×900, lossless, colour-corrected for the iMac's gamma 1.8 display, 60 fps |
| Scrolling | Sent as copy operations plus the newly exposed rows: 60 fps, sharp |
| Dragged windows | Sent as copy operations (like VNC's CopyRect): sharp at 60 fps |
| Video | Detected automatically, sent as one JPEG rectangle and upscaled on the GPU. By default sharp: up to 30 fps, sized to the video's real frame rate (a 25 fps film full-screen: ~736×460). Or 480×300 at 60 fps. ~1–1.5 MB/s |
| Other heavy motion | Tiles downscaled to 1/2 or 1/4; the frame rate locks to an even 60/30/20 if the iMac falls behind |
| Pointer | The Mac's pointer is drawn into the picture |
| Sound | All of the Mac's audio (the Mac's speakers muted meanwhile), uncompressed 48 kHz stereo, played on the iMac ~90 ms behind to match the picture |
| Correctness | A built-in drift check compares the iMac's memory with the Mac's model every second |

Input forwarding from the iMac's keyboard and mouse exists, but it's **off by default**
(see [Input](#input-forwarding-off-by-default)).

> **Before you start:**
> - **It uses private Apple APIs** (the virtual display, and the audio permission check). A macOS update
>   can break it.
> - **The traffic is neither encrypted nor authenticated.** Use a direct cable, not a shared network.
>   See [Security](#security).
> - **You build it yourself,** including a cross-compiler and an SDK extracted from Apple's Xcode 3.1.4.

## Compatibility

**Screen size matters most: the old Mac needs a 1440×900 screen,** which means a 17″ iMac. That size is built
into both programs, and nothing is scaled to fit another one: a bigger screen wouldn't be filled, and a smaller
one would cut the picture off.

| Old iMac | Screen | Will it work? |
| :--- | :--- | :--- |
| **Early 2003 17″ iMac G4, 1 GHz** | 1440×900 | **Yes.** The only one tested |
| Newer 17″ iMacs: Late 2003 G4 (1.25 GHz), iMac G5 | 1440×900 | Probably, and probably better: same screen, faster hardware |
| 20″ iMac G4 and G5 | 1680×1050 | **No:** wrong screen size |
| Late 2003 15″ iMac G4 (1 GHz) | 1024×768 | **Not yet:** fast enough on paper, and a smaller screen is easier to drive, but its size isn't supported |
| Older iMac G4s, 700–800 MHz (15″ and 17″) | 1024×768 or 1440×900 | **Probably too slow:** weaker graphics connection, memory and processor, and the 1 GHz model is already close to its limits. The 15″ has fewer pixels to drive, which helps |
| iMac G3, Intel iMacs | various | **No:** different processors |

All of them need Mac OS X 10.5 Leopard. [ROADMAP.md](ROADMAP.md#portability-other-imacs-and-macs) covers more
models, and what supporting other screen sizes would take.

**The computer sending the picture** has to be an Apple Silicon Mac with macOS 13 or later (14.2 to mute its
own speakers). Only one MacBook has been tested. Intel Macs, Windows and Linux don't work today.

**Where it could go next** (ideas, not started):
- **[Buffered video, such as 720p YouTube](ROADMAP.md#buffered-video-an-old-imac-as-an-airplay-style-screen-l):**
  an old iMac as a kind of AirPlay screen. Give any video feed a few seconds to buffer, forget about latency,
  and use the time to line up sound and picture. From the decoding benchmarks, 720p at 24–30 fps is probably
  within reach of the 1 GHz G4. Today's low-latency mode shows full-screen video at about 736×460.
- **[Windows and Linux senders](ROADMAP.md#windows-and-linux-senders-l):** the iMac only sees a documented UDP
  protocol, so it doesn't care what sends it. Each system would need its own screen capture, virtual display
  and sound code.

---

## Contents

- [Compatibility](#compatibility)
- [Quick start](#quick-start)
- [Hardware and network](#hardware-and-network)
- [First-time setup](#first-time-setup)
- [Using it](#using-it)
- [How it works](#how-it-works)
- [Options reference](#options-reference)
- [Diagnostics and testing](#diagnostics-and-testing)
- [Measured performance](#measured-performance)
- [Troubleshooting](#troubleshooting)
- [Repository layout](#repository-layout)
- [Privacy](#privacy)
- [Security](#security)
- [Credits and licences](#credits-and-licences)

---

## Quick start

Once [set up](#first-time-setup):

```bash
make && make deploy                 # build both sides, copy the iMac side over
open build/host/G4BridgeMenu.app    # menu-bar app: Start / Stop, status, video mode, dashboard
```

Or from a terminal:

```bash
tools/run-screen.sh                 # runs until you quit
```

**To stop:**
- **Stop Bridge** in the menu
- **Control-Option-Command-Q** on the iMac
- **Ctrl-C** in the terminal

Stopping the Mac side ends the iMac side at once. If the Mac sleeps or its screens turn off (say, the lid closes on battery), the iMac dims its picture and shows an Aqua "Lost connection to the Mac" alert; the picture comes back when the Mac wakes.

Arrange the new **"iMac G4 (G4Bridge)"** display in System Settings → Displays like any monitor.

---

## Hardware and network

| | |
| :--- | :--- |
| iMac | Early 2003 17″ iMac G4, 1 GHz G4 (7450), 1 GB RAM, GeForce4 MX 64 MB, 1440×900 |
| iMac OS | Mac OS X **10.5.9** (build 9L31b). The machine dual-boots 10.2.8, which this project doesn't touch. |
| Mac | Apple Silicon MacBook, current macOS |
| Link | **Direct Ethernet cable**: Mac `192.168.2.1` (USB Ethernet, `en8`) ↔ iMac `192.168.2.3` |

There's no router, DNS or internet for the iMac; it stays offline.

- The Mac reaches the iMac as `ssh imac`; see [Connect the two Macs](#2-connect-the-two-macs).
- Leopard has no `pkill`/`pgrep`; use `ps -axo pid,command | grep …`.

---

## First-time setup

### 1. What you need

- **On the Mac:** Apple Silicon and Xcode or its command line tools (`xcode-select --install`). macOS 14.2
  or later is best: sound with the Mac's speakers muted needs it.
- **Homebrew packages** (the GCC build looks for them in `/opt/homebrew`):
  ```bash
  brew install cmake gmp mpfr libmpc isl imagemagick pillow rsync
  ```
- **On the iMac:** Mac OS X 10.5 Leopard. It doesn't need Xcode.
- **From Apple:** the Xcode 3.1.4 disk image, `xcode314_2809_developerdvd.dmg`, from Apple's developer
  downloads (needs an Apple account). It isn't redistributable, so it isn't in this repository.
- A USB Ethernet adapter if your Mac has no port, and an Ethernet cable.

### 2. Connect the two Macs

**Addresses.** Connect the cable, then set the Ethernet interface by hand (**Configure IPv4: Manually**, no
router) on each machine:

| | IP address | Subnet mask |
| :--- | :--- | :--- |
| Mac (System Settings → Network) | `192.168.2.1` | `255.255.255.0` |
| iMac (System Preferences → Network) | `192.168.2.3` | `255.255.255.0` |

The host sends to `192.168.2.3` unless you pass `--dest IP` in `HOST_ARGS`. If your home network already
uses `192.168.2.x`, choose another range and use it throughout.

**SSH.** On the iMac, turn on **System Preferences → Sharing → Remote Login**. The scripts expect the
name `imac` and a login without a password. Leopard's OpenSSH 5.2 only accepts older RSA signatures, so on
the Mac make a key just for it:

```bash
ssh-keygen -t rsa -b 3072 -f ~/.ssh/imac_rsa
```

Add this to `~/.ssh/config`, with your account name on the iMac:

```
Host imac
    HostName 192.168.2.3
    User YOUR_IMAC_USERNAME
    IdentityFile ~/.ssh/imac_rsa
    HostKeyAlgorithms +ssh-rsa
    PubkeyAcceptedAlgorithms +ssh-rsa
    ConnectTimeout 60
    ControlMaster auto
    ControlPath ~/.ssh/cm-%r@%h:%p
    ControlPersist 4h
```

`+ssh-rsa` allows the old signatures for this host only. `ControlMaster` keeps one connection open, because
a new login can take 30 s while Leopard waits for a DNS answer that never comes.

If you give the key a passphrase, add it to your keychain with `ssh-add --apple-use-keychain ~/.ssh/imac_rsa`, so
the scripts can use it without asking.

Install the key (asks for the iMac password once), then check that it works without one:

```bash
cat ~/.ssh/imac_rsa.pub | ssh imac 'mkdir -p ~/.ssh && chmod 700 ~/.ssh && cat >> ~/.ssh/authorized_keys && chmod 600 ~/.ssh/authorized_keys'
```

```bash
ssh -o BatchMode=yes imac sw_vers
```

**Stay logged in on the iMac.** The client draws on the console user's screen, so log in there with the same
account.

**Turn off the iMac's sleep** in System Preferences → Energy Saver, for both computer and display. The bridge
doesn't count as activity, so otherwise the iMac goes to sleep in the middle of a session.

### 3. Cross toolchain (Mac → PowerPC Leopard)

`toolchain/` builds **GCC 14.3** with darwin-xtools/ld64 for `powerpc-apple-darwin9` on Apple Silicon. First
extract the 10.5 SDK from the Xcode image, following
**[toolchain/README.md](toolchain/README.md#1-extract-the-sdk)**. Then:

```bash
toolchain/build-xtools.sh           # assembler, linker, ar, ...
```

```bash
toolchain/build-gcc.sh              # downloads and builds GCC
```

All iMac binaries use:
`-mcpu=7450 -maltivec -mmacosx-version-min=10.5 -static-libgcc`.

### 4. Benchmark and demo frames

The build copies these into the app, so make them before running `make`.

```bash
bench/data/make_frames.sh           # needs ImageMagick and Pillow; writes code.argb, photo.argb
```

### 5. Code-signing identity (keeps macOS permissions across rebuilds)

```bash
tools/make-signing-cert.sh          # self-signed "G4Bridge Local Signing" in the login keychain
```

Optionally, to stop keychain prompts when signing:

```bash
security set-key-partition-list -S apple-tool:,apple:,codesign: -s -l "G4Bridge Local Signing" ~/Library/Keychains/login.keychain-db
```

This lets any program running as you sign with this key silently. Macs tie G4Bridge's Screen Recording
and Local Network permissions to this certificate, so weigh that before running it.

### 6. Build and deploy

```bash
make            # build/ppc/* (iMac) and build/host/*.app (Mac); also builds libjpeg-turbo via CMake
make deploy     # rsync the iMac binaries to imac:bridge/
```

### 7. macOS permissions for G4Bridge (asked on first run)

- **Screen & System Audio Recording**: to capture the virtual display, and only that display.
- **Local Network**: to send to the iMac.
  - Right after a rebuild, macOS sometimes refuses for a moment; the host retries for 15 s.
  - If it never connects, toggle G4Bridge off and on in Privacy & Security → Local Network.

---

## Using it

### Menu-bar app (`build/host/G4BridgeMenu.app`)

- **Status:** live fps and iMac CPU, whether video mode is on, and drift-check health. It also notices a
  bridge started from a terminal.
- **Start / Stop Bridge:** runs `tools/run-screen.sh`, so it behaves exactly like the terminal.
- **Send Mac Audio to the iMac** (takes effect at the next start).
- **Video** (takes effect at the next start):
  - Sharp (default): at most 30 pictures/s, evenly; each picture as large as the iMac can decode at the
    rate the video actually runs: ~340k pixels at 25 fps or slower (736×460 for a full screen), ~220k at
    30 fps (592×370). A 60 fps source sends every other picture, with the whole display paced to 30.
  - Smooth: 480×300 at 60 fps
  - Off: tiles only
- **Open Dashboard** (starts it if needed), **Show Logs**, and **Quit** (also stops the bridge).
- Every click and the script's output go to `build/logs/menu.log`.

### Terminal

```bash
tools/run-screen.sh [seconds]                         # without seconds: until you quit
HOST_ARGS="--video-fps 60" tools/run-screen.sh        # host options
CLIENT_ARGS="--no-cache-flush" tools/run-screen.sh    # iMac client options
```

A timed run also saves a snapshot of the iMac's screen 2 s before the end, which causes a one-refresh
hitch. Logs go to `build/logs/host.log` and `build/logs/client.log`.

### Live dashboard

```bash
python3 tools/dashboard.py          # then open http://127.0.0.1:8765
```

It reads the live logs once a second and charts the last 3 minutes:
- frames shown and repeated
- iMac CPU
- network
- iMac thread time
- video pictures
- the host's send rate

Headline tiles show video mode, moved-window copies, the frame-rate cap and the drift check. It runs on
`127.0.0.1` only.

### Text tuning

```bash
tools/tune.sh [native|gray|subpixel] [seconds]
```

This streams the test window's text specimen. Edit `tools/g4bridge.conf` while it runs and the iMac
updates within a second.

- **Native** (macOS renders at 1440×900) looks crispest and is the default.
- The 2× HiDPI modes resample a Retina render: smoother but softer, and slower.
- `display_gamma` (default **1.8**) re-encodes sRGB for the iMac's display. Its profile measures gamma
  1.8, Leopard's default; unconverted sRGB looked washed out and thin. Higher values are darker; `2.2`
  turns it off.

### Sound

The host takes **all** of the Mac's audio, except G4Bridge's own, through a Core Audio process tap
(macOS 14.2+). The tap **mutes the Mac's own speakers while the bridge runs**: it's as if the iMac were the
speaker. Stopping the bridge brings them back.
- The audio is sent uncompressed (48 kHz stereo 16-bit, ~0.19 MB/s) and played by the iMac's real-time
  audio output about 90 ms behind, to line up with the picture.
- **Permission:** the first run asks for **System Audio Recording**. It's listed under Privacy & Security
  → Screen & System Audio Recording → System Audio Recording Only.
- If the tap isn't available, the host falls back to ScreenCaptureKit audio, and then the Mac keeps playing
  too.
- The host log and dashboard show the captured level.
- `--no-audio` turns it off, on either side.
- **The Mac's volume keys and slider set the iMac's own output volume** (and mute mutes it). The host follows the
  Mac's output device volume and sends it (`PKT_VOLUME`); the iMac sets its built-in output to the same level and
  puts its own setting back when the bridge stops. Audio itself travels at full level.
- `--audio-delay MS` on the client (default 90) shifts sound against the picture.
- The menu has **Send Mac Audio to the iMac**.

### Input forwarding (off by default)

The client can capture the iMac's keyboard and mouse and send them to the Mac (`--input`), and the host
can post them as real events (`--inject`, which needs Accessibility). Both are **off by default**; read
[Security](#security) before turning on `--inject`. Normally, use the Mac's own keyboard and trackpad. The Mac's pointer is drawn
into the picture whenever `--inject` is off.

---

## How it works

```
 MacBook (host, G4Bridge.app)                          iMac G4 (client, ./client on Leopard)
 ───────────────────────────                           ─────────────────────────────────────
 CGVirtualDisplay 1440x900                             receive thread (real-time)
   └ ScreenCaptureKit (this display only)                reassembles tiles / copies / JPEG
       └ colour pipeline: sRGB → gamma 1.8 → RGB565         │
 per frame, against a model of the iMac screen:        decode thread (real-time)
   1 flow control (≤2 frames in flight)                  LZ4 tiles + copy ops into the back
   2 scroll detection → vertical copy ops                copy of tile memory (4 copies,
   3 moved windows → 2D copy ops                         lazy sync, cache flush, verify)
   4 video region → one JPEG (ImageIO)      UDP          │
   5 changed tiles → LZ4 (1/2, 1/4 if moving) ═══════► video thread (real-time)
   6 cadence: even 60/30/20 fps under load   ~1-9 MB/s   libjpeg-turbo (AltiVec) → BGRA texture
   7 rolling drift check                    ◄═══════     │
                                            feedback,  display thread (real-time, vsync)
                                            stats,       draws only changed tiles + the video
                                            verify       quad onto a preserved back buffer
```

### Host (`host/`)

- **`capture.m`:** creates the virtual display with the private `CGVirtualDisplay` API, and captures
  only that display with ScreenCaptureKit. It runs one host frame per captured frame, with the capture
  interval at 1/120 so frames never alias, and runs the test window.
- **`aa.c`:** the colour/text pipeline: optional 2× resampling, subpixel rendering and sharpening,
  display-gamma conversion, and RGB565 rounding that keeps greys neutral.
- **`host.c`:** the frame loop. It keeps a **model** of what the iMac shows, and every decision is made
  against that model:
  - **Scroll copies:** per 64-px column strip, row hashes find vertical shifts.
  - **Moved windows:** candidate vectors come from pointer deltas, last frame's vector, and a ±96 px
    search for textured tiles. A tile becomes a copy only if its pixels exactly equal the model shifted
    by that vector.
  - **Motion tiles:** tiles that changed in 3 of the last 4 frames are downscaled only when the frame's
    byte budget requires it, and are re-sent sharp once they stop.
  - **Video region:** the largest connected cluster of tiles that changed in each of the last 5 frames:
    ≥24 tiles, no scroll there in the last second, edges steady within 3 px for 6 frames (~0.18 s).
    - The picture is trimmed to the exact changing pixels and sent as one downscaled JPEG.
    - Tiles fully inside aren't sent; tiles partly inside are sent sharp.
    - It ends at once when the region is dragged, or after 5 quiet frames.
  - **Cadence:** while there's motion, frames go out on an even 60/30/20 fps grid. It steps down when the
    iMac shows under 90% of frames, and back up with backoff.
  - **Pacing and flow control:** 8872-byte datagrams (six IP fragments), paced at 90 Mbit/s, with at most
    2 frames ahead of the iMac.
  - **Shutdown:** the host exits 5 s after the iMac goes silent, and says goodbye (`PKT_BYE`) when it quits.
  - **Sleep:** while the Mac's screens are asleep (NSWorkspace notifications) the host sends `PKT_PAUSE` instead of
    frames. A pause of over 2 s in the frame loop means the Mac slept. Either way, on waking it restarts capture
    and repaints the whole screen. ScreenCaptureKit stopping the stream also restarts it.
- **`audiotap.m`:** the muted system-audio tap: a process tap read through a private aggregate device,
  removed on exit.
- **`jpeg.m`:** ImageIO JPEG encoding with colour-profile segments stripped; profiled JPEGs decoded
  3–4× slower on the G4.
- **`menubar.m`:** the menu-bar app.

### Client (`client/client.c`, one file, gcc-4.2-compatible C)

- **Tile memory is the texture:** 4 copies of 345 tile slots, each slot a 64×64 RGB565 block. They're
  exposed to the GPU as client-storage textures, so it reads them over AGP without `glTexSubImage`.
- **The GPU reads only the front copy.** The decoder writes the back copy, and finished frames wait in a
  2-deep jitter buffer, shown one per refresh.
- **Lazy sync:** a new back copy fetches only the tiles the next frame won't overwrite. Copies read from
  the previous frame directly.
- **Cache flush:** written tile memory is pushed from the G4's caches to RAM (`dcbst`) before the GPU
  may read it. Without it, stale 16-pixel runs showed up as short horizontal rows.
- **Video:** a real-time thread decodes the JPEG with **libjpeg-turbo** (AltiVec, 2.3× faster than
  Leopard's ImageIO) into triple-buffered BGRA textures. libjpeg's memory is cached between pictures.
  Each picture is drawn as one GL_LINEAR quad.
- **Display:** a real-time thread draws only changed tiles onto a preserved back buffer
  (`kCGLPFABackingStore`), then the video quad, and swaps at vsync.
- **Drift check:** each frame checksums 1/60 of the tiles (PKT_VERIFY), so every tile is checked once a
  second against the host's model.
- **Sound:** a 1 s ring buffer, placed by sample position (gaps become silence), feeds the default output
  Audio Unit on Core Audio's real-time thread.
  - The playback speed adapts within ±0.5% to the average fill, with interpolation; the two clocks differ
    slightly. No samples are dropped or repeated, since each was an audible click.
  - Running dry fades out. More than 100 ms late (a burst after a stall) catches up at once.
- **Lost connection:** on `PKT_PAUSE`, or after 3 s of silence, it dims the picture and shows a "Lost connection
  to the Mac" alert drawn with Leopard's own Appearance Manager (HITheme: caution icon, system fonts, progress bar;
  `client/alert.h`), rendered once at startup.
- **Volume:** `PKT_VOLUME` sets the iMac's built-in output volume (per channel; Leopard has no virtual master on it),
  restored at exit.
- **Shutdown:** the client exits when the host says goodbye. After 3 s of silence it dims the picture and waits
  (the Mac is probably asleep), for up to `--wait` seconds (default 3600). Control-Option-Command-Q quits.
  `tools/run-screen.sh` starts it detached (nohup), so a dropped ssh connection doesn't end it.

### Protocol (`proto/bridge_proto.h`, version 9, UDP port 47100 on the iMac / 47101 on the Mac)

| Packet | Direction | Contents |
| :--- | :--- | :--- |
| `PKT_TILES` | Mac → iMac | chunks of LZ4/raw RGB565 tiles (scale 1, 1/2, 1/4) |
| `PKT_COPY` | Mac → iMac | copy ops `{x,y,w,h,dy,dx}`, sent twice (a lost copy would corrupt until refresh) |
| `PKT_VIDEO` | Mac → iMac | slices of one JPEG for the video rectangle |
| `PKT_AUDIO` | Mac → iMac | 48 kHz stereo 16-bit PCM, positioned by sample index |
| `PKT_FRAME_END` | Mac → iMac | frame done; newest input seq; active video rectangle |
| `PKT_BYE` | Mac → iMac | the host is quitting: give the screen back (sent 3 times) |
| `PKT_PAUSE` | Mac → iMac | the Mac's screens are asleep: show the alert (twice a second) |
| `PKT_VOLUME` | Mac → iMac | the Mac's volume and mute, for the iMac's output (on change, and every second) |
| `PKT_FEEDBACK` | iMac → Mac | newest frame applied (flow control) |
| `PKT_STATS` | iMac → Mac | per-second counters |
| `PKT_VERIFY` | iMac → Mac | checksums of this frame's slice of tiles |
| `PKT_INPUT` | iMac → Mac | keyboard/mouse events (only with `--input`) |

---

## Options reference

Host (`G4Bridge.app --args …`, or `HOST_ARGS` for the scripts):

| Option | Default | Meaning |
| :--- | :--- | :--- |
| `--source screen\|demo` | demo | real capture of the virtual display, or generated frames |
| `--demo ui\|static\|video\|input\|drag\|dragvideo` | ui | demo frames (`run-m1.sh`) |
| `--test-window` | off | animated window on the virtual display: scrolling log, counter, text specimen |
| `--config FILE` | – | text settings (`tools/g4bridge.conf`), re-read on change |
| `--aa native\|gray\|subpixel`, `--ui-scale S` | native, 1 | text rendering mode |
| `--video-fps 60\|30` | 30 | 30 = sharp: ≤30 pictures/s, sized to the measured frame rate; 60 = 480×300 at 60 |
| `--video-budget PX` | 340000 | sharp mode: pixels per picture at ≤25 fps (7% fewer per fps above 25) |
| `--video-quality Q` | 0.6 | ImageIO JPEG quality (0.6 ≈ q86) |
| `--video-pixels N` | – | override the video picture budget |
| `--no-video`, `--no-moves`, `--no-copy`, `--no-scale`, `--no-flow` | – | turn off a mechanism |
| `--cadence auto\|1\|2\|3` | auto | frame-rate lock while moving: 60/30/20 fps |
| `--rate MBIT`, `--dgram BYTES`, `--inflight N`, `--trickle N` | 90, 8872, 2, 6 | pacing, datagram size, frames in flight, idle refresh tiles per frame |
| `--no-audio`, `--audio-tone` | – | don't send sound; send a quiet 440 Hz test tone instead of the Mac's audio |
| `--seconds N` | 0 | stop after N seconds (0 = run until the iMac quits) |
| `--inject` | off | post iMac input as real Mac events (Accessibility) |
| `--hz`, `--fps`, `--dest IP`, `--data DIR` | | advanced |
| `--video-debug`, `--dump-frame N --dump-path P` | | debug output (the dump writes a frame to disk; debug only) |

Client (`./client …` on the iMac, or `CLIENT_ARGS`):

| Option | Meaning |
| :--- | :--- |
| `--seconds N`, `--snapshot SECS PATH`, `--snapshots N` | timed runs; screen snapshots (PPM) |
| `--no-jitter-buffer` | show frames as soon as they're ready |
| `--no-lazy-sync`, `--no-cache-flush`, `--no-verify` | turn off a mechanism, for comparison |
| `--video-565` | decode video to RGB565, which needs the bundled libjpeg-turbo patch (slower: no SIMD) |
| `--decoder-prio rt\|N`, `--display-normal`, `--decoder-budget MS` | thread priorities (real-time is the default) |
| `--no-audio`, `--audio-delay MS` | no sound; audio buffer/delay (default 90 ms) |
| `--input` | capture the iMac's keyboard and mouse (off by default) |

`tools/g4bridge.conf` keys:
- `display_gamma`
- `sharpen`
- `dither` (looks bad with motion)
- `subpixel`, `bgr`, `gamma` (2× modes only)

---

## Diagnostics and testing

- **Per-second logs:**
  - The client prints judder (new frames, repeated refreshes, skipped frames), a histogram of how many
    refreshes each frame stayed up, video decode/shown counts, thread CPU, buffer syncs and CPU.
  - The host prints fps, tiles per frame and their scales, copy ops, moved-window tiles, video size,
    flow wait, cadence and verify results.
- **Demo runs:**
  ```bash
  tools/run-m1.sh video|drag|dragvideo|ui SECS
  ```
  - `video`: full-screen video with grain
  - `drag`: a dragged window, fast then 1 px/frame, which must never become video
  - `dragvideo`: a video window held still, then dragged
- **Scrolling test:**
  ```bash
  HOST_ARGS="--test-window --config $PWD/tools/g4bridge.conf" tools/run-screen.sh 20
  ```
- **Benchmarks** on the iMac (`bench/`, results in **[bench/RESULTS.md](bench/RESULTS.md)**):

  | Benchmark | What it measures |
  | :--- | :--- |
  | `cpubench` | memory, LZ4, colour conversion |
  | `glbench` | texture paths |
  | `netbench` | UDP loss, jitter |
  | `jpegbench [-t]` | ImageIO vs libjpeg-turbo, RGB565 colour check |
  | `rectbench` | video pipeline |
  | `gammaq` | the iMac display's gamma/profile |

  **Stop the bridge before benchmarking**; the client's real-time threads skew the numbers.
- **History and every measurement behind each design decision:** [PLAN.md](PLAN.md).

---

## Measured performance

| Scenario | iMac result |
| :--- | :--- |
| Scrolling test window | ~60 new frames/s, 0 repeats in most seconds, 0 drift mismatches |
| Full-screen video (demo) | 480×300 JPEG at 60 fps, perfect in ~43 of 45 s, ~64% CPU, ~22 KB/frame |
| Dragged window (demo) | ~4,400 tiles/s copied instead of re-sent, steady 60 fps |
| Input-to-screen (echo mode) | ~35 ms |
| Link | 11.86 MB/s, 0% loss at 20–95 Mbit/s (`SO_RCVBUF` 3.5 MB) |
| G4 memory | `memcpy` 317 MB/s: the binding limit, so the design minimises passes over memory |

---

## Troubleshooting

| Symptom | Cause / fix |
| :--- | :--- |
| `sendto: No route to host` at start | Local Network permission. After a rebuild it clears in a few seconds; otherwise toggle G4Bridge in Privacy & Security → Local Network. |
| `No route to host` mid-session | The link dropped: USB Ethernet adapter reset, cable, or iMac network sleep. Both sides exit by themselves. |
| The iMac goes to sleep mid-session | Known issue: the bridge doesn't count as user activity on the iMac. Turn off computer and display sleep in its Energy Saver settings. |
| `screen capture not available` | Allow G4Bridge under Screen & System Audio Recording. |
| `could not create virtual display` | Transient after rapid restarts; the host retries. |
| Whole display at half speed | The Mac captured only ~30–40 fps (a Mac-side slowdown). Check "new captures" in the host log. |
| Runs die when the Mac sleeps | The scripts run `caffeinate`; run without them and sleep kills the stream. |
| Bridge ends when the lid closes | On **battery** macOS always sleeps on lid close: the iMac dims and waits, and the picture returns when you open the lid. On the **power adapter** the Mac keeps running lid-closed with the iMac as its screen: macOS counts the bridge's virtual display as an external display (verified 2026-11-25). You then need a USB or Bluetooth keyboard and mouse on the Mac. |
| `Port 8765 is busy` | A dashboard is already running. Open http://127.0.0.1:8765. |
| Text too thin/heavy | Adjust `display_gamma` in `tools/g4bridge.conf` while running `tools/tune.sh`. |
| iMac stuck on a dimmed picture | The Mac is asleep or the host died without saying goodbye. Wake the Mac, or press Control-Option-Command-Q. |

---

## Repository layout

```
client/client.c        iMac client (Leopard, ppc)
host/                  Mac host: host.c (frame loop), capture.m (virtual display + capture),
                       aa.c (colour/text pipeline), jpeg.m (video encoding), menubar.m (menu app),
                       bundle/ (Info.plists)
proto/bridge_proto.h   wire protocol (v9)
tools/                 run-screen.sh, run-m1.sh, tune.sh, g4bridge.conf, dashboard.py/.html,
                       make-signing-cert.sh, network scripts
bench/                 iMac and Mac benchmarks, RESULTS.md, data/ (generated frames)
toolchain/             cross-toolchain build scripts, patches, CMake toolchain file
third_party/           lz4, libjpeg-turbo 3.2.1 (small local patch: G4BRIDGE-PATCHES.md)
LICENSE, THIRD_PARTY_NOTICES.md   MIT, and the licences of bundled code
PLAN.md                development log: milestones, measurements and reasoning
ROADMAP.md             room for improvement, prioritised
project_goals_architecture_summary.md   the original brief
```

`build/` (outputs and logs), the toolchain build, the SDK and the Xcode image aren't in git.

---

## Privacy

- Only the virtual display is captured: the capture filter names that one display.
- Frames exist in memory only, apart from the explicit debug options (`--dump-frame`, and client
  snapshots in timed runs).
- The iMac is LAN-only and never touches the internet.
- The dashboard listens on `127.0.0.1` only.

---

## Security

The protocol is built for two machines joined by one cable, and trusts everything on it.

- **No encryption:** the picture and the Mac's sound cross the wire in the clear.
- **No authentication:** both sides accept packets from any sender on UDP ports 47100 (iMac) and 47101
  (Mac), on every network interface. Anyone who can reach those ports could draw on the iMac or disturb a
  session.
- **`--inject` is the risky one.** It posts received input packets as real keyboard and mouse events, so
  anyone who can reach port 47101 could then control the Mac. Use it only while the Mac is on no other
  network.
- Leopard has had no security updates for many years. Keep the iMac off the internet.

---

## Credits and licences

G4 Bridge is under the **MIT licence** ([LICENSE](LICENSE)). Bundled code and the toolchain patches keep
their own licences, listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

- **LZ4** (Yann Collet), BSD 2-clause: `third_party/lz4`.
- **libjpeg-turbo** 3.2.1: IJG licence + modified BSD (`third_party/libjpeg-turbo/LICENSE.md`). It has
  one local patch for native RGB565 byte order, described in `G4BRIDGE-PATCHES.md`.
- **darwin-xtools** (Iain Sandoe et al.) and **GCC** build the toolchain; see `toolchain/README.md`.
- Apple's Mac OS X 10.5 SDK and Xcode 3.1.4 are Apple's and aren't included.
