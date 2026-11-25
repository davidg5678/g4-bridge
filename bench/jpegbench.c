/* JPEG decode speed on the iMac G4 with Leopard's own ImageIO (Apple's AltiVec-tuned decoder).
 * For each file: decode N times into a 32-bit bitmap (what a GL BGRA texture would take) and
 * report ms per decode, so we know which video size/quality the G4 can show at 30/60 fps.
 * With -t, uses libjpeg-turbo (AltiVec SIMD) instead: plain, then with fast DCT + fast
 * upsampling, decoding to ARGB bytes (the same layout GL takes as BGRA/8888_REV).
 *   jpegbench [-n N] [-t] FILE.jpg...
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/mach_time.h>
#include <ApplicationServices/ApplicationServices.h>
#include "turbojpeg.h"
#include "jpeglib.h"

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

int main(int argc, char **argv) {
    int n = 30, a = 1, turbo = 0;
    if (argc > 2 && !strcmp(argv[a], "-n")) { n = atoi(argv[a + 1]); a += 2; }
    if (a < argc && !strcmp(argv[a], "-t")) { turbo = 1; a++; }
    if (turbo) {
        tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
        printf("%-26s %8s %9s %12s %12s\n", "file (libjpeg-turbo)", "bytes", "size", "ms plain", "ms fast");
        for (; a < argc; a++) {
            FILE *f = fopen(argv[a], "rb"); if (!f) { perror(argv[a]); continue; }
            fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
            unsigned char *buf = malloc(len); fread(buf, 1, len, f); fclose(f);
            if (tj3DecompressHeader(tj, buf, len)) { printf("%s: %s\n", argv[a], tj3GetErrorStr(tj)); continue; }
            int w = tj3Get(tj, TJPARAM_JPEGWIDTH), h = tj3Get(tj, TJPARAM_JPEGHEIGHT);
            unsigned char *px = valloc((size_t)w * h * 4);
            double ms[2];
            for (int fast = 0; fast < 2; fast++) {
                tj3Set(tj, TJPARAM_FASTDCT, fast); tj3Set(tj, TJPARAM_FASTUPSAMPLE, fast);
                double sum = 0;
                for (int i = -2; i < n; i++) {
                    double t0 = now_ms();
                    tj3DecompressHeader(tj, buf, len);
                    if (tj3Decompress8(tj, buf, len, px, w * 4, TJPF_ARGB)) { printf("decode error: %s\n", tj3GetErrorStr(tj)); break; }
                    if (i >= 0) sum += now_ms() - t0;
                }
                ms[fast] = sum / n;
            }
            const char *base = strrchr(argv[a], '/'); base = base ? base + 1 : argv[a];
            char sz[32]; snprintf(sz, sizeof sz, "%dx%d", w, h);
            /* RGB565 via the libjpeg API (what the client uses): speed, and colour check
               against the ARGB decode (mean |difference| per channel, in 0..255 units). */
            unsigned short *p565 = valloc((size_t)w * h * 2);
            struct jpeg_decompress_struct ci; struct jpeg_error_mgr je;
            ci.err = jpeg_std_error(&je); jpeg_create_decompress(&ci);
            double s565 = 0;
            for (int i = -2; i < n; i++) {
                double t0 = now_ms();
                jpeg_mem_src(&ci, buf, len); jpeg_read_header(&ci, TRUE);
                ci.out_color_space = JCS_RGB565; ci.dither_mode = JDITHER_NONE; ci.dct_method = JDCT_ISLOW;
                jpeg_start_decompress(&ci);
                while (ci.output_scanline < ci.output_height) {
                    JSAMPROW row = (JSAMPROW)(p565 + ci.output_scanline * w); jpeg_read_scanlines(&ci, &row, 1); }
                jpeg_finish_decompress(&ci);
                if (i >= 0) s565 += now_ms() - t0;
            }
            jpeg_destroy_decompress(&ci);
            tj3Set(tj, TJPARAM_FASTDCT, 0); tj3Set(tj, TJPARAM_FASTUPSAMPLE, 0);
            tj3Decompress8(tj, buf, len, px, w * 4, TJPF_ARGB);
            double err = 0;
            for (int k = 0; k < w * h; k++) {
                unsigned v = p565[k];                       /* native 16-bit, as GL reads it */
                int r = (v >> 11) << 3, g = ((v >> 5) & 63) << 2, b = (v & 31) << 3;
                err += abs(r - px[k * 4 + 1]) + abs(g - px[k * 4 + 2]) + abs(b - px[k * 4 + 3]);
            }
            printf("%-26s %8ld %9s %12.1f %12.1f | rgb565 %5.1f ms, colour error %.1f\n", base, len, sz, ms[0], ms[1],
                   s565 / n, err / (3.0 * w * h));
            free(p565);
            fflush(stdout); free(px); free(buf);
        }
        return 0;
    }
    printf("%-26s %8s %9s %9s %9s %8s\n", "file", "bytes", "size", "ms/frame", "best ms", "max fps");
    for (; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb"); if (!f) { perror(argv[a]); continue; }
        fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
        void *buf = malloc(len); fread(buf, 1, len, f); fclose(f);
        CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, buf, len, kCFAllocatorNull);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        int w = 0, h = 0; void *px = NULL; CGContextRef bc = NULL;
        double sum = 0, best = 1e9;
        for (int i = -2; i < n; i++) {               /* two warm-up decodes */
            double t0 = now_ms();
            CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
            CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
            if (!bc) {
                w = (int)CGImageGetWidth(img); h = (int)CGImageGetHeight(img);
                px = valloc((size_t)w * h * 4);
                bc = CGBitmapContextCreate(px, w, h, 8, w * 4, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Host);
                CGContextSetBlendMode(bc, kCGBlendModeCopy);
                CGContextSetInterpolationQuality(bc, kCGInterpolationNone);
            }
            CGContextDrawImage(bc, CGRectMake(0, 0, w, h), img);   /* forces the decode */
            CGImageRelease(img); CFRelease(src);
            double d = now_ms() - t0;
            if (i >= 0) { sum += d; if (d < best) best = d; }
        }
        const char *base = strrchr(argv[a], '/'); base = base ? base + 1 : argv[a];
        char sz[32]; snprintf(sz, sizeof sz, "%dx%d", w, h);
        printf("%-26s %8ld %9s %9.1f %9.1f %8.0f\n", base, len, sz, sum / n, best, 1000.0 / (sum / n));
        fflush(stdout);
        CGContextRelease(bc); free(px); CGColorSpaceRelease(cs); CFRelease(data); free(buf);
    }
    return 0;
}
