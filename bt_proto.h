// ============================================================================
//  bt_proto.h : the text protocol between the ESP32-S3 player and the Bluetooth hub.
//  The SAME file is used in both sketches (bt_hub/ and mp3_player/), so they can never disagree.
//  One command or message per line, ASCII, ended by '\n', 115200 baud 8N1.
//
//  S3 -> hub:  PING | SCAN | CONN <n> | DISC | RATE <hz> | VOL <0-127> | AUTO <0|1> | FORGET | STATUS
//              | TIME? (ask the DS3231 clock) | SETTIME <epoch>   (epoch = seconds since 1970, UTC)
//              | MONO <0|1>   mix the Bluetooth sound to mono (follows the player's Mono output option)
//  hub -> S3:  READY | PONG | DEV <n> <mac> <rssi> <name> | SCANEND <count>
//              | STATE <idle|scanning|connecting|connected|failed> [name] | STAT <level> <underruns> <rate> | ERR <text>
//              | KEY <hex> [name]   a button press from the earbuds (AVRCP key code, e.g. KEY 44 PLAY); sent on press only
//              | PAD <hex>          game controller: which buttons are held (BT_PAD_* bits), sent on change and every 250 ms
//              | TIME <epoch> | TIME INVALID (clock lost power, needs setting) | TIME NONE (no DS3231 found)
// ============================================================================
#pragma once
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>

#define BT_MAX_DEV 16

// AVRCP "passthrough" key codes (from the Bluetooth AV/C spec: the same numbers on every earbud brand)
#define BT_KEY_VOLUP 0x41
#define BT_KEY_VOLDN 0x42
#define BT_KEY_MUTE  0x43
#define BT_KEY_PLAY  0x44
#define BT_KEY_STOP  0x45
#define BT_KEY_PAUSE 0x46
#define BT_KEY_REW   0x48
#define BT_KEY_FF    0x49
#define BT_KEY_NEXT  0x4B
#define BT_KEY_PREV  0x4C
static inline const char* btKeyName(int k) {
  switch (k) {
    case BT_KEY_VOLUP: return "VOLUP"; case BT_KEY_VOLDN: return "VOLDN"; case BT_KEY_MUTE: return "MUTE"; case BT_KEY_PLAY: return "PLAY";
    case BT_KEY_STOP: return "STOP"; case BT_KEY_PAUSE: return "PAUSE"; case BT_KEY_REW: return "REW"; case BT_KEY_FF: return "FF";
    case BT_KEY_NEXT: return "NEXT"; case BT_KEY_PREV: return "PREV"; default: return "OTHER";
  }
}

enum BtCmdType : uint8_t { BC_NONE, BC_PING, BC_SCAN, BC_CONN, BC_DISC, BC_RATE, BC_VOL, BC_AUTO, BC_FORGET, BC_STATUS, BC_TIMEQ, BC_SETTIME, BC_MONO, BC_BAD };
struct BtCmd { BtCmdType t; int a; uint32_t epoch; };

enum BtMsgType : uint8_t { BM_NONE, BM_READY, BM_PONG, BM_DEV, BM_SCANEND, BM_STATE, BM_STAT, BM_ERR, BM_KEY, BM_PAD, BM_TIME, BM_BAD };
enum BtHubState : uint8_t { BH_IDLE, BH_SCANNING, BH_CONNECTING, BH_CONNECTED, BH_FAILED };
struct BtMsg { BtMsgType t; int a, b, c; uint32_t epoch; BtHubState st; char mac[18]; char name[33]; };

// Game controller buttons as they travel over the serial link (a 16-bit mask, 1 = held)
#define BT_PAD_UP     0x0001
#define BT_PAD_DOWN   0x0002
#define BT_PAD_LEFT   0x0004
#define BT_PAD_RIGHT  0x0008
#define BT_PAD_A      0x0010
#define BT_PAD_B      0x0020
#define BT_PAD_X      0x0040
#define BT_PAD_Y      0x0080
#define BT_PAD_START  0x0100
#define BT_PAD_SELECT 0x0200
#define BT_PAD_L      0x0400      // shoulder buttons (PS1-style L1 / R1)
#define BT_PAD_R      0x0800
// raw = the 16 bits read from the two 74HC165 chips, first bit read = bit 15, a pressed button reads 0:
//   bits 15..8 = chip 1 inputs D7..D0 = Y, X, B, A, Right, Left, Down, Up      bits 7..0 = chip 2 inputs D7..D0 = (4 unused), R, L, Select, Start
static inline uint16_t btPadFromRaw(uint16_t raw) {
  uint16_t p = (uint16_t)~raw, o = 0;
  if (p & 0x0100) o |= BT_PAD_UP;    if (p & 0x0200) o |= BT_PAD_DOWN;  if (p & 0x0400) o |= BT_PAD_LEFT;  if (p & 0x0800) o |= BT_PAD_RIGHT;
  if (p & 0x1000) o |= BT_PAD_A;     if (p & 0x2000) o |= BT_PAD_B;     if (p & 0x4000) o |= BT_PAD_X;     if (p & 0x8000) o |= BT_PAD_Y;
  if (p & 0x0001) o |= BT_PAD_START; if (p & 0x0002) o |= BT_PAD_SELECT; if (p & 0x0004) o |= BT_PAD_L;      if (p & 0x0008) o |= BT_PAD_R;
  return o;
}
#define BT_EPOCH_MIN 1700000000u
#define BT_EPOCH_MAX 4102444800u
static inline const char* btSkip(const char* s) { while (*s == ' ' || *s == '\t') s++; return s; }
static inline bool btWordEq(const char* w, const char* name) { for (; *name; w++, name++) if (toupper((unsigned char)*w) != *name) return false; return *w == 0; }
static inline int btWord(const char* s, char* w, int cap, const char** end) {       // copies the next word (upper case), returns its length
  int n = 0; while (s[n] && s[n] != ' ' && s[n] != '\t') { if (n < cap - 1) w[n] = (char)toupper((unsigned char)s[n]); n++; }
  w[n < cap - 1 ? n : cap - 1] = 0; *end = s + n; return n;
}
static inline bool btUInt(const char* s, uint32_t* v, const char** end) {                // unsigned 32-bit (epoch seconds)
  if (!isdigit((unsigned char)*s)) return false;
  uint64_t x = 0; while (isdigit((unsigned char)*s)) { x = x * 10 + (uint64_t)(*s - '0'); if (x > 4294967295ULL) return false; s++; }
  *v = (uint32_t)x; *end = s; return true;
}
static inline bool btInt(const char* s, int* v, const char** end) {                  // optional '-', then digits only
  const char* p = s; bool neg = false; if (*p == '-') { neg = true; p++; }
  if (!isdigit((unsigned char)*p)) return false;
  long x = 0; while (isdigit((unsigned char)*p)) { x = x * 10 + (*p - '0'); if (x > 100000000L) return false; p++; }
  *v = (int)(neg ? -x : x); *end = p; return true;
}

// copies printable ASCII only; a UTF-8 character (accents, symbols) becomes one '?'
static inline void btCleanName(const char* in, char* out, int cap) {
  int n = 0;
  for (const unsigned char* p = (const unsigned char*)in; *p && n < cap - 1; p++) {
    if (*p >= 0x20 && *p < 0x7F) out[n++] = (char)*p;
    else if (*p >= 0xC0) { out[n++] = '?'; while ((p[1] & 0xC0) == 0x80) p++; }
  }
  while (n > 0 && out[n - 1] == ' ') n--;
  out[n] = 0;
}

static inline BtCmd btParseCmd(const char* line) {
  BtCmd c = {BC_NONE, 0};
  line = btSkip(line); if (!*line) return c;
  char w[12]; const char* rest; int len = btWord(line, w, sizeof(w), &rest);
  if (len >= (int)sizeof(w)) { c.t = BC_BAD; return c; }
  rest = btSkip(rest);
  if (btWordEq(w, "SETTIME")) {
    uint32_t t; const char* e;
    if (!btUInt(rest, &t, &e) || *btSkip(e) || t < BT_EPOCH_MIN || t > BT_EPOCH_MAX) { c.t = BC_BAD; return c; }
    c.t = BC_SETTIME; c.epoch = t; return c;
  }
  struct Def { const char* name; BtCmdType t; bool arg; int lo, hi; };
  static const Def defs[] = {
    {"PING", BC_PING, false, 0, 0}, {"SCAN", BC_SCAN, false, 0, 0}, {"CONN", BC_CONN, true, 0, BT_MAX_DEV - 1}, {"DISC", BC_DISC, false, 0, 0},
    {"RATE", BC_RATE, true, 8000, 96000}, {"VOL", BC_VOL, true, 0, 127}, {"AUTO", BC_AUTO, true, 0, 1}, {"FORGET", BC_FORGET, false, 0, 0}, {"STATUS", BC_STATUS, false, 0, 0}, {"TIME?", BC_TIMEQ, false, 0, 0}, {"MONO", BC_MONO, true, 0, 1}};
  for (const Def& d : defs) {
    if (!btWordEq(w, d.name)) continue;
    if (!d.arg) { if (*rest) { c.t = BC_BAD; return c; } c.t = d.t; return c; }
    int v; const char* e;
    if (!btInt(rest, &v, &e) || *btSkip(e) || v < d.lo || v > d.hi) { c.t = BC_BAD; return c; }
    c.t = d.t; c.a = v; return c;
  }
  c.t = BC_BAD; return c;
}

static inline const char* btStateName(BtHubState s) {
  switch (s) { case BH_IDLE: return "idle"; case BH_SCANNING: return "scanning"; case BH_CONNECTING: return "connecting"; case BH_CONNECTED: return "connected"; default: return "failed"; }
}
static inline bool btMacOk(const char* m) {                                           // AA:BB:CC:DD:EE:FF
  if (strlen(m) != 17) return false;
  for (int i = 0; i < 17; i++) { if (i % 3 == 2) { if (m[i] != ':') return false; } else if (!isxdigit((unsigned char)m[i])) return false; }
  return true;
}

static inline BtMsg btParseMsg(const char* line) {
  BtMsg m; memset(&m, 0, sizeof(m)); m.t = BM_NONE; m.st = BH_IDLE;
  line = btSkip(line); if (!*line) return m;
  char w[10]; const char* rest; int len = btWord(line, w, sizeof(w), &rest);
  if (len >= (int)sizeof(w)) { m.t = BM_BAD; return m; }
  rest = btSkip(rest);
  if (btWordEq(w, "READY")) { m.t = *rest ? BM_BAD : BM_READY; return m; }
  if (btWordEq(w, "PONG")) { m.t = *rest ? BM_BAD : BM_PONG; return m; }
  if (btWordEq(w, "SCANEND")) { const char* e; m.t = (btInt(rest, &m.a, &e) && !*btSkip(e)) ? BM_SCANEND : BM_BAD; return m; }
  if (btWordEq(w, "STAT")) {
    const char* e; int v[3];
    for (int i = 0; i < 3; i++) { if (!btInt(rest, &v[i], &e)) { m.t = BM_BAD; return m; } rest = btSkip(e); }
    if (*rest) { m.t = BM_BAD; return m; }
    m.t = BM_STAT; m.a = v[0]; m.b = v[1]; m.c = v[2]; return m;
  }
  if (btWordEq(w, "PAD")) {                                     // PAD <1-4 hex digits>
    int n = 0, v = 0; while (n < 4 && isxdigit((unsigned char)rest[n])) { char c = rest[n]; v = v * 16 + (isdigit((unsigned char)c) ? c - '0' : (toupper((unsigned char)c) - 'A' + 10)); n++; }
    if (n == 0 || *btSkip(rest + n)) { m.t = BM_BAD; return m; }
    m.t = BM_PAD; m.a = v; return m;
  }
  if (btWordEq(w, "TIME")) {                                    // TIME <epoch> | TIME INVALID | TIME NONE
    char s[12]; const char* e; int n = btWord(rest, s, sizeof(s), &e);
    if (n == 0 || n >= (int)sizeof(s)) { m.t = BM_BAD; return m; }
    if (btWordEq(s, "INVALID") || btWordEq(s, "NONE")) { if (*btSkip(e)) { m.t = BM_BAD; return m; } m.t = BM_TIME; m.a = btWordEq(s, "NONE") ? -1 : 0; return m; }
    uint32_t t;
    if (!btUInt(rest, &t, &e) || *btSkip(e) || t < BT_EPOCH_MIN || t > BT_EPOCH_MAX) { m.t = BM_BAD; return m; }
    m.t = BM_TIME; m.a = 1; m.epoch = t; return m;
  }
  if (btWordEq(w, "KEY")) {                                     // KEY <1-2 hex digits> [name]
    int n = 0, v = 0; while (n < 2 && isxdigit((unsigned char)rest[n])) { char c = rest[n]; v = v * 16 + (isdigit((unsigned char)c) ? c - '0' : (toupper((unsigned char)c) - 'A' + 10)); n++; }
    if (n == 0 || (rest[n] && rest[n] != ' ')) { m.t = BM_BAD; return m; }
    m.t = BM_KEY; m.a = v; btCleanName(btSkip(rest + n), m.name, sizeof(m.name)); return m;
  }
  if (btWordEq(w, "ERR")) { m.t = BM_ERR; btCleanName(rest, m.name, sizeof(m.name)); return m; }
  if (btWordEq(w, "STATE")) {
    char s[12]; const char* e; int n = btWord(rest, s, sizeof(s), &e);
    static const char* names[] = {"IDLE", "SCANNING", "CONNECTING", "CONNECTED", "FAILED"};
    int k = -1; if (n < (int)sizeof(s)) for (int i = 0; i < 5; i++) if (btWordEq(s, names[i])) k = i;
    if (k < 0) { m.t = BM_BAD; return m; }
    m.t = BM_STATE; m.st = (BtHubState)k; btCleanName(btSkip(e), m.name, sizeof(m.name)); return m;
  }
  if (btWordEq(w, "DEV")) {
    const char* e; int idx, rssi;
    if (!btInt(rest, &idx, &e) || idx < 0 || idx >= BT_MAX_DEV) { m.t = BM_BAD; return m; }
    rest = btSkip(e); char mac[20]; int n = 0; while (rest[n] && rest[n] != ' ' && n < 19) n++;
    memcpy(mac, rest, n); mac[n] = 0; if (!btMacOk(mac)) { m.t = BM_BAD; return m; }
    rest = btSkip(rest + n);
    if (!btInt(rest, &rssi, &e)) { m.t = BM_BAD; return m; }
    m.t = BM_DEV; m.a = idx; m.b = rssi; strcpy(m.mac, mac);
    btCleanName(btSkip(e), m.name, sizeof(m.name)); if (!m.name[0]) strcpy(m.name, "(no name)");
    return m;
  }
  m.t = BM_BAD; return m;
}
