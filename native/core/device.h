/* The engine on a real microphone and speakers, through the vendored miniaudio: one duplex device whose
   callback captures into the engine and renders out of it. GRYT-1822. */
#ifndef GRYT_VOICE_DEVICE_H
#define GRYT_VOICE_DEVICE_H

#include "engine.h"

typedef struct gv_device gv_device;

/* Called on the audio thread after capture and before render, for tools that tap or inject audio. */
typedef void (*gv_tap_fn)(void *user, float *mic, float *out, unsigned frames, int mic_channels, int stage);

/* capture, playback: a substring of each device's name, or NULL for the system default. period: frames per callback
   (32 is ~0.7 ms). */
gv_device *gv_device_start(gv_engine *engine, const char *capture, const char *playback, unsigned period, gv_tap_fn tap,
                           void *user);
/* Every device the system offers, by name. Returns how many, or -1 when they can't be listed. */
int gv_device_list(void (*each)(void *user, int capture, const char *name), void *user);
void gv_device_stop(gv_device *d);
/* The channels the microphone actually gave, 1 or 2. */
int gv_device_mic_channels(const gv_device *d);
/* What the mic and the speaker buffers hold, in ms, or -1 when the back end can't tell. */
void gv_device_delay_ms(const gv_device *d, float *capture, float *playback);

#ifdef _WIN32
/* Opens the devices the user named in exclusive mode at the driver's minimum period, or shared when that fails. */
#define GV_EXCLUSIVE_SPEAKER 1
#define GV_EXCLUSIVE_MIC 2
/* A mask of GV_EXCLUSIVE_*: an exclusive mic keeps games from opening it, so it is its own choice. */
void gv_device_set_exclusive(int which);
/* Whether the last device started got exclusive mode. */
int gv_device_exclusive_in_use(void);
#endif

#endif
