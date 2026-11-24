/* Mac host for the iMac G4 display bridge: demo frames, no screen capture yet.
 *
 *   G4Bridge [--dest 192.168.2.3] [--demo ui|static|video] [--seconds N] [--fps 60]
 *            [--rate 90] [--trickle 6] [--dgram 8872] [--data DIR]
 *            [--no-flow] [--no-scale] [--no-copy] [--inflight 2]
 *
 * Each frame:
 *  1. Flow control: wait until the client has applied all but --inflight frames
 *     (PKT_FEEDBACK), so the host slows down instead of overrunning the G4.
 *  2. Render the demo (its animation follows wall-clock time, not frames sent).
 *  3. Scroll detection: per 64-px column strip, match row hashes against the host's model
 *     of the client screen to find a vertical shift; emit PKT_COPY ops and apply them to
 *     the model, so only newly exposed rows need sending.
 *  4. Diff tiles against the model. Tiles that changed in 3 of the last 4 rendered frames
 *     are "motion" and go at 1/2 resolution (1/4 if the frame is over its byte budget).
 *     Scaled tiles that have stopped changing are re-sent at full resolution.
 *  5. LZ4 each tile, pack into datagrams, pace at --rate, send FRAME_END.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include "bridge_proto.h"
#include "lz4.h"

static double now_us(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1000.0;
}
static void sleep_until(double t) {
    double d = t - now_us();
    if (d > 1500) usleep((useconds_t)(d - 1000));
    while (now_us() < t) {}
}

static inline int tile_w(int i) { int x0 = (i % TILES_X) * TILE; return FB_W - x0 < TILE ? FB_W - x0 : TILE; }
static inline int tile_h(int i) { int y0 = (i / TILES_X) * TILE; return FB_H - y0 < TILE ? FB_H - y0 : TILE; }

/* ---------------- demo content (RGB565 stored big-endian) ---------------- */
static uint16_t *base_code, *base_photo;
static uint16_t *cur;          /* frame just rendered */
static uint16_t *prev;         /* previous rendered frame (motion detection) */
static uint16_t *shown;        /* host's model of the client screen (source pixels) */
static uint8_t tile_scale_m[N_TILES];   /* scale the client shows each tile at */
static uint8_t motion_bits[N_TILES];    /* bit k = tile changed k frames ago */
static uint8_t scrolling[N_TILES];      /* frames left in which this tile counts as part of a scroll */

static inline uint16_t rgb565be(int r, int g, int b) {
    return htons((uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)));
}

static uint16_t *load_argb_as_565(const char *dir, const char *name) {
    char path[1024]; snprintf(path, sizeof path, "%s/%s.argb", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    size_t n = (size_t)FB_W * FB_H;
    uint8_t *argb = malloc(n * 4);
    if (fread(argb, 4, n, f) != n) { fprintf(stderr, "%s: short read\n", path); exit(1); }
    fclose(f);
    uint16_t *out = malloc(n * 2);
    for (size_t i = 0; i < n; i++) out[i] = rgb565be(argb[4 * i + 1], argb[4 * i + 2], argb[4 * i + 3]);
    free(argb);
    return out;
}

static void fill_rect(int x, int y, int w, int h, uint16_t c) {
    for (int j = y; j < y + h; j++) {
        if (j < 0 || j >= FB_H) continue;
        for (int i = x; i < x + w; i++) if (i >= 0 && i < FB_W) cur[j * FB_W + i] = c;
    }
}

static void draw_digit(int x, int y, int d, uint16_t c) {   /* seven segments a..g */
    static const uint8_t seg[10] = { 0x3F,0x06,0x5B,0x4F,0x66,0x6D,0x7D,0x07,0x7F,0x6F };
    const int W = 28, H = 48, T = 6;
    uint8_t s = seg[d % 10];
    if (s & 0x01) fill_rect(x, y, W, T, c);
    if (s & 0x02) fill_rect(x + W - T, y, T, H / 2, c);
    if (s & 0x04) fill_rect(x + W - T, y + H / 2, T, H / 2, c);
    if (s & 0x08) fill_rect(x, y + H - T, W, T, c);
    if (s & 0x10) fill_rect(x, y + H / 2, T, H / 2, c);
    if (s & 0x20) fill_rect(x, y, T, H / 2, c);
    if (s & 0x40) fill_rect(x, y + H / 2 - T / 2, W, T, c);
}

static void draw_counter(uint32_t n) {
    fill_rect(1196, 14, 230, 64, rgb565be(20, 20, 24));
    for (int i = 0; i < 6; i++, n /= 10)
        draw_digit(1196 + 8 + (5 - i) * 37, 22, n % 10, rgb565be(80, 230, 120));
}

static void hue(double h, int *r, int *g, int *b) {
    double x = fmod(h, 1.0) * 6; int i = (int)x; double f = x - i;
    double v[6][3] = {{1,f,0},{1-f,1,0},{0,1,f},{0,1-f,1},{f,0,1},{1,0,1-f}};
    *r = (int)(v[i][0] * 255); *g = (int)(v[i][1] * 255); *b = (int)(v[i][2] * 255);
}

/* f = animation step (advances 60 per second of wall-clock time). */
static void render_demo(const char *demo, uint32_t f) {
    size_t n = (size_t)FB_W * FB_H;
    if (!strcmp(demo, "video")) {                     /* full-screen pan, wraps horizontally */
        int off = (f * 6) % FB_W;
        for (int y = 0; y < FB_H; y++) {
            memcpy(cur + y * FB_W, base_photo + y * FB_W + off, (FB_W - off) * 2);
            memcpy(cur + y * FB_W + FB_W - off, base_photo + y * FB_W, off * 2);
        }
        draw_counter(f);
        return;
    }
    memcpy(cur, base_code, n * 2);
    if (!strcmp(demo, "ui")) {
        /* Scrolling log panel fed from the editor's text area, 2 px per step. The panel is
           64-px aligned horizontally so scroll detection can cover it with copy ops. */
        const int px = 896, py = 470, pw = 512, ph = 380, sx = 345, sh = 870;
        fill_rect(px - 2, py - 2, pw + 4, ph + 4, rgb565be(60, 60, 70));
        for (int y = 0; y < ph; y++) {
            int src_y = (int)((y + f * 2) % sh);
            memcpy(cur + (py + y) * FB_W + px, base_code + src_y * FB_W + sx, pw * 2);
        }
        int bw = 180, bh = 120;                       /* bouncing gradient box */
        int bx = (int)(fabs(fmod(f * 5.0, 2.0 * (860 - 360 - bw)) - (860 - 360 - bw))) + 360;
        int by = (int)(fabs(fmod(f * 3.0, 2.0 * (860 - bh)) - (860 - bh)));
        for (int y = 0; y < bh; y++) {
            int r, g, b; hue(f / 240.0 + y / 400.0, &r, &g, &b);
            fill_rect(bx, by + y, bw, 1, rgb565be(r, g, b));
        }
        int cx = 200 + (int)(120 * cos(f / 30.0)), cy = 600 + (int)(120 * sin(f / 30.0));
        for (int j = 0; j < 18; j++) fill_rect(cx, cy + j, j * 2 / 3 + 1, 1, rgb565be(255, 255, 255));
    }
    draw_counter(f);
}

/* ---------------- tiles ---------------- */
static int tile_differs(const uint16_t *a, const uint16_t *b, int i) {
    int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE, tw = tile_w(i), th = tile_h(i);
    for (int r = 0; r < th; r++)
        if (memcmp(a + (y0 + r) * FB_W + x0, b + (y0 + r) * FB_W + x0, tw * 2)) return 1;
    return 0;
}

/* Encode tile i of `cur` at scale sc into out (side x side, zero beyond the screen). */
static int tile_pixels(int i, int sc, uint16_t *out) {
    int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE, tw = tile_w(i), th = tile_h(i);
    int side = TILE >> sc, k = 1 << sc;
    if (!sc) {
        if (tw < TILE || th < TILE) memset(out, 0, TILE_MAX_BYTES);
        for (int r = 0; r < th; r++) memcpy(out + r * TILE, cur + (y0 + r) * FB_W + x0, tw * 2);
        return TILE_MAX_BYTES;
    }
    for (int y = 0; y < side; y++)
        for (int x = 0; x < side; x++) {
            int rs = 0, gs = 0, bs = 0;
            for (int dy = 0; dy < k; dy++)
                for (int dx = 0; dx < k; dx++) {
                    int px = x * k + dx, py = y * k + dy;
                    if (px >= tw || py >= th) continue;   /* beyond the screen = black */
                    uint16_t v = ntohs(cur[(y0 + py) * FB_W + x0 + px]);
                    rs += v >> 11; gs += (v >> 5) & 63; bs += v & 31;
                }
            int n = k * k;
            out[y * side + x] = htons((uint16_t)(((rs / n) << 11) | ((gs / n) << 5) | (bs / n)));
        }
    return side * side * 2;
}

static void model_update(int i, int sc) {      /* the client now shows cur's tile i at sc */
    int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE, tw = tile_w(i), th = tile_h(i);
    for (int r = 0; r < th; r++) memcpy(shown + (y0 + r) * FB_W + x0, cur + (y0 + r) * FB_W + x0, tw * 2);
    tile_scale_m[i] = (uint8_t)sc;
}

/* ---------------- scroll detection ---------------- */
#define MAXDY 128
static uint64_t row_hash(const uint16_t *p, int n) {
    uint64_t h = 1469598103934665603ULL;
    const uint8_t *b = (const uint8_t *)p;
    for (int i = 0; i < n * 2; i++) h = (h ^ b[i]) * 1099511628211ULL;
    return h;
}

static int strip_tiles_full_res(int c, int y, int h) {
    for (int ty = y / TILE; ty <= (y + h - 1) / TILE; ty++)
        if (tile_scale_m[ty * TILES_X + c]) return 0;
    return 1;
}

/* Mark a strip's rows as scrolling: such tiles are never downscaled as "motion" (blurry
   text), and scaled ones get re-sent sharp so the next frame's copy can use them. */
static void mark_scrolling(int c, int y, int h) {
    for (int ty = y / TILE; ty <= (y + h - 1) / TILE; ty++) scrolling[ty * TILES_X + c] = 8;
}

static void apply_copy_to_model(const CopyOp *o) {
    int step = o->dy > 0 ? -1 : 1, r = o->dy > 0 ? o->y + o->h - 1 : o->y;
    for (int k = 0; k < o->h; k++, r += step)
        memmove(shown + r * FB_W + o->x, shown + (r - o->dy) * FB_W + o->x, o->w * 2);
}

/* Find vertical shifts strip by strip; returns ops (already applied to the model).
   Pass 1 votes per strip: each changed row whose content appears exactly once in the model
   votes for the shift between them. Pass 2 tries each strip's own winner and the frame's
   overall winner (sparse strips, e.g. mostly blank space past the ends of text lines,
   rarely have enough unique rows to vote on their own) and keeps the one that explains
   the most changed rows. */
static int detect_scrolls(CopyOp *ops, int max_ops, const uint8_t *strip_dirty, uint32_t *rows_copied) {
    static uint64_t hc[TILES_X][FB_H], hs[TILES_X][FB_H];
    static int32_t tbl_y[4096]; static uint64_t tbl_h[4096];
    static int votes[2 * MAXDY + 1], total_votes[2 * MAXDY + 1];
    int own_best[TILES_X], active[TILES_X];
    memset(total_votes, 0, sizeof total_votes);
    for (int c = 0; c < TILES_X; c++) {
        own_best[c] = 0; active[c] = 0;
        if (!strip_dirty[c]) continue;
        int x0 = c * TILE, w = FB_W - x0 < TILE ? FB_W - x0 : TILE, changed = 0;
        for (int y = 0; y < FB_H; y++) {
            hc[c][y] = row_hash(cur + y * FB_W + x0, w);
            hs[c][y] = row_hash(shown + y * FB_W + x0, w);
            changed += hc[c][y] != hs[c][y];
        }
        if (changed < 4) continue;
        active[c] = 1;
        for (int k = 0; k < 4096; k++) tbl_y[k] = -1;   /* model rows by hash; -2 = not unique */
        for (int y = 0; y < FB_H; y++) {
            int k = (int)(hs[c][y] & 4095);
            while (tbl_y[k] != -1 && tbl_h[k] != hs[c][y]) k = (k + 1) & 4095;
            if (tbl_y[k] == -1) { tbl_y[k] = y; tbl_h[k] = hs[c][y]; } else tbl_y[k] = -2;
        }
        memset(votes, 0, sizeof votes);
        for (int y = 0; y < FB_H; y++) {
            if (hc[c][y] == hs[c][y]) continue;
            int k = (int)(hc[c][y] & 4095);
            while (tbl_y[k] != -1 && tbl_h[k] != hc[c][y]) k = (k + 1) & 4095;
            if (tbl_y[k] < 0) continue;
            int dy = y - tbl_y[k];
            if (dy && dy >= -MAXDY && dy <= MAXDY) { votes[dy + MAXDY]++; total_votes[dy + MAXDY]++; }
        }
        int bv = 0;
        for (int d = 0; d <= 2 * MAXDY; d++) if (votes[d] > bv) { bv = votes[d]; own_best[c] = d - MAXDY; }
        if (bv < 8) own_best[c] = 0;
    }
    int global = 0, gv = 0;
    for (int d = 0; d <= 2 * MAXDY; d++) if (total_votes[d] > gv) { gv = total_votes[d]; global = d - MAXDY; }
    if (gv < 8) global = 0;

    int nops = 0;
    for (int c = 0; c < TILES_X && nops < max_ops; c++) {
        if (!active[c]) continue;
        int x0 = c * TILE, w = FB_W - x0 < TILE ? FB_W - x0 : TILE;
        int cands[2] = { own_best[c], global }, best = 0, best_cover = 0;
        for (int k = 0; k < 2; k++) {                    /* how many changed rows does each explain? */
            int dy = cands[k], cover = 0;
            if (!dy) continue;
            for (int y = 0; y < FB_H; y++) {
                int sy = y - dy;
                if (sy >= 0 && sy < FB_H && hc[c][y] != hs[c][y] && hc[c][y] == hs[c][sy]) cover++;
            }
            if (cover > best_cover) { best_cover = cover; best = dy; }
        }
        if (best_cover < 4) continue;
        for (int y = 0; y < FB_H && nops < max_ops; ) {  /* maximal matching runs */
            int sy = y - best;
            if (sy < 0 || sy >= FB_H || hc[c][y] != hs[c][sy]) { y++; continue; }
            int y1 = y, ch = 0;
            while (y1 < FB_H && y1 - best >= 0 && y1 - best < FB_H && hc[c][y1] == hs[c][y1 - best]) {
                ch += hc[c][y1] != hs[c][y1]; y1++;
            }
            int h = y1 - y;
            if (h >= 16 && ch >= 4) {                    /* copying unchanged blank rows is harmless */
                mark_scrolling(c, y, h);
                mark_scrolling(c, y - best, h);
                if (strip_tiles_full_res(c, y, h) && strip_tiles_full_res(c, y - best, h)) {
                    CopyOp o = { (uint16_t)x0, (uint16_t)y, (uint16_t)w, (uint16_t)h, (int16_t)best };
                    ops[nops++] = o;
                    *rows_copied += h;
                }
            }
            y = y1;
        }
    }
    /* merge horizontally adjacent strips with the same rows and shift */
    int m = 0;
    for (int i = 0; i < nops; i++) {
        if (m && ops[m - 1].y == ops[i].y && ops[m - 1].h == ops[i].h && ops[m - 1].dy == ops[i].dy &&
            ops[m - 1].x + ops[m - 1].w == ops[i].x) { ops[m - 1].w += ops[i].w; continue; }
        ops[m++] = ops[i];
    }
    for (int i = 0; i < m; i++) apply_copy_to_model(&ops[i]);
    return m;
}

/* ---------------- packetizer ---------------- */
static int sock;
static struct sockaddr_in dest;
static uint8_t dgram[MAX_DATAGRAM];
static size_t dgram_len, dgram_max = MAX_DATAGRAM;
static uint16_t dgram_chunks, dgram_seq;
static uint32_t cur_frame;
static double rate_bps, next_send_t;
static uint64_t stat_bytes;

static void begin_dgram(void) { dgram_len = sizeof(PktHdr); dgram_chunks = 0; }

static void send_raw(const void *buf, size_t len) {
    sleep_until(next_send_t);
    double t = now_us();
    if (next_send_t < t - 2000) next_send_t = t - 2000;      /* don't bank more than 2 ms of burst */
    next_send_t += (len + 28 + 20 * (len / 1480)) * 8.0 / rate_bps * 1e6;   /* + IP header per fragment */
    while (sendto(sock, buf, len, 0, (struct sockaddr *)&dest, sizeof dest) < 0) {
        if (errno != ENOBUFS && errno != EAGAIN) { perror("sendto"); exit(1); }
        usleep(200);
    }
    stat_bytes += len;
}

static void flush_dgram(void) {
    if (!dgram_chunks) return;
    PktHdr h = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_TILES, htonl(cur_frame), htons(dgram_seq++), htons(dgram_chunks) };
    memcpy(dgram, &h, sizeof h);
    send_raw(dgram, dgram_len);
    begin_dgram();
}

static void queue_tile(int tx, int ty, uint8_t codec, const uint8_t *data, int total) {
    int off = 0;
    while (off < total) {
        if (dgram_max - dgram_len < sizeof(ChunkHdr) + 64) flush_dgram();
        int room = (int)(dgram_max - dgram_len - sizeof(ChunkHdr));
        int len = total - off < room ? total - off : room;
        ChunkHdr c = { (uint8_t)tx, (uint8_t)ty, codec, 0, htons((uint16_t)total), htons((uint16_t)off), htons((uint16_t)len) };
        memcpy(dgram + dgram_len, &c, sizeof c); dgram_len += sizeof c;
        memcpy(dgram + dgram_len, data + off, len); dgram_len += len;
        dgram_chunks++; off += len;
    }
}

static void send_copies(const CopyOp *ops, int n) {
    if (!n) return;
    uint8_t buf[sizeof(PktHdr) + MAX_COPY_OPS * sizeof(CopyOp)];
    PktHdr h = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_COPY, htonl(cur_frame), htons(dgram_seq++), htons((uint16_t)n) };
    memcpy(buf, &h, sizeof h);
    for (int i = 0; i < n; i++) {
        CopyOp o = { htons(ops[i].x), htons(ops[i].y), htons(ops[i].w), htons(ops[i].h), (int16_t)htons((uint16_t)ops[i].dy) };
        memcpy(buf + sizeof h + i * sizeof o, &o, sizeof o);
    }
    size_t len = sizeof h + n * sizeof(CopyOp);
    send_raw(buf, len);
    send_raw(buf, len);                 /* twice: a lost copy corrupts until refresh */
}

static void send_frame_end(void) {
    flush_dgram();
    PktHdr h = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_FRAME_END, htonl(cur_frame), htons(dgram_seq), htons(dgram_seq) };
    send_raw(&h, sizeof h);
}

/* ---------------- feedback ---------------- */
static uint32_t client_applied;
static int have_feedback;
static ClientStats prev_cs; static int have_cs;

static void poll_client(void) {
    uint8_t in[256]; ssize_t r;
    while ((r = recv(sock, in, sizeof in, 0)) >= (ssize_t)sizeof(PktHdr)) {
        PktHdr h; memcpy(&h, in, sizeof h);
        if (ntohs(h.magic) != BRIDGE_MAGIC) continue;
        if (h.type == PKT_FEEDBACK && r >= (ssize_t)(sizeof h + sizeof(Feedback))) {
            Feedback f; memcpy(&f, in + sizeof h, sizeof f);
            uint32_t a = ntohl(f.applied_frame);
            if (a > client_applied || !have_feedback) client_applied = a;
            have_feedback = 1;
        } else if (h.type == PKT_STATS && r >= (ssize_t)(sizeof h + sizeof(ClientStats))) {
            ClientStats cs; memcpy(&cs, in + sizeof h, sizeof cs);
            uint32_t *p = (uint32_t *)&cs; for (size_t k = 0; k < sizeof cs / 4; k++) p[k] = ntohl(p[k]);
            if (have_cs)
                printf("    iMac: present %3u fps | applied %4u tiles/s | dropped %u | decode %5.1f ms/s | %.2f MB/s\n",
                       cs.frames_presented - prev_cs.frames_presented, cs.tiles_applied - prev_cs.tiles_applied,
                       cs.tiles_dropped - prev_cs.tiles_dropped, cs.decode_us_per_s / 1000.0, (cs.bytes - prev_cs.bytes) / 1e6);
            prev_cs = cs; have_cs = 1;
        }
    }
}

static const char *default_data_dir(void) {
    static char buf[2048]; uint32_t n = sizeof buf;
    if (_NSGetExecutablePath(buf, &n) == 0) {
        char *s = strrchr(buf, '/');
        if (s) { strcpy(s, "/../Resources"); if (access(buf, R_OK) == 0) return buf; }
    }
    return "bench/data";
}

int main(int argc, char **argv) {
    const char *dest_ip = "192.168.2.3", *demo = "ui", *data_dir = NULL;
    double seconds = 0, fps = 60, rate_mbps = 90; int trickle = 6, inflight = 2;
    int use_flow = 1, use_scale = 1, use_copy = 1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--no-flow")) { use_flow = 0; continue; }
        if (!strcmp(a, "--no-scale")) { use_scale = 0; continue; }
        if (!strcmp(a, "--no-copy")) { use_copy = 0; continue; }
        if (!v) { fprintf(stderr, "option %s needs a value\n", a); return 1; }
        i++;
        if (!strcmp(a, "--dest")) dest_ip = v;
        else if (!strcmp(a, "--demo")) demo = v;
        else if (!strcmp(a, "--seconds")) seconds = atof(v);
        else if (!strcmp(a, "--fps")) fps = atof(v);
        else if (!strcmp(a, "--rate")) rate_mbps = atof(v);
        else if (!strcmp(a, "--trickle")) trickle = atoi(v);
        else if (!strcmp(a, "--inflight")) inflight = atoi(v);
        else if (!strcmp(a, "--data")) data_dir = v;
        else if (!strcmp(a, "--dgram")) { dgram_max = (size_t)atoi(v);
            if (dgram_max < 256 || dgram_max > MAX_DATAGRAM) { fprintf(stderr, "--dgram must be 256..%d\n", MAX_DATAGRAM); return 1; } }
        else { fprintf(stderr, "unknown option %s\n", a); return 1; }
    }
    if (!data_dir) data_dir = default_data_dir();
    rate_bps = rate_mbps * 1e6;
    setvbuf(stdout, NULL, _IOLBF, 0);

    base_code = load_argb_as_565(data_dir, "code");
    base_photo = load_argb_as_565(data_dir, "photo");
    cur = calloc(FB_W * FB_H, 2); prev = calloc(FB_W * FB_H, 2); shown = calloc(FB_W * FB_H, 2);

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    int sndbuf = 1 << 20; setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    struct sockaddr_in me; memset(&me, 0, sizeof me);
    me.sin_family = AF_INET; me.sin_port = htons(BRIDGE_PORT_HOST); me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&me, sizeof me)) perror("bind (feedback from client won't arrive)");
    fcntl(sock, F_SETFL, O_NONBLOCK);
    memset(&dest, 0, sizeof dest);
    dest.sin_family = AF_INET; dest.sin_port = htons(BRIDGE_PORT_CLIENT);
    if (inet_pton(AF_INET, dest_ip, &dest.sin_addr) != 1) { fprintf(stderr, "bad --dest\n"); return 1; }
    printf("G4Bridge host: demo=%s -> %s:%d | %.0f fps max, %.0f Mbit/s, datagrams <= %d B | flow %s (%d in flight), "
           "scaling %s, scroll copies %s\n", demo, dest_ip, BRIDGE_PORT_CLIENT, fps, rate_mbps, (int)dgram_max,
           use_flow ? "on" : "off", inflight, use_scale ? "on" : "off", use_copy ? "on" : "off");

    PktHdr probe = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_STATS, 0, 0, 0 };   /* client ignores it */
    if (sendto(sock, &probe, sizeof probe, 0, (struct sockaddr *)&dest, sizeof dest) < 0) {
        perror("sendto"); fprintf(stderr, "If this is 'No route to host', allow G4Bridge under System Settings > "
                                          "Privacy & Security > Local Network.\n");
        return 2;
    }

    static uint8_t enc[TILE_MAX_BYTES + TILE_MAX_BYTES / 255 + 64];
    static uint16_t px[TILE * TILE];
    static uint8_t dirty[N_TILES], strip_dirty[TILES_X];
    static CopyOp ops[MAX_COPY_OPS];
    double frame_budget = rate_bps / 8 / fps;           /* bytes per frame the wire can carry */
    int trickle_pos = 0;
    double avg_motion_bytes[MAX_SCALE + 1] = { 4000, 1200, 400 };   /* running per-tile estimates */
    double interval = 1e6 / fps, start = now_us(), next_frame = start, next_report = start + 1e6;
    struct { uint32_t frames, dirty, s1, s2, refine, trickle, deferred, ops; uint64_t enc, raw; double wait_us, encode_us; uint32_t rows; } st;
    memset(&st, 0, sizeof st);
    next_send_t = now_us();

    for (cur_frame = 1; ; cur_frame++) {
        /* 1. pacing: frame clock, then flow control */
        sleep_until(next_frame);
        double t_wait = now_us();
        if (use_flow && have_feedback) {
            while (cur_frame - 1 - client_applied >= (uint32_t)inflight && now_us() - t_wait < 250000) {
                poll_client(); usleep(300);
            }
        }
        poll_client();
        double t_frame = now_us();
        st.wait_us += t_frame - t_wait;
        next_frame = (next_frame + interval < t_frame - interval) ? t_frame : next_frame + interval;

        /* 2. render (animation follows wall-clock time) */
        render_demo(demo, (uint32_t)((t_frame - start) * 60 / 1e6));

        /* motion history vs the previous rendered frame */
        for (int i = 0; i < N_TILES; i++) motion_bits[i] = (uint8_t)((motion_bits[i] << 1) | tile_differs(cur, prev, i));
        memcpy(prev, cur, FB_W * FB_H * 2);

        /* 3. scroll detection against the model */
        for (int i = 0; i < N_TILES; i++) if (scrolling[i]) scrolling[i]--;
        int nops = 0;
        if (use_copy) {
            memset(strip_dirty, 0, sizeof strip_dirty);
            for (int i = 0; i < N_TILES; i++) if (tile_differs(cur, shown, i)) strip_dirty[i % TILES_X] = 1;
            nops = detect_scrolls(ops, MAX_COPY_OPS, strip_dirty, &st.rows);
        }

        /* 4. what to send */
        for (int i = 0; i < N_TILES; i++) dirty[i] = (uint8_t)tile_differs(cur, shown, i);
        dgram_seq = 0; begin_dgram();
        send_copies(ops, nops);
        st.ops += nops;
        double bytes = 0;
        int sent_trickle = 0;
        /* One scale for every motion tile this frame, so neighbouring tiles match: 1/2 if the
           estimate fits the frame budget after the static tiles, otherwise 1/4. */
        int n_motion = 0, n_static = 0;
        for (int i = 0; i < N_TILES; i++) if (dirty[i]) {
            if (use_scale && !scrolling[i] && __builtin_popcount(motion_bits[i] & 0x0F) >= 3) n_motion++; else n_static++;
        }
        double est_static = n_static * 1500.0;
        int motion_sc = est_static + n_motion * avg_motion_bytes[1] <= frame_budget ? 1 : 2;
        double motion_bytes = 0; int motion_sent = 0;
        /* passes: 0 = static dirty tiles (full res), 1 = motion tiles (scaled),
                   2 = refinements of scaled tiles that stopped, 3 = trickle refresh */
        for (int pass = 0; pass < 4; pass++) {
            for (int k = 0; k < N_TILES; k++) {
                int i = pass == 3 ? (trickle_pos + k) % N_TILES : k;
                int motion = !scrolling[i] && __builtin_popcount(motion_bits[i] & 0x0F) >= 3, sc = 0;
                if (pass == 0) { if (!dirty[i] || (use_scale && motion)) continue; }
                else if (pass == 1) { if (!dirty[i] || !use_scale || !motion) continue;
                                      sc = motion_sc; }
                else if (pass == 2) { if (dirty[i] || !tile_scale_m[i] || ((motion_bits[i] & 0x07) && !scrolling[i])) continue;
                                      if (bytes > frame_budget) { st.deferred++; continue; } }
                else { if (sent_trickle >= trickle || dirty[i] || tile_scale_m[i]) continue;
                       if (bytes > frame_budget) break;
                       sent_trickle++; trickle_pos = (i + 1) % N_TILES; }
                int rawlen = tile_pixels(i, sc, px);
                double te = now_us();
                int n = LZ4_compress_default((const char *)px, (char *)enc, rawlen, sizeof enc);
                st.encode_us += now_us() - te;
                int tx = i % TILES_X, ty = i / TILES_X;
                int tile_bytes = n > 0 && n < rawlen ? n : rawlen;
                if (n > 0 && n < rawlen) queue_tile(tx, ty, CODEC_MAKE(CODEC_LZ4_565, sc), enc, n);
                else queue_tile(tx, ty, CODEC_MAKE(CODEC_RAW565, sc), (uint8_t *)px, rawlen);
                bytes += tile_bytes;
                if (pass == 1) { motion_bytes += tile_bytes; motion_sent++; }
                model_update(i, sc);
                st.raw += rawlen;
                if (pass == 0) st.dirty++;
                else if (pass == 1) { st.dirty++; if (sc == 1) st.s1++; else st.s2++; }
                else if (pass == 2) st.refine++;
                else st.trickle++;
            }
        }
        if (motion_sent) avg_motion_bytes[motion_sc] = 0.8 * avg_motion_bytes[motion_sc] + 0.2 * motion_bytes / motion_sent;
        st.enc += (uint64_t)bytes;
        send_frame_end();
        st.frames++;

        double t = now_us();
        if (t >= next_report) {
            double f = st.frames ? st.frames : 1;
            printf("host: %3u fps | %5.1f tiles/frame (%4.1f at 1/2, %4.1f at 1/4) + %4.1f sharpen + %3.1f refresh | "
                   "%2.0f copy ops, %3.0f rows/frame | %6.1f KB/frame | %5.2f MB/s | flow wait %3.0f ms/s | lag %d\n",
                   st.frames, st.dirty / f, st.s1 / f, st.s2 / f, st.refine / f, st.trickle / f,
                   st.ops / f, st.rows / f, st.enc / 1024.0 / f, stat_bytes / 1e6, st.wait_us / 1000.0,
                   have_feedback ? (int)(cur_frame - client_applied) : -1);
            next_report = t + 1e6;
            memset(&st, 0, sizeof st); stat_bytes = 0;
        }
        if (seconds > 0 && t - start > seconds * 1e6) break;
    }
    printf("host done: %u frames\n", cur_frame);
    return 0;
}
