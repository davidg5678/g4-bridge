/* Text-quality pipeline: resample a captured BGRA frame (any size, e.g. a 2x HiDPI
 * render) to the iMac's 1440x900 RGB565, with optional subpixel rendering for its RGB-stripe
 * LCD, a text-weight gamma, sharpening, and 565 quantization that keeps greys neutral. */
#ifndef BRIDGE_AA_H
#define BRIDGE_AA_H

#include <stdint.h>
#include <stddef.h>

typedef struct {
    float subpixel;     /* 0 = greyscale area resampling, 1 = full RGB-stripe subpixel rendering */
    int   bgr;          /* LCD stripe order: 0 = RGB (iMac G4), 1 = BGR */
    float gamma;        /* resampling space: 1.0 = in sRGB values (bolder text),
                           2.2 = in linear light (thinner, "physically correct") */
    float sharpen;      /* unsharp amount after resampling, 0 = off */
    int   dither;       /* ordered dither before 565 quantization (helps gradients, adds texture to text) */
    float display_gamma;/* the iMac's display gamma: frames are re-encoded from sRGB for it. Leopard's
                           default (and this iMac's profile, measured) is 1.8; sRGB content shown
                           on it unconverted looks washed out, text thin. 2.2 = no change. */
} AAConfig;

void aa_defaults(AAConfig *c);

/* Parses "key = value" lines (subpixel, bgr, gamma, sharpen, dither, display_gamma); unknown keys ignored.
   Returns 1 if anything changed. */
int aa_parse(AAConfig *c, const char *text);

void aa_describe(const AAConfig *c, char *buf, size_t n);

/* src: BGRA, sw x sh, stride bytes per row. dst: W x H, RGB565 stored big-endian.
   With sw == W and sh == H only quantization is applied. */
void aa_process(const uint8_t *src, int sw, int sh, size_t stride, uint16_t *dst, int W, int H, const AAConfig *c);

#endif
