# Project Goals: Low-Latency External Display & Input Forwarding for iMac G4

## 1. Core Objective
Transform an **Early 2003 17-inch 1.0 GHz iMac G4** into a responsive, low-latency external secondary display—complete with bidirectional mouse and keyboard input forwarding—driven by a **modern MacBook** over a direct Ethernet connection, without sacrificing the working PowerPC machine inside.

---

## 2. Target Hardware & Bottleneck Profile

| Component | Specification | Architectural Implication |
| :--- | :--- | :--- |
| **Display Panel** | 17-inch LCD (`1440 × 900` native) | 1,296,000 pixels per frame; requires dirty-tile diffing and adaptive scaling to stay within wire limits. |
| **CPU & Bus** | 1.0 GHz PowerPC G4 + AltiVec, 133 MHz DDR FSB | No hardware H.264/HEVC decode; must rely on lightweight spatial/delta compression and AltiVec SIMD pixel unpacking. |
| **GPU & VRAM** | NVIDIA GeForce4 MX (64 MB VRAM, AGP 4X) | Supports hardware OpenGL texture sub-uploads (`glTexSubImage2D`), `GL_APPLE_client_storage` DMA, and `GL_LINEAR` bilinear upscaling. |
| **Network Link** | Direct 100BASE-TX Ethernet (~11.8 MB/s ceiling) | Sub-millisecond link latency, but strict ~11.8 MB/s bandwidth ceiling is the primary bottleneck for full-motion frames. |
| **Input Ports** | USB 1.1 (12 Mbps) | Adequate for keyboard and 125 Hz mouse polling; low bandwidth required for input forwarding packets. |

---

## 3. Primary Technical Goals

### A. Visual Responsiveness & Frame Rate
* **Static & Light UI (Code, Terminals, Chat, Docs):** Maintain a consistent **60 fps** at native `1440 × 900` resolution with **10–15 ms** glass-to-glass latency.
* **Scrolling & Window Movement:** Achieve **45–60 fps** by detecting screen shifts (`CopyRect`) and only transmitting newly exposed edge regions rather than full frames.
* **Full-Motion Video & Heavy Animation:** Sustain **30–60 fps** smoothly by dynamically downscaling high-motion tiles on the host and upscaling them in hardware on the iMac G4's GeForce4 MX GPU.

### B. Custom Non-VNC Streaming Pipeline
1. **Modern MacBook Host (Sender):**
   * Capture a virtual display (`1440 × 900`) using `ScreenCaptureKit`.
   * Convert color space to **12-bit `YCbCr 4:2:0`** (or 16-bit `RGB565`) to cut raw payload size immediately.
   * Divide frames into macro-tiles (e.g., `64 × 64`), diff against previous frames, detect scroll/copy regions, and apply **adaptive per-tile downscaling** (`1.0×`, `0.5×`, `0.25×`) whenever per-frame byte volume approaches the 100 Mbps Ethernet ceiling.
   * Compress dirty tiles with **LZ4** and pack into MTU-sized (**≤ 1,472 bytes**) raw **UDP** datagrams to eliminate TCP head-of-line blocking.
2. **iMac G4 Client (Receiver):**
   * Receive UDP packets on a dedicated high-priority POSIX thread into a pre-allocated ring buffer.
   * Use **AltiVec SIMD** routines to unpack LZ4-decompressed tiles and convert `YCbCr 4:2:0` into native GPU texture formats (`GL_UNSIGNED_SHORT_5_6_5` or `GL_BGRA`).
   * Push dirty tiles into VRAM via `glTexSubImage2D` with `GL_APPLE_client_storage` enabled, letting the GeForce4 MX composite and bilinearly upscale (`GL_LINEAR`) any downscaled video tiles to `1440 × 900` at 60 Hz.

### C. Low-Latency Bidirectional Input Forwarding
* Capture local keyboard, mouse movement, button clicks, and scroll wheel events on the iMac G4.
* Transmit compact input datagrams over the same direct Ethernet link to the modern MacBook.
* Inject events on the MacBook via `CGEvent` (or a virtual HID path) with **< 5 ms** input round-trip feel.

---

## 4. Phased Implementation Milestones
1. **Milestone 1 — Wire Protocol & Minimal Framebuffer Stream:** Define the binary UDP tile/packet header and get basic dirty-tile rendering working from the MacBook to an OpenGL window on the iMac G4.
2. **Milestone 2 — AltiVec & AGP Fast Path:** Integrate `YCbCr 4:2:0` → RGB AltiVec conversion, LZ4 decompression, and `GL_APPLE_client_storage` texture sub-uploads.
3. **Milestone 3 — Adaptive Resolution & Scroll Optimization:** Add per-tile dynamic downscaling (`0.5×` / `0.25×`) and `CopyRect` motion detection on the MacBook to keep video and scrolling at 30–60 fps.
4. **Milestone 4 — Input Forwarding:** Implement UDP input capture on the iMac G4 and event injection on the MacBook.
5. **Milestone 5 — Future Expansion (Optional):** Evaluate non-IP FireWire 400 (`IOFireWireLib`) transport if higher raw bus throughput is desired later.