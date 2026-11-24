/* Wire protocol between the Mac host (sender) and the iMac G4 client (receiver).
 *
 * Transport: UDP over the direct Ethernet link, datagrams up to MAX_DATAGRAM bytes. Every multi-byte field is big-endian
 * (network order), which is also the G4's native order.
 *
 * Screen: FB_W x FB_H, divided into TILE x TILE tiles (the last row is shorter).
 * Pixels: RGB565, stored as big-endian 16-bit values (native on the G4, uploaded with
 * GL_RGB + GL_UNSIGNED_SHORT_5_6_5). A tile's pixel stream is always a full TILE x TILE
 * block: 64 rows of 64 pixels (128 bytes), top to bottom. Tiles on the right and bottom
 * edges are padded with zero pixels beyond the screen, so every tile has the same layout
 * and the client can use its tile memory directly as texture memory.
 *
 * Host -> client datagrams (port BRIDGE_PORT_CLIENT on the iMac):
 *   PKT_TILES:     PktHdr, then n_chunks x (ChunkHdr + payload bytes). A chunk is a
 *                  slice [offset, offset+len) of one tile's encoded stream (total_len
 *                  bytes). Small tiles fit whole in one chunk; big ones span datagrams.
 *   PKT_FRAME_END: PktHdr only. All tiles of `frame` have been sent; present now.
 *
 * Client -> host datagrams (port BRIDGE_PORT_HOST on the Mac):
 *   PKT_STATS:     PktHdr + ClientStats, about once per second. Also tells the host the
 *                  client is alive.
 *
 * Loss handling: none per packet. A tile whose chunks don't all arrive is dropped; the
 * host re-sends a few unchanged tiles every frame ("trickle refresh"), so any damage
 * heals within about a second.
 */
#ifndef BRIDGE_PROTO_H
#define BRIDGE_PROTO_H

#include <stdint.h>

#define BRIDGE_MAGIC        0x4734u   /* "G4" */
#define BRIDGE_VERSION      2   /* 2: tiles always padded to 64x64 */
#define BRIDGE_PORT_CLIENT  47100
#define BRIDGE_PORT_HOST    47101

#define FB_W   1440
#define FB_H   900
#define TILE   64
#define TILES_X ((FB_W + TILE - 1) / TILE)   /* 23 */
#define TILES_Y ((FB_H + TILE - 1) / TILE)   /* 15 */
#define N_TILES (TILES_X * TILES_Y)          /* 345 */
#define TILE_MAX_BYTES (TILE * TILE * 2)     /* raw RGB565 tile */

/* Datagrams larger than one Ethernet frame are IP-fragmented by the sender's kernel and
   reassembled by the iMac's. Receive cost on the G4 is mostly per datagram, not per frame:
   at 11 MB/s it measured 90% CPU with 1472-byte datagrams vs 52% with 8832 (bench/RESULTS.md).
   8872 = six full fragments (6 x 1480 IP payload - 8 UDP header); a raw tile fits in one. */
#define MAX_DATAGRAM 8872

enum { PKT_TILES = 1, PKT_FRAME_END = 2, PKT_STATS = 3 };
enum { CODEC_RAW565 = 0, CODEC_LZ4_565 = 1 };

#pragma pack(push, 1)
typedef struct {
    uint16_t magic;      /* BRIDGE_MAGIC */
    uint8_t  version;    /* BRIDGE_VERSION */
    uint8_t  type;       /* PKT_* */
    uint32_t frame;      /* host frame counter */
    uint16_t seq;        /* datagram index within the frame */
    uint16_t n_chunks;   /* PKT_TILES: chunks that follow; PKT_FRAME_END: datagrams sent this frame */
} PktHdr;                /* 12 bytes */

typedef struct {
    uint8_t  tx, ty;     /* tile column, row */
    uint8_t  codec;      /* CODEC_* */
    uint8_t  reserved;
    uint16_t total_len;  /* encoded size of the whole tile */
    uint16_t offset;     /* where this slice starts in the encoded stream */
    uint16_t len;        /* bytes of payload following this header */
} ChunkHdr;              /* 10 bytes */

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
