/* Mac host for the iMac G4 display bridge (README.md has the full picture and all options).
 *
 *   G4Bridge [--source screen|demo] [--test-window] [--demo ui|static|video|input|drag|dragvideo]
 *            [--video-fps 30|60] [--video-budget PX] [--cadence auto|1|2|3] [--config FILE] [--seconds N] ...
 *
 * --source screen creates a 1440x900 virtual display and captures only it (capture.m); the
 * colour pipeline (aa.c) converts each frame to RGB565 for the iMac's gamma 1.8 display.
 * The host keeps a model of what the iMac shows, and each frame:
 *  1. Pacing and flow control: one frame per captured frame (on an even 60/30/20 fps grid
 *     while things move and the iMac is behind); at most --inflight frames ahead of it.
 *  2. Scroll detection: vertical shifts per 64-px column strip -> copy ops.
 *  3. Moved windows: candidate vectors (pointer deltas, last vector, a small search) tested
 *     per tile; exact matches -> 2D copy ops.
 *  4. Video: a steady, persistently changing region is sent as one downscaled JPEG; tiles
 *     under it are skipped.
 *  5. Changed tiles: LZ4, at 1/2 or 1/4 scale only when motion exceeds the byte budget;
 *     scaled tiles are re-sent sharp once they stop. Datagrams paced at --rate.
 *  6. Drift check: the iMac checksums 1/60 of its tiles each frame against the model.
 * Input from the iMac (PKT_INPUT, only when its client runs with --input) can be posted to
 * this Mac with --inject (Accessibility); both are off by default.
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
#include <ApplicationServices/ApplicationServices.h>
#include <Accelerate/Accelerate.h>
#include <CoreText/CoreText.h>
#include <pthread.h>
#include <signal.h>
#include "capture.h"
#include "bridge_proto.h"
#include "lz4.h"
#include "jpeg.h"
#include "audiotap.h"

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

/* ---------------- input echo ---------------- */
static struct {
    int x, y, buttons;                 /* pointer and buttons held (bit per button) */
    uint32_t flags, seq;               /* newest event applied */
    char typed[64];                    /* last typed characters */
    char last[96];                     /* description of the last event */
    int have;
} in;

static char key_char(int keycode, uint32_t flags) {   /* US ANSI layout, printable keys only */
    /* index = virtual key code: 0 a ... 35 p, 36 return, 37 l ... 48 tab, 49 space, 50 ` */
    static const char plain[] = "asdfhgzxcv\0bqweryt123465=97-80]ou[ip\0lj'k;\\,/nm.\0 `";
    static const char shift[] = "ASDFHGZXCV\0BQWERYT!@#$^%+(&_*)}OU{IP\0LJ\"K:|<?NM>\0 ~";
    if (keycode < 0 || keycode >= (int)sizeof plain - 1) return 0;
    char c = (flags & kCGEventFlagMaskShift) ? shift[keycode] : plain[keycode];
    return c >= ' ' ? c : 0;
}

static void apply_input(const InputEvent *e) {
    in.have = 1; in.flags = e->flags; in.seq = e->seq;
    switch (e->type) {
    case IN_MOUSE_MOVE: in.x = e->x; in.y = e->y; break;
    case IN_MOUSE_DOWN: in.x = e->x; in.y = e->y; in.buttons |= 1 << e->button;
        snprintf(in.last, sizeof in.last, "mouse %d down at %d,%d", e->button, e->x, e->y); break;
    case IN_MOUSE_UP: in.x = e->x; in.y = e->y; in.buttons &= ~(1 << e->button);
        snprintf(in.last, sizeof in.last, "mouse %d up at %d,%d", e->button, e->x, e->y); break;
    case IN_SCROLL: snprintf(in.last, sizeof in.last, "scroll %d,%d", e->x, e->y); break;
    case IN_FLAGS: snprintf(in.last, sizeof in.last, "modifiers %08x (key %d)", e->flags, e->keycode); break;
    case IN_KEY_DOWN: case IN_KEY_UP: {
        char c = key_char(e->keycode, e->flags);
        snprintf(in.last, sizeof in.last, "key %d %s%s%c%s", e->keycode, e->type == IN_KEY_DOWN ? "down" : "up",
                 c ? " '" : "", c ? c : ' ', c ? "'" : "");
        if (e->type == IN_KEY_DOWN) {
            size_t n = strlen(in.typed);
            if (e->keycode == 51) { if (n) in.typed[n - 1] = 0; }                 /* delete */
            else if (c && !(e->flags & (kCGEventFlagMaskCommand | kCGEventFlagMaskControl))) {
                if (n >= sizeof in.typed - 1) { memmove(in.typed, in.typed + 1, n); n--; }
                in.typed[n] = c; in.typed[n + 1] = 0;
            }
        }
        break; }
    }
}

static int inject;                      /* --inject: also post events to this Mac */
static double inject_ox, inject_oy;     /* virtual display origin in global coordinates */
static void inject_event(const InputEvent *e) {
    CGEventRef ev = NULL;
    CGPoint p = CGPointMake(e->x + inject_ox, e->y + inject_oy);
    static const CGEventType down[3] = { kCGEventLeftMouseDown, kCGEventRightMouseDown, kCGEventOtherMouseDown };
    static const CGEventType up[3] = { kCGEventLeftMouseUp, kCGEventRightMouseUp, kCGEventOtherMouseUp };
    static const CGEventType drag[3] = { kCGEventLeftMouseDragged, kCGEventRightMouseDragged, kCGEventOtherMouseDragged };
    int b = e->button > 2 ? 2 : e->button;
    switch (e->type) {
    case IN_MOUSE_MOVE: {
        int held = in.buttons & 1 ? 0 : in.buttons & 2 ? 1 : in.buttons & 4 ? 2 : -1;
        ev = CGEventCreateMouseEvent(NULL, held < 0 ? kCGEventMouseMoved : drag[held], p, held < 0 ? 0 : held); break; }
    case IN_MOUSE_DOWN: ev = CGEventCreateMouseEvent(NULL, down[b], p, b); break;
    case IN_MOUSE_UP:   ev = CGEventCreateMouseEvent(NULL, up[b], p, b); break;
    case IN_SCROLL:     ev = CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitLine, 2, e->y, e->x); break;
    case IN_KEY_DOWN: case IN_KEY_UP:
        ev = CGEventCreateKeyboardEvent(NULL, e->keycode, e->type == IN_KEY_DOWN); break;
    case IN_FLAGS:
        ev = CGEventCreate(NULL); if (ev) CGEventSetType(ev, kCGEventFlagsChanged); break;
    }
    if (!ev) return;
    if (e->type >= IN_KEY_DOWN) CGEventSetFlags(ev, (CGEventFlags)e->flags);
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
}

/* Text via CoreText into an alpha mask, blended onto cur in color c (RGB 0-255). */
static void draw_text(int x, int y, const char *txt, double size, int r, int g, int b) {
    int w = 900, h = (int)(size * 1.6);
    static uint8_t mask[900 * 64];
    if (h > 64) h = 64;
    memset(mask, 0, sizeof mask);
    CGContextRef cg = CGBitmapContextCreate(mask, w, h, 8, w, NULL, (CGBitmapInfo)kCGImageAlphaOnly);
    if (!cg) return;
    CTFontRef font = CTFontCreateWithName(CFSTR("Menlo"), size, NULL);
    CFStringRef str = CFStringCreateWithCString(NULL, txt, kCFStringEncodingUTF8);
    const void *keys[] = { kCTFontAttributeName }, *vals[] = { font };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef as = CFAttributedStringCreate(NULL, str ? str : CFSTR("?"), attrs);
    CTLineRef line = CTLineCreateWithAttributedString(as);
    CGContextSetTextPosition(cg, 2, size * 0.4);
    CTLineDraw(line, cg);
    CFRelease(line); CFRelease(as); CFRelease(attrs); if (str) CFRelease(str); CFRelease(font); CGContextRelease(cg);
    for (int j = 0; j < h; j++) {            /* bitmap rows are top-down */
        int py = y + j; if (py < 0 || py >= FB_H) continue;
        for (int i = 0; i < w; i++) {
            int a = mask[j * w + i], px = x + i;
            if (!a || px < 0 || px >= FB_W) continue;
            uint16_t v = ntohs(cur[py * FB_W + px]);
            int br = (v >> 11) << 3, bg = ((v >> 5) & 63) << 2, bb = (v & 31) << 3;
            cur[py * FB_W + px] = rgb565be(br + (r - br) * a / 255, bg + (g - bg) * a / 255, bb + (b - bb) * a / 255);
        }
    }
}

static void draw_input_overlay(void) {
    const int ox = 24, oy = 640, ow = 820, oh = 200;
    fill_rect(ox, oy, ow, oh, rgb565be(30, 34, 48));
    fill_rect(ox, oy, ow, 2, rgb565be(90, 140, 255));
    char line[160];
    draw_text(ox + 12, oy + 10, "Input from the iMac G4", 18, 140, 180, 255);
    snprintf(line, sizeof line, "pointer %4d,%-4d  buttons %s%s%s  event #%u", in.x, in.y,
             in.buttons & 1 ? "L" : "-", in.buttons & 2 ? "R" : "-", in.buttons & 4 ? "O" : "-", in.seq);
    draw_text(ox + 12, oy + 48, in.have ? line : "waiting for input (move the mouse or type on the iMac)", 15, 220, 220, 220);
    snprintf(line, sizeof line, "last: %s", in.last);
    draw_text(ox + 12, oy + 80, line, 15, 220, 220, 220);
    snprintf(line, sizeof line, "typed: %s_", in.typed);
    draw_text(ox + 12, oy + 120, line, 22, 255, 255, 160);
    if (in.have) {                           /* echo ring at the iMac pointer (filled while pressed) */
        for (int dy = -12; dy <= 12; dy++)
            for (int dx = -12; dx <= 12; dx++) {
                int d2 = dx * dx + dy * dy, px = in.x + dx, py = in.y + dy;
                if (px < 0 || px >= FB_W || py < 0 || py >= FB_H) continue;
                if ((d2 <= 144 && d2 >= 81) || (in.buttons && d2 < 81)) cur[py * FB_W + px] = rgb565be(255, 60, 60);
            }
    }
}

/* f = animation step (advances 60 per second of wall-clock time). */
/* Real video never repeats pixels exactly when it pans; a pure pan would be (correctly) sent
   as a moved window. A changing 1-bit grain makes the demo video behave like real video. */
static void video_grain(int x0, int y0, int w, int h, uint32_t f) {
    for (int y = y0; y < y0 + h && y < FB_H; y++)
        for (int x = x0; x < x0 + w; x++) if (((x * 7 + y * 13 + f * 5) % 11) == 0) cur[y * FB_W + x] ^= htons(0x0020);
}
static void render_demo(const char *demo, uint32_t f) {
    size_t n = (size_t)FB_W * FB_H;
    if (!strcmp(demo, "video")) {                     /* full-screen pan, wraps horizontally */
        int off = (f * 6) % FB_W;
        for (int y = 0; y < FB_H; y++) {
            memcpy(cur + y * FB_W, base_photo + y * FB_W + off, (FB_W - off) * 2);
            memcpy(cur + y * FB_W + FB_W - off, base_photo + y * FB_W, off * 2);
        }
        video_grain(0, 0, FB_W, FB_H, f);
        draw_counter(f);
        return;
    }
    if (!strcmp(demo, "drag") || !strcmp(demo, "dragvideo")) {
        /* A 640x420 "window" over the editor frame. drag: a still picture dragged fast
           (8 px/frame, bouncing) for 5 s, slowly (1 px/frame) for 3 s, then left alone for
           2 s; it should never be taken for video. dragvideo: the window plays video (a pan)
           throughout, held still for 4 s then dragged for 2 s; video mode should end while
           it moves and come back when it stops. */
        memcpy(cur, base_code, n * 2);
        const int ww = 640, wh = 420;
        int video = demo[4] == 'v', cyc = video ? 360 : 600, k = (int)(f % cyc), mx;
        if (video) mx = k < 240 ? 0 : (k - 240) * 6;                 /* still, then dragged */
        else mx = k < 300 ? k * 8 : k < 480 ? 300 * 8 + (k - 300) : 300 * 8 + 180;
        int span = FB_W - ww, wx = mx % (2 * span); if (wx > span) wx = 2 * span - wx;
        int wy = 150 + (int)((mx / 3) % 200);
        int off = video ? (int)(f * 4) % (FB_W - ww) : 0;
        fill_rect(wx, wy - 22, ww, 22, rgb565be(200, 200, 205));       /* title bar */
        for (int y = 0; y < wh && wy + y < FB_H; y++)
            memcpy(cur + (wy + y) * FB_W + wx, base_photo + (y + 200) * FB_W + off, ww * 2);
        if (video) video_grain(wx, wy, ww, wh, f);
        draw_counter(f);
        return;
    }
    memcpy(cur, base_code, n * 2);
    if (!strcmp(demo, "input")) { draw_input_overlay(); return; }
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
    draw_input_overlay();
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
static uint8_t scrolled_recently[N_TILES];   /* frames left (60) in which this tile can't start a video region */
static void mark_scrolling(int c, int y, int h) {
    for (int ty = y / TILE; ty <= (y + h - 1) / TILE; ty++) { scrolling[ty * TILES_X + c] = 8; scrolled_recently[ty * TILES_X + c] = 60; }
}

static void apply_copy_to_model(const CopyOp *o) {
    int step = o->dy > 0 ? -1 : 1, r = o->dy > 0 ? o->y + o->h - 1 : o->y;
    for (int k = 0; k < o->h; k++, r += step)
        memmove(shown + r * FB_W + o->x, shown + (r - o->dy) * FB_W + o->x - o->dx, o->w * 2);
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
                    CopyOp o = { (uint16_t)x0, (uint16_t)y, (uint16_t)w, (uint16_t)h, (int16_t)best, 0 };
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
    static double unreachable_since;
    while (sendto(sock, buf, len, 0, (struct sockaddr *)&dest, sizeof dest) < 0) {
        if (errno == EHOSTUNREACH) {   /* right after a rebuild macOS briefly refuses Local Network: wait it out */
            double tn = now_us();
            if (!unreachable_since) { unreachable_since = tn; printf("sendto: no route to host yet; retrying for up to 15 s\n"); }
            if (tn - unreachable_since > 15e6) {
                perror("sendto");
                fprintf(stderr, "If this is 'No route to host', allow G4Bridge under System Settings > Privacy & Security > Local Network.\n");
                exit(1);
            }
            usleep(100000); continue;
        }
        if (errno != ENOBUFS && errno != EAGAIN) { perror("sendto"); exit(1); }
        usleep(200);
    }
    if (unreachable_since) { printf("sendto: host reachable again after %.1f s\n", (now_us() - unreachable_since) / 1e6); unreachable_since = 0; }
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
        CopyOp o = { htons(ops[i].x), htons(ops[i].y), htons(ops[i].w), htons(ops[i].h), (int16_t)htons((uint16_t)ops[i].dy),
                     (int16_t)htons((uint16_t)ops[i].dx) };
        memcpy(buf + sizeof h + i * sizeof o, &o, sizeof o);
    }
    size_t len = sizeof h + n * sizeof(CopyOp);
    send_raw(buf, len);
    send_raw(buf, len);                 /* twice: a lost copy corrupts until refresh */
}

/* ---------------- video rectangle (PKT_VIDEO) ---------------- */
#define VSCALE 7                        /* model scale of tiles the video covers (host only) */
static int use_video = 1, video_fps = 0, video_pixels = 0, video_debug = 0;    /* video_fps 0 = sharp (default), 60 = smooth; --video-pixels: fixed picture size */
/* Sharp mode (default): at most 30 pictures/s, evenly (a 60 fps source sends every other
   picture), each as large as the iMac can take at the rate the video really runs. Measured with
   the demo video on the iMac (2026-11-25), clean = no display overruns, even holds:
     25 pictures/s: 736x460 (340k px) clean; 794x496 (394k) overran (16 ms decodes)
     30 pictures/s: 592x370 (220k px) clean; 676x422 (285k) overran ~20 refreshes/s
   So the budget is --video-budget (pixels at 25 fps or slower) shrinking 7% per fps above 25. */
static double video_px25 = 340000, video_src_fps = 30;  /* budget at <= 25 fps; measured picture rate */
static uint32_t vst_changes, vsrc_changes;      /* frames/s in which the video picture changed: this second, last second */
static double last_video_us;
static double video_quality = 0.6;      /* ImageIO scale: 0.6 is about JPEG quality 86 (decode time barely depends on it) */
static struct { int active, x0, y0, x1, y1;          /* detected region, in tiles (inclusive) */
                int px, py, pw, ph; } vr;              /* pixel-exact rectangle inside it */
static int vacc_x0, vacc_y0, vacc_x1, vacc_y1, vacc_frames;   /* changed-pixel bounds, accumulating */
static uint16_t prev_sent_video[FB_W * FB_H];        /* the frame the last video picture was made from */
static uint32_t vst_frames, vst_bytes, vst_jw, vst_jh, vst_w, vst_h;
/* 2: tile entirely inside the video rectangle (not sent); 1: partly inside (sent sharp when
   its outside part changes); 0: outside. */
static inline int video_overlap(int i) {
    if (!vr.active) return 0;
    int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE, x1 = x0 + tile_w(i), y1 = y0 + tile_h(i);
    if (x1 <= vr.px || x0 >= vr.px + vr.pw || y1 <= vr.py || y0 >= vr.py + vr.ph) return 0;
    return x0 >= vr.px && x1 <= vr.px + vr.pw && y0 >= vr.py && y1 <= vr.py + vr.ph ? 2 : 1;
}
static inline int in_video(int i) { return video_overlap(i) == 2; }
/* Does tile i differ between a and b outside the video rectangle? */
static int tile_differs_outside(const uint16_t *a, const uint16_t *b, int i) {
    int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE, tw = tile_w(i), th = tile_h(i);
    for (int r = y0; r < y0 + th; r++) {
        const uint16_t *pa = a + r * FB_W, *pb = b + r * FB_W;
        int inside_row = r >= vr.py && r < vr.py + vr.ph;
        for (int x = x0; x < x0 + tw; x++) {
            if (inside_row && x >= vr.px && x < vr.px + vr.pw) { x = vr.px + vr.pw - 1; continue; }
            if (pa[x] != pb[x]) return 1;
        }
    }
    return 0;
}
/* Changed-pixel bounds this frame inside a watched box of tiles (the candidate region, or the
   active one plus a tile around it). Video changes inside a fixed rectangle; a dragged
   window's changed area moves, both edges at once. Computed before prev is overwritten. */
static int watch_x0 = 1, watch_y0 = 1, watch_x1 = 0, watch_y1 = 0;   /* tiles; empty when x1 < x0 */
static int fb_valid, fb_x0, fb_y0, fb_x1, fb_y1;                      /* pixels, inclusive */
/* Edges come from how many pixels changed per column and per row: columns/rows with under a
   quarter of the busiest one's count are ignored, so a clock, a frame counter or the pointer
   moving next to a video doesn't shift them; only the large changing area counts. */
static void video_frame_bounds(void) {
    static int colcnt[FB_W], rowcnt[FB_H];
    fb_valid = 0;
    if (watch_x1 < watch_x0) return;
    int X0 = watch_x0 * TILE, Y0 = watch_y0 * TILE;
    int X1 = (watch_x1 + 1) * TILE < FB_W ? (watch_x1 + 1) * TILE : FB_W, Y1 = (watch_y1 + 1) * TILE < FB_H ? (watch_y1 + 1) * TILE : FB_H;
    memset(colcnt + X0, 0, (X1 - X0) * sizeof colcnt[0]);
    int maxr = 0, maxc = 0;
    for (int y = Y0; y < Y1; y++) {
        const uint16_t *a = cur + y * FB_W, *b = prev + y * FB_W;
        rowcnt[y] = 0;
        if (!memcmp(a + X0, b + X0, (X1 - X0) * 2)) continue;
        int c = 0;
        for (int x = X0; x < X1; x++) if (a[x] != b[x]) { colcnt[x]++; c++; }
        rowcnt[y] = c; if (c > maxr) maxr = c;
    }
    for (int x = X0; x < X1; x++) if (colcnt[x] > maxc) maxc = colcnt[x];
    if (maxc < 16 || maxr < 16) return;
    int x0 = X0, x1 = X1 - 1, y0 = Y0, y1 = Y1 - 1;
    while (colcnt[x0] * 4 < maxc) x0++;
    while (colcnt[x1] * 4 < maxc) x1--;
    while (rowcnt[y0] * 4 < maxr) y0++;
    while (rowcnt[y1] * 4 < maxr) y1--;
    fb_valid = 1; fb_x0 = x0; fb_x1 = x1; fb_y0 = y0; fb_y1 = y1;
}
/* Called before prev is overwritten: grow the changed-pixel bounds inside the region. */
static void video_track_pixels(void) {
    if (!vr.active) return;
    int X0 = vr.x0 * TILE, Y0 = vr.y0 * TILE;
    int X1 = (vr.x1 + 1) * TILE < FB_W ? (vr.x1 + 1) * TILE : FB_W, Y1 = (vr.y1 + 1) * TILE < FB_H ? (vr.y1 + 1) * TILE : FB_H;
    for (int y = Y0; y < Y1; y++) {
        const uint16_t *a = cur + y * FB_W, *b = prev + y * FB_W;
        if (!memcmp(a + X0, b + X0, (X1 - X0) * 2)) continue;
        int l = X0, r = X1 - 1;
        while (a[l] == b[l]) l++;
        while (a[r] == b[r]) r--;
        if (l < vacc_x0) vacc_x0 = l; if (r > vacc_x1) vacc_x1 = r;
        if (y < vacc_y0) vacc_y0 = y; if (y > vacc_y1) vacc_y1 = y;
    }
}

/* Find a region that keeps moving: the bounding box of tiles that changed in each of the
   last 5 frames and weren't part of a scroll in the last second, at least 24 tiles filling
   half the box, the same box (+-1 tile) for 6 frames in which the changed area's edges
   stay within 3 px of where they were: ~0.18 s. A dragged window fails the last test (its
   changed area moves every frame); so does a 1 px/frame drag, cumulatively. While video is active,
   if both opposite edges of the changed area move for 2 frames (the video window is being
   dragged), video ends at once and the drag gets the normal tile treatment. (Once a region is video, scroll
   copies stop inside it, so a scrolling panel taken for video would stay video: hence the
   long scroll memory.) It ends when under a fifth of its tiles changed in the
   last two frames for 15 frames. A dragged window never holds still long enough to qualify.
   Inside the box, the picture is trimmed to the pixels that actually change (accumulated
   over 15 frames, then every 30; it grows at once when they spread). */
static void video_detect(void) {
    static int cx0, cy0, cx1, cy1, cand_frames, quiet, rx0, ry0, rx1, ry1, have_ref, moved;
    /* The largest 8-connected cluster of candidate tiles, so a clock or counter changing
       elsewhere on the screen doesn't merge into the box. */
    static uint8_t cand[N_TILES]; static int comp[N_TILES], stack[N_TILES];
    for (int i = 0; i < N_TILES; i++) { cand[i] = !scrolled_recently[i] && (motion_bits[i] & 0x1F) == 0x1F; comp[i] = 0; }
    int x0 = TILES_X, y0 = TILES_Y, x1 = -1, y1 = -1, n = 0, ncomp = 0;
    for (int i = 0; i < N_TILES; i++) {
        if (!cand[i] || comp[i]) continue;
        int sp = 0, cnt = 0, bx0 = TILES_X, by0 = TILES_Y, bx1 = -1, by1 = -1;
        comp[i] = ++ncomp; stack[sp++] = i;
        while (sp) {
            int j = stack[--sp], tx = j % TILES_X, ty = j / TILES_X; cnt++;
            if (tx < bx0) bx0 = tx; if (tx > bx1) bx1 = tx; if (ty < by0) by0 = ty; if (ty > by1) by1 = ty;
            for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
                int ux = tx + dx, uy = ty + dy;
                if (ux < 0 || uy < 0 || ux >= TILES_X || uy >= TILES_Y) continue;
                int k = uy * TILES_X + ux;
                if (cand[k] && !comp[k]) { comp[k] = ncomp; stack[sp++] = k; }
            }
        }
        if (cnt > n) { n = cnt; x0 = bx0; y0 = by0; x1 = bx1; y1 = by1; }
    }
    int valid = n >= 24 && n * 2 >= (x1 - x0 + 1) * (y1 - y0 + 1);   /* >= 24 tiles: a counter or spinner never qualifies */
    if (video_debug && cur_frame % 20 == 0)
        printf("vdbg f%u n=%d box %d,%d-%d,%d valid=%d cand=%d fb=%d %d,%d-%d,%d ref=%d %d,%d-%d,%d\n", cur_frame, n, x0, y0, x1, y1,
               valid, cand_frames, fb_valid, fb_x0, fb_y0, fb_x1, fb_y1, have_ref, rx0, ry0, rx1, ry1);
    int same_box = valid && abs(x0 - cx0) <= 1 && abs(y0 - cy0) <= 1 && abs(x1 - cx1) <= 1 && abs(y1 - cy1) <= 1;
    if (same_box && fb_valid && have_ref &&
        (abs(fb_x0 - rx0) > 3 || abs(fb_x1 - rx1) > 3 || abs(fb_y0 - ry0) > 3 || abs(fb_y1 - ry1) > 3))
        same_box = 0;                                /* the changed area moved: not video */
    if (same_box && !cand_frames) { cand_frames = 1; have_ref = 0; }   /* (re)start: bounds get measured from now */
    else if (same_box) { if (fb_valid) cand_frames++; }   /* a frame where nothing changed doesn't count */
    else if (valid) { cx0 = x0; cy0 = y0; cx1 = x1; cy1 = y1; cand_frames = 1; have_ref = 0; }
    else { cand_frames = 0; have_ref = 0; }
    if (cand_frames && !have_ref && fb_valid) {      /* bounds measured in the box being watched */
        rx0 = fb_x0; ry0 = fb_y0; rx1 = fb_x1; ry1 = fb_y1; have_ref = 1;
    }
    if (cand_frames >= 6 && (!vr.active || cx0 != vr.x0 || cy0 != vr.y0 || cx1 != vr.x1 || cy1 != vr.y1)) {
        if (!vr.active) printf("video: region %d,%d %dx%d tiles\n", cx0, cy0, cx1 - cx0 + 1, cy1 - cy0 + 1);
        vr.active = 1; vr.x0 = cx0; vr.y0 = cy0; vr.x1 = cx1; vr.y1 = cy1; quiet = 0;
        vr.px = cx0 * TILE; vr.py = cy0 * TILE;                       /* whole box until trimmed */
        vr.pw = ((cx1 + 1) * TILE < FB_W ? (cx1 + 1) * TILE : FB_W) - vr.px;
        vr.ph = ((cy1 + 1) * TILE < FB_H ? (cy1 + 1) * TILE : FB_H) - vr.py;
        vacc_x0 = vacc_y0 = 1 << 30; vacc_x1 = vacc_y1 = -1; vacc_frames = 0;
    }
    if (vr.active && vacc_x1 >= 0) {
        int nx0 = vacc_x0 & ~1, ny0 = vacc_y0 & ~1, nx1 = (vacc_x1 + 2) & ~1, ny1 = (vacc_y1 + 2) & ~1;   /* even edges */
        if (nx1 > FB_W) nx1 = FB_W; if (ny1 > FB_H) ny1 = FB_H;
        int grow = nx0 < vr.px || ny0 < vr.py || nx1 > vr.px + vr.pw || ny1 > vr.py + vr.ph;
        if (++vacc_frames >= (vr.pw == 0 ? 1 : 15) && (grow || vacc_frames >= 15)) {
            int ox = vr.px, oy = vr.py, ow = vr.pw, oh = vr.ph;
            if (grow && vacc_frames < 15) {                          /* spread: grow now, keep what we had */
                int ex1 = vr.px + vr.pw, ey1 = vr.py + vr.ph;
                if (nx0 > vr.px) nx0 = vr.px; if (ny0 > vr.py) ny0 = vr.py;
                if (nx1 < ex1) nx1 = ex1; if (ny1 < ey1) ny1 = ey1;
            }
            vr.px = nx0; vr.py = ny0; vr.pw = nx1 - nx0; vr.ph = ny1 - ny0;
            if (vr.px != ox || vr.py != oy || vr.pw != ow || vr.ph != oh)
                printf("video: picture %d,%d %dx%d\n", vr.px, vr.py, vr.pw, vr.ph);
            if (vacc_frames >= 15) { vacc_x0 = vacc_y0 = 1 << 30; vacc_x1 = vacc_y1 = -1; vacc_frames = 0; }
        }
    }
    if (vr.active) {
        int moving = 0, total = 0;
        for (int ty = vr.y0; ty <= vr.y1; ty++)
            for (int tx = vr.x0; tx <= vr.x1; tx++) { total++; moving += (motion_bits[ty * TILES_X + tx] & 3) != 0; }
        quiet = moving * 5 < total ? quiet + 1 : 0;
        if (quiet >= 5) { vr.active = 0; vr.pw = vr.ph = 0; printf("video: stopped\n"); }
    }
    if (vr.active && fb_valid) {                     /* being dragged? both opposite edges move */
        int dl = fb_x0 - vr.px, dr = fb_x1 + 1 - (vr.px + vr.pw), dt = fb_y0 - vr.py, db = fb_y1 + 1 - (vr.py + vr.ph);
        int h_move = abs(dl) > 4 && abs(dr) > 4 && (dl > 0) == (dr > 0);
        int v_move = abs(dt) > 4 && abs(db) > 4 && (dt > 0) == (db > 0);
        moved = h_move || v_move ? moved + 1 : 0;
        if (moved >= 2) { vr.active = 0; vr.pw = vr.ph = 0; moved = 0; cand_frames = 0; have_ref = 0; printf("video: stopped (moved)\n"); }
    }
    /* what to measure next frame */
    if (vr.active) {
        watch_x0 = vr.x0 > 0 ? vr.x0 - 1 : 0; watch_y0 = vr.y0 > 0 ? vr.y0 - 1 : 0;
        watch_x1 = vr.x1 < TILES_X - 1 ? vr.x1 + 1 : vr.x1; watch_y1 = vr.y1 < TILES_Y - 1 ? vr.y1 + 1 : vr.y1;
    } else if (cand_frames) {                        /* with a margin, so a moving edge is visible */
        watch_x0 = cx0 > 2 ? cx0 - 2 : 0; watch_y0 = cy0 > 2 ? cy0 - 2 : 0;
        watch_x1 = cx1 + 2 < TILES_X ? cx1 + 2 : TILES_X - 1; watch_y1 = cy1 + 2 < TILES_Y ? cy1 + 2 : TILES_Y - 1;
    }
    else { watch_x0 = 1; watch_x1 = 0; }
}

/* One downscaled JPEG of the rectangle: the smallest integer reduction that fits the iMac's
   budget: ~150k pixels (480x300) at 60 fps, ~330k (720x450) at 30. libjpeg-turbo decodes
   720x450 in 7.5 ms, but at 60 fps that plus the GPU fetching 1.3 MB of texture per frame
   didn't hold (bench/RESULTS.md section 6). */
static int send_video(void) {
    static uint8_t xrgb[FB_W * FB_H * 4], jbuf[VIDEO_MAX_BYTES];
    static uint8_t pkt[MAX_DATAGRAM];
    int x = vr.px, y = vr.py, w = vr.pw, h = vr.ph;
    if (w < 8 || h < 8) return 0;
    static uint8_t full[FB_W * FB_H * 4];
    double budget = video_pixels > 0 ? video_pixels : video_fps >= 60 ? 150000
                  : video_px25 * (video_src_fps <= 26 ? 1 : 1 - 0.07 * (video_src_fps - 25));   /* 25/26 jitter = 25 */
    double s = (double)w * h > budget ? sqrt(budget / ((double)w * h)) : 1;   /* any ratio, aspect kept */
    int jw = s < 1 ? ((int)(w * s) & ~1) : w, jh = s < 1 ? ((int)(h * s) & ~1) : h;
    if (jw < 8) jw = 8; if (jh < 8) jh = 8;
    static int lw, lh, ljw, ljh;                      /* keep the size while the plan drifts < 8% */
    if (w == lw && h == lh && fabs((double)jw * jh / ((double)ljw * ljh) - 1) < 0.08) { jw = ljw; jh = ljh; }
    lw = w; lh = h; ljw = jw; ljh = jh;
    uint8_t *src = jw == w && jh == h ? xrgb : full;
    for (int oy = 0; oy < h; oy++) {                  /* RGB565 -> X,R,G,B bytes */
        const uint16_t *row = cur + (y + oy) * FB_W + x; uint8_t *o = src + (size_t)oy * w * 4;
        for (int ox = 0; ox < w; ox++, o += 4) {
            uint16_t v = ntohs(row[ox]);
            o[0] = 255; o[1] = (uint8_t)(((v >> 11) * 527 + 23) >> 6); o[2] = (uint8_t)((((v >> 5) & 63) * 259 + 33) >> 6);
            o[3] = (uint8_t)(((v & 31) * 527 + 23) >> 6);
        }
    }
    if (src == full) {                                /* Lanczos downscale (vImage) */
        vImage_Buffer in = { full, (vImagePixelCount)h, (vImagePixelCount)w, (size_t)w * 4 };
        vImage_Buffer out = { xrgb, (vImagePixelCount)jh, (vImagePixelCount)jw, (size_t)jw * 4 };
        if (vImageScale_ARGB8888(&in, &out, NULL, kvImageNoFlags) != kvImageNoError) return 0;
    }
    int n = jpeg_encode_xrgb(xrgb, jw, jh, jw * 4, video_quality, jbuf, sizeof jbuf);
    if (!n) return 0;
    flush_dgram();
    int room = MAX_DATAGRAM - (int)sizeof(PktHdr) - (int)sizeof(VideoHdr);
    for (int off = 0; off < n; off += room) {
        int len = n - off < room ? n - off : room;
        PktHdr ph = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_VIDEO, htonl(cur_frame), htons(dgram_seq++), htons(1) };
        VideoHdr vh = { htons((uint16_t)x), htons((uint16_t)y), htons((uint16_t)w), htons((uint16_t)h),
                        htons((uint16_t)jw), htons((uint16_t)jh), htonl((uint32_t)n), htonl((uint32_t)off), htons((uint16_t)len) };
        memcpy(pkt, &ph, sizeof ph); memcpy(pkt + sizeof ph, &vh, sizeof vh); memcpy(pkt + sizeof ph + sizeof vh, jbuf + off, len);
        send_raw(pkt, sizeof ph + sizeof vh + len);
    }
    vst_frames++; vst_bytes += n; vst_jw = jw; vst_jh = jh; vst_w = w; vst_h = h;
    return n;
}

static void send_frame_end(uint32_t input_seq) {
    flush_dgram();
    struct { PktHdr h; FrameEnd fe; } __attribute__((packed)) m = {
        { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_FRAME_END, htonl(cur_frame), htons(dgram_seq), htons(dgram_seq) },
        { htonl(input_seq), htons((uint16_t)(vr.active ? vr.px : 0)), htons((uint16_t)(vr.active ? vr.py : 0)),
          htons((uint16_t)(vr.active ? vr.pw : 0)), htons((uint16_t)(vr.active ? vr.ph : 0)) } };
    send_raw(&m, sizeof m);
}

/* ---------------- drift check (PKT_VERIFY) ---------------- */
#define VHIST 32                                     /* frames in flight are far fewer */
static struct { uint32_t frame; uint32_t crc[N_TILES]; uint8_t scale[N_TILES]; } vhist[VHIST];
static uint32_t verify_frames, verify_bad_tiles, verify_compared;
static char verify_list[200]; static size_t verify_ll;

static void model_checksums(uint32_t frame) {       /* what the client should hold after frame (its slice) */
    static uint16_t t[TILE * TILE];
    typeof(vhist[0]) *v = &vhist[frame % VHIST];
    v->frame = frame;
    for (int i = (int)(frame % VERIFY_EVERY); i < N_TILES; i += VERIFY_EVERY) {
        int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE, tw = tile_w(i), th = tile_h(i);
        memset(t, 0, sizeof t);
        for (int r = 0; r < th; r++) memcpy(t + r * TILE, shown + (y0 + r) * FB_W + x0, tw * 2);
        v->crc[i] = tile_checksum((const uint8_t *)t, TILE_MAX_BYTES);
        v->scale[i] = tile_scale_m[i];
    }
}

static void check_verify(const uint8_t *in, ssize_t r) {
    PktHdr h; memcpy(&h, in, sizeof h);
    int n = ntohs(h.n_chunks);
    if (n > VERIFY_MAX || r < (ssize_t)(sizeof h + n * sizeof(VerifyEntry))) return;
    uint32_t frame = ntohl(h.frame);
    typeof(vhist[0]) *v = &vhist[frame % VHIST];
    if (v->frame != frame) return;
    for (int k = 0; k < n; k++) {
        VerifyEntry e; memcpy(&e, in + sizeof h + k * sizeof e, sizeof e);
        int i = ntohs(e.idx);
        if (i >= N_TILES || i % VERIFY_EVERY != (int)(frame % VERIFY_EVERY)) continue;
        if (v->scale[i] || e.scale) continue;             /* scaled tiles: model holds source pixels */
        verify_compared++;
        if (ntohl(e.crc) != v->crc[i]) {
            verify_bad_tiles++;
            if (verify_ll < sizeof verify_list - 12)
                verify_ll += snprintf(verify_list + verify_ll, sizeof verify_list - verify_ll, " %d,%d@%u",
                                      i % TILES_X, i / TILES_X, frame);
        }
    }
    /* One line per full pass over the screen (VERIFY_EVERY frames). */
    if (++verify_frames % VERIFY_EVERY == 0) {
        printf("verify through frame %u: %u of %u full-res tile checks differ from the model%s%s\n", frame,
               verify_bad_tiles, verify_compared, verify_bad_tiles ? ":" : "", verify_list);
        verify_bad_tiles = verify_compared = 0; verify_ll = 0; verify_list[0] = 0;
    }
}

/* ---------------- feedback ---------------- */
static uint32_t client_applied;
static uint32_t input_seen;             /* newest input seq applied (dedups the redundancy) */
static int input_new;                   /* input arrived since the last frame was rendered */
static int have_feedback;
static ClientStats prev_cs; static int have_cs;
static volatile int client_presented = -1;   /* new frames the iMac showed in its last second */

static double last_client_us;           /* when anything last arrived from the iMac */
static volatile int quit_req;           /* SIGINT/SIGTERM: finish the frame, say goodbye, exit */
static int repaint_all;                 /* send every tile next frame (after a sleep) */
static void on_quit_signal(int s) { (void)s; quit_req = 1; }
/* Tell the iMac we're quitting, so it gives its screen back at once (silence alone now
   means "the Mac is asleep, wait"). Three times: it's one small UDP datagram. */
static void send_bye(void) {
    PktHdr ph = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_BYE, htonl(cur_frame), 0, 0 };
    for (int k = 0; k < 3; k++) { sendto(sock, &ph, sizeof ph, 0, (struct sockaddr *)&dest, sizeof dest); usleep(2000); }
}
static void poll_client(void) {
    uint8_t in[4096]; ssize_t r;
    while ((r = recv(sock, in, sizeof in, 0)) >= (ssize_t)sizeof(PktHdr)) {
        PktHdr h; memcpy(&h, in, sizeof h);
        if (ntohs(h.magic) != BRIDGE_MAGIC) continue;
        last_client_us = now_us();
        if (h.type == PKT_INPUT) {
            int n = ntohs(h.n_chunks);
            for (int k = 0; k < n && (ssize_t)(sizeof h + (k + 1) * sizeof(InputEvent)) <= r; k++) {
                InputEvent e; memcpy(&e, in + sizeof h + k * sizeof e, sizeof e);
                e.seq = ntohl(e.seq); e.time_us = ntohl(e.time_us); e.keycode = ntohs(e.keycode);
                e.x = (int16_t)ntohs((uint16_t)e.x); e.y = (int16_t)ntohs((uint16_t)e.y); e.flags = ntohl(e.flags);
                if (e.seq <= input_seen && input_seen - e.seq < 1000000) continue;   /* already applied */
                input_seen = e.seq; input_new = 1;
                apply_input(&e);
                if (inject) inject_event(&e);
            }
        } else if (h.type == PKT_VERIFY) {
            check_verify(in, r);
        } else if (h.type == PKT_FEEDBACK && r >= (ssize_t)(sizeof h + sizeof(Feedback))) {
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
            if (have_cs) client_presented = (int)(cs.frames_presented - prev_cs.frames_presented);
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

/* ---------------- options (set by main, read by the frame loop) ---------------- */
static const char *dest_ip = "192.168.2.3", *demo = "ui", *data_dir = NULL, *source = "demo";
static double seconds = 0, fps = 60, rate_mbps = 90;
static int trickle = 6, inflight = 2, use_flow = 1, use_scale = 1, use_copy = 1, test_window = 0;
static int screen_source;
#include <sys/stat.h>
static AAConfig aa;                     /* text pipeline settings (screen source) */
static const char *aa_mode = "native";  /* native: 1x display; gray/subpixel: 2x HiDPI render, resampled */
static double ui_scale = 1.0;
static double display_hz = 60.0;        /* --hz: virtual display refresh (the iMac runs at 59.93) */
/* Cadence: while there is motion, send a frame only every Nth refresh (60/30/20 fps) on an
   even grid. When the iMac can't keep up, a steady 30 looks smoother than 25-40 with uneven
   gaps. --cadence auto (default) steps N up when the iMac falls behind and back down when it
   has headroom; --cadence 1|2|3 fixes it. Frames without recent motion are never held back. */
static int cadence_fixed = 0, cadence = 1;
static const char *config_path;         /* --config FILE: aa settings, re-read when the file changes */

static int load_config(int announce) {  /* returns 1 if settings changed */
    static time_t mtime;
    struct stat st;
    if (!config_path || stat(config_path, &st) || st.st_mtime == mtime) return 0;
    mtime = st.st_mtime;
    FILE *f = fopen(config_path, "r"); if (!f) return 0;
    char buf[2048]; size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f);
    int changed = aa_parse(&aa, buf);
    if (changed && announce) { char d[160]; aa_describe(&aa, d, sizeof d); printf("config reloaded: %s\n", d); }
    return changed;
}
static uint32_t top_changes, top_reverts;   /* menu-bar row diagnostics, per report */
static uint32_t dy_hist[9], new_captures;
static uint64_t capture_seen;                /* newest captured frame consumed */
static uint32_t cap_bunched, cap_gapped, send_bunched, send_gapped;   /* <8 ms / >25 ms apart */    /* scroll step per frame (0..8 px), captured frames */
static uint32_t dump_frame;             /* --dump-frame N --dump-path P (debug): write frame N as captured */
static const char *dump_path = "/tmp/g4bridge-host-frame.ppm";

/* ---------------- moved windows (2D copies) ----------------
   A dragged window is the old screen shifted by (dx, dy). For each changed tile, try a few
   candidate vectors and accept one only when the tile's new pixels exactly equal the model
   shifted by it; matched tiles become copy ops (sharp, a few bytes), like VNC's CopyRect.
   Candidates: how the pointer moved over the last 1-3 frames (a drag moves the window with
   it), last frame's winning vector, and a search: a few textured changed tiles looked up in
   the model within +-96 px (moves without the pointer, and the demo). Exact matches make
   every copy correct; ops are applied to the model in order and the caller re-checks every
   tile afterwards, so anything an op ordering spoiled is just sent as a tile. */
static int move_px_x[4], move_px_y[4], move_px_n;        /* pointer, newest first (display pixels) */
static int move_prev_dx, move_prev_dy, move_have_prev;
static uint32_t mst_tiles, mst_ops, mst_frames;          /* per report */
static int moves_on = 1;
static double vd_ox, vd_oy;                              /* virtual display origin (global points) */

static void move_sample_pointer(void) {
    if (!screen_source) return;
    CGEventRef e = CGEventCreate(NULL); if (!e) return;
    CGPoint p = CGEventGetLocation(e); CFRelease(e);
    memmove(move_px_x + 1, move_px_x, 3 * sizeof move_px_x[0]); memmove(move_px_y + 1, move_px_y, 3 * sizeof move_px_y[0]);
    move_px_x[0] = (int)lround(p.x - vd_ox); move_px_y[0] = (int)lround(p.y - vd_oy);
    if (move_px_n < 4) move_px_n++;
}
static int tile_matches_shifted(int i, int dx, int dy) {
    int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE, tw = tile_w(i), th = tile_h(i);
    int sx = x0 - dx, sy = y0 - dy;
    if (sx < 0 || sy < 0 || sx + tw > FB_W || sy + th > FB_H) return 0;
    for (int ty = sy / TILE; ty <= (sy + th - 1) / TILE; ty++)       /* source must be sharp on the client */
        for (int tx = sx / TILE; tx <= (sx + tw - 1) / TILE; tx++) if (tile_scale_m[ty * TILES_X + tx]) return 0;
    for (int r = 0; r < th; r++)
        if (memcmp(cur + (y0 + r) * FB_W + x0, shown + (sy + r) * FB_W + sx, tw * 2)) return 0;
    return 1;
}
static int probe_tile(int i, int R, int *vx, int *vy) {   /* where in the model did this tile's content come from? */
    int x0 = (i % TILES_X) * TILE, y0 = (i / TILES_X) * TILE;
    if (tile_w(i) < TILE || tile_h(i) < TILE) return 0;
    const uint16_t *k = cur + (y0 + 32) * FB_W + x0;
    int changes = 0; for (int x = 1; x < TILE; x++) changes += k[x] != k[x - 1];
    if (changes < 6) return 0;                                         /* too flat to place */
    for (int dy = -R; dy <= R; dy++) {
        int sy = y0 - dy; if (sy < 0 || sy + TILE > FB_H) continue;
        const uint16_t *srow = shown + (sy + 32) * FB_W;
        for (int dx = -R; dx <= R; dx++) {
            int sx = x0 - dx; if (sx < 0 || sx + TILE > FB_W || (!dx && !dy)) continue;
            const uint16_t *sp = srow + sx;
            if (sp[0] != k[0] || sp[63] != k[63] || sp[31] != k[31] || memcmp(sp, k, TILE * 2)) continue;
            if (tile_matches_shifted(i, dx, dy)) { *vx = dx; *vy = dy; return 1; }
        }
    }
    return 0;
}
static int detect_moves(CopyOp *ops, int max_ops) {
    static uint8_t dirty[N_TILES]; static int8_t vec_of[N_TILES];
    int nd = 0, list[N_TILES];
    for (int i = 0; i < N_TILES; i++) {
        dirty[i] = !video_overlap(i) && !tile_scale_m[i] && tile_differs(cur, shown, i); vec_of[i] = -1;
        if (dirty[i]) list[nd++] = i;
    }
    if (nd < 2 || max_ops <= 0) return 0;
    int cand[12][2], nc = 0;
#define ADD_CAND(X, Y) do { int _x = (X), _y = (Y), _k; if (!_x && !_y) break; \
        for (_k = 0; _k < nc && (cand[_k][0] != _x || cand[_k][1] != _y); _k++); if (_k == nc && nc < 12) { cand[nc][0] = _x; cand[nc][1] = _y; nc++; } } while (0)
    if (move_have_prev) ADD_CAND(move_prev_dx, move_prev_dy);
    for (int a = 0; a + 1 < move_px_n; a++)
        for (int b = a + 1; b < move_px_n; b++) ADD_CAND(move_px_x[a] - move_px_x[b], move_px_y[a] - move_px_y[b]);
    for (int k = 0, probes = 0; k < nd && probes < 3; k += nd / 3 + 1) {   /* a few spread-out probes */
        int vx, vy;
        for (int j = k; j < nd && j < k + 8; j++) if (probe_tile(list[j], 96, &vx, &vy)) { ADD_CAND(vx, vy); probes++; break; }
    }
#undef ADD_CAND
    if (!nc) return 0;
    int votes[12] = { 0 };
    for (int k = 0; k < nd; k++) {
        int i = list[k];
        for (int c = 0; c < nc; c++) if (tile_matches_shifted(i, cand[c][0], cand[c][1])) { vec_of[i] = (int8_t)c; votes[c]++; break; }
    }
    int best = -1; for (int c = 0; c < nc; c++) if (votes[c] && (best < 0 || votes[c] > votes[best])) best = c;
    move_have_prev = best >= 0 && votes[best] >= 2;
    if (move_have_prev) { move_prev_dx = cand[best][0]; move_prev_dy = cand[best][1]; }
    /* ops: per candidate, runs of matched tiles along each tile row, merged downwards when
       the same run continues; ordered so sources are read before being overwritten */
    int n = 0;
    for (int c = 0; c < nc && n < max_ops; c++) {
        if (votes[c] < 2) continue;                                    /* lone matches: just send the tile */
        int dx = cand[c][0], dy = cand[c][1], first = n;
        for (int ty = 0; ty < TILES_Y && n < max_ops; ty++)
            for (int tx = 0; tx < TILES_X && n < max_ops; ) {
                if (vec_of[ty * TILES_X + tx] != c) { tx++; continue; }
                int t1 = tx; while (t1 + 1 < TILES_X && vec_of[ty * TILES_X + t1 + 1] == c) t1++;
                int x = tx * TILE, w = ((t1 + 1) * TILE < FB_W ? (t1 + 1) * TILE : FB_W) - x;
                int y = ty * TILE, h = tile_h(ty * TILES_X);
                if (n > first && ops[n - 1].x == x && ops[n - 1].w == w && ops[n - 1].y + ops[n - 1].h == y) ops[n - 1].h += h;
                else { CopyOp o = { (uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h, (int16_t)dy, (int16_t)dx }; ops[n++] = o; }
                tx = t1 + 1;
            }
        /* order: moving down -> bottom op first; up -> top first; sideways -> leading edge first */
        for (int a = first; a < n; a++) for (int b = a + 1; b < n; b++) {
            int swap = dy > 0 ? ops[b].y > ops[a].y : dy < 0 ? ops[b].y < ops[a].y : dx > 0 ? ops[b].x > ops[a].x : ops[b].x < ops[a].x;
            if (swap) { CopyOp t = ops[a]; ops[a] = ops[b]; ops[b] = t; }
        }
        mst_tiles += votes[c];
    }
    for (int k = 0; k < n; k++) {
        apply_copy_to_model(&ops[k]);
        for (int ty = ops[k].y / TILE; ty <= (ops[k].y + ops[k].h - 1) / TILE; ty++)   /* never "motion", never video */
            for (int tx = ops[k].x / TILE; tx <= (ops[k].x + ops[k].w - 1) / TILE; tx++) {
                scrolling[ty * TILES_X + tx] = 8; scrolled_recently[ty * TILES_X + tx] = 60; tile_scale_m[ty * TILES_X + tx] = 0; }
    }
    mst_ops += n; if (n) mst_frames++;
    return n;
}

/* ---------------- audio (PKT_AUDIO) ----------------
   All of the Mac's sound, minus G4Bridge's own, from a muted Core Audio process tap
   (audiotap.m: the Mac's speakers go quiet while the bridge runs), or, if that's unavailable,
   from ScreenCaptureKit (not muted). It arrives on its own queue; each buffer becomes 16-bit big-endian stereo packets sent straight away on the
   same socket (0.19 MB/s, so no pacing). --audio-tone sends a quiet 440 Hz test tone instead.
   --no-audio turns sound off. The level is reported once a second (dBFS), which shows whether
   anything is being captured, e.g. while the Mac's own output is muted. */
static int audio_on = 1, audio_tone = 0, audio_rate_khz = 48;
static uint32_t audio_pos;                               /* sample frames sent so far */
static volatile uint32_t ast_packets, ast_frames;
static volatile float ast_peak; static volatile double ast_sumsq;
static void audio_send(const float *l, const float *r, int stride, int frames) {
    static uint8_t pkt[sizeof(PktHdr) + sizeof(AudioHdr) + AUDIO_MAX_FRAMES * 4];
    while (frames > 0) {
        int n = frames < AUDIO_MAX_FRAMES ? frames : AUDIO_MAX_FRAMES;
        PktHdr ph = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_AUDIO, htonl(cur_frame), 0, htons(1) };
        AudioHdr ah = { htonl(audio_pos), htons((uint16_t)n), 2, (uint8_t)audio_rate_khz };
        memcpy(pkt, &ph, sizeof ph); memcpy(pkt + sizeof ph, &ah, sizeof ah);
        int16_t *o = (int16_t *)(pkt + sizeof ph + sizeof ah);
        float peak = 0; double ss = 0;
        for (int k = 0; k < n; k++) {               /* full level: the iMac applies the Mac's volume (PKT_VOLUME) */
            float a = l[k * stride], b = r[k * stride];
            float pa = fabsf(a) > fabsf(b) ? fabsf(a) : fabsf(b); if (pa > peak) peak = pa;
            ss += (double)a * a + (double)b * b;
            int ia = (int)lrintf(a * 32767.0f), ib = (int)lrintf(b * 32767.0f);
            ia = ia > 32767 ? 32767 : ia < -32768 ? -32768 : ia; ib = ib > 32767 ? 32767 : ib < -32768 ? -32768 : ib;
            o[2 * k] = (int16_t)htons((uint16_t)ia); o[2 * k + 1] = (int16_t)htons((uint16_t)ib);
        }
        sendto(sock, pkt, sizeof ph + sizeof ah + n * 4, 0, (struct sockaddr *)&dest, sizeof dest);
        audio_pos += (uint32_t)n; ast_packets++; ast_frames += (uint32_t)n;
        if (peak > ast_peak) ast_peak = peak;
        ast_sumsq += ss;
        l += n * stride; r += n * stride; frames -= n;
    }
}
static void *tone_thread(void *arg) {                    /* --audio-tone: 440 Hz at -30 dBFS, 20 ms packets */
    (void)arg;
    static float buf[960 * 2]; double ph = 0, next = now_us();
    for (;;) {
        for (int k = 0; k < 960; k++) { buf[2 * k] = buf[2 * k + 1] = (float)(0.0316 * sin(ph)); ph += 2 * M_PI * 440 / AUDIO_RATE; }
        audio_send(buf, buf + 1, 2, 960);
        next += 20000; double d = next - now_us(); if (d > 0) usleep((useconds_t)d);
    }
    return NULL;
}

static void *frame_loop(void *arg) {
    (void)arg;
    static uint8_t enc[TILE_MAX_BYTES + TILE_MAX_BYTES / 255 + 64];
    static uint16_t px[TILE * TILE];
    static uint8_t dirty[N_TILES], strip_dirty[TILES_X];
    static CopyOp ops[MAX_COPY_OPS];
    double frame_budget = rate_bps / 8 / fps;           /* bytes per frame the wire can carry */
    int trickle_pos = 0;
    double avg_motion_bytes[MAX_SCALE + 1] = { 4000, 1200, 400 };   /* running per-tile estimates */
    double interval = 1e6 / fps, start = now_us(), next_frame = start, next_report = start + 1e6, last_frame_start = 0;
    struct { uint32_t frames, dirty, s1, s2, refine, trickle, deferred, ops; uint64_t enc, raw; double wait_us, encode_us; uint32_t rows; } st;
    memset(&st, 0, sizeof st);
    next_send_t = now_us();
    int motion_age = 1000;                              /* frames since one with real motion */
    double next_slot = 0;                               /* cadence grid */
    int over_s = 0, good_s = 0, hold_s = 5; double last_down = 0;   /* auto cadence */

    for (cur_frame = 1; ; cur_frame++) {
        if (quit_req) { printf("quit requested\n"); break; }
        /* Resuming from sleep: no iteration takes over ~0.4 s, so a longer gap means this
           process was frozen (the Mac slept, e.g. the lid closed on battery). The iMac has
           been waiting with a dimmed picture: don't take its silence for a quit, restart
           capture (it may not survive sleep) and repaint everything. */
        {   static double last_iter; double tn = now_us();
            if (last_iter > 0 && tn - last_iter > 2e6) {
                printf("resumed after %.1f s (the Mac was asleep?): restarting capture, full repaint\n", (tn - last_iter) / 1e6);
                last_client_us = tn; repaint_all = 1;
                if (screen_source) capture_restart();
            } else if (screen_source && capture_stopped()) {
                static double last_try;
                if (tn - last_try > 2e6) { last_try = tn; printf("capture had stopped: restarting it\n"); if (!capture_restart()) repaint_all = 1; }
            }
            last_iter = tn; }
        {   /* The Mac's volume keys: tell the iMac (it sets its own output volume) on a change
               and once a second, in case a datagram was lost. */
            static int last_seq = -2; static double last_vol_us; float vs; int vm;
            int seq = audio_on && !audio_tone ? audiotap_volume(&vs, &vm) : -1;
            double tn = now_us();
            if (seq >= 0 && (seq != last_seq || tn - last_vol_us > 1e6)) {
                struct { PktHdr h; VolumeMsg v; } __attribute__((packed)) m = {
                    { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_VOLUME, htonl(cur_frame), 0, 0 },
                    { htons((uint16_t)lrintf(vs * 10000)), (uint8_t)vm, 0 } };
                sendto(sock, &m, sizeof m, 0, (struct sockaddr *)&dest, sizeof dest);
                last_seq = seq; last_vol_us = tn;
            }
        }
        {   /* The Mac's screens are asleep: capture has nothing. Tell the iMac (it shows its
               "lost connection" alert) instead of sending empty frames, and on waking restart
               capture and repaint everything. */
            static int was_asleep; static double last_pause;
            if (screen_source && screens_asleep()) {
                double tn = now_us();
                if (!was_asleep) printf("the Mac's screens are asleep: telling the iMac\n");
                was_asleep = 1;
                if (tn - last_pause > 500000) {
                    PktHdr ph = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_PAUSE, htonl(cur_frame), 0, 0 };
                    sendto(sock, &ph, sizeof ph, 0, (struct sockaddr *)&dest, sizeof dest); last_pause = tn;
                }
                poll_client(); usleep(100000);
                if (last_client_us > 0 && tn - last_client_us > 5e6) { printf("iMac client stopped responding: exiting\n"); break; }
                cur_frame--; continue;           /* no frame this time round */
            }
            if (was_asleep) {
                was_asleep = 0; printf("the Mac's screens are awake: restarting capture, full repaint\n");
                repaint_all = 1; capture_restart();
            }
        }
        int pacing = cadence > 1 && motion_age < 30;
        /* 1. pacing. Screen: one frame per captured frame (a separate clock resampled the
           capture: some frames sent twice, some skipped = scroll judder); after 100 ms without
           a new capture, send anyway so refresh and feedback keep going. Demo: frame clock.
           Input starts a frame early (>= 4 ms after the last). Then flow control. */
        if (screen_source) {
            double give_up = now_us() + 100000;
            while (!capture_has_new(capture_seen) && now_us() < give_up) {
                poll_client();
                if (input_new && now_us() - last_frame_start >= 4000) break;
                usleep(250);
            }
        } else
        while (now_us() < next_frame) {
            poll_client();
            if (input_new && now_us() - last_frame_start >= 4000) break;
            usleep(500);
        }
        if (pacing) {                                   /* hold to the even grid; input doesn't jump it */
            double period = cadence * 1e6 / display_hz;
            while (now_us() < next_slot - 500) { poll_client(); usleep(250); }
            double tn = now_us();
            next_slot = tn > next_slot + period ? tn + period : next_slot + period;
        } else next_slot = now_us();
        double t_wait = now_us();
        if (use_flow && have_feedback) {
            while (cur_frame - 1 - client_applied >= (uint32_t)inflight && now_us() - t_wait < 250000) {
                poll_client(); usleep(300);
            }
        }
        poll_client();
        if (screen_source && config_path) {     /* live tweaking */
            static double next_check;
            if (now_us() > next_check) { next_check = now_us() + 500000; if (load_config(1)) capture_set_aa(&aa); }
        }
        double t_frame = now_us();
        last_frame_start = t_frame;
        uint32_t input_seq_this_frame = input_seen;
        input_new = 0;
        st.wait_us += t_frame - t_wait;
        next_frame = (next_frame + interval < t_frame - interval) ? t_frame : next_frame + interval;

        /* 2. the frame: captured from the virtual display, or rendered (wall-clock animation) */
        if (screen_source) {
            int got = capture_copy_latest(cur, &capture_seen);
            new_captures += got;
            static double lc; double tn = now_us();          /* capture cadence */
            if (got) { if (lc > 0) { double d = tn - lc; if (d < 8000) cap_bunched++; else if (d > 25000) cap_gapped++; } lc = tn; }
        }
        else render_demo(demo, (uint32_t)((t_frame - start) * 60 / 1e6));

        if (dump_frame && cur_frame == dump_frame) {   /* debug only: the frame as captured/rendered */
            FILE *f = fopen(dump_path, "wb");
            if (f) {
                fprintf(f, "P6\n%d %d\n255\n", FB_W, FB_H);
                for (int k = 0; k < FB_W * FB_H; k++) {
                    uint16_t v = ntohs(cur[k]);
                    uint8_t rgb[3] = { (uint8_t)((v >> 11) << 3), (uint8_t)(((v >> 5) & 63) << 2), (uint8_t)((v & 31) << 3) };
                    fwrite(rgb, 1, 3, f);
                }
                fclose(f); printf("dumped frame %u\n", cur_frame);
            }
        }
        /* diagnostics: the top tile row (menu bar). Changes per second, and how many of
           those changes went back to a state seen in the last 8 frames (toggling = flicker) */
        {
            static uint64_t hist[8][TILES_X]; static int hpos;
            for (int c = 0; c < TILES_X; c++) {
                uint64_t h = 1469598103934665603ULL;
                for (int r = 0; r < TILE; r++) {
                    const uint8_t *b = (const uint8_t *)(cur + r * FB_W + c * TILE);
                    for (int k = 0; k < tile_w(c) * 2; k++) h = (h ^ b[k]) * 1099511628211ULL;
                }
                uint64_t last = hist[(hpos + 7) % 8][c];
                if (h != last) {
                    top_changes++;
                    for (int k = 0; k < 7; k++) if (hist[(hpos + 8 - 2 - k) % 8][c] == h) { top_reverts++; break; }
                }
                hist[hpos][c] = h;
            }
            hpos = (hpos + 1) % 8;
        }
        /* motion history vs the previous rendered frame */
        for (int i = 0; i < N_TILES; i++) motion_bits[i] = (uint8_t)((motion_bits[i] << 1) | tile_differs(cur, prev, i));
        if (use_video) { video_track_pixels(); video_frame_bounds(); }
        memcpy(prev, cur, FB_W * FB_H * 2);

        /* 3. scroll detection against the model */
        for (int i = 0; i < N_TILES; i++) { if (scrolling[i]) scrolling[i]--; if (scrolled_recently[i]) scrolled_recently[i]--; }
        int nops = 0;
        if (use_copy) {
            memset(strip_dirty, 0, sizeof strip_dirty);
            for (int i = 0; i < N_TILES; i++) if (tile_differs(cur, shown, i)) strip_dirty[i % TILES_X] = 1;
            nops = detect_scrolls(ops, MAX_COPY_OPS, strip_dirty, &st.rows);
            int d = nops ? abs(ops[0].dy) : 0;
            dy_hist[d > 8 ? 8 : d]++;
            if (moves_on) { move_sample_pointer(); nops += detect_moves(ops + nops, MAX_COPY_OPS - nops); }
        }

        /* 4. what to send */
        if (use_video) video_detect();
        for (int i = 0; i < N_TILES; i++) dirty[i] = (uint8_t)(repaint_all || tile_differs(cur, shown, i));
        repaint_all = 0;
        dgram_seq = 0; begin_dgram();
        send_copies(ops, nops);
        st.ops += nops;
        double bytes = 0;
        if (vr.active) {                                /* the moving region as one JPEG */
            int any = 0;
            for (int i = 0; i < N_TILES; i++) if (video_overlap(i) && tile_differs(cur, prev_sent_video, i)) { any = 1; break; }
            if (any) vst_changes++;
            /* Sharp mode: no more than 30 pictures/s, evenly: a picture waits until 1/30 s
               (less a 4 ms margin) after the last; the tiles under it keep showing the last one. */
            if (any && video_fps < 60 && t_frame - last_video_us < 1e6 / 30 - 4000) any = 0;   /* frame start times */
            if (any) { bytes += send_video(); memcpy(prev_sent_video, cur, FB_W * FB_H * 2); last_video_us = t_frame; }
            /* A source faster than 30 fps: pace every frame to an even 30 (as with --cadence 2), so
               the iMac isn't asked to show 60 frames/s around 30 pictures. Slower sources are left
               on their own clock: a 30 fps grid would hold a 25 fps picture 2,2,2,2,4 refreshes. */
            if (video_fps < 60 && vsrc_changes > 34 && !cadence_fixed && cadence < 2) cadence = 2;
            for (int i = 0; i < N_TILES; i++) {
                int ov = video_overlap(i);
                if (ov == 2) { if (any) model_update(i, VSCALE); dirty[i] = 0; }
                else if (ov == 1) dirty[i] = (uint8_t)(tile_scale_m[i] || tile_differs_outside(cur, shown, i));
            }
        }
        int sent_trickle = 0;
        /* Motion tiles are downscaled only when sending them sharp wouldn't fit the frame's
           byte budget (small changes like text and pointer updates stay sharp). Then one scale
           for all of them, so neighbouring tiles match: 1/2 if that fits, otherwise 1/4. */
        int n_motion = 0, n_static = 0;
        for (int i = 0; i < N_TILES; i++) if (dirty[i] && !in_video(i)) {
            if (use_scale && !scrolling[i] && __builtin_popcount(motion_bits[i] & 0x0F) >= 3 && !video_overlap(i)) n_motion++;
            else n_static++;
        }
        motion_age = n_motion >= 8 || vr.active ? 0 : motion_age + 1;
        double est_static = n_static * 1500.0;
        int motion_sc = est_static + n_motion * avg_motion_bytes[0] <= frame_budget ? 0
                      : est_static + n_motion * avg_motion_bytes[1] <= frame_budget ? 1 : 2;
        double motion_bytes = 0; int motion_sent = 0;
        /* passes: 0 = static dirty tiles (full res), 1 = motion tiles (scaled),
                   2 = refinements of scaled tiles that stopped, 3 = trickle refresh */
        for (int pass = 0; pass < 4; pass++) {
            for (int k = 0; k < N_TILES; k++) {
                int i = pass == 3 ? (trickle_pos + k) % N_TILES : k;
                if (in_video(i)) continue;
                int motion = !scrolling[i] && __builtin_popcount(motion_bits[i] & 0x0F) >= 3 && !video_overlap(i), sc = 0;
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
                else if (pass == 1) { st.dirty++; if (sc == 1) st.s1++; else if (sc == 2) st.s2++; }
                else if (pass == 2) st.refine++;
                else st.trickle++;
            }
        }
        if (motion_sent) avg_motion_bytes[motion_sc] = 0.8 * avg_motion_bytes[motion_sc] + 0.2 * motion_bytes / motion_sent;
        st.enc += (uint64_t)bytes;
        send_frame_end(input_seq_this_frame);
        {   static double ls; double tn = now_us();          /* send cadence */
            if (ls > 0) { double d = tn - ls; if (d < 8000) send_bunched++; else if (d > 25000) send_gapped++; }
            ls = tn; }
        model_checksums(cur_frame);
        st.frames++;

        double t = now_us();
        if (t >= next_report) {
            double f = st.frames ? st.frames : 1;
            if (!cadence_fixed) {                       /* auto cadence, once a second */
                int cp = client_presented;
                int behind = st.wait_us > 150000 || (cp >= 0 && st.frames >= 10 && cp < 0.9 * st.frames);
                if (motion_age >= 120) { cadence = 1; over_s = good_s = 0; hold_s = 5; }
                else if (motion_age < 30 && t - start > 4e6) {   /* not during start-up (stats lag) */
                    if (behind) { over_s++; good_s = 0; }
                    else { over_s = 0; if (st.wait_us < 30000) good_s++; }
                    if (over_s >= 2 && cadence < 3) {
                        if (t - last_down < 12e6) hold_s = hold_s * 2 > 60 ? 60 : hold_s * 2;   /* the faster rate failed again soon: wait longer */
                        cadence++; over_s = good_s = 0;
                        printf("cadence: iMac behind (%d of %u frames shown, flow wait %.0f ms/s) -> %.0f fps\n",
                               cp, st.frames, st.wait_us / 1000, display_hz / cadence);
                    } else if (cadence > 1 && good_s >= hold_s) {
                        cadence--; good_s = 0; last_down = t;
                        printf("cadence: headroom for %d s -> trying %.0f fps\n", hold_s, display_hz / cadence);
                    }
                }
            }
            printf("host: %3u fps | %5.1f tiles/frame (%4.1f at 1/2, %4.1f at 1/4) + %4.1f sharpen + %3.1f refresh | "
                   "%2.0f copy ops, %3.0f rows/frame | %6.1f KB/frame | %5.2f MB/s | flow wait %3.0f ms/s | lag %d | cadence %d%s\n",
                   st.frames, st.dirty / f, st.s1 / f, st.s2 / f, st.refine / f, st.trickle / f,
                   st.ops / f, st.rows / f, st.enc / 1024.0 / f, stat_bytes / 1e6, st.wait_us / 1000.0,
                   have_feedback ? (int)(cur_frame - client_applied) : -1, cadence,
                   cadence > 1 && motion_age >= 30 ? " (idle: not pacing)" : "");
            if (mst_ops) printf("      moved windows: %u tiles copied in %u ops over %u frames (last vector %d,%d)\n",
                                mst_tiles, mst_ops, mst_frames, move_prev_dx, move_prev_dy);
            mst_tiles = mst_ops = mst_frames = 0;
            if (ast_packets) {
                double rms = ast_frames ? sqrt(ast_sumsq / (2.0 * ast_frames)) : 0;
                printf("      audio: %u packets/s, %u frames/s, level peak %.0f dBFS, rms %.0f dBFS%s\n", ast_packets, ast_frames,
                       ast_peak > 0 ? 20 * log10(ast_peak) : -120.0, rms > 0 ? 20 * log10(rms) : -120.0,
                       ast_peak == 0 ? " (silence)" : "");
            }
            ast_packets = ast_frames = 0; ast_peak = 0; ast_sumsq = 0;
            static int video_whole_second;              /* video was on for all of this second */
            static uint32_t last_rate;                  /* pictures sent in the previous whole second */
            if (vst_frames) {                           /* the picture rate the size is planned for */
                /* The higher of the last two whole seconds (a one-second hitch mustn't grow the
                   pictures), 27 and up counted as 30, kept within 20..30. */
                if (video_whole_second) {
                    uint32_t r = vst_frames > last_rate ? vst_frames : last_rate;
                    last_rate = vst_frames;
                    video_src_fps = r >= 27 ? 30 : r < 20 ? 20 : r;
                }
                printf("      video: %u frames/s (source changed %u/s), %ux%u sent as %ux%u JPEG, %.1f KB/frame\n",
                       vst_frames, vst_changes, vst_w, vst_h, vst_jw, vst_jh, vst_bytes / 1024.0 / vst_frames);
            } else { video_src_fps = 30; last_rate = 0; }   /* no video: plan the next for 30 */
            video_whole_second = vr.active;
            vsrc_changes = vr.active ? vst_changes : 0;
            vst_frames = vst_bytes = vst_changes = 0;
            if (screen_source) printf("      pipeline %.1f ms/frame | captures bunched %u gapped %u | sends bunched %u gapped %u\n",
                                      capture_process_ms(), cap_bunched, cap_gapped, send_bunched, send_gapped);
            cap_bunched = cap_gapped = send_bunched = send_gapped = 0;
            printf("      top row: %u tile changes/s, %u back to a recent state | new captures %u | scroll step px "
                   "0:%u 1:%u 2:%u 3:%u 4:%u 5+:%u\n", top_changes, top_reverts, new_captures, dy_hist[0], dy_hist[1],
                   dy_hist[2], dy_hist[3], dy_hist[4], dy_hist[5] + dy_hist[6] + dy_hist[7] + dy_hist[8]);
            memset(dy_hist, 0, sizeof dy_hist); new_captures = 0;
            top_changes = top_reverts = 0;
            next_report = t + 1e6;
            memset(&st, 0, sizeof st); stat_bytes = 0;
        }
        if (seconds > 0 && t - start > seconds * 1e6) break;
        /* The iMac sends feedback every frame and stats every second. Silence for 5 s means
           its client quit (or the cable is out): stop, which also removes the virtual display
           so no windows are stranded on a screen nobody sees. */
        if (last_client_us > 0 && t - last_client_us > 5e6) { printf("iMac client stopped responding: exiting\n"); break; }
    }
    send_bye();
    printf("host done: %u frames\n", cur_frame);
    exit(0);
    return NULL;
}

int main(int argc, char **argv) {
    signal(SIGINT, on_quit_signal); signal(SIGTERM, on_quit_signal);   /* exit via the frame loop: goodbye to the iMac */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--no-flow")) { use_flow = 0; continue; }
        if (!strcmp(a, "--cadence") && v) { cadence_fixed = strcmp(v, "auto") ? atoi(v) : 0;
            if (cadence_fixed < 0 || cadence_fixed > 3) cadence_fixed = 0;
            if (cadence_fixed) cadence = cadence_fixed;
            i++; continue; }
        if (!strcmp(a, "--no-scale")) { use_scale = 0; continue; }
        if (!strcmp(a, "--no-video")) { use_video = 0; continue; }
        if (!strcmp(a, "--no-moves")) { moves_on = 0; continue; }
        if (!strcmp(a, "--no-audio")) { audio_on = 0; continue; }
        if (!strcmp(a, "--audio-tone")) { audio_tone = 1; continue; }
        if (!strcmp(a, "--video-debug")) { video_debug = 1; continue; }
        if (!strcmp(a, "--video-fps") && v) { video_fps = atoi(v) <= 30 ? 0 : 60; i++; continue; }
        if (!strcmp(a, "--video-budget") && v) { video_px25 = atof(v); i++; continue; }
        if (!strcmp(a, "--video-quality") && v) { video_quality = atof(v); i++; continue; }
        if (!strcmp(a, "--video-pixels") && v) { video_pixels = atoi(v); i++; continue; }
        if (!strcmp(a, "--no-copy")) { use_copy = 0; continue; }
        if (!strcmp(a, "--inject")) { inject = 1; continue; }
        if (!strcmp(a, "--test-window")) { test_window = 1; continue; }
        if (!v) { fprintf(stderr, "option %s needs a value\n", a); return 1; }
        i++;
        if (!strcmp(a, "--dest")) dest_ip = v;
        else if (!strcmp(a, "--demo")) demo = v;
        else if (!strcmp(a, "--source")) source = v;
        else if (!strcmp(a, "--aa")) aa_mode = v;
        else if (!strcmp(a, "--ui-scale")) ui_scale = atof(v);
        else if (!strcmp(a, "--hz")) display_hz = atof(v);
        else if (!strcmp(a, "--config")) config_path = v;
        else if (!strcmp(a, "--dump-frame")) dump_frame = (uint32_t)atoi(v);
        else if (!strcmp(a, "--dump-path")) dump_path = v;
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
    for (int y = 0; y < FB_H; y++)                   /* the client's starting screen (big-endian 565) */
        for (int x = 0; x < FB_W; x++) shown[y * FB_W + x] = htons(start_color((y / TILE) * TILES_X + x / TILE));

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    int sndbuf = 1 << 20; setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    struct sockaddr_in me; memset(&me, 0, sizeof me);
    me.sin_family = AF_INET; me.sin_port = htons(BRIDGE_PORT_HOST); me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&me, sizeof me)) perror("bind (feedback from client won't arrive)");
    fcntl(sock, F_SETFL, O_NONBLOCK);
    memset(&dest, 0, sizeof dest);
    dest.sin_family = AF_INET; dest.sin_port = htons(BRIDGE_PORT_CLIENT);
    if (inet_pton(AF_INET, dest_ip, &dest.sin_addr) != 1) { fprintf(stderr, "bad --dest\n"); return 1; }
    if (inject) {   /* asks macOS to show its Accessibility prompt if G4Bridge isn't allowed yet */
        const void *k[] = { kAXTrustedCheckOptionPrompt }, *v[] = { kCFBooleanTrue };
        CFDictionaryRef o = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int trusted = AXIsProcessTrustedWithOptions(o);
        CFRelease(o);
        printf("inject: %s\n", trusted ? "Accessibility allowed" :
               "NOT allowed yet: enable G4Bridge in System Settings > Privacy & Security > Accessibility (events are dropped until then)");
    }
    screen_source = !strcmp(source, "screen");
    printf("G4Bridge host: %s=%s -> %s:%d | %.0f fps max, %.0f Mbit/s, datagrams <= %d B | flow %s (%d in flight), "
           "scaling %s, scroll copies %s\n", screen_source ? "source" : "demo", screen_source ? "virtual display" : demo, dest_ip, BRIDGE_PORT_CLIENT, fps, rate_mbps, (int)dgram_max,
           use_flow ? "on" : "off", inflight, use_scale ? "on" : "off", use_copy ? "on" : "off");

    PktHdr probe = { htons(BRIDGE_MAGIC), BRIDGE_VERSION, PKT_STATS, 0, 0, 0 };   /* client ignores it */
    for (int tries = 0; sendto(sock, &probe, sizeof probe, 0, (struct sockaddr *)&dest, sizeof dest) < 0; tries++) {
        /* After a rebuild, macOS refuses Local Network for a moment (EHOSTUNREACH); wait it out. */
        if (errno == EHOSTUNREACH && tries < 150) { if (!tries) printf("no route to host yet; retrying for up to 15 s\n"); usleep(100000); continue; }
        perror("sendto"); fprintf(stderr, "If this is 'No route to host', allow G4Bridge under System Settings > "
                                          "Privacy & Security > Local Network.\n");
        return 2;
    }

    if (screen_source) {
        /* AppKit wants the main thread: the frame loop runs on a worker thread. */
        app_init();
        aa_defaults(&aa);
        int hidpi = strcmp(aa_mode, "native") != 0;
        if (!strcmp(aa_mode, "gray")) aa.subpixel = 0;
        if (ui_scale < 0.5 || ui_scale > 2) { fprintf(stderr, "--ui-scale must be 0.5..2\n"); return 1; }
        load_config(0);                         /* the file overrides the mode's defaults */
        char d[160]; aa_describe(&aa, d, sizeof d);
        printf("text: %s, ui scale %.2f | %s\n", hidpi ? "2x HiDPI render, resampled" : "native 1x", ui_scale, d);
        uint32_t vid = 0;
        for (int attempt = 0; attempt < 5 && !vid; attempt++) {   /* fails transiently after rapid restarts */
            if (attempt) { fprintf(stderr, "retrying in 2 s\n"); sleep(2); }
            vid = vdisplay_create(FB_W, FB_H, display_hz, hidpi, ui_scale);
        }
        if (!vid) return 3;
        for (int k = 0; k < 40; k++) {          /* let the new display register */
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
            if (CGDisplayBounds(vid).size.width > 0) break;
        }
        CGRect b = vdisplay_bounds();
        inject_ox = b.origin.x; inject_oy = b.origin.y;
        vd_ox = b.origin.x; vd_oy = b.origin.y;
        CGDisplayModeRef dm = CGDisplayCopyDisplayMode(vid);
        printf("virtual display %u: %.0fx%.0f at %.0f,%.0f in the desktop arrangement, %.3f Hz\n",
               vid, b.size.width, b.size.height, b.origin.x, b.origin.y, dm ? CGDisplayModeGetRefreshRate(dm) : 0.0);
        if (dm) CGDisplayModeRelease(dm);
        if (test_window) test_window_open(vid, inject);
        int bw, bh; vdisplay_backing_size(&bw, &bh);
        /* Without --inject this Mac's own mouse drives the virtual display, so its pointer
           is drawn into the frames; with --inject the iMac's local cursor is the pointer. */
        if (audio_on && !audio_tone) {
            int rate = 0;
            if (audiotap_start(audio_send, &rate) == 0 && (rate == 48000 || rate == 44100)) {
                audio_rate_khz = rate == 44100 ? 44 : 48;
                printf("audio: tapping the Mac's sound at %d Hz; its own speakers are muted while the bridge runs\n", rate);
            } else {
                if (rate) audiotap_stop();
                printf("audio: process tap unavailable%s; using ScreenCaptureKit (the Mac keeps playing too)\n",
                       rate ? " at this sample rate" : "");
                capture_set_audio(audio_send);
            }
        }
        if (capture_start(vid, bw, bh, FB_W, FB_H, (int)fps, &aa, !inject)) return 4;
        printf("capturing %dx%d -> %dx%d\n", bw, bh, FB_W, FB_H);
        printf("capturing the virtual display\n");
        pthread_t t;
        if (audio_on && audio_tone) { pthread_t at; pthread_create(&at, NULL, tone_thread, NULL); }
        pthread_create(&t, NULL, frame_loop, NULL);
        app_run();
        return 0;
    }
    if (audio_on && audio_tone) { pthread_t at; pthread_create(&at, NULL, tone_thread, NULL); }
    frame_loop(NULL);
    return 0;
}

