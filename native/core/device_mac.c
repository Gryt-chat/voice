/* The macOS desktop device: Apple's voice unit on the built-in speakers, where there's an echo to cancel, and
   miniaudio on anything else, since a voice unit started later by another app can turn ours down (GRYT-2793). */
#define gv_device gv_vpio_device
#define gv_device_start gv_vpio_start
#define gv_device_stop gv_vpio_stop
#define gv_device_list gv_vpio_list
#define gv_device_mic_channels gv_vpio_mic_channels
#define gv_device_delay_ms gv_vpio_delay_ms
#include "device_vpio.c"
#undef gv_device
#undef gv_device_start
#undef gv_device_stop
#undef gv_device_list
#undef gv_device_mic_channels
#undef gv_device_delay_ms
#undef GRYT_VOICE_DEVICE_H

#define gv_device gv_ma_device
#define gv_device_start gv_ma_start
#define gv_device_stop gv_ma_stop
#define gv_device_list gv_ma_list
#define gv_device_mic_channels gv_ma_mic_channels
#define gv_device_delay_ms gv_ma_delay_ms
#include "device.c"
#undef gv_device
#undef gv_device_start
#undef gv_device_stop
#undef gv_device_list
#undef gv_device_mic_channels
#undef gv_device_delay_ms
#undef GRYT_VOICE_DEVICE_H

#include "device.h"

struct gv_device {
  gv_vpio_device *vpio;
  gv_ma_device *ma;
};

static int built_in_output(const char *playback) {
  AudioObjectID dev = 0;
  if (pick(playback, 0, &dev) < 0) return 0;
  UInt32 size = sizeof dev;
  AudioObjectPropertyAddress def = {kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
                                    kAudioObjectPropertyElementMain};
  if (!dev && AudioObjectGetPropertyData(kAudioObjectSystemObject, &def, 0, NULL, &size, &dev) != noErr) return 0;
  UInt32 transport = 0;
  size = sizeof transport;
  AudioObjectPropertyAddress a = {kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal,
                                  kAudioObjectPropertyElementMain};
  return AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &transport) == noErr &&
         transport == kAudioDeviceTransportTypeBuiltIn;
}

gv_device *gv_device_start(gv_engine *engine, const char *capture, const char *playback, unsigned period, gv_tap_fn tap,
                           void *user) {
  gv_device *d = calloc(1, sizeof *d);
  if (!d) return NULL;
  if (built_in_output(playback)) d->vpio = gv_vpio_start(engine, capture, playback, period, tap, user);
  else d->ma = gv_ma_start(engine, capture, playback, period, tap, user);
  if (!d->vpio && !d->ma) return free(d), NULL;
  return d;
}

int gv_device_list(void (*each)(void *user, int capture, const char *name), void *user) {
  return gv_vpio_list(each, user);
}

void gv_device_stop(gv_device *d) {
  if (!d) return;
  gv_vpio_stop(d->vpio);
  gv_ma_stop(d->ma);
  free(d);
}

int gv_device_mic_channels(const gv_device *d) {
  return d->vpio ? gv_vpio_mic_channels(d->vpio) : gv_ma_mic_channels(d->ma);
}

void gv_device_delay_ms(const gv_device *d, float *capture, float *playback) {
  if (d->vpio) gv_vpio_delay_ms(d->vpio, capture, playback);
  else gv_ma_delay_ms(d->ma, capture, playback);
}
