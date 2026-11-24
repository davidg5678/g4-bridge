/* CPU-side benchmarks for the iMac G4 receiver:
 *   - memory bandwidth (memcpy vs AltiVec copy)
 *   - LZ4 decompression of 64x64 tiles in each candidate pixel format
 *   - YUV 4:2:0 -> ARGB and -> 4:2:2 ('2vuy'), scalar vs AltiVec
 * Usage: cpubench DATA_DIR   (expects code.argb and photo.argb, 1440x900 A,R,G,B)
 */
#include "common.h"
#include "lz4.h"
#ifdef __ALTIVEC__
#include <altivec.h>
#endif

#define NPIX (FRAME_W * FRAME_H)

/* ---------- memory bandwidth ---------- */
#ifdef __ALTIVEC__
static void copy_altivec(void *dst, const void *src, size_t n) {
    vector unsigned char *d = dst; const vector unsigned char *s = src;
    for (size_t i = 0; i < n / 64; i++, d += 4, s += 4) {
        vector unsigned char a = vec_ld(0, s), b = vec_ld(16, s), c = vec_ld(32, s), e = vec_ld(48, s);
        vec_st(a, 0, d); vec_st(b, 16, d); vec_st(c, 32, d); vec_st(e, 48, d);
    }
}
#endif

static void bench_memory(void) {
    size_t n = 8 << 20;
    uint8_t *a = xmalloc_aligned(n), *b = xmalloc_aligned(n);
    memset(a, 1, n);
    int reps = 10;
    double t0 = now_us();
    for (int i = 0; i < reps; i++) memcpy(b, a, n);
    double t1 = now_us();
    printf("memcpy            %7.0f MB/s\n", reps * n / (t1 - t0));
#ifdef __ALTIVEC__
    t0 = now_us();
    for (int i = 0; i < reps; i++) copy_altivec(b, a, n);
    t1 = now_us();
    printf("altivec copy      %7.0f MB/s\n", reps * n / (t1 - t0));
#endif
    free(a); free(b);
}

/* ---------- AltiVec colour conversion ---------- */
#ifdef __ALTIVEC__
typedef vector unsigned char  vu8;
typedef vector signed short   vs16;
typedef vector unsigned short vu16;

/* 16 u8 -> two vectors of 8 s16 (hi half, lo half), zero-extended. */
#define UNPACK_HI(x) ((vs16)vec_mergeh((vu8)vec_splat_u8(0), (x)))
#define UNPACK_LO(x) ((vs16)vec_mergel((vu8)vec_splat_u8(0), (x)))

/* 8 Y (s16, already -16 and <<2), 8 U, 8 V (s16, -128 and <<2) -> R,G,B s16. */
static inline void yuv8_to_rgb(vs16 y, vs16 u, vs16 v, vs16 *r, vs16 *g, vs16 *b) {
    const vs16 z = vec_splat_s16(0);
    const vs16 cY = (vs16){9535,9535,9535,9535,9535,9535,9535,9535};
    const vs16 cRV = (vs16){13074,13074,13074,13074,13074,13074,13074,13074};
    const vs16 cGU = (vs16){-3211,-3211,-3211,-3211,-3211,-3211,-3211,-3211};
    const vs16 cGV = (vs16){-6660,-6660,-6660,-6660,-6660,-6660,-6660,-6660};
    const vs16 cBU = (vs16){16523,16523,16523,16523,16523,16523,16523,16523};
    vs16 yy = vec_mradds(y, cY, z);
    *r = vec_mradds(v, cRV, yy);
    *g = vec_mradds(u, cGU, vec_mradds(v, cGV, yy));
    *b = vec_mradds(u, cBU, yy);
}

/* 16 pixels: Y bytes, and 16 chroma bytes each already duplicated per pixel pair. */
static inline void yuv16_to_argb(vu8 Y, vu8 U2, vu8 V2, vu8 *out) {
    const vs16 off16 = (vs16){16,16,16,16,16,16,16,16};
    const vs16 off128 = (vs16){128,128,128,128,128,128,128,128};
    const vu16 two = vec_splat_u16(2);
    vs16 yh = vec_sl(vec_sub(UNPACK_HI(Y), off16), two),  yl = vec_sl(vec_sub(UNPACK_LO(Y), off16), two);
    vs16 uh = vec_sl(vec_sub(UNPACK_HI(U2), off128), two), ul = vec_sl(vec_sub(UNPACK_LO(U2), off128), two);
    vs16 vh = vec_sl(vec_sub(UNPACK_HI(V2), off128), two), vl = vec_sl(vec_sub(UNPACK_LO(V2), off128), two);
    vs16 rh, gh, bh, rl, gl, bl;
    yuv8_to_rgb(yh, uh, vh, &rh, &gh, &bh);
    yuv8_to_rgb(yl, ul, vl, &rl, &gl, &bl);
    vu8 R = vec_packsu(rh, rl), G = vec_packsu(gh, gl), B = vec_packsu(bh, bl);
    vu8 A = (vu8)vec_splat_s8(-1);
    vu8 ARh = vec_mergeh(A, R), ARl = vec_mergel(A, R);
    vu8 GBh = vec_mergeh(G, B), GBl = vec_mergel(G, B);
    out[0] = (vu8)vec_mergeh((vu16)ARh, (vu16)GBh);
    out[1] = (vu8)vec_mergel((vu16)ARh, (vu16)GBh);
    out[2] = (vu8)vec_mergeh((vu16)ARl, (vu16)GBl);
    out[3] = (vu8)vec_mergel((vu16)ARl, (vu16)GBl);
}

/* Requires w % 32 == 0 and 16-byte-aligned planes/rows. */
static void yuv420_to_argb_altivec(const uint8_t *Y, const uint8_t *U, const uint8_t *V,
                                   int w, int h, uint8_t *dst) {
    for (int y = 0; y < h; y++) {
        const uint8_t *yr = Y + y * w, *ur = U + (y / 2) * (w / 2), *vr = V + (y / 2) * (w / 2);
        vu8 *d = (vu8 *)(dst + 4 * y * w);
        for (int x = 0; x < w; x += 32, d += 8) {
            vu8 u = vec_ld(0, ur + x / 2), v = vec_ld(0, vr + x / 2);
            yuv16_to_argb(vec_ld(0, yr + x),  vec_mergeh(u, u), vec_mergeh(v, v), d);
            yuv16_to_argb(vec_ld(16, yr + x), vec_mergel(u, u), vec_mergel(v, v), d + 4);
        }
    }
}

static void yuv420_to_2vuy_altivec(const uint8_t *Y, const uint8_t *U, const uint8_t *V,
                                   int w, int h, uint8_t *dst) {
    for (int y = 0; y < h; y++) {
        const uint8_t *yr = Y + y * w, *ur = U + (y / 2) * (w / 2), *vr = V + (y / 2) * (w / 2);
        vu8 *d = (vu8 *)(dst + 2 * y * w);
        for (int x = 0; x < w; x += 32, d += 4) {
            vu8 u = vec_ld(0, ur + x / 2), v = vec_ld(0, vr + x / 2);
            vu8 uva = vec_mergeh(u, v), uvb = vec_mergel(u, v);
            vu8 ya = vec_ld(0, yr + x), yb = vec_ld(16, yr + x);
            d[0] = vec_mergeh(uva, ya); d[1] = vec_mergel(uva, ya);
            d[2] = vec_mergeh(uvb, yb); d[3] = vec_mergel(uvb, yb);
        }
    }
}
#endif

static int max_abs_diff(const uint8_t *a, const uint8_t *b, size_t n) {
    int m = 0;
    for (size_t i = 0; i < n; i++) { int d = abs(a[i] - b[i]); if (d > m) m = d; }
    return m;
}

typedef void (*conv_fn)(const uint8_t *, const uint8_t *, const uint8_t *, int, int, uint8_t *);

static double time_conv(conv_fn f, const uint8_t *Y, const uint8_t *U, const uint8_t *V, uint8_t *dst) {
    f(Y, U, V, FRAME_W, FRAME_H, dst);            /* warm */
    int reps = 10;
    double t0 = now_us();
    for (int i = 0; i < reps; i++) f(Y, U, V, FRAME_W, FRAME_H, dst);
    return (now_us() - t0) / reps / 1000.0;      /* ms per frame */
}

/* ---------- LZ4 on 64x64 tiles ---------- */
/* Gather one tile of a packed format (bpp bytes/pixel) into contiguous rows. */
static size_t gather_packed(const uint8_t *img, int bpp, int tx, int ty, int tw, int th, uint8_t *out) {
    for (int r = 0; r < th; r++)
        memcpy(out + r * tw * bpp, img + ((ty + r) * FRAME_W + tx) * bpp, tw * bpp);
    return (size_t)tw * th * bpp;
}

static size_t gather_yuv420(const uint8_t *Y, const uint8_t *U, const uint8_t *V,
                            int tx, int ty, int tw, int th, uint8_t *out) {
    size_t n = 0;
    for (int r = 0; r < th; r++, n += tw) memcpy(out + n, Y + (ty + r) * FRAME_W + tx, tw);
    for (int r = 0; r < th / 2; r++, n += tw / 2) memcpy(out + n, U + (ty / 2 + r) * (FRAME_W / 2) + tx / 2, tw / 2);
    for (int r = 0; r < th / 2; r++, n += tw / 2) memcpy(out + n, V + (ty / 2 + r) * (FRAME_W / 2) + tx / 2, tw / 2);
    return n;
}

typedef struct { char *comp; int clen, rawlen; } Tile;

static void bench_lz4(const char *name, const char *fmt, int kind /*0 packed,1 yuv420*/,
                      const uint8_t *img, int bpp, const uint8_t *Y, const uint8_t *U, const uint8_t *V) {
    int ntx = (FRAME_W + TILE - 1) / TILE, nty = (FRAME_H + TILE - 1) / TILE, nt = ntx * nty;
    Tile *tiles = calloc(nt, sizeof(Tile));
    uint8_t *raw = xmalloc_aligned(TILE * TILE * 4), *out = xmalloc_aligned(TILE * TILE * 4);
    size_t total_raw = 0, total_comp = 0;
    for (int i = 0; i < nt; i++) {
        int tx = (i % ntx) * TILE, ty = (i / ntx) * TILE;
        int tw = FRAME_W - tx < TILE ? FRAME_W - tx : TILE, th = FRAME_H - ty < TILE ? FRAME_H - ty : TILE;
        size_t n = kind ? gather_yuv420(Y, U, V, tx, ty, tw, th, raw) : gather_packed(img, bpp, tx, ty, tw, th, raw);
        int cap = LZ4_compressBound((int)n);
        tiles[i].comp = malloc(cap);
        tiles[i].clen = LZ4_compress_default((const char *)raw, tiles[i].comp, (int)n, cap);
        tiles[i].rawlen = (int)n;
        total_raw += n; total_comp += tiles[i].clen;
    }
    int reps = 10, bad = 0;
    double t0 = now_us();
    for (int r = 0; r < reps; r++)
        for (int i = 0; i < nt; i++)
            if (LZ4_decompress_safe(tiles[i].comp, (char *)out, tiles[i].clen, tiles[i].rawlen) != tiles[i].rawlen) bad++;
    double ms = (now_us() - t0) / reps / 1000.0;
    double fps_wire = 11.8e6 / total_comp;   /* 100BASE-TX payload ceiling */
    printf("  %-6s %-7s raw %7.0f KB  lz4 %7.0f KB (%4.1fx)  decomp %6.2f ms/frame %5.0f MB/s  wire-limit %6.1f fps%s\n",
           name, fmt, total_raw / 1024.0, total_comp / 1024.0, (double)total_raw / total_comp,
           ms, total_raw / ms / 1000.0, fps_wire, bad ? "  DECODE ERRORS" : "");
    for (int i = 0; i < nt; i++) free(tiles[i].comp);
    free(tiles); free(raw); free(out);
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "data";
    const char *names[] = { "code", "photo" };
    printf("== memory ==\n");
    bench_memory();

    uint8_t *Y = xmalloc_aligned(NPIX), *U = xmalloc_aligned(NPIX / 4), *V = xmalloc_aligned(NPIX / 4);
    uint16_t *p565 = xmalloc_aligned(NPIX * 2);
    uint8_t *ref = xmalloc_aligned(NPIX * 4), *out = xmalloc_aligned(NPIX * 4);

    for (int f = 0; f < 2; f++) {
        char path[512]; snprintf(path, sizeof path, "%s/%s.argb", dir, names[f]);
        uint8_t *argb = load_file(path, NPIX * 4);
        argb_to_rgb565(argb, p565, NPIX);
        argb_to_yuv420(argb, FRAME_W, FRAME_H, Y, U, V);

        printf("== %s frame: LZ4 per 64x64 tile (full frame = all %d tiles) ==\n", names[f],
               ((FRAME_W + TILE - 1) / TILE) * ((FRAME_H + TILE - 1) / TILE));
        bench_lz4(names[f], "argb32", 0, argb, 4, 0, 0, 0);
        bench_lz4(names[f], "rgb565", 0, (uint8_t *)p565, 2, 0, 0, 0);
        yuv420_to_2vuy_scalar(Y, U, V, FRAME_W, FRAME_H, out);
        bench_lz4(names[f], "2vuy422", 0, out, 2, 0, 0, 0);
        bench_lz4(names[f], "yuv420", 1, 0, 0, Y, U, V);

        printf("== %s frame: colour conversion, ms per full 1440x900 frame ==\n", names[f]);
        double ms;
        ms = time_conv(yuv420_to_argb_scalar, Y, U, V, ref);
        printf("  yuv420->argb  scalar   %6.2f ms\n", ms);
#ifdef __ALTIVEC__
        ms = time_conv(yuv420_to_argb_altivec, Y, U, V, out);
        printf("  yuv420->argb  altivec  %6.2f ms   (max diff vs scalar: %d)\n", ms, max_abs_diff(ref, out, NPIX * 4));
#endif
        ms = time_conv(yuv420_to_2vuy_scalar, Y, U, V, ref);
        printf("  yuv420->2vuy  scalar   %6.2f ms\n", ms);
#ifdef __ALTIVEC__
        ms = time_conv(yuv420_to_2vuy_altivec, Y, U, V, out);
        printf("  yuv420->2vuy  altivec  %6.2f ms   (max diff vs scalar: %d)\n", ms, max_abs_diff(ref, out, NPIX * 2));
#endif
        /* Round-trip quality of 4:2:0 vs the source (what YUV costs visually). */
        yuv420_to_argb_scalar(Y, U, V, FRAME_W, FRAME_H, ref);
        double se = 0; for (size_t i = 0; i < (size_t)NPIX * 4; i++) { if ((i & 3) == 0) continue; double d = ref[i] - argb[i]; se += d * d; }
        printf("  yuv420 round-trip RMS error vs source: %.2f (0-255)\n", __builtin_sqrt(se / (NPIX * 3.0)));
        free(argb);
    }
    return 0;
}
