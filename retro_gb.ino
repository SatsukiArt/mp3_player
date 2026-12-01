// ============================================================================
//  retro_gb : my own Game Boy / Game Boy Color emulator
//     CPU (SM83), timers, video (DMG green + CGB colour), 4-channel sound,
//     cartridges MBC1 / MBC3 (with the real-time clock) / MBC5,
//     battery saves on the SD card (/saves/<game>.sav) and the "game mode" that runs it.
//  Plays Pokemon Red / Blue / Yellow (Game Boy) and Gold / Silver / Crystal (Game Boy Color).
//  Controls and pause menu: same as the NES core (see nes_core.ino).
// ============================================================================
#define GB_CPS 190.2f                         // CPU cycles per audio sample at 22050 Hz (4194304 / 22050)

// ---------------- cartridge and memory ----------------
static uint8_t *gbRom = nullptr, *gbRam = nullptr, *gbMem = nullptr;
static uint32_t gbRomSize = 0, gbRamSize = 0;
static int gbMbc = 0, gbRomBanks = 2;
static bool gbCgb = false, gbBattery = false;
static String gbErr, gbSavePath;
static uint8_t *gbVram[2], *gbWramB[8];
static uint8_t gbOam[160], gbHram[128], gbIo[128], gbIE = 0;
static uint8_t gbBgPalMem[64], gbObjPalMem[64];
static uint16_t gbBgRgb[8][4], gbObjRgb[8][4];
static uint32_t gbRomBank = 1, gbRamBank = 0;
static bool gbRamEn = false, gbRamDirty = false;
static int gbMbcMode = 0;
static uint8_t gbM1lo = 1, gbM1hi = 0, gbVbk = 0, gbSvbk = 1;
static const uint8_t *gbRom0 = nullptr, *gbRomN = nullptr;
static uint32_t gbRamDirtyMs = 0;
// real-time clock (MBC3)
static uint8_t gbRtc[5], gbRtcLat[5], gbRtcSel = 0, gbRtcLatPrev = 0xFF;
static uint32_t gbRtcMs = 0;

static void gbRtcUpdate() {
  uint32_t now = millis();
  if (gbRtc[4] & 0x40) { gbRtcMs = now; return; }                    // clock halted
  uint32_t secs = (now - gbRtcMs) / 1000;
  if (!secs) return;
  gbRtcMs += secs * 1000;
  uint32_t t = gbRtc[0] + secs; gbRtc[0] = t % 60;
  uint32_t m = gbRtc[1] + t / 60; gbRtc[1] = m % 60;
  uint32_t h = gbRtc[2] + m / 60; gbRtc[2] = h % 24;
  uint32_t days = (((gbRtc[4] & 1) << 8) | gbRtc[3]) + h / 24;
  if (days > 511) { gbRtc[4] |= 0x80; days &= 511; }
  gbRtc[3] = days & 0xFF; gbRtc[4] = (gbRtc[4] & 0xC0) | (days >> 8);
}
static void gbMapRom() {
  uint32_t b0 = 0, bn = gbRomBank;
  if (gbMbc == 1) { b0 = gbMbcMode ? ((uint32_t)gbM1hi << 5) : 0; bn = ((uint32_t)gbM1hi << 5) | (gbM1lo ? gbM1lo : 1); }
  gbRom0 = gbRom + (b0 % gbRomBanks) * 16384UL; gbRomN = gbRom + (bn % gbRomBanks) * 16384UL;
}
static uint8_t gbExtRd(uint16_t a) {
  if (!gbRamEn) return 0xFF;
  if (gbMbc == 3 && gbRtcSel >= 8) return gbRtcLat[gbRtcSel - 8];
  if (!gbRam || !gbRamSize) return 0xFF;
  uint32_t bank = (gbMbc == 1) ? (gbMbcMode ? gbM1hi : 0) : gbRamBank;
  return gbRam[((bank * 8192UL) + (a - 0xA000)) % gbRamSize];
}
static void gbExtWr(uint16_t a, uint8_t v) {
  if (!gbRamEn) return;
  if (gbMbc == 3 && gbRtcSel >= 8) { gbRtcUpdate(); gbRtc[gbRtcSel - 8] = v; gbRamDirty = true; gbRamDirtyMs = millis(); return; }
  if (!gbRam || !gbRamSize) return;
  uint32_t bank = (gbMbc == 1) ? (gbMbcMode ? gbM1hi : 0) : gbRamBank;
  gbRam[((bank * 8192UL) + (a - 0xA000)) % gbRamSize] = v; gbRamDirty = true; gbRamDirtyMs = millis();
}
static void gbMbcWr(uint16_t a, uint8_t v) {
  switch (gbMbc) {
    case 1:
      if (a < 0x2000) gbRamEn = (v & 0x0F) == 0x0A;
      else if (a < 0x4000) gbM1lo = v & 0x1F;
      else if (a < 0x6000) gbM1hi = v & 3;
      else gbMbcMode = v & 1;
      gbMapRom(); break;
    case 3:
      if (a < 0x2000) gbRamEn = (v & 0x0F) == 0x0A;
      else if (a < 0x4000) { gbRomBank = v & 0x7F; if (!gbRomBank) gbRomBank = 1; gbMapRom(); }
      else if (a < 0x6000) { if (v <= 3) { gbRamBank = v; gbRtcSel = 0; } else if (v >= 8 && v <= 0x0C) gbRtcSel = v; }
      else { if (gbRtcLatPrev == 0 && v == 1) { gbRtcUpdate(); memcpy(gbRtcLat, gbRtc, 5); } gbRtcLatPrev = v; }
      break;
    case 5:
      if (a < 0x2000) gbRamEn = (v & 0x0F) == 0x0A;
      else if (a < 0x3000) { gbRomBank = (gbRomBank & 0x100) | v; gbMapRom(); }
      else if (a < 0x4000) { gbRomBank = (gbRomBank & 0xFF) | ((uint32_t)(v & 1) << 8); gbMapRom(); }
      else if (a < 0x6000) gbRamBank = v & 0x0F;
      break;
    default: break;
  }
}

// ---------------- CPU registers ----------------
static uint8_t gA, gB, gC, gD, gE, gH, gL, gfZ, gfN, gfH, gfC;
static uint16_t gSP, gPC;
static bool gIME = false, gHalted = false, gEiPend = false, gbDouble = false;
static uint16_t gbDivCnt = 0; static int gbTimaAcc = 0, gbSerialLeft = 0;
// video state
static int gbDot = 0, gbLy = 0, gbMode = 2, gbWinLine = 0;
static bool gbStatLine = false, gbFrameDone = false, gbRender = true;
static uint32_t gbLcdOffCyc = 0;
// HDMA (Game Boy Color)
static uint16_t gbHdmaSrc = 0, gbHdmaDst = 0; static int gbHdmaBlocks = 0; static bool gbHdmaOn = false;

static inline uint16_t gBC() { return (gB << 8) | gC; }
static inline uint16_t gDE() { return (gD << 8) | gE; }
static inline uint16_t gHL() { return (gH << 8) | gL; }
static uint8_t gbRd(uint16_t a);
static void gbWr(uint16_t a, uint8_t v);

static uint8_t gbIoRd(uint16_t a);
static void gbIoWr(uint16_t a, uint8_t v);

static uint8_t gbRd(uint16_t a) {
  switch (a >> 12) {
    case 0: case 1: case 2: case 3: return gbRom0[a];
    case 4: case 5: case 6: case 7: return gbRomN[a - 0x4000];
    case 8: case 9: return gbVram[gbVbk][a - 0x8000];
    case 0xA: case 0xB: return gbExtRd(a);
    case 0xC: return gbWramB[0][a - 0xC000];
    case 0xD: return gbWramB[gbSvbk][a - 0xD000];
    case 0xE: return gbWramB[0][a - 0xE000];
    default:
      if (a < 0xFE00) return gbWramB[gbSvbk][a - 0xF000];
      if (a < 0xFEA0) return gbOam[a - 0xFE00];
      if (a < 0xFF00) return 0xFF;
      if (a < 0xFF80) return gbIoRd(a);
      if (a < 0xFFFF) return gbHram[a - 0xFF80];
      return gbIE;
  }
}
static void gbWr(uint16_t a, uint8_t v) {
  switch (a >> 12) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: gbMbcWr(a, v); return;
    case 8: case 9: gbVram[gbVbk][a - 0x8000] = v; return;
    case 0xA: case 0xB: gbExtWr(a, v); return;
    case 0xC: gbWramB[0][a - 0xC000] = v; return;
    case 0xD: gbWramB[gbSvbk][a - 0xD000] = v; return;
    case 0xE: gbWramB[0][a - 0xE000] = v; return;
    default:
      if (a < 0xFE00) { gbWramB[gbSvbk][a - 0xF000] = v; return; }
      if (a < 0xFEA0) { gbOam[a - 0xFE00] = v; return; }
      if (a < 0xFF00) return;
      if (a < 0xFF80) { gbIoWr(a, v); return; }
      if (a < 0xFFFF) { gbHram[a - 0xFF80] = v; return; }
      gbIE = v;
  }
}

// ---------------- CPU ----------------
static uint8_t gFetch() { return gbRd(gPC++); }
static uint16_t gFetch16() { uint8_t l = gFetch(); uint8_t h = gFetch(); return l | (h << 8); }
static void gPush(uint16_t v) { gbWr(--gSP, v >> 8); gbWr(--gSP, v & 0xFF); }
static uint16_t gPop() { uint8_t l = gbRd(gSP++); uint8_t h = gbRd(gSP++); return l | (h << 8); }
static uint8_t gGetR(int z) {
  switch (z) { case 0: return gB; case 1: return gC; case 2: return gD; case 3: return gE; case 4: return gH; case 5: return gL; case 6: return gbRd(gHL()); default: return gA; }
}
static void gSetR(int z, uint8_t v) {
  switch (z) { case 0: gB = v; break; case 1: gC = v; break; case 2: gD = v; break; case 3: gE = v; break; case 4: gH = v; break; case 5: gL = v; break; case 6: gbWr(gHL(), v); break; default: gA = v; }
}
static uint16_t gGetRP(int p) { switch (p) { case 0: return gBC(); case 1: return gDE(); case 2: return gHL(); default: return gSP; } }
static void gSetRP(int p, uint16_t v) {
  switch (p) { case 0: gB = v >> 8; gC = v & 0xFF; break; case 1: gD = v >> 8; gE = v & 0xFF; break; case 2: gH = v >> 8; gL = v & 0xFF; break; default: gSP = v; }
}
static uint16_t gGetAF() { return (gA << 8) | (gfZ << 7) | (gfN << 6) | (gfH << 5) | (gfC << 4); }
static void gSetAF(uint16_t v) { gA = v >> 8; gfZ = (v >> 7) & 1; gfN = (v >> 6) & 1; gfH = (v >> 5) & 1; gfC = (v >> 4) & 1; }
static bool gCond(int c) { switch (c) { case 0: return !gfZ; case 1: return gfZ; case 2: return !gfC; default: return gfC; } }

static void gAlu(int op, uint8_t v) {
  switch (op) {
    case 0: { uint16_t r = gA + v; gfH = ((gA & 15) + (v & 15)) > 15; gfC = r > 0xFF; gA = (uint8_t)r; gfZ = (gA == 0); gfN = 0; } break;
    case 1: { int c = gfC; uint16_t r = gA + v + c; gfH = ((gA & 15) + (v & 15) + c) > 15; gfC = r > 0xFF; gA = (uint8_t)r; gfZ = (gA == 0); gfN = 0; } break;
    case 2: { gfH = (gA & 15) < (v & 15); gfC = gA < v; gA = (uint8_t)(gA - v); gfZ = (gA == 0); gfN = 1; } break;
    case 3: { int c = gfC; int r = gA - v - c; gfH = ((gA & 15) - (v & 15) - c) < 0; gfC = r < 0; gA = (uint8_t)r; gfZ = (gA == 0); gfN = 1; } break;
    case 4: gA &= v; gfZ = (gA == 0); gfN = 0; gfH = 1; gfC = 0; break;
    case 5: gA ^= v; gfZ = (gA == 0); gfN = 0; gfH = 0; gfC = 0; break;
    case 6: gA |= v; gfZ = (gA == 0); gfN = 0; gfH = 0; gfC = 0; break;
    default: gfH = (gA & 15) < (v & 15); gfC = gA < v; gfZ = (gA == v); gfN = 1; break;
  }
}
static uint8_t gCbOp(int y, uint8_t v) {
  uint8_t c;
  switch (y) {
    case 0: c = v >> 7; v = (v << 1) | c; break;                              // RLC
    case 1: c = v & 1; v = (v >> 1) | (c << 7); break;                        // RRC
    case 2: c = v >> 7; v = (v << 1) | gfC; break;                            // RL
    case 3: c = v & 1; v = (v >> 1) | (gfC << 7); break;                      // RR
    case 4: c = v >> 7; v <<= 1; break;                                       // SLA
    case 5: c = v & 1; v = (v >> 1) | (v & 0x80); break;                      // SRA
    case 6: c = 0; v = (v << 4) | (v >> 4); break;                            // SWAP
    default: c = v & 1; v >>= 1; break;                                       // SRL
  }
  gfC = c; gfZ = (v == 0); gfN = 0; gfH = 0; return v;
}
static int gbCb() {
  uint8_t op = gFetch(); int x = op >> 6, y = (op >> 3) & 7, z = op & 7;
  uint8_t v = gGetR(z);
  switch (x) {
    case 0: gSetR(z, gCbOp(y, v)); return z == 6 ? 16 : 8;
    case 1: gfZ = !(v & (1 << y)); gfN = 0; gfH = 1; return z == 6 ? 12 : 8;
    case 2: gSetR(z, v & ~(1 << y)); return z == 6 ? 16 : 8;
    default: gSetR(z, v | (1 << y)); return z == 6 ? 16 : 8;
  }
}
static void gbStop() {
  if (gbCgb && (gbIo[0x4D] & 1)) { gbDouble = !gbDouble; gbIo[0x4D] = (gbIo[0x4D] & 0xFE) | (gbDouble ? 0x80 : 0); }
}

static int gbExec() {
  uint8_t op = gFetch(); int x = op >> 6, y = (op >> 3) & 7, z = op & 7;
  if (x == 1) {
    if (op == 0x76) { gHalted = true; return 4; }
    gSetR(y, gGetR(z)); return (y == 6 || z == 6) ? 8 : 4;
  }
  if (x == 2) { gAlu(y, gGetR(z)); return z == 6 ? 8 : 4; }
  if (x == 0) {
    switch (z) {
      case 0:
        switch (y) {
          case 0: return 4;
          case 1: { uint16_t a = gFetch16(); gbWr(a, gSP & 0xFF); gbWr(a + 1, gSP >> 8); return 20; }
          case 2: gFetch(); gbStop(); return 4;
          case 3: { int8_t e = (int8_t)gFetch(); gPC += e; return 12; }
          default: { int8_t e = (int8_t)gFetch(); if (gCond(y - 4)) { gPC += e; return 12; } return 8; }
        }
      case 1:
        if (!(y & 1)) { gSetRP(y >> 1, gFetch16()); return 12; }
        else {
          uint16_t hl = gHL(), r = gGetRP(y >> 1); uint32_t s = (uint32_t)hl + r;
          gfH = ((hl & 0xFFF) + (r & 0xFFF)) > 0xFFF; gfC = s > 0xFFFF; gfN = 0; gH = (s >> 8) & 0xFF; gL = s & 0xFF; return 8;
        }
      case 2:
        switch (y) {
          case 0: gbWr(gBC(), gA); break;
          case 1: gA = gbRd(gBC()); break;
          case 2: gbWr(gDE(), gA); break;
          case 3: gA = gbRd(gDE()); break;
          case 4: { uint16_t h = gHL(); gbWr(h, gA); gSetRP(2, h + 1); break; }
          case 5: { uint16_t h = gHL(); gA = gbRd(h); gSetRP(2, h + 1); break; }
          case 6: { uint16_t h = gHL(); gbWr(h, gA); gSetRP(2, h - 1); break; }
          default: { uint16_t h = gHL(); gA = gbRd(h); gSetRP(2, h - 1); break; }
        }
        return 8;
      case 3: gSetRP(y >> 1, gGetRP(y >> 1) + ((y & 1) ? -1 : 1)); return 8;
      case 4: { uint8_t v = gGetR(y), r = v + 1; gfZ = (r == 0); gfN = 0; gfH = (v & 15) == 15; gSetR(y, r); return y == 6 ? 12 : 4; }
      case 5: { uint8_t v = gGetR(y), r = v - 1; gfZ = (r == 0); gfN = 1; gfH = (v & 15) == 0; gSetR(y, r); return y == 6 ? 12 : 4; }
      case 6: gSetR(y, gFetch()); return y == 6 ? 12 : 8;
      default:
        switch (y) {
          case 0: { uint8_t c = gA >> 7; gA = (gA << 1) | c; gfC = c; gfZ = 0; gfN = 0; gfH = 0; } break;
          case 1: { uint8_t c = gA & 1; gA = (gA >> 1) | (c << 7); gfC = c; gfZ = 0; gfN = 0; gfH = 0; } break;
          case 2: { uint8_t c = gA >> 7; gA = (gA << 1) | gfC; gfC = c; gfZ = 0; gfN = 0; gfH = 0; } break;
          case 3: { uint8_t c = gA & 1; gA = (gA >> 1) | (gfC << 7); gfC = c; gfZ = 0; gfN = 0; gfH = 0; } break;
          case 4: {                                                                  // DAA
            uint8_t a = gA;
            if (!gfN) { if (gfC || a > 0x99) { a += 0x60; gfC = 1; } if (gfH || (a & 0x0F) > 0x09) a += 6; }
            else { if (gfC) a -= 0x60; if (gfH) a -= 6; }
            gA = a; gfZ = (a == 0); gfH = 0; } break;
          case 5: gA = ~gA; gfN = 1; gfH = 1; break;
          case 6: gfC = 1; gfN = 0; gfH = 0; break;
          default: gfC = !gfC; gfN = 0; gfH = 0; break;
        }
        return 4;
    }
  }
  switch (z) {                                                                      // x == 3
    case 0:
      if (y < 4) { if (gCond(y)) { gPC = gPop(); return 20; } return 8; }
      if (y == 4) { gbWr(0xFF00 + gFetch(), gA); return 12; }
      if (y == 5) { int8_t e = (int8_t)gFetch(); uint16_t sp = gSP; gfH = ((sp & 15) + (e & 15)) > 15; gfC = ((sp & 0xFF) + (e & 0xFF)) > 0xFF; gfZ = 0; gfN = 0; gSP = sp + e; return 16; }
      if (y == 6) { gA = gbRd(0xFF00 + gFetch()); return 12; }
      { int8_t e = (int8_t)gFetch(); uint16_t sp = gSP; gfH = ((sp & 15) + (e & 15)) > 15; gfC = ((sp & 0xFF) + (e & 0xFF)) > 0xFF; gfZ = 0; gfN = 0; gSetRP(2, sp + e); return 12; }
    case 1:
      if (!(y & 1)) {
        uint16_t v = gPop();
        switch (y >> 1) { case 0: gSetRP(0, v); break; case 1: gSetRP(1, v); break; case 2: gSetRP(2, v); break; default: gSetAF(v & 0xFFF0); }
        return 12;
      }
      switch (y >> 1) {
        case 0: gPC = gPop(); return 16;
        case 1: gPC = gPop(); gIME = true; return 16;
        case 2: gPC = gHL(); return 4;
        default: gSP = gHL(); return 8;
      }
    case 2:
      if (y < 4) { uint16_t a = gFetch16(); if (gCond(y)) { gPC = a; return 16; } return 12; }
      if (y == 4) { gbWr(0xFF00 + gC, gA); return 8; }
      if (y == 5) { uint16_t a = gFetch16(); gbWr(a, gA); return 16; }
      if (y == 6) { gA = gbRd(0xFF00 + gC); return 8; }
      { uint16_t a = gFetch16(); gA = gbRd(a); return 16; }
    case 3:
      switch (y) {
        case 0: { uint16_t a = gFetch16(); gPC = a; return 16; }
        case 1: return gbCb();
        case 6: gIME = false; gEiPend = false; return 4;
        case 7: gEiPend = true; return 4;
        default: return 4;
      }
    case 4:
      if (y < 4) { uint16_t a = gFetch16(); if (gCond(y)) { gPush(gPC); gPC = a; return 24; } return 12; }
      return 4;
    case 5:
      if (!(y & 1)) {
        uint16_t v; switch (y >> 1) { case 0: v = gBC(); break; case 1: v = gDE(); break; case 2: v = gHL(); break; default: v = gGetAF(); }
        gPush(v); return 16;
      }
      if (y == 1) { uint16_t a = gFetch16(); gPush(gPC); gPC = a; return 24; }
      return 4;
    case 6: gAlu(y, gFetch()); return 8;
    default: gPush(gPC); gPC = y * 8; return 16;
  }
}
static int gbStep() {
  uint8_t pend = gbIo[0x0F] & gbIE & 0x1F;
  if (gHalted) { if (pend) gHalted = false; else return 4; }
  if (gIME && pend) {
    int b = 0; while (!(pend & (1 << b))) b++;
    gIME = false; gbIo[0x0F] &= ~(1 << b); gPush(gPC); gPC = 0x40 + b * 8; return 20;
  }
  bool enableIme = gEiPend; gEiPend = false;
  int cyc = gbExec();
  if (enableIme) gIME = true;
  return cyc;
}

// ---------------- colour conversion ----------------
static uint16_t gbDmgShade[4];                                               // byte-swapped RGB565
static uint16_t gbSwap565(uint8_t r, uint8_t g, uint8_t b) { uint16_t c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3); return (uint16_t)((c >> 8) | (c << 8)); }
static uint16_t gbCgbColour(uint16_t c) { uint8_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31; return gbSwap565(r << 3 | r >> 2, g << 3 | g >> 2, b << 3 | b >> 2); }
static void gbPalWr(bool obj, uint8_t idx, uint8_t v) {
  uint8_t* mem = obj ? gbObjPalMem : gbBgPalMem; mem[idx & 63] = v;
  int i = (idx & 63) >> 1; uint16_t c = mem[i * 2] | (mem[i * 2 + 1] << 8);
  (obj ? gbObjRgb : gbBgRgb)[i >> 2][i & 3] = gbCgbColour(c);
}

// ---------------- video ----------------
static uint16_t gbLine[160]; static uint8_t gbBgIdx[160];
static uint16_t *gbStrip[2] = {nullptr, nullptr};
static int gbStripIdx = 0, gbStripRow = 0, gbRowsPushed = 0;
static uint8_t gbXmap[240];

static void gbRenderLine(int ly) {
  uint8_t lcdc = gbIo[0x40];
  bool bgOn = gbCgb || (lcdc & 1);
  int scx = gbIo[0x43], scy = gbIo[0x42], wy = gbIo[0x4A], wx = (int)gbIo[0x4B] - 7;
  uint8_t bgp = gbIo[0x47];
  if (!bgOn) { for (int x = 0; x < 160; x++) { gbLine[x] = gbDmgShade[0]; gbBgIdx[x] = 0; } }
  else {
    bool winOn = (lcdc & 0x20) && ly >= wy && wx < 160; bool winUsed = false;
    uint16_t bgMap = (lcdc & 8) ? 0x1C00 : 0x1800, winMap = (lcdc & 0x40) ? 0x1C00 : 0x1800;
    bool unsignedTiles = (lcdc & 0x10) != 0;
    int x = 0;
    while (x < 160) {
      bool inWin = winOn && x >= wx;
      int mapY, mapX; uint16_t map;
      if (inWin) { mapY = gbWinLine; mapX = x - wx; map = winMap; winUsed = true; }
      else { mapY = (ly + scy) & 255; mapX = (x + scx) & 255; map = bgMap; }
      uint16_t mapAddr = map + (mapY >> 3) * 32 + (mapX >> 3);
      uint8_t tile = gbVram[0][mapAddr]; uint8_t attr = gbCgb ? gbVram[1][mapAddr] : 0;
      uint16_t tdata = unsignedTiles ? tile * 16 : (uint16_t)(0x1000 + (int8_t)tile * 16);
      int row = mapY & 7; if (attr & 0x40) row = 7 - row;
      const uint8_t* tv = gbVram[(attr >> 3) & 1 & (gbCgb ? 1 : 0)];
      uint8_t lo = tv[tdata + row * 2], hi = tv[tdata + row * 2 + 1];
      for (int px = mapX & 7; px < 8 && x < 160; px++, x++) {
        if (!inWin && winOn && x == wx) break;                              // the window starts here
        int bit = (attr & 0x20) ? px : 7 - px;
        int idx = (((hi >> bit) & 1) << 1) | ((lo >> bit) & 1);
        gbLine[x] = gbCgb ? gbBgRgb[attr & 7][idx] : gbDmgShade[(bgp >> (idx * 2)) & 3];
        gbBgIdx[x] = idx | ((attr & 0x80) ? 0x80 : 0);
      }
    }
    if (winUsed) gbWinLine++;
  }
  if (lcdc & 2) {                                                            // sprites
    int h = (lcdc & 4) ? 16 : 8, n = 0; uint8_t list[10];
    for (int i = 0; i < 40 && n < 10; i++) { int sy = (int)gbOam[i * 4] - 16; if (ly >= sy && ly < sy + h) list[n++] = i; }
    if (!gbCgb) {                                                           // DMG: smaller X wins, then smaller index
      for (int i = 1; i < n; i++) { uint8_t s = list[i]; int j = i - 1; while (j >= 0 && (gbOam[list[j] * 4 + 1] > gbOam[s * 4 + 1] || (gbOam[list[j] * 4 + 1] == gbOam[s * 4 + 1] && list[j] > s))) { list[j + 1] = list[j]; j--; } list[j + 1] = s; }
    }
    for (int k = n - 1; k >= 0; k--) {
      int s = list[k], sy = (int)gbOam[s * 4] - 16, sx = (int)gbOam[s * 4 + 1] - 8; uint8_t tile = gbOam[s * 4 + 2], at = gbOam[s * 4 + 3];
      int row = ly - sy; if (at & 0x40) row = h - 1 - row; if (h == 16) tile &= 0xFE;
      const uint8_t* tv = gbVram[gbCgb ? ((at >> 3) & 1) : 0];
      uint8_t lo = tv[tile * 16 + row * 2], hi = tv[tile * 16 + row * 2 + 1];
      for (int px = 0; px < 8; px++) {
        int X = sx + px; if (X < 0 || X >= 160) continue;
        int bit = (at & 0x20) ? px : 7 - px;
        int idx = (((hi >> bit) & 1) << 1) | ((lo >> bit) & 1);
        if (!idx) continue;
        bool masterPri = gbCgb ? (lcdc & 1) : bgOn;                            // CGB: LCDC bit 0 = 0 puts every sprite on top
        if (masterPri && (at & 0x80) && (gbBgIdx[X] & 3)) continue;           // behind BG colours 1-3
        if (masterPri && gbCgb && (gbBgIdx[X] & 0x80) && (gbBgIdx[X] & 3)) continue;   // BG tile priority
        gbLine[X] = gbCgb ? gbObjRgb[at & 7][idx] : gbDmgShade[(gbIo[(at & 0x10) ? 0x49 : 0x48] >> (idx * 2)) & 3];
      }
    }
  }
}

// 160x144 -> 240x216 (x1.5): every even source line is shown on two rows, every odd one on one row
static void gbPutRow(const uint16_t* src) {
  if (!gbStrip[0]) return;
  uint16_t* dst = gbStrip[gbStripIdx] + gbStripRow * 240;
  for (int dx = 0; dx < 240; dx++) dst[dx] = src[gbXmap[dx]];
  if (++gbStripRow >= 12) {
    tft.waitDMA();
    tft.pushImageDMA(40, 12 + gbRowsPushed, 240, 12, (const lgfx::swap565_t*)gbStrip[gbStripIdx]);
    gbRowsPushed += 12; gbStripIdx ^= 1; gbStripRow = 0;
  }
}
static void gbEmitLine(int ly) { gbPutRow(gbLine); if (!(ly & 1)) gbPutRow(gbLine); }

static void gbStatUpdate() {
  uint8_t stat = gbIo[0x41];
  bool lyc = (gbLy == gbIo[0x45]);
  bool line = (lyc && (stat & 0x40)) || (gbMode == 0 && (stat & 0x08)) || (gbMode == 1 && (stat & 0x10)) || (gbMode == 2 && (stat & 0x20));
  if (line && !gbStatLine) gbIo[0x0F] |= 2;
  gbStatLine = line;
}
static void gbHdmaBlock() {                                                  // 16 bytes during every HBlank
  for (int i = 0; i < 16; i++) { gbVram[gbVbk][(gbHdmaDst + i) & 0x1FFF] = gbRd(gbHdmaSrc + i); }
  gbHdmaSrc += 16; gbHdmaDst += 16; if (--gbHdmaBlocks <= 0) gbHdmaOn = false;
}
static void gbPollJoy();
static void gbPpuTick(int c) {
  if (!(gbIo[0x40] & 0x80)) return;
  gbDot += c;
  for (;;) {
    if (gbLy < 144) {
      if (gbMode == 2 && gbDot >= 80) { gbMode = 3; }
      if (gbMode == 3 && gbDot >= 252) {
        gbMode = 0;
        if (gbRender) { gbRenderLine(gbLy); gbEmitLine(gbLy); } else if ((gbIo[0x40] & 0x20) && gbLy >= gbIo[0x4A] && (int)gbIo[0x4B] - 7 < 160) gbWinLine++;
        if (gbHdmaOn) gbHdmaBlock();
        gbStatUpdate();
      }
    }
    if (gbDot < 456) break;
    gbDot -= 456; gbLy++;
    if (gbLy == 144) { gbMode = 1; gbIo[0x0F] |= 1; gbFrameDone = true; }
    else if (gbLy > 153) { gbLy = 0; gbWinLine = 0; gbMode = 2; }
    else if (gbLy < 144) gbMode = 2;
    if ((gbLy & 7) == 0) gbPollJoy();
    gbStatUpdate();
  }
}

// ---------------- controls ----------------
static uint8_t gbJoyPrev = 0xFF;
static uint8_t gbJoyBits() {                                                 // 0 = pressed, like the real register
  uint8_t sel = gbIo[0x00] & 0x30, r = 0x0F, pad = padState;
  if (!(sel & 0x10)) { uint8_t d = 0x0F; if (pad & 0x80) d &= ~1; if (pad & 0x40) d &= ~2; if (pad & 0x10) d &= ~4; if (pad & 0x20) d &= ~8; r &= d; }
  if (!(sel & 0x20)) { uint8_t b = 0x0F; if (pad & 0x01) b &= ~1; if (pad & 0x02) b &= ~2; if (pad & 0x04) b &= ~4; if (pad & 0x08) b &= ~8; r &= b; }
  return 0xC0 | sel | r;
}
static void gbPollJoy() {
  nesPollInput(); padState = nesPadBits();
  uint8_t cur = gbJoyBits() & 0x0F;
  if ((gbJoyPrev & ~cur) & 0x0F) gbIo[0x0F] |= 0x10;
  gbJoyPrev = cur;
}

// ---------------- sound ----------------
struct GbCh { bool on, dac, lenEn, envUp; int len, vol, envInit, envPer, envCnt, freq, pos; float acc; uint8_t duty, volCode; };
static GbCh gch[4];
static int gSweepPer = 0, gSweepShift = 0, gSweepCnt = 0, gShadow = 0, gFsStep = 0, gNoiseDiv = 0, gNoiseShift = 0;
static bool gSweepNeg = false, gSweepEn = false, gNoise7 = false;
static uint16_t gLfsr = 0x7FFF;
static float gFsAcc = 0, gSmpAcc = 0, gDc = 0;
static const uint8_t gDuty[4][8] = {{0,0,0,0,0,0,0,1},{1,0,0,0,0,0,0,1},{1,0,0,0,0,1,1,1},{0,1,1,1,1,1,1,0}};

static void gbSweepCalc(bool apply) {
  int d = gShadow >> gSweepShift, nf = gSweepNeg ? gShadow - d : gShadow + d;
  if (nf > 2047) { gch[0].on = false; return; }
  if (apply && gSweepShift) { gShadow = nf; gch[0].freq = nf; }
}
static void gbTrigger(int i) {
  GbCh& c = gch[i];
  c.on = c.dac;
  if (i == 2) { if (c.len == 0) c.len = 256; c.pos = 0; return; }
  if (c.len == 0) c.len = 64;
  c.vol = c.envInit; c.envCnt = c.envPer ? c.envPer : 8; c.acc = 0;
  if (i == 3) gLfsr = 0x7FFF;
  if (i == 0) { gShadow = c.freq; gSweepCnt = gSweepPer ? gSweepPer : 8; gSweepEn = gSweepPer || gSweepShift; if (gSweepShift) gbSweepCalc(false); }
}
static void gbApuWr(uint16_t a, uint8_t v) {
  if (a >= 0xFF30) { gbIo[a - 0xFF00] = v; return; }
  if (a == 0xFF26) {
    gbIo[0x26] = (v & 0x80) | (gbIo[0x26] & 0x7F);
    if (!(v & 0x80)) { for (int i = 0; i < 4; i++) gch[i].on = false; for (int r = 0x10; r < 0x26; r++) gbIo[r] = 0; }
    return;
  }
  if (!(gbIo[0x26] & 0x80)) return;                                          // sound is switched off
  gbIo[a - 0xFF00] = v;
  switch (a) {
    case 0xFF10: gSweepPer = (v >> 4) & 7; gSweepNeg = (v & 8) != 0; gSweepShift = v & 7; break;
    case 0xFF11: gch[0].duty = v >> 6; gch[0].len = 64 - (v & 63); break;
    case 0xFF12: gch[0].envInit = v >> 4; gch[0].envUp = (v & 8) != 0; gch[0].envPer = v & 7; gch[0].dac = (v & 0xF8) != 0; if (!gch[0].dac) gch[0].on = false; break;
    case 0xFF13: gch[0].freq = (gch[0].freq & 0x700) | v; break;
    case 0xFF14: gch[0].freq = (gch[0].freq & 0xFF) | ((v & 7) << 8); gch[0].lenEn = (v & 0x40) != 0; if (v & 0x80) gbTrigger(0); break;
    case 0xFF16: gch[1].duty = v >> 6; gch[1].len = 64 - (v & 63); break;
    case 0xFF17: gch[1].envInit = v >> 4; gch[1].envUp = (v & 8) != 0; gch[1].envPer = v & 7; gch[1].dac = (v & 0xF8) != 0; if (!gch[1].dac) gch[1].on = false; break;
    case 0xFF18: gch[1].freq = (gch[1].freq & 0x700) | v; break;
    case 0xFF19: gch[1].freq = (gch[1].freq & 0xFF) | ((v & 7) << 8); gch[1].lenEn = (v & 0x40) != 0; if (v & 0x80) gbTrigger(1); break;
    case 0xFF1A: gch[2].dac = (v & 0x80) != 0; if (!gch[2].dac) gch[2].on = false; break;
    case 0xFF1B: gch[2].len = 256 - v; break;
    case 0xFF1C: gch[2].volCode = (v >> 5) & 3; break;
    case 0xFF1D: gch[2].freq = (gch[2].freq & 0x700) | v; break;
    case 0xFF1E: gch[2].freq = (gch[2].freq & 0xFF) | ((v & 7) << 8); gch[2].lenEn = (v & 0x40) != 0; if (v & 0x80) gbTrigger(2); break;
    case 0xFF20: gch[3].len = 64 - (v & 63); break;
    case 0xFF21: gch[3].envInit = v >> 4; gch[3].envUp = (v & 8) != 0; gch[3].envPer = v & 7; gch[3].dac = (v & 0xF8) != 0; if (!gch[3].dac) gch[3].on = false; break;
    case 0xFF22: gNoiseShift = v >> 4; gNoise7 = (v & 8) != 0; gNoiseDiv = v & 7; break;
    case 0xFF23: gch[3].lenEn = (v & 0x40) != 0; if (v & 0x80) gbTrigger(3); break;
    default: break;
  }
}
static void gbFsClock() {
  int step = gFsStep++ & 7;
  if (!(step & 1)) for (int i = 0; i < 4; i++) if (gch[i].lenEn && gch[i].len > 0 && --gch[i].len == 0) gch[i].on = false;
  if ((step == 2 || step == 6) && gSweepEn && gch[0].on) {
    if (--gSweepCnt <= 0) { gSweepCnt = gSweepPer ? gSweepPer : 8; if (gSweepPer) { gbSweepCalc(true); gbSweepCalc(false); } }
  }
  if (step == 7) for (int i = 0; i < 4; i++) { if (i == 2) continue; GbCh& c = gch[i];
    if (c.envPer && --c.envCnt <= 0) { c.envCnt = c.envPer; if (c.envUp && c.vol < 15) c.vol++; else if (!c.envUp && c.vol > 0) c.vol--; } }
}
static void gbApuSample() {
  int out[4] = {0, 0, 0, 0};
  for (int i = 0; i < 2; i++) {
    GbCh& c = gch[i]; int per = (2048 - c.freq) * 4; if (per < 4) per = 4;
    c.acc += GB_CPS; if (c.acc >= per) { int st = (int)(c.acc / per); c.acc -= st * per; c.pos = (c.pos + st) & 7; }
    if (c.on && c.dac && gDuty[c.duty][c.pos]) out[i] = c.vol;
  }
  { GbCh& c = gch[2]; int per = (2048 - c.freq) * 2; if (per < 2) per = 2;
    c.acc += GB_CPS; if (c.acc >= per) { int st = (int)(c.acc / per); c.acc -= st * per; c.pos = (c.pos + st) & 31; }
    if (c.on && c.dac && c.volCode) { uint8_t b = gbIo[0x30 + (c.pos >> 1)]; int s = (c.pos & 1) ? (b & 15) : (b >> 4); out[2] = s >> (c.volCode - 1); } }
  { GbCh& c = gch[3]; static const int div[8] = {8, 16, 32, 48, 64, 80, 96, 112}; int per = div[gNoiseDiv] << gNoiseShift; if (per < 8) per = 8;
    c.acc += GB_CPS; int st = (int)(c.acc / per); c.acc -= st * per;
    for (; st > 0; st--) { uint16_t x = (gLfsr ^ (gLfsr >> 1)) & 1; gLfsr = (gLfsr >> 1) | (x << 14); if (gNoise7) gLfsr = (gLfsr & ~0x40) | (x << 6); }
    if (c.on && c.dac && !(gLfsr & 1)) out[3] = c.vol; }
  uint8_t nr51 = gbIo[0x25], nr50 = gbIo[0x24]; int mixL = 0, mixR = 0;
  for (int i = 0; i < 4; i++) { if (nr51 & (1 << i)) mixR += out[i]; if (nr51 & (0x10 << i)) mixL += out[i]; }
  float x = (mixL * (((nr50 >> 4) & 7) + 1) + mixR * ((nr50 & 7) + 1)) * 0.5f;
  if (!(gbIo[0x26] & 0x80)) x = 0;
  float y = x - gDc; gDc += (x - gDc) * 0.002f;
  int s = (int)(y * volGain * 55.0f); if (s > 32767) s = 32767; if (s < -32767) s = -32767;
  if (nSamp < 512) { audioBuf[nSamp * 2] = (int16_t)s; audioBuf[nSamp * 2 + 1] = (int16_t)s; nSamp++; }
}
static void gbApuTick(int c) {
  gFsAcc += c; while (gFsAcc >= 8192) { gFsAcc -= 8192; gbFsClock(); }
  gSmpAcc += c; while (gSmpAcc >= GB_CPS) { gSmpAcc -= GB_CPS; gbApuSample(); }
}

// ---------------- I/O registers ----------------
static uint8_t gbIoRd(uint16_t a) {
  uint8_t r = a & 0xFF;
  switch (r) {
    case 0x00: return gbJoyBits();
    case 0x04: return gbDivCnt >> 8;
    case 0x0F: return gbIo[0x0F] | 0xE0;
    case 0x26: { uint8_t s = gbIo[0x26] & 0x80; for (int i = 0; i < 4; i++) if (gch[i].on) s |= 1 << i; return s | 0x70; }
    case 0x41: return 0x80 | (gbIo[0x41] & 0x78) | ((gbLy == gbIo[0x45]) ? 4 : 0) | ((gbIo[0x40] & 0x80) ? gbMode : 0);
    case 0x44: return gbLy;
    case 0x4D: return gbCgb ? (gbIo[0x4D] | 0x7E) : 0xFF;
    case 0x4F: return gbCgb ? (gbVbk | 0xFE) : 0xFF;
    case 0x55: return gbHdmaOn ? (uint8_t)((gbHdmaBlocks - 1) & 0x7F) : 0xFF;
    case 0x68: case 0x6A: return gbIo[r] | 0x40;
    case 0x69: return gbBgPalMem[gbIo[0x68] & 63];
    case 0x6B: return gbObjPalMem[gbIo[0x6A] & 63];
    case 0x70: return gbCgb ? (gbSvbk | 0xF8) : 0xFF;
    default: return gbIo[r];
  }
}
static void gbIoWr(uint16_t a, uint8_t v) {
  uint8_t r = a & 0xFF;
  if ((r >= 0x10 && r <= 0x26) || (r >= 0x30 && r <= 0x3F)) { gbApuWr(a, v); return; }
  switch (r) {
    case 0x00: gbIo[0] = v & 0x30; break;
    case 0x02: gbIo[2] = v; if ((v & 0x81) == 0x81) gbSerialLeft = 4096; break;
    case 0x04: gbDivCnt = 0; break;
    case 0x0F: gbIo[0x0F] = v & 0x1F; break;
    case 0x40: {
      bool was = gbIo[0x40] & 0x80, now = v & 0x80; gbIo[0x40] = v;
      if (was && !now) { gbLy = 0; gbDot = 0; gbMode = 0; gbStatLine = false; }
      else if (!was && now) { gbLy = 0; gbDot = 0; gbMode = 2; gbWinLine = 0; gbStatLine = false; gbStatUpdate(); }
    } break;
    case 0x41: gbIo[0x41] = v & 0x78; gbStatUpdate(); break;
    case 0x44: break;
    case 0x45: gbIo[0x45] = v; gbStatUpdate(); break;
    case 0x46: gbIo[0x46] = v; for (int i = 0; i < 160; i++) gbOam[i] = gbRd(((uint16_t)v << 8) + i); break;
    case 0x4D: if (gbCgb) gbIo[0x4D] = (gbIo[0x4D] & 0x80) | (v & 1); break;
    case 0x4F: if (gbCgb) gbVbk = v & 1; break;
    case 0x51: gbHdmaSrc = (gbHdmaSrc & 0x00FF) | (v << 8); break;
    case 0x52: gbHdmaSrc = (gbHdmaSrc & 0xFF00) | (v & 0xF0); break;
    case 0x53: gbHdmaDst = (gbHdmaDst & 0x00FF) | ((v & 0x1F) << 8); break;
    case 0x54: gbHdmaDst = (gbHdmaDst & 0xFF00) | (v & 0xF0); break;
    case 0x55:
      if (!gbCgb) break;
      if (gbHdmaOn && !(v & 0x80)) { gbHdmaOn = false; break; }               // cancel
      if (v & 0x80) { gbHdmaOn = true; gbHdmaBlocks = (v & 0x7F) + 1; }
      else { int n = ((v & 0x7F) + 1) * 16; for (int i = 0; i < n; i++) gbVram[gbVbk][(gbHdmaDst + i) & 0x1FFF] = gbRd(gbHdmaSrc + i); gbHdmaSrc += n; gbHdmaDst += n; }
      break;
    case 0x68: gbIo[0x68] = v; break;
    case 0x69: { uint8_t idx = gbIo[0x68] & 63; gbPalWr(false, idx, v); if (gbIo[0x68] & 0x80) gbIo[0x68] = 0x80 | ((idx + 1) & 63); } break;
    case 0x6A: gbIo[0x6A] = v; break;
    case 0x6B: { uint8_t idx = gbIo[0x6A] & 63; gbPalWr(true, idx, v); if (gbIo[0x6A] & 0x80) gbIo[0x6A] = 0x80 | ((idx + 1) & 63); } break;
    case 0x70: if (gbCgb) { gbSvbk = v & 7; if (!gbSvbk) gbSvbk = 1; } break;
    default: gbIo[r] = v; break;
  }
}

static void gbAdvance(int c) {
  gbDivCnt += c;
  uint8_t tac = gbIo[0x07];
  if (tac & 4) {
    gbTimaAcc += c; static const int per[4] = {1024, 16, 64, 256}; int p = per[tac & 3];
    while (gbTimaAcc >= p) { gbTimaAcc -= p; if (++gbIo[0x05] == 0) { gbIo[0x05] = gbIo[0x06]; gbIo[0x0F] |= 4; } }
  }
  if (gbSerialLeft > 0) { gbSerialLeft -= c; if (gbSerialLeft <= 0) { gbSerialLeft = 0; gbIo[0x02] &= 0x7F; gbIo[0x01] = 0xFF; gbIo[0x0F] |= 8; } }
  int pc = gbDouble ? (c >> 1) : c;                                          // video and sound do not speed up
  gbPpuTick(pc); gbApuTick(pc);
}

static void gbRunFrame(bool render) {
  gbRender = render; gbFrameDone = false;
  if (render) { tft.startWrite(); gbRowsPushed = 0; gbStripRow = 0; gbStripIdx = 0; }
  while (!gbFrameDone) {
    int c = gbStep(); gbAdvance(c);
    if (!(gbIo[0x40] & 0x80)) { gbLcdOffCyc += c; if (gbLcdOffCyc >= 70224) { gbLcdOffCyc = 0; gbFrameDone = true; gbPollJoy(); } }
  }
  if (render) { tft.waitDMA(); tft.endWrite(); }
}

// ---------------- load / save / reset ----------------
static void gbSaveRam() {
  if (!gbBattery || !gbRam || !gbRamSize || !gbSavePath.length()) return;
  if (!SD.exists("/saves")) SD.mkdir("/saves");
  String tmp = gbSavePath + ".tmp";
  File f = SD.open(tmp, FILE_WRITE); if (!f) return;
  f.write(gbRam, gbRamSize);
  if (gbMbc == 3) { gbRtcUpdate(); f.write(gbRtc, 5); }
  f.close(); SD.remove(gbSavePath); SD.rename(tmp, gbSavePath); gbRamDirty = false;
}
static void gbLoadRam() {
  if (!gbBattery || !gbRam || !gbRamSize || !SD.exists(gbSavePath)) return;
  File f = SD.open(gbSavePath); if (!f) return;
  size_t n = f.read(gbRam, gbRamSize);
  if (gbMbc == 3 && n == gbRamSize) { uint8_t t[5]; if (f.read(t, 5) == 5) { memcpy(gbRtc, t, 5); memcpy(gbRtcLat, t, 5); } }
  f.close();
}
static bool gbLoad(const String& path) {
  File f = SD.open(path);
  if (!f) { gbErr = "Cannot open the ROM file"; return false; }
  uint32_t n = (uint32_t)f.size();
  if (n < 0x150 || n > 6 * 1024 * 1024) { f.close(); gbErr = "Not a valid Game Boy ROM"; return false; }
  uint8_t hd[0x150]; if (f.read(hd, 0x150) != 0x150) { f.close(); gbErr = "ROM file is too short"; return false; }
  f.seek(0);
  uint8_t type = hd[0x147], rsz = hd[0x148], ramc = hd[0x149];
  gbCgb = (hd[0x143] & 0x80) != 0;
  if (rsz > 8) { f.close(); gbErr = "Unknown ROM size in header"; return false; }
  gbRomBanks = 2 << rsz; gbRomSize = (uint32_t)gbRomBanks * 16384UL;
  if (gbRomSize < n) { gbRomBanks = (n + 16383) / 16384; gbRomSize = (uint32_t)gbRomBanks * 16384UL; }
  switch (type) {
    case 0x00: case 0x08: case 0x09: gbMbc = 0; break;
    case 0x01: case 0x02: case 0x03: gbMbc = 1; break;
    case 0x0F: case 0x10: case 0x11: case 0x12: case 0x13: gbMbc = 3; break;
    case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: gbMbc = 5; break;
    default: f.close(); gbErr = String("Cartridge type ") + (int)type + " is not supported"; return false;
  }
  gbBattery = (type == 0x03 || type == 0x09 || type == 0x0F || type == 0x10 || type == 0x13 || type == 0x1B || type == 0x1E);
  static const uint32_t ramBytes[6] = {0, 2048, 8192, 32768, 131072, 65536};
  gbRamSize = ramc < 6 ? ramBytes[ramc] : 0;
  gbRom = romAlloc(gbRomSize);
  if (!gbRom) { f.close(); gbErr = "Out of memory"; return false; }
  memset(gbRom, 0xFF, gbRomSize);
  size_t got = 0; while (got < n) { size_t k = f.read(gbRom + got, std::min<size_t>(n - got, 4096)); if (!k) break; got += k; }
  f.close();
  if (gbRamSize) { gbRam = (uint8_t*)malloc(gbRamSize); if (!gbRam) { gbErr = "Out of memory"; return false; } memset(gbRam, 0, gbRamSize); }
  gbMem = (uint8_t*)heap_caps_malloc(16384 + 32768, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);   // VRAM (2 banks) + WRAM (8 banks): touched on almost every cycle, so fast internal RAM
  if (!gbMem) gbMem = (uint8_t*)malloc(16384 + 32768);                       // (falls back to PSRAM if internal RAM is short)
  if (!gbMem) { gbErr = "Out of memory"; return false; }
  memset(gbMem, 0, 16384 + 32768);
  gbVram[0] = gbMem; gbVram[1] = gbMem + 8192; for (int i = 0; i < 8; i++) gbWramB[i] = gbMem + 16384 + i * 4096;
  String base = path; int sl = base.lastIndexOf('/'); if (sl >= 0) base = base.substring(sl + 1); int dot = base.lastIndexOf('.'); if (dot > 0) base = base.substring(0, dot);
  gbSavePath = String("/saves/") + base + ".sav";
  gbLoadRam();
  return true;
}
static void gbReset() {
  memset(gbIo, 0, sizeof(gbIo)); memset(gbHram, 0, sizeof(gbHram)); memset(gbOam, 0, sizeof(gbOam));
  memset(gbBgPalMem, 0xFF, sizeof(gbBgPalMem)); memset(gbObjPalMem, 0xFF, sizeof(gbObjPalMem)); memset(gch, 0, sizeof(gch));
  for (int i = 0; i < 64; i++) { gbPalWr(false, i, 0xFF); gbPalWr(true, i, 0xFF); }
  gbIo[0x40] = 0x91; gbIo[0x41] = 0x05; gbIo[0x47] = 0xFC; gbIo[0x48] = 0xFF; gbIo[0x49] = 0xFF; gbIo[0x26] = 0xF1; gbIo[0x24] = 0x77; gbIo[0x25] = 0xF3; gbIo[0x0F] = 0xE1;
  gbIo[0x10] = 0x80; gbIo[0x11] = 0xBF; gbIo[0x12] = 0xF3; gbIo[0x14] = 0xBF; gbIo[0x16] = 0x3F; gbIo[0x19] = 0xBF; gbIo[0x1A] = 0x7F; gbIo[0x1B] = 0xFF; gbIo[0x1C] = 0x9F; gbIo[0x1E] = 0xBF; gbIo[0x20] = 0xFF; gbIo[0x23] = 0xBF;
  gbIE = 0; gbVbk = 0; gbSvbk = 1; gbRomBank = 1; gbRamBank = 0; gbRamEn = false; gbMbcMode = 0; gbM1lo = 1; gbM1hi = 0; gbDouble = false;
  gbDot = 0; gbLy = 0; gbMode = 2; gbWinLine = 0; gbStatLine = false; gbHdmaOn = false; gbDivCnt = 0; gbTimaAcc = 0; gbSerialLeft = 0; gbJoyPrev = 0x0F; gbLcdOffCyc = 0;
  gbRtcMs = millis(); gbRtcSel = 0; gbRtcLatPrev = 0xFF;
  gA = gbCgb ? 0x11 : 0x01; gfZ = 1; gfN = 0; gfH = 1; gfC = 1;
  if (gbCgb) { gB = 0; gC = 0; gD = 0xFF; gE = 0x56; gH = 0; gL = 0x0D; } else { gB = 0; gC = 0x13; gD = 0; gE = 0xD8; gH = 0x01; gL = 0x4D; }
  gSP = 0xFFFE; gPC = 0x0100; gIME = false; gHalted = false; gEiPend = false;
  gLfsr = 0x7FFF; gFsStep = 0; gFsAcc = gSmpAcc = 0; gDc = 0;
  gbMapRom();
  static const uint8_t sh[4][3] = {{224, 248, 208}, {136, 192, 112}, {52, 104, 86}, {8, 24, 32}};
  for (int i = 0; i < 4; i++) gbDmgShade[i] = gbSwap565(sh[i][0], sh[i][1], sh[i][2]);
  for (int dx = 0; dx < 240; dx++) gbXmap[dx] = (uint8_t)(dx * 2 / 3);
}

// ---------------- game mode ----------------
static void gbGameMain(const String& path) {                                 // never returns
  tft.init(); tft.setRotation(optRot ? 3 : 1); applyBrightness(); tft.fillScreen(0);
  tft.setFont(F_UI); tft.setTextSize(1); tft.setTextColor(C_WHITE, 0); tft.drawString("Loading Game Boy game...", 80, 112);
  initEnc(eN); initEnc(eV);
  bN.begin(PIN_EN_SW, 600); bV.begin(PIN_EV_SW, 600); bB.begin(PIN_BTN, 3000);
  sdSPI.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);
  if (!SD.begin(PIN_SD_CS, sdSPI, 20000000, "/sd", 8)) nesFail("SD card error");
  cfgReady = true;
  if (!gbLoad(path)) nesFail(gbErr.c_str());
  gbStrip[0] = (uint16_t*)heap_caps_malloc(240 * 12 * 2, MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
  gbStrip[1] = (uint16_t*)heap_caps_malloc(240 * 12 * 2, MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
  if (!gbStrip[0] || !gbStrip[1]) nesFail("Out of memory");
  nesI2sInit(); hubGameStart(NES_RATE); gbReset();
  retroSaveHook = gbSaveRam;
  tft.fillScreen(0);
  bool skip = false;
  nesPollInput(); padState = nesPadBits(); menuReq = false;
  for (;;) {
    if (menuReq) { menuReq = false; gbSaveRam(); nesMenu(); skip = false; continue; }
    volGain = powf(optVol / 21.0f, 1.5f);
    nSamp = 0;
    uint32_t t0 = micros();
    gbRunFrame(!skip);
    uint32_t dt = micros() - t0;
    if (nesTx && nSamp) { size_t w = 0; i2s_channel_write(nesTx, audioBuf, nSamp * 4, &w, 200); }
    if (gbRamDirty && (int32_t)(millis() - gbRamDirtyMs) > 3000) gbSaveRam();        // progress is saved 3 s after the last change
    skip = (!skip && dt > 16000);
  }
}
