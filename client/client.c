/* iMac G4 display-bridge client.
 *
 *   client [--seconds N] [--snapshot SECS PATH] [--upload agp|copy]
 *
 * Threads:
 * - Receive (real-time, big socket buffer): reassembles tile chunks into buffers from a
 *   pool and hands completed tiles to the decoder by pointer. It does no decoding.
 * - Decode (precedence -4, just below the display): LZ4 RGB565 straight into the tile's
 *   slot in a tile-major framebuffer, then marks the tile dirty. No intermediate copies.
 * - Main/display (normal priority): full-screen CGL on the captured display, synced to
 *   vblank. (As a real-time thread, its vblank wait starved the decoder.)
 *     --upload agp (default): the tile slots ARE the textures. 12 "atlas" textures of
 *       31 tiles each use client storage + GL_STORAGE_SHARED_APPLE, so the GPU reads
 *       tile memory over AGP when drawing. No glTexSubImage, so no copy and no waiting
 *       for the GPU (copy mode blocked ~13 ms on some frames). Drawn as 345 quads.
 *     --upload copy: one screen-sized texture; dirty tiles copied with glTexSubImage2D.
 * Esc quits (polled with CGEventSourceKeyState), as do SIGINT/SIGTERM and --seconds.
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
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include "bridge_proto.h"
#include "lz4.h"

#define RECT GL_TEXTURE_RECTANGLE_EXT
#define KEY_ESCAPE 53

/* Tile slots are always TILE x TILE (edge tiles padded, protocol v2). */
#define ATLAS_TILES 31                               /* 31 x 64 = 1984 <= max rect size 2046 */
#define N_ATLAS ((N_TILES + ATLAS_TILES - 1) / ATLAS_TILES)   /* 12 */
#define N_SLOTS (N_ATLAS * ATLAS_TILES)

static inline int tile_w(int i) { int x0 = (i % TILES_X) * TILE; return FB_W - x0 < TILE ? FB_W - x0 : TILE; }
static inline int tile_h(int i) { int y0 = (i / TILES_X) * TILE; return FB_H - y0 < TILE ? FB_H - y0 : TILE; }

/* ---------------- shared state ---------------- */
/* Tile-major framebuffer: tile i is a contiguous 64x64 block, exactly LZ4's output
   layout, so tiles decode in place. In agp mode this memory is also the texture memory. */
static uint16_t *tiles;
#define TILE_SLOT(i) (tiles + (size_t)(i) * TILE * TILE)
static uint8_t dirty[N_TILES];
static pthread_mutex_t dirty_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int running = 1;

static struct {
    volatile uint32_t tiles_applied, tiles_dropped, pool_empty, packets, bad_packets, bytes, last_frame;
    volatile uint32_t decode_us;
} rx;
static volatile uint32_t frames_presented, upload_us, upload_max_us, slow_uploads;
static volatile uint32_t upload_max_cpu_us, upload_max_tiles;   /* for the worst frame each second */

static void cpu_ticks(uint64_t *busy, uint64_t *total) {   /* whole machine */
    host_cpu_load_info_data_t li; mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&li, &n);
    *busy = (uint64_t)li.cpu_ticks[CPU_STATE_USER] + li.cpu_ticks[CPU_STATE_SYSTEM] + li.cpu_ticks[CPU_STATE_NICE];
    *total = *busy + li.cpu_ticks[CPU_STATE_IDLE];
}

/* CPU time this thread has used: wall time minus this = time preempted or blocked. */
static double thread_cpu_us(void) {
    thread_basic_info_data_t bi; mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    mach_port_t t = mach_thread_self();
    thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&bi, &n);
    mach_port_deallocate(mach_task_self(), t);
    return bi.user_time.seconds * 1e6 + bi.user_time.microseconds + bi.system_time.seconds * 1e6 + bi.system_time.microseconds;
}

static double now_us(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1000.0;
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

typedef struct { uint16_t idx, total; uint8_t codec; uint8_t *buf; } Ready;
#define RQ NBUF                                      /* can hold every buffer in the pool */
static Ready rq[RQ];
static unsigned rq_head, rq_tail;
static pthread_mutex_t rq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rq_cond = PTHREAD_COND_INITIALIZER;

static void enqueue_tile(int idx, Pending *p) {
    pthread_mutex_lock(&rq_lock);
    Ready *r = &rq[rq_head % RQ];
    r->idx = (uint16_t)idx; r->total = p->total; r->codec = p->codec; r->buf = p->buf;
    rq_head++;
    pthread_cond_signal(&rq_cond);
    pthread_mutex_unlock(&rq_lock);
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
static void apply_tile(const Ready *r) {
    int i = r->idx, raw = TILE_MAX_BYTES;
    uint16_t *dst = TILE_SLOT(i);
    if (r->codec == CODEC_RAW565) {
        if (r->total != raw) { rx.tiles_dropped++; return; }
        memcpy(dst, r->buf, raw);
    } else if (r->codec == CODEC_LZ4_565) {
        double t0 = now_us();
        int n = LZ4_decompress_safe((const char *)r->buf, (char *)dst, r->total, raw);
        rx.decode_us += (uint32_t)(now_us() - t0);
        if (n != raw) { rx.tiles_dropped++; return; }
    } else { rx.tiles_dropped++; return; }
    pthread_mutex_lock(&dirty_lock);
    dirty[i] = 1;
    pthread_mutex_unlock(&dirty_lock);
    rx.tiles_applied++;
}

static int use_agp = 1;

static void *decode_thread(void *arg) {
    (void)arg;
    set_precedence(-4);
    for (;;) {
        pthread_mutex_lock(&rq_lock);
        while (rq_head == rq_tail && running) pthread_cond_wait(&rq_cond, &rq_lock);
        if (!running) { pthread_mutex_unlock(&rq_lock); return NULL; }
        Ready r = rq[rq_tail % RQ];
        rq_tail++;
        pthread_mutex_unlock(&rq_lock);
        apply_tile(&r);
        pool_put(r.buf);
    }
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
    double next_stats = now_us() + 1e6;
    while (running) {
        struct sockaddr_in from; socklen_t fl = sizeof from;
        ssize_t n = recvfrom(s, pkt, sizeof pkt, 0, (struct sockaddr *)&from, &fl);
        if (n >= (ssize_t)sizeof(PktHdr)) {
            PktHdr h; memcpy(&h, pkt, sizeof h);
            if (ntohs(h.magic) != BRIDGE_MAGIC || h.version != BRIDGE_VERSION) { rx.bad_packets++; continue; }
            rx.packets++; rx.bytes += (uint32_t)n;
            host = from; host.sin_port = htons(BRIDGE_PORT_HOST); have_host = 1;
            uint32_t frame = ntohl(h.frame);
            rx.last_frame = frame;
            if (h.type == PKT_TILES) {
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
                m.st.decode_us_per_s = htonl(rx.decode_us); m.st.upload_us_per_s = htonl(upload_us);
                sendto(s, &m, sizeof m, 0, (struct sockaddr *)&host, sizeof host);
            }
            rx.decode_us = 0; upload_us = 0;
        }
    }
    close(s);
    return NULL;
}

/* ---------------- display ---------------- */
static CGLContextObj ctx;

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
        kCGLPFAFullScreen, kCGLPFADoubleBuffer, kCGLPFAAccelerated, kCGLPFANoRecovery,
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
    CGDisplayHideCursor(d);
    return 0;
}

static void upload_dirty(void) {
    static uint8_t snap[N_TILES];
    int count = 0;
    pthread_mutex_lock(&dirty_lock);
    for (int i = 0; i < N_TILES; i++) { snap[i] = dirty[i]; count += dirty[i]; }
    memset(dirty, 0, sizeof dirty);
    pthread_mutex_unlock(&dirty_lock);
    if (!count) return;
    double t0 = now_us(), c0 = thread_cpu_us();
    if (!use_agp)
        for (int i = 0; i < N_TILES; i++) {
            if (!snap[i]) continue;
            glTexSubImage2D(RECT, 0, (i % TILES_X) * TILE, (i / TILES_X) * TILE, tile_w(i), tile_h(i),
                            GL_RGB, GL_UNSIGNED_SHORT_5_6_5, TILE_SLOT(i));
        }
    /* agp mode: nothing to do; the GPU reads the tile memory directly at draw time. */
    uint32_t dt = (uint32_t)(now_us() - t0);
    upload_us += dt;
    if (dt > upload_max_us) { upload_max_us = dt; upload_max_cpu_us = (uint32_t)(thread_cpu_us() - c0); upload_max_tiles = count; }
    if (dt > 8000) slow_uploads++;
}

int main(int argc, char **argv) {
    double seconds = 0, snap_at = -1; const char *snap_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--snapshot") && i + 2 < argc) { snap_at = atof(argv[++i]); snap_path = argv[++i]; }
        else if (!strcmp(argv[i], "--upload") && i + 1 < argc) use_agp = strcmp(argv[++i], "copy") != 0;
    }

    tiles = valloc((size_t)N_SLOTS * TILE * TILE * 2);
    memset(tiles, 0, (size_t)N_SLOTS * TILE * TILE * 2);
    for (int i = 0; i < N_TILES; i++) {      /* dark checkerboard until data arrives */
        uint16_t c = ((i % TILES_X) ^ (i / TILES_X)) & 1 ? 0x2104 : 0x1082;
        for (int k = 0; k < TILE * TILE; k++) TILE_SLOT(i)[k] = c;
        dirty[i] = 1;
    }
    pool_mem = valloc((size_t)NBUF * TBUF);
    for (int i = 0; i < NBUF; i++) pool_free[pool_n++] = pool_mem + (size_t)i * TBUF;

    signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
    int sw, sh;
    if (setup_display(&sw, &sh)) return 1;
    printf("display %dx%d, %s, upload mode %s\n", sw, sh, glGetString(GL_RENDERER), use_agp ? "agp" : "copy");
    fflush(stdout);

    GLuint tex[N_ATLAS];
    glEnable(RECT);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, TILE);
    glGenTextures(use_agp ? N_ATLAS : 1, tex);
    for (int k = 0; k < (use_agp ? N_ATLAS : 1); k++) {
        glBindTexture(RECT, tex[k]);
        glTexParameteri(RECT, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(RECT, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(RECT, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(RECT, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (use_agp) {
            uint16_t *mem = TILE_SLOT(k * ATLAS_TILES);
            glTextureRangeAPPLE(RECT, ATLAS_TILES * TILE * TILE * 2, mem);
            glTexParameteri(RECT, GL_TEXTURE_STORAGE_HINT_APPLE, GL_STORAGE_SHARED_APPLE);
            glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_TRUE);
            glTexImage2D(RECT, 0, GL_RGB5, TILE, ATLAS_TILES * TILE, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, mem);
        } else {
            glTexImage2D(RECT, 0, GL_RGB5, FB_W, FB_H, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
        }
    }
    if (glGetError()) printf("warning: GL error during texture setup\n");

    pthread_t rt, dt;
    pthread_create(&rt, NULL, receive_thread, NULL);
    pthread_create(&dt, NULL, decode_thread, NULL);

    double start = now_us(), next_report = start + 1e6;
    uint32_t last_applied = 0, last_frames = 0, last_bytes = 0;
    uint64_t cb0, ct0; cpu_ticks(&cb0, &ct0);
    while (running) {
        if (CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, KEY_ESCAPE)) break;
        upload_dirty();
        glClear(GL_COLOR_BUFFER_BIT);
        if (use_agp) {
            for (int k = 0; k < N_ATLAS; k++) {
                glBindTexture(RECT, tex[k]);
                glBegin(GL_QUADS);
                for (int i = k * ATLAS_TILES; i < (k + 1) * ATLAS_TILES && i < N_TILES; i++) {
                    int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE, w = tile_w(i), h = tile_h(i);
                    int ty = (i - k * ATLAS_TILES) * TILE;
                    glTexCoord2i(0, ty);     glVertex2i(x0, y0);
                    glTexCoord2i(w, ty);     glVertex2i(x0 + w, y0);
                    glTexCoord2i(w, ty + h); glVertex2i(x0 + w, y0 + h);
                    glTexCoord2i(0, ty + h); glVertex2i(x0, y0 + h);
                }
                glEnd();
            }
        } else {
            glBegin(GL_QUADS);
            glTexCoord2i(0, 0);       glVertex2i(0, 0);
            glTexCoord2i(FB_W, 0);    glVertex2i(FB_W, 0);
            glTexCoord2i(FB_W, FB_H); glVertex2i(FB_W, FB_H);
            glTexCoord2i(0, FB_H);    glVertex2i(0, FB_H);
            glEnd();
        }
        if (snap_path && (now_us() - start) > snap_at * 1e6) {   /* what's on screen, as a PPM */
            static uint8_t px[FB_W * FB_H * 3];
            glReadPixels(0, 0, FB_W, FB_H, GL_RGB, GL_UNSIGNED_BYTE, px);
            FILE *f = fopen(snap_path, "wb");
            if (f) {
                fprintf(f, "P6\n%d %d\n255\n", FB_W, FB_H);
                for (int y = FB_H - 1; y >= 0; y--) fwrite(px + y * FB_W * 3, 1, FB_W * 3, f);
                fclose(f); printf("snapshot written to %s\n", snap_path);
            }
            snap_path = NULL;
        }
        CGLFlushDrawable(ctx);               /* blocks to vblank (swap interval 1) */
        frames_presented++;
        double t = now_us();
        if (t >= next_report) {
            next_report += 1e6;
            uint64_t cb1, ct1; cpu_ticks(&cb1, &ct1);
            double sys_cpu = ct1 > ct0 ? 100.0 * (cb1 - cb0) / (ct1 - ct0) : 0; cb0 = cb1; ct0 = ct1;
            printf("present %3u fps | cpu %3.0f%% | tiles %4u/s applied, %u dropped total (%u pool-empty) | %5.2f MB/s | "
                   "worst upload %4.1f ms (%4.1f ms on-CPU, %u tiles), %u frames >8 ms | host frame %u\n",
                   frames_presented - last_frames, sys_cpu, rx.tiles_applied - last_applied, rx.tiles_dropped,
                   rx.pool_empty, (rx.bytes - last_bytes) / 1e6, upload_max_us / 1000.0, upload_max_cpu_us / 1000.0,
                   upload_max_tiles, slow_uploads, rx.last_frame);
            fflush(stdout);
            last_frames = frames_presented; last_applied = rx.tiles_applied; last_bytes = rx.bytes;
            upload_max_us = 0; slow_uploads = 0;
        }
        if (seconds > 0 && t - start > seconds * 1e6) break;
    }
    running = 0;
    pthread_join(rt, NULL);
    pthread_mutex_lock(&rq_lock); pthread_cond_broadcast(&rq_cond); pthread_mutex_unlock(&rq_lock);
    pthread_join(dt, NULL);
    printf("exit: %u frames presented, %u tiles applied, %u dropped, %u bad packets\n",
           frames_presented, rx.tiles_applied, rx.tiles_dropped, rx.bad_packets);
    return 0;
}
