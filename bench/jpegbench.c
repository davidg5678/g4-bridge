/* JPEG decode speed on the iMac G4 with Leopard's own ImageIO (Apple's AltiVec-tuned decoder).
 * For each file: decode N times into a 32-bit bitmap (what a GL BGRA texture would take) and
 * report ms per decode, so we know which video size/quality the G4 can show at 30/60 fps.
 *   jpegbench [-n N] FILE.jpg...
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/mach_time.h>
#include <ApplicationServices/ApplicationServices.h>

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

int main(int argc, char **argv) {
    int n = 30, a = 1;
    if (argc > 2 && !strcmp(argv[1], "-n")) { n = atoi(argv[2]); a = 3; }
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
