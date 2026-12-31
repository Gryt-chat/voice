#include "engine.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#define GV_PROBE_PING 1
#define GV_PROBE_PONG 2
#define GV_PROBE_EVERY_MS 1000
#define GV_PONGS_PER_S 10
#define SAMPLE_RATE 48000
#define FRAME_MS (GV_FRAME * 1000.0 / SAMPLE_RATE)
/* A film starts once it has 40 ms, so a packet that comes late isn't heard. */
#define FILM_READY 1920
/* Two seconds of stereo after the sides last differed, so a song doesn't flip back and forth. */
#define STEREO_HOLD_FRAMES (2 * SAMPLE_RATE / GV_FRAME)
/* A side is heard above about -70 dBFS, and silent beside the other 30 dB down: a mono mic on one input. */
#define HEARD 1e-7
#define SILENT_BESIDE 1e-3
#define OPUS_MAX_BITRATE 510000
/* Someone silent this long has left or muted: their decoder is freed until they speak again. */
#define SENDER_TIMEOUT_MS 10000
#define SPEAKING_HOLD_MS 250
#define SHARE_MS 180
/* 30 dB under the loudest, or under -50 dBFS, for 50 ms: the end of a word has died away. */
#define QUIET_BESIDE 1e-3
#define QUIET 1e-5
#define QUIET_FRAMES 20
#define LOUDEST_FADES 0.9995
#define VOICE_MAX_MS 100
#define SPARE_OVER_MS (2 * FRAME_MS)
#define SPARE_AFTER_MS 5000

static double monotonic_ms(void) {
#ifdef _WIN32
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

int gv_engine_init(gv_engine *e, const gv_effect_settings *s, int bitrate, int stereo_bitrate, gv_send_fn send, void *user) {
  memset(e, 0, sizeof *e);
  gv_effects_init(&e->effects, SAMPLE_RATE, s);
  e->mono = gryt_encoder_create(SAMPLE_RATE, 1, GV_OPUS_RESTRICTED_LOWDELAY, bitrate, 5);
  e->stereo = gryt_encoder_create(SAMPLE_RATE, 2, GV_OPUS_RESTRICTED_LOWDELAY, stereo_bitrate, 5);
  e->send = send;
  e->user = user;
  e->clock = monotonic_ms;
  atomic_init(&e->sending, 1);
  atomic_init(&e->output_gain, 1.0f);
  atomic_init(&e->effects_changed, false);
  atomic_init(&e->pending_bitrate, 0);
  atomic_init(&e->gains_changed, false);
  for (int i = 0; i < GV_MAX_SENDERS; i++) {
    atomic_init(&e->speaking[i], 0);
    atomic_init(&e->slot_id[i], 0);
    atomic_init(&e->level_db[i], -INFINITY);
    atomic_init(&e->concealed[i], 0);
    atomic_init(&e->buffered_ms[i], 0);
    atomic_init(&e->rtt_id[i], 0);
    atomic_init(&e->rtt_ms[i], 0);
  }
  e->rng = (uint32_t)(uintptr_t)e ^ 0x9e3779b9u;
  /* The first ping goes with the first audio rather than a second in. */
  e->probe_at = -GV_PROBE_EVERY_MS;
  e->pong_tokens = GV_PONGS_PER_S;
  atomic_init(&e->mic_db, -INFINITY);
  atomic_init(&e->mic_speaking, false);
  atomic_init(&e->raw_db, -INFINITY);
  atomic_init(&e->gate_level, 0.0f);
  return e->mono && e->stereo ? 0 : -1;
}

static void drop_sender(gv_sender *s) {
  if (s->decoder) gryt_decoder_destroy(s->decoder);
  memset(s, 0, sizeof *s);
}

static void drop_film(gv_film *f) {
  if (f->decoder) gryt_decoder_destroy(f->decoder);
  f->decoder = NULL;
  f->id = 0;
  f->pending_frames = 0;
  f->playing = 0;
}

void gv_engine_destroy(gv_engine *e) {
  for (int i = 0; i < GV_MAX_FILMS; i++) drop_film(&e->films[i]);
  if (e->mono) gryt_encoder_destroy(e->mono);
  if (e->stereo) gryt_encoder_destroy(e->stereo);
  for (int i = 0; i < GV_MAX_SENDERS; i++) drop_sender(&e->senders[i]);
  free(e->cue);
  free(atomic_exchange(&e->cue_next, NULL));
  free(atomic_exchange(&e->cue_spent, NULL));
}

void gv_engine_set_sending(gv_engine *e, int on) { atomic_store(&e->sending, on); }

void gv_engine_mic_input(gv_engine *e, float *raw_db, float *gate_level) {
  *raw_db = atomic_load(&e->raw_db);
  *gate_level = atomic_load(&e->gate_level);
}

void gv_engine_scope(gv_engine *e, float *out, int n) {
  unsigned end = atomic_load_explicit(&e->scope_at, memory_order_acquire);
  for (int i = 0; i < n; i++)
    out[i] = atomic_load_explicit(&e->scope[(end - (unsigned)n + (unsigned)i) % GV_SPECTRUM_MAX], memory_order_relaxed);
}

int gv_engine_levels(gv_engine *e, uint32_t *ids, float *db, int max, float *mic_db, int *mic_speaking) {
  int n = 0;
  for (int i = 0; i < GV_MAX_SENDERS && n < max; i++) {
    uint32_t id = atomic_load(&e->slot_id[i]);
    if (!id) continue;
    ids[n] = id;
    db[n++] = atomic_load(&e->level_db[i]);
  }
  *mic_db = atomic_load(&e->mic_db);
  *mic_speaking = atomic_load(&e->mic_speaking);
  return n;
}

int gv_engine_buffered(gv_engine *e, uint32_t *ids, float *ms, int max) {
  int n = 0;
  for (int i = 0; i < GV_MAX_SENDERS && n < max; i++) {
    uint32_t id = atomic_load(&e->slot_id[i]);
    if (!id) continue;
    ids[n] = id;
    ms[n++] = atomic_load(&e->buffered_ms[i]);
  }
  return n;
}

int gv_engine_concealed(gv_engine *e, uint32_t *ids, uint32_t *frames, int max) {
  int n = 0;
  for (int i = 0; i < GV_MAX_SENDERS && n < max; i++) {
    uint32_t id = atomic_load(&e->slot_id[i]);
    if (!id) continue;
    ids[n] = id;
    frames[n++] = atomic_load(&e->concealed[i]);
  }
  return n;
}

int gv_engine_rtt(gv_engine *e, uint32_t *ids, float *ms, int max) {
  int n = 0;
  for (int i = 0; i < GV_MAX_SENDERS && n < max; i++) {
    uint32_t id = atomic_load(&e->rtt_id[i]);
    if (!id) continue;
    ids[n] = id;
    ms[n++] = atomic_load(&e->rtt_ms[i]);
  }
  return n;
}

/* Under the last audio packet's seq and timestamp, so a client from before drops it rather than decoding it. */
static void send_probe(gv_engine *e, uint8_t kind, uint32_t nonce, double hold_ms) {
  uint8_t body[7] = {kind, (uint8_t)(nonce >> 24), (uint8_t)(nonce >> 16), (uint8_t)(nonce >> 8), (uint8_t)nonce, 0, 0};
  double tenths = hold_ms * 10 < 0 ? 0 : hold_ms * 10 > 0xffff ? 0xffff : hold_ms * 10;
  body[5] = (uint8_t)((unsigned)lround(tenths) >> 8);
  body[6] = (uint8_t)lround(tenths);
  uint8_t packet[GV_HEADER_BYTES + sizeof body];
  gv_packet p = {GV_FLAG_PROBE, (uint16_t)(e->seq - 1), e->timestamp, body, kind == GV_PROBE_PING ? 5u : 7u};
  size_t n = gv_write_packet(&p, packet, sizeof packet);
  if (n && e->send) e->send(e->user, packet, n);
}

/* Pongs go out muted too, so someone listening still has a round trip; pings only while sending, once a second. */
static void probe(gv_engine *e) {
  double now = e->clock();
  for (int i = 0; i < e->n_pongs; i++) send_probe(e, GV_PROBE_PONG, e->pong_nonce[i], now - e->pong_at[i]);
  e->n_pongs = 0;
  if (!atomic_load(&e->sending) || e->now_ms - e->probe_at < GV_PROBE_EVERY_MS) return;
  e->probe_at = e->now_ms;
  e->rng ^= e->rng << 13, e->rng ^= e->rng >> 17, e->rng ^= e->rng << 5;
  int at = e->next_ping++ % GV_PINGS;
  e->ping_nonce[at] = e->rng;
  e->ping_at[at] = now;
  send_probe(e, GV_PROBE_PING, e->rng, 0);
}

/* at is when the packet came off the network, not when render got to it. */
static void heard_probe(gv_engine *e, uint32_t sender, const gv_packet *p, double at) {
  if (p->opus_len < 5) return;
  const uint8_t *b = p->opus;
  uint32_t nonce = (uint32_t)b[1] << 24 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 8 | b[4];
  if (b[0] == GV_PROBE_PING && p->opus_len == 5 && e->n_pongs < GV_PINGS) {
    /* Sender 0 is the SFU checking our address, so a flood of peer pings can't starve it. */
    if (sender) {
      if (at > e->pong_refill_ms) {
        e->pong_tokens += (at - e->pong_refill_ms) * GV_PONGS_PER_S / 1000;
        if (e->pong_tokens > GV_PONGS_PER_S) e->pong_tokens = GV_PONGS_PER_S;
        e->pong_refill_ms = at;
      }
      if (e->pong_tokens < 1) return;
      e->pong_tokens -= 1;
    }
    e->pong_nonce[e->n_pongs] = nonce;
    e->pong_at[e->n_pongs++] = at;
    return;
  }
  if (b[0] != GV_PROBE_PONG || p->opus_len != 7) return;
  for (int i = 0; i < GV_PINGS; i++) {
    if (e->ping_nonce[i] != nonce || !nonce) continue;
    float rtt = (float)(at - e->ping_at[i] - ((b[5] << 8) | b[6]) / 10.0);
    int slot = -1;
    for (int k = 0; k < GV_MAX_SENDERS && slot < 0; k++)
      if (atomic_load(&e->rtt_id[k]) == sender) slot = k;
    for (int k = 0; k < GV_MAX_SENDERS && slot < 0; k++)
      if (!atomic_load(&e->rtt_id[k])) slot = k;
    if (slot < 0) return;
    atomic_store(&e->rtt_ms[slot], rtt);
    atomic_store(&e->rtt_id[slot], sender);
    return;
  }
}

int gv_engine_speaking(gv_engine *e, uint32_t *ids, int max) {
  int n = 0;
  for (int i = 0; i < GV_MAX_SENDERS && n < max; i++) {
    uint32_t id = atomic_load(&e->speaking[i]);
    if (id) ids[n++] = id;
  }
  return n;
}

void gv_engine_set_output_gain(gv_engine *e, float gain) { atomic_store(&e->output_gain, gain); }

void gv_engine_cue(gv_engine *e, gv_cue *cue) {
  free(atomic_exchange(&e->cue_spent, NULL));
  free(atomic_exchange(&e->cue_next, cue));
}

static void retire_cue(gv_engine *e) {
  gv_cue *none = NULL;
  if (!atomic_compare_exchange_strong(&e->cue_spent, &none, e->cue)) free(e->cue);
  e->cue = NULL;
}

static void mix_cue(gv_engine *e, float *out, size_t frames) {
  gv_cue *next = atomic_exchange(&e->cue_next, NULL);
  if (next) {
    if (e->cue) retire_cue(e);
    e->cue = next;
    e->cue_at = 0;
  }
  if (!e->cue) return;
  size_t left = e->cue->frames - e->cue_at, take = frames < left ? frames : left;
  for (size_t k = 0; k < take * 2; k++) out[k] += e->cue->samples[e->cue_at * 2 + k];
  e->cue_at += take;
  if (e->cue_at >= e->cue->frames) retire_cue(e);
}

/* shortcut: two changes within one audio block can tear; settings move by hand, so that's a few ms of odd gate. */
void gv_engine_set_gains(gv_engine *e, const uint32_t *ids, const float *gains, int n) {
  if (n > GV_MAX_SENDERS) n = GV_MAX_SENDERS;
  for (int i = 0; i < n; i++) {
    e->pending_gain_ids[i] = ids[i];
    e->pending_gains[i] = gains[i];
  }
  e->pending_n_gains = n;
  atomic_store(&e->gains_changed, true);
}

static float gain_for(const gv_engine *e, uint32_t id) {
  for (int i = 0; i < e->n_gains; i++)
    if (e->gain_ids[i] == id) return e->gains[i];
  return 1.0f;
}

void gv_engine_set_effects(gv_engine *e, const gv_effect_settings *s) {
  e->pending_effects = *s;
  atomic_store(&e->effects_changed, true);
}

void gv_engine_set_bitrate(gv_engine *e, int bitrate) { atomic_store(&e->pending_bitrate, bitrate); }

void gv_engine_capture(gv_engine *e, const float *in, size_t frames, int channels) {
  float left[512], right[512];
  if (atomic_exchange(&e->effects_changed, false)) e->effects.s = e->pending_effects;
  int bitrate = atomic_exchange(&e->pending_bitrate, 0);
  if (bitrate > 0) {
    opus_encoder_ctl(e->mono, OPUS_SET_BITRATE(bitrate));
    int stereo_bitrate = bitrate / 3 * 4;
    opus_encoder_ctl(e->stereo, OPUS_SET_BITRATE(stereo_bitrate < OPUS_MAX_BITRATE ? stereo_bitrate : OPUS_MAX_BITRATE));
  }
  probe(e);
  /* In chunks the effects take as one block, as the worklet gets 128 frames at a time. */
  for (size_t at = 0; at < frames; at += 128) {
    size_t n = frames - at < 128 ? frames - at : 128;
    int differ = 0;
    double pl = 0, pr = 0;
    for (size_t i = 0; i < n; i++) {
      left[i] = in[(at + i) * channels];
      right[i] = channels == 2 ? in[(at + i) * 2 + 1] : left[i];
      if (fabsf(left[i] - right[i]) > 1e-4f) differ = 1;
      pl += left[i] * left[i];
      pr += right[i] * right[i];
    }
    pl /= (double)n;
    pr /= (double)n;
    if (channels != 2) e->side = 0;
    else if (pl > HEARD && pr < pl * SILENT_BESIDE) e->side = 1;
    else if (pr > HEARD && pl < pr * SILENT_BESIDE) e->side = 2;
    else if (pl > HEARD && pr > HEARD) e->side = 0;
    if (e->side) e->stereo_for = 0;
    else if (differ) e->stereo_for = STEREO_HOLD_FRAMES;
    double raw = e->side == 2 ? pr : e->side == 1 ? pl : (pl > pr ? pl : pr);
    atomic_store(&e->raw_db, raw > 0 ? (float)(10 * log10(raw)) : -INFINITY);
    float volume = e->effects.s.volume > 0 ? (float)(e->effects.s.volume / 100) : 0;
    unsigned scope_at = atomic_load_explicit(&e->scope_at, memory_order_relaxed);
    for (size_t i = 0; i < n; i++) {
      float m = e->side == 1 ? left[i] : e->side == 2 ? right[i] : (left[i] + right[i]) / 2;
      atomic_store_explicit(&e->scope[scope_at++ % GV_SPECTRUM_MAX], m * volume, memory_order_relaxed);
    }
    atomic_store_explicit(&e->scope_at, scope_at, memory_order_release);
#ifdef GV_DENOISE
    /* Muted, nothing is sent, so the denoiser is skipped (about 3.5% of a core). It picks up again on unmute. */
    void *denoiser = e->effects.s.denoiser;
    if (!atomic_load(&e->sending)) e->effects.s.denoiser = NULL;
    /* Denoise mixes stereo to mono, which would halve a one-sided mic, so the silent side takes the live one. */
    if (e->effects.s.denoiser && e->side) memcpy(e->side == 1 ? right : left, e->side == 1 ? left : right, n * sizeof(float));
#endif
    gv_effects_process(&e->effects, left, channels == 2 ? right : NULL, n);
#ifdef GV_DENOISE
    e->effects.s.denoiser = denoiser;
#endif
    atomic_store(&e->gate_level, (float)e->effects.level);
    int on = atomic_load(&e->sending);
    double sum = 0;
    for (size_t i = 0; i < n; i++) {
      float m = e->side == 2 ? right[i] : left[i];
      sum += m * m;
    }
    atomic_store(&e->mic_db, on && sum > 0 ? (float)(10 * log10(sum / (double)n)) : -INFINITY);
    atomic_store(&e->mic_speaking, on && e->effects.gate_open);
    for (size_t i = 0; i < n; i++) {
      float r = channels == 2 ? right[i] : left[i];
      e->stereo_frame[2 * e->filled] = left[i];
      e->stereo_frame[2 * e->filled + 1] = r;
      e->frame[e->filled++] = e->side == 1 ? left[i] : e->side == 2 ? r : (left[i] + r) / 2;
      if (e->filled < GV_FRAME) continue;
      e->filled = 0;
      int stereo = e->stereo_for > 0;
      if (e->stereo_for > 0) e->stereo_for--;
      /* The timestamp moves on while muted, so the far side's clock stays right across a pause. */
      if (atomic_load(&e->sending) && e->send) {
        uint8_t opus[GV_MAX_OPUS_BYTES], packet[GV_HEADER_BYTES + GV_MAX_OPUS_BYTES];
        int len = stereo ? gryt_encode(e->stereo, e->stereo_frame, GV_FRAME, opus, sizeof opus)
                         : gryt_encode(e->mono, e->frame, GV_FRAME, opus, sizeof opus);
        if (len > 0) {
          gv_packet p = {e->effects.gate_open ? GV_FLAG_SPEAKING : 0, e->seq, e->timestamp, opus, (size_t)len};
          size_t n_bytes = gv_write_packet(&p, packet, sizeof packet);
          if (n_bytes) e->send(e->user, packet, n_bytes);
          e->seq++;
        }
      }
      e->timestamp += GV_FRAME;
    }
  }
}

static void receive_at(gv_engine *e, const uint8_t *bytes, size_t len, double at) {
  uint32_t id;
  gv_packet p;
  if (gv_read_forwarded(bytes, len, &id, &p) != 0) return;
  if (p.flags & GV_FLAG_PROBE) {
    heard_probe(e, id, &p, at);
    return;
  }
  gv_sender *s = NULL, *free_slot = NULL;
  for (int i = 0; i < GV_MAX_SENDERS; i++) {
    if (e->senders[i].used && e->senders[i].id == id) s = &e->senders[i];
    else if (!e->senders[i].used && !free_slot) free_slot = &e->senders[i];
  }
  if (!s) {
    /* More talkers than slots: the newest waits until someone goes quiet. */
    if (!free_slot) return;
    s = free_slot;
    s->decoder = gryt_decoder_create(SAMPLE_RATE, 2);
    if (!s->decoder) return;
    s->used = 1;
    s->id = id;
    s->last_speaking_ms = -1e9;
    /* The app sets the top bit on a share's sound, which can wait longer than a voice. */
    int share = id >> 31;
    gv_jitter_init(&s->jitter, FRAME_MS, share ? SHARE_MS : 5, share ? SHARE_MS : VOICE_MAX_MS);
    s->jitter.remember = 1;
  }
  s->last_heard_ms = e->now_ms;
  gv_jitter_push(&s->jitter, &p, e->now_ms);
}

void gv_engine_receive(gv_engine *e, const uint8_t *bytes, size_t len) { receive_at(e, bytes, len, e->clock()); }

static void note_quiet(gv_sender *s, const float *frame) {
  double power = 0;
  for (int i = 0; i < GV_FRAME * 2; i++) power += frame[i] * frame[i] / (GV_FRAME * 2);
  s->loudest = power > s->loudest * LOUDEST_FADES ? power : s->loudest * LOUDEST_FADES;
  s->quiet_for = power < QUIET || power < s->loudest * QUIET_BESIDE ? s->quiet_for + 1 : 0;
  s->jitter.quiet = s->quiet_for >= QUIET_FRAMES;
}

/* One frame from a sender's jitter buffer into its pending stereo samples. */
static void pull_frame(gv_sender *s, double now_ms) {
  gv_packet p;
  float *out = s->pending + s->pending_frames * 2;
  gv_pull_kind k = gv_jitter_pull(&s->jitter, &p);
  int got = 0;
  if (k == GV_PULL_PACKET) {
    got = gryt_decode(s->decoder, p.opus, (int)p.opus_len, out, GV_FRAME);
    if (p.flags & GV_FLAG_SPEAKING) s->last_speaking_ms = now_ms;
    float extra[GV_FRAME * 2];
    if (got == GV_FRAME && s->jitter.shrink && gv_jitter_take_extra(&s->jitter, &p) &&
        gryt_decode(s->decoder, p.opus, (int)p.opus_len, extra, GV_FRAME) == GV_FRAME)
      for (int i = 0; i < GV_FRAME * 2; i++) out[i] += (extra[i] - out[i]) * (float)(i / 2 + 1) / GV_FRAME;
    note_quiet(s, out);
  }
  else if (k == GV_PULL_LOST) got = gryt_decode(s->decoder, NULL, 0, out, GV_FRAME);
  if (got != GV_FRAME) memset(out, 0, GV_FRAME * 2 * sizeof(float));
  s->pending_frames += GV_FRAME;
}

int gv_engine_queue(gv_engine *e, const uint8_t *bytes, size_t len) {
  unsigned head = atomic_load_explicit(&e->queue_head, memory_order_relaxed);
  unsigned tail = atomic_load_explicit(&e->queue_tail, memory_order_acquire);
  if (len > GV_QUEUE_BYTES || head - tail >= GV_QUEUE_SLOTS) return -1;
  memcpy(e->queue[head % GV_QUEUE_SLOTS], bytes, len);
  e->queue_len[head % GV_QUEUE_SLOTS] = (uint16_t)len;
  e->queue_at[head % GV_QUEUE_SLOTS] = e->clock();
  atomic_store_explicit(&e->queue_head, head + 1, memory_order_release);
  return 0;
}

int gv_engine_queue_local(gv_engine *e, const uint8_t *bytes, size_t len) {
  unsigned head = atomic_load_explicit(&e->local_head, memory_order_relaxed);
  unsigned tail = atomic_load_explicit(&e->local_tail, memory_order_acquire);
  if (len > GV_QUEUE_BYTES || head - tail >= GV_LOCAL_SLOTS) return -1;
  memcpy(e->local[head % GV_LOCAL_SLOTS], bytes, len);
  e->local_len[head % GV_LOCAL_SLOTS] = (uint16_t)len;
  e->local_at[head % GV_LOCAL_SLOTS] = e->clock();
  atomic_store_explicit(&e->local_head, head + 1, memory_order_release);
  return 0;
}

int gv_engine_film(gv_engine *e, uint32_t id, const uint8_t *opus, size_t len) {
  unsigned head = atomic_load_explicit(&e->film_head, memory_order_relaxed);
  unsigned tail = atomic_load_explicit(&e->film_tail, memory_order_acquire);
  if (!id || len > GV_FILM_BYTES || head - tail >= GV_FILM_SLOTS) return -1;
  if (len) memcpy(e->film[head % GV_FILM_SLOTS], opus, len);
  e->film_len[head % GV_FILM_SLOTS] = (uint16_t)len;
  e->film_id[head % GV_FILM_SLOTS] = id;
  atomic_store_explicit(&e->film_head, head + 1, memory_order_release);
  return 0;
}

static void film_packet(gv_engine *e, uint32_t id, const uint8_t *opus, size_t len) {
  gv_film *f = NULL;
  for (int i = 0; i < GV_MAX_FILMS && !f; i++) if (e->films[i].id == id) f = &e->films[i];
  if (!len) {
    if (f) drop_film(f);
    return;
  }
  for (int i = 0; i < GV_MAX_FILMS && !f; i++) if (!e->films[i].id) f = &e->films[i];
  if (!f) return;
  if (!f->decoder && !(f->decoder = gryt_decoder_create(SAMPLE_RATE, 2))) return;
  f->id = id;
  f->last_heard_ms = e->now_ms;
  int got = gryt_decode(f->decoder, opus, (int)len, e->film_frame, GV_FILM_PACKET);
  if (got <= 0) return;
  /* This computer's clock runs a little slower than the server's, or something held us up: skip to the newest. */
  size_t room = GV_FILM_FRAMES - (size_t)got;
  if (f->pending_frames > room) {
    size_t gone = f->pending_frames - FILM_READY;
    memmove(f->pending, f->pending + gone * 2, FILM_READY * 2 * sizeof(float));
    f->pending_frames = FILM_READY;
  }
  memcpy(f->pending + f->pending_frames * 2, e->film_frame, (size_t)got * 2 * sizeof(float));
  f->pending_frames += (size_t)got;
}

static void mix_films(gv_engine *e, float *out, size_t frames) {
  unsigned head = atomic_load_explicit(&e->film_head, memory_order_acquire);
  for (unsigned t = atomic_load_explicit(&e->film_tail, memory_order_relaxed); t != head; t++) {
    film_packet(e, e->film_id[t % GV_FILM_SLOTS], e->film[t % GV_FILM_SLOTS], e->film_len[t % GV_FILM_SLOTS]);
    atomic_store_explicit(&e->film_tail, t + 1, memory_order_release);
  }
  for (int i = 0; i < GV_MAX_FILMS; i++) {
    gv_film *f = &e->films[i];
    if (!f->id) continue;
    if (e->now_ms - f->last_heard_ms > SENDER_TIMEOUT_MS) {
      drop_film(f);
      continue;
    }
    if (!f->playing && f->pending_frames < FILM_READY) continue;
    f->playing = 1;
    size_t take = frames < f->pending_frames ? frames : f->pending_frames;
    float gain = gain_for(e, f->id);
    for (size_t k = 0; k < take * 2; k++) out[k] += f->pending[k] * gain;
    f->pending_frames -= take;
    memmove(f->pending, f->pending + take * 2, f->pending_frames * 2 * sizeof(float));
    if (take < frames) f->playing = 0;
  }
}

void gv_engine_render(gv_engine *e, float *out, size_t frames) {
  unsigned head = atomic_load_explicit(&e->queue_head, memory_order_acquire);
  for (unsigned t = atomic_load_explicit(&e->queue_tail, memory_order_relaxed); t != head; t++) {
    receive_at(e, e->queue[t % GV_QUEUE_SLOTS], e->queue_len[t % GV_QUEUE_SLOTS], e->queue_at[t % GV_QUEUE_SLOTS]);
    atomic_store_explicit(&e->queue_tail, t + 1, memory_order_release);
  }
  head = atomic_load_explicit(&e->local_head, memory_order_acquire);
  for (unsigned t = atomic_load_explicit(&e->local_tail, memory_order_relaxed); t != head; t++) {
    receive_at(e, e->local[t % GV_LOCAL_SLOTS], e->local_len[t % GV_LOCAL_SLOTS], e->local_at[t % GV_LOCAL_SLOTS]);
    atomic_store_explicit(&e->local_tail, t + 1, memory_order_release);
  }
  memset(out, 0, frames * 2 * sizeof(float));
  /* shortcut: a change landing mid-copy can mix two lists for one block; volumes move by hand, so that's inaudible. */
  if (atomic_exchange(&e->gains_changed, false)) {
    e->n_gains = e->pending_n_gains;
    memcpy(e->gain_ids, e->pending_gain_ids, sizeof e->gain_ids);
    memcpy(e->gains, e->pending_gains, sizeof e->gains);
  }
  for (int i = 0; i < GV_MAX_SENDERS; i++) {
    gv_sender *s = &e->senders[i];
    if (!s->used || e->now_ms - s->last_heard_ms > SENDER_TIMEOUT_MS) {
      if (s->used) drop_sender(s);
      atomic_store(&e->speaking[i], 0);
      atomic_store(&e->slot_id[i], 0);
      continue;
    }
    gv_jitter *j = &s->jitter;
    uint32_t trouble = j->stats.late + j->stats.lost + j->stats.rebuffered;
    if (!j->playing || trouble != s->spare_trouble || gv_jitter_depth_ms(j) - gv_jitter_target_ms(j) <= SPARE_OVER_MS) {
      s->spare_ms = 0;
      s->spare_trouble = trouble;
    } else {
      s->spare_ms += frames * 1000.0 / SAMPLE_RATE;
    }
    j->spare = s->spare_ms >= SPARE_AFTER_MS;
    double sum = 0;
    float gain = gain_for(e, s->id);
    for (size_t done = 0; done < frames;) {
      if (s->pending_frames == 0) pull_frame(s, e->now_ms);
      size_t take = frames - done < s->pending_frames ? frames - done : s->pending_frames;
      for (size_t k = 0; k < take * 2; k++) {
        out[done * 2 + k] += s->pending[k] * gain;
        sum += s->pending[k] * s->pending[k];
      }
      memmove(s->pending, s->pending + take * 2, (s->pending_frames - take) * 2 * sizeof(float));
      s->pending_frames -= take;
      done += take;
    }
    /* A muted sender stops sending, so the ring goes out this long after its last speaking packet. */
    int talking = e->now_ms - s->last_speaking_ms < SPEAKING_HOLD_MS;
    atomic_store(&e->speaking[i], talking ? s->id : 0);
    /* A closed gate still sends quiet packets, so the level follows the speaking flag too. */
    atomic_store(&e->level_db[i], talking && sum > 0 ? (float)(10 * log10(sum / (double)(frames * 2))) : -INFINITY);
    atomic_store(&e->buffered_ms[i], (float)(gv_jitter_depth_ms(&s->jitter) + s->pending_frames * 1000.0 / SAMPLE_RATE));
    atomic_store(&e->concealed[i], s->jitter.stats.late + s->jitter.stats.lost);
    atomic_store(&e->slot_id[i], s->id);
  }
  mix_films(e, out, frames);
  float gain = atomic_load(&e->output_gain);
  if (gain != 1.0f)
    for (size_t k = 0; k < frames * 2; k++) out[k] *= gain;
  mix_cue(e, out, frames);
  e->now_ms += frames * 1000.0 / SAMPLE_RATE;
}
