/* System audio for the iMac, taken away from this Mac's speakers (macOS 14.2+ process taps).
 *
 * A global stereo tap of every process except G4Bridge, with CATapMuted: while it exists the
 * Mac's own output is silent, as if the iMac were the speaker. The tap is read through a
 * private aggregate device (clocked by the current default output). Everything is removed
 * when G4Bridge exits, normally or by SIGTERM/SIGINT, so the Mac's speakers come back.
 * Needs the "System Audio Recording" permission (NSAudioCaptureUsageDescription), asked once.
 */
#import <Foundation/Foundation.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreAudio/CATapDescription.h>
#import <CoreAudio/AudioHardwareTapping.h>
#import <AudioToolbox/AudioToolbox.h>
#include <signal.h>
#include <unistd.h>
#include <math.h>
#include "audiotap.h"

static AudioObjectID tap_id = kAudioObjectUnknown, agg_id = kAudioObjectUnknown;
static AudioDeviceIOProcID proc_id;
static audiotap_fn tap_cb;
static int tap_rate;

void audiotap_stop(void) {
    if (agg_id != kAudioObjectUnknown) {
        AudioDeviceStop(agg_id, proc_id);
        if (proc_id) AudioDeviceDestroyIOProcID(agg_id, proc_id);
        AudioHardwareDestroyAggregateDevice(agg_id);
        agg_id = kAudioObjectUnknown; proc_id = NULL;
    }
    if (tap_id != kAudioObjectUnknown) { AudioHardwareDestroyProcessTap(tap_id); tap_id = kAudioObjectUnknown; }
}

static OSStatus get_prop(AudioObjectID obj, AudioObjectPropertySelector sel, UInt32 qsize, const void *q, UInt32 size, void *out) {
    AudioObjectPropertyAddress a = { sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    return AudioObjectGetPropertyData(obj, &a, qsize, q, &size, out);
}

/* ---- the Mac's volume keys -> the iMac ----
   The tap hears every app before the output device's volume is applied, and mutes the
   speakers itself, so the volume keys would do nothing. Follow the default output device's
   volume (the slider and keys move it) and mute, as a gain the host applies before sending.
   Read on the HAL's notification thread, used by the audio thread. */
static volatile float vol_gain = 1, vol_scalar = 1;
static volatile int vol_mute, vol_seq;
static AudioObjectID vol_dev = kAudioObjectUnknown;
static void vol_update(void) {
    Float32 s = 1; UInt32 mute = 0, sz = sizeof s;
    AudioObjectPropertyAddress va = { kAudioHardwareServiceDeviceProperty_VirtualMainVolume, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain };
    if (AudioObjectGetPropertyData(vol_dev, &va, 0, NULL, &sz, &s)) s = 1;
    AudioObjectPropertyAddress ma = { kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain };
    sz = sizeof mute; if (AudioObjectGetPropertyData(vol_dev, &ma, 0, NULL, &sz, &mute)) mute = 0;
    /* The slider is a perceptual scalar: map it to decibels as the device would (channel 1). */
    Float32 db = s; float g;
    AudioObjectPropertyAddress ca = { kAudioDevicePropertyVolumeScalarToDecibels, kAudioDevicePropertyScopeOutput, 1 };
    sz = sizeof db;
    if (s <= 0) g = 0;
    else if (!AudioObjectGetPropertyData(vol_dev, &ca, 0, NULL, &sz, &db)) {
        Float32 top = 1; sz = sizeof top;              /* converted in place: dB at full volume */
        if (AudioObjectGetPropertyData(vol_dev, &ca, 0, NULL, &sz, &top)) top = 0;
        g = powf(10.0f, (db - top) / 20.0f);
    } else g = s * s * s;                                  /* no dB curve: a rough perceptual one */
    vol_gain = mute ? 0 : g; vol_scalar = s; vol_mute = mute != 0; vol_seq++;
    fprintf(stderr, "volume: Mac at %.0f%%%s -> gain %.1f dB\n", s * 100, mute ? " (muted)" : "",
            vol_gain > 0 ? 20 * log10f(vol_gain) : -120.0f);
}
static void vol_watch(void) {
    AudioObjectPropertyAddress d = { kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    UInt32 sz = sizeof vol_dev; AudioObjectGetPropertyData(kAudioObjectSystemObject, &d, 0, NULL, &sz, &vol_dev);
    dispatch_queue_t q = dispatch_queue_create("g4bridge.volume", DISPATCH_QUEUE_SERIAL);
    AudioObjectPropertyListenerBlock changed = ^(UInt32 n, const AudioObjectPropertyAddress *a) { (void)n; (void)a; vol_update(); };
    AudioObjectPropertyAddress va = { kAudioHardwareServiceDeviceProperty_VirtualMainVolume, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain };
    AudioObjectPropertyAddress ma = { kAudioDevicePropertyMute, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain };
    AudioObjectAddPropertyListenerBlock(vol_dev, &va, q, changed);
    AudioObjectAddPropertyListenerBlock(vol_dev, &ma, q, changed);
    vol_update();
}
float audiotap_gain(void) { return vol_gain; }
int audiotap_volume(float *scalar, int *mute) {
    if (vol_dev == kAudioObjectUnknown) return -1;
    *scalar = vol_scalar; *mute = vol_mute; return vol_seq;
}

/* The process-tap permission ("System Audio Recording Only", TCC service kTCCServiceAudioCapture)
   has no public API to check or request. Like Apple's sample and AudioCap, use the private
   TCC calls: report the status, and ask (the system prompt) if it was never decided. */
#include <dlfcn.h>
static int audio_permission(void) {                  /* 1 granted, 0 denied, -1 unknown */
    void *tcc = dlopen("/System/Library/PrivateFrameworks/TCC.framework/Versions/A/TCC", RTLD_NOW);
    if (!tcc) return -1;
    int (*preflight)(CFStringRef, CFDictionaryRef) = dlsym(tcc, "TCCAccessPreflight");
    void (*request)(CFStringRef, CFDictionaryRef, void (^)(Boolean)) = dlsym(tcc, "TCCAccessRequest");
    if (!preflight) return -1;
    int st = preflight(CFSTR("kTCCServiceAudioCapture"), NULL);   /* 0 authorised, 1 denied, 2 not decided */
    fprintf(stderr, "audio tap: permission %s\n", st == 0 ? "granted" : st == 1 ? "denied" : "not decided yet");
    if (st == 0) return 1;
    if (st == 1 || !request) return 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block Boolean ok = false;
    request(CFSTR("kTCCServiceAudioCapture"), NULL, ^(Boolean granted) { ok = granted; dispatch_semaphore_signal(sem); });
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC));
    fprintf(stderr, "audio tap: permission request %s\n", ok ? "granted" : "not granted");
    return ok ? 1 : 0;
}

int audiotap_start(audiotap_fn cb, int *rate_out) {
    @autoreleasepool {
        tap_cb = cb;
        {   /* The HAL finishes device setup through a run loop, by default the main thread's, which
               isn't running yet when the host starts the tap: give the HAL its own thread. */
            CFRunLoopRef none = NULL;
            AudioObjectPropertyAddress rl = { kAudioHardwarePropertyRunLoop, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            AudioObjectSetPropertyData(kAudioObjectSystemObject, &rl, 0, NULL, sizeof none, &none);
        }
        if (audio_permission() == 0) {
            fprintf(stderr, "audio tap: allow G4Bridge under System Settings > Privacy & Security > Screen & System Audio "
                            "Recording > System Audio Recording Only\n");
            return -1;
        }
        /* our own process object, to leave G4Bridge's sound out */
        pid_t pid = getpid(); AudioObjectID me = kAudioObjectUnknown;
        get_prop(kAudioObjectSystemObject, kAudioHardwarePropertyTranslatePIDToProcessObject, sizeof pid, &pid, sizeof me, &me);
        CATapDescription *desc = [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:
                                  me != kAudioObjectUnknown ? @[ @(me) ] : @[]];
        desc.name = @"G4Bridge to iMac";
        desc.privateTap = YES;
        desc.muteBehavior = CATapMuted;                        /* the Mac's speakers go quiet */
        OSStatus e = AudioHardwareCreateProcessTap(desc, &tap_id);
        if (e || tap_id == kAudioObjectUnknown) { fprintf(stderr, "audio tap unavailable (%d)\n", (int)e); tap_id = kAudioObjectUnknown; return -1; }
        atexit(audiotap_stop);   /* the host exits through exit() on SIGINT/SIGTERM too (after its goodbye) */
        vol_watch();

        CFStringRef tap_uid = NULL;
        get_prop(tap_id, kAudioTapPropertyUID, 0, NULL, sizeof tap_uid, &tap_uid);
        AudioStreamBasicDescription fmt; memset(&fmt, 0, sizeof fmt);
        get_prop(tap_id, kAudioTapPropertyFormat, 0, NULL, sizeof fmt, &fmt);
        AudioObjectID out_dev = kAudioObjectUnknown; CFStringRef out_uid = NULL;
        get_prop(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, 0, NULL, sizeof out_dev, &out_dev);
        get_prop(out_dev, kAudioDevicePropertyDeviceUID, 0, NULL, sizeof out_uid, &out_uid);
        if (!tap_uid || !out_uid) { fprintf(stderr, "audio tap: no tap or output device UID\n"); audiotap_stop(); return -1; }

        NSDictionary *agg = @{
            @kAudioAggregateDeviceNameKey: @"G4Bridge tap",
            @kAudioAggregateDeviceUIDKey: [NSUUID UUID].UUIDString,
            @kAudioAggregateDeviceIsPrivateKey: @YES,
            @kAudioAggregateDeviceIsStackedKey: @NO,
            @kAudioAggregateDeviceMainSubDeviceKey: (__bridge NSString *)out_uid,
            @kAudioAggregateDeviceSubDeviceListKey: @[ @{ @kAudioSubDeviceUIDKey: (__bridge NSString *)out_uid } ],
            @kAudioAggregateDeviceTapListKey: @[ @{ @kAudioSubTapUIDKey: (__bridge NSString *)tap_uid,
                                                   @kAudioSubTapDriftCompensationKey: @YES } ],
            @kAudioAggregateDeviceTapAutoStartKey: @YES,
        };
        e = AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)agg, &agg_id);
        if (e) { fprintf(stderr, "audio tap: aggregate device failed (%d)\n", (int)e); audiotap_stop(); return -1; }

        int float32 = (fmt.mFormatFlags & kAudioFormatFlagIsFloat) && fmt.mBitsPerChannel == 32;
        int nonint = (fmt.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0, ch = (int)fmt.mChannelsPerFrame;
        tap_rate = (int)fmt.mSampleRate;
        if (!float32 || ch < 1) { fprintf(stderr, "audio tap: unexpected format\n"); audiotap_stop(); return -1; }
        dispatch_queue_t q = dispatch_queue_create("g4bridge.tap", DISPATCH_QUEUE_SERIAL);
        e = AudioDeviceCreateIOProcIDWithBlock(&proc_id, agg_id, q,
            ^(const AudioTimeStamp *now, const AudioBufferList *in, const AudioTimeStamp *in_t, AudioBufferList *out, const AudioTimeStamp *out_t) {
                (void)now; (void)in_t; (void)out; (void)out_t;
                static int reported;
                if (!reported) { reported = 1; fprintf(stderr, "audio tap: receiving the Mac's sound\n"); }
                if (!in || !in->mNumberBuffers) return;
                if (nonint && in->mNumberBuffers >= 2) {
                    int frames = (int)(in->mBuffers[0].mDataByteSize / 4);
                    tap_cb(in->mBuffers[0].mData, in->mBuffers[1].mData, 1, frames);
                } else {
                    const float *p = in->mBuffers[0].mData; int c = (int)in->mBuffers[0].mNumberChannels; if (c < 1) c = 1;
                    int frames = (int)(in->mBuffers[0].mDataByteSize / (4 * c));
                    tap_cb(p, c > 1 ? p + 1 : p, c, frames);
                }
            });
        if (e || AudioDeviceStart(agg_id, proc_id)) { fprintf(stderr, "audio tap: could not start (%d)\n", (int)e); audiotap_stop(); return -1; }
        if (rate_out) *rate_out = tap_rate;
        return 0;
    }
}
