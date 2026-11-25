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

#include "aa.h"

/* Creates a virtual display for a w x h output @ hz; returns its display ID, or 0 on failure.
   ui_scale > 1 makes the UI bigger (it "looks like" w/ui_scale x h/ui_scale); with hidpi,
   macOS renders at 2x and the capture is resampled down to w x h (crisper text). */
uint32_t vdisplay_create(int w, int h, double hz, int hidpi, double ui_scale);

/* Pixel size macOS renders the virtual display at (capture this). */
void vdisplay_backing_size(int *w, int *h);

/* Global bounds of the virtual display (for injecting pointer events onto it). */
CGRect vdisplay_bounds(void);

/* Opens an animated test window covering the virtual display. With take_focus, G4Bridge
   activates and makes it the key window, so injected keystrokes land there and not in
   whatever app the user had focused. It shows the clicks and keys it receives. */
void test_window_open(uint32_t display_id, int take_focus);

/* Starts capturing display_id at w x h pixels, delivering ow x oh frames through the text
   pipeline (aa.h), up to fps. Blocks until the stream runs. Returns 0 on success; on failure
   prints why (e.g. Screen Recording not allowed). show_cursor draws this Mac's pointer into
   the frames (when the iMac isn't the input device, that's how you see where it is). */
int capture_start(uint32_t display_id, int w, int h, int ow, int oh, int fps, const AAConfig *aa, int show_cursor);
/* Restart the stream (after a sleep, or once ScreenCaptureKit stopped it); 0 on success. */
int capture_restart(void);
/* 1 once ScreenCaptureKit has stopped the stream with an error. */
int capture_stopped(void);
/* 1 while the Mac's screens are asleep (or the Mac is going to sleep). */
int screens_asleep(void);

/* System audio: call before capture_start. cb gets each captured buffer as float samples:
   left and right pointers with a stride (in floats) between consecutive samples. */
typedef void (*capture_audio_fn)(const float *l, const float *r, int stride, int frames);
void capture_set_audio(capture_audio_fn cb);

/* New pipeline settings; the newest captured frame is re-rendered right away. */
void capture_set_aa(const AAConfig *c);

/* Average pipeline time per frame (ms) since the last call. */
double capture_process_ms(void);

/* Copies the newest captured frame (RGB565 big-endian, w x h) into dst if it is newer
   than *seen. Returns 1 if copied. */
int capture_copy_latest(uint16_t *dst, uint64_t *seen);

/* 1 if a frame newer than `seen` has been captured. */
int capture_has_new(uint64_t seen);

/* Runs the AppKit main loop forever (main thread); call after starting worker threads. */
void app_run(void);

#endif
