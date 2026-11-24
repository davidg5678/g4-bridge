/* Mac host for the iMac G4 display bridge (Milestone 1): demo frames, no screen capture.
 *
 *   G4Bridge [--dest 192.168.2.3] [--demo ui|static|video] [--seconds N] [--fps 60]
 *            [--rate 90] [--trickle 6] [--dgram 8872] [--data DIR]
 *
 * Each frame: render the demo into an RGB565 (big-endian) framebuffer, find tiles that
 * differ from what was sent last time, add a few unchanged tiles (trickle refresh to
 * heal packet loss), LZ4-compress each tile, pack chunks into <=1472-byte datagrams,
 * and pace them at --rate Mbit/s. Prints host + client stats once a second.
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

/* ---------------- demo content (RGB565 stored big-endian) ---------------- */
static uint16_t *base_code, *base_photo, *cur, *sent;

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

/* Seven-segment digit, segments a..g. */
static void draw_digit(int x, int y, int d, uint16_t c) {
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

static void draw_counter(uint32_t frame) {
    fill_rect(1196, 14, 230, 64, rgb565be(20, 20, 24));
    for (int i = 0; i < 6; i++, frame /= 10)
        draw_digit(1196 + 8 + (5 - i) * 37, 22, frame % 10, rgb565be(80, 230, 120));
}

static void hue(double h, int *r, int *g, int *b) {
    double x = fmod(h, 1.0) * 6; int i = (int)x; double f = x - i;
    double v[6][3] = {{1,f,0},{1-f,1,0},{0,1,f},{0,1-f,1},{f,0,1},{1,0,1-f}};
    *r = (int)(v[i][0] * 255); *g = (int)(v[i][1] * 255); *b = (int)(v[i][2] * 255);
}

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
        /* Scrolling log panel fed from the editor's text area, 2 px per frame. */
        const int px = 900, py = 470, pw = 520, ph = 380, sx = 345, sy = 0, sh = 870;
        fill_rect(px - 2, py - 2, pw + 4, ph + 4, rgb565be(60, 60, 70));
        for (int y = 0; y < ph; y++) {
            int src_y = sy + (int)((y + f * 2) % sh);
            memcpy(cur + (py + y) * FB_W + px, base_code + src_y * FB_W + sx, pw * 2);
        }
        /* Bouncing gradient box. */
        int bw = 180, bh = 120;
        int bx = (int)(fabs(fmod(f * 5.0, 2.0 * (860 - 360 - bw)) - (860 - 360 - bw))) + 360;
        int by = (int)(fabs(fmod(f * 3.0, 2.0 * (860 - bh)) - (860 - bh))) + 0;
        for (int y = 0; y < bh; y++) {
            int r, g, b; hue(f / 240.0 + y / 400.0, &r, &g, &b);
            fill_rect(bx, by + y, bw, 1, rgb565be(r, g, b));
        }
        /* A small "cursor" moving in a circle. */
        int cx = 200 + (int)(120 * cos(f / 30.0)), cy = 600 + (int)(120 * sin(f / 30.0));
        for (int j = 0; j < 18; j++) fill_rect(cx, cy + j, j * 2 / 3 + 1, 1, rgb565be(255, 255, 255));
    }
    draw_counter(f);
}

/* ---------------- packetizer ---------------- */
static int sock;
static struct sockaddr_in dest;
static uint8_t dgram[MAX_DATAGRAM];
static size_t dgram_len, dgram_max = MAX_DATAGRAM;
static uint16_t dgram_chunks, dgram_seq;
static uint32_t cur_frame;
static double rate_bps, next_send_t;
static uint64_t stat_bytes, stat_packets;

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
    stat_bytes += len; stat_packets++;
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

static void send_frame_end(void) {
    flush_dgram();
    PktHdr h = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_FRAME_END, htonl(cur_frame), htons(dgram_seq), htons(dgram_seq) };
    send_raw(&h, sizeof h);
}

/* ---------------- main loop ---------------- */
static int tile_differs(int tx, int ty) {
    int x0 = tx * TILE, y0 = ty * TILE;
    int tw = FB_W - x0 < TILE ? FB_W - x0 : TILE, th = FB_H - y0 < TILE ? FB_H - y0 : TILE;
    for (int r = 0; r < th; r++)
        if (memcmp(cur + (y0 + r) * FB_W + x0, sent + (y0 + r) * FB_W + x0, tw * 2)) return 1;
    return 0;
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
    double seconds = 0, fps = 60, rate_mbps = 90; int trickle = 6;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--dest")) dest_ip = argv[i + 1];
        else if (!strcmp(argv[i], "--demo")) demo = argv[i + 1];
        else if (!strcmp(argv[i], "--seconds")) seconds = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--fps")) fps = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--rate")) rate_mbps = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--trickle")) trickle = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--data")) data_dir = argv[i + 1];
        else if (!strcmp(argv[i], "--dgram")) { dgram_max = (size_t)atoi(argv[i + 1]);
            if (dgram_max < 256 || dgram_max > MAX_DATAGRAM) { fprintf(stderr, "--dgram must be 256..%d\n", MAX_DATAGRAM); return 1; } }
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 1; }
    }
    if (!data_dir) data_dir = default_data_dir();
    rate_bps = rate_mbps * 1e6;
    setvbuf(stdout, NULL, _IOLBF, 0);

    base_code = load_argb_as_565(data_dir, "code");
    base_photo = load_argb_as_565(data_dir, "photo");
    cur = calloc(FB_W * FB_H, 2); sent = calloc(FB_W * FB_H, 2);

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    int sndbuf = 1 << 20; setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    struct sockaddr_in me; memset(&me, 0, sizeof me);
    me.sin_family = AF_INET; me.sin_port = htons(BRIDGE_PORT_HOST); me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&me, sizeof me)) perror("bind (stats from client won't arrive)");
    fcntl(sock, F_SETFL, O_NONBLOCK);
    memset(&dest, 0, sizeof dest);
    dest.sin_family = AF_INET; dest.sin_port = htons(BRIDGE_PORT_CLIENT);
    if (inet_pton(AF_INET, dest_ip, &dest.sin_addr) != 1) { fprintf(stderr, "bad --dest\n"); return 1; }
    printf("G4Bridge host: demo=%s -> %s:%d, %.0f fps target, %.0f Mbit/s pacing, trickle %d tiles/frame, datagrams <= %d B\n",
           demo, dest_ip, BRIDGE_PORT_CLIENT, fps, rate_mbps, trickle, (int)dgram_max);

    /* Probe: a send that fails here means macOS Local Network privacy is blocking us. */
    PktHdr probe = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_FRAME_END, 0, 0, 0 };
    if (sendto(sock, &probe, sizeof probe, 0, (struct sockaddr *)&dest, sizeof dest) < 0) {
        perror("sendto"); fprintf(stderr, "If this is 'No route to host', allow G4Bridge under System Settings > "
                                          "Privacy & Security > Local Network.\n");
        return 2;
    }

    static uint8_t enc[TILE_MAX_BYTES + TILE_MAX_BYTES / 255 + 64], raw[TILE_MAX_BYTES];
    int trickle_pos = 0;
    double interval = 1e6 / fps, start = now_us(), next_frame = start, next_report = start + 1e6;
    uint32_t frames = 0, rep_frames = 0, rep_dirty = 0, rep_trickle = 0; uint64_t rep_enc = 0, rep_raw = 0;
    double rep_encode_us = 0;
    ClientStats prev_cs; memset(&prev_cs, 0, sizeof prev_cs); int have_cs = 0;
    next_send_t = now_us();

    for (cur_frame = 1; ; cur_frame++) {
        sleep_until(next_frame);
        double t_frame = now_us();
        next_frame = (next_frame + interval < t_frame - interval) ? t_frame : next_frame + interval;
        render_demo(demo, cur_frame);
        dgram_seq = 0; begin_dgram();

        static uint8_t send_it[N_TILES];
        int ndirty = 0, ntrickle = 0;
        for (int i = 0; i < N_TILES; i++) { send_it[i] = tile_differs(i % TILES_X, i / TILES_X); ndirty += send_it[i]; }
        for (int k = 0, tries = 0; k < trickle && tries < N_TILES; tries++) {
            trickle_pos = (trickle_pos + 1) % N_TILES;
            if (!send_it[trickle_pos]) { send_it[trickle_pos] = 1; k++; ntrickle++; }
        }
        for (int i = 0; i < N_TILES; i++) {
            if (!send_it[i]) continue;
            int tx = i % TILES_X, ty = i / TILES_X, x0 = tx * TILE, y0 = ty * TILE;
            int tw = FB_W - x0 < TILE ? FB_W - x0 : TILE, th = FB_H - y0 < TILE ? FB_H - y0 : TILE;
            if (tw < TILE || th < TILE) memset(raw, 0, sizeof raw);   /* edge tiles: pad to 64x64 */
            for (int r = 0; r < th; r++) {
                memcpy(raw + r * TILE * 2, cur + (y0 + r) * FB_W + x0, tw * 2);
                memcpy(sent + (y0 + r) * FB_W + x0, cur + (y0 + r) * FB_W + x0, tw * 2);
            }
            int rawlen = TILE_MAX_BYTES;
            double te = now_us();
            int n = LZ4_compress_default((const char *)raw, (char *)enc, rawlen, sizeof enc);
            rep_encode_us += now_us() - te;
            if (n > 0 && n < rawlen) queue_tile(tx, ty, CODEC_LZ4_565, enc, n), rep_enc += n;
            else queue_tile(tx, ty, CODEC_RAW565, raw, rawlen), rep_enc += rawlen;
            rep_raw += rawlen;
        }
        send_frame_end();
        frames++; rep_frames++; rep_dirty += ndirty; rep_trickle += ntrickle;

        /* Client stats (non-blocking). */
        uint8_t in[256]; ssize_t r;
        while ((r = recv(sock, in, sizeof in, 0)) >= (ssize_t)(sizeof(PktHdr) + sizeof(ClientStats))) {
            PktHdr h; memcpy(&h, in, sizeof h);
            if (ntohs(h.magic) != BRIDGE_MAGIC || h.type != PKT_STATS) continue;
            ClientStats cs; memcpy(&cs, in + sizeof h, sizeof cs);
            uint32_t *p = (uint32_t *)&cs; for (size_t k = 0; k < sizeof cs / 4; k++) p[k] = ntohl(p[k]);
            if (have_cs)
                printf("    iMac: present %3u fps | applied %4u tiles/s | dropped %u | decode %4.1f ms/s | upload %4.1f ms/s | %.2f MB/s\n",
                       cs.frames_presented - prev_cs.frames_presented, cs.tiles_applied - prev_cs.tiles_applied,
                       cs.tiles_dropped - prev_cs.tiles_dropped, cs.decode_us_per_s / 1000.0,
                       cs.upload_us_per_s / 1000.0, (cs.bytes - prev_cs.bytes) / 1e6);
            prev_cs = cs; have_cs = 1;
        }

        double t = now_us();
        if (t >= next_report) {
            printf("host: %3u fps | %5.1f dirty + %3.1f trickle tiles/frame | %6.1f KB/frame lz4 (%4.1fx) | %5.2f MB/s | encode %4.1f ms/s\n",
                   rep_frames, rep_frames ? (double)rep_dirty / rep_frames : 0, rep_frames ? (double)rep_trickle / rep_frames : 0,
                   rep_frames ? rep_enc / 1024.0 / rep_frames : 0, rep_enc ? (double)rep_raw / rep_enc : 0,
                   stat_bytes / 1e6, rep_encode_us / 1000.0);
            next_report = t + 1e6;
            rep_frames = rep_dirty = rep_trickle = 0; rep_enc = rep_raw = 0; stat_bytes = 0; rep_encode_us = 0;
        }
        if (seconds > 0 && t - start > seconds * 1e6) break;
    }
    printf("host done: %u frames\n", frames);
    return 0;
}
