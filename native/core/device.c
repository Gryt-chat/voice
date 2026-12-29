#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#include "../vendor/miniaudio/miniaudio.h"

#include "device.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
static int exclusive, exclusive_in_use;
void gv_device_set_exclusive(int which) { exclusive = which; }
int gv_device_exclusive_in_use(void) { return exclusive_in_use; }
#endif

struct gv_device {
  ma_context context;
  ma_device device;
  ma_device out;
  ma_pcm_rb ring;
  int split;
  gv_engine *engine;
  gv_tap_fn tap;
  void *user;
  float mic[4096 * 2];
};

static void callback(ma_device *dev, void *output, const void *input, ma_uint32 frames) {
  gv_device *d = dev->pUserData;
  int ch = (int)dev->capture.channels;
  if (frames > 4096) frames = 4096;
  memcpy(d->mic, input, frames * ch * sizeof(float));
  if (d->tap) d->tap(d->user, d->mic, output, frames, ch, 0);
  gv_engine_capture(d->engine, d->mic, frames, ch);
  gv_engine_render(d->engine, output, frames);
  if (d->tap) d->tap(d->user, d->mic, output, frames, ch, 1);
}

#ifdef _WIN32
/* Beside a shared speaker the mic gets its own device, feeding a ring the speaker's callback drains. The duplex loop
   runs at the mic's pace, so a slow or bursty one starved the speaker (GRYT-2830). The engine stays on its thread. */
static void on_mic(ma_device *dev, void *output, const void *input, ma_uint32 frames) {
  (void)output;
  gv_device *d = dev->pUserData;
  const float *in = input;
  ma_uint32 ch = dev->capture.channels;
  while (frames) {
    ma_uint32 n = frames;
    void *w;
    if (ma_pcm_rb_acquire_write(&d->ring, &n, &w) != MA_SUCCESS || !n) return;
    memcpy(w, in, n * ch * sizeof(float));
    ma_pcm_rb_commit_write(&d->ring, n);
    in += n * ch;
    frames -= n;
  }
}

static void on_speaker(ma_device *dev, void *output, const void *input, ma_uint32 frames) {
  (void)input;
  gv_device *d = dev->pUserData;
  int ch = (int)d->device.capture.channels;
  for (;;) {
    ma_uint32 n = 4096;
    void *r;
    if (ma_pcm_rb_acquire_read(&d->ring, &n, &r) != MA_SUCCESS || !n) break;
    memcpy(d->mic, r, n * ch * sizeof(float));
    ma_pcm_rb_commit_read(&d->ring, n);
    gv_engine_capture(d->engine, d->mic, n, ch);
  }
  gv_engine_render(d->engine, output, frames);
}

static int split_start(gv_device *d, const ma_device_config *c, int mic_exclusive) {
  ma_device_config in = ma_device_config_init(ma_device_type_capture), out = ma_device_config_init(ma_device_type_playback);
  in.capture = c->capture;
  out.playback = c->playback;
  in.sampleRate = out.sampleRate = c->sampleRate;
  in.performanceProfile = out.performanceProfile = c->performanceProfile;
  in.periodSizeInFrames = out.periodSizeInFrames = c->periodSizeInFrames;
  in.periods = out.periods = c->periods;
  if (mic_exclusive) {
    in.capture.shareMode = ma_share_mode_exclusive;
    in.periodSizeInFrames = 144;
    in.periods = 1;
  }
  in.dataCallback = on_mic;
  out.dataCallback = on_speaker;
  in.pUserData = out.pUserData = d;
  if (ma_device_init(&d->context, &in, &d->device) != MA_SUCCESS) return 0;
  if (d->device.capture.channels > 2) {
    ma_device_uninit(&d->device);
    in.capture.channels = 2;
    if (ma_device_init(&d->context, &in, &d->device) != MA_SUCCESS) return 0;
  }
  if (ma_pcm_rb_init(ma_format_f32, d->device.capture.channels, 48000 / 5, NULL, NULL, &d->ring) != MA_SUCCESS)
    return ma_device_uninit(&d->device), 0;
  if (ma_device_init(&d->context, &out, &d->out) != MA_SUCCESS) return ma_pcm_rb_uninit(&d->ring), ma_device_uninit(&d->device), 0;
  if (ma_device_start(&d->out) == MA_SUCCESS && ma_device_start(&d->device) == MA_SUCCESS) return d->split = 1;
  ma_device_uninit(&d->out);
  ma_device_uninit(&d->device);
  ma_pcm_rb_uninit(&d->ring);
  return 0;
}
#endif

static ma_device_id *find(ma_device_info *list, ma_uint32 n, const char *name) {
  for (ma_uint32 i = 0; name && i < n; i++) if (strstr(list[i].name, name)) return &list[i].id;
  return NULL;
}

int gv_device_list(void (*each)(void *user, int capture, const char *name), void *user) {
  ma_context context;
  if (ma_context_init(NULL, 0, NULL, &context) != MA_SUCCESS) return -1;
  ma_device_info *playback, *capture;
  ma_uint32 np, nc;
  int n = -1;
  if (ma_context_get_devices(&context, &playback, &np, &capture, &nc) == MA_SUCCESS) {
    for (ma_uint32 i = 0; i < nc; i++) each(user, 1, capture[i].name);
    for (ma_uint32 i = 0; i < np; i++) each(user, 0, playback[i].name);
    n = (int)(nc + np);
  }
  ma_context_uninit(&context);
  return n;
}

gv_device *gv_device_start(gv_engine *engine, const char *capture_name, const char *playback_name, unsigned period,
                           gv_tap_fn tap, void *user) {
  gv_device *d = calloc(1, sizeof *d);
  if (!d || ma_context_init(NULL, 0, NULL, &d->context) != MA_SUCCESS) return free(d), NULL;
  ma_device_info *playback, *capture;
  ma_uint32 np, nc;
  ma_context_get_devices(&d->context, &playback, &np, &capture, &nc);
  ma_device_config c = ma_device_config_init(ma_device_type_duplex);
  c.playback.pDeviceID = find(playback, np, playback_name);
  c.capture.pDeviceID = find(capture, nc, capture_name);
  c.playback.format = c.capture.format = ma_format_f32;
  c.playback.channels = 2;
  /* Up to two: a stereo mic stays stereo, a mono one reports one channel. */
  c.capture.channels = 0;
  c.sampleRate = 48000;
  c.periodSizeInFrames = period;
  c.periods = 2;
  c.performanceProfile = ma_performance_profile_low_latency;
#ifdef __ANDROID__
  /* A call, so the platform's echo canceller and noise suppressor run on the mic. */
  c.aaudio.usage = ma_aaudio_usage_voice_communication;
  c.aaudio.contentType = ma_aaudio_content_type_speech;
  c.aaudio.inputPreset = ma_aaudio_input_preset_voice_communication;
  c.opensl.streamType = ma_opensl_stream_type_voice;
  c.opensl.recordingPreset = ma_opensl_recording_preset_voice_communication;
#endif
  c.dataCallback = callback;
  c.pUserData = d;
  d->engine = engine;
  d->tap = tap;
  d->user = user;
  ma_result r = MA_ERROR;
#ifdef _WIN32
  ma_device_config shared = c;
  exclusive_in_use = 0;
  /* Only a device found by name, so an unnamed default shared with games is never taken. 144 is 3 ms; miniaudio
     doubles it until the driver accepts. */
  int mic = (exclusive & GV_EXCLUSIVE_MIC) && c.capture.pDeviceID;
  int out = (exclusive & GV_EXCLUSIVE_SPEAKER) && c.playback.pDeviceID;
  if (!out && !tap && split_start(d, &c, mic)) {
    exclusive_in_use = mic;
    return d;
  }
  if (mic || out) {
    ma_device_config x = c;
    if (mic) x.capture.shareMode = ma_share_mode_exclusive;
    if (out) x.playback.shareMode = ma_share_mode_exclusive;
    x.periodSizeInFrames = 144;
    x.periods = 1;
    r = ma_device_init(&d->context, &x, &d->device);
    if (r == MA_SUCCESS) c = x, exclusive_in_use = 1;
  }
#endif
  if (r != MA_SUCCESS && ma_device_init(&d->context, &c, &d->device) != MA_SUCCESS) return ma_context_uninit(&d->context), free(d), NULL;
  if (d->device.capture.channels > 2) {
    /* A multichannel interface: take its first two inputs. */
    ma_device_uninit(&d->device);
    c.capture.channels = 2;
    r = ma_device_init(&d->context, &c, &d->device);
#ifdef _WIN32
    if (r != MA_SUCCESS && exclusive_in_use) {
      c = shared;
      c.capture.channels = 2;
      exclusive_in_use = 0;
      r = ma_device_init(&d->context, &c, &d->device);
    }
#endif
    if (r != MA_SUCCESS) return ma_context_uninit(&d->context), free(d), NULL;
  }
  if (ma_device_start(&d->device) != MA_SUCCESS) return gv_device_stop(d), NULL;
  return d;
}

void gv_device_stop(gv_device *d) {
  if (!d) return;
  /* The speaker's callback reads the mic device's channel count, so the speaker stops first. */
  if (d->split) ma_device_uninit(&d->out);
  ma_device_uninit(&d->device);
  if (d->split) ma_pcm_rb_uninit(&d->ring);
  ma_context_uninit(&d->context);
  free(d);
}

int gv_device_mic_channels(const gv_device *d) { return (int)d->device.capture.channels; }

void gv_device_delay_ms(const gv_device *d, float *capture, float *playback) {
  const ma_device *m = &d->device;
  *capture = m->capture.internalSampleRate ? 1000.0f * m->capture.internalPeriodSizeInFrames / m->capture.internalSampleRate : -1;
  /* CoreAudio and PulseAudio pass the mic through a ring that miniaudio starts two periods full. WASAPI has none. */
  if (*capture >= 0 && m->duplexRB.rb.rb.pBuffer && m->sampleRate)
    *capture += 1000.0f * ma_pcm_rb_available_read((ma_pcm_rb *)&m->duplexRB.rb) / m->sampleRate;
  if (*capture >= 0 && d->split) *capture += 1000.0f * ma_pcm_rb_available_read((ma_pcm_rb *)&d->ring) / 48000;
  const ma_device *o = d->split ? &d->out : m;
  *playback = o->playback.internalSampleRate
                  ? 1000.0f * o->playback.internalPeriodSizeInFrames * o->playback.internalPeriods / o->playback.internalSampleRate
                  : -1;
}
