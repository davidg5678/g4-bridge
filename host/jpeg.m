#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#include "jpeg.h"

int jpeg_encode_xrgb(const uint8_t *xrgb, int w, int h, int stride, double quality, uint8_t *out, int cap) {
    @autoreleasepool {
        static CGColorSpaceRef cs;
        if (!cs) cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, xrgb, (size_t)stride * h, NULL);
        CGImageRef img = CGImageCreate(w, h, 8, 32, stride, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Big,
                                       dp, NULL, false, kCGRenderingIntentDefault);
        CFMutableDataRef data = CFDataCreateMutable(NULL, 0);
        CGImageDestinationRef dst = CGImageDestinationCreateWithData(data, CFSTR("public.jpeg"), 1, NULL);
        NSDictionary *opt = @{ (id)kCGImageDestinationLossyCompressionQuality: @(quality),
                               (id)kCGImageDestinationOptimizeColorForSharing: @NO };
        CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)opt);
        int n = 0;
        if (CGImageDestinationFinalize(dst)) {
            /* Drop any APP2 (ICC profile) and APP1 (Exif) segments ImageIO adds. */
            const uint8_t *p = CFDataGetBytePtr(data); long len = CFDataGetLength(data), i = 2;
            if (len > 4 && cap > 2) { out[0] = 0xFF; out[1] = 0xD8; n = 2; }
            while (n && i + 4 <= len && p[i] == 0xFF && p[i + 1] != 0xDA) {
                int seg = 2 + ((p[i + 2] << 8) | p[i + 3]);
                int drop = p[i + 1] == 0xE2 || p[i + 1] == 0xE1 || p[i + 1] == 0xED;   /* ICC, Exif, Photoshop */
                if (!drop) { if (n + seg > cap) { n = 0; break; } memcpy(out + n, p + i, seg); n += seg; }
                i += seg;
            }
            if (n && i < len) { if (n + (len - i) > cap) n = 0; else { memcpy(out + n, p + i, len - i); n += (int)(len - i); } }
        }
        CFRelease(dst); CFRelease(data); CGImageRelease(img); CGDataProviderRelease(dp);
        return n;
    }
}
