/* The native voice engine (GRYT-1822): what the transport worklets do (src/transport/processors.ts), in C.
   Audio in and out and the network stay with the host; the engine is called from the audio callback. */
#ifndef GRYT_VOICE_ENGINE_H
#define GRYT_VOICE_ENGINE_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "codec.h"
#include "effects.h"

/* Interleaved stereo at 48 kHz, freed by whoever calls gv_engine_cue. */
typedef struct gv_cue {
  size_t frames;
  float samples[];
} gv_cue;
#include "jitter.h"

#define GV_FRAME 120
#define GV_MAX_SENDERS 16
#define GV_PINGS 8
/* A share or a browser tab that is silent now has a volume too, so there are more of these than senders. */
#define GV_MAX_GAINS 64
/* Packets the network thread can hand over between two audio callbacks: a full second at 16 talkers would need 6400. */
#define GV_QUEUE_SLOTS 512
#define GV_QUEUE_BYTES (4 + GV_HEADER_BYTES + GV_MAX_OPUS_BYTES)
/* Packets from a second thread that isn't the network's, such as a share's sound coming in another way. */
#define GV_LOCAL_SLOTS 512

/* Films playing at once, and how much sound each can have waiting: half a second. */
#define GV_MAX_FILMS 4
#define GV_FILM_FRAMES 24000
/* The longest an Opus packet can be, 120 ms. Films use 20 ms ones, where calls use 2.5. */
#define GV_FILM_PACKET 5760
#define GV_FILM_SLOTS 64
#define GV_FILM_BYTES 1500

/* One packet, ready for the host to send to the SFU. Called on the audio thread, so it must not block. */
typedef void (*gv_send_fn)(void *user, const uint8_t *packet, size_t len);

typedef struct {
  uint32_t id;
  int used;
  double last_heard_ms;
  /* When a packet played last carried the speaking flag (GRYT-1830). */
  double last_speaking_ms;
  gv_jitter jitter;
  OpusDecoder *decoder;
  double spare_ms;
  uint32_t spare_trouble;
  /* The loudest this sender has been, fading over seconds, and for how many frames they've been far below it. */
  double loudest;
  int quiet_for;
  float pending[GV_FRAME * 2 * 2];
  size_t pending_frames;
} gv_sender;

/* A film's own sound, as the site sent it. It comes on time from this computer, so it needs no jitter buffer. */
typedef struct {
  uint32_t id;
  OpusDecoder *decoder;
  double last_heard_ms;
  /* Interleaved stereo, oldest first, playing once enough has come. */
  float pending[GV_FILM_FRAMES * 2];
  size_t pending_frames;
  int playing;
} gv_film;

typedef struct {
  gv_effects effects;
  OpusEncoder *mono, *stereo;
  float frame[GV_FRAME], stereo_frame[GV_FRAME * 2];
  size_t filled;
  int stereo_for;
  /* The side a one-sided mic is on: 0 neither, 1 left, 2 right. */
  int side;
  /* Set from the host's thread, read on the audio thread. */
  atomic_int sending;
  _Atomic float output_gain;
  gv_effect_settings pending_effects;
  atomic_bool effects_changed;
  /* A new mono bitrate waiting for the audio thread, 0 when none (GRYT-1823). */
  atomic_int pending_bitrate;
  /* Per-sender volume, handed over like the effects (GRYT-1831): anyone not listed plays at 1. */
  uint32_t gain_ids[GV_MAX_GAINS], pending_gain_ids[GV_MAX_GAINS];
  float gains[GV_MAX_GAINS], pending_gains[GV_MAX_GAINS];
  int n_gains, pending_n_gains;
  atomic_bool gains_changed;
  uint16_t seq;
  uint32_t timestamp;
  gv_send_fn send;
  void *user;
  double now_ms;
  /* Wall time in ms for the round trips, since now_ms only moves once a device period. Tests swap it. */
  double (*clock)(void);
  gv_sender senders[GV_MAX_SENDERS];
  /* Who is heard speaking, one sender id or 0 per slot, for another thread to read. */
  atomic_uint speaking[GV_MAX_SENDERS];
  /* Each slot's sender and how loud it was in the last render, in dBFS, for the halo. */
  atomic_uint slot_id[GV_MAX_SENDERS];
  _Atomic float level_db[GV_MAX_SENDERS];
  /* How much of each slot's audio is waiting to play, in ms: its jitter buffer plus decoded samples. */
  _Atomic float buffered_ms[GV_MAX_SENDERS];
  /* Frames Opus had to make up for each slot, late or lost, since that sender was first heard. */
  atomic_uint concealed[GV_MAX_SENDERS];
  /* Round-trip probes (GRYT-1836), all on the audio thread but the results: pings this engine sent, pongs it owes,
     and the measured round trip to each sender that answered, in ms. */
  uint32_t ping_nonce[GV_PINGS], pong_nonce[GV_PINGS], rng;
  double ping_at[GV_PINGS], pong_at[GV_PINGS], probe_at;
  int next_ping, n_pongs;
  /* Pongs owed to other members, as a token bucket: a flood of pings can't fill our send budget. */
  double pong_tokens, pong_refill_ms;
  atomic_uint rtt_id[GV_MAX_SENDERS];
  _Atomic float rtt_ms[GV_MAX_SENDERS];
  /* The mic as sent, after the effects: silent when muted or gated. */
  _Atomic float mic_db;
  atomic_bool mic_speaking;
  /* The mic as heard, before the effects and the mute, and the 0-100 level the gate decides on. */
  _Atomic float raw_db, gate_level;
  /* The newest mic samples after the volume, mixed as sent, for a spectrum on another thread. */
  _Atomic float scope[GV_SPECTRUM_MAX];
  atomic_uint scope_at;
  /* One producer (the network thread), one consumer (render, on the audio thread). */
  uint8_t queue[GV_QUEUE_SLOTS][GV_QUEUE_BYTES];
  uint16_t queue_len[GV_QUEUE_SLOTS];
  double queue_at[GV_QUEUE_SLOTS];
  atomic_uint queue_head, queue_tail;
  uint8_t local[GV_LOCAL_SLOTS][GV_QUEUE_BYTES];
  uint16_t local_len[GV_LOCAL_SLOTS];
  double local_at[GV_LOCAL_SLOTS];
  atomic_uint local_head, local_tail;
  gv_film films[GV_MAX_FILMS];
  float film_frame[GV_FILM_PACKET * 2];
  uint8_t film[GV_FILM_SLOTS][GV_FILM_BYTES];
  uint16_t film_len[GV_FILM_SLOTS];
  uint32_t film_id[GV_FILM_SLOTS];
  atomic_uint film_head, film_tail;
  /* render takes cue_next and hands a finished cue back in cue_spent, so the audio thread never frees. */
  gv_cue *_Atomic cue_next;
  gv_cue *_Atomic cue_spent;
  gv_cue *cue;
  size_t cue_at;
} gv_engine;

/* 0 on success. Bitrates in bits per second: Gryt sends 192000 mono, 256000 stereo. */
int gv_engine_init(gv_engine *e, const gv_effect_settings *s, int bitrate, int stereo_bitrate, gv_send_fn send, void *user);
void gv_engine_destroy(gv_engine *e);
/* Mic samples, interleaved when channels is 2. */
void gv_engine_capture(gv_engine *e, const float *in, size_t frames, int channels);
/* A packet from the SFU: the sender's u32 id, then the packet as it was sent. */
void gv_engine_receive(gv_engine *e, const uint8_t *bytes, size_t len);
/* gv_engine_receive for another thread: the packet waits for the next render. -1 when the queue is full. */
int gv_engine_queue(gv_engine *e, const uint8_t *bytes, size_t len);
/* gv_engine_queue for one more thread, alongside the network's. -1 when full. */
int gv_engine_queue_local(gv_engine *e, const uint8_t *bytes, size_t len);
/* An Opus packet of a film, any length, to be played now. None drops what's waiting, for a pause or a skip.
   Its volume is the gain for this id. From one thread at a time. -1 when the queue is full or the packet too big. */
int gv_engine_film(gv_engine *e, uint32_t id, const uint8_t *opus, size_t len);
/* Everyone mixed, interleaved stereo. Also moves the engine's clock on. */
void gv_engine_render(gv_engine *e, float *out, size_t frames);
void gv_engine_set_sending(gv_engine *e, int on);
/* What everyone is heard at: 0 when deafened, 1 as sent. */
void gv_engine_set_output_gain(gv_engine *e, float gain);
/* An app sound mixed into this output after the call volume, replacing one still playing. Takes ownership. */
void gv_engine_cue(gv_engine *e, gv_cue *cue);
/* Taken at the next capture, so the audio thread never reads half a change. */
void gv_engine_set_effects(gv_engine *e, const gv_effect_settings *s);
/* Mono bits per second, stereo at 4/3 of it. Taken at the next capture. */
void gv_engine_set_bitrate(gv_engine *e, int bitrate);
/* Each listed sender's volume, 1 = as sent; anyone else plays at 1. Taken at the next render. */
void gv_engine_set_gains(gv_engine *e, const uint32_t *ids, const float *gains, int n);
/* The sender ids heard speaking in the last 250 ms, up to max. Safe from any thread. */
int gv_engine_speaking(gv_engine *e, uint32_t *ids, int max);
/* Every sender heard and its level in dBFS, up to max, plus the mic's (GRYT-1830). Safe from any thread. */
int gv_engine_levels(gv_engine *e, uint32_t *ids, float *db, int max, float *mic_db, int *mic_speaking);
/* The mic before the effects and the mute in dBFS, and the gate's level, 0 to 100. */
void gv_engine_mic_input(gv_engine *e, float *raw_db, float *gate_level);
/* The newest n mic samples, oldest first, n up to GV_SPECTRUM_MAX. */
void gv_engine_scope(gv_engine *e, float *out, int n);
/* Every sender heard and how much of their audio is buffered, in ms, up to max. Safe from any thread. */
int gv_engine_buffered(gv_engine *e, uint32_t *ids, float *ms, int max);
/* Every sender that answered a ping and the measured round trip to them, in ms, up to max. Safe from any thread. */
int gv_engine_rtt(gv_engine *e, uint32_t *ids, float *ms, int max);
/* Every sender heard and how many of their frames were made up, late or lost, up to max. Safe from any thread. */
int gv_engine_concealed(gv_engine *e, uint32_t *ids, uint32_t *frames, int max);

#endif
