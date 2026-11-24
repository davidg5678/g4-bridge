/* Shared helpers for the G4 benchmarks (also builds on the modern Mac). */
#ifndef BENCH_COMMON_H
#define BENCH_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <mach/mach_time.h>

#define FRAME_W 1440
#define FRAME_H 900
#define TILE    64

static inline double now_us(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1000.0;
}

static void *xmalloc_aligned(size_t n) {
    /* posix_memalign is 10.6+; valloc (page-aligned) exists on 10.5. */
    void *p = valloc(n);
    if (!p) { fprintf(stderr, "out of memory (%lu)\n", (unsigned long)n); exit(1); }
    memset(p, 0, n);
    return p;
}

static uint8_t *load_file(const char *path, size_t expect) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    uint8_t *buf = xmalloc_aligned(expect);
    size_t n = fread(buf, 1, expect, f);
    fclose(f);
    if (n != expect) { fprintf(stderr, "%s: got %lu bytes, want %lu\n", path, (unsigned long)n, (unsigned long)expect); exit(1); }
    return buf;
}

static inline uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

/* Source frames are bytes A,R,G,B per pixel (GL_BGRA + 8_8_8_8_REV on big-endian). */

/* -> RGB565 as native 16-bit values (GL_RGB + GL_UNSIGNED_SHORT_5_6_5). */
static void argb_to_rgb565(const uint8_t *src, uint16_t *dst, int n) {
    for (int i = 0; i < n; i++, src += 4)
        dst[i] = (uint16_t)(((src[1] & 0xF8) << 8) | ((src[2] & 0xFC) << 3) | (src[3] >> 3));
}

/* BT.601 limited range. */
static inline void rgb_to_yuv(int r, int g, int b, int *y, int *u, int *v) {
    *y = (( 66 * r + 129 * g +  25 * b + 128) >> 8) + 16;
    *u = ((-38 * r -  74 * g + 112 * b + 128) >> 8) + 128;
    *v = ((112 * r -  94 * g -  18 * b + 128) >> 8) + 128;
}

/* -> planar YUV 4:2:0 (chroma = average of each 2x2 block). */
static void argb_to_yuv420(const uint8_t *src, int w, int h, uint8_t *Y, uint8_t *U, uint8_t *V) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t *p = src + 4 * (y * w + x);
            int yy, uu, vv; rgb_to_yuv(p[1], p[2], p[3], &yy, &uu, &vv);
            Y[y * w + x] = clamp8(yy);
        }
    for (int y = 0; y < h / 2; y++)
        for (int x = 0; x < w / 2; x++) {
            int su = 0, sv = 0;
            for (int dy = 0; dy < 2; dy++)
                for (int dx = 0; dx < 2; dx++) {
                    const uint8_t *p = src + 4 * ((2 * y + dy) * w + 2 * x + dx);
                    int yy, uu, vv; rgb_to_yuv(p[1], p[2], p[3], &yy, &uu, &vv);
                    su += uu; sv += vv;
                }
            U[y * (w / 2) + x] = clamp8((su + 2) >> 2);
            V[y * (w / 2) + x] = clamp8((sv + 2) >> 2);
        }
}

/* Scalar reference: YUV 4:2:0 -> A,R,G,B bytes. Same Q-format math as the AltiVec path. */
static void yuv420_to_argb_scalar(const uint8_t *Y, const uint8_t *U, const uint8_t *V,
                                  int w, int h, uint8_t *dst) {
    for (int y = 0; y < h; y++) {
        const uint8_t *yr = Y + y * w, *ur = U + (y / 2) * (w / 2), *vr = V + (y / 2) * (w / 2);
        uint8_t *d = dst + 4 * y * w;
        for (int x = 0; x < w; x++, d += 4) {
            int c = (yr[x] - 16) * 9535 * 4, u = (ur[x / 2] - 128) * 4, v = (vr[x / 2] - 128) * 4;
            int yy = (c + 0x4000) >> 15;
            d[0] = 0xFF;
            d[1] = clamp8(yy + ((v * 13074 + 0x4000) >> 15));
            d[2] = clamp8(yy - ((u * 3211 + 0x4000) >> 15) - ((v * 6660 + 0x4000) >> 15));
            d[3] = clamp8(yy + ((u * 16523 + 0x4000) >> 15));
        }
    }
}

/* Scalar reference: YUV 4:2:0 -> packed 4:2:2 as bytes Cb,Y0,Cr,Y1 ('2vuy'). */
static void yuv420_to_2vuy_scalar(const uint8_t *Y, const uint8_t *U, const uint8_t *V,
                                  int w, int h, uint8_t *dst) {
    for (int y = 0; y < h; y++) {
        const uint8_t *yr = Y + y * w, *ur = U + (y / 2) * (w / 2), *vr = V + (y / 2) * (w / 2);
        uint8_t *d = dst + 2 * y * w;
        for (int x = 0; x < w; x += 2, d += 4) {
            d[0] = ur[x / 2]; d[1] = yr[x]; d[2] = vr[x / 2]; d[3] = yr[x + 1];
        }
    }
}

#endif
