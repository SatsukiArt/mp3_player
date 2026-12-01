// audio_mix.h : stereo -> mono mix used by the Mono output option (no Arduino calls, so it is tested on a PC)
#pragma once
#include <stdint.h>
// buf holds interleaved stereo (L R L R ...). After the call both channels of every frame are (L + R) / 2.
static inline void monoMixInPlace(int16_t* buf, int frames) {
  for (int i = 0; i < frames; i++) { int m = ((int)buf[2 * i] + (int)buf[2 * i + 1]) >> 1; buf[2 * i] = buf[2 * i + 1] = (int16_t)m; }
}
