/* The native engine as one handle, for the iOS and Android bridges (GRYT-1822): start it with the SFU's
   offer, change it while it runs, stop it. Engine, network and devices stay out of sight. */
#ifndef GRYT_VOICE_VOICE_H
#define GRYT_VOICE_VOICE_H

#include <stddef.h>
#include <stdint.h>

#include "effects.h"

typedef struct gv_cue gv_cue;

typedef struct gv_voice gv_voice;

/* The room_joined offer's udp part: addresses, session, the 32-byte key. NULL if any piece fails.
   ws_url is the SFU's /audio-ws with the ticket, or NULL for UDP only (net.h). */
gv_voice *gv_voice_start(const char *const *addrs, int n_addrs, uint32_t session, const uint8_t key[32],
                         const gv_effect_settings *effects, unsigned period, const char *ws_url);
void gv_voice_stop(gv_voice *v);
/* The mic with no call, for a settings page: levels only, or with hear set, your own voice back through the
   engine as the far side would get it. */
gv_voice *gv_voice_monitor(const gv_effect_settings *effects, unsigned period, int hear);
/* The mic before the effects and the mute in dBFS, and the gate's level, 0 to 100. */
void gv_voice_mic_input(gv_voice *v, float *raw_db, float *gate_level);
/* The mic after the volume as AnalyserNode's byte spectrum (effects.h), smoothed across calls. Returns the
   bin count, fft_size / 2, or 0 for a size it doesn't take. */
int gv_voice_mic_spectrum(gv_voice *v, int fft_size, double smoothing, uint8_t *bins);
/* Moves to these devices, by a substring of each name or NULL for the default. 0 when they started. */
int gv_voice_use_devices(gv_voice *v, const char *capture, const char *playback);
void gv_voice_set_sending(gv_voice *v, int on);
void gv_voice_set_output_gain(gv_voice *v, float gain);
void gv_voice_cue(gv_voice *v, gv_cue *cue);
void gv_voice_set_effects(gv_voice *v, const gv_effect_settings *effects);
/* Mono bits per second; stereo follows at 4/3 (GRYT-1823). */
void gv_voice_set_bitrate(gv_voice *v, int bitrate);
/* Which offered address answered, -1 while none has, or n_addrs while on /audio-ws. */
int gv_voice_route(const gv_voice *v);
/* The sender ids heard speaking, up to max (GRYT-1830). */
int gv_voice_speaking(gv_voice *v, uint32_t *ids, int max);
/* Every sender heard with its level in dBFS, and the mic's, for the halo (GRYT-1830). */
void gv_voice_set_gains(gv_voice *v, const uint32_t *ids, const float *gains, int n);
/* A forwarded packet that came some other way than the call's socket, played like one that didn't. -1 when full. */
int gv_voice_queue(gv_voice *v, const uint8_t *bytes, size_t len);
/* A packet of a film's own sound: see gv_engine_film. */
int gv_voice_film(gv_voice *v, uint32_t id, const uint8_t *opus, size_t len);
int gv_voice_levels(gv_voice *v, uint32_t *ids, float *db, int max, float *mic_db, int *mic_speaking);
int gv_voice_buffered(gv_voice *v, uint32_t *ids, float *ms, int max);
/* Measured round trips to each sender that answered a ping, in ms (GRYT-1836). */
int gv_voice_rtt(gv_voice *v, uint32_t *ids, float *ms, int max);
/* Frames made up for each sender, late or lost, for the call timeline (GRYT-2231). */
int gv_voice_concealed(gv_voice *v, uint32_t *ids, uint32_t *frames, int max);
/* The devices' buffered ms each way, -1 when unknown. */
void gv_voice_device_delay(gv_voice *v, float *capture, float *playback);

#endif
