/* Virtual display (private CGVirtualDisplay API, as used by DeskPad/BetterDisplay) and
 * ScreenCaptureKit capture of that display only. See capture.h. */
#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <QuartzCore/QuartzCore.h>
#include <pthread.h>
#include <arpa/inet.h>
#include "capture.h"

/* ---- private CoreGraphics virtual-display API (present since macOS 11; checked at runtime) ---- */
@interface CGVirtualDisplayDescriptor : NSObject
@property (retain, nonatomic) dispatch_queue_t queue;
@property (retain, nonatomic) NSString *name;
@property (nonatomic) uint32_t maxPixelsWide, maxPixelsHigh;
@property (nonatomic) CGSize sizeInMillimeters;
@property (nonatomic) uint32_t serialNum, productID, vendorID;
@property (copy, nonatomic) void (^terminationHandler)(id, id);
@end
@interface CGVirtualDisplayMode : NSObject
- (instancetype)initWithWidth:(NSUInteger)width height:(NSUInteger)height refreshRate:(double)rate;
@end
@interface CGVirtualDisplaySettings : NSObject
@property (retain, nonatomic) NSArray *modes;
@property (nonatomic) uint32_t hiDPI;
@end
@interface CGVirtualDisplay : NSObject
- (instancetype)initWithDescriptor:(CGVirtualDisplayDescriptor *)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings *)settings;
@property (readonly, nonatomic) CGDirectDisplayID displayID;
@end

static CGVirtualDisplay *vdisplay;

void app_init(void) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
}

uint32_t vdisplay_create(int w, int h, double hz) {
    if (!NSClassFromString(@"CGVirtualDisplay")) { fprintf(stderr, "CGVirtualDisplay not available\n"); return 0; }
    CGVirtualDisplayDescriptor *d = [[NSClassFromString(@"CGVirtualDisplayDescriptor") alloc] init];
    d.queue = dispatch_get_main_queue();
    d.name = @"iMac G4 (G4Bridge)";
    d.maxPixelsWide = (uint32_t)w; d.maxPixelsHigh = (uint32_t)h;
    d.sizeInMillimeters = CGSizeMake(367, 229);        /* 17" 16:10, so macOS picks ~100 dpi */
    d.vendorID = 0x4734; d.productID = 0x0017; d.serialNum = 0x2003;
    d.terminationHandler = ^(id a, id b) { (void)a; (void)b; fprintf(stderr, "virtual display terminated\n"); };
    vdisplay = [[NSClassFromString(@"CGVirtualDisplay") alloc] initWithDescriptor:d];
    if (!vdisplay) { fprintf(stderr, "could not create virtual display\n"); return 0; }
    CGVirtualDisplaySettings *s = [[NSClassFromString(@"CGVirtualDisplaySettings") alloc] init];
    s.hiDPI = 0;
    s.modes = @[ [[NSClassFromString(@"CGVirtualDisplayMode") alloc] initWithWidth:w height:h refreshRate:hz] ];
    if (![vdisplay applySettings:s]) { fprintf(stderr, "could not apply virtual display mode\n"); return 0; }
    return vdisplay.displayID;
}

CGRect vdisplay_bounds(void) { return vdisplay ? CGDisplayBounds(vdisplay.displayID) : CGRectZero; }

/* ---- test window: animated content on the virtual display ---- */
@interface TestView : NSView
@property (nonatomic) uint64_t tick;
@property (nonatomic) int clicks;
@property (nonatomic) NSPoint lastClick;
@property (nonatomic, strong) NSMutableString *typed;
@end
@implementation TestView
- (BOOL)isFlipped { return YES; }
- (void)step:(CADisplayLink *)link { (void)link; self.tick++; [self setNeedsDisplay:YES]; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)e { (void)e; return YES; }
- (void)mouseDown:(NSEvent *)e {               /* injected clicks land here: show them */
    self.clicks++;
    self.lastClick = [self convertPoint:e.locationInWindow fromView:nil];
    [self.window makeFirstResponder:self];
}
- (void)keyDown:(NSEvent *)e {                  /* injected keys land here (window is key) */
    if (!self.typed) self.typed = [NSMutableString string];
    if (e.keyCode == 51) { if (self.typed.length) [self.typed deleteCharactersInRange:NSMakeRange(self.typed.length - 1, 1)]; }
    else if (e.characters) [self.typed appendString:e.characters];
    if (self.typed.length > 60) [self.typed deleteCharactersInRange:NSMakeRange(0, self.typed.length - 60)];
}
- (void)drawRect:(NSRect)r {
    (void)r;
    NSRect b = self.bounds;
    [[NSColor colorWithCalibratedRed:0.11 green:0.12 blue:0.15 alpha:1] setFill];
    NSRectFill(b);
    NSDictionary *big = @{ NSFontAttributeName: [NSFont systemFontOfSize:40 weight:NSFontWeightBold],
                           NSForegroundColorAttributeName: [NSColor whiteColor] };
    NSDictionary *mono = @{ NSFontAttributeName: [NSFont monospacedSystemFontOfSize:15 weight:NSFontWeightRegular],
                            NSForegroundColorAttributeName: [NSColor colorWithCalibratedWhite:0.85 alpha:1] };
    [@"G4Bridge test window (captured from the virtual display)" drawAtPoint:NSMakePoint(40, 30) withAttributes:big];
    NSString *clock = [NSString stringWithFormat:@"frame %llu   %@", self.tick,
                       [NSDateFormatter localizedStringFromDate:[NSDate date] dateStyle:NSDateFormatterNoStyle
                                                      timeStyle:NSDateFormatterMediumStyle]];
    [clock drawAtPoint:NSMakePoint(40, 90) withAttributes:mono];
    /* moving colour box */
    double t = self.tick / 60.0;
    NSRect box = NSMakeRect(60 + 400 * (0.5 + 0.5 * sin(t)), 160 + 120 * (0.5 + 0.5 * cos(t * 0.7)), 200, 140);
    [[NSColor colorWithCalibratedHue:fmod(t * 0.1, 1) saturation:0.8 brightness:0.95 alpha:1] setFill];
    NSRectFill(box);
    /* scrolling text column, 2 px per frame, clipped to a panel */
    NSRect panel = NSMakeRect(800, 160, 600, 680);
    [[NSColor colorWithCalibratedWhite:0.05 alpha:1] setFill];
    NSRectFill(panel);
    [NSGraphicsContext saveGraphicsState];
    NSRectClip(panel);
    int lh = 20, off = (int)((self.tick * 2) % (lh * 200));
    for (int i = 0; i < 40; i++) {
        int line = (off / lh) + i, y = (int)panel.origin.y + i * lh - (off % lh);
        NSString *s = [NSString stringWithFormat:@"%05d  log line: the quick brown fox jumps over the lazy G4", line];
        [s drawAtPoint:NSMakePoint(panel.origin.x + 12, y) withAttributes:mono];
    }
    [NSGraphicsContext restoreGraphicsState];
    /* what injection delivered to this window */
    NSDictionary *inj = @{ NSFontAttributeName: [NSFont monospacedSystemFontOfSize:20 weight:NSFontWeightMedium],
                           NSForegroundColorAttributeName: [NSColor colorWithCalibratedRed:1 green:0.9 blue:0.5 alpha:1] };
    [[NSString stringWithFormat:@"clicks received: %d   last at %.0f,%.0f", self.clicks, self.lastClick.x, self.lastClick.y]
        drawAtPoint:NSMakePoint(40, 700) withAttributes:inj];
    [[NSString stringWithFormat:@"keys received: %@_", self.typed ? self.typed : @""] drawAtPoint:NSMakePoint(40, 740) withAttributes:inj];
    if (self.clicks) {
        [[NSColor colorWithCalibratedRed:1 green:0.3 blue:0.3 alpha:1] setFill];
        NSRectFill(NSMakeRect(self.lastClick.x - 6, self.lastClick.y - 6, 12, 12));
    }
}
@end

@interface KeyWindow : NSWindow        /* borderless windows can't become key by default */
@end
@implementation KeyWindow
- (BOOL)canBecomeKeyWindow { return YES; }
@end

static NSWindow *test_window;
static int test_window_focus;
static void test_window_try(uint32_t display_id, int attempts_left) {
    NSScreen *target = nil;
    for (NSScreen *s in [NSScreen screens])
        if ([s.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == display_id) target = s;
    if (!target) {                       /* AppKit learns about a new display from the run loop */
        if (attempts_left > 0)
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), dispatch_get_main_queue(),
                           ^{ test_window_try(display_id, attempts_left - 1); });
        else fprintf(stderr, "virtual display's NSScreen not found; no test window\n");
        return;
    }
    test_window = [[KeyWindow alloc] initWithContentRect:target.frame styleMask:NSWindowStyleMaskBorderless
                                                backing:NSBackingStoreBuffered defer:NO screen:target];
    [test_window setFrame:target.frame display:NO];
    TestView *v = [[TestView alloc] initWithFrame:NSMakeRect(0, 0, target.frame.size.width, target.frame.size.height)];
    test_window.contentView = v;
    test_window.opaque = YES;
    if (test_window_focus) {            /* injected keys go to the focused app: make it this window */
        [NSApp activateIgnoringOtherApps:YES];
        [test_window makeKeyAndOrderFront:nil];
        [test_window makeFirstResponder:v];
    } else {
        [test_window orderFrontRegardless];
    }
    /* Animate in step with the virtual display's refresh, like real apps do. (An NSTimer
       drifts against the display: ~1 frame in 8 stepped 0 or 2x, i.e. judder at the source.) */
    CADisplayLink *link = [v displayLinkWithTarget:v selector:@selector(step:)];
    [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    printf("test window open on the virtual display\n"); fflush(stdout);
}

void test_window_open(uint32_t display_id, int take_focus) {   /* runs once the app's run loop is going */
    test_window_focus = take_focus;
    dispatch_async(dispatch_get_main_queue(), ^{ test_window_try(display_id, 40); });
}

/* ---- ScreenCaptureKit ---- */
static pthread_mutex_t frame_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t *latest;
static int cap_w, cap_h;
static uint64_t latest_count;

@interface CaptureOutput : NSObject <SCStreamOutput, SCStreamDelegate>
@end
@implementation CaptureOutput
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sb)) return;
    CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (att && CFArrayGetCount(att)) {
        NSDictionary *info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(att, 0);
        NSNumber *status = info[SCStreamFrameInfoStatus];
        if (status && status.integerValue != SCFrameStatusComplete) return;   /* idle: nothing changed */
    }
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb) return;
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const uint8_t *base = CVPixelBufferGetBaseAddress(pb);
    size_t bpr = CVPixelBufferGetBytesPerRow(pb);
    int w = (int)CVPixelBufferGetWidth(pb), h = (int)CVPixelBufferGetHeight(pb);
    if (w > cap_w) w = cap_w;
    if (h > cap_h) h = cap_h;
    pthread_mutex_lock(&frame_lock);
    for (int y = 0; y < h; y++) {                       /* BGRA -> RGB565, big-endian for the G4 */
        const uint8_t *p = base + y * bpr;
        uint16_t *d = latest + y * cap_w;
        for (int x = 0; x < w; x++, p += 4)
            d[x] = htons((uint16_t)(((p[2] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[0] >> 3)));
    }
    latest_count++;
    pthread_mutex_unlock(&frame_lock);
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;
    fprintf(stderr, "capture stopped: %s\n", error.localizedDescription.UTF8String);
}
@end

static SCStream *stream;
static CaptureOutput *output;

int capture_start(uint32_t display_id, int w, int h, int fps) {
    cap_w = w; cap_h = h;
    latest = calloc((size_t)w * h, 2);
    __block SCDisplay *display = nil;
    __block NSString *err = nil;
    for (int attempt = 0; attempt < 20 && !display && !err; attempt++) {   /* a new display takes a moment to appear */
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent *content, NSError *e) {
            if (e) err = [e.localizedDescription copy];
            for (SCDisplay *d in content.displays) if (d.displayID == display_id) display = d;
            dispatch_semaphore_signal(sem);
        }];
        dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        if (!display && !err) usleep(250000);
    }
    if (err) {
        fprintf(stderr, "screen capture not available: %s\nAllow G4Bridge under System Settings > Privacy & Security > "
                        "Screen & System Audio Recording, then run again.\n", err.UTF8String);
        return -1;
    }
    if (!display) { fprintf(stderr, "virtual display %u not found by ScreenCaptureKit\n", display_id); return -1; }

    SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    cfg.width = (size_t)w; cfg.height = (size_t)h;
    cfg.pixelFormat = kCVPixelFormatType_32BGRA;
    cfg.minimumFrameInterval = CMTimeMake(1, fps * 2);   /* exactly 1/fps drops frames that arrive a hair early */
    cfg.queueDepth = 3;
    cfg.showsCursor = NO;                               /* the iMac draws its own cursor */
    cfg.colorSpaceName = kCGColorSpaceSRGB;
    output = [[CaptureOutput alloc] init];
    stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:output];
    NSError *addErr = nil;
    dispatch_queue_t q = dispatch_queue_create("g4bridge.capture", DISPATCH_QUEUE_SERIAL);
    if (![stream addStreamOutput:output type:SCStreamOutputTypeScreen sampleHandlerQueue:q error:&addErr]) {
        fprintf(stderr, "addStreamOutput: %s\n", addErr.localizedDescription.UTF8String); return -1;
    }
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block NSString *startErr = nil;
    [stream startCaptureWithCompletionHandler:^(NSError *e) {
        if (e) startErr = [e.localizedDescription copy];
        dispatch_semaphore_signal(sem);
    }];
    dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
    if (startErr) {
        fprintf(stderr, "could not start capture: %s\nAllow G4Bridge under System Settings > Privacy & Security > "
                        "Screen & System Audio Recording, then run again.\n", startErr.UTF8String);
        return -1;
    }
    return 0;
}

int capture_has_new(uint64_t seen) {
    pthread_mutex_lock(&frame_lock);
    int n = latest && latest_count != seen;
    pthread_mutex_unlock(&frame_lock);
    return n;
}

int capture_copy_latest(uint16_t *dst, uint64_t *seen) {
    int copied = 0;
    pthread_mutex_lock(&frame_lock);
    if (latest && latest_count != *seen) {
        memcpy(dst, latest, (size_t)cap_w * cap_h * 2);
        *seen = latest_count;
        copied = 1;
    }
    pthread_mutex_unlock(&frame_lock);
    return copied;
}

void app_run(void) { [NSApp run]; }
