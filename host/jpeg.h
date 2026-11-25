/* JPEG encoding for the video rectangle (ImageIO). */
#ifndef BRIDGE_JPEG_H
#define BRIDGE_JPEG_H
#include <stdint.h>
/* Encodes a w x h image of 32-bit pixels (bytes X,R,G,B; stride bytes per row) at quality
   0..1 into out (cap bytes). No colour profile is embedded: the iMac's ImageIO decodes a
   profiled JPEG 3-4x slower (colour matching). Returns the byte count, or 0 on failure. */
int jpeg_encode_xrgb(const uint8_t *xrgb, int w, int h, int stride, double quality, uint8_t *out, int cap);
#endif
