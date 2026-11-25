/* G4 Bridge menu-bar app: start/stop the bridge, see its status, open the dashboard.
 *
 * It runs the same tools/run-screen.sh as the terminal (via a login shell, so ssh, python3 and
 * the user's PATH work as they do there), so the two always behave alike. Status comes from
 * the live logs the bridge writes. No Dock icon (LSUIElement). REPO_DIR is set at build time.
 */
#import <Cocoa/Cocoa.h>
#include <signal.h>

#ifndef REPO_DIR
#error "build with -DREPO_DIR=..."
#endif

typedef enum { VIDEO_SMOOTH, VIDEO_SHARP, VIDEO_OFF } VideoMode;

@interface Bridge : NSObject <NSMenuDelegate>
@property (strong) NSStatusItem *item;
@property (strong) NSTask *task, *dashboard;
@property (strong) NSMenuItem *status, *detail, *startStop, *videoSmooth, *videoSharp, *videoOff, *audioItem;
@property VideoMode video;
@property BOOL stopping;
@end

static NSString *repo(void) { return @REPO_DIR; }

/* build/logs/menu.log: what the app did, and the output of the commands it ran. */
static NSFileHandle *menuLog(void) {
    static NSFileHandle *h;
    if (!h) {
        NSString *p = [repo() stringByAppendingPathComponent:@"build/logs/menu.log"];
        if (![[NSFileManager defaultManager] fileExistsAtPath:p]) [[NSFileManager defaultManager] createFileAtPath:p contents:nil attributes:nil];
        h = [NSFileHandle fileHandleForWritingAtPath:p]; [h seekToEndOfFile];
    }
    return h;
}
static void mlog(NSString *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    NSString *m = [[NSString alloc] initWithFormat:fmt arguments:ap]; va_end(ap);
    NSDateFormatter *f = [NSDateFormatter new]; f.dateFormat = @"HH:mm:ss";
    [menuLog() writeData:[[NSString stringWithFormat:@"%@ %@\n", [f stringFromDate:[NSDate date]], m] dataUsingEncoding:NSUTF8StringEncoding]];
}

static NSString *tailOf(NSString *path, NSUInteger bytes) {
    NSFileHandle *h = [NSFileHandle fileHandleForReadingAtPath:path];
    if (!h) return nil;
    unsigned long long size = [h seekToEndOfFile];
    [h seekToFileOffset:size > bytes ? size - bytes : 0];
    NSData *d = [h readDataToEndOfFile]; [h closeFile];
    return [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] ?: [[NSString alloc] initWithData:d encoding:NSISOLatin1StringEncoding];
}

/* Is a bridge host running (ours or one started from a terminal)? */
static BOOL hostRunning(void) {
    NSTask *t = [NSTask new]; t.launchPath = @"/usr/bin/pgrep";
    t.arguments = @[ @"-f", @"G4Bridge.app/Contents/MacOS/G4Bridge" ];
    t.standardOutput = [NSPipe pipe]; t.standardError = [NSPipe pipe];
    [t launch]; [t waitUntilExit];
    return t.terminationStatus == 0;
}

@implementation Bridge

- (NSMenuItem *)add:(NSMenu *)m title:(NSString *)t action:(SEL)a key:(NSString *)k {
    NSMenuItem *i = [[NSMenuItem alloc] initWithTitle:t action:a keyEquivalent:k ?: @""];
    i.target = self; [m addItem:i]; return i;
}

- (void)setup {
    NSString *vmode = [[NSUserDefaults standardUserDefaults] stringForKey:@"videoMode"];   /* sharp is the default */
    self.video = [vmode isEqualToString:@"smooth"] ? VIDEO_SMOOTH : [vmode isEqualToString:@"off"] ? VIDEO_OFF : VIDEO_SHARP;
    self.item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSMenu *m = [NSMenu new]; m.delegate = self; m.autoenablesItems = NO;
    self.status = [self add:m title:@"Stopped" action:nil key:nil]; self.status.enabled = NO;
    self.detail = [self add:m title:@"" action:nil key:nil]; self.detail.enabled = NO; self.detail.hidden = YES;
    [m addItem:[NSMenuItem separatorItem]];
    self.startStop = [self add:m title:@"Start Bridge" action:@selector(toggle:) key:@"s"];
    [m addItem:[NSMenuItem separatorItem]];
    NSMenuItem *v = [self add:m title:@"Video" action:nil key:nil];
    NSMenu *vm = [NSMenu new]; vm.autoenablesItems = NO; v.submenu = vm;
    self.videoSharp = [self add:vm title:@"Sharp: up to 30 fps, sized to the video's frame rate" action:@selector(pickVideo:) key:nil];
    self.videoSmooth = [self add:vm title:@"Smooth: 60 fps, 480×300" action:@selector(pickVideo:) key:nil];
    self.videoOff = [self add:vm title:@"Off: always use tiles" action:@selector(pickVideo:) key:nil];
    NSMenuItem *note = [[NSMenuItem alloc] initWithTitle:@"Takes effect on the next start" action:nil keyEquivalent:@""];
    note.enabled = NO; [vm addItem:[NSMenuItem separatorItem]]; [vm addItem:note];
    self.audioItem = [self add:m title:@"Send Mac Audio to the iMac" action:@selector(toggleAudio:) key:nil];
    [m addItem:[NSMenuItem separatorItem]];
    [self add:m title:@"Open Dashboard" action:@selector(openDashboard:) key:@"d"];
    [self add:m title:@"Show Logs" action:@selector(showLogs:) key:nil];
    [m addItem:[NSMenuItem separatorItem]];
    [self add:m title:@"Quit G4 Bridge Menu" action:@selector(quit:) key:@"q"];
    self.item.menu = m;
    [self refresh];
    [NSTimer scheduledTimerWithTimeInterval:1.0 target:self selector:@selector(refresh) userInfo:nil repeats:YES];
}

- (void)setIcon:(BOOL)running {
    NSImage *img = [NSImage imageWithSystemSymbolName:@"display" accessibilityDescription:running ? @"G4 Bridge (running)" : @"G4 Bridge (stopped)"];
    img.template = YES;
    self.item.button.image = img;
    self.item.button.title = running ? @" G4" : @"";
    self.item.button.alphaValue = running ? 1.0 : 0.55;
}

- (void)refresh {
    BOOL ours = self.task && self.task.isRunning, running = ours || hostRunning();
    [self setIcon:running];
    self.startStop.title = running ? @"Stop Bridge" : @"Start Bridge";
    self.videoSmooth.state = self.video == VIDEO_SMOOTH ? NSControlStateValueOn : NSControlStateValueOff;
    self.videoSharp.state = self.video == VIDEO_SHARP ? NSControlStateValueOn : NSControlStateValueOff;
    self.videoOff.state = self.video == VIDEO_OFF ? NSControlStateValueOn : NSControlStateValueOff;
    self.audioItem.state = [[NSUserDefaults standardUserDefaults] boolForKey:@"noAudio"] ? NSControlStateValueOff : NSControlStateValueOn;
    if (!running) {
        self.status.title = self.stopping ? @"Stopping… (the iMac lets go within ~10 s)" : @"Stopped";
        if (!ours) self.stopping = NO;
        self.detail.hidden = YES; return;
    }
    /* Newest per-second line from the iMac, and whether video mode is on. */
    NSString *logs = [repo() stringByAppendingPathComponent:@"build/logs"];
    NSString *c = tailOf([logs stringByAppendingPathComponent:@"client.log"], 4096);
    NSString *h = tailOf([logs stringByAppendingPathComponent:@"host.log"], 16384);
    NSString *line = nil;
    for (NSString *l in [c componentsSeparatedByString:@"\n"]) if ([l hasPrefix:@"present"]) line = l;
    NSString *title = ours ? @"Running" : @"Running (started from a terminal)";
    if (line) {
        NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:@"present\\s+(\\d+) fps \\| cpu\\s+(\\d+)%" options:0 error:nil];
        NSTextCheckingResult *r = [re firstMatchInString:line options:0 range:NSMakeRange(0, line.length)];
        if (r) title = [NSString stringWithFormat:@"%@: %@ fps, iMac CPU %@%%", title,
                        [line substringWithRange:[r rangeAtIndex:1]], [line substringWithRange:[r rangeAtIndex:2]]];
    } else title = [title stringByAppendingString:@": starting…"];
    self.status.title = title;
    NSRange vOn = [h rangeOfString:@"video: region" options:NSBackwardsSearch], vOff = [h rangeOfString:@"video: stopped" options:NSBackwardsSearch];
    BOOL video = vOn.location != NSNotFound && (vOff.location == NSNotFound || vOn.location > vOff.location);
    NSRange bad = [h rangeOfString:@"verify through" options:NSBackwardsSearch];
    NSString *drift = @"";
    if (bad.location != NSNotFound) {
        NSString *rest = [h substringFromIndex:bad.location];
        drift = [rest rangeOfString:@": 0 of"].location != NSNotFound && [rest rangeOfString:@": 0 of"].location < 60 ? @" · drift check clean" : @" · drift check: mismatch!";
    }
    self.detail.title = [NSString stringWithFormat:@"Video mode %@%@", video ? @"on" : @"off", drift];
    self.detail.hidden = NO;
}

- (NSTask *)shell:(NSString *)cmd {
    NSTask *t = [NSTask new];
    t.launchPath = @"/bin/zsh";
    t.arguments = @[ @"-lc", cmd ];
    t.currentDirectoryPath = repo();
    t.standardOutput = menuLog();
    t.standardError = menuLog();
    return t;
}

- (void)toggle:(id)sender {
    BOOL ours = self.task && self.task.isRunning;
    mlog(@"toggle: ours=%d hostRunning=%d", ours, hostRunning());
    if (ours || hostRunning()) {
        self.stopping = YES;
        if (ours) [self.task terminate];                        /* the script's trap stops the host */
        else [[self shell:@"pkill -f G4Bridge.app/Contents/MacOS/G4Bridge"] launch];
    } else {
        NSString *args = self.video == VIDEO_SMOOTH ? @"--video-fps 60" : self.video == VIDEO_OFF ? @"--no-video" : @"";
        if ([[NSUserDefaults standardUserDefaults] boolForKey:@"noAudio"]) args = [args stringByAppendingString:@" --no-audio"];
        self.task = [self shell:[NSString stringWithFormat:@"HOST_ARGS='%@' exec tools/run-screen.sh", args]];
        @try { [self.task launch]; mlog(@"started run-screen.sh (pid %d, HOST_ARGS '%@')", self.task.processIdentifier, args); }
        @catch (NSException *e) { mlog(@"could not start: %@", e.reason); }
    }
    [self refresh];
}

- (void)toggleAudio:(id)sender {          /* takes effect on the next start */
    NSUserDefaults *d = [NSUserDefaults standardUserDefaults];
    [d setBool:![d boolForKey:@"noAudio"] forKey:@"noAudio"];
    [self refresh];
}

- (void)pickVideo:(NSMenuItem *)i {
    self.video = i == self.videoSharp ? VIDEO_SHARP : i == self.videoOff ? VIDEO_OFF : VIDEO_SMOOTH;
    [[NSUserDefaults standardUserDefaults] setObject:self.video == VIDEO_SMOOTH ? @"smooth" : self.video == VIDEO_OFF ? @"off" : @"sharp" forKey:@"videoMode"];
    [self refresh];
}

- (void)openDashboard:(id)sender {
    /* Start the dashboard server unless one is already listening (it exits if the port is busy). */
    if (!(self.dashboard && self.dashboard.isRunning)) {
        self.dashboard = [self shell:@"exec python3 tools/dashboard.py"];
        [self.dashboard launch];
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"http://127.0.0.1:8765"]];
    });
}

- (void)showLogs:(id)sender {
    [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:[repo() stringByAppendingPathComponent:@"build/logs"]]];
}

- (void)quit:(id)sender {
    if (self.task && self.task.isRunning) { [self.task terminate]; [self.task waitUntilExit]; }
    if (self.dashboard && self.dashboard.isRunning) [self.dashboard terminate];
    [NSApp terminate:nil];
}
@end

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        Bridge *b = [Bridge new];
        [b setup];
        mlog(@"menu app started");
        signal(SIGUSR1, SIG_IGN);                 /* kill -USR1 <pid> = click Start/Stop (for testing) */
        dispatch_source_t sig = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, dispatch_get_main_queue());
        dispatch_source_set_event_handler(sig, ^{ [b toggle:nil]; });
        dispatch_resume(sig);
        [NSApp run];
    }
    return 0;
}
