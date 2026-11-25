/* System audio via a muted Core Audio process tap (audiotap.m). */
#ifndef BRIDGE_AUDIOTAP_H
#define BRIDGE_AUDIOTAP_H
typedef void (*audiotap_fn)(const float *l, const float *r, int stride, int frames);
/* Starts tapping all system audio except G4Bridge's own, muting this Mac's output while it
   runs. Returns 0 and the sample rate, or -1 (unsupported, or permission refused). */
int audiotap_start(audiotap_fn cb, int *rate_out);
void audiotap_stop(void);
#endif
