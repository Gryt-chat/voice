/* The engine on Apple's voice-processing unit: one duplex unit, so it cancels the speaker's echo out of the mic.
   iOS (ios/device_ios.m, which sets the audio session up first) and the macOS desktop helper both use it. */
#include <AudioToolbox/AudioToolbox.h>
#include <TargetConditionals.h>

#ifndef GV_VPIO_HAS_PREPARE
/* Only iOS has an audio session to set up first. */
static int gv_vpio_prepare(unsigned period) {
  (void)period;
  return 1;
}
#endif

#include <stdlib.h>
#include <string.h>

#include "device.h"

#define MAX_FRAMES 4096

struct gv_device {
  AudioUnit unit;
  gv_engine *engine;
  gv_tap_fn tap;
  void *user;
  float mic[MAX_FRAMES];
  float out[MAX_FRAMES * 2];
};

static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus,
                       UInt32 frames, AudioBufferList *io) {
  gv_device *d = ref;
  (void)bus;
  float *speaker = io->mBuffers[0].mData;
  if (frames > MAX_FRAMES) {
    memset(speaker, 0, io->mBuffers[0].mDataByteSize);
    return noErr;
  }
  AudioBufferList in = {.mNumberBuffers = 1};
  in.mBuffers[0] = (AudioBuffer){.mNumberChannels = 1, .mDataByteSize = frames * sizeof(float), .mData = d->mic};
  if (AudioUnitRender(d->unit, flags, ts, 1, frames, &in) != noErr) memset(d->mic, 0, frames * sizeof(float));
  if (d->tap) d->tap(d->user, d->mic, d->out, frames, 1, 0);
  gv_engine_capture(d->engine, d->mic, frames, 1);
  gv_engine_render(d->engine, d->out, frames);
  if (d->tap) d->tap(d->user, d->mic, d->out, frames, 1, 1);
  // The voice unit plays mono, so the engine's stereo mix is folded down.
  for (UInt32 i = 0; i < frames; i++) speaker[i] = 0.5f * (d->out[2 * i] + d->out[2 * i + 1]);
  return noErr;
}

static int set(AudioUnit u, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement el, const void *v, UInt32 size) {
  return AudioUnitSetProperty(u, id, scope, el, v, size) == noErr;
}

#if TARGET_OS_OSX
#include <CoreAudio/CoreAudio.h>

static int has_streams(AudioObjectID dev, int capture) {
  AudioObjectPropertyAddress a = {kAudioDevicePropertyStreams,
                                  capture ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput,
                                  kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  return AudioObjectGetPropertyDataSize(dev, &a, 0, NULL, &size) == noErr && size > 0;
}

static int device_name(AudioObjectID dev, char *out, size_t len) {
  AudioObjectPropertyAddress a = {kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  CFStringRef name = NULL;
  UInt32 size = sizeof name;
  if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &name) != noErr || !name) return 0;
  Boolean ok = CFStringGetCString(name, out, (CFIndex)len, kCFStringEncodingUTF8);
  CFRelease(name);
  return ok;
}

static int each_device(int (*fn)(void *ctx, AudioObjectID dev), void *ctx) {
  AudioObjectPropertyAddress a = {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, NULL, &size) != noErr) return -1;
  AudioObjectID ids[64];
  if (size > sizeof ids) size = sizeof ids;
  if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, ids) != noErr) return -1;
  int n = (int)(size / sizeof ids[0]);
  for (int i = 0; i < n; i++)
    if (fn(ctx, ids[i])) return 1;
  return 0;
}

struct find { const char *name; int capture; AudioObjectID found; };

static int match(void *ctx, AudioObjectID dev) {
  struct find *f = ctx;
  char name[256];
  if (!has_streams(dev, f->capture) || !device_name(dev, name, sizeof name) || !strstr(name, f->name)) return 0;
  f->found = dev;
  return 1;
}

/* 0 for the default device, -1 when a name was given and nothing matches it. */
static int pick(const char *name, int capture, AudioObjectID *out) {
  *out = 0;
  if (!name || !*name) return 0;
  struct find f = {name, capture, 0};
  if (each_device(match, &f) != 1) return -1;
  *out = f.found;
  return 0;
}

struct listing { void (*each)(void *user, int capture, const char *name); void *user; int n; };

static int list_one(void *ctx, AudioObjectID dev) {
  struct listing *l = ctx;
  char name[256];
  if (!device_name(dev, name, sizeof name)) return 0;
  for (int capture = 1; capture >= 0; capture--)
    if (has_streams(dev, capture)) l->each(l->user, capture, name), l->n++;
  return 0;
}

int gv_device_list(void (*each)(void *user, int capture, const char *name), void *user) {
  struct listing l = {each, user, 0};
  return each_device(list_one, &l) < 0 ? -1 : l.n;
}
#else
/* iOS routes through the audio session, so there's nothing to choose between. */
int gv_device_list(void (*each)(void *user, int capture, const char *name), void *user) {
  (void)each;
  (void)user;
  return 0;
}
#endif

gv_device *gv_device_start(gv_engine *engine, const char *capture, const char *playback, unsigned period, gv_tap_fn tap,
                           void *user) {
#if TARGET_OS_OSX
  AudioObjectID mic_dev, speaker_dev;
  if (pick(capture, 1, &mic_dev) < 0 || pick(playback, 0, &speaker_dev) < 0) return NULL;
#else
  (void)capture;
  (void)playback;
#endif
  if (!gv_vpio_prepare(period)) return NULL;

  gv_device *d = calloc(1, sizeof *d);
  if (!d) return NULL;
  d->engine = engine;
  d->tap = tap;
  d->user = user;

  AudioComponentDescription desc = {
      .componentType = kAudioUnitType_Output,
      .componentSubType = kAudioUnitSubType_VoiceProcessingIO,
      .componentManufacturer = kAudioUnitManufacturer_Apple,
  };
  AudioComponent comp = AudioComponentFindNext(NULL, &desc);
  if (!comp || AudioComponentInstanceNew(comp, &d->unit) != noErr) return free(d), NULL;

  UInt32 on = 1, max = MAX_FRAMES;
  AudioStreamBasicDescription mono = {
      .mSampleRate = 48000,
      .mFormatID = kAudioFormatLinearPCM,
      .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
      .mBytesPerPacket = sizeof(float),
      .mFramesPerPacket = 1,
      .mBytesPerFrame = sizeof(float),
      .mChannelsPerFrame = 1,
      .mBitsPerChannel = 32,
  };
  AURenderCallbackStruct cb = {.inputProc = render, .inputProcRefCon = d};
  int ok = set(d->unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &on, sizeof on) &&
#if TARGET_OS_OSX
           /* The voice unit's input bus is element 1 and its output bus element 0. */
           (!mic_dev || set(d->unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 1, &mic_dev, sizeof mic_dev)) &&
           (!speaker_dev || set(d->unit, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &speaker_dev, sizeof speaker_dev)) &&
#endif
           set(d->unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &mono, sizeof mono) &&
           set(d->unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &mono, sizeof mono) &&
           set(d->unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &max, sizeof max) &&
           set(d->unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb) &&
           AudioUnitInitialize(d->unit) == noErr && AudioOutputUnitStart(d->unit) == noErr;
  if (!ok) return gv_device_stop(d), NULL;
  return d;
}

void gv_device_stop(gv_device *d) {
  if (!d) return;
  AudioOutputUnitStop(d->unit);
  AudioUnitUninitialize(d->unit);
  AudioComponentInstanceDispose(d->unit);
  free(d);
}

int gv_device_mic_channels(const gv_device *d) {
  (void)d;
  return 1;
}

void gv_device_delay_ms(const gv_device *d, float *capture, float *playback) {
  (void)d;
  *capture = -1;
  *playback = -1;
}
