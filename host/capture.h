/* Virtual display + ScreenCaptureKit capture for the host (capture.m), with a C interface.
 *
 * Privacy: only the virtual display is captured (the content filter names that one display),
 * frames stay in memory as RGB565, and nothing is written to disk. The virtual display
 * exists only while G4Bridge runs.
 */
#ifndef BRIDGE_CAPTURE_H
#define BRIDGE_CAPTURE_H

#include <stdint.h>
#include <CoreGraphics/CoreGraphics.h>

/* Must be called on the main thread before anything else (sets up NSApplication). */
void app_init(void);

/* Creates a w x h @ hz virtual display; returns its display ID, or 0 on failure. */
uint32_t vdisplay_create(int w, int h, double hz);

/* Global bounds of the virtual display (for injecting pointer events onto it). */
CGRect vdisplay_bounds(void);

/* Opens an animated test window covering the virtual display. With take_focus, G4Bridge
   activates and makes it the key window, so injected keystrokes land there and not in
   whatever app the user had focused. It shows the clicks and keys it receives. */
void test_window_open(uint32_t display_id, int take_focus);

/* Starts capturing display_id at w x h, up to fps. Blocks until the stream runs.
   Returns 0 on success; on failure prints why (e.g. Screen Recording not allowed). */
int capture_start(uint32_t display_id, int w, int h, int fps);

/* Copies the newest captured frame (RGB565 big-endian, w x h) into dst if it is newer
   than *seen. Returns 1 if copied. */
int capture_copy_latest(uint16_t *dst, uint64_t *seen);

/* 1 if a frame newer than `seen` has been captured. */
int capture_has_new(uint64_t seen);

/* Runs the AppKit main loop forever (main thread); call after starting worker threads. */
void app_run(void);

#endif
