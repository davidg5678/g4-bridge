/* iMac G4 display-bridge client.
 *
 *   client [--input] [--no-jitter-buffer] [--seconds N] [--wait SECS] [--snapshot SECS PATH] [--snapshots N]
 *          [--decoder-prio rt|N] [--display-normal] [--no-lazy-sync] [--no-verify]
 *   (--snapshots N: N consecutive frames PATH, PATH.1, ...; --input: forward the iMac's
 *    keyboard and mouse to the host, off by default)
 *
 * Threads:
 * - Receive (real-time, big socket buffer): reassembles tile chunks into buffers from a
 *   pool and queues, in arrival order: copy ops, completed tiles (by pointer) and
 *   end-of-frame markers. It does no decoding.
 * - Decode (real-time, ~6 ms per 16.7 ms frame): applies the queue in order into the
 *   BACK copy of tile memory. Copy ops move rows; full-resolution tiles decode straight
 *   into their slot; 1/2 and 1/4 tiles decode into the slot's top-left corner and the GPU
 *   scales them up. At each end-of-frame marker it sends PKT_FEEDBACK, queues the finished
 *   copy for the display, and brings a free copy up to date to write the next frame into.
 *   Four copies: the GPU reads the FRONT copy over AGP while it draws, and nothing ever
 *   writes memory the GPU may be reading, so a half-applied frame (scattered stale rows on
 *   moving edges, torn tiles) can't be drawn. The decoder never waits for the display (with
 *   two copies it idled ~half the time), and up to two finished frames form a jitter buffer
 *   so the display can show exactly one per refresh.
 * - Main/display (real-time; --display-normal): full-screen CGL on the captured display,
 *   synced to vblank. Real-time decoder + display (with lazy sync and the rolling verify
 *   keeping memory traffic down) gave ~60 new frames and 0 repeats per second when scrolling;
 *   at normal priority other iMac processes held the decoder off ~40 ms at a time. The tile slots
 *   ARE the textures: 12 "atlas" textures of 31 tiles each use client storage +
 *   GL_STORAGE_SHARED_APPLE, so the GPU reads tile memory over AGP when drawing. No
 *   glTexSubImage, so no copy and no waiting for the GPU (the glTexSubImage path, in git
 *   history before Milestone 3, blocked ~13 ms on some frames). Drawn as 345 quads.
 * - Input (only with --input; event tap, real-time): intercepts the iMac's keyboard and mouse at the session
 *   level, swallows them so local apps (Finder, iTunes) don't react, and sends PKT_INPUT
 *   to the host. The local cursor stays visible for zero-latency pointer feedback. Each
 *   frame end names the newest input it reflects, so the display thread can time
 *   input-to-screen latency on the iMac's own clock.
 * Control-Option-Command-Q quits, as do SIGINT/SIGTERM and --seconds.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <ApplicationServices/ApplicationServices.h>
#include <AudioToolbox/AudioToolbox.h>
#include <AudioUnit/AudioUnit.h>
#include <CoreServices/CoreServices.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include "bridge_proto.h"
#include "lz4.h"
#include "turbojpeg.h"
#include <setjmp.h>
#include "jpeglib.h"
#include "jerror.h"
#include "jmemsys.h"
#include "alert.h"

#define RECT GL_TEXTURE_RECTANGLE_EXT
#define KEY_Q 12
#define KEY_COMMAND 55
#define KEY_OPTION 58
#define KEY_CONTROL 59

/* Tile slots are always TILE x TILE (edge tiles padded, protocol v2). */
#define ATLAS_TILES 31                               /* 31 x 64 = 1984 <= max rect size 2046 */
#define N_ATLAS ((N_TILES + ATLAS_TILES - 1) / ATLAS_TILES)   /* 12 */
#define N_SLOTS (N_ATLAS * ATLAS_TILES)

static inline int tile_w(int i) { int x0 = (i % TILES_X) * TILE; return FB_W - x0 < TILE ? FB_W - x0 : TILE; }
static inline int tile_h(int i) { int y0 = (i / TILES_X) * TILE; return FB_H - y0 < TILE ? FB_H - y0 : TILE; }

/* ---------------- shared state ---------------- */
/* Tile-major framebuffer, three copies: tile i is a contiguous 64x64 block (LZ4's output
   layout, so tiles decode in place) and the memory is also the texture memory. The display
   draws from tiles_mem[front]; the decoder writes tiles_mem[back]; finished frames wait in a
   FIFO (the jitter buffer) until the display shows them, one per refresh. */
#define NBUFS 4                                      /* front + up to 2 queued + back */
#define MAX_QUEUED 2
static uint16_t *tiles_mem[NBUFS];
static volatile int front = 0;                       /* protected by flip_lock */
static int queue[NBUFS], qn;                         /* finished copies, oldest first (flip_lock) */
static double qtime[NBUFS];                          /* when each was finished */
static int jitter_buffer = 1;
static int lazy_sync = 1;                            /* --no-lazy-sync: copy whole tiles eagerly */
static int verify = 1;                               /* --no-verify: send no PKT_VERIFY checksums */
static int decoder_prio = 100;                       /* 100 = real-time (default), or a precedence (--decoder-prio 0) */
static int display_rt = 1;                           /* display thread real-time (--display-normal turns off) */
static double decoder_comp_us = 5000;                /* decoder's declared real-time budget per frame period */
/* Memory-bus courtesy: while the GPU fetches tile textures over AGP for a draw, the decoder
   holds off its memcpy-heavy work (copies, buffer sync, tile decode), so the draw finishes
   before vblank. The G4's ~300 MB/s bus was saturated: ~5 MB per scrolling frame. */
static int back = 1;                                 /* decoder only */
#define TILE_SLOT(b, i) (tiles_mem[b] + (size_t)(i) * TILE * TILE)
static volatile int running = 1;
static void volume_apply(float v, int mute);
static uint8_t *alert_px;
static const char *snap_path; static double snap_at; static int snap_count = 1, snap_done;
static void take_snapshot(void) {             /* what's in the back buffer, as a PPM */
    static uint8_t px[FB_W * FB_H * 3];
    glReadPixels(0, 0, FB_W, FB_H, GL_RGB, GL_UNSIGNED_BYTE, px);
    char name[512];
    if (snap_done) snprintf(name, sizeof name, "%s.%d", snap_path, snap_done); else snprintf(name, sizeof name, "%s", snap_path);
    FILE *f = fopen(name, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", FB_W, FB_H);
        for (int y = FB_H - 1; y >= 0; y--) fwrite(px + y * FB_W * 3, 1, FB_W * 3, f);
        fclose(f); printf("snapshot written to %s\n", name); fflush(stdout);
    }
    if (++snap_done >= snap_count) snap_path = NULL;
}                   /* the "lost connection" alert, rendered at startup */
static volatile int host_quiet;              /* nothing from the host for 3 s: picture dimmed, waiting */
static double wait_limit_s = 3600;           /* --wait: give up after this long without the host */

static struct {
    volatile uint32_t tiles_applied, tiles_dropped, pool_empty, packets, bad_packets, bytes, last_frame;
    volatile uint32_t decode_us;
} rx;
static volatile uint32_t frames_presented;
static uint32_t judder_repeats, judder_skips, judder_frames;   /* display thread */
static uint32_t ival_hist[5];                         /* refreshes each new frame stayed up: 1, 2, 3, 4+ (display thread) */
static uint32_t repeats_starved, repeats_overrun;     /* repeats with no frame ready / with one waiting */
static int saw_empty;                                 /* since the last present, a loop found nothing to show */
static volatile uint32_t done_bunched, done_gapped;  /* decoder: frames finished <8 ms / >25 ms apart */
static volatile uint32_t arrive_gapped;              /* frame ends arriving >25 ms apart */
/* per-frame decoder profile: worst frame each second (wall, own CPU, and where the time went) */
static double fr_start, fr_cpu0, fr_copy, fr_tile;   /* decoder only */
static volatile double decoder_cpu_us;               /* decoder thread CPU time, updated per frame */
static volatile double worst_wall, worst_cpu, worst_copy, worst_tile, worst_sync, worst_wait;
static double thread_cpu_us(void) {
    thread_basic_info_data_t bi; mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    mach_port_t t = mach_thread_self();
    thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&bi, &n);
    mach_port_deallocate(mach_task_self(), t);
    return bi.user_time.seconds * 1e6 + bi.user_time.microseconds + bi.system_time.seconds * 1e6 + bi.system_time.microseconds;
}
static volatile double lag_max_us, lag_sum_us; static volatile uint32_t lag_n, lag_over10;   /* arrival -> decoded */
static double fence_us, flush_us;                    /* display thread CPU spent in those calls, per report */
static double refresh_us = 16687;                    /* measured 59.93 Hz (bench/RESULTS.md) */

static void cpu_ticks(uint64_t *busy, uint64_t *total) {   /* whole machine */
    host_cpu_load_info_data_t li; mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&li, &n);
    *busy = (uint64_t)li.cpu_ticks[CPU_STATE_USER] + li.cpu_ticks[CPU_STATE_SYSTEM] + li.cpu_ticks[CPU_STATE_NICE];
    *total = *busy + li.cpu_ticks[CPU_STATE_IDLE];
}


static double now_us(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1000.0;
}

static volatile int gpu_busy;
static volatile double bus_wait_us;
static int bus_courtesy = 0;                         /* --bus-courtesy (experimental; fence also waits for the swap) */
static inline void wait_for_bus(void) {
    if (!bus_courtesy || !gpu_busy) return;
    double t0 = now_us();
    while (gpu_busy && running) usleep(150);
    bus_wait_us += now_us() - t0;
} 
static void set_realtime(double period_us, double comp_us) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    double k = 1000.0 * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t p;
    p.period = (uint32_t)(period_us * k);
    p.computation = (uint32_t)(comp_us * k);
    p.constraint = (uint32_t)(period_us * k);
    p.preemptible = 1;
    if (thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                          (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT) != KERN_SUCCESS)
        fprintf(stderr, "warning: real-time policy not granted\n");
}

static void set_precedence(int importance) {
    thread_precedence_policy_data_t p = { importance };
    thread_policy_set(mach_thread_self(), THREAD_PRECEDENCE_POLICY,
                      (thread_policy_t)&p, THREAD_PRECEDENCE_POLICY_COUNT);
}

/* ---------------- buffer pool for encoded tiles ---------------- */
#define TBUF (TILE_MAX_BYTES + TILE_MAX_BYTES / 255 + 64)   /* >= LZ4_compressBound */
#define NBUF 1024
static uint8_t *pool_mem, *pool_free[NBUF];
static int pool_n;
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;

static uint8_t *pool_get(void) {
    uint8_t *b = NULL;
    pthread_mutex_lock(&pool_lock);
    if (pool_n) b = pool_free[--pool_n];
    pthread_mutex_unlock(&pool_lock);
    return b;
}
static void pool_put(uint8_t *b) {
    pthread_mutex_lock(&pool_lock);
    pool_free[pool_n++] = b;
    pthread_mutex_unlock(&pool_lock);
}

/* ---------------- tile reassembly (receive thread) ---------------- */
typedef struct {
    uint32_t frame;
    uint16_t total, got;
    uint8_t  codec, active;
    uint8_t *buf;
} Pending;
static Pending pending[N_TILES];

enum { Q_TILE, Q_COPY, Q_MARK };
typedef struct {
    uint8_t kind, codec;
    uint16_t idx, total;
    uint32_t frame;
    uint32_t input_seq;                              /* Q_MARK: newest input this frame reflects */
    uint16_t vrect[4];                               /* Q_MARK: active video rectangle (w = 0: none) */
    double arrived_us;                               /* Q_MARK: when the frame end arrived */
    uint8_t *buf;
    CopyOp op;                                       /* Q_COPY, already in host byte order */
} Ready;
#define RQ (NBUF + 1024)                             /* every pool buffer + copy ops + markers */
static Ready rq[RQ];
static unsigned rq_head, rq_tail;
static pthread_mutex_t rq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rq_cond = PTHREAD_COND_INITIALIZER;

static void enqueue(const Ready *e) {
    pthread_mutex_lock(&rq_lock);
    if (rq_head - rq_tail < RQ) {                    /* tiles can't overflow: one per pool buffer */
        rq[rq_head % RQ] = *e;
        rq_head++;
        pthread_cond_signal(&rq_cond);
    } else if (e->kind == Q_TILE) {
        pool_put(e->buf); rx.tiles_dropped++;
    }
    pthread_mutex_unlock(&rq_lock);
}

static void enqueue_tile(int idx, Pending *p) {
    Ready e; memset(&e, 0, sizeof e);
    e.kind = Q_TILE; e.idx = (uint16_t)idx; e.total = p->total; e.codec = p->codec; e.buf = p->buf; e.frame = p->frame;
    enqueue(&e);
    p->buf = NULL; p->active = 0;
}

static void handle_chunk(uint32_t frame, const ChunkHdr *c, const uint8_t *data) {
    int tx = c->tx, ty = c->ty;
    if (tx >= TILES_X || ty >= TILES_Y) { rx.bad_packets++; return; }
    uint16_t total = ntohs(c->total_len), off = ntohs(c->offset), len = ntohs(c->len);
    if (total > TBUF || (uint32_t)off + len > total) { rx.bad_packets++; return; }
    int idx = ty * TILES_X + tx;
    Pending *p = &pending[idx];
    if (!p->active || p->frame != frame) {
        if (p->active) rx.tiles_dropped++;          /* an older copy never completed */
        if (!p->buf && !(p->buf = pool_get())) { rx.pool_empty++; rx.tiles_dropped++; p->active = 0; return; }
        p->active = 1; p->frame = frame; p->total = total; p->got = 0; p->codec = c->codec;
    }
    memcpy(p->buf + off, data, len);
    p->got += len;
    if (p->got == p->total) enqueue_tile(idx, p);
}

/* ---------------- decode thread ---------------- */
static volatile uint8_t tile_scale[NBUFS][N_TILES];   /* scale each slot holds, per copy */
static uint32_t tile_ver[N_TILES];                    /* latest version of each tile */
static uint32_t buf_ver[NBUFS][N_TILES];              /* version each copy holds (decoder only) */
static uint32_t buf_input_seq[NBUFS];                 /* newest input each copy reflects */
static uint32_t buf_frame[NBUFS];                     /* host frame number each copy shows */
static uint16_t buf_vrect[NBUFS][4];                  /* video rectangle active in that frame */
/* Lazy buffer sync. A new back copy is a few frames old. Tiles that changed only in older
   frames are copied in right away; tiles the last frame changed (likely to change again,
   e.g. a scrolling region) are left STALE and resolved when this frame touches them: a copy
   op reads their rows from the previous frame's copy (src) straight into the back copy, and
   a full-resolution tile overwrites them, so the old whole-tile memcpy (~1 MB per scrolling
   frame) mostly disappears. Anything still stale at the frame end is copied then. */
/* CPU cache flush before the GPU reads tile memory. The GPU fetches textures straight from
   RAM over AGP, but the decoder's writes can sit in the G4's write-back caches (32-byte lines
   = 16 pixels of one row) until evicted. The GPU then draws stale 16-pixel runs: short
   horizontal rows that persist until that tile is next redrawn. The drift check can't see
   this (it reads through the cache). So every slot written for a frame is pushed to RAM
   (dcbst) before the frame is queued. --no-cache-flush turns it off. */
static int cache_flush = 1;
static uint8_t written[N_TILES];                      /* slots written since the last flush (decoder only) */
static volatile uint32_t flushed_tiles;
static inline void flush_range(const void *p, size_t n) {
    const char *c = (const char *)((uintptr_t)p & ~(uintptr_t)31), *e = (const char *)p + n;
    for (; c < e; c += 32) __asm__ volatile("dcbst 0,%0" : : "r"(c) : "memory");
    __asm__ volatile("sync" : : : "memory");
}
static int src_buf = 0;                               /* the previous finished copy (decoder only) */
static uint8_t stale[N_TILES];                        /* back's tile must come from src_buf */
static uint8_t touched[N_TILES];                      /* changed by the frame being decoded */
static volatile uint32_t sync_lazy_tiles, sync_skipped;

static void ensure_synced(int i) {
    if (!stale[i]) return;
    memcpy(TILE_SLOT(back, i), TILE_SLOT(src_buf, i), TILE_MAX_BYTES);
    tile_scale[back][i] = tile_scale[src_buf][i];
    buf_ver[back][i] = buf_ver[src_buf][i];
    stale[i] = 0; sync_lazy_tiles++; written[i] = 1;
}

static void apply_tile(const Ready *r) {
    static uint16_t tmp[TILE * TILE];
    wait_for_bus();
    int i = r->idx, sc = CODEC_SCALE(r->codec), side = TILE >> sc, raw = side * side * 2;
    if (sc > MAX_SCALE) { rx.tiles_dropped++; return; }
    int b = back;
    /* A full-res tile overwrites the whole slot. A scaled one writes only its corner, and
       the rest of the slot is never used: the GPU samples just the corner, the host never
       copies from or onto scaled tiles, and the verify skips them. So neither needs the
       old content (syncing whole slots for scaled video tiles was ~130 MB/s of memcpy). */
    if (stale[i]) { stale[i] = 0; sync_skipped++; }
    touched[i] = 1; written[i] = 1;
    uint16_t *slot = TILE_SLOT(b, i), *dst = sc ? tmp : slot;   /* full-res decodes in place */
    if (CODEC_ENC(r->codec) == CODEC_RAW565) {
        if (r->total != raw) { rx.tiles_dropped++; return; }
        memcpy(dst, r->buf, raw);
    } else if (CODEC_ENC(r->codec) == CODEC_LZ4_565) {
        double t0 = now_us();
        int n = LZ4_decompress_safe((const char *)r->buf, (char *)dst, r->total, raw);
        rx.decode_us += (uint32_t)(now_us() - t0);
        if (n != raw) { rx.tiles_dropped++; return; }
    } else { rx.tiles_dropped++; return; }
    if (sc)                                          /* into the slot's top-left, stride 64 */
        for (int y = 0; y < side; y++) memcpy(slot + y * TILE, tmp + y * side, side * 2);
    tile_scale[b][i] = (uint8_t)sc;
    buf_ver[b][i] = ++tile_ver[i];
    rx.tiles_applied++;
}

/* Move the destination rectangle's content from dy rows above (screen coordinates). Rows
   within a tile are 64 pixels = 128 bytes, so each row of each tile column is one memmove. */
static void apply_copy(const CopyOp *op) {
    int x = op->x, y = op->y, w = op->w, h = op->h, dy = op->dy, dx = op->dx;
    if (x % TILE || x + w > FB_W || y < 0 || y + h > FB_H || y - dy < 0 || y - dy + h > FB_H || !w || !h ||
        x - dx < 0 || x - dx + w > FB_W) {
        rx.bad_packets++; return;
    }
    int c0 = x / TILE, c1 = (x + w + TILE - 1) / TILE, b = back;
    /* Destination tiles: a stale one the op covers completely (all 64 slot rows) needn't be
       synced; it stays marked stale during the op so reads of its rows still go to src_buf,
       which holds its current content. Partly covered stale tiles are synced first. */
    int ty0 = y / TILE, ty1 = (y + h - 1) / TILE;
    for (int ty = ty0; ty <= ty1; ty++)
        for (int c = c0; c < c1; c++) {
            int i = ty * TILES_X + c;
            int full_rows = y <= ty * TILE && y + h >= ty * TILE + TILE;
            int full_cols = !dx || (x <= c * TILE && x + w >= c * TILE + TILE);   /* dx = 0 moves whole tile rows */
            if (stale[i] && !(full_rows && full_cols)) ensure_synced(i);
        }
    int step = dy > 0 ? -1 : 1, r = dy > 0 ? y + h - 1 : y;   /* don't overwrite rows not yet copied */
    for (int k = 0; k < h; k++, r += step) {
        if ((k & 31) == 0) wait_for_bus();
        int sr = r - dy;
        if (dx) {                                    /* moved window: gather the source row, then scatter */
            static uint16_t row[FB_W];
            for (int sx = x - dx, done = 0; done < w; ) {
                int si = (sr / TILE) * TILES_X + sx / TILE, off = sx % TILE, n = TILE - off;
                if (n > w - done) n = w - done;
                memcpy(row + done, TILE_SLOT(stale[si] ? src_buf : b, si) + (sr % TILE) * TILE + off, n * 2);
                sx += n; done += n;
            }
            for (int c = c0; c < c1; c++) {
                int n = x + w - c * TILE; if (n > TILE) n = TILE;
                memcpy(TILE_SLOT(b, (r / TILE) * TILES_X + c) + (r % TILE) * TILE, row + (c * TILE - x), n * 2);
            }
            continue;
        }
        for (int c = c0; c < c1; c++) {
            uint16_t *d = TILE_SLOT(b, (r / TILE) * TILES_X + c) + (r % TILE) * TILE;
            int si = (sr / TILE) * TILES_X + c;
            uint16_t *src = TILE_SLOT(stale[si] ? src_buf : b, si) + (sr % TILE) * TILE;
            memmove(d, src, TILE * 2);
        }
    }
    for (int ty = y / TILE; ty <= (y + h - 1) / TILE; ty++)
        for (int c = c0; c < c1; c++) {
            int i = ty * TILES_X + c;
            if (stale[i]) { stale[i] = 0; sync_skipped++; }
            touched[i] = 1; written[i] = 1; tile_scale[b][i] = 0; buf_ver[b][i] = ++tile_ver[i];
        }
}

/* Hand-over: the decoder queues finished copies; the display makes the oldest the front at
   the top of its loop, after the previous draw's fence (so the old front is no longer read). */
static pthread_mutex_t flip_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t front_input_seq;
static volatile uint32_t flips, sync_tiles, superseded;
static volatile double busy_us, sync_us;              /* decoder time split, per report */

static struct sockaddr_in host_addr;                  /* learned by the receive thread */
static volatile int have_host_addr;
static volatile uint32_t applied_frame;

static void send_feedback(int s) {
    if (!have_host_addr) return;
    struct { PktHdr h; Feedback f; } __attribute__((packed)) m;
    memset(&m, 0, sizeof m);
    m.h.magic = htons(BRIDGE_MAGIC); m.h.version = BRIDGE_VERSION; m.h.type = PKT_FEEDBACK;
    m.h.frame = htonl(applied_frame);
    m.f.applied_frame = htonl(applied_frame);
    pthread_mutex_lock(&rq_lock); m.f.queue_depth = htons((uint16_t)(rq_head - rq_tail)); pthread_mutex_unlock(&rq_lock);
    m.f.pool_free = htons((uint16_t)pool_n);
    m.f.tiles_dropped = htonl(rx.tiles_dropped);
    struct sockaddr_in to = host_addr;
    sendto(s, &m, sizeof m, 0, (struct sockaddr *)&to, sizeof to);
}

static void *decode_thread(void *arg) {
    (void)arg;
    if (decoder_prio == 100) set_realtime(16687, decoder_comp_us);
    else set_precedence(decoder_prio);
    int fs = socket(AF_INET, SOCK_DGRAM, 0);         /* feedback goes out from here */
    for (;;) {
        pthread_mutex_lock(&rq_lock);
        while (rq_head == rq_tail && running) pthread_cond_wait(&rq_cond, &rq_lock);
        if (!running) { pthread_mutex_unlock(&rq_lock); close(fs); return NULL; }
        Ready r = rq[rq_tail % RQ];
        rq_tail++;
        double t_item = now_us();
        pthread_mutex_unlock(&rq_lock);
        if (fr_start == 0) { fr_start = t_item; fr_cpu0 = thread_cpu_us(); fr_copy = fr_tile = 0; }
        if (r.kind == Q_TILE) { apply_tile(&r); pool_put(r.buf); double d = now_us() - t_item; busy_us += d; fr_tile += d; }
        else if (r.kind == Q_COPY) { apply_copy(&r.op); double d = now_us() - t_item; busy_us += d; fr_copy += d; }
        else {
            applied_frame = r.frame; send_feedback(fs);
            static uint32_t last_input_seq;
            if (r.input_seq) last_input_seq = r.input_seq;
            buf_input_seq[back] = last_input_seq;
            buf_frame[back] = r.frame;
            memcpy(buf_vrect[back], r.vrect, sizeof r.vrect);
            {   double lag = now_us() - r.arrived_us;          /* how long the decoder took after the frame end arrived */
                lag_sum_us += lag; lag_n++; if (lag > lag_max_us) lag_max_us = lag; if (lag > 10000) lag_over10++; }
            {   static double lt; double tn = now_us();      /* frame completion cadence */
                if (lt > 0) { double d = tn - lt; if (d < 8000) done_bunched++; else if (d > 25000) done_gapped++; }
                lt = tn; }
            /* Queue the finished copy for the display. If more than MAX_QUEUED are waiting
               (the source runs slightly faster than the iMac's refresh, or a burst), drop the
               oldest. Then write the next frame into a copy that is neither shown nor queued. */
            double t_s = now_us(); int n = 0;
            for (int i = 0; i < N_TILES; i++) if (stale[i]) ensure_synced(i);   /* finish this frame */
            if (cache_flush)                         /* to RAM before the GPU may read it */
                for (int i = 0; i < N_TILES; i++) if (written[i]) { flush_range(TILE_SLOT(back, i), TILE_MAX_BYTES); flushed_tiles++; }
            memset(written, 0, sizeof written);
            int done = back;
            pthread_mutex_lock(&flip_lock);
            queue[qn] = done; qtime[qn] = now_us(); qn++;
            if (qn > MAX_QUEUED) {
                memmove(queue, queue + 1, (qn - 1) * sizeof queue[0]);
                memmove(qtime, qtime + 1, (qn - 1) * sizeof qtime[0]);
                qn--; superseded++;
            }
            int used[NBUFS] = { 0 }; used[front] = 1;
            for (int k = 0; k < qn; k++) used[queue[k]] = 1;
            for (int b2 = 0; b2 < NBUFS; b2++) if (!used[b2]) { back = b2; break; }
            pthread_mutex_unlock(&flip_lock);
            /* Bring the new back copy up to date from the frame just finished (it's not the
               front: the GPU finished with it before the display moved off it). Tiles this
               frame changed are left stale, to be resolved by the next frame's ops. */
            src_buf = done;
            for (int i = 0; i < N_TILES; i++) {
                if (buf_ver[back][i] != buf_ver[done][i]) {
                    if (touched[i] && lazy_sync) stale[i] = 1;
                    else {
                        if ((n & 7) == 0) wait_for_bus();
                        memcpy(TILE_SLOT(back, i), TILE_SLOT(done, i), TILE_MAX_BYTES);
                        tile_scale[back][i] = tile_scale[done][i];
                        buf_ver[back][i] = buf_ver[done][i]; n++; written[i] = 1;
                    }
                }
                touched[i] = 0;
            }
            sync_tiles += n;
            double t_e = now_us();
            sync_us += t_e - t_s;
            {   double wall = t_e - fr_start;               /* first item of this frame -> synced */
                if (wall > worst_wall) {
                    worst_wall = wall; worst_cpu = thread_cpu_us() - fr_cpu0;
                    worst_copy = fr_copy; worst_tile = fr_tile; worst_sync = t_e - t_s;
                }
                fr_start = 0; decoder_cpu_us = thread_cpu_us(); }
            if (verify && have_host_addr) {                  /* this frame's slice of tiles, state right after it */
                uint8_t vbuf[sizeof(PktHdr) + VERIFY_MAX * sizeof(VerifyEntry)];
                int nv = 0;
                for (int i = (int)(r.frame % VERIFY_EVERY); i < N_TILES; i += VERIFY_EVERY, nv++) {
                    VerifyEntry e;
                    e.idx = htons((uint16_t)i);
                    e.crc = htonl(tile_checksum((const uint8_t *)TILE_SLOT(done, i), TILE_MAX_BYTES));
                    e.scale = tile_scale[done][i];
                    memcpy(vbuf + sizeof(PktHdr) + nv * sizeof e, &e, sizeof e);
                }
                PktHdr h = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_VERIFY, htonl(r.frame), 0, htons((uint16_t)nv) };
                memcpy(vbuf, &h, sizeof h);
                struct sockaddr_in to = host_addr;
                sendto(fs, vbuf, sizeof h + nv * sizeof(VerifyEntry), 0, (struct sockaddr *)&to, sizeof to);
            }
        }
    }
}

/* ---------------- video rectangle (PKT_VIDEO) ----------------
   The receive thread reassembles each frame's JPEG and leaves it in a mailbox (newest wins).
   The video thread (real-time) decodes it with libjpeg-turbo (AltiVec; 2.3x faster than
   Leopard's ImageIO: 720x450 in 7.5 ms, bench/RESULTS.md) straight into one of four
   client-storage BGRA texture buffers; the display draws decoded pictures as a single
   GL_LINEAR quad over the rectangle, oldest first, one per refresh (a jitter buffer, like
   the tile copies: decode times vary, so two can finish within one refresh). Roles: vfront
   (GPU reads), vq (decoded, waiting), vdecoding (being written); nothing writes what the
   GPU reads. */
#define VNB 4
#define VMAXQ 2
static uint8_t *vmem[VNB];
static pthread_mutex_t vlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vcond = PTHREAD_COND_INITIALIZER;
static uint8_t *vin_buf[3]; static int vin_len, vin_slot, vin_new, vin_busy = -1;   /* mailbox (vlock); busy = being decoded */
static VideoHdr vin_hdr;                                                       /* host order */
static int vfront = 0, vdecoding = 1, vq[VNB], vqn; static double vqtime[VNB];   /* (vlock) */
static VideoHdr vbuf_hdr[VNB];                                                 /* what each buffer shows */
static volatile uint32_t video_decoded, video_dropped; static volatile double video_decode_us;
/* Video pictures decode to 32-bit ARGB (TurboJPEG, AltiVec colour conversion). --video-565
   decodes to RGB565 instead (half the bytes for the GPU), but libjpeg-turbo's 565 conversion
   isn't SIMD: 480x300 at 60 fps cost 68% CPU vs 63%, and 720x450 at 60 still didn't hold
   (decode ~12.5 ms in the pipeline). Needs the G4BRIDGE_NATIVE_RGB565 library patch. */
static int video_565 = 0;
static int vbpp(void) { return video_565 ? 2 : 4; }
/* libjpeg's memory backend (replaces its jmemnobs.c: these are all the symbols it defines,
   so the linker uses ours). Each decode allocates and frees the same few large buffers;
   with plain malloc, Leopard hands big blocks back to the kernel and every reuse faulted in
   fresh pages (~1,000-3,500 faults/s while video played). Freed blocks are kept and reused.
   Only the video thread uses libjpeg, so no locking. */
#define JCACHE 48
static struct { void *p; size_t n; } jcache[JCACHE];
static void *jget(size_t n) {
    int best = -1;
    for (int k = 0; k < JCACHE; k++)
        if (jcache[k].p && jcache[k].n >= n && jcache[k].n <= n * 2 + 4096 && (best < 0 || jcache[k].n < jcache[best].n)) best = k;
    if (best >= 0) { void *p = jcache[best].p; jcache[best].p = NULL; return p; }
    size_t *b = malloc(n + 16); if (!b) return NULL;
    b[0] = n; return (char *)b + 16;                  /* remember the size for reuse */
}
static void jput(void *o) {
    if (!o) return;
    size_t n = *(size_t *)((char *)o - 16);
    for (int k = 0; k < JCACHE; k++) if (!jcache[k].p) { jcache[k].p = o; jcache[k].n = n; return; }
    free((char *)o - 16);
}
void *jpeg_get_small(j_common_ptr c, size_t n) { (void)c; return jget(n); }
void jpeg_free_small(j_common_ptr c, void *o, size_t n) { (void)c; (void)n; jput(o); }
void *jpeg_get_large(j_common_ptr c, size_t n) { (void)c; return jget(n); }
void jpeg_free_large(j_common_ptr c, void *o, size_t n) { (void)c; (void)n; jput(o); }
size_t jpeg_mem_available(j_common_ptr c, size_t min_n, size_t max_n, size_t already) {
    (void)min_n;
    if (c->mem->max_memory_to_use) return (size_t)c->mem->max_memory_to_use > already ? c->mem->max_memory_to_use - already : 0;
    return max_n;
}
void jpeg_open_backing_store(j_common_ptr c, backing_store_ptr info, long total) {
    (void)info; (void)total; c->err->msg_code = JERR_NO_BACKING_STORE; (*c->err->error_exit)(c);
}
long jpeg_mem_init(j_common_ptr c) { (void)c; return 0; }
void jpeg_mem_term(j_common_ptr c) { (void)c; }

struct jerr_jmp { struct jpeg_error_mgr pub; jmp_buf jb; };
static void jerr_exit(j_common_ptr c) { longjmp(((struct jerr_jmp *)c->err)->jb, 1); }
static void jerr_silent(j_common_ptr c, int lvl) { (void)c; (void)lvl; }
static int decode_565(struct jpeg_decompress_struct *ci, const uint8_t *src, int len, uint8_t *dst, int w, int h) {
    struct jerr_jmp *je = (struct jerr_jmp *)ci->err;
    if (setjmp(je->jb)) { jpeg_abort_decompress(ci); return 0; }
    jpeg_mem_src(ci, src, (unsigned long)len);
    if (jpeg_read_header(ci, TRUE) != JPEG_HEADER_OK || (int)ci->image_width != w || (int)ci->image_height != h) {
        jpeg_abort_decompress(ci); return 0; }
    ci->out_color_space = JCS_RGB565; ci->dct_method = JDCT_ISLOW; ci->dither_mode = JDITHER_NONE;
    jpeg_start_decompress(ci);
    while (ci->output_scanline < ci->output_height) {
        JSAMPROW row = dst + (size_t)ci->output_scanline * w * 2;
        jpeg_read_scanlines(ci, &row, 1);
    }
    jpeg_finish_decompress(ci);
    return 1;
}

static void video_received(const VideoHdr *h, const uint8_t *data) {
    pthread_mutex_lock(&vlock);
    if (vin_new) video_dropped++;                    /* the previous one was never decoded */
    int k = 0; while (k == vin_slot || k == vin_busy) k++;   /* never the newest-unread or the one being decoded */
    vin_slot = k; memcpy(vin_buf[vin_slot], data, h->total_len);
    vin_len = (int)h->total_len; vin_hdr = *h; vin_new = 1;
    pthread_cond_signal(&vcond);
    pthread_mutex_unlock(&vlock);
}

static void *video_thread(void *arg) {
    (void)arg;
    set_realtime(16687, 9000);
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    struct jpeg_decompress_struct ci; struct jerr_jmp je;
    ci.err = jpeg_std_error(&je.pub); je.pub.error_exit = jerr_exit; je.pub.emit_message = jerr_silent;
    jpeg_create_decompress(&ci);
    for (;;) {
        pthread_mutex_lock(&vlock);
        while (!vin_new && running) pthread_cond_wait(&vcond, &vlock);
        if (!running) { pthread_mutex_unlock(&vlock); break; }
        VideoHdr h = vin_hdr; int len = vin_len; uint8_t *src = vin_buf[vin_slot]; vin_new = 0; vin_busy = vin_slot;
        int b = vdecoding;
        pthread_mutex_unlock(&vlock);
        double t0 = now_us();
        int ok = video_565 ? decode_565(&ci, src, len, vmem[b], h.jw, h.jh)
               : !tj3DecompressHeader(tj, src, len) && tj3Get(tj, TJPARAM_JPEGWIDTH) == h.jw &&
                 tj3Get(tj, TJPARAM_JPEGHEIGHT) == h.jh &&
                 !tj3Decompress8(tj, src, len, vmem[b], h.jw * 4, TJPF_ARGB);   /* A,R,G,B bytes = GL BGRA/8888_REV */
        if (ok && cache_flush) flush_range(vmem[b], (size_t)h.jw * h.jh * vbpp());
        video_decode_us += now_us() - t0;
        pthread_mutex_lock(&vlock);
        vin_busy = -1;
        if (!ok) { pthread_mutex_unlock(&vlock); continue; }
        vbuf_hdr[b] = h;
        vq[vqn] = b; vqtime[vqn] = now_us(); vqn++;
        if (vqn > VMAXQ) {                           /* too far behind: drop the oldest */
            memmove(vq, vq + 1, (vqn - 1) * sizeof vq[0]); memmove(vqtime, vqtime + 1, (vqn - 1) * sizeof vqtime[0]);
            vqn--; video_dropped++;
        }
        int used[VNB] = { 0 }; used[vfront] = 1;
        for (int k = 0; k < vqn; k++) used[vq[k]] = 1;
        for (int k = 0; k < VNB; k++) if (!used[k]) { vdecoding = k; break; }
        video_decoded++;
        pthread_mutex_unlock(&vlock);
    }
    tj3Destroy(tj); jpeg_destroy_decompress(&ci);
    return NULL;
}

/* ---------------- audio (PKT_AUDIO) ----------------
   The Mac's sound, 16-bit stereo (big-endian, i.e. native here) at 48 or 44.1 kHz. Packets land
   in a 1 s ring by their sample position (gaps become silence). Playback is the default output
   Audio Unit, whose render callback runs on Core Audio's real-time thread (the AudioQueue's
   thread could be starved by this client's own real-time threads: dropouts). It starts once
   --audio-delay ms (default 90, to line up with the picture) are buffered.
   The two machines' clocks differ slightly, and the Mac delivers sound in uneven bursts, so
   the read position advances at a rate within +-0.5% of nominal, steered by the buffer level
   averaged over ~5 s, with linear interpolation: no skipped or repeated samples (each was an
   audible click). Running dry fades out, and playback fades back in after refilling. */
static int audio_on = 1;
static double audio_delay_ms = 90;
#define ARING 48000
static int16_t aring[ARING * 2];
static pthread_mutex_t alock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t a_end, a_read;                       /* stream positions (sample frames) */
static double a_frac, a_ema, a_ratio = 1.0;
static int a_have, a_playing, a_fade, a_rate = 48000, a_rate_wanted = 48000;
static float a_last_l, a_last_r;
static volatile uint32_t ast_packets, ast_underruns, ast_gaps, ast_resets, ast_resyncs;
static volatile double ast_fill_sum, ast_ratio_sum; static volatile uint32_t ast_fill_n;

static void audio_received(const AudioHdr *h, const int16_t *samples) {
    uint32_t pos = h->pos; int n = h->frames;
    int rate = h->rate_khz == 44 ? 44100 : 48000;
    pthread_mutex_lock(&alock);
    if (rate != a_rate_wanted) { a_rate_wanted = rate; a_have = 0; }   /* the render side reconfigures */
    if (!a_have || (int32_t)(pos - a_end) > ARING / 2 || (int32_t)(a_end - pos) > ARING / 2) {   /* (re)start */
        memset(aring, 0, sizeof aring); a_end = a_read = pos; a_frac = 0; a_playing = 0; a_have = 1; ast_resets++;
    }
    if ((int32_t)(pos - a_end) > 0) {               /* lost packets: silence */
        for (uint32_t p = a_end; p != pos; p++) aring[(p % ARING) * 2] = aring[(p % ARING) * 2 + 1] = 0;
        ast_gaps++;
    }
    for (int k = 0; k < n; k++) {
        uint32_t i = ((pos + k) % ARING) * 2;
        aring[i] = samples[2 * k]; aring[i + 1] = samples[2 * k + 1];
    }
    if ((int32_t)(pos + n - a_end) > 0) a_end = pos + n;
    ast_packets++;
    pthread_mutex_unlock(&alock);
}

static AudioUnit aunit;
static OSStatus audio_render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts,
                             UInt32 bus, UInt32 n, AudioBufferList *io) {
    (void)ref; (void)flags; (void)ts; (void)bus;
    float *o = io->mBuffers[0].mData;
    int target = (int)(audio_delay_ms * a_rate / 1000) - 512; if (target < 1024) target = 1024;
    pthread_mutex_lock(&alock);
    int fill = a_have ? (int)(a_end - a_read) : 0;
    if (!a_playing && a_have && fill >= target) {   /* (re)start at the target delay, dropping any excess */
        if (fill > target + 960) { a_read = a_end - target; a_frac = 0; fill = target; }
        a_playing = 1; a_fade = 0; a_ema = fill;
    }
    if (a_playing && fill > target + a_rate / 10) {  /* >100 ms late (a burst after a stall): catch up at once */
        a_read = a_end - target; a_frac = 0; fill = target; a_ema = fill; a_fade = 0; ast_resyncs++;
    }
    if (a_playing) {
        a_ema += 0.002 * (fill - a_ema);             /* ~5 s at ~100 callbacks/s */
        double err = (a_ema - target) / (double)target;
        a_ratio = 1.0 + (err > 1 ? 1 : err < -1 ? -1 : err) * 0.005;
        ast_fill_sum += (fill + 512) * 1000.0 / a_rate; ast_ratio_sum += a_ratio; ast_fill_n++;
    }
    for (UInt32 k = 0; k < n; k++) {
        float l = 0, r = 0;
        if (a_playing && (int32_t)(a_end - a_read) >= 2) {
            uint32_t i0 = (a_read % ARING) * 2, i1 = ((a_read + 1) % ARING) * 2;
            float f = (float)a_frac;
            l = (aring[i0] + f * (aring[i1] - aring[i0])) * (1.0f / 32768);
            r = (aring[i0 + 1] + f * (aring[i1 + 1] - aring[i0 + 1])) * (1.0f / 32768);
            a_frac += a_ratio;
            while (a_frac >= 1.0) { a_frac -= 1.0; a_read++; }
            if (a_fade < 256) { float g = a_fade++ / 256.0f; l *= g; r *= g; }   /* fade in */
            a_last_l = l; a_last_r = r;
        } else {
            if (a_playing) { a_playing = 0; ast_underruns++; }
            a_last_l *= 0.98f; a_last_r *= 0.98f;   /* ran dry: decay instead of a click */
            l = a_last_l; r = a_last_r;
        }
        o[2 * k] = l; o[2 * k + 1] = r;
    }
    pthread_mutex_unlock(&alock);
    return noErr;
}

static int audio_configure(int rate) {
    AudioStreamBasicDescription f; memset(&f, 0, sizeof f);
    f.mSampleRate = rate; f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;           /* interleaved float; the unit converts */
    f.mBytesPerPacket = 8; f.mFramesPerPacket = 1; f.mBytesPerFrame = 8; f.mChannelsPerFrame = 2; f.mBitsPerChannel = 32;
    return AudioUnitSetProperty(aunit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
}
static void audio_start(void) {
    ComponentDescription d = { kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0 };
    Component c = FindNextComponent(NULL, &d);     /* Leopard: Component Manager (AudioComponent is 10.6+) */
    if (!c || OpenAComponent(c, &aunit)) { printf("audio: no output unit; continuing without sound\n"); aunit = NULL; return; }
    AURenderCallbackStruct cb = { audio_render, NULL };
    if (audio_configure(a_rate) ||
        AudioUnitSetProperty(aunit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb) ||
        AudioUnitInitialize(aunit) || AudioOutputUnitStart(aunit)) {
        printf("audio: could not start output; continuing without sound\n"); return;
    }
    printf("audio: playing the Mac's sound, %.0f ms buffer\n", audio_delay_ms);
}
static void audio_check_rate(void) {                 /* display thread, once a second */
    if (!aunit || a_rate_wanted == a_rate) return;
    AudioOutputUnitStop(aunit); AudioUnitUninitialize(aunit);
    a_rate = a_rate_wanted;
    if (audio_configure(a_rate) || AudioUnitInitialize(aunit) || AudioOutputUnitStart(aunit))
        printf("audio: could not switch to %d Hz\n", a_rate);
    else printf("audio: now %d Hz\n", a_rate);
}

/* ---------------- receive thread ---------------- */
static void *receive_thread(void *arg) {
    (void)arg;
    set_realtime(5000, 2500);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    int rcv = 4 << 20;
    while (rcv >= 65536 && setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv) != 0) rcv -= rcv / 8;
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons(BRIDGE_PORT_CLIENT); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof a)) { perror("bind"); running = 0; return NULL; }
    struct timeval tv = { 0, 200000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    printf("listening on UDP %d (SO_RCVBUF %d)\n", BRIDGE_PORT_CLIENT, rcv); fflush(stdout);

    static uint8_t pkt[65536];
    struct sockaddr_in host; int have_host = 0;
    double next_stats = now_us() + 1e6, last_rx = 0;
    while (running) {
        struct sockaddr_in from; socklen_t fl = sizeof from;
        ssize_t n = recvfrom(s, pkt, sizeof pkt, 0, (struct sockaddr *)&from, &fl);
        if (n >= (ssize_t)sizeof(PktHdr)) {
            PktHdr h; memcpy(&h, pkt, sizeof h);
            if (ntohs(h.magic) != BRIDGE_MAGIC || h.version != BRIDGE_VERSION) { rx.bad_packets++; continue; }
            rx.packets++; rx.bytes += (uint32_t)n; last_rx = now_us();
            if (h.type == PKT_BYE) { printf("host quit: exiting\n"); fflush(stdout); running = 0; break; }
            if (h.type == PKT_PAUSE) {               /* the Mac's screens are asleep */
                if (!host_quiet) { printf("the Mac's screens are asleep: showing the alert\n"); fflush(stdout); host_quiet = 1; }
                continue;
            }
            if (host_quiet && h.type == PKT_FRAME_END) { printf("host back after a pause\n"); fflush(stdout); host_quiet = 0; }
            host = from; host.sin_port = htons(BRIDGE_PORT_HOST); have_host = 1;
            if (!have_host_addr) { host_addr = host; have_host_addr = 1; }
            uint32_t frame = ntohl(h.frame);
            rx.last_frame = frame;
            if (h.type == PKT_VOLUME && n >= (ssize_t)(sizeof h + sizeof(VolumeMsg))) {
                VolumeMsg vm; memcpy(&vm, pkt + sizeof h, sizeof vm);
                int v = ntohs(vm.volume); volume_apply((v > 10000 ? 10000 : v) / 10000.0f, vm.mute);
                continue;
            }
            if (h.type == PKT_COPY) {
                static uint32_t last_copy_frame;     /* copies are sent twice: apply once */
                int nops = ntohs(h.n_chunks);
                if (frame != last_copy_frame && nops <= MAX_COPY_OPS &&
                    (size_t)n >= sizeof h + nops * sizeof(CopyOp)) {
                    last_copy_frame = frame;
                    for (int i = 0; i < nops; i++) {
                        CopyOp o; memcpy(&o, pkt + sizeof h + i * sizeof o, sizeof o);
                        Ready e; memset(&e, 0, sizeof e);
                        e.kind = Q_COPY; e.frame = frame;
                        e.op.x = ntohs(o.x); e.op.y = ntohs(o.y); e.op.w = ntohs(o.w); e.op.h = ntohs(o.h);
                        e.op.dy = (int16_t)ntohs((uint16_t)o.dy); e.op.dx = (int16_t)ntohs((uint16_t)o.dx);
                        enqueue(&e);
                    }
                }
            } else if (h.type == PKT_VIDEO && (size_t)n >= sizeof h + sizeof(VideoHdr)) {
                static uint8_t *asm_buf; static uint32_t asm_frame, asm_got; static int asm_on;
                if (!asm_buf) asm_buf = valloc(VIDEO_MAX_BYTES);
                VideoHdr v; memcpy(&v, pkt + sizeof h, sizeof v);
                v.x = ntohs(v.x); v.y = ntohs(v.y); v.w = ntohs(v.w); v.h = ntohs(v.h);
                v.jw = ntohs(v.jw); v.jh = ntohs(v.jh); v.total_len = ntohl(v.total_len);
                v.offset = ntohl(v.offset); v.len = ntohs(v.len);
                if (v.total_len > VIDEO_MAX_BYTES || v.offset + v.len > v.total_len || sizeof h + sizeof v + v.len > (size_t)n ||
                    !v.jw || !v.jh || v.jw > VIDEO_MAX_W || v.jh > VIDEO_MAX_H || v.x + v.w > FB_W || v.y + v.h > FB_H) {
                    rx.bad_packets++;
                } else {
                    if (!asm_on || asm_frame != frame) { asm_on = 1; asm_frame = frame; asm_got = 0; }
                    memcpy(asm_buf + v.offset, pkt + sizeof h + sizeof v, v.len);
                    asm_got += v.len;
                    if (asm_got == v.total_len) { video_received(&v, asm_buf); asm_on = 0; }
                }
            } else if (h.type == PKT_AUDIO && audio_on && (size_t)n >= sizeof h + sizeof(AudioHdr)) {
                AudioHdr a; memcpy(&a, pkt + sizeof h, sizeof a);
                a.pos = ntohl(a.pos); a.frames = ntohs(a.frames);
                if (a.channels == 2 && (a.rate_khz == 48 || a.rate_khz == 44) && a.frames <= AUDIO_MAX_FRAMES &&
                    sizeof h + sizeof a + (size_t)a.frames * 4 <= (size_t)n)
                    audio_received(&a, (const int16_t *)(pkt + sizeof h + sizeof a));   /* big-endian = native */
                else rx.bad_packets++;
            } else if (h.type == PKT_FRAME_END) {
                Ready e; memset(&e, 0, sizeof e);
                e.kind = Q_MARK; e.frame = frame; e.arrived_us = now_us();
                {   static double la; if (la > 0 && e.arrived_us - la > 25000) arrive_gapped++; la = e.arrived_us; }
                if (n >= (ssize_t)(sizeof h + sizeof(FrameEnd))) {
                    FrameEnd fe; memcpy(&fe, pkt + sizeof h, sizeof fe);
                    e.input_seq = ntohl(fe.input_seq);
                    e.vrect[0] = ntohs(fe.vx); e.vrect[1] = ntohs(fe.vy); e.vrect[2] = ntohs(fe.vw); e.vrect[3] = ntohs(fe.vh);
                }
                enqueue(&e);
            } else if (h.type == PKT_TILES) {
                size_t off = sizeof h;
                for (int i = 0, nc = ntohs(h.n_chunks); i < nc; i++) {
                    if (off + sizeof(ChunkHdr) > (size_t)n) { rx.bad_packets++; break; }
                    ChunkHdr c; memcpy(&c, pkt + off, sizeof c); off += sizeof c;
                    if (off + ntohs(c.len) > (size_t)n) { rx.bad_packets++; break; }
                    handle_chunk(frame, &c, pkt + off);
                    off += ntohs(c.len);
                }
            }
        }
        double t = now_us();
        /* The host sends at least every 100 ms even when nothing changes. Silence means the
           Mac is asleep (or the cable is out): dim the picture and keep waiting, sending stats
           so the host knows we're here when it wakes. It says PKT_BYE when it really quits;
           without one we give up after --wait seconds. */
        if (last_rx > 0 && t - last_rx > 3e6 && !host_quiet) {
            printf("host silent for 3 s (Mac asleep?): dimming and waiting\n"); fflush(stdout); host_quiet = 1; }
        if (last_rx > 0 && t - last_rx > wait_limit_s * 1e6) {
            printf("host silent for %.0f s: exiting\n", wait_limit_s); fflush(stdout); running = 0; break; }
        if (t >= next_stats) {
            next_stats = t + 1e6;
            if (have_host) {
                struct { PktHdr h; ClientStats st; } __attribute__((packed)) m;
                memset(&m, 0, sizeof m);
                m.h.magic = htons(BRIDGE_MAGIC); m.h.version = BRIDGE_VERSION; m.h.type = PKT_STATS;
                m.st.frames_presented = htonl(frames_presented);
                m.st.tiles_applied = htonl(rx.tiles_applied); m.st.tiles_dropped = htonl(rx.tiles_dropped);
                m.st.packets = htonl(rx.packets); m.st.bad_packets = htonl(rx.bad_packets);
                m.st.bytes = htonl(rx.bytes); m.st.last_frame = htonl(rx.last_frame);
                m.st.decode_us_per_s = htonl(rx.decode_us); m.st.upload_us_per_s = 0;
                sendto(s, &m, sizeof m, 0, (struct sockaddr *)&host, sizeof host);
            }
            rx.decode_us = 0;
        }
    }
    close(s);
    return NULL;
}

/* ---------------- the Mac's volume keys (PKT_VOLUME) ----------------
   The iMac's default output device takes the Mac's volume slider and mute. Its own setting is
   saved at the first change and put back at exit (atexit, also after SIGINT/SIGTERM and
   Control-Option-Command-Q, which all leave main normally). */
static AudioDeviceID vol_dev;
static Float32 vol_saved = -1; static UInt32 mute_saved;
/* Leopard's built-in output has per-channel volume (no virtual master): use the master element
   if the device has one, else channels 1 and 2, all set alike. */
static int vol_elem[3], vol_nelem;
static OSStatus vol_find(void) {
    vol_nelem = 0;
    for (int e = 0; e <= 2 && vol_nelem < 3; e++) {
        AudioObjectPropertyAddress a = { kAudioDevicePropertyVolumeScalar, kAudioDevicePropertyScopeOutput, (AudioObjectPropertyElement)e };
        Boolean w = 0;
        if (AudioObjectHasProperty(vol_dev, &a) && !AudioObjectIsPropertySettable(vol_dev, &a, &w) && w) {
            vol_elem[vol_nelem++] = e;
            if (e == 0) break;                 /* a master control covers both channels */
        }
    }
    return vol_nelem ? 0 : -1;
}
static OSStatus vol_get(Float32 *v, UInt32 *m) {
    AudioObjectPropertyAddress a = { kAudioDevicePropertyVolumeScalar, kAudioDevicePropertyScopeOutput, (AudioObjectPropertyElement)vol_elem[0] };
    UInt32 sz = sizeof *v; OSStatus e = AudioObjectGetPropertyData(vol_dev, &a, 0, NULL, &sz, v);
    AudioObjectPropertyAddress ma = { kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMaster };
    sz = sizeof *m; if (AudioObjectGetPropertyData(vol_dev, &ma, 0, NULL, &sz, m)) *m = 0;
    return e;
}
static OSStatus vol_set(Float32 v, UInt32 m) {
    OSStatus e = 0;
    for (int k = 0; k < vol_nelem; k++) {
        AudioObjectPropertyAddress a = { kAudioDevicePropertyVolumeScalar, kAudioDevicePropertyScopeOutput, (AudioObjectPropertyElement)vol_elem[k] };
        e |= AudioObjectSetPropertyData(vol_dev, &a, 0, NULL, sizeof v, &v);
    }
    AudioObjectPropertyAddress ma = { kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMaster };
    Boolean w = 0;
    if (AudioObjectHasProperty(vol_dev, &ma) && !AudioObjectIsPropertySettable(vol_dev, &ma, &w) && w)
        AudioObjectSetPropertyData(vol_dev, &ma, 0, NULL, sizeof m, &m);
    return e;
}
static void volume_restore(void) {
    if (vol_saved < 0) return;
    vol_set(vol_saved, mute_saved);
    printf("volume: iMac set back to %.0f%%%s\n", vol_saved * 100, mute_saved ? " (muted)" : "");
    vol_saved = -1;
}
static void volume_apply(float v, int mute) {
    static float last_v = -1; static int last_m = -1;
    if (v == last_v && mute == last_m) return;
    if (!vol_dev) {
        AudioObjectPropertyAddress d = { kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMaster };
        UInt32 sz = sizeof vol_dev; OSStatus e = AudioObjectGetPropertyData(kAudioObjectSystemObject, &d, 0, NULL, &sz, &vol_dev);
        if (e || !vol_dev) { printf("volume: no output device (%d)\n", (int)e); fflush(stdout); vol_dev = 0; return; }
    }
    if (vol_saved < 0) {                     /* the iMac's own setting, for later */
        Float32 sv = 0.5f; UInt32 sm = 0;
        if (vol_find() || vol_get(&sv, &sm)) { printf("volume: the iMac's output has no settable volume\n"); fflush(stdout); return; }
        vol_saved = sv; mute_saved = sm; atexit(volume_restore);
        printf("volume: iMac was at %.0f%% (%d control%s)\n", sv * 100, vol_nelem, vol_nelem > 1 ? "s" : "");
    }
    OSStatus e1 = vol_set(v, (UInt32)mute);
    printf("volume: iMac set to %.0f%%%s%s\n", v * 100, mute ? " (muted)" : "", e1 ? " (failed)" : ""); fflush(stdout);
    last_v = v; last_m = mute;
}

/* ---------------- input ---------------- */
static CFMachPortRef tap;
static uint32_t in_seq;                      /* last sequence number assigned */
static InputEvent in_ring[INPUT_REDUNDANCY];
static double in_sent_us[1024];              /* when each seq was captured, for latency */
static int in_sock = -1;
static volatile uint32_t in_events;

static void send_input(const InputEvent *ev) {
    in_ring[ev->seq % INPUT_REDUNDANCY] = *ev;
    in_sent_us[ev->seq % 1024] = now_us();
    in_events++;
    if (!have_host_addr) return;
    uint8_t buf[sizeof(PktHdr) + INPUT_REDUNDANCY * sizeof(InputEvent)];
    int n = 0;
    for (uint32_t s = ev->seq >= INPUT_REDUNDANCY ? ev->seq - INPUT_REDUNDANCY + 1 : 1; s <= ev->seq; s++) {
        InputEvent e = in_ring[s % INPUT_REDUNDANCY];
        e.seq = htonl(e.seq); e.time_us = htonl(e.time_us); e.keycode = htons(e.keycode);
        e.x = (int16_t)htons((uint16_t)e.x); e.y = (int16_t)htons((uint16_t)e.y); e.flags = htonl(e.flags);
        memcpy(buf + sizeof(PktHdr) + n++ * sizeof e, &e, sizeof e);
    }
    PktHdr h = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_INPUT, htonl(ev->seq), 0, htons((uint16_t)n) };
    memcpy(buf, &h, sizeof h);
    struct sockaddr_in to = host_addr;
    sendto(in_sock, buf, sizeof h + n * sizeof(InputEvent), 0, (struct sockaddr *)&to, sizeof to);
}

static CGEventRef tap_callback(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *ref) {
    (void)proxy; (void)ref;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        CGEventTapEnable(tap, true);
        return event;
    }
    InputEvent e; memset(&e, 0, sizeof e);
    CGPoint p = CGEventGetLocation(event);
    e.x = (int16_t)p.x; e.y = (int16_t)p.y;
    e.flags = (uint32_t)CGEventGetFlags(event);
    switch (type) {
    case kCGEventMouseMoved: case kCGEventLeftMouseDragged: case kCGEventRightMouseDragged:
    case kCGEventOtherMouseDragged: e.type = IN_MOUSE_MOVE; break;
    case kCGEventLeftMouseDown:  e.type = IN_MOUSE_DOWN; e.button = 0; break;
    case kCGEventLeftMouseUp:    e.type = IN_MOUSE_UP;   e.button = 0; break;
    case kCGEventRightMouseDown: e.type = IN_MOUSE_DOWN; e.button = 1; break;
    case kCGEventRightMouseUp:   e.type = IN_MOUSE_UP;   e.button = 1; break;
    case kCGEventOtherMouseDown: e.type = IN_MOUSE_DOWN; e.button = 2; break;
    case kCGEventOtherMouseUp:   e.type = IN_MOUSE_UP;   e.button = 2; break;
    case kCGEventScrollWheel:
        e.type = IN_SCROLL;
        e.y = (int16_t)CGEventGetIntegerValueField(event, kCGScrollWheelEventDeltaAxis1);
        e.x = (int16_t)CGEventGetIntegerValueField(event, kCGScrollWheelEventDeltaAxis2);
        break;
    case kCGEventKeyDown: case kCGEventKeyUp: case kCGEventFlagsChanged:
        e.keycode = (uint16_t)CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
        e.type = type == kCGEventKeyDown ? IN_KEY_DOWN : type == kCGEventKeyUp ? IN_KEY_UP : IN_FLAGS;
        if (type == kCGEventKeyDown && e.keycode == KEY_Q &&
            (e.flags & (kCGEventFlagMaskControl | kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand)) ==
            (kCGEventFlagMaskControl | kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand)) {
            running = 0;                     /* Control-Option-Command-Q: quit, not forwarded */
            return NULL;
        }
        break;
    default:
        return event;
    }
    e.seq = ++in_seq;
    e.time_us = (uint32_t)now_us();
    send_input(&e);
    return NULL;                             /* swallow: local apps shouldn't react */
}

static void *input_thread(void *arg) {
    (void)arg;
    set_realtime(5000, 500);
    in_sock = socket(AF_INET, SOCK_DGRAM, 0);
    CGEventMask mask = CGEventMaskBit(kCGEventMouseMoved) | CGEventMaskBit(kCGEventLeftMouseDragged) |
        CGEventMaskBit(kCGEventRightMouseDragged) | CGEventMaskBit(kCGEventOtherMouseDragged) |
        CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp) |
        CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventRightMouseUp) |
        CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp) |
        CGEventMaskBit(kCGEventScrollWheel) | CGEventMaskBit(kCGEventKeyDown) |
        CGEventMaskBit(kCGEventKeyUp) | CGEventMaskBit(kCGEventFlagsChanged);
    tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault, mask, tap_callback, NULL);
    if (!tap) {
        printf("warning: no event tap (enable \"access for assistive devices\" in Universal Access); input not forwarded\n");
        fflush(stdout);
        return NULL;
    }
    CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(NULL, tap, 0);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopCommonModes);
    CGEventTapEnable(tap, true);
    printf("input: event tap active (Control-Option-Command-Q quits)\n"); fflush(stdout);
    while (running) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, false);
    CGEventTapEnable(tap, false);
    return NULL;
}

/* ---------------- display ---------------- */
static CGLContextObj ctx;

/* --windows (diagnostic): on-screen windows at or above the main menu level, i.e. anything
   that might be drawn over the captured display. */
static void list_windows(void) {
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    printf("windows (shielding level %d):\n", (int)CGShieldingWindowLevel());
    if (!list) { printf("  (no window list)\n"); return; }
    for (CFIndex i = 0; i < CFArrayGetCount(list); i++) {
        CFDictionaryRef w = CFArrayGetValueAtIndex(list, i);
        int layer = 0; CFNumberGetValue(CFDictionaryGetValue(w, kCGWindowLayer), kCFNumberIntType, &layer);
        if (layer < kCGMainMenuWindowLevel) continue;
        char owner[128] = "?";
        CFStringRef o = CFDictionaryGetValue(w, kCGWindowOwnerName);
        if (o) CFStringGetCString(o, owner, sizeof owner, kCFStringEncodingUTF8);
        CGRect b = CGRectZero;
        CFDictionaryRef bd = CFDictionaryGetValue(w, kCGWindowBounds);
        if (bd) CGRectMakeWithDictionaryRepresentation(bd, &b);
        printf("  layer %11d  %-24s %5.0f,%-4.0f %4.0fx%-4.0f\n", layer, owner, b.origin.x, b.origin.y, b.size.width, b.size.height);
    }
    CFRelease(list);
    fflush(stdout);
}

static void release_display(void) {
    if (ctx) { CGLSetCurrentContext(NULL); CGLClearDrawable(ctx); CGLDestroyContext(ctx); ctx = NULL; }
    CGReleaseAllDisplays();
}
static void on_signal(int s) { (void)s; running = 0; }

static int setup_display(int *sw, int *sh) {
    CGDirectDisplayID d = CGMainDisplayID();
    if (CGDisplayCapture(d) != kCGErrorSuccess) { fprintf(stderr, "can't capture display\n"); return -1; }
    atexit(release_display);
    CGLPixelFormatAttribute attrs[] = {
        kCGLPFAFullScreen, kCGLPFADoubleBuffer, kCGLPFABackingStore, kCGLPFAAccelerated, kCGLPFANoRecovery,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)24,
        kCGLPFADisplayMask, (CGLPixelFormatAttribute)CGDisplayIDToOpenGLDisplayMask(d),
        (CGLPixelFormatAttribute)0 };
    CGLPixelFormatObj pf; GLint npf;
    if (CGLChoosePixelFormat(attrs, &pf, &npf) || !pf) { fprintf(stderr, "no pixel format\n"); return -1; }
    if (CGLCreateContext(pf, NULL, &ctx)) { fprintf(stderr, "no context\n"); return -1; }
    CGLDestroyPixelFormat(pf);
    CGLSetCurrentContext(ctx);
    if (CGLSetFullScreen(ctx)) { fprintf(stderr, "CGLSetFullScreen failed\n"); return -1; }
    GLint one = 1; CGLSetParameter(ctx, kCGLCPSwapInterval, &one);
    *sw = (int)CGDisplayPixelsWide(d); *sh = (int)CGDisplayPixelsHigh(d);
    glViewport(0, 0, *sw, *sh);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, *sw, *sh, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_DITHER);
    return 0;
}


int main(int argc, char **argv) {
    int use_input = 0; double list_windows_at = 0;
    double seconds = 0; snap_at = -1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--snapshot") && i + 2 < argc) { snap_at = atof(argv[++i]); snap_path = argv[++i]; }
        else if (!strcmp(argv[i], "--snapshots") && i + 1 < argc) snap_count = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--input")) use_input = 1;
        else if (!strcmp(argv[i], "--no-jitter-buffer")) jitter_buffer = 0;
        else if (!strcmp(argv[i], "--no-lazy-sync")) lazy_sync = 0;
        else if (!strcmp(argv[i], "--no-cache-flush")) cache_flush = 0;
        else if (!strcmp(argv[i], "--video-565")) video_565 = 1;
        else if (!strcmp(argv[i], "--no-audio")) audio_on = 0;
        else if (!strcmp(argv[i], "--wait") && i + 1 < argc) wait_limit_s = atof(argv[++i]);
        else if (!strcmp(argv[i], "--volume-test") && i + 1 < argc) {   /* set, hold 2 s, restore */
            volume_apply((float)atof(argv[++i]), 0);
            { Float32 rv = -1; UInt32 rm = 0; if (vol_nelem) vol_get(&rv, &rm); printf("volume: reads back %.0f%%\n", rv * 100); fflush(stdout); }
            sleep(6); volume_restore(); return 0; }
        else if (!strcmp(argv[i], "--alert-test") && i + 1 < argc) {   /* render the alert to a raw ARGB file */
            uint8_t *a = alert_render(); FILE *f = a ? fopen(argv[++i], "wb") : NULL;
            if (f) { fwrite(a, 4, (size_t)ALERT_W * ALERT_H, f); fclose(f); printf("alert %dx%d\n", ALERT_W, ALERT_H); }
            return f ? 0 : 1; }
        else if (!strcmp(argv[i], "--audio-delay") && i + 1 < argc) audio_delay_ms = atof(argv[++i]);
        else if (!strcmp(argv[i], "--no-verify")) verify = 0;
        else if (!strcmp(argv[i], "--display-rt")) display_rt = 1;
        else if (!strcmp(argv[i], "--display-normal")) display_rt = 0;
        else if (!strcmp(argv[i], "--bus-courtesy")) bus_courtesy = 1;
        else if (!strcmp(argv[i], "--decoder-budget") && i + 1 < argc) decoder_comp_us = atof(argv[++i]) * 1000;
        else if (!strcmp(argv[i], "--decoder-prio") && i + 1 < argc) {   /* rt, or a precedence like -4, 0, 4 */
            const char *v = argv[++i]; decoder_prio = !strcmp(v, "rt") ? 100 : atoi(v); }
        else if (!strcmp(argv[i], "--windows")) list_windows_at = 3;
    }

    for (int b = 0; b < NBUFS; b++) {
        tiles_mem[b] = valloc((size_t)N_SLOTS * TILE * TILE * 2);
        memset(tiles_mem[b], 0, (size_t)N_SLOTS * TILE * TILE * 2);
        for (int i = 0; i < N_TILES; i++)    /* dark checkerboard until data arrives (host models it too) */
            for (int y = 0; y < tile_h(i); y++)
                for (int x = 0; x < tile_w(i); x++) TILE_SLOT(b, i)[y * TILE + x] = start_color(i);
    }
    for (int b = 0; b < VNB; b++) { vmem[b] = valloc((size_t)VIDEO_MAX_W * VIDEO_MAX_H * 4); memset(vmem[b], 0, (size_t)VIDEO_MAX_W * VIDEO_MAX_H * 4); }
    for (int k = 0; k < 3; k++) vin_buf[k] = valloc(VIDEO_MAX_BYTES);
    pool_mem = valloc((size_t)NBUF * TBUF);
    for (int i = 0; i < NBUF; i++) pool_free[pool_n++] = pool_mem + (size_t)i * TBUF;

    signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
    int sw, sh;
    if (setup_display(&sw, &sh)) return 1;
    printf("display %dx%d, %s\n", sw, sh, glGetString(GL_RENDERER));
    fflush(stdout);

    GLuint tex[NBUFS][N_ATLAS];
    glEnable(RECT);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, TILE);
    for (int b = 0; b < NBUFS; b++) {
    glGenTextures(N_ATLAS, tex[b]);
    for (int k = 0; k < N_ATLAS; k++) {
        glBindTexture(RECT, tex[b][k]);
        glTexParameteri(RECT, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(RECT, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(RECT, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(RECT, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        uint16_t *mem = TILE_SLOT(b, k * ATLAS_TILES);
        glTextureRangeAPPLE(RECT, ATLAS_TILES * TILE * TILE * 2, mem);
        glTexParameteri(RECT, GL_TEXTURE_STORAGE_HINT_APPLE, GL_STORAGE_SHARED_APPLE);
        glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_TRUE);
        glTexImage2D(RECT, 0, GL_RGB5, TILE, ATLAS_TILES * TILE, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, mem);
    }
    }
    if (glGetError()) printf("warning: GL error during texture setup\n");

    GLuint fence; glGenFencesAPPLE(1, &fence);

    pthread_t rt, dt;
    alert_px = alert_render();               /* HITheme drawing: main thread, before the others start */
    pthread_create(&rt, NULL, receive_thread, NULL);
    pthread_create(&dt, NULL, decode_thread, NULL);
    pthread_t vt; pthread_create(&vt, NULL, video_thread, NULL);
    if (audio_on) audio_start();
    GLuint vtex[VNB]; int vtex_w[VNB] = { 0 }, vtex_h[VNB] = { 0 };
    glGenTextures(VNB, vtex);
    uint32_t video_shown = 0, vhist[5] = { 0 }; double video_last_t = 0;
    pthread_t it;
    /* With --input the iMac's own cursor is the pointer (instant feedback). Without it, the
       Mac's pointer arrives drawn into the frames, so the idle local cursor is hidden. */
    if (use_input) pthread_create(&it, NULL, input_thread, NULL);
    else { CGDisplayHideCursor(kCGDirectMainDisplay); printf("input forwarding off (--input enables it); local cursor hidden\n"); }

    static uint32_t shown_ver[N_TILES];         /* version of each tile in the GL back buffer */
    memset(shown_ver, 0xFF, sizeof shown_ver);  /* first frame draws everything */
    uint32_t tiles_drawn = 0;
    double lat_sum = 0, lat_max = 0, lat_min = 1e9; int lat_n = 0;
    if (display_rt) set_realtime(16687, 3000);  /* light (~8% CPU) but must run on time */
    double start = now_us(), next_report = start + 1e6;
    uint32_t last_applied = 0, last_frames = 0, last_bytes = 0;
    uint64_t cb0, ct0; cpu_ticks(&cb0, &ct0);
    while (running) {
        if (CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, KEY_Q) &&      /* backup for the tap */
            CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, KEY_COMMAND) &&
            CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, KEY_OPTION) &&
            CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, KEY_CONTROL)) break;
        /* Take a newly finished frame, if any. Safe: the GPU passed the fence of our last
           draw, so nothing reads the old front any more. No new frame: draw nothing (the
           screen keeps showing the last one, and the GPU and memory bus stay idle). */
        static int first_draw = 1;               /* the starting checkerboard, before any frame */
        int have_new = first_draw; first_draw = 0;
        /* Jitter buffer: show the oldest finished frame once a second one is waiting, or once
           it has waited a full refresh. A frame that arrives a little late is then covered,
           and motion advances exactly one frame per refresh (instead of stalling and then
           jumping). Costs up to one refresh of latency; --no-jitter-buffer shows frames at once. */
        pthread_mutex_lock(&flip_lock);
        if (qn > 0 && (!jitter_buffer || qn >= 2 || now_us() - qtime[0] >= refresh_us)) {
            front = queue[0];
            memmove(queue, queue + 1, (qn - 1) * sizeof queue[0]);
            memmove(qtime, qtime + 1, (qn - 1) * sizeof qtime[0]);
            qn--; flips++;
            front_input_seq = buf_input_seq[front];
            have_new = 1;
        }
        pthread_mutex_unlock(&flip_lock);
        int have_video = 0;
        pthread_mutex_lock(&vlock);
        if (vqn > 0 && (vqn >= 2 || now_us() - vqtime[0] >= refresh_us * 0.5)) {   /* old front's last draw passed its fence */
            vfront = vq[0]; memmove(vq, vq + 1, (vqn - 1) * sizeof vq[0]); memmove(vqtime, vqtime + 1, (vqn - 1) * sizeof vqtime[0]);
            vqn--; have_video = 1;
        }
        pthread_mutex_unlock(&vlock);
        {   static int dimmed;                   /* the Mac went quiet: darken what's shown */
            if (host_quiet && !dimmed) {
                glDisable(RECT); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glColor4f(0, 0, 0, 0.6f);
                glBegin(GL_QUADS); glVertex2i(0, 0); glVertex2i(FB_W, 0); glVertex2i(FB_W, FB_H); glVertex2i(0, FB_H); glEnd();
                glColor4f(1, 1, 1, 1); glEnable(RECT);
                if (alert_px) {                  /* the Aqua alert, centred (premultiplied alpha) */
                    static GLuint atex;
                    if (!atex) {
                        glGenTextures(1, &atex); glBindTexture(RECT, atex);
                        glTexParameteri(RECT, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                        glTexParameteri(RECT, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                        glPixelStorei(GL_UNPACK_ROW_LENGTH, ALERT_W);
                        glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_FALSE);
                        glTexImage2D(RECT, 0, GL_RGBA8, ALERT_W, ALERT_H, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, alert_px);
                        glPixelStorei(GL_UNPACK_ROW_LENGTH, TILE);
                    } else glBindTexture(RECT, atex);
                    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                    int ax = (FB_W - ALERT_W) / 2, ay = (FB_H - ALERT_H) / 2 - 60;
                    glBegin(GL_QUADS);
                    glTexCoord2f(0, 0);             glVertex2i(ax, ay);
                    glTexCoord2f(ALERT_W, 0);       glVertex2i(ax + ALERT_W, ay);
                    glTexCoord2f(ALERT_W, ALERT_H); glVertex2i(ax + ALERT_W, ay + ALERT_H);
                    glTexCoord2f(0, ALERT_H);       glVertex2i(ax, ay + ALERT_H);
                    glEnd();
                }
                glDisable(GL_BLEND);
                glFinish();
                if (snap_path) take_snapshot();      /* a test run's snapshot shows the alert */
                CGLFlushDrawable(ctx); dimmed = 1;
            } else if (!host_quiet && dimmed) {  /* back: the next frame redraws every tile */
                memset(shown_ver, 0xFF, sizeof shown_ver); dimmed = 0;
            }
        }
        if (!have_new && !have_video) { saw_empty = 1; usleep(1000); goto housekeeping; }
        {
        gpu_busy = 1;
        int fb = front;                          /* only this thread changes front */
        uint32_t seq_drawn = front_input_seq;    /* newest input whose effect this draw shows */
        /* Only tiles that changed since the last presented frame are drawn: with a backing
           store, the back buffer still holds the previous frame after each swap. Drawing all
           345 tiles made the GPU fetch the whole screen over AGP every refresh (~11 ms),
           which overran the refresh once the decoder competed for memory bandwidth. */
        int drew_under_video = 0;
        for (int k = 0; k < N_ATLAS; k++) {
            int bound = 0;
            for (int i = k * ATLAS_TILES; i < (k + 1) * ATLAS_TILES && i < N_TILES; i++) {
                if (buf_ver[fb][i] == shown_ver[i]) continue;
                shown_ver[i] = buf_ver[fb][i]; tiles_drawn++;
                if (!bound) { glBindTexture(RECT, tex[fb][k]); glBegin(GL_QUADS); bound = 1; }
                int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE, w = tile_w(i), h = tile_h(i);
                {   const uint16_t *v = buf_vrect[fb];
                    if (v[2] && x0 < v[0] + v[2] && x0 + w > v[0] && y0 < v[1] + v[3] && y0 + h > v[1]) drew_under_video = 1; }
                float ty = (float)((i - k * ATLAS_TILES) * TILE);
                int sc = tile_scale[fb][i];
                if (!sc) {                       /* 1:1, texel centres exactly on pixels */
                    glTexCoord2f(0, ty);     glVertex2i(x0, y0);
                    glTexCoord2f(w, ty);     glVertex2i(x0 + w, y0);
                    glTexCoord2f(w, ty + h); glVertex2i(x0 + w, y0 + h);
                    glTexCoord2f(0, ty + h); glVertex2i(x0, y0 + h);
                } else {                         /* upscaled: inset half a texel so GL_LINEAR
                                                    never blends in the next tile's slot */
                    float f = 1.0f / (1 << sc), u1 = w * f - 0.5f, v0 = ty + 0.5f, v1 = ty + h * f - 0.5f;
                    glTexCoord2f(0.5f, v0); glVertex2i(x0, y0);
                    glTexCoord2f(u1, v0);   glVertex2i(x0 + w, y0);
                    glTexCoord2f(u1, v1);   glVertex2i(x0 + w, y0 + h);
                    glTexCoord2f(0.5f, v1); glVertex2i(x0, y0 + h);
                }
            }
            if (bound) glEnd();
        }
        /* The video picture goes over its rectangle when a new one is ready, or when tiles
           partly under it were just redrawn; only while the shown frame says that rectangle
           is active (a picture decoded after the video stopped must not cover fresh tiles). */
        const uint16_t *vrc = buf_vrect[fb];
        VideoHdr vfh = vbuf_hdr[vfront];
        int vmatch = vrc[2] && (vtex_w[vfront] || have_video) && vfh.x == vrc[0] && vfh.y == vrc[1] && vfh.w == vrc[2] && vfh.h == vrc[3];
        if (vmatch && (have_video || drew_under_video)) {   /* the video picture, scaled over its rectangle */
            int b = vfront; VideoHdr vh = vbuf_hdr[b];
            glBindTexture(RECT, vtex[b]);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, vh.jw);
            if (vtex_w[b] != vh.jw || vtex_h[b] != vh.jh) {   /* sized to the picture: the driver DMAs all of it */
                glTexParameteri(RECT, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(RECT, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(RECT, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(RECT, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTextureRangeAPPLE(RECT, VIDEO_MAX_W * VIDEO_MAX_H * 4, vmem[b]);
                glTexParameteri(RECT, GL_TEXTURE_STORAGE_HINT_APPLE, GL_STORAGE_SHARED_APPLE);
                glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_TRUE);
                if (video_565) glTexImage2D(RECT, 0, GL_RGB5, vh.jw, vh.jh, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, vmem[b]);
                else glTexImage2D(RECT, 0, GL_RGB8, vh.jw, vh.jh, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, vmem[b]);
                vtex_w[b] = vh.jw; vtex_h[b] = vh.jh;
            } else if (have_video) {
                if (video_565) glTexSubImage2D(RECT, 0, 0, 0, vh.jw, vh.jh, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, vmem[b]);
                else glTexSubImage2D(RECT, 0, 0, 0, vh.jw, vh.jh, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, vmem[b]);
            }
            glPixelStorei(GL_UNPACK_ROW_LENGTH, TILE);
            glBegin(GL_QUADS);
            glTexCoord2f(0, 0);           glVertex2i(vh.x, vh.y);
            glTexCoord2f(vh.jw, 0);       glVertex2i(vh.x + vh.w, vh.y);
            glTexCoord2f(vh.jw, vh.jh);   glVertex2i(vh.x + vh.w, vh.y + vh.h);
            glTexCoord2f(0, vh.jh);       glVertex2i(vh.x, vh.y + vh.h);
            glEnd();
        }
        glSetFenceAPPLE(fence);
        glFlush();
        {   double c0 = thread_cpu_us();
            glFinishFenceAPPLE(fence);       /* GPU has finished reading the tile textures */
            fence_us += thread_cpu_us() - c0; }
        gpu_busy = 0;
        if (snap_path && (now_us() - start) > snap_at * 1e6) take_snapshot();
        {   double c0 = thread_cpu_us();
            CGLFlushDrawable(ctx);           /* swap (a copy, with the backing store) at vblank */
            flush_us += thread_cpu_us() - c0; }
        frames_presented++;
        if (have_video) {
            double tv = now_us();
            if (video_last_t > 0) { int r = (int)((tv - video_last_t) / refresh_us + 0.5); vhist[r < 1 ? 1 : r > 4 ? 4 : r]++; }
            video_last_t = tv; video_shown++;
        }
        if (have_new) {   /* judder: was every refresh a new frame (repeats), and every host frame shown (skips)? */
            static double last_t; static uint32_t last_frame;
            double t_now = now_us();
            uint32_t fr = buf_frame[fb];
            if (last_t > 0 && fr > last_frame && fr - last_frame < 30) {
                int refreshes = (int)((t_now - last_t) / refresh_us + 0.5);
                ival_hist[refreshes < 1 ? 1 : refreshes > 4 ? 4 : refreshes]++;
                if (refreshes > 1 && refreshes < 30) {
                    judder_repeats += refreshes - 1;
                    if (saw_empty) repeats_starved += refreshes - 1; else repeats_overrun += refreshes - 1;
                }
                if (fr - last_frame > 1) judder_skips += fr - last_frame - 1;
                judder_frames++;
            }
            last_t = t_now; last_frame = fr; saw_empty = 0;
        }
        static uint32_t seq_measured;
        if (seq_drawn > seq_measured && seq_drawn <= in_seq && in_seq - seq_drawn < 1024) {
            double lat = (now_us() - in_sent_us[seq_drawn % 1024]) / 1000.0;   /* captured -> on screen */
            lat_sum += lat; lat_n++; if (lat > lat_max) lat_max = lat; if (lat < lat_min) lat_min = lat;
            seq_measured = seq_drawn;
        }
        }
    housekeeping:;
        double t = now_us();
        if (list_windows_at > 0 && t - start > list_windows_at * 1e6) { list_windows(); list_windows_at = 0; }
        if (t >= next_report) {
            next_report += 1e6;
            uint64_t cb1, ct1; cpu_ticks(&cb1, &ct1);
            double sys_cpu = ct1 > ct0 ? 100.0 * (cb1 - cb0) / (ct1 - ct0) : 0; cb0 = cb1; ct0 = ct1;
            int scaled = 0; for (int i = 0; i < N_TILES; i++) scaled += tile_scale[front][i] != 0;
            if (lat_n) {
                printf("input: %u events/s | input-to-screen %d samples: avg %.1f ms, min %.1f, max %.1f\n",
                       in_events, lat_n, lat_sum / lat_n, lat_min, lat_max);
                lat_sum = lat_max = 0; lat_min = 1e9; lat_n = 0;
            }
            in_events = 0;
            if (judder_frames) printf("judder: %u new frames, %u repeated refreshes (%u no frame ready, %u display "
                                      "overran), %u skipped frames | decoded frames bunched %u, gapped %u | "
                                      "frame held 1:%u 2:%u 3:%u 4+:%u refreshes\n",
                                      judder_frames, judder_repeats, repeats_starved, repeats_overrun, judder_skips,
                                      done_bunched, done_gapped, ival_hist[1], ival_hist[2], ival_hist[3], ival_hist[4]);
            memset(ival_hist, 0, sizeof ival_hist);
            done_bunched = done_gapped = 0; repeats_starved = repeats_overrun = 0;
            if (lag_n) printf("frame ends: arrived gapped %u | decoded after arrival: avg %.1f ms, max %.1f ms, %u over 10 ms\n",
                              arrive_gapped, lag_sum_us / lag_n / 1000, lag_max_us / 1000, lag_over10);
            arrive_gapped = 0; lag_sum_us = lag_max_us = 0; lag_n = lag_over10 = 0;
            if (video_decoded || video_shown) {
                printf("video: decoded %u/s (%.1f ms each), shown %u/s, dropped %u | held 1:%u 2:%u 3:%u 4+:%u refreshes\n",
                       video_decoded, video_decoded ? video_decode_us / video_decoded / 1000 : 0, video_shown, video_dropped,
                       vhist[1], vhist[2], vhist[3], vhist[4]);
                video_decoded = video_dropped = video_shown = 0; video_decode_us = 0; memset(vhist, 0, sizeof vhist);
            }
            audio_check_rate();
            if (ast_packets || ast_underruns) {
                printf("audio: %u packets/s, buffer %.0f ms (target %.0f), underruns %u, gaps %u, catch-ups %u, speed %+.2f%%, restarts %u, %d Hz\n",
                       ast_packets, ast_fill_n ? ast_fill_sum / ast_fill_n : 0, audio_delay_ms, ast_underruns, ast_gaps, ast_resyncs,
                       ast_fill_n ? (ast_ratio_sum / ast_fill_n - 1) * 100 : 0, ast_resets, a_rate);
                ast_packets = ast_underruns = ast_gaps = ast_resets = ast_resyncs = 0; ast_fill_sum = ast_ratio_sum = 0; ast_fill_n = 0;
            }
            printf("decoder held off for the GPU: %.0f ms/s\n", bus_wait_us / 1000); bus_wait_us = 0;
            printf("worst frame: %.1f ms wall, %.1f ms on CPU | copies %.1f, tiles %.1f, sync %.1f ms\n",
                   worst_wall / 1000, worst_cpu / 1000, worst_copy / 1000, worst_tile / 1000, worst_sync / 1000);
            worst_wall = worst_cpu = worst_copy = worst_tile = worst_sync = 0;
            {   static int32_t f0, cow0, pi0;                 /* this process's VM faults */
                task_events_info_data_t ev; mach_msg_type_number_t en = TASK_EVENTS_INFO_COUNT;
                task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&ev, &en);
                printf("vm: %d faults/s (%d copy-on-write, %d page-ins)\n", ev.faults - f0, ev.cow_faults - cow0, ev.pageins - pi0);
                f0 = ev.faults; cow0 = ev.cow_faults; pi0 = ev.pageins; }
            {   static double disp0, dec0; double disp = thread_cpu_us(), dec = decoder_cpu_us;
                printf("thread CPU ms/s: display %.0f (of which fence wait %.0f, flush %.0f), decoder %.0f\n",
                       (disp - disp0) / 1000, fence_us / 1000, flush_us / 1000, (dec - dec0) / 1000);
                disp0 = disp; dec0 = dec; fence_us = flush_us = 0; }
            judder_frames = judder_repeats = judder_skips = 0;
            printf("buffers: %u swaps/s, %u frames superseded, %u tiles synced/s (%u of them lazily, %u syncs skipped), "
                   "%u tiles drawn/s | decoder ms/s: work %.0f, syncing %.0f\n", flips, superseded, sync_tiles + sync_lazy_tiles,
                   sync_lazy_tiles, sync_skipped, tiles_drawn, busy_us / 1000, sync_us / 1000);
            sync_lazy_tiles = sync_skipped = 0;
            tiles_drawn = 0;
            flips = sync_tiles = superseded = 0; busy_us = sync_us = 0;
            printf("present %3u fps | cpu %3.0f%% | tiles %4u/s applied, %u dropped total (%u pool-empty) | "
                   "%5.2f MB/s | %3d tiles scaled | host frame %u, applied %u\n",
                   frames_presented - last_frames, sys_cpu, rx.tiles_applied - last_applied, rx.tiles_dropped,
                   rx.pool_empty, (rx.bytes - last_bytes) / 1e6, scaled, rx.last_frame, applied_frame);
            fflush(stdout);
            last_frames = frames_presented; last_applied = rx.tiles_applied; last_bytes = rx.bytes;
        }
        if (seconds > 0 && t - start > seconds * 1e6) break;
    }
    running = 0;
    pthread_join(rt, NULL);
    pthread_mutex_lock(&rq_lock); pthread_cond_broadcast(&rq_cond); pthread_mutex_unlock(&rq_lock);
    pthread_join(dt, NULL);
    pthread_mutex_lock(&vlock); pthread_cond_broadcast(&vcond); pthread_mutex_unlock(&vlock);
    pthread_join(vt, NULL);
    if (use_input) pthread_join(it, NULL);
    printf("exit: %u frames presented, %u tiles applied, %u dropped, %u bad packets\n",
           frames_presented, rx.tiles_applied, rx.tiles_dropped, rx.bad_packets);
    return 0;
}
