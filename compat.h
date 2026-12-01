// compat.h - small helpers that make the sketch work with different versions of the audio library.
#pragma once
#include <stdint.h>

// Returns the level meter value of the audio library (high byte = left, low byte = right) if this
// version of the library has audio.getVUlevel(); returns 0 when it does not. Works without errors either way.
template <typename T> auto vuLevelImpl(T& a, int) -> decltype((uint16_t)a.getVUlevel()) { return (uint16_t)a.getVUlevel(); }
template <typename T> uint16_t vuLevelImpl(T&, long) { return 0; }
template <typename T> uint16_t vuLevel(T& a) { return vuLevelImpl(a, 0); }
