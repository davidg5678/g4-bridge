/* Synthetic input for testing the client's event tap on the iMac (no one at the keyboard).
 *   inputsynth SECONDS
 * Posts, at the HID level: the pointer moving in a circle at 60 Hz, a click every second,
 * and the text "hello g4 " typed one key every 150 ms. Events go through the session event
 * tap exactly like real hardware input. */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <unistd.h>
#include <ApplicationServices/ApplicationServices.h>

static void key(CGKeyCode k, int shift) {
    CGEventRef d = CGEventCreateKeyboardEvent(NULL, k, true), u = CGEventCreateKeyboardEvent(NULL, k, false);
    if (shift) { CGEventSetFlags(d, kCGEventFlagMaskShift); CGEventSetFlags(u, kCGEventFlagMaskShift); }
    CGEventPost(kCGHIDEventTap, d); usleep(20000); CGEventPost(kCGHIDEventTap, u);
    CFRelease(d); CFRelease(u);
}

int main(int argc, char **argv) {
    double secs = argc > 1 ? atof(argv[1]) : 5;
    /* "hello g4 ": h e l l o space g 4 space (US virtual key codes) */
    const CGKeyCode text[] = { 4, 14, 37, 37, 31, 49, 5, 21, 49 };
    int nt = sizeof text / sizeof text[0], ti = 0;
    int steps = (int)(secs * 60);
    for (int i = 0; i < steps; i++) {
        double a = i / 40.0;
        CGPoint p = CGPointMake(720 + 250 * cos(a), 300 + 150 * sin(a));
        CGEventRef m = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, p, kCGMouseButtonLeft);
        CGEventPost(kCGHIDEventTap, m); CFRelease(m);
        if (i % 60 == 30) {
            CGEventRef d = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseDown, p, kCGMouseButtonLeft);
            CGEventRef u = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseUp, p, kCGMouseButtonLeft);
            CGEventPost(kCGHIDEventTap, d); usleep(30000); CGEventPost(kCGHIDEventTap, u);
            CFRelease(d); CFRelease(u);
        }
        if (i % 9 == 0) key(text[ti++ % nt], 0);
        usleep(16667);
    }
    printf("inputsynth: %d pointer moves, %d clicks, %d keys\n", steps, steps / 60, (steps + 8) / 9);
    return 0;
}
