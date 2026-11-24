/* GPU-side benchmarks for the iMac G4 receiver (GeForce4 MX, Leopard).
 * Captures the main display with a full-screen CGL context, then measures:
 *   - vsync swap cadence
 *   - texture update + draw cost per frame for each pixel format x storage mode x update pattern
 *   - colour correctness of each path (glReadPixels vs the source frame)
 * Usage: glbench DATA_DIR   (expects code.argb, 1440x900 A,R,G,B)
 */
#include "common.h"
#include <signal.h>
#include <unistd.h>
#include <ApplicationServices/ApplicationServices.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#define NPIX (FRAME_W * FRAME_H)
#define RECT GL_TEXTURE_RECTANGLE_EXT

static CGLContextObj ctx;
static int scr_w, scr_h;

static void release_display(void) {
    if (ctx) { CGLSetCurrentContext(NULL); CGLClearDrawable(ctx); CGLDestroyContext(ctx); ctx = NULL; }
    CGReleaseAllDisplays();
}
static void on_signal(int s) { (void)s; release_display(); _exit(2); }

static void setup_fullscreen(void) {
    CGDirectDisplayID d = CGMainDisplayID();
    if (CGDisplayCapture(d) != kCGErrorSuccess) { fprintf(stderr, "can't capture display\n"); exit(1); }
    atexit(release_display);
    signal(SIGINT, on_signal); signal(SIGTERM, on_signal); signal(SIGALRM, on_signal);
    alarm(240);   /* never leave the screen captured if something hangs */
    CGLPixelFormatAttribute attrs[] = {
        kCGLPFAFullScreen, kCGLPFADoubleBuffer, kCGLPFAAccelerated, kCGLPFANoRecovery,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)24,
        kCGLPFADisplayMask, (CGLPixelFormatAttribute)CGDisplayIDToOpenGLDisplayMask(d),
        (CGLPixelFormatAttribute)0 };
    CGLPixelFormatObj pf; GLint npf;
    if (CGLChoosePixelFormat(attrs, &pf, &npf) || !pf) { fprintf(stderr, "no pixel format\n"); exit(1); }
    if (CGLCreateContext(pf, NULL, &ctx)) { fprintf(stderr, "no context\n"); exit(1); }
    CGLDestroyPixelFormat(pf);
    CGLSetCurrentContext(ctx);
    if (CGLSetFullScreen(ctx)) { fprintf(stderr, "CGLSetFullScreen failed\n"); exit(1); }
    scr_w = (int)CGDisplayPixelsWide(d); scr_h = (int)CGDisplayPixelsHigh(d);
    printf("display %dx%d, %d bpp, renderer %s\n", scr_w, scr_h,
           (int)CGDisplayBitsPerPixel(d), glGetString(GL_RENDERER));
    glViewport(0, 0, scr_w, scr_h);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, scr_w, scr_h, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_DITHER);
}

static void set_swap_interval(GLint v) { CGLSetParameter(ctx, kCGLCPSwapInterval, &v); }

static void draw_quad(void) {
    glBegin(GL_QUADS);
    glTexCoord2i(0, 0);             glVertex2i(0, 0);
    glTexCoord2i(FRAME_W, 0);       glVertex2i(FRAME_W, 0);
    glTexCoord2i(FRAME_W, FRAME_H); glVertex2i(FRAME_W, FRAME_H);
    glTexCoord2i(0, FRAME_H);       glVertex2i(0, FRAME_H);
    glEnd();
}

typedef struct { const char *name; GLenum ifmt, fmt, type; int bpp; void *data; } Format;
enum { ST_PLAIN, ST_CLIENT_CACHED, ST_CLIENT_SHARED, ST_N };
static const char *st_names[] = { "plain", "client+cached", "client+shared(AGP)" };
enum { UP_FULL, UP_TILES_ALL, UP_TILES_10PCT, UP_N };
static const char *up_names[] = { "1 call full", "345 tiles", "35 tiles" };

static GLuint make_texture(const Format *f, int st) {
    GLuint tex; glGenTextures(1, &tex);
    glBindTexture(RECT, tex);
    glTexParameteri(RECT, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(RECT, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(RECT, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(RECT, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (st != ST_PLAIN) {
        glTextureRangeAPPLE(RECT, FRAME_W * FRAME_H * f->bpp, f->data);
        glTexParameteri(RECT, GL_TEXTURE_STORAGE_HINT_APPLE,
                        st == ST_CLIENT_SHARED ? GL_STORAGE_SHARED_APPLE : GL_STORAGE_CACHED_APPLE);
        glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_TRUE);
    } else {
        glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_FALSE);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, FRAME_W);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(RECT, 0, f->ifmt, FRAME_W, FRAME_H, 0, f->fmt, f->type, f->data);
    return tex;
}

static void upload(const Format *f, int up, int frame) {
    if (up == UP_FULL) {
        glTexSubImage2D(RECT, 0, 0, 0, FRAME_W, FRAME_H, f->fmt, f->type, f->data);
        return;
    }
    int ntx = (FRAME_W + TILE - 1) / TILE, nty = (FRAME_H + TILE - 1) / TILE, nt = ntx * nty;
    for (int i = 0; i < nt; i++) {
        if (up == UP_TILES_10PCT && (i + frame) % 10) continue;   /* a moving ~10% subset */
        int tx = (i % ntx) * TILE, ty = (i / ntx) * TILE;
        int tw = FRAME_W - tx < TILE ? FRAME_W - tx : TILE, th = FRAME_H - ty < TILE ? FRAME_H - ty : TILE;
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, tx);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, ty);
        glTexSubImage2D(RECT, 0, tx, ty, tw, th, f->fmt, f->type, f->data);
    }
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
}

/* Mean absolute error of the displayed frame vs the source (RGB channels). */
static double readback_error(const uint8_t *src_argb, uint8_t *buf) {
    glReadPixels(0, 0, FRAME_W, FRAME_H, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, buf);
    double e = 0;
    for (int y = 0; y < FRAME_H; y++) {
        const uint8_t *s = src_argb + 4 * y * FRAME_W, *d = buf + 4 * (FRAME_H - 1 - y) * FRAME_W;
        for (int x = 0; x < FRAME_W * 4; x++) if (x & 3) e += abs(s[x] - d[x]);
    }
    return e / (NPIX * 3.0);
}

static void bench_vsync(void) {
    set_swap_interval(1);
    glClearColor(0, 0, 0, 1);
    double t[121];
    for (int i = 0; i < 10; i++) { glClear(GL_COLOR_BUFFER_BIT); CGLFlushDrawable(ctx); }
    for (int i = 0; i <= 120; i++) { glClear(GL_COLOR_BUFFER_BIT); CGLFlushDrawable(ctx); glFinish(); t[i] = now_us(); }
    double sum = 0, sq = 0, mn = 1e9, mx = 0;
    for (int i = 1; i <= 120; i++) { double d = t[i] - t[i - 1]; sum += d; sq += d * d; if (d < mn) mn = d; if (d > mx) mx = d; }
    double mean = sum / 120;
    printf("vsync: mean %.2f ms (%.2f Hz)  sd %.2f  min %.2f  max %.2f\n",
           mean / 1000, 1e6 / mean, __builtin_sqrt(sq / 120 - mean * mean) / 1000, mn / 1000, mx / 1000);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "data";
    char path[512]; snprintf(path, sizeof path, "%s/code.argb", dir);
    uint8_t *argb = load_file(path, NPIX * 4);
    uint16_t *p565 = xmalloc_aligned(NPIX * 2);
    uint8_t *Y = xmalloc_aligned(NPIX), *U = xmalloc_aligned(NPIX / 4), *V = xmalloc_aligned(NPIX / 4);
    uint8_t *yuv422 = xmalloc_aligned(NPIX * 2), *rb = xmalloc_aligned(NPIX * 4);
    argb_to_rgb565(argb, p565, NPIX);
    argb_to_yuv420(argb, FRAME_W, FRAME_H, Y, U, V);
    yuv420_to_2vuy_scalar(Y, U, V, FRAME_W, FRAME_H, yuv422);

    Format fmts[] = {
        { "argb32  BGRA/8888_REV",   GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, 4, argb },
        { "rgb565  RGB/5_6_5",       GL_RGB5,  GL_RGB,  GL_UNSIGNED_SHORT_5_6_5,     2, p565 },
        { "2vuy    YCBCR/8_8",       GL_RGB,   GL_YCBCR_422_APPLE, GL_UNSIGNED_SHORT_8_8_APPLE,     2, yuv422 },
        { "2vuy    YCBCR/8_8_REV",   GL_RGB,   GL_YCBCR_422_APPLE, GL_UNSIGNED_SHORT_8_8_REV_APPLE, 2, yuv422 },
    };
    int nf = sizeof fmts / sizeof fmts[0];

    setup_fullscreen();
    if (scr_w < FRAME_W || scr_h < FRAME_H) printf("WARNING: display smaller than 1440x900; readback check invalid\n");
    glEnable(RECT);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    bench_vsync();

    set_swap_interval(0);
    printf("\nper-frame cost with vsync off (update texture + draw full-screen quad + flush), %d frames each\n", 40);
    printf("%-24s %-19s %-12s %8s %8s %8s\n", "format", "storage", "update", "ms/frame", "fps", "readback");
    for (int fi = 0; fi < nf; fi++) {
        Format *f = &fmts[fi];
        for (int st = 0; st < ST_N; st++) {
            GLuint tex = make_texture(f, st);
            /* Read the back buffer before swapping: after a flush its contents are undefined. */
            glClear(GL_COLOR_BUFFER_BIT); draw_quad(); glFinish();
            double err = readback_error(argb, rb);
            CGLFlushDrawable(ctx);
            GLenum ge = glGetError();
            for (int up = 0; up < UP_N; up++) {
                for (int i = 0; i < 5; i++) { upload(f, up, i); draw_quad(); CGLFlushDrawable(ctx); }
                glFinish();
                double t0 = now_us();
                for (int i = 0; i < 40; i++) {
                    ((volatile uint8_t *)f->data)[(i * 4099) % (NPIX * f->bpp)] ^= 0;  /* touch data */
                    upload(f, up, i); draw_quad(); CGLFlushDrawable(ctx);
                }
                glFinish();
                double ms = (now_us() - t0) / 40 / 1000.0;
                printf("%-24s %-19s %-12s %8.2f %8.1f %8.2f%s\n", f->name, st_names[st], up_names[up],
                       ms, 1000.0 / ms, err, ge ? "  GL ERROR" : "");
                fflush(stdout);
            }
            glDeleteTextures(1, &tex);
        }
    }

    /* Latency proxy: one full-frame update, then how long until the GPU has finished drawing it. */
    printf("\nupdate->finish latency, client+shared, 1 call full frame (median of 30):\n");
    for (int fi = 0; fi < nf; fi += (fi == 1 ? 1 : 1)) {
        Format *f = &fmts[fi];
        GLuint tex = make_texture(f, ST_CLIENT_SHARED);
        double s[30];
        for (int i = 0; i < 30; i++) {
            glFinish();
            double t0 = now_us();
            upload(f, UP_FULL, i); draw_quad(); CGLFlushDrawable(ctx); glFinish();
            s[i] = now_us() - t0;
        }
        for (int i = 0; i < 30; i++) for (int j = i + 1; j < 30; j++) if (s[j] < s[i]) { double t = s[i]; s[i] = s[j]; s[j] = t; }
        printf("  %-24s %6.2f ms\n", f->name, s[15] / 1000);
        glDeleteTextures(1, &tex);
    }
    return 0;
}
