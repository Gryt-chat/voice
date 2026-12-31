/* The engine end to end with no network, as scripts/check-transport-worklets.ts does for the worklets:
   a beep through capture, a loopback that adds the SFU's sender id, and render. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/engine.h"

#define SR 48000
#define BLOCK 128

static gv_engine engine;
static int sent;

/* What the SFU does: the sender's id in front, then straight back. */
static void loopback(void *user, const uint8_t *packet, size_t len) {
  (void)user;
  uint8_t forwarded[4 + GV_HEADER_BYTES + GV_MAX_OPUS_BYTES] = {0, 0, 0, 7};
  memcpy(forwarded + 4, packet, len);
  gv_engine_receive(&engine, forwarded, len + 4);
  sent++;
}


/* A path with delay: packets come back DELAY_BLOCKS later, each way, as through a far SFU (GRYT-1836). */
#define DELAY_BLOCKS 15
static gv_engine far;
static uint8_t held[64][4 + GV_HEADER_BYTES + 16];
static size_t held_len[64];
static int held_due[64], n_held, block_no;
static double block_clock(void) { return block_no * BLOCK * 1000.0 / SR; }

#define PERIOD 960
static gv_engine deep;
static void to_deep(void *user, const uint8_t *packet, size_t len) {
  (void)user;
  uint8_t forwarded[4 + GV_HEADER_BYTES + GV_MAX_OPUS_BYTES] = {0, 0, 0, 5};
  memcpy(forwarded + 4, packet, len);
  gv_engine_receive(&deep, forwarded, len + 4);
}

static void delayed(void *user, const uint8_t *packet, size_t len) {
  (void)user;
  if (len > GV_HEADER_BYTES + 16 || n_held == 64) return;
  memcpy(held[n_held] + 4, packet, len);
  held[n_held][3] = 9;
  held_len[n_held] = len + 4;
  /* Probes only: audio would fill the queue, and only the round trip is under test. */
  held_due[n_held++] = packet[1] & GV_FLAG_PROBE ? block_no + DELAY_BLOCKS : -1;
}

/* One second with a 1 kHz beep at 0.5 s on the left. The right gets nothing when left_only, else a quarter
   of it when channels is 2, so the sides differ as a real stereo source does. */
static void run(int channels, int left_only, float *outL, float *outR) {
  static float in[BLOCK * 2], out[BLOCK * 2];
  for (int pos = 0; pos + BLOCK <= SR; pos += BLOCK) {
    for (int i = 0; i < BLOCK; i++) {
      int n = pos + i - SR / 2;
      float v = n >= 0 && n < SR * 8 / 100 ? 0.5f * sinf(2 * (float)M_PI * 1000 * n / SR) : 0;
      in[i * channels] = v;
      if (channels == 2) in[i * 2 + 1] = left_only ? 0 : v / 4;
    }
    gv_engine_capture(&engine, in, BLOCK, channels);
    gv_engine_render(&engine, out, BLOCK);
    for (int i = 0; i < BLOCK; i++) {
      outL[pos + i] = out[2 * i];
      outR[pos + i] = out[2 * i + 1];
    }
  }
}

/* GRYT-1823: what the engine sends follows gv_engine_set_bitrate, mid-call. */
static size_t counted_bytes;
static void count(void *user, const uint8_t *packet, size_t len) {
  (void)user, (void)packet;
  counted_bytes += len - GV_HEADER_BYTES;
}

static double kbps_sent(gv_engine *e) {
  static float in[BLOCK];
  counted_bytes = 0;
  for (int pos = 0; pos + BLOCK <= SR; pos += BLOCK) {
    for (int i = 0; i < BLOCK; i++) in[i] = 0.3f * sinf(0.05f * (pos + i)) + 0.1f * sinf(0.7f * (pos + i));
    gv_engine_capture(e, in, BLOCK, 1);
  }
  return counted_bytes * 8 / 1000.0;
}

static void bitrate_follows_setting(void) {
  static gv_engine e;
  gv_effect_settings off = {100, 0, 200, 0.8, 0, -20, 0, 50, 0};
  assert(gv_engine_init(&e, &off, 192000, 256000, count, NULL) == 0);
  double high = kbps_sent(&e);
  gv_engine_set_bitrate(&e, 96000);
  double low = kbps_sent(&e);
  printf("bitrate: %.0f kbps at 192, %.0f kbps at 96\n", high, low);
  assert(high > 170 && high < 210);
  assert(low > 85 && low < 110);
  gv_engine_destroy(&e);
}

/* The spectrum's samples: the newest, oldest first, after the volume, across the ring's wrap. */
static void scope_holds_the_newest(void) {
  static gv_engine e;
  gv_effect_settings half = {50, 0, 200, 0.8, 0, -20, 0, 50, 0};
  assert(gv_engine_init(&e, &half, 192000, 256000, NULL, NULL) == 0);
  float in[300], out[GV_SPECTRUM_MAX];
  for (int i = 0; i < 300; i++) in[i] = i / 1000.0f;
  gv_engine_capture(&e, in, 300, 1);
  gv_engine_scope(&e, out, GV_SPECTRUM_MAX);
  for (int i = 0; i < GV_SPECTRUM_MAX; i++) assert(fabsf(out[i] - (44 + i) / 2000.0f) < 1e-6f);
  gv_engine_destroy(&e);
}

/* An app sound plays over the call, deafened or not, and is handed back for the caller to free. */
static void a_cue_plays_on_top_and_is_handed_back(void) {
  static gv_engine e;
  gv_effect_settings off = {100, 0, 200, 0.8, 0, -20, 0, 50, 0};
  assert(gv_engine_init(&e, &off, 192000, 256000, NULL, NULL) == 0);
  gv_engine_set_output_gain(&e, 0);
  gv_cue *cue = malloc(sizeof *cue + 200 * 2 * sizeof(float));
  cue->frames = 200;
  for (int i = 0; i < 400; i++) cue->samples[i] = 0.25f;
  gv_engine_cue(&e, cue);
  float out[BLOCK * 2];
  gv_engine_render(&e, out, BLOCK);
  assert(out[0] == 0.25f && out[BLOCK * 2 - 1] == 0.25f && !atomic_load(&e.cue_spent));
  gv_engine_render(&e, out, BLOCK);
  assert(out[(200 - BLOCK) * 2 - 1] == 0.25f && out[(200 - BLOCK) * 2] == 0.0f);
  assert(atomic_load(&e.cue_spent) == cue && !e.cue);
  gv_engine_destroy(&e);
}

/* Pongs to members come at most 10 a second, as a bucket that starts full; the SFU's own pings, from sender 0, always. */
static int pongs;
static double ping_clock_ms;
static double ping_clock(void) { return ping_clock_ms; }
static void count_pongs(void *user, const uint8_t *packet, size_t len) {
  (void)user;
  pongs += len == GV_HEADER_BYTES + 7 && (packet[1] & GV_FLAG_PROBE) && packet[GV_HEADER_BYTES] == 2;
}

static int pings_answered(gv_engine *e, uint32_t sender, int n) {
  static float quiet[BLOCK];
  uint8_t ping[4 + GV_HEADER_BYTES + 5] = {(uint8_t)(sender >> 24), (uint8_t)(sender >> 16), (uint8_t)(sender >> 8), (uint8_t)sender};
  uint8_t body[5] = {1, 0, 0, 0, 1};
  gv_packet p = {GV_FLAG_PROBE, 0, 0, body, sizeof body};
  assert(gv_write_packet(&p, ping + 4, sizeof ping - 4) == GV_HEADER_BYTES + 5);
  int before = pongs;
  for (int i = 0; i < n; i++) {
    gv_engine_receive(e, ping, sizeof ping);
    gv_engine_capture(e, quiet, BLOCK, 1);
  }
  return pongs - before;
}

static void pongs_are_capped(void) {
  static gv_engine e;
  gv_effect_settings off = {100, 0, 200, 0.8, 0, -20, 0, 50, 0};
  assert(gv_engine_init(&e, &off, 192000, 256000, count_pongs, NULL) == 0);
  e.clock = ping_clock;
  gv_engine_set_sending(&e, 0);
  ping_clock_ms = 5000;
  assert(pings_answered(&e, 9, 100) == 10);
  assert(pings_answered(&e, 0, 50) == 50);
  ping_clock_ms += 500;
  assert(pings_answered(&e, 9, 100) == 5);
  ping_clock_ms += 10000;
  assert(pings_answered(&e, 9, 100) == 10);
  gv_engine_destroy(&e);
}

static uint8_t waiting[128][GV_QUEUE_BYTES];
static size_t waiting_len[128];
static int n_waiting, as_share;
static void hold(void *user, const uint8_t *packet, size_t len) {
  (void)user;
  if (packet[1] & GV_FLAG_PROBE) return;
  assert(n_waiting < 128);
  uint8_t *w = waiting[n_waiting];
  memcpy(w, as_share ? (uint8_t[4]){0x81, 0, 0, 7} : (uint8_t[4]){0, 0, 0, 7}, 4);
  memcpy(w + 4, packet, len);
  waiting_len[n_waiting++] = len + 4;
}

/* Over TCP nothing is lost, but every second the last 150 ms arrive at once. Counts the frames cut or made up. */
static uint32_t frames_spoiled_by_bursts(int share) {
  static gv_engine e;
  static float hum[480], out[960];
  gv_effect_settings off = {.volume = 100, .gate_release_ms = 200};
  as_share = share;
  assert(gv_engine_init(&e, &off, 192000, 256000, hold, NULL) == 0);
  for (int i = 0; i < 480; i++) hum[i] = 0.1f * sinf(2 * (float)M_PI * 500 * i / SR);
  for (int t = 0; t < 3000; t++) {
    gv_engine_capture(&e, hum, 480, 1);
    if (t < 100 || t % 100 >= 15) {
      for (int i = 0; i < n_waiting; i++) assert(gv_engine_queue_local(&e, waiting[i], waiting_len[i]) == 0);
      n_waiting = 0;
    }
    gv_engine_render(&e, out, 480);
  }
  gv_jitter *j = &e.senders[0].jitter;
  uint32_t spoiled = j->stats.lost + j->stats.late + j->stats.drained + j->stats.rebuffered;
  gv_engine_destroy(&e);
  n_waiting = 0;
  return spoiled;
}

/* Somebody talking 0.8 s of each second: ten bad seconds with a 60 ms burst every 1.5 s, then a clean line. */
static void a_voice_keeps_its_buffer_through_bursts_and_gives_it_back(void) {
  static gv_engine e;
  static float in[480], out[960];
  gv_effect_settings off = {.volume = 100, .gate_release_ms = 200};
  as_share = 0;
  assert(gv_engine_init(&e, &off, 192000, 256000, hold, NULL) == 0);
  uint32_t cut_in_patch = 0;
  float ms[GV_MAX_SENDERS];
  uint32_t ids[GV_MAX_SENDERS];
  for (int t = 0; t < 4000; t++) {
    for (int i = 0; i < 480; i++) in[i] = t % 100 < 80 ? 0.1f * sinf(2 * (float)M_PI * 500 * i / SR) : 0;
    gv_engine_capture(&e, in, 480, 1);
    if (t < 200 || t >= 1200 || t % 150 < 50 || t % 150 >= 56) {
      for (int i = 0; i < n_waiting; i++) assert(gv_engine_queue(&e, waiting[i], waiting_len[i]) == 0);
      n_waiting = 0;
    }
    gv_engine_render(&e, out, 480);
    if (t == 1200) cut_in_patch = e.senders[0].jitter.stats.drained;
    if (t == 1200) assert(gv_engine_buffered(&e, ids, ms, GV_MAX_SENDERS) == 1 && ms[0] >= 40);
  }
  assert(cut_in_patch == 0);
  assert(e.senders[0].jitter.stats.lost <= 60 / 2.5);
  assert(gv_engine_buffered(&e, ids, ms, GV_MAX_SENDERS) == 1 && ms[0] < 15);
  gv_engine_destroy(&e);
}

int main(void) {
  a_voice_keeps_its_buffer_through_bursts_and_gives_it_back();
  assert(frames_spoiled_by_bursts(1) == 0);
  assert(frames_spoiled_by_bursts(0) > 0);
  static float l[SR], r[SR];
  bitrate_follows_setting();
  pongs_are_capped();
  scope_holds_the_newest();
  a_cue_plays_on_top_and_is_handed_back();
  gv_effect_settings off = {100, 0, 200, 0.8, 0, -20, 0, 50, 0};
  assert(gv_engine_init(&engine, &off, 192000, 256000, loopback, NULL) == 0);

  run(1, 0, l, r);
  int onset = -1;
  for (int i = SR / 2; i < SR; i++)
    if (fabsf(l[i]) > 0.05f) { onset = i; break; }
  assert(onset > 0);
  double delay_ms = (onset - SR / 2) * 1000.0 / SR;
  float peak = 0, peakR = 0;
  for (int i = onset; i < onset + SR / 20; i++) {
    peak = fmaxf(peak, fabsf(l[i]));
    peakR = fmaxf(peakR, fabsf(r[i]));
  }
  assert(delay_ms > 0 && delay_ms < 15);
  assert(peak > 0.4f && peak < 0.6f && fabsf(peak - peakR) < 0.01f);

  /* A mono mic on one input of a two-input device: sent mono, in both ears at its own level. */
  run(2, 1, l, r);
  float left = 0, right = 0;
  for (int i = SR / 2; i < SR / 2 + SR / 10; i++) {
    left = fmaxf(left, fabsf(l[i]));
    right = fmaxf(right, fabsf(r[i]));
  }
  assert(left > 0.4f && left < 0.6f);
  assert(right > 0.4f && right < 0.6f);

  /* Real stereo, both sides heard and different: kept apart. */
  run(2, 0, l, r);
  left = right = 0;
  for (int i = SR / 2; i < SR / 2 + SR / 10; i++) {
    left = fmaxf(left, fabsf(l[i]));
    right = fmaxf(right, fabsf(r[i]));
  }
  assert(left > 0.4f && left < 0.6f);
  assert(right > 0.08f && right < 0.18f);

  /* Speaking (GRYT-1830): the gate is open with no threshold, so sender 7 is heard speaking. */
  uint32_t ids[GV_MAX_SENDERS];
  assert(gv_engine_speaking(&engine, ids, GV_MAX_SENDERS) == 1 && ids[0] == 7);
  /* Levels: sender 7 is heard, and the beep's tail has gone quiet by the end of the run. */
  float db[GV_MAX_SENDERS], mic_db;
  int mic_speaking;
  assert(gv_engine_levels(&engine, ids, db, GV_MAX_SENDERS, &mic_db, &mic_speaking) == 1 && ids[0] == 7);
  assert(db[0] < -40 && mic_speaking);
  /* A beep at 0.5 is about -9 dBFS as it's sent and as it's heard. */
  static float tone[BLOCK], out2[BLOCK * 2];
  for (int t = 0; t < SR / 10; t += BLOCK) {
    for (int i = 0; i < BLOCK; i++) tone[i] = 0.5f * sinf(2 * (float)M_PI * 1000 * (t + i) / SR);
    gv_engine_capture(&engine, tone, BLOCK, 1);
    gv_engine_render(&engine, out2, BLOCK);
  }
  gv_engine_levels(&engine, ids, db, GV_MAX_SENDERS, &mic_db, &mic_speaking);
  assert(mic_db > -11 && mic_db < -7);
  assert(db[0] > -12 && db[0] < -7);
  /* Buffered, for the latency estimate: sender 7 is named, with no more queued than the jitter buffer's ceiling. */
  float buffered[GV_MAX_SENDERS];
  assert(gv_engine_buffered(&engine, ids, buffered, GV_MAX_SENDERS) == 1 && ids[0] == 7);
  assert(buffered[0] >= 0 && buffered[0] < 70);
  /* Round trips (GRYT-1836): the loopback answers this engine's own pings, so the path back measures as nothing. */
  float rtt[GV_MAX_SENDERS];
  assert(gv_engine_rtt(&engine, ids, rtt, GV_MAX_SENDERS) == 1 && ids[0] == 7);
  assert(fabsf(rtt[0]) < 0.1f); /* the hold goes in tenths of a ms */
  /* Made-up frames (GRYT-2231): a clean loopback has none for sender 7. */
  uint32_t made_up[GV_MAX_SENDERS];
  assert(gv_engine_concealed(&engine, ids, made_up, GV_MAX_SENDERS) == 1 && ids[0] == 7 && made_up[0] == 0);
  /* Per-sender volume (GRYT-1831): sender 7 at half plays at half, measured on what was heard before the gain. */
  uint32_t seven = 7;
  float half = 0.5f, peak_half = 0;
  gv_engine_set_gains(&engine, &seven, &half, 1);
  for (int t = 0; t < SR / 10; t += BLOCK) {
    for (int i = 0; i < BLOCK; i++) tone[i] = 0.5f * sinf(2 * (float)M_PI * 1000 * (t + i) / SR);
    gv_engine_capture(&engine, tone, BLOCK, 1);
    gv_engine_render(&engine, out2, BLOCK);
    for (int i = 0; i < BLOCK * 2; i++) peak_half = fmaxf(peak_half, fabsf(out2[i]));
  }
  assert(peak_half > 0.2f && peak_half < 0.3f);
  gv_engine_set_gains(&engine, NULL, NULL, 0);

  /* Gated (GRYT-2225): a closed gate still sends, but the far side reads silence rather than the quiet left over. */
  gv_effect_settings gated = off;
  gated.gate_threshold = 101; /* the level tops out at 100, so this gate never opens */
  gv_engine_set_effects(&engine, &gated);
  int sent_gated = sent;
  /* A second clears the gate's release, the speaking hold and the buffer, with room to spare. */
  for (int t = 0; t < SR; t += BLOCK) {
    for (int i = 0; i < BLOCK; i++) tone[i] = 0.05f * sinf(2 * (float)M_PI * 1000 * (t + i) / SR);
    gv_engine_capture(&engine, tone, BLOCK, 1);
    gv_engine_render(&engine, out2, BLOCK);
  }
  assert(sent > sent_gated);
  assert(gv_engine_speaking(&engine, ids, GV_MAX_SENDERS) == 0);
  assert(gv_engine_levels(&engine, ids, db, GV_MAX_SENDERS, &mic_db, &mic_speaking) == 1 && isinf(db[0]));
  gv_engine_set_effects(&engine, &off);

  /* Muted: the timestamp keeps moving, but nothing is sent. */
  gv_engine_set_sending(&engine, 0);
  int before = sent;
  static float noise[BLOCK];
  for (int i = 0; i < BLOCK; i++) noise[i] = 0.3f;
  gv_engine_capture(&engine, noise, BLOCK, 1);
  gv_engine_capture(&engine, noise, BLOCK, 1);
  assert(sent == before);
  gv_engine_levels(&engine, ids, db, GV_MAX_SENDERS, &mic_db, &mic_speaking);
  assert(isinf(mic_db) && !mic_speaking);
  /* Nothing more arrives, so after the hold nobody is speaking. */
  static float silent[BLOCK * 2];
  for (int t = 0; t < SR * 3 / 10; t += BLOCK) gv_engine_render(&engine, silent, BLOCK);
  assert(gv_engine_speaking(&engine, ids, GV_MAX_SENDERS) == 0);

  gv_engine_destroy(&engine);
  /* Through a delayed path: 15 blocks is 40 ms each way, so the round trip has to come out at 80. */
  assert(gv_engine_init(&far, &off, 192000, 256000, delayed, NULL) == 0);
  far.clock = block_clock;
  static float silence[BLOCK], sink[BLOCK * 2];
  for (block_no = 0; block_no < 200; block_no++) {
    gv_engine_capture(&far, silence, BLOCK, 1);
    for (int i = 0; i < n_held; i++)
      if (held_due[i] == block_no) gv_engine_receive(&far, held[i], held_len[i]);
    gv_engine_render(&far, sink, BLOCK);
  }
  assert(gv_engine_rtt(&far, ids, rtt, GV_MAX_SENDERS) == 1 && ids[0] == 9);
  double want = 2 * DELAY_BLOCKS * BLOCK * 1000.0 / SR;
  assert(fabs(rtt[0] - want) < 0.1);
  gv_engine_destroy(&far);
  assert(gv_engine_init(&deep, &off, 192000, 256000, to_deep, NULL) == 0);
  static float hum[PERIOD], played[PERIOD * 2];
  for (int i = 0; i < PERIOD; i++) hum[i] = 0.1f * sinf(2 * (float)M_PI * 440 * i / SR);
  gv_engine_capture(&deep, hum, PERIOD, 1);
  for (int t = 0; t < 30 * SR / PERIOD; t++) {
    gv_engine_capture(&deep, hum, PERIOD, 1);
    gv_engine_render(&deep, played, PERIOD);
  }
  float deep_ms[GV_MAX_SENDERS];
  assert(gv_engine_buffered(&deep, ids, deep_ms, GV_MAX_SENDERS) == 1 && deep_ms[0] < 10);
  assert(gv_engine_concealed(&deep, ids, made_up, GV_MAX_SENDERS) == 1 && made_up[0] == 0);
  gv_engine_destroy(&deep);
  {
  /* A film's sound: 20 ms packets, heard after 40 ms, at its own volume, gone at once when it's told to stop. */
  static gv_engine cinema;
  assert(gv_engine_init(&cinema, &off, 192000, 256000, to_deep, NULL) == 0);
  OpusEncoder *music = gryt_encoder_create(SR, 2, 2049, 128000, 5);
  static float song[960 * 2];
  unsigned char opus[GV_FILM_BYTES];
  uint32_t film_id = 0x40000001u;
  float half = 0.5f, loud = 0, soft = 0, after = 0;
  int heard_at = -1;
  for (int t = 0; t < 100; t++) {
    for (int i = 0; i < 960; i++) song[i * 2] = song[i * 2 + 1] = 0.4f * sinf(2 * (float)M_PI * 440 * (float)(t * 960 + i) / SR);
    int n = gryt_encode(music, song, 960, opus, sizeof opus);
    assert(n > 0);
    if (t < 80) assert(gv_engine_film(&cinema, film_id, opus, (size_t)n) == 0);
    if (t == 40) {
      /* Behind more volumes than there can be senders. */
      uint32_t many[40];
      float volumes[40];
      for (int i = 0; i < 40; i++) many[i] = i == 39 ? film_id : 1000u + (uint32_t)i, volumes[i] = half;
      gv_engine_set_gains(&cinema, many, volumes, 40);
    }
    if (t == 80) assert(gv_engine_film(&cinema, film_id, NULL, 0) == 0);
    for (int k = 0; k < 960 / GV_FRAME; k++) {
      static float room[GV_FRAME * 2];
      gv_engine_render(&cinema, room, GV_FRAME);
      float top = 0;
      for (int i = 0; i < GV_FRAME * 2; i++) if (fabsf(room[i]) > top) top = fabsf(room[i]);
      if (top > 0.1f && heard_at < 0) heard_at = t;
      if (t > 10 && t < 40 && top > loud) loud = top;
      if (t > 50 && t < 80 && top > soft) soft = top;
      if (t > 80 && top > after) after = top;
    }
  }
  assert(heard_at == 1 && loud > 0.35f && loud < 0.5f && fabsf(soft - loud / 2) < 0.03f && after == 0);
  /* Far too much at once, and nonsense, do no harm. */
  for (int t = 0; t < 60; t++) gv_engine_film(&cinema, film_id, opus, 50);
  static float flood[GV_FRAME * 2];
  gv_engine_render(&cinema, flood, GV_FRAME);
  assert(gv_engine_film(&cinema, 0, opus, 50) == -1 && gv_engine_film(&cinema, 1, opus, GV_FILM_BYTES + 1) == -1);
  gryt_encoder_destroy(music);
  gv_engine_destroy(&cinema);
  }
  printf("native engine ok: a beep through capture and render in %.1f ms with no network, at %.2f; a one-sided mic sent in both ears; real stereo kept apart (right %.3f); muted sends nothing; speaking named and cleared; levels about -9 dB for a 0.5 beep, the mic silent when muted; per-sender volume; round trips measured to a tenth of a ms of a known delay; a buffer started a device period deep drains to %.1f ms\n",
         delay_ms, peak, right, deep_ms[0]);
  return 0;
}
