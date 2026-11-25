/* Prints the iMac display's colour profile name and tone curves (read-only diagnostic). */
#include <stdio.h>
#include <string.h>
#include <ApplicationServices/ApplicationServices.h>
static unsigned be32(const unsigned char *p) { return (unsigned)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
int main(void) {
    CGDirectDisplayID d = CGMainDisplayID();
    CGGammaValue rmin, rmax, rg, gmin, gmax, gg, bmin, bmax, bg;
    if (CGGetDisplayTransferByFormula(d, &rmin, &rmax, &rg, &gmin, &gmax, &gg, &bmin, &bmax, &bg) == kCGErrorSuccess)
        printf("display transfer formula gamma: r %.3f g %.3f b %.3f\n", rg, gg, bg);
    CGColorSpaceRef cs = CGDisplayCopyColorSpace(d);
    CFDataRef icc = cs ? CGColorSpaceCopyICCProfile(cs) : NULL;
    if (!icc) { printf("no ICC profile\n"); return 0; }
    const unsigned char *p = CFDataGetBytePtr(icc); long n = CFDataGetLength(icc);
    unsigned count = be32(p + 128);
    for (unsigned i = 0; i < count && 132 + i * 12 + 12 <= (unsigned)n; i++) {
        const unsigned char *t = p + 132 + i * 12; unsigned off = be32(t + 4), sz = be32(t + 8);
        char sig[5] = { t[0], t[1], t[2], t[3], 0 };
        if (!strcmp(sig, "desc") && off + 12 < (unsigned)n) printf("profile: %.*s\n", (int)be32(p + off + 8) - 1, p + off + 12);
        if ((!strcmp(sig, "rTRC") || !strcmp(sig, "gTRC")) && off + 12 <= (unsigned)n) {
            const unsigned char *c = p + off;
            if (!memcmp(c, "curv", 4)) {
                unsigned k = be32(c + 8);
                if (k == 1) printf("%s: gamma %.3f\n", sig, (c[12] << 8 | c[13]) / 256.0);
                else printf("%s: table of %u, value at 50%%: %.3f (gamma ~%.2f)\n", sig, k,
                            (c[12 + (k / 2) * 2] << 8 | c[13 + (k / 2) * 2]) / 65535.0,
                            __builtin_log((c[12 + (k / 2) * 2] << 8 | c[13 + (k / 2) * 2]) / 65535.0) / __builtin_log(0.5));
            } else if (!memcmp(c, "para", 4)) {
                int g = (int)be32(c + 12); printf("%s: parametric gamma %.3f\n", sig, g / 65536.0);
            }
        }
        (void)sz;
    }
    return 0;
}
