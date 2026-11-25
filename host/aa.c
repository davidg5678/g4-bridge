/* See aa.h. Plain C; runs on the capture queue. */
#include "aa.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <arpa/inet.h>

void aa_defaults(AAConfig *c) {
    c->subpixel = 0.6f; c->bgr = 0; c->gamma = 1.4f; c->sharpen = 0.0f; c->dither = 0; c->display_gamma = 1.8f;
}

int aa_parse(AAConfig *c, const char *text) {
    AAConfig old = *c;
    const char *p = text;
    while (*p) {
        char key[32], val[32];
        const char *eol = strchr(p, '\n'); size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char line[128]; if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, p, len); line[len] = 0;
        char *hash = strchr(line, '#'); if (hash) *hash = 0;
        if (sscanf(line, " %31[a-z_] = %31s", key, val) == 2) {
            double v = atof(val);
            if (!strcmp(key, "subpixel")) c->subpixel = (float)fmin(fmax(v, 0), 1);
            else if (!strcmp(key, "bgr")) c->bgr = v != 0;
            else if (!strcmp(key, "gamma")) c->gamma = (float)fmin(fmax(v, 0.5), 3.0);
            else if (!strcmp(key, "display_gamma")) c->display_gamma = (float)fmin(fmax(v, 1.0), 3.0);
            else if (!strcmp(key, "sharpen")) c->sharpen = (float)fmin(fmax(v, 0), 2);
            else if (!strcmp(key, "dither")) c->dither = v != 0;
        }
        p += len + (eol ? 1 : 0);
        if (!eol) break;
    }
    return memcmp(&old, c, sizeof old) != 0;
}

void aa_describe(const AAConfig *c, char *buf, size_t n) {
    snprintf(buf, n, "subpixel %.2f (%s), gamma %.2f, sharpen %.2f, dither %s, iMac display gamma %.2f%s",
             c->subpixel, c->bgr ? "BGR" : "RGB", c->gamma, c->sharpen, c->dither ? "on" : "off", c->display_gamma,
             c->display_gamma > 2.15f && c->display_gamma < 2.25f ? " (no conversion)" : "");
}

/* Area weights mapping output intervals onto source pixels. */
typedef struct { int first, count; float w[8]; } Span;

static void make_spans(Span *s, int n_out, int n_src) {
    double scale = (double)n_src / n_out;
    for (int i = 0; i < n_out; i++) {
        double a = i * scale, b = (i + 1) * scale;
        int f = (int)floor(a), l = (int)ceil(b) - 1;
        if (l >= n_src) l = n_src - 1;
        if (l - f + 1 > 8) l = f + 7;
        s[i].first = f; s[i].count = l - f + 1;
        double tot = 0;
        for (int k = 0; k < s[i].count; k++) {
            double lo = fmax(a, f + k), hi = fmin(b, f + k + 1);
            s[i].w[k] = (float)fmax(hi - lo, 0); tot += s[i].w[k];
        }
        for (int k = 0; k < s[i].count; k++) s[i].w[k] = tot > 0 ? (float)(s[i].w[k] / tot) : 0;
    }
}

/* sRGB value -> the value that gives the same light on a display of gamma g (set per frame). */
static uint8_t dg_lut[256]; static float dg_lut_g = -1;
static void set_display_gamma(float g) {
    if (g == dg_lut_g) return;
    for (int i = 0; i < 256; i++) {
        double v = i / 255.0, lin = v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
        int o = (int)lround(255.0 * pow(lin, 1.0 / g));
        dg_lut[i] = (uint8_t)(g > 2.15f && g < 2.25f ? i : o < 0 ? 0 : o > 255 ? 255 : o);
    }
    dg_lut_g = g;
}
static inline uint16_t pack565(int r, int g, int b, int x, int y, int dither) {
    static const int bayer[4][4] = { {0,8,2,10}, {12,4,14,6}, {3,11,1,9}, {15,7,13,5} };
    r = dg_lut[r]; g = dg_lut[g]; b = dg_lut[b];
    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b), mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    int r5, g6, b5;
    if (dither) {                                   /* thresholds spread over one 565 step */
        int t = bayer[y & 3][x & 3];
        r5 = (r * 31 + t * 16) / 255; g6 = (g * 63 + t * 16) / 255; b5 = (b * 31 + t * 16) / 255;
        if (r5 > 31) r5 = 31; if (g6 > 63) g6 = 63; if (b5 > 31) b5 = 31;
    } else if (mx - mn <= 3) {                      /* near-grey: keep it neutral (no tinted text edges) */
        int l = (r + g + b) / 3;
        r5 = b5 = (l * 31 + 127) / 255;
        int g_ideal = (l * 63 + 127) / 255;
        g6 = abs(g_ideal - 2 * r5) <= abs(g_ideal - (2 * r5 + 1)) ? 2 * r5 : 2 * r5 + 1;
        if (g6 > 63) g6 = 63;
    } else {                                        /* round to nearest (truncating darkened everything) */
        r5 = (r * 31 + 127) / 255; g6 = (g * 63 + 127) / 255; b5 = (b * 31 + 127) / 255;
    }
    return htons((uint16_t)((r5 << 11) | (g6 << 5) | b5));
}

void aa_process(const uint8_t *src, int sw, int sh, size_t stride, uint16_t *dst, int W, int H, const AAConfig *c) {
    static uint8_t *rgb; static int rgb_n;
    set_display_gamma(c->display_gamma);
    if (rgb_n != W * H) { free(rgb); rgb = malloc((size_t)W * H * 3); rgb_n = W * H; }
    if (sw == W && sh == H) {                       /* native: no resampling */
        if (c->sharpen <= 0) {
            for (int y = 0; y < H; y++) {
                const uint8_t *p = src + y * stride;
                for (int x = 0; x < W; x++, p += 4) dst[y * W + x] = pack565(p[2], p[1], p[0], x, y, c->dither);
            }
            return;
        }
        for (int y = 0; y < H; y++) {
            const uint8_t *p = src + y * stride; uint8_t *o = rgb + 3 * y * W;
            for (int x = 0; x < W; x++, p += 4, o += 3) { o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; }
        }
        goto finish;
    }
    static Span *hs, *vs; static int hs_n, hs_src, vs_n, vs_src;
    static float *acc, *sp; static int acc_w;
    static float lut[256], inv[4096]; static float lut_gamma = -1;
    if (hs_n != 3 * W || hs_src != sw) { free(hs); hs = malloc(sizeof(Span) * 3 * W); make_spans(hs, 3 * W, sw); hs_n = 3 * W; hs_src = sw; }
    if (vs_n != H || vs_src != sh) { free(vs); vs = malloc(sizeof(Span) * H); make_spans(vs, H, sh); vs_n = H; vs_src = sh; }
    if (acc_w != sw) { free(acc); acc = malloc(sizeof(float) * 3 * sw); free(sp); sp = malloc(sizeof(float) * 9 * W); acc_w = sw; }
    if (lut_gamma != c->gamma) {
        for (int i = 0; i < 256; i++) lut[i] = powf(i / 255.0f, c->gamma);
        for (int i = 0; i < 4096; i++) inv[i] = powf(i / 4095.0f, 1.0f / c->gamma) * 255.0f;
        lut_gamma = c->gamma;
    }
    static const float fir[5] = { 1 / 9.f, 2 / 9.f, 3 / 9.f, 2 / 9.f, 1 / 9.f };
    float s = c->subpixel;
    for (int y = 0; y < H; y++) {
        /* vertical: area-average the source rows into acc (per source column, R G B) */
        memset(acc, 0, sizeof(float) * 3 * sw);
        for (int k = 0; k < vs[y].count; k++) {
            const uint8_t *p = src + (size_t)(vs[y].first + k) * stride; float w = vs[y].w[k];
            for (int x = 0; x < sw; x++, p += 4) {
                acc[3 * x] += w * lut[p[2]]; acc[3 * x + 1] += w * lut[p[1]]; acc[3 * x + 2] += w * lut[p[0]];
            }
        }
        /* horizontal: area-average onto 3 subpixel intervals per output pixel */
        for (int i = 0; i < 3 * W; i++) {
            float r = 0, g = 0, b = 0;
            for (int k = 0; k < hs[i].count; k++) {
                const float *a = acc + 3 * (hs[i].first + k); float w = hs[i].w[k];
                r += w * a[0]; g += w * a[1]; b += w * a[2];
            }
            sp[3 * i] = r; sp[3 * i + 1] = g; sp[3 * i + 2] = b;
        }
        for (int x = 0; x < W; x++) {
            int out[3];
            for (int ch = 0; ch < 3; ch++) {
                float grey = (sp[3 * (3 * x) + ch] + sp[3 * (3 * x + 1) + ch] + sp[3 * (3 * x + 2) + ch]) / 3;
                /* this channel's stripe sits in third `pos` of the pixel; filter across neighbouring
                   thirds to limit colour fringes */
                int pos = c->bgr ? 2 - ch : ch;
                float sub = 0;
                for (int k = -2; k <= 2; k++) {
                    int si = 3 * x + pos + k;
                    if (si < 0) si = 0; if (si >= 3 * W) si = 3 * W - 1;
                    sub += fir[k + 2] * sp[3 * si + ch];
                }
                float v = grey + s * (sub - grey);
                int idx = (int)(v * 4095.0f + 0.5f); if (idx < 0) idx = 0; if (idx > 4095) idx = 4095;
                out[ch] = (int)(inv[idx] + 0.5f);
            }
            uint8_t *o = rgb + 3 * (y * W + x); o[0] = (uint8_t)out[0]; o[1] = (uint8_t)out[1]; o[2] = (uint8_t)out[2];
        }
    }
finish:;
    float a = c->sharpen;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            const uint8_t *o = rgb + 3 * (y * W + x);
            int v[3] = { o[0], o[1], o[2] };
            if (a > 0 && x > 0 && y > 0 && x < W - 1 && y < H - 1) {   /* unsharp mask, 4-neighbour blur */
                for (int ch = 0; ch < 3; ch++) {
                    int blur = (o[ch - 3] + o[ch + 3] + o[ch - 3 * W] + o[ch + 3 * W] + 4 * o[ch]) / 8;
                    int sv = (int)(o[ch] + a * (o[ch] - blur));
                    v[ch] = sv < 0 ? 0 : sv > 255 ? 255 : sv;
                }
            }
            dst[y * W + x] = pack565(v[0], v[1], v[2], x, y, c->dither);
        }
}
