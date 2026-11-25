/* The "lost connection" alert the iMac shows while the Mac is silent (asleep, cable out).
 *
 * Drawn once, at startup on the main thread, with Leopard's own Appearance Manager (HITheme):
 * the real alert background, caution icon, system fonts and blue indeterminate progress bar,
 * so it looks like any Mac OS X 10.5 alert. The result is an A,R,G,B premultiplied bitmap
 * (GL_BGRA + 8_8_8_8_REV on PowerPC) with room around the window for its shadow; the display
 * thread draws it over the dimmed last picture. Included by client.c.
 */
#include <Carbon/Carbon.h>

#define ALERT_PAD 36                       /* shadow room around the window */
#define ALERT_WIN_W 460
#define ALERT_WIN_H 156
#define ALERT_W (ALERT_WIN_W + 2 * ALERT_PAD)
#define ALERT_H (ALERT_WIN_H + 2 * ALERT_PAD)

static void alert_text(CGContextRef c, const char *s, ThemeFontID font, float x, float y, float w, float h) {
    CFStringRef str = CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
    CGContextSetRGBFillColor(c, 0, 0, 0, 1);         /* HITheme text uses the current fill colour */
    HIThemeTextInfo ti; memset(&ti, 0, sizeof ti);
    ti.version = 0; ti.state = kThemeStateActive; ti.fontID = font;
    ti.horizontalFlushness = kHIThemeTextHorizontalFlushLeft; ti.verticalFlushness = kHIThemeTextVerticalFlushTop;
    ti.truncationPosition = kHIThemeTextTruncationNone;
    HIRect r = CGRectMake(x, y, w, h);
    HIThemeDrawTextBox(str, &r, &ti, c, kHIThemeOrientationNormal);
    CFRelease(str);
}

/* Returns a malloc'd ALERT_W x ALERT_H bitmap, or NULL. */
static uint8_t *alert_render(void) {
    uint8_t *px = calloc((size_t)ALERT_W * ALERT_H, 4);
    if (!px) return NULL;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef c = CGBitmapContextCreate(px, ALERT_W, ALERT_H, 8, ALERT_W * 4, cs,
                                           kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Big);
    if (!c) { CGColorSpaceRelease(cs); free(px); return NULL; }
    /* Window: the theme's alert background, a soft drop shadow and a hairline edge. */
    CGRect win = CGRectMake(ALERT_PAD, ALERT_PAD, ALERT_WIN_W, ALERT_WIN_H);
    CGContextSaveGState(c);
    float sc[4] = { 0, 0, 0, 0.55f };
    CGColorRef shadow = CGColorCreate(cs, sc);
    CGContextSetShadowWithColor(c, CGSizeMake(0, -10), 24, shadow);
    HIThemeSetFill(kThemeBrushAlertBackgroundActive, NULL, c, kHIThemeOrientationInverted);
    CGContextFillRect(c, win);
    CGContextRestoreGState(c);
    CGColorRelease(shadow);
    HIThemeSetFill(kThemeBrushAlertBackgroundActive, NULL, c, kHIThemeOrientationInverted);
    CGContextFillRect(c, win);                       /* again, without the shadow's darkening */
    CGContextSetRGBStrokeColor(c, 0, 0, 0, 0.35f); CGContextSetLineWidth(c, 1);
    CGContextStrokeRect(c, CGRectInset(win, 0.5f, 0.5f));
    /* Caution icon (Quartz coordinates: origin bottom left). */
    IconRef icon;
    if (GetIconRef(kOnSystemDisk, kSystemIconsCreator, kAlertCautionIcon, &icon) == noErr) {
        CGRect ir = CGRectMake(ALERT_PAD + 24, ALERT_PAD + ALERT_WIN_H - 16 - 64, 64, 64);
        PlotIconRefInContext(c, &ir, kAlignNone, kTransformNone, NULL, kPlotIconRefNormalFlags, icon);
        ReleaseIconRef(icon);
    }
    /* Text and progress bar in flipped (top-left) coordinates, as HITheme expects. */
    CGContextTranslateCTM(c, 0, ALERT_H); CGContextScaleCTM(c, 1, -1);
    float x = ALERT_PAD + 108, w = ALERT_WIN_W - 108 - 24, y = ALERT_PAD + 16;
    alert_text(c, "Lost connection to the Mac", kThemeEmphasizedSystemFont, x, y, w, 20);
    alert_text(c, "The Mac stopped sending its screen. It may be asleep (for example, its lid "
                  "closed on battery) or the cable may be unplugged. The picture comes back by "
                  "itself when the Mac wakes.", kThemeSmallSystemFont, x, y + 24, w, 60);
    HIThemeTrackDrawInfo tr; memset(&tr, 0, sizeof tr);
    tr.version = 0; tr.kind = kThemeIndeterminateBar;
    tr.bounds = CGRectMake(x, y + 92, w, 14);
    tr.min = 0; tr.max = 100; tr.value = 0;
    tr.attributes = kThemeTrackHorizontal; tr.enableState = kThemeTrackActive;
    tr.trackInfo.progress.phase = 0;
    HIThemeDrawTrack(&tr, NULL, c, kHIThemeOrientationNormal);
    alert_text(c, "Waiting for the Mac \xE2\x80\x94 Control-Option-Command-Q quits.", kThemeMiniSystemFont,
               x, y + 114, w, 14);
    CGContextRelease(c); CGColorSpaceRelease(cs);
    return px;
}
