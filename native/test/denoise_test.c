/* Noise reduction in the effects chain: white noise in has to come out quieter. Takes the library and
   the model from scripts/check-native-denoise.ts. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "../core/effects.h"

#define SR 48000

int main(int argc, char **argv) {
  assert(argc == 3 && !gv_denoise_load("no such file") && !gv_denoise_load(argv[2]) && gv_denoise_load(argv[1]));
  assert(!gv_denoise_new("no such file"));
  void *dn = gv_denoise_new(argv[2]);
  assert(dn);
  gv_effect_settings s = {100, 0, 200, 0.8, 0, -20, 0, 50, 0, dn};
  gv_effects fx;
  gv_effects_init(&fx, SR, &s);
  srand(7);
  double in = 0, out = 0;
  float block[128];
  for (int at = 0; at < 3 * SR; at += 128) {
    double sum = 0;
    for (int i = 0; i < 128; i++) {
      block[i] = 0.05f * ((float)rand() / (float)RAND_MAX * 2 - 1);
      sum += block[i] * block[i];
    }
    gv_effects_process(&fx, block, NULL, 128);
    if (at < SR) continue;
    in += sum;
    for (int i = 0; i < 128; i++) out += block[i] * block[i];
  }
  double drop = 10 * log10(in / (out > 0 ? out : 1e-30));
  printf("denoise: white noise %.1f dB quieter\n", drop);
  assert(drop > 10);
  return 0;
}
