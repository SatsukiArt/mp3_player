// video_index.h : reads and checks the .idx frame index made by video_tools/make_index.py (no Arduino calls, tested on a PC)
//   16 byte header: "MVI1", frames (u32), fps (u16), 0 (u16), width (u16), height (u16)  -  then frames+1 x u32 offsets (little-endian)
#pragma once
#include <stdint.h>
#include <string.h>
struct VidIndexInfo { uint32_t frames; uint16_t fps, w, h; uint32_t maxFrame; };
static inline bool vidIndexHeader(const uint8_t* h, VidIndexInfo* o) {
  if (memcmp(h, "MVI1", 4)) return false;
  uint32_t n = (uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 24);
  uint16_t fps = (uint16_t)(h[8] | (h[9] << 8)), res = (uint16_t)(h[10] | (h[11] << 8)), w = (uint16_t)(h[12] | (h[13] << 8)), ht = (uint16_t)(h[14] | (h[15] << 8));
  if (n < 1 || n > 4000000u || fps < 1 || fps > 60 || res != 0 || w < 16 || w > 320 || ht < 16 || ht > 240) return false;
  o->frames = n; o->fps = fps; o->w = w; o->h = ht; o->maxFrame = 0; return true;
}
// offs holds frames+1 entries; fileSize is the size of the .mjpg file. Returns the biggest frame so the buffer can be sized exactly.
static inline bool vidIndexCheck(const uint32_t* offs, uint32_t frames, uint32_t fileSize, uint32_t* maxFrame) {
  if (offs[0] != 0 || offs[frames] != fileSize) return false;
  uint32_t mx = 0;
  for (uint32_t i = 0; i < frames; i++) { if (offs[i + 1] <= offs[i]) return false; uint32_t d = offs[i + 1] - offs[i]; if (d > mx) mx = d; }
  if (mx < 4 || mx > 700000u) return false;
  *maxFrame = mx; return true;
}
