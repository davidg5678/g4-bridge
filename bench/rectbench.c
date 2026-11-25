/* Video-as-one-rectangle pipeline test for the iMac G4 (full-screen CGL, vsync on).
 * A decoder thread decodes a JPEG (Leopard ImageIO) straight into client-storage texture
 * memory, triple-buffered; the display thread draws the newest decoded frame scaled up to
 * the full 1440x900 screen with GL_LINEAR, one swap per refresh. Reports per 5 s config:
 * frames decoded/s, new frames shown/s, how many refreshes each shown frame stayed up, and
 * decoder CPU. "--nodecode" skips decoding (only re-touches a line) to isolate GPU cost.
 *   rectbench [--fps N] [--nodecode] [--secs S] FILE.jpg...
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <ApplicationServices/ApplicationServices.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#define RECT GL_TEXTURE_RECTANGLE_EXT
#define NB 3

static CGLContextObj ctx;
static int scr_w, scr_h;
static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}
static double thread_cpu_ms(void) {
    thread_basic_info_data_t bi; mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    mach_port_t t = mach_thread_self();
    thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&bi, &n);
    mach_port_deallocate(mach_task_self(), t);
    return (bi.user_time.seconds + bi.system_time.seconds) * 1e3 + (bi.user_time.microseconds + bi.system_time.microseconds) / 1e3;
}
static void set_realtime(double period_ms, double comp_ms) {
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    double k = 1e6 * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t p = { (uint32_t)(period_ms * k), (uint32_t)(comp_ms * k), (uint32_t)(period_ms * k), 1 };
    thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}
static void release_display(void) {
    if (ctx) { CGLSetCurrentContext(NULL); CGLClearDrawable(ctx); CGLDestroyContext(ctx); ctx = NULL; }
    CGReleaseAllDisplays();
}
static void on_signal(int s) { (void)s; release_display(); _exit(2); }

/* shared between threads */
static uint8_t *mem[NB];
static int img_w, img_h;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int front = 0, ready = -1, decoding = 1;      /* buffer roles (lock) */
static uint32_t ready_seq;                           /* frame number in 'ready' */
static volatile int stop, nodecode;
static volatile double dec_cpu_ms, target_fps;
static volatile uint32_t decoded;
static CFDataRef jpeg;

static void *decoder(void *arg) {
    (void)arg;
    set_realtime(16.7, 8);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef bc[NB];
    for (int b = 0; b < NB; b++) {
        bc[b] = CGBitmapContextCreate(mem[b], img_w, img_h, 8, img_w * 4, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Host);
        CGContextSetBlendMode(bc[b], kCGBlendModeCopy);
        CGContextSetInterpolationQuality(bc[b], kCGInterpolationNone);
    }
    double c0 = thread_cpu_ms(), next = now_ms();
    uint32_t seq = 0;
    while (!stop) {
        if (target_fps > 0) { while (now_ms() < next && !stop) usleep(500); next += 1000.0 / target_fps; if (now_ms() > next + 50) next = now_ms(); }
        int b = decoding;
        if (nodecode) { memset(mem[b] + (seq % img_h) * img_w * 4, seq, img_w * 4); }
        else {
            CGImageSourceRef src = CGImageSourceCreateWithData(jpeg, NULL);
            CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
            CGContextDrawImage(bc[b], CGRectMake(0, 0, img_w, img_h), img);
            CGImageRelease(img); CFRelease(src);
        }
        seq++; decoded++;
        pthread_mutex_lock(&lock);
        int old = ready; ready = b; ready_seq = seq;
        decoding = old >= 0 ? old : 3 - front - b;   /* the buffer that's neither front nor ready */
        pthread_mutex_unlock(&lock);
        dec_cpu_ms = thread_cpu_ms() - c0;
        if (target_fps <= 0) usleep(100);
    }
    for (int b = 0; b < NB; b++) CGContextRelease(bc[b]);
    CGColorSpaceRelease(cs);
    return NULL;
}

static void run(const char *path, double secs) {
    void *buf = NULL; long len = 0;
    if (path) {
        FILE *f = fopen(path, "rb"); if (!f) { perror(path); return; }
        fseek(f, 0, SEEK_END); len = ftell(f); fseek(f, 0, SEEK_SET);
        buf = malloc(len); fread(buf, 1, len, f); fclose(f);
        jpeg = CFDataCreateWithBytesNoCopy(NULL, buf, len, kCFAllocatorNull);
        CGImageSourceRef src = CGImageSourceCreateWithData(jpeg, NULL);
        CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
        img_w = (int)CGImageGetWidth(img); img_h = (int)CGImageGetHeight(img);
        CGImageRelease(img); CFRelease(src);
    }
    GLuint tex[NB];
    glGenTextures(NB, tex);
    for (int b = 0; b < NB; b++) {
        mem[b] = valloc((size_t)img_w * img_h * 4); memset(mem[b], 0, (size_t)img_w * img_h * 4);
        glBindTexture(RECT, tex[b]);
        glTexParameteri(RECT, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(RECT, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(RECT, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(RECT, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTextureRangeAPPLE(RECT, img_w * img_h * 4, mem[b]);
        glTexParameteri(RECT, GL_TEXTURE_STORAGE_HINT_APPLE, GL_STORAGE_SHARED_APPLE);
        glPixelStorei(GL_UNPACK_CLIENT_STORAGE_APPLE, GL_TRUE);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, img_w);
        glTexImage2D(RECT, 0, GL_RGB8, img_w, img_h, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, mem[b]);
    }
    GLuint fence; glGenFencesAPPLE(1, &fence);
    front = 0; ready = -1; decoding = 1; ready_seq = 0; decoded = 0; stop = 0; dec_cpu_ms = 0;
    pthread_t th; pthread_create(&th, NULL, decoder, NULL);
    uint32_t shown = 0, hist[5] = { 0 }, last_seq = 0, skipped = 0; double last_t = 0, gpu_ms = 0;
    double t0 = now_ms(), refresh = 16.69;
    while (now_ms() - t0 < secs * 1000) {
        int newf = 0;
        pthread_mutex_lock(&lock);
        if (ready >= 0) { int b = ready; ready = -1; int old = front; front = b; (void)old;
                          if (decoding == b) decoding = old;   /* never */
                          if (ready_seq > last_seq + 1 && last_seq) skipped += ready_seq - last_seq - 1;
                          last_seq = ready_seq; newf = 1; }
        pthread_mutex_unlock(&lock);
        if (!newf) { usleep(1000); continue; }
        /* the old front becomes free for the decoder only after this draw's fence: the
           decoder only ever takes 'ready'/'decoding' roles, and 'decoding' is reassigned
           from 'ready', so the front being read is never written. */
        double g0 = now_ms();
        glBindTexture(RECT, tex[front]);
        glTexSubImage2D(RECT, 0, 0, 0, img_w, img_h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, mem[front]);   /* mark dirty */
        glBegin(GL_QUADS);
        glTexCoord2f(0, 0);         glVertex2i(0, 0);
        glTexCoord2f(img_w, 0);     glVertex2i(scr_w, 0);
        glTexCoord2f(img_w, img_h); glVertex2i(scr_w, scr_h);
        glTexCoord2f(0, img_h);     glVertex2i(0, scr_h);
        glEnd();
        glSetFenceAPPLE(fence); glFlush(); glFinishFenceAPPLE(fence);
        gpu_ms += now_ms() - g0;
        CGLFlushDrawable(ctx);
        double t = now_ms();
        if (last_t > 0) { int r = (int)((t - last_t) / refresh + 0.5); hist[r < 1 ? 1 : r > 4 ? 4 : r]++; }
        last_t = t; shown++;
    }
    stop = 1; pthread_join(th, NULL);
    double el = (now_ms() - t0) / 1000;
    const char *base = path ? (strrchr(path, '/') ? strrchr(path, '/') + 1 : path) : "-";
    printf("%-22s %4dx%-4d %s | decoded %5.1f/s, shown %5.1f/s, skipped %3u | held 1:%u 2:%u 3:%u 4+:%u | "
           "decoder CPU %3.0f%% | draw+GPU %.1f ms/frame\n",
           base, img_w, img_h, nodecode ? "nodecode" : "jpeg    ", decoded / el, shown / el, skipped,
           hist[1], hist[2], hist[3], hist[4], dec_cpu_ms / el / 10, shown ? gpu_ms / shown : 0);
    fflush(stdout);
    glDeleteTextures(NB, tex); glDeleteFencesAPPLE(1, &fence);
    for (int b = 0; b < NB; b++) free(mem[b]);
    if (jpeg) { CFRelease(jpeg); jpeg = NULL; free(buf); }
}

int main(int argc, char **argv) {
    double secs = 5; int a = 1;
    for (; a < argc && argv[a][0] == '-'; a++) {
        if (!strcmp(argv[a], "--fps") && a + 1 < argc) target_fps = atof(argv[++a]);
        else if (!strcmp(argv[a], "--nodecode")) nodecode = 1;
        else if (!strcmp(argv[a], "--secs") && a + 1 < argc) secs = atof(argv[++a]);
    }
    CGDirectDisplayID d = CGMainDisplayID();
    if (CGDisplayCapture(d) != kCGErrorSuccess) { fprintf(stderr, "can't capture display\n"); return 1; }
    atexit(release_display);
    signal(SIGINT, on_signal); signal(SIGTERM, on_signal); signal(SIGALRM, on_signal);
    alarm(300);                                      /* never leave the screen captured */
    CGLPixelFormatAttribute attrs[] = { kCGLPFAFullScreen, kCGLPFADoubleBuffer, kCGLPFAAccelerated, kCGLPFANoRecovery,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)24,
        kCGLPFADisplayMask, (CGLPixelFormatAttribute)CGDisplayIDToOpenGLDisplayMask(d), (CGLPixelFormatAttribute)0 };
    CGLPixelFormatObj pf; GLint npf;
    if (CGLChoosePixelFormat(attrs, &pf, &npf) || !pf) { fprintf(stderr, "no pixel format\n"); return 1; }
    CGLCreateContext(pf, NULL, &ctx); CGLDestroyPixelFormat(pf);
    CGLSetCurrentContext(ctx);
    if (CGLSetFullScreen(ctx)) { fprintf(stderr, "CGLSetFullScreen failed\n"); return 1; }
    GLint one = 1; CGLSetParameter(ctx, kCGLCPSwapInterval, &one);
    scr_w = (int)CGDisplayPixelsWide(d); scr_h = (int)CGDisplayPixelsHigh(d);
    glViewport(0, 0, scr_w, scr_h);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, scr_w, scr_h, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_DITHER);
    glEnable(RECT); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    set_realtime(16.7, 3);
    printf("target %s fps\n", target_fps > 0 ? "paced" : "unpaced (as fast as decode allows)");
    for (; a < argc; a++) run(argv[a], secs);
    return 0;
}
