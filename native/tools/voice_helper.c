/* gryt-voice: the native engine for the desktop app (GRYT-1837), as a process of its own so Chromium's audio
   stack is out of the path. Commands come one per line on stdin; a report line goes to stdout 20 times a second. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "../core/codec.h"
#include "../core/device.h"
#include "../core/engine.h"
#include "../core/voice.h"
#include "share_capture.h"

#define MAX_ADDRS 8
#define MAX_IDS 64

/* Commands and reports run on two threads; the lock keeps a stop from freeing the engine mid-report. */
#ifdef _WIN32
static CRITICAL_SECTION lock;
#define LOCK() EnterCriticalSection(&lock)
#define UNLOCK() LeaveCriticalSection(&lock)
#else
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK() pthread_mutex_lock(&lock)
#define UNLOCK() pthread_mutex_unlock(&lock)
#endif

/* The report and a share's packets are written from two threads; a line must not land inside another. */
#ifdef _WIN32
static CRITICAL_SECTION out;
#define OUT_LOCK() EnterCriticalSection(&out)
#define OUT_UNLOCK() LeaveCriticalSection(&out)
#else
static pthread_mutex_t out = PTHREAD_MUTEX_INITIALIZER;
#define OUT_LOCK() pthread_mutex_lock(&out)
#define OUT_UNLOCK() pthread_mutex_unlock(&out)
#endif

static gv_voice *voice;
/* The mic for the Audio page. A call takes over from it, unless it is a test you hear. */
static gv_voice *monitor;
static int hearing;

/* The call, or the monitor when there's no call. */
static gv_voice *active(void) { return voice ? voice : monitor; }
static gv_effect_settings effects = {100, 0, 200, 0.8, 0, -20, 0, 50, 0};
static int bitrate;
/* spectrum <fft size> <smoothing>, 0 for none: what the report's f= carries. */
static int spectrum_size;
static double spectrum_smoothing;
/* The chosen devices, empty for the default. Kept across calls, so the next start uses them too. */
static char mic[256], speaker[256];
static volatile int quit;

static int b64(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+' || c == '-') return 62;
  if (c == '/' || c == '_') return 63;
  return -1;
}

/* Standard or URL-safe base64, padding optional. Returns the bytes written, or -1. */
static int unbase64(const char *in, uint8_t *out, int max) {
  int n = 0, bits = 0;
  unsigned acc = 0;
  for (; *in && *in != '='; in++) {
    int v = b64(*in);
    if (v < 0) return -1;
    acc = (acc << 6) | (unsigned)v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (n == max) return -1;
      out[n++] = (uint8_t)(acc >> bits);
    }
  }
  return n;
}

#define MAX_SHARES 8
static struct {
  gv_share *capture;
  OpusEncoder *encoder;
  unsigned long pid;
  int include;
  uint16_t seq;
} shares[MAX_SHARES];
/* Music and film rather than a voice, so the top of what the stereo path sends. */
#define SHARE_BITRATE 256000

static const char b64chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void base64(const uint8_t *in, int n, char *out) {
  for (int i = 0; i < n; i += 3) {
    unsigned v = (unsigned)in[i] << 16 | (i + 1 < n ? (unsigned)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
    *out++ = b64chars[v >> 18 & 63];
    *out++ = b64chars[v >> 12 & 63];
    *out++ = i + 1 < n ? b64chars[v >> 6 & 63] : '=';
    *out++ = i + 2 < n ? b64chars[v & 63] : '=';
  }
  *out = 0;
}

/* sp <seq> <opus> [pid]: one 2.5 ms frame of a capture's sound, tagged with the pid an include capture is of. */
static void share_frame(void *user, const float *stereo, int frames) {
  int n = (int)(intptr_t)user;
  uint8_t opus[GV_MAX_OPUS_BYTES];
  char text[GV_MAX_OPUS_BYTES * 4 / 3 + 8];
  int len = gryt_encode(shares[n].encoder, stereo, frames, opus, sizeof opus);
  if (len <= 0) return;
  base64(opus, len, text);
  OUT_LOCK();
  if (shares[n].include) printf("sp %u %s %lu\n", shares[n].seq++, text, shares[n].pid);
  else printf("sp %u %s\n", shares[n].seq++, text);
  fflush(stdout);
  OUT_UNLOCK();
}

static void share_stop(int n) {
  gv_share_stop(shares[n].capture);
  shares[n].capture = NULL;
  if (shares[n].encoder) gryt_encoder_destroy(shares[n].encoder), shares[n].encoder = NULL;
}

static void share_off(void) {
  for (int n = 0; n < MAX_SHARES; n++) share_stop(n);
}

static int listed(unsigned long pid, const unsigned long *pids, int count) {
  for (int i = 0; i < count; i++)
    if (pids[i] == pid) return 1;
  return 0;
}

/* share include <pid>..., share exclude <pid>, or share off. Only what changed is stopped or started, so the captures
   that stay don't gap; the reply counts those running. */
static void sharing(char *rest) {
  char *mode = strtok(rest, " ");
  int include = mode && !strcmp(mode, "include"), count = 0, running = 0;
  unsigned long pids[MAX_SHARES];
  for (char *pid; mode && strcmp(mode, "off") && count < (include ? MAX_SHARES : 1) && (pid = strtok(NULL, " "));)
    pids[count++] = strtoul(pid, NULL, 10);
  for (int n = 0; n < MAX_SHARES; n++)
    if (shares[n].capture && (shares[n].include != include || !listed(shares[n].pid, pids, count))) share_stop(n);
  for (int i = 0; i < count; i++) {
    int n = 0, slot = -1;
    for (; n < MAX_SHARES && !(shares[n].capture && shares[n].pid == pids[i]); n++)
      if (!shares[n].capture && slot < 0) slot = n;
    if (n < MAX_SHARES || slot < 0) continue;
    shares[slot].pid = pids[i];
    shares[slot].include = include;
    shares[slot].encoder = gryt_encoder_create(48000, 2, GV_OPUS_RESTRICTED_LOWDELAY, SHARE_BITRATE, 5);
    if (shares[slot].encoder) shares[slot].capture = gv_share_start(pids[i], include, GV_FRAME, share_frame, (void *)(intptr_t)slot);
    if (!shares[slot].capture) share_stop(slot);
  }
  for (int n = 0; n < MAX_SHARES; n++) running += shares[n].capture != NULL;
  OUT_LOCK();
  printf("share %d\n", running);
  fflush(stdout);
  OUT_UNLOCK();
}

/* play <forwarded packet>: one that came another way, such as a share's sound alongside its video. */
static void play(const char *rest) {
  uint8_t packet[GV_QUEUE_BYTES];
  int n = unbase64(rest, packet, sizeof packet);
  if (active() && n > GV_SENDER_BYTES + GV_HEADER_BYTES) gv_voice_queue(active(), packet, (size_t)n);
}

/* film <id> <packet>: a film's own sound, or none to drop what waits. */
static void film(const char *rest) {
  uint8_t packet[GV_FILM_BYTES];
  char *end;
  uint32_t id = (uint32_t)strtoul(rest, &end, 10);
  int n = *end == ' ' ? unbase64(end + 1, packet, sizeof packet) : 0;
  if (active() && id && n >= 0) gv_voice_film(active(), id, packet, (size_t)n);
}

/* Raw interleaved stereo float at 48 kHz: exclusive mode holds the output, so the app's own sounds come through here. */
static void chime(const char *path) {
  if (!active()) return;
  FILE *f = fopen(path, "rb");
  if (!f) return;
  fseek(f, 0, SEEK_END);
  long bytes = ftell(f);
  rewind(f);
  size_t frames = bytes > 0 ? (size_t)bytes / (2 * sizeof(float)) : 0;
  gv_cue *cue = frames && frames <= 48000 * 10 ? malloc(sizeof *cue + frames * 2 * sizeof(float)) : NULL;
  if (cue && fread(cue->samples, 2 * sizeof(float), frames, f) == frames) {
    cue->frames = frames;
    gv_voice_cue(active(), cue);
  } else {
    free(cue);
  }
  fclose(f);
}

static void parse_effects(char *rest) {
  double v[9];
  for (int i = 0; i < 9; i++) {
    char *tok = strtok(i ? NULL : rest, " ");
    if (!tok) return;
    v[i] = atof(tok);
  }
  gv_effect_settings was = effects;
  effects = (gv_effect_settings){v[0], v[1], v[2], v[3], (int)v[4], v[5], (int)v[6], v[7], (int)v[8]};
  effects.denoiser = was.denoiser;
  if (voice) gv_voice_set_effects(voice, &effects);
  if (monitor) gv_voice_set_effects(monitor, &effects);
}

static void *denoiser;
/* What the last denoise command asked for. The library can come after it. */
static int denoise;
static char model[4096];

/* Frees the model once it's off and no engine can be mid-block with it: now, or when the call or monitor stops. */
static void drop_denoiser(void) {
  if (denoiser && !effects.denoiser && !voice && !monitor) gv_denoise_free(denoiser), denoiser = NULL;
}

static void apply_denoise(void) {
  if (denoise && !denoiser && *model && gv_denoise_new) denoiser = gv_denoise_new(model);
  effects.denoiser = denoise ? denoiser : NULL;
  if (voice) gv_voice_set_effects(voice, &effects);
  if (monitor) gv_voice_set_effects(monitor, &effects);
  drop_denoiser();
}

/* denoise 0|1 <model file>: noise reduction on the mic. There's none without the file or before denoiser. */
static void denoising(const char *rest) {
  const char *file = strchr(rest, ' ');
  denoise = atoi(rest);
  if (denoise) snprintf(model, sizeof model, "%s", file ? file + 1 : "");
  apply_denoise();
}

/* denoiser <library file>: the code behind denoise, which the app checks before it sends this. */
static void denoiser_library(const char *rest) {
  int loaded = gv_denoise_load(rest);
  OUT_LOCK();
  printf("denoiser %d\n", loaded);
  fflush(stdout);
  OUT_UNLOCK();
  if (loaded) apply_denoise();
}

/* start <session> <key> <period> <addr>... [ws://.../audio-ws?ticket=...]: the room_joined offer's udp part, and
   the fallback for when UDP is blocked. An older helper takes the URL for an address that doesn't resolve. */
static void start(char *rest) {
  char *session = strtok(rest, " "), *key = strtok(NULL, " "), *period = strtok(NULL, " "), *ws = NULL;
  const char *addrs[MAX_ADDRS];
  int n = 0;
  for (char *a; n < MAX_ADDRS && (a = strtok(NULL, " "));)
    if (!strncmp(a, "ws://", 5) || !strncmp(a, "wss://", 6)) ws = a;
    else addrs[n++] = a;
  uint8_t k[32];
  if (voice) gv_voice_stop(voice), voice = NULL;
  if (monitor && !hearing) gv_voice_stop(monitor), monitor = NULL;
  drop_denoiser();
  if (session && key && period && n > 0 && unbase64(key, k, 32) == 32)
    voice = gv_voice_start(addrs, n, (uint32_t)strtoul(session, NULL, 10), k, &effects, (unsigned)atoi(period), ws);
  if (voice && bitrate > 0) gv_voice_set_bitrate(voice, bitrate);
  if (voice && (*mic || *speaker)) gv_voice_use_devices(voice, *mic ? mic : NULL, *speaker ? speaker : NULL);
  printf("started %d\n", voice != NULL);
#ifdef _WIN32
  printf("exclusive %d\n", voice && gv_device_exclusive_in_use());
#endif
  fflush(stdout);
}

/* gains <id>=<gain> ...: everyone named plays at that, anyone else at 1. */
static void gains(char *rest) {
  uint32_t ids[MAX_IDS];
  float g[MAX_IDS];
  int n = 0;
  for (char *tok = strtok(rest, " "); tok && n < MAX_IDS; tok = strtok(NULL, " ")) {
    char *eq = strchr(tok, '=');
    if (!eq) continue;
    ids[n] = (uint32_t)strtoul(tok, NULL, 10);
    g[n++] = (float)atof(eq + 1);
  }
  if (voice) gv_voice_set_gains(voice, ids, g, n);
}

static void each_device(void *user, int capture, const char *name) {
  (void)user;
  printf("device %s %s\n", capture ? "capture" : "playback", name);
}

/* devices: one "device capture|playback <name>" line each, then "devices <count>". */
static void devices(void) {
  int n = gv_device_list(each_device, NULL);
  printf("devices %d\n", n);
  fflush(stdout);
}

/* mic <name> and speaker <name>, a blank name meaning the default. Applied now when a call is running. */
static void choose(char *into, const char *rest) {
  snprintf(into, 256, "%s", rest);
  if (voice) gv_voice_use_devices(voice, *mic ? mic : NULL, *speaker ? speaker : NULL);
  if (monitor) gv_voice_use_devices(monitor, *mic ? mic : NULL, *speaker ? speaker : NULL);
}

/* monitor 0|1|2: off, the mic's levels, or the levels and your voice back. During a call only 2 runs, and it
   outlives a start; the client stops sending while it's on, so the call doesn't hear the test. */
static void monitoring(const char *rest) {
  int mode = atoi(rest);
  if (monitor) gv_voice_stop(monitor), monitor = NULL;
  hearing = 0;
  drop_denoiser();
  if (mode <= 0 || (voice && mode != 2)) return;
  monitor = gv_voice_monitor(&effects, 120, mode == 2);
  hearing = monitor && mode == 2;
  if (monitor && (*mic || *speaker)) gv_voice_use_devices(monitor, *mic ? mic : NULL, *speaker ? speaker : NULL);
}

static void command(char *line) {
  line[strcspn(line, "\r\n")] = 0;
  char *rest = strchr(line, ' ');
  if (rest) *rest++ = 0;
  else rest = line + strlen(line);
  if (!strcmp(line, "start")) start(rest);
  else if (!strcmp(line, "stop")) {
    if (voice) gv_voice_stop(voice), voice = NULL;
    drop_denoiser();
  } else if (!strcmp(line, "sending") && voice) gv_voice_set_sending(voice, atoi(rest));
  else if (!strcmp(line, "output") && active()) gv_voice_set_output_gain(active(), (float)atof(rest));
  else if (!strcmp(line, "effects")) parse_effects(rest);
  else if (!strcmp(line, "denoise")) denoising(rest);
  else if (!strcmp(line, "denoiser")) denoiser_library(rest);
  else if (!strcmp(line, "monitor")) monitoring(rest);
  else if (!strcmp(line, "bitrate")) {
    bitrate = atoi(rest);
    if (voice && bitrate > 0) gv_voice_set_bitrate(voice, bitrate);
  }
  else if (!strcmp(line, "gains")) gains(rest);
  else if (!strcmp(line, "spectrum")) {
    spectrum_size = atoi(rest);
    const char *smoothing = strchr(rest, ' ');
    spectrum_smoothing = smoothing ? atof(smoothing) : 0.8;
  }
  else if (!strcmp(line, "devices")) devices();
  else if (!strcmp(line, "mic")) choose(mic, rest);
  else if (!strcmp(line, "speaker")) choose(speaker, rest);
  else if (!strcmp(line, "share")) sharing(rest);
#ifdef _WIN32
  else if (!strcmp(line, "exclusive")) {
    gv_device_set_exclusive(atoi(rest));
    if (active()) gv_voice_use_devices(active(), *mic ? mic : NULL, *speaker ? speaker : NULL);
    printf("exclusive %d\n", active() && gv_device_exclusive_in_use());
  }
#endif
  else if (!strcmp(line, "play")) play(rest);
  else if (!strcmp(line, "film")) film(rest);
  else if (!strcmp(line, "chime")) chime(rest);
  else if (!strcmp(line, "quit")) quit = 1;
}

static double finite_db(float db) { return isfinite(db) ? db : -120; }


/* r <route> <mic_db> <mic_speaking> l=<id>:<db>,... b=<id>:<ms>,... s=<id>,... t=<id>:<rtt ms>,... w=<raw mic dB>
   g=<gate level> c=<id>:<frames made up>,... d=<mic ms>:<speaker ms> and f=<hex bins> after a spectrum command. The
   monitor's route is -1. */
static void report(void) {
  gv_voice *voice = active();
  if (!voice) return;
  uint32_t ids[MAX_IDS], speaking[MAX_IDS];
  float db[MAX_IDS], ms[MAX_IDS], mic;
  int mic_speaking;
  int nl = gv_voice_levels(voice, ids, db, MAX_IDS, &mic, &mic_speaking);
  OUT_LOCK();
  printf("r %d %.1f %d l=", gv_voice_route(voice), finite_db(mic), mic_speaking);
  for (int i = 0; i < nl; i++) printf("%s%u:%.1f", i ? "," : "", ids[i], finite_db(db[i]));
  int nb = gv_voice_buffered(voice, ids, ms, MAX_IDS);
  printf(" b=");
  for (int i = 0; i < nb; i++) printf("%s%u:%.1f", i ? "," : "", ids[i], ms[i]);
  int ns = gv_voice_speaking(voice, speaking, MAX_IDS);
  printf(" s=");
  for (int i = 0; i < ns; i++) printf("%s%u", i ? "," : "", speaking[i]);
  int nt = gv_voice_rtt(voice, ids, ms, MAX_IDS);
  printf(" t=");
  for (int i = 0; i < nt; i++) printf("%s%u:%.1f", i ? "," : "", ids[i], ms[i]);
  float raw_db, gate_level;
  gv_voice_mic_input(voice, &raw_db, &gate_level);
  printf(" w=%.1f g=%.1f", finite_db(raw_db), gate_level);
  uint32_t frames[MAX_IDS];
  int nc = gv_voice_concealed(voice, ids, frames, MAX_IDS);
  printf(" c=");
  for (int i = 0; i < nc; i++) printf("%s%u:%u", i ? "," : "", ids[i], frames[i]);
  float capture_ms, playback_ms;
  gv_voice_device_delay(voice, &capture_ms, &playback_ms);
  if (capture_ms >= 0 && playback_ms >= 0) printf(" d=%.1f:%.1f", capture_ms, playback_ms);
  uint8_t bins[GV_SPECTRUM_MAX / 2];
  int nf = spectrum_size ? gv_voice_mic_spectrum(voice, spectrum_size, spectrum_smoothing, bins) : 0;
  if (nf) printf(" f=");
  for (int i = 0; i < nf; i++) printf("%02x", bins[i]);
  printf("\n");
  fflush(stdout);
  OUT_UNLOCK();
}

#ifdef _WIN32
static DWORD WINAPI reader(LPVOID arg) {
#else
static void *reader(void *arg) {
#endif
  (void)arg;
  char line[4096];
  while (!quit && fgets(line, sizeof line, stdin)) {
    LOCK();
    command(line);
    UNLOCK();
  }
  /* The app went away: stdin closed. */
  quit = 1;
  return 0;
}

int main(void) {
  /* Unbuffered rather than line buffered. Every write here is a whole line
     followed by fflush, so there is nothing to gain from a buffer, and the
     MSVC runtime rejects a NULL buffer with size 0 for _IOLBF where glibc
     takes it as "pick a size". */
  setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
  InitializeCriticalSection(&lock);
  InitializeCriticalSection(&out);
  CreateThread(NULL, 0, reader, NULL, 0, NULL);
#else
  pthread_t t;
  pthread_create(&t, NULL, reader, NULL);
#endif
  while (!quit) {
    LOCK();
    report();
    UNLOCK();
#ifdef _WIN32
    Sleep(50);
#else
    nanosleep(&(struct timespec){0, 50000000}, NULL);
#endif
  }
  LOCK();
  share_off();
  if (voice) gv_voice_stop(voice);
  UNLOCK();
  return 0;
}
