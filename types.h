// types.h - shared type definitions.
// They live in a header on purpose: the Arduino IDE generates function prototypes
// near the top of the sketch, and those prototypes need these types to already exist.
#pragma once
#include <Arduino.h>
#include <vector>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

// ============================ TYPES (keep before any function) ============================
struct Entry    { String name; bool dir; bool img; };
struct LyLine   { String s; int32_t t; bool cont; };
struct RawLy    { String s; int32_t t; };
struct MItem    { String label; int id; };
struct Waypoint { float lat, lon; char name[20]; };
struct TrkPt    { float lat, lon; };
struct TileEnt  { int16_t z; int32_t x, y; uint32_t used; LGFX_Sprite* spr; };

struct Enc { uint8_t a, b; volatile int32_t count; volatile uint8_t st; int32_t last; };

struct Btn {
  uint8_t pin; uint16_t longMs;
  bool raw, stable, longDone, used, ev_short, ev_long; uint32_t tEdge, tDown;
  void begin(uint8_t p, uint16_t lm) {
    pin = p; longMs = lm; pinMode(p, INPUT_PULLUP);
    raw = stable = longDone = used = ev_short = ev_long = false; tEdge = tDown = 0;
  }
  void poll() {
    ev_short = ev_long = false;
    bool r = !digitalRead(pin); uint32_t now = millis();
    if (r != raw) { raw = r; tEdge = now; }
    if (now - tEdge > 25 && stable != raw) {
      stable = raw;
      if (stable) { tDown = now; longDone = false; used = false; }
      else if (!longDone && !used) ev_short = true;
    }
    if (stable && !longDone && !used && now - tDown > longMs) { longDone = true; ev_long = true; }
  }
};

struct TouchState {
  bool down, moved, start, end, tap; int miss;
  int x, y, x0, y0, lx, ly, dx, dy; uint32_t t0;
};

struct AudioCmd { uint8_t t; uint8_t f; int32_t v; int32_t v2; char path[300]; };

enum : uint8_t { A_PLAY = 1, A_PAUSE, A_STOP, A_VOL, A_SEEK, A_MONO, A_PAUSESET };   // A_PAUSE toggles; A_PAUSESET sets (1 = pause, 0 = play) and can be repeated safely
enum Screen { S_BROWSER, S_PLAYER, S_VIEWER, S_MAP, S_MENU, S_CONFIRM, S_SETTINGS, S_ABOUT, S_BT, S_VIDEO, S_RECORDER };
enum { MK_ITEM, MK_GOTO };
enum { M_PLAYALL = 1, M_PLAYDIR, M_PLAY, M_OPEN, M_DELETE, M_HIDDEN, M_SETTINGS, M_NOWPLAY, M_CANCEL,
       M_GOFILES, M_GOPLAYER, M_GOMAP, M_WPADD, M_WPDEL, M_REC, M_CLEARTRAIL, M_GOREC };
enum { ST_BRIGHT, ST_ROTATE, ST_LYRICS, ST_HIDDEN, ST_MONO, ST_SLEEP, ST_IDLE_ACTION, ST_TZ, ST_GPSTIME, ST_TIME, ST_DATE, ST_TOUCH, ST_BT, ST_ABOUT, ST_BACK, ST_COUNT };
enum IdleDisplayMode : uint8_t { IDLE_NONE, IDLE_CLOCK, IDLE_REACTION };
enum IdleExpression : uint8_t { IDLE_EXPR_NORMAL, IDLE_EXPR_LOOK, IDLE_EXPR_ZONE, IDLE_EXPR_BOUNCE };
static const int SETTINGS_ROW_H = 14;
enum { EM_NONE, EM_BRIGHT, EM_HOUR, EM_MIN, EM_DAY, EM_MON, EM_YEAR, EM_TZ };

