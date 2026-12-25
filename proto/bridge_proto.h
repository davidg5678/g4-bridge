/* Wire protocol between the Mac host (sender) and the iMac G4 client (receiver).
 *
 * Transport: UDP over the direct Ethernet link, datagrams up to MAX_DATAGRAM bytes.
 * Every multi-byte field is big-endian (network order), which is also the G4's native order.
 *
 * Screen: FB_W x FB_H, divided into TILE x TILE tiles (edge tiles extend past the screen).
 * Pixels: RGB565 as big-endian 16-bit values (native on the G4; GL_UNSIGNED_SHORT_5_6_5).
 *
 * A tile is sent at a scale s = 0, 1 or 2 (full, 1/2, 1/4 resolution). Its pixel stream
 * is a square block of (TILE >> s) rows of (TILE >> s) pixels, top to bottom, covering
 * the whole 64x64 tile area; areas beyond the screen edge are zero. The client upscales
 * s > 0 tiles on the GPU. Full-resolution tiles therefore have the same layout on the
 * wire, in client memory and in the texture.
 *
 * Host -> client datagrams (port BRIDGE_PORT_CLIENT on the iMac), all for frame `frame`:
 *   PKT_COPY:      PktHdr (n_chunks = op count) + CopyOp[]. Sent first in a frame, twice
 *                  (the client applies each frame's copies once). Each op moves the
 *                  destination rectangle's content from `dy` rows above it (dy > 0
 *                  scrolls content down; dy < 0 up). x and w are multiples of TILE (w may
 *                  stop at FB_W), and source and destination lie within the screen.
 *   PKT_TILES:     PktHdr + n_chunks x (ChunkHdr + payload). A chunk is a slice of one
 *                  tile's encoded stream. Tiles of a frame are applied after its copies.
 *   PKT_FRAME_END: PktHdr + FrameEnd: the newest input event this frame reflects, so
 *                  the client can time input-to-screen latency.
 *
 * Client -> host datagrams (port BRIDGE_PORT_HOST on the Mac):
 *   PKT_FEEDBACK:  PktHdr + Feedback, whenever the client finishes applying a frame
 *                  (all its copies and tiles decoded). The host keeps only a couple of
 *                  frames in flight beyond `applied_frame`, so it slows down instead of
 *                  overrunning the G4.
 *   PKT_STATS:     PktHdr + ClientStats, about once per second.
 *   PKT_VERIFY:    tile checksums for drift detection (see below).
 *   PKT_INPUT:     PktHdr + n_chunks x InputEvent: keyboard and mouse from the iMac,
 *                  sent as each event happens. Each datagram repeats the last few events
 *                  (the host skips seq numbers it has seen), so a lost datagram doesn't
 *                  lose a key-up and leave a key stuck.
 *
 * Loss handling: a tile whose chunks don't all arrive is dropped; a lost copy op leaves
 * the client's picture wrong. Either way the host's trickle refresh re-sends a few
 * unchanged tiles every frame, so damage heals within about a second.
 */
#ifndef BRIDGE_PROTO_H
#define BRIDGE_PROTO_H

#include <stdint.h>

#define BRIDGE_MAGIC        0x4734u   /* "G4" */
#define BRIDGE_VERSION      9         /* 9: PKT_BYE; 8: PKT_AUDIO; 7: 2D copies (dx); 6: PKT_VIDEO; 5: rolling verify; 4: input; 3: copies */
#define BRIDGE_PORT_CLIENT  47100
#define BRIDGE_PORT_HOST    47101

#define FB_W   1440
#define FB_H   900
#define TILE   64
#define TILES_X ((FB_W + TILE - 1) / TILE)   /* 23 */
#define TILES_Y ((FB_H + TILE - 1) / TILE)   /* 15 */
#define N_TILES (TILES_X * TILES_Y)          /* 345 */
#define TILE_MAX_BYTES (TILE * TILE * 2)     /* raw full-resolution tile */
#define MAX_SCALE 2

/* Datagrams larger than one Ethernet frame are IP-fragmented by the sender's kernel and
   reassembled by the iMac's. Receive cost on the G4 is mostly per datagram, not per frame:
   at 11 MB/s it measured 90% CPU with 1472-byte datagrams vs 52% with 8832 (bench/RESULTS.md).
   8872 = six full fragments (6 x 1480 IP payload - 8 UDP header); a raw tile fits in one. */
#define MAX_DATAGRAM 8872

enum { PKT_TILES = 1, PKT_FRAME_END = 2, PKT_STATS = 3, PKT_COPY = 4, PKT_FEEDBACK = 5, PKT_INPUT = 6,
       PKT_VERIFY = 7, PKT_VIDEO = 8, PKT_AUDIO = 9, PKT_BYE = 10, PKT_VOLUME = 11, PKT_PAUSE = 12 };
/* PKT_PAUSE (host -> client, PktHdr only, twice a second): the Mac is awake but its screens
   are asleep (lid closed on battery), so no frames come. The client shows its alert, as for
   silence, until the next PKT_FRAME_END. */
/* PKT_VOLUME (host -> client, PktHdr + VolumeMsg, on every change and once a second): the Mac's
   output volume and mute, so its volume keys set the iMac's own output volume. The client puts
   the iMac's volume back when it quits. */
typedef struct __attribute__((packed)) {
    uint16_t volume;     /* 0..10000 = the Mac's volume slider, 0..100% */
    uint8_t  mute;
    uint8_t  pad;
} VolumeMsg;
/* PKT_BYE (host -> client, PktHdr only, sent 3 times): the host is quitting, give the screen
   back. Silence alone no longer means that: the Mac may be asleep (lid closed on battery), so
   the client dims the picture and waits for it to come back. */
/* PKT_VERIFY (client -> host, every frame): PktHdr (frame = the frame just applied,
   n_chunks = count) + count VerifyEntry: the FNV-1a checksum of one 64x64 tile slot and its
   scale, for the tiles with idx % VERIFY_EVERY == frame % VERIFY_EVERY. So every tile is
   checked once per VERIFY_EVERY frames, ~6 tiles (48 KB read) per frame; checksumming all
   345 at once (2.8 MB) made the iMac miss a refresh every time. The host compares with its
   model of the client screen for that frame, which catches the two screens drifting apart. */
#define VERIFY_EVERY 60
/* What the client shows before any data: a dark checkerboard of tiles (padding beyond the
   screen edge stays 0). The host's model starts the same, so a tile that is black on the
   Mac from the start is still sent. */
static inline uint16_t start_color(int tile) { return ((tile % TILES_X) ^ (tile / TILES_X)) & 1 ? 0x2104 : 0x1082; }
#define VERIFY_MAX ((N_TILES + VERIFY_EVERY - 1) / VERIFY_EVERY)
typedef struct __attribute__((packed)) {
    uint16_t idx;
    uint32_t crc;
    uint8_t  scale;
} VerifyEntry;
static inline uint32_t tile_checksum(const uint8_t *p, int n) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* InputEvent.type */
enum { IN_MOUSE_MOVE = 1, IN_MOUSE_DOWN = 2, IN_MOUSE_UP = 3, IN_SCROLL = 4,
       IN_KEY_DOWN = 5, IN_KEY_UP = 6, IN_FLAGS = 7 };
#define INPUT_REDUNDANCY 4     /* events repeated per PKT_INPUT datagram */

/* ChunkHdr.codec: low nibble = encoding, high nibble = scale (0..MAX_SCALE). */
enum { CODEC_RAW565 = 0, CODEC_LZ4_565 = 1 };
#define CODEC_MAKE(enc, scale) ((uint8_t)(((scale) << 4) | (enc)))
#define CODEC_ENC(c)   ((c) & 0x0F)
#define CODEC_SCALE(c) ((c) >> 4)

#pragma pack(push, 1)
typedef struct {
    uint16_t magic;      /* BRIDGE_MAGIC */
    uint8_t  version;    /* BRIDGE_VERSION */
    uint8_t  type;       /* PKT_* */
    uint32_t frame;      /* host frame counter */
    uint16_t seq;        /* datagram index within the frame */
    uint16_t n_chunks;   /* PKT_TILES: chunks; PKT_COPY: ops; PKT_FRAME_END: datagrams this frame */
} PktHdr;                /* 12 bytes */

typedef struct {
    uint8_t  tx, ty;     /* tile column, row */
    uint8_t  codec;      /* CODEC_MAKE(enc, scale) */
    uint8_t  reserved;
    uint16_t total_len;  /* encoded size of the whole tile */
    uint16_t offset;     /* where this slice starts in the encoded stream */
    uint16_t len;        /* bytes of payload following this header */
} ChunkHdr;              /* 10 bytes */

typedef struct {
    uint16_t x, y, w, h; /* destination rectangle (x is a multiple of TILE) */
    int16_t  dy;         /* source = destination shifted up by dy rows (y - dy) ... */
    int16_t  dx;         /* ... and left by dx columns (x - dx): scrolls have dx = 0, moved windows any */
} CopyOp;                /* 12 bytes. Applied in order; rows are processed so that a source row is
                            read before the op overwrites it (bottom-up when dy > 0). With dx = 0,
                            whole 64-px tile rows are moved (padding included); otherwise exactly w. */
#define MAX_COPY_OPS 64

typedef struct {
    uint32_t input_seq;          /* newest InputEvent.seq whose effect is in this frame (0 = none) */
    uint16_t vx, vy, vw, vh;     /* active video rectangle (PKT_VIDEO), vw = 0 when none */
} FrameEnd;

/* PKT_VIDEO: a region that keeps moving (a playing video) is sent as one downscaled JPEG per
   frame instead of tiles; the iMac decodes it and the GPU scales it up over the rectangle.
   PktHdr (n_chunks = 1) + VideoHdr + len bytes of the JPEG starting at offset. The
   rectangle is pixel-exact. Tiles entirely inside it aren't sent while it's active; tiles
   partly inside are sent (sharp) when their outside part changes, and the client redraws
   the picture over them. Each FrameEnd names the active rectangle; when it stops, the last
   picture stays on screen until the host re-sends those tiles sharp. */
#define VIDEO_RECT_MAX ((FB_W + 1) * (FB_H + 1))
typedef struct {
    uint16_t x, y, w, h;         /* screen rectangle (tile-aligned, clipped to the screen) */
    uint16_t jw, jh;             /* JPEG size (the rectangle downscaled) */
    uint32_t total_len;          /* JPEG bytes in all */
    uint32_t offset;             /* where this slice starts */
    uint16_t len;                /* bytes following this header */
} VideoHdr;                      /* 22 bytes */
#define VIDEO_MAX_BYTES (512 * 1024)
/* Does the slice lie inside the JPEG? (Fields in host byte order.) Written without offset + len,
   which could wrap around 32 bits and let a bad packet through. */
static inline int video_slice_ok(const VideoHdr *v) {
    return v->len <= v->total_len && v->offset <= v->total_len - v->len;
}

/* PKT_AUDIO: the Mac's system audio, uncompressed (48 kHz stereo 16-bit = 0.19 MB/s, under 2%
   of the link). PktHdr (frame = the video frame being built, n_chunks = 1) + AudioHdr + frames
   x channels big-endian int16 samples, interleaved. pos counts sample frames since the stream
   started, so the iMac can place each packet, fill gaps with silence, and keep its own clock. */
typedef struct {
    uint32_t pos;                /* index of the first sample frame */
    uint16_t frames;             /* sample frames in this packet */
    uint8_t  channels;           /* 2 */
    uint8_t  rate_khz;           /* 48 = 48000 Hz, 44 = 44100 Hz (the Mac's output rate) */
} AudioHdr;                      /* 8 bytes */
#define AUDIO_RATE 48000
#define AUDIO_MAX_FRAMES 1024    /* per packet: 4 KB at stereo 16-bit */
#define VIDEO_MAX_W FB_W
#define VIDEO_MAX_H FB_H

typedef struct {
    uint32_t seq;                /* increasing from 1 */
    uint32_t time_us;            /* client clock, for latency measurement (wraps) */
    uint8_t  type;               /* IN_* */
    uint8_t  button;             /* mouse: 0 left, 1 right, 2 other */
    uint16_t keycode;            /* Mac virtual key code (same on 10.5 and today) */
    int16_t  x, y;               /* mouse position in screen pixels; IN_SCROLL: dx, dy lines */
    uint32_t flags;              /* CGEventFlags (modifier state) */
} InputEvent;                    /* 20 bytes */

typedef struct {
    uint32_t applied_frame;      /* newest frame fully applied (copies + tiles decoded) */
    uint16_t queue_depth;        /* tiles waiting for the decoder */
    uint16_t pool_free;          /* free tile buffers */
    uint32_t tiles_dropped;      /* total so far */
} Feedback;

typedef struct {
    uint32_t frames_presented;   /* totals since the client started */
    uint32_t tiles_applied;
    uint32_t tiles_dropped;      /* incomplete or failed to decode */
    uint32_t packets;
    uint32_t bad_packets;
    uint32_t bytes;
    uint32_t last_frame;         /* newest host frame number seen */
    uint32_t decode_us_per_s;    /* time spent in LZ4 over the last second */
    uint32_t upload_us_per_s;    /* time spent uploading textures over the last second */
} ClientStats;
#pragma pack(pop)

#endif
