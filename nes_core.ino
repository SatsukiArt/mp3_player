// ============================================================================
//  nes_core : my own compact NES emulator (6502 CPU, scanline PPU, APU,
//             mappers 0/1/2/3/4/7/11/66) + "game mode".
//
//  Selecting a .nes file saves your place, restarts the ESP32 into game mode
//  (no music library running, all RAM for the emulator) and "Exit game"
//  restarts back into the player.
//
//  Game controls (only 2 rotary encoders + 1 button):
//     Encoder 1 turn  = Left / Right         Encoder 1 press = A
//     Encoder 2 turn  = Up / Down            Encoder 2 press = B
//     Button + Encoder 1 pressed together = START
//     Button + Encoder 2 pressed together = SELECT
//     Button pressed on its own           = pause menu (volume, brightness, exit)
// ============================================================================
#define NES_HOLD_MS    150           // a direction stays "pressed" this long after one encoder click
#define NES_RATE       22050         // audio sample rate
#define NES_CPS        81.1706f      // CPU cycles per audio sample (1789773 / 22050)

// ---- forward declarations (also lets this tab compile on a PC for testing) ----
static uint8_t rd(uint16_t a);
static void wr(uint16_t a, uint8_t v);
static uint8_t ppuRegRead(uint8_t r);
static void ppuRegWrite(uint8_t r, uint8_t v);
static uint8_t apuStatusRead();
static void apuWrite(uint16_t a, uint8_t v);
static void mapperWrite(uint16_t a, uint8_t v);
static void nesExit();
static void nesPollInput();
static uint8_t nesPadBits();
static void (*retroSaveHook)() = nullptr;                            // the Game Boy / Genesis cores save their cartridge RAM through this

// ============================ cartridge / memory ============================
static uint8_t *prgRom = nullptr, *chrMem = nullptr;
static uint32_t prgSize = 0, chrSize = 0;
static bool chrIsRam = false, fourScreen = false;
static int mapperId = 0, nPrg8 = 1, nPrg16 = 1, nChr1 = 8, mirrorMode = 0, hdrMirror = 0;
static uint8_t *prgPtr[4], *chrPtr[8], *ntPtr[4];
static uint8_t cpuRam[2048], prgRam[8192], nameRam[4096], oamRam[256], palRam[32];
static String nesErr;

static void setPrg8(int slot, int bank) { bank %= nPrg8; if (bank < 0) bank += nPrg8; prgPtr[slot] = prgRom + (uint32_t)bank * 8192; }
static void setPrg16(int slot16, int bank) { bank %= nPrg16; if (bank < 0) bank += nPrg16; setPrg8(slot16 * 2, bank * 2); setPrg8(slot16 * 2 + 1, bank * 2 + 1); }
static void setPrg32(int bank) { int n = nPrg16 / 2; if (n < 1) n = 1; bank %= n; setPrg16(0, bank * 2); setPrg16(1, bank * 2 + 1); }
static void setChr1(int slot, int bank) { bank %= nChr1; if (bank < 0) bank += nChr1; chrPtr[slot] = chrMem + (uint32_t)bank * 1024; }
static void setChr2(int slot, int bank2) { setChr1(slot, bank2 * 2); setChr1(slot + 1, bank2 * 2 + 1); }
static void setChr4(int slot4, int bank4) { for (int k = 0; k < 4; k++) setChr1(slot4 * 4 + k, bank4 * 4 + k); }
static void setChr8(int bank8) { for (int k = 0; k < 8; k++) setChr1(k, bank8 * 8 + k); }
static void setMirror(int m) {                       // 0 horizontal, 1 vertical, 2 single A, 3 single B, 4 four-screen
  mirrorMode = m;
  switch (m) {
    case 0: ntPtr[0] = nameRam; ntPtr[1] = nameRam; ntPtr[2] = nameRam + 1024; ntPtr[3] = nameRam + 1024; break;
    case 1: ntPtr[0] = nameRam; ntPtr[1] = nameRam + 1024; ntPtr[2] = nameRam; ntPtr[3] = nameRam + 1024; break;
    case 2: for (int i = 0; i < 4; i++) ntPtr[i] = nameRam; break;
    case 3: for (int i = 0; i < 4; i++) ntPtr[i] = nameRam + 1024; break;
    default: for (int i = 0; i < 4; i++) ntPtr[i] = nameRam + 1024 * i; break;
  }
}

// ---- mappers ----
static uint8_t mmc1Shift = 0x10, mmc1Ctrl = 0x0C, mmc1Chr0 = 0, mmc1Chr1 = 0, mmc1Prg = 0;
static uint8_t mmc3Sel = 0, mmc3Reg[8], mmc3Latch = 0, mmc3Counter = 0;
static bool mmc3Reload = false, mmc3IrqEn = false;
static uint8_t irqMapper = 0, irqFrame = 0, irqDmc = 0;

static void mmc1Sync() {
  switch (mmc1Ctrl & 3) { case 0: setMirror(2); break; case 1: setMirror(3); break; case 2: setMirror(1); break; default: setMirror(0); break; }
  int mode = (mmc1Ctrl >> 2) & 3;
  if (mode < 2) { int b = mmc1Prg & 0x0E; setPrg16(0, b); setPrg16(1, b + 1); }
  else if (mode == 2) { setPrg16(0, 0); setPrg16(1, mmc1Prg & 0x0F); }
  else { setPrg16(0, mmc1Prg & 0x0F); setPrg16(1, nPrg16 - 1); }
  if (mmc1Ctrl & 0x10) { setChr4(0, mmc1Chr0); setChr4(1, mmc1Chr1); }
  else { setChr4(0, mmc1Chr0 & 0x1E); setChr4(1, (mmc1Chr0 & 0x1E) + 1); }
}
static void mmc1Write(uint16_t a, uint8_t v) {
  if (v & 0x80) { mmc1Shift = 0x10; mmc1Ctrl |= 0x0C; mmc1Sync(); return; }
  bool full = (mmc1Shift & 1) != 0;
  mmc1Shift = (mmc1Shift >> 1) | ((v & 1) << 4);
  if (full) {
    uint8_t d = mmc1Shift; mmc1Shift = 0x10;
    switch ((a >> 13) & 3) { case 0: mmc1Ctrl = d; break; case 1: mmc1Chr0 = d; break; case 2: mmc1Chr1 = d; break; default: mmc1Prg = d & 0x1F; break; }
    mmc1Sync();
  }
}
static void mmc3Sync() {
  if (!(mmc3Sel & 0x80)) {
    setChr2(0, mmc3Reg[0] >> 1); setChr2(2, mmc3Reg[1] >> 1);
    setChr1(4, mmc3Reg[2]); setChr1(5, mmc3Reg[3]); setChr1(6, mmc3Reg[4]); setChr1(7, mmc3Reg[5]);
  } else {
    setChr1(0, mmc3Reg[2]); setChr1(1, mmc3Reg[3]); setChr1(2, mmc3Reg[4]); setChr1(3, mmc3Reg[5]);
    setChr2(4, mmc3Reg[0] >> 1); setChr2(6, mmc3Reg[1] >> 1);
  }
  if (!(mmc3Sel & 0x40)) { setPrg8(0, mmc3Reg[6] & 0x3F); setPrg8(1, mmc3Reg[7] & 0x3F); setPrg8(2, nPrg8 - 2); setPrg8(3, nPrg8 - 1); }
  else { setPrg8(0, nPrg8 - 2); setPrg8(1, mmc3Reg[7] & 0x3F); setPrg8(2, mmc3Reg[6] & 0x3F); setPrg8(3, nPrg8 - 1); }
}
static void mmc3Write(uint16_t a, uint8_t v) {
  bool odd = (a & 1) != 0;
  switch ((a >> 13) & 3) {
    case 0: if (!odd) mmc3Sel = v; else mmc3Reg[mmc3Sel & 7] = v; mmc3Sync(); break;
    case 1: if (!odd && !fourScreen) setMirror((v & 1) ? 0 : 1); break;
    case 2: if (!odd) mmc3Latch = v; else { mmc3Counter = 0; mmc3Reload = true; } break;
    default: if (!odd) { mmc3IrqEn = false; irqMapper = 0; } else mmc3IrqEn = true; break;
  }
}
static void mmc3Clock() {
  if (mmc3Counter == 0 || mmc3Reload) { mmc3Counter = mmc3Latch; mmc3Reload = false; } else mmc3Counter--;
  if (mmc3Counter == 0 && mmc3IrqEn) irqMapper = 1;
}
static void mapperWrite(uint16_t a, uint8_t v) {
  switch (mapperId) {
    case 1:  mmc1Write(a, v); break;
    case 2:  setPrg16(0, v & 0x0F); break;
    case 3:  setChr8(v); break;
    case 4:  mmc3Write(a, v); break;
    case 7:  setPrg32(v & 7); setMirror((v & 0x10) ? 3 : 2); break;
    case 11: setPrg32(v & 3); setChr8(v >> 4); break;
    case 66: setPrg32((v >> 4) & 3); setChr8(v & 3); break;
    default: break;
  }
}
static void mapperInit() {
  nPrg8 = (int)(prgSize / 8192); if (nPrg8 < 1) nPrg8 = 1;
  nPrg16 = nPrg8 / 2; if (nPrg16 < 1) nPrg16 = 1;
  nChr1 = (int)(chrSize / 1024); if (nChr1 < 1) nChr1 = 1;
  setMirror(fourScreen ? 4 : hdrMirror);
  switch (mapperId) {
    case 1: mmc1Shift = 0x10; mmc1Ctrl = 0x0C; mmc1Chr0 = mmc1Chr1 = mmc1Prg = 0; mmc1Sync(); break;
    case 4: {
      static const uint8_t init[8] = {0, 2, 4, 5, 6, 7, 0, 1};
      memcpy(mmc3Reg, init, 8); mmc3Sel = 0; mmc3Latch = 0; mmc3Counter = 0; mmc3Reload = false; mmc3IrqEn = false; mmc3Sync();
    } break;
    case 7: setPrg32(0); setChr8(0); setMirror(2); break;
    case 11: case 66: setPrg32(0); setChr8(0); break;
    default: setPrg16(0, 0); setPrg16(1, nPrg16 - 1); setChr8(0); break;
  }
}

static uint8_t* romAlloc(size_t n) {
  void* p = nullptr;
  if (n <= 49152) p = heap_caps_malloc(n, MALLOC_CAP_8BIT);     // small ROMs in fast internal RAM
  if (!p) p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  if (!p) p = malloc(n);
  return (uint8_t*)p;
}
static bool nesLoad(const String& path) {
  File f = SD.open(path);
  if (!f) { nesErr = "Cannot open the ROM file"; return false; }
  uint8_t h[16];
  if (f.read(h, 16) != 16 || h[0] != 'N' || h[1] != 'E' || h[2] != 'S' || h[3] != 0x1A) { f.close(); nesErr = "Not an iNES (.nes) file"; return false; }
  int prg16 = h[4], chr8 = h[5]; uint8_t f6 = h[6], f7 = h[7];
  mapperId = (f6 >> 4) | (f7 & 0xF0);
  fourScreen = (f6 & 8) != 0; hdrMirror = (f6 & 1) ? 1 : 0;
  static const int okMap[] = {0, 1, 2, 3, 4, 7, 11, 66}; bool sup = false;
  for (size_t i = 0; i < sizeof(okMap) / sizeof(okMap[0]); i++) if (okMap[i] == mapperId) sup = true;
  if (!sup) { f.close(); nesErr = String("Mapper ") + mapperId + " is not supported"; return false; }
  if (prg16 == 0) { f.close(); nesErr = "Empty ROM"; return false; }
  f.seek((f6 & 4) ? 16 + 512 : 16);
  prgSize = (uint32_t)prg16 * 16384; prgRom = romAlloc(prgSize);
  if (!prgRom) { f.close(); nesErr = "Out of memory"; return false; }
  if (f.read(prgRom, prgSize) != prgSize) { f.close(); nesErr = "ROM file is too short"; return false; }
  if (chr8) {
    chrSize = (uint32_t)chr8 * 8192; chrMem = romAlloc(chrSize); chrIsRam = false;
    if (!chrMem) { f.close(); nesErr = "Out of memory"; return false; }
    if (f.read(chrMem, chrSize) != chrSize) { f.close(); nesErr = "ROM file is too short"; return false; }
  } else { chrSize = 8192; chrMem = romAlloc(8192); chrIsRam = true; if (chrMem) memset(chrMem, 0, 8192); else { f.close(); nesErr = "Out of memory"; return false; } }
  f.close(); mapperInit(); return true;
}

// ============================ 6502 CPU ============================
static uint8_t rA, rX, rY, rSP, fC, fZ, fI, fD, fV, fN;
static uint16_t rPC;
static bool nmiPending = false;
static int dmaStall = 0; static int32_t cycBudget = 0;
static uint8_t padState = 0, padShift = 0, padStrobe = 0;

static uint16_t rdw(uint16_t a) { return rd(a) | (rd(a + 1) << 8); }
static uint16_t rdwBug(uint16_t a) { return rd(a) | (rd((a & 0xFF00) | ((a + 1) & 0xFF)) << 8); }   // JMP (ind) page-wrap bug
static void stkPush(uint8_t v) { cpuRam[0x100 + rSP] = v; rSP--; }
static uint8_t stkPull() { rSP++; return cpuRam[0x100 + rSP]; }
static uint8_t getP(uint8_t b) { return fC | (fZ << 1) | (fI << 2) | (fD << 3) | (b ? 0x10 : 0) | 0x20 | (fV << 6) | (fN << 7); }
static void setP(uint8_t p) { fC = p & 1; fZ = (p >> 1) & 1; fI = (p >> 2) & 1; fD = (p >> 3) & 1; fV = (p >> 6) & 1; fN = (p >> 7) & 1; }
static void setNZ(uint8_t v) { fZ = (v == 0); fN = v >> 7; }
static void adcOp(uint8_t v) {
  uint16_t s = rA + v + fC;
  fV = ((~(rA ^ v) & (rA ^ s)) & 0x80) != 0; fC = s > 0xFF; rA = (uint8_t)s; setNZ(rA);
}
static void cmpOp(uint8_t r, uint8_t v) { fC = r >= v; setNZ((uint8_t)(r - v)); }
static void cpuInterrupt(uint16_t vec, uint8_t brk) {
  stkPush(rPC >> 8); stkPush(rPC & 0xFF); stkPush(getP(brk)); fI = 1; rPC = rdw(vec);
}

static int cpuExec() {
  uint8_t op = rd(rPC++);
  uint8_t cc = op & 3, bbb = (op >> 2) & 7, aaa = op >> 5;
  uint16_t ea = 0; int cyc = 2, pgx = 0; uint8_t v;

  if (cc == 1) {                                                   // ORA AND EOR ADC STA LDA CMP SBC
    bool st = (aaa == 4);
    switch (bbb) {
      case 0: { uint8_t z = rd(rPC++) + rX; ea = rd(z) | (rd((uint8_t)(z + 1)) << 8); cyc = 6; } break;
      case 1: ea = rd(rPC++); cyc = 3; break;
      case 2: if (st) { rPC++; return 2; } ea = rPC++; cyc = 2; break;
      case 3: ea = rdw(rPC); rPC += 2; cyc = 4; break;
      case 4: { uint8_t z = rd(rPC++); uint16_t b = rd(z) | (rd((uint8_t)(z + 1)) << 8); ea = b + rY; pgx = ((b ^ ea) & 0xFF00) != 0; cyc = st ? 6 : 5 + pgx; } break;
      case 5: ea = (uint8_t)(rd(rPC++) + rX); cyc = 4; break;
      case 6: { uint16_t b = rdw(rPC); rPC += 2; ea = b + rY; pgx = ((b ^ ea) & 0xFF00) != 0; cyc = st ? 5 : 4 + pgx; } break;
      default: { uint16_t b = rdw(rPC); rPC += 2; ea = b + rX; pgx = ((b ^ ea) & 0xFF00) != 0; cyc = st ? 5 : 4 + pgx; } break;
    }
    switch (aaa) {
      case 0: rA |= rd(ea); setNZ(rA); break;
      case 1: rA &= rd(ea); setNZ(rA); break;
      case 2: rA ^= rd(ea); setNZ(rA); break;
      case 3: adcOp(rd(ea)); break;
      case 4: wr(ea, rA); break;
      case 5: rA = rd(ea); setNZ(rA); break;
      case 6: cmpOp(rA, rd(ea)); break;
      default: adcOp(rd(ea) ^ 0xFF); break;
    }
    return cyc;
  }

  if (cc == 2) {                                                   // shifts, INC/DEC, LDX/STX, transfers
    if (bbb == 2 && aaa >= 4) {
      switch (aaa) { case 4: rA = rX; setNZ(rA); break; case 5: rX = rA; setNZ(rX); break; case 6: rX--; setNZ(rX); break; default: break; }
      return 2;
    }
    if (op == 0x9A) { rSP = rX; return 2; }
    if (op == 0xBA) { rX = rSP; setNZ(rX); return 2; }
    bool rmw = (aaa < 4 || aaa > 5), acc = false;
    switch (bbb) {
      case 0: rPC++; if (aaa != 5) return 2; ea = rPC - 1; cyc = 2; break;
      case 1: ea = rd(rPC++); cyc = rmw ? 5 : 3; break;
      case 2: acc = true; cyc = 2; break;
      case 3: ea = rdw(rPC); rPC += 2; cyc = rmw ? 6 : 4; break;
      case 5: { uint8_t z = rd(rPC++); z += (aaa == 4 || aaa == 5) ? rY : rX; ea = z; cyc = rmw ? 6 : 4; } break;
      case 7: { uint16_t b = rdw(rPC); rPC += 2; if (aaa == 4) return 5; ea = b + ((aaa == 5) ? rY : rX); pgx = ((b ^ ea) & 0xFF00) != 0; cyc = rmw ? 7 : 4 + pgx; } break;
      default: return 2;                                           // unofficial NOP / JAM
    }
    switch (aaa) {
      case 0: v = acc ? rA : rd(ea); fC = v >> 7; v <<= 1; setNZ(v); if (acc) rA = v; else wr(ea, v); break;
      case 1: { v = acc ? rA : rd(ea); uint8_t c = fC; fC = v >> 7; v = (v << 1) | c; setNZ(v); if (acc) rA = v; else wr(ea, v); } break;
      case 2: v = acc ? rA : rd(ea); fC = v & 1; v >>= 1; setNZ(v); if (acc) rA = v; else wr(ea, v); break;
      case 3: { v = acc ? rA : rd(ea); uint8_t c = fC; fC = v & 1; v = (v >> 1) | (c << 7); setNZ(v); if (acc) rA = v; else wr(ea, v); } break;
      case 4: wr(ea, rX); break;
      case 5: rX = rd(ea); setNZ(rX); break;
      case 6: v = rd(ea) - 1; wr(ea, v); setNZ(v); break;
      default: v = rd(ea) + 1; wr(ea, v); setNZ(v); break;
    }
    return cyc;
  }

  if (cc == 0) {
    if (bbb == 4) {                                                // branches
      uint8_t cond;
      switch (aaa >> 1) { case 0: cond = fN; break; case 1: cond = fV; break; case 2: cond = fC; break; default: cond = fZ; break; }
      int8_t off = (int8_t)rd(rPC++); cyc = 2;
      if ((cond != 0) == ((aaa & 1) != 0)) { uint16_t t = rPC + off; cyc += 1 + (((t ^ rPC) & 0xFF00) != 0); rPC = t; }
      return cyc;
    }
    switch (bbb) {
      case 0:
        switch (aaa) {
          case 0: rPC++; stkPush(rPC >> 8); stkPush(rPC & 0xFF); stkPush(getP(1)); fI = 1; rPC = rdw(0xFFFE); return 7;   // BRK
          case 1: { uint16_t t = rdw(rPC); uint16_t ret = rPC + 1; stkPush(ret >> 8); stkPush(ret & 0xFF); rPC = t; return 6; }  // JSR
          case 2: { setP(stkPull()); uint8_t lo = stkPull(); uint8_t hi = stkPull(); rPC = lo | (hi << 8); return 6; }           // RTI
          case 3: { uint8_t lo = stkPull(); uint8_t hi = stkPull(); rPC = (lo | (hi << 8)) + 1; return 6; }                      // RTS
          case 4: rPC++; return 2;
          case 5: rY = rd(rPC++); setNZ(rY); return 2;                                                                            // LDY #
          case 6: cmpOp(rY, rd(rPC++)); return 2;                                                                                 // CPY #
          default: cmpOp(rX, rd(rPC++)); return 2;                                                                                // CPX #
        }
      case 1: ea = rd(rPC++); cyc = 3; break;
      case 2:
        switch (aaa) {
          case 0: stkPush(getP(1)); return 3;                                   // PHP
          case 1: setP(stkPull()); return 4;                                    // PLP
          case 2: stkPush(rA); return 3;                                        // PHA
          case 3: rA = stkPull(); setNZ(rA); return 4;                          // PLA
          case 4: rY--; setNZ(rY); return 2;                                    // DEY
          case 5: rY = rA; setNZ(rY); return 2;                                 // TAY
          case 6: rY++; setNZ(rY); return 2;                                    // INY
          default: rX++; setNZ(rX); return 2;                                   // INX
        }
      case 3:
        ea = rdw(rPC);
        if (aaa == 2) { rPC = ea; return 3; }                                   // JMP abs
        if (aaa == 3) { rPC = rdwBug(ea); return 5; }                           // JMP (ind)
        rPC += 2; cyc = 4; break;
      case 5: ea = (uint8_t)(rd(rPC++) + rX); cyc = 4; break;
      case 6:
        switch (aaa) { case 0: fC = 0; break; case 1: fC = 1; break; case 2: fI = 0; break; case 3: fI = 1; break;
                       case 4: rA = rY; setNZ(rA); break; case 5: fV = 0; break; case 6: fD = 0; break; default: fD = 1; break; }
        return 2;
      default: { uint16_t b = rdw(rPC); rPC += 2; ea = b + rX; pgx = ((b ^ ea) & 0xFF00) != 0; cyc = 4 + pgx; } break;
    }
    switch (aaa) {
      case 1: if (bbb == 1 || bbb == 3) { v = rd(ea); fZ = ((rA & v) == 0); fN = v >> 7; fV = (v >> 6) & 1; } return cyc;   // BIT
      case 4: if (bbb != 7) wr(ea, rY); return cyc;                                                                       // STY
      case 5: rY = rd(ea); setNZ(rY); return cyc;                                                                         // LDY
      case 6: if (bbb == 1 || bbb == 3) cmpOp(rY, rd(ea)); return cyc;                                                    // CPY
      case 7: if (bbb == 1 || bbb == 3) cmpOp(rX, rd(ea)); return cyc;                                                    // CPX
      default: return cyc;                                                                                                // unofficial NOPs
    }
  }

  // cc == 3: unofficial opcodes. 0xEB = SBC #imm, everything else is skipped as a NOP of the right length
  if (op == 0xEB) { adcOp(rd(rPC++) ^ 0xFF); return 2; }
  { static const uint8_t len3[8] = {2, 2, 2, 3, 2, 2, 3, 3}; rPC += len3[bbb] - 1; return 4; }
}
static int cpuStep() {
  if (nmiPending) { nmiPending = false; cpuInterrupt(0xFFFA, 0); return 7; }
  if ((irqMapper | irqFrame | irqDmc) && !fI) { cpuInterrupt(0xFFFE, 0); return 7; }
  int c = cpuExec(); c += dmaStall; dmaStall = 0; return c;
}
static void runCpuDots(int n) { cycBudget += n; while (cycBudget > 0) cycBudget -= cpuStep() * 3; }

// ============================ PPU ============================
static uint8_t ppuCtrl, ppuMask, ppuStatus, ppuFineX, ppuW, ppuBuf, ppuOpen, oamAddr;
static uint16_t ppuV, ppuT;
static uint8_t bgPix[256], sprPix[256];
static uint16_t pal565[64];                                          // NES palette, byte-swapped RGB565

static void nesPalInit() {
  static const uint32_t P[64] = {
    0x666666,0x002A88,0x1412A7,0x3B00A4,0x5C007E,0x6E0040,0x6C0600,0x561D00,0x333500,0x0B4800,0x005200,0x004F08,0x00404D,0x000000,0x000000,0x000000,
    0xADADAD,0x155FD9,0x4240FF,0x7527FE,0xA01ACC,0xB71E7B,0xB53120,0x994E00,0x6B6D00,0x388700,0x0C9300,0x008F32,0x007C8D,0x000000,0x000000,0x000000,
    0xFFFEFF,0x64B0FF,0x9290FF,0xC676FF,0xF36AFF,0xFE6ECC,0xFE8170,0xEA9E22,0xBCBE00,0x88D800,0x5CE430,0x45E082,0x48CDDE,0x4F4F4F,0x000000,0x000000,
    0xFFFEFF,0xC0DFFF,0xD3D2FF,0xE8C8FF,0xFBC2FF,0xFEC4EA,0xFECCC5,0xF7D8A5,0xE4E594,0xCFEF96,0xBDF4AB,0xB3F3CC,0xB5EBF2,0xB8B8B8,0x000000,0x000000};
  for (int i = 0; i < 64; i++) {
    uint16_t c = RGB((P[i] >> 16) & 0xFF, (P[i] >> 8) & 0xFF, P[i] & 0xFF);
    pal565[i] = (uint16_t)((c >> 8) | (c << 8));
  }
}
static uint8_t palIdx(uint16_t a) { a &= 0x1F; if ((a & 0x13) == 0x10) a &= 0x0F; return (uint8_t)a; }
static uint8_t ppuReadMem(uint16_t a) {
  a &= 0x3FFF;
  if (a < 0x2000) return chrPtr[a >> 10][a & 0x3FF];
  if (a < 0x3F00) return ntPtr[(a >> 10) & 3][a & 0x3FF];
  return palRam[palIdx(a)];
}
static void ppuWriteMem(uint16_t a, uint8_t v) {
  a &= 0x3FFF;
  if (a < 0x2000) { if (chrIsRam) chrPtr[a >> 10][a & 0x3FF] = v; }
  else if (a < 0x3F00) ntPtr[(a >> 10) & 3][a & 0x3FF] = v;
  else palRam[palIdx(a)] = v & 0x3F;
}
static uint8_t ppuRegRead(uint8_t r) {
  uint8_t v = ppuOpen;
  switch (r) {
    case 2: v = (ppuStatus & 0xE0) | (ppuOpen & 0x1F); ppuStatus &= ~0x80; ppuW = 0; break;
    case 4: v = oamRam[oamAddr]; break;
    case 7: {
      uint16_t a = ppuV & 0x3FFF;
      if (a >= 0x3F00) { v = palRam[palIdx(a)]; ppuBuf = ppuReadMem(a - 0x1000); }
      else { v = ppuBuf; ppuBuf = ppuReadMem(a); }
      ppuV = (ppuV + ((ppuCtrl & 4) ? 32 : 1)) & 0x7FFF;
    } break;
    default: break;
  }
  ppuOpen = v; return v;
}
static void ppuRegWrite(uint8_t r, uint8_t v) {
  ppuOpen = v;
  switch (r) {
    case 0: {
      uint8_t old = ppuCtrl; ppuCtrl = v; ppuT = (ppuT & ~0x0C00) | ((v & 3) << 10);
      if (!(old & 0x80) && (v & 0x80) && (ppuStatus & 0x80)) nmiPending = true;
    } break;
    case 1: ppuMask = v; break;
    case 3: oamAddr = v; break;
    case 4: oamRam[oamAddr++] = v; break;
    case 5:
      if (!ppuW) { ppuT = (ppuT & ~0x001F) | (v >> 3); ppuFineX = v & 7; ppuW = 1; }
      else { ppuT = (ppuT & ~0x73E0) | ((v & 7) << 12) | ((v & 0xF8) << 2); ppuW = 0; }
      break;
    case 6:
      if (!ppuW) { ppuT = (ppuT & 0x00FF) | ((v & 0x3F) << 8); ppuW = 1; }
      else { ppuT = (ppuT & 0xFF00) | v; ppuV = ppuT; ppuW = 0; }
      break;
    case 7: ppuWriteMem(ppuV, v); ppuV = (ppuV + ((ppuCtrl & 4) ? 32 : 1)) & 0x7FFF; break;
    default: break;
  }
}

// ---- scanline renderer ----
static uint16_t* stripBuf[2] = {nullptr, nullptr};
static int stripIdx = 0;

static void renderBG() {
  uint16_t vv = ppuV, pat = (ppuCtrl & 0x10) ? 0x1000 : 0; uint8_t fy = (vv >> 12) & 7;
  int x = -(int)ppuFineX;
  for (int t = 0; t < 33; t++) {
    uint16_t ntA = 0x2000 | (vv & 0x0FFF); uint8_t tile = ntPtr[(ntA >> 10) & 3][ntA & 0x3FF];
    uint16_t atA = 0x23C0 | (vv & 0x0C00) | ((vv >> 4) & 0x38) | ((vv >> 2) & 7);
    uint8_t at = ntPtr[(atA >> 10) & 3][atA & 0x3FF];
    uint8_t pal = ((at >> (((vv >> 4) & 4) | (vv & 2))) & 3) << 2;
    uint16_t pa = pat + tile * 16 + fy;
    const uint8_t* cp = chrPtr[(pa >> 10) & 7] + (pa & 0x3FF);
    uint8_t p0 = cp[0], p1 = cp[8];
    for (int b = 0; b < 8; b++) {
      int px = x + b;
      if (px >= 0 && px < 256) { uint8_t c = ((p0 >> (7 - b)) & 1) | (((p1 >> (7 - b)) & 1) << 1); bgPix[px] = c ? (pal | c) : 0; }
    }
    x += 8;
    if ((vv & 0x1F) == 31) { vv &= ~0x1F; vv ^= 0x400; } else vv++;
  }
  if (!(ppuMask & 2)) for (int i = 0; i < 8; i++) bgPix[i] = 0;
}
static void sprPattern(int idx, int sl, uint8_t &p0, uint8_t &p1) {
  uint8_t y = oamRam[idx * 4], tile = oamRam[idx * 4 + 1], attr = oamRam[idx * 4 + 2];
  int row = sl - (y + 1), h = (ppuCtrl & 0x20) ? 16 : 8;
  if (attr & 0x80) row = h - 1 - row;
  uint16_t a;
  if (h == 8) a = ((ppuCtrl & 0x08) ? 0x1000 : 0) + tile * 16 + (row & 7);
  else a = ((tile & 1) ? 0x1000 : 0) + (tile & 0xFE) * 16 + (row & 7) + ((row & 8) ? 16 : 0);
  const uint8_t* cp = chrPtr[(a >> 10) & 7] + (a & 0x3FF);
  p0 = cp[0]; p1 = cp[8];
}
static void drawSprites(int sl) {
  memset(sprPix, 0, 256);
  int h = (ppuCtrl & 0x20) ? 16 : 8, n = 0; uint8_t list[8];
  for (int i = 0; i < 64; i++) {
    int row = sl - (oamRam[i * 4] + 1);
    if (row < 0 || row >= h) continue;
    if (n < 8) list[n++] = (uint8_t)i; else { ppuStatus |= 0x20; break; }
  }
  for (int k = n - 1; k >= 0; k--) {
    int i = list[k]; uint8_t attr = oamRam[i * 4 + 2], sx = oamRam[i * 4 + 3], p0, p1;
    sprPattern(i, sl, p0, p1);
    uint8_t pal = 16 + ((attr & 3) << 2), behind = (attr & 0x20) ? 0x80 : 0;
    for (int b = 0; b < 8; b++) {
      int px = sx + b; if (px > 255) break;
      int bit = (attr & 0x40) ? b : 7 - b;
      uint8_t c = ((p0 >> bit) & 1) | (((p1 >> bit) & 1) << 1);
      if (c) sprPix[px] = (pal | c) | behind;
    }
  }
  if (!(ppuMask & 4)) for (int i = 0; i < 8; i++) sprPix[i] = 0;
}
static int sprite0Hit(int sl) {                                      // x of the first sprite-0 / background overlap, or -1
  int h = (ppuCtrl & 0x20) ? 16 : 8, row = sl - (oamRam[0] + 1);
  if (row < 0 || row >= h) return -1;
  uint8_t p0, p1, attr = oamRam[2], sx = oamRam[3]; sprPattern(0, sl, p0, p1);
  for (int b = 0; b < 8; b++) {
    int px = sx + b; if (px >= 255) break;
    if (px < 8 && (ppuMask & 6) != 6) continue;
    int bit = (attr & 0x40) ? b : 7 - b;
    uint8_t c = ((p0 >> bit) & 1) | (((p1 >> bit) & 1) << 1);
    if (c && (bgPix[px] & 3)) return px;
  }
  return -1;
}
static void composeLine(uint16_t* dst) {
  uint8_t mask = (ppuMask & 1) ? 0x30 : 0x3F;
  for (int x = 0; x < 256; x++) {
    uint8_t s = sprPix[x], b = bgPix[x], idx;
    if (s && !((s & 0x80) && (b & 3))) idx = s & 0x7F; else if (b & 3) idx = b; else idx = 0;
    dst[x] = pal565[palRam[idx] & mask];
  }
}
static void pushStrip(int sl) {
  tft.waitDMA();
  tft.pushImageDMA(32, sl - 15, 256, 16, (const lgfx::swap565_t*)stripBuf[stripIdx]);
  stripIdx ^= 1;
}

// ============================ APU ============================
struct Pulse { uint8_t duty, lenCnt, envDiv, envDecay, envPeriod, swPeriod, swDiv, swShift, seq;
               bool enabled, halt, constVol, envStart, swEnable, swNeg, swReload; uint16_t timer; float acc; };
struct Tri   { bool enabled, control, linReload; uint8_t linLoad, lin, lenCnt, seq; uint16_t timer; float acc; };
struct Noi   { bool enabled, halt, constVol, envStart, mode; uint8_t lenCnt, envPeriod, envDiv, envDecay, periodIdx; uint16_t lfsr; float acc; };
struct Dmc   { bool enabled, irqEn, loop, haveSample, silent; uint8_t rateIdx, level, shift, bitsLeft, sampleBuf;
               uint16_t addr, curAddr, len, curLen; float acc; };
static Pulse pul[2]; static Tri tri; static Noi noi; static Dmc dmc;
static uint8_t fcMode = 0, fcStep = 0, fcIrqInhibit = 0; static float fcAcc = 0, smpAcc = 0, dcState = 0.2f, volGain = 0.4f;
static int16_t audioBuf[1024]; static int nSamp = 0;
static uint8_t triTab[32];
static const uint8_t lenTab[32] = {10,254,20,2,40,4,80,6,160,8,60,10,14,12,26,14,12,16,24,18,48,20,96,22,192,24,72,26,16,28,32,30};
static const uint8_t dutyTab[4][8] = {{0,1,0,0,0,0,0,0},{0,1,1,0,0,0,0,0},{0,1,1,1,1,0,0,0},{1,0,0,1,1,1,1,1}};
static const uint16_t noiPer[16] = {4,8,16,32,64,96,128,160,202,254,380,508,762,1016,2034,4068};
static const uint16_t dmcRate[16] = {428,380,340,320,286,254,226,214,190,160,142,128,106,84,72,54};

static void apuInit() {
  memset(pul, 0, sizeof(pul)); memset(&tri, 0, sizeof(tri)); memset(&noi, 0, sizeof(noi)); memset(&dmc, 0, sizeof(dmc));
  noi.lfsr = 1; dmc.bitsLeft = 8; dmc.silent = true;
  for (int i = 0; i < 16; i++) { triTab[i] = 15 - i; triTab[16 + i] = i; }
  fcMode = fcStep = fcIrqInhibit = 0; fcAcc = smpAcc = 0; dcState = 0.2f; irqFrame = irqDmc = 0;
}
static void envStep(bool &start, uint8_t &div, uint8_t &decay, uint8_t period, bool loop) {
  if (start) { start = false; decay = 15; div = period; }
  else if (div == 0) { div = period; if (decay > 0) decay--; else if (loop) decay = 15; }
  else div--;
}
static int sweepTarget(int c) {
  Pulse &p = pul[c]; int ch = p.timer >> p.swShift;
  int t = p.swNeg ? p.timer - ch - (c == 0 ? 1 : 0) : p.timer + ch;
  return t < 0 ? 0 : t;
}
static bool sweepMute(int c) { return pul[c].timer < 8 || sweepTarget(c) > 0x7FF; }
static void clockQuarter() {
  for (int c = 0; c < 2; c++) envStep(pul[c].envStart, pul[c].envDiv, pul[c].envDecay, pul[c].envPeriod, pul[c].halt);
  envStep(noi.envStart, noi.envDiv, noi.envDecay, noi.envPeriod, noi.halt);
  if (tri.linReload) tri.lin = tri.linLoad; else if (tri.lin > 0) tri.lin--;
  if (!tri.control) tri.linReload = false;
}
static void clockHalf() {
  for (int c = 0; c < 2; c++) {
    Pulse &p = pul[c];
    if (!p.halt && p.lenCnt) p.lenCnt--;
    if (p.swDiv == 0 && p.swEnable && p.swShift && !sweepMute(c)) p.timer = (uint16_t)sweepTarget(c);
    if (p.swDiv == 0 || p.swReload) { p.swDiv = p.swPeriod; p.swReload = false; } else p.swDiv--;
  }
  if (!tri.control && tri.lenCnt) tri.lenCnt--;
  if (!noi.halt && noi.lenCnt) noi.lenCnt--;
}
static void apuFrameStep() {
  if (!fcMode) {
    switch (fcStep) {
      case 0: clockQuarter(); break;
      case 1: clockQuarter(); clockHalf(); break;
      case 2: clockQuarter(); break;
      default: clockQuarter(); clockHalf(); if (!fcIrqInhibit) irqFrame = 1; break;
    }
    fcStep = (fcStep + 1) & 3;
  } else {
    switch (fcStep) {
      case 0: clockQuarter(); break;
      case 1: clockQuarter(); clockHalf(); break;
      case 2: clockQuarter(); break;
      case 3: break;
      default: clockQuarter(); clockHalf(); break;
    }
    fcStep = (fcStep + 1) % 5;
  }
}
static void apuWrite(uint16_t a, uint8_t v) {
  if (a < 0x4008) {
    Pulse &p = pul[a >= 0x4004];
    switch (a & 3) {
      case 0: p.duty = v >> 6; p.halt = (v >> 5) & 1; p.constVol = (v >> 4) & 1; p.envPeriod = v & 15; break;
      case 1: p.swEnable = v >> 7; p.swPeriod = (v >> 4) & 7; p.swNeg = (v >> 3) & 1; p.swShift = v & 7; p.swReload = true; break;
      case 2: p.timer = (p.timer & 0x700) | v; break;
      default: p.timer = (p.timer & 0xFF) | ((v & 7) << 8); if (p.enabled) p.lenCnt = lenTab[v >> 3]; p.seq = 0; p.envStart = true; break;
    }
    return;
  }
  switch (a) {
    case 0x4008: tri.control = v >> 7; tri.linLoad = v & 0x7F; break;
    case 0x400A: tri.timer = (tri.timer & 0x700) | v; break;
    case 0x400B: tri.timer = (tri.timer & 0xFF) | ((v & 7) << 8); if (tri.enabled) tri.lenCnt = lenTab[v >> 3]; tri.linReload = true; break;
    case 0x400C: noi.halt = (v >> 5) & 1; noi.constVol = (v >> 4) & 1; noi.envPeriod = v & 15; break;
    case 0x400E: noi.mode = v >> 7; noi.periodIdx = v & 15; break;
    case 0x400F: if (noi.enabled) noi.lenCnt = lenTab[v >> 3]; noi.envStart = true; break;
    case 0x4010: dmc.irqEn = v >> 7; dmc.loop = (v >> 6) & 1; dmc.rateIdx = v & 15; if (!dmc.irqEn) irqDmc = 0; break;
    case 0x4011: dmc.level = v & 0x7F; break;
    case 0x4012: dmc.addr = 0xC000 + (v << 6); break;
    case 0x4013: dmc.len = (v << 4) + 1; break;
    case 0x4015:
      pul[0].enabled = v & 1; if (!(v & 1)) pul[0].lenCnt = 0;
      pul[1].enabled = (v >> 1) & 1; if (!(v & 2)) pul[1].lenCnt = 0;
      tri.enabled = (v >> 2) & 1; if (!(v & 4)) tri.lenCnt = 0;
      noi.enabled = (v >> 3) & 1; if (!(v & 8)) noi.lenCnt = 0;
      dmc.enabled = (v >> 4) & 1;
      if (dmc.enabled) { if (dmc.curLen == 0) { dmc.curAddr = dmc.addr; dmc.curLen = dmc.len; } } else dmc.curLen = 0;
      irqDmc = 0; break;
    case 0x4017:
      fcMode = v >> 7; fcIrqInhibit = (v >> 6) & 1; if (fcIrqInhibit) irqFrame = 0;
      fcStep = 0; fcAcc = 0;
      if (fcMode) { clockQuarter(); clockHalf(); }
      break;
    default: break;
  }
}
static uint8_t apuStatusRead() {
  uint8_t s = (pul[0].lenCnt > 0) | ((pul[1].lenCnt > 0) << 1) | ((tri.lenCnt > 0) << 2) | ((noi.lenCnt > 0) << 3) |
              ((dmc.curLen > 0) << 4) | (irqFrame << 6) | (irqDmc << 7);
  irqFrame = 0; return s;
}
static void dmcClock() {
  if (!dmc.silent) {
    if (dmc.shift & 1) { if (dmc.level <= 125) dmc.level += 2; } else { if (dmc.level >= 2) dmc.level -= 2; }
    dmc.shift >>= 1;
  }
  if (dmc.bitsLeft > 0) dmc.bitsLeft--;
  if (dmc.bitsLeft == 0) {
    dmc.bitsLeft = 8;
    if (dmc.haveSample) { dmc.shift = dmc.sampleBuf; dmc.silent = false; dmc.haveSample = false; } else dmc.silent = true;
    if (dmc.curLen > 0) {
      dmc.sampleBuf = rd(dmc.curAddr); dmc.haveSample = true;
      dmc.curAddr = (dmc.curAddr == 0xFFFF) ? 0x8000 : dmc.curAddr + 1; dmc.curLen--;
      if (dmc.curLen == 0) { if (dmc.loop) { dmc.curAddr = dmc.addr; dmc.curLen = dmc.len; } else if (dmc.irqEn) irqDmc = 1; }
    }
  }
}
static void apuSample() {
  int pOut = 0, tOut, nOut = 0;
  for (int c = 0; c < 2; c++) {
    Pulse &p = pul[c]; int per = (p.timer + 1) * 2;
    p.acc += NES_CPS;
    if (p.acc >= per) { int st = (int)(p.acc / per); p.acc -= st * per; p.seq = (p.seq + st) & 7; }
    if (p.enabled && p.lenCnt && p.timer >= 8 && !sweepMute(c) && dutyTab[p.duty][p.seq]) pOut += p.constVol ? p.envPeriod : p.envDecay;
  }
  { int per = tri.timer + 1; tri.acc += NES_CPS;
    int st = (int)(tri.acc / per); tri.acc -= st * per;
    if (tri.lenCnt && tri.lin && tri.timer >= 2) tri.seq = (tri.seq + st) & 31;
    tOut = triTab[tri.seq]; }
  { int per = noiPer[noi.periodIdx]; noi.acc += NES_CPS;
    int st = (int)(noi.acc / per); noi.acc -= st * per;
    for (; st > 0; st--) { uint16_t fb = (noi.lfsr & 1) ^ ((noi.lfsr >> (noi.mode ? 6 : 1)) & 1); noi.lfsr = (noi.lfsr >> 1) | (fb << 14); }
    if (noi.enabled && noi.lenCnt && !(noi.lfsr & 1)) nOut = noi.constVol ? noi.envPeriod : noi.envDecay; }
  { int per = dmcRate[dmc.rateIdx]; dmc.acc += NES_CPS;
    int st = (int)(dmc.acc / per); dmc.acc -= st * per;
    for (; st > 0; st--) dmcClock(); }
  float mix = 0.00752f * pOut + 0.00851f * tOut + 0.00494f * nOut + 0.00335f * dmc.level;
  float y = mix - dcState; dcState += (mix - dcState) * 0.0015f;
  int s = (int)(y * volGain * 40000.0f); if (s > 32767) s = 32767; if (s < -32767) s = -32767;
  if (nSamp < 512) { audioBuf[nSamp * 2] = (int16_t)s; audioBuf[nSamp * 2 + 1] = (int16_t)s; nSamp++; }
}
static void apuLine() {
  fcAcc += 341.0f / 3.0f; while (fcAcc >= 7457.5f) { fcAcc -= 7457.5f; apuFrameStep(); }
  smpAcc += 341.0f / 3.0f; while (smpAcc >= NES_CPS) { smpAcc -= NES_CPS; apuSample(); }
}

// ============================ memory bus ============================
static uint8_t rdSlow(uint16_t a) {
  if (a < 0x4000) return ppuRegRead(a & 7);
  if (a < 0x4020) {
    if (a == 0x4015) return apuStatusRead();
    if (a == 0x4016) { uint8_t r = (padShift & 1) | 0x40; padShift = (padShift >> 1) | 0x80; return r; }
    if (a == 0x4017) return 0x40;
    return 0;
  }
  if (a >= 0x6000) return prgRam[a & 0x1FFF];
  return 0;
}
static uint8_t rd(uint16_t a) {
  if (a < 0x2000) return cpuRam[a & 0x7FF];
  if (a >= 0x8000) return prgPtr[(a >> 13) & 3][a & 0x1FFF];
  return rdSlow(a);
}
static void wr(uint16_t a, uint8_t v) {
  if (a < 0x2000) { cpuRam[a & 0x7FF] = v; return; }
  if (a < 0x4000) { ppuRegWrite(a & 7, v); return; }
  if (a < 0x4020) {
    if (a == 0x4014) { uint16_t base = (uint16_t)v << 8; for (int i = 0; i < 256; i++) oamRam[(uint8_t)(oamAddr + i)] = rd(base + i); dmaStall += 513; }
    else if (a == 0x4016) { if (v & 1) { padStrobe = 1; padShift = padState; } else { if (padStrobe) padShift = padState; padStrobe = 0; } }
    else apuWrite(a, v);
    return;
  }
  if (a >= 0x8000) { mapperWrite(a, v); return; }
  if (a >= 0x6000) prgRam[a & 0x1FFF] = v;
}

// ============================ frame / scanline engine ============================
static void visibleLine(int sl, bool render) {
  if ((sl & 15) == 0) { nesPollInput(); padState = nesPadBits(); }       // controls: about every millisecond
  bool rend = (ppuMask & 0x18) != 0, bgOn = (ppuMask & 0x08) != 0, spOn = (ppuMask & 0x10) != 0;
  int hitX = -1; bool s0line = false;
  if (bgOn && spOn && !(ppuStatus & 0x40)) { int y = oamRam[0] + 1, h = (ppuCtrl & 0x20) ? 16 : 8; s0line = (sl >= y && sl < y + h); }
  if (rend && (render || s0line)) { if (bgOn) renderBG(); else memset(bgPix, 0, 256); }
  if (s0line) hitX = sprite0Hit(sl);
  if (render) {
    uint16_t* dst = stripBuf[stripIdx] + (sl & 15) * 256;
    if (rend) { if (spOn) drawSprites(sl); else memset(sprPix, 0, 256); composeLine(dst); }
    else { uint16_t c = pal565[palRam[0] & 0x3F]; for (int x = 0; x < 256; x++) dst[x] = c; }
    if ((sl & 15) == 15) pushStrip(sl);
  }
  if (hitX >= 0) { int d = hitX + 2; if (d > 256) d = 256; runCpuDots(d); ppuStatus |= 0x40; runCpuDots(256 - d); }
  else runCpuDots(256);
  if (rend) {
    if (mapperId == 4) mmc3Clock();
    if ((ppuV & 0x7000) != 0x7000) ppuV += 0x1000;                   // increment fine Y / coarse Y
    else {
      ppuV &= ~0x7000; uint16_t y = (ppuV & 0x03E0) >> 5;
      if (y == 29) { y = 0; ppuV ^= 0x0800; } else if (y == 31) y = 0; else y++;
      ppuV = (ppuV & ~0x03E0) | (y << 5);
    }
    ppuV = (ppuV & ~0x041F) | (ppuT & 0x041F);                       // copy horizontal scroll
  }
  runCpuDots(85);
  apuLine();
}
static void preRenderLine() {
  ppuStatus &= ~0xE0;
  bool rend = (ppuMask & 0x18) != 0;
  runCpuDots(256);
  if (rend) { if (mapperId == 4) mmc3Clock(); ppuV = (ppuV & ~0x041F) | (ppuT & 0x041F); }
  runCpuDots(25);
  if (rend) ppuV = (ppuV & ~0x7BE0) | (ppuT & 0x7BE0);               // copy vertical scroll
  runCpuDots(341 - 256 - 25);
  apuLine();
}
static void nesFrame(bool render) {
  if (render) { tft.startWrite(); stripIdx = 0; }
  for (int sl = 0; sl < 240; sl++) visibleLine(sl, render);
  if (render) { tft.waitDMA(); tft.endWrite(); }
  runCpuDots(341); apuLine();                                        // line 240
  ppuStatus |= 0x80; if (ppuCtrl & 0x80) nmiPending = true;          // line 241: vblank starts
  runCpuDots(341); apuLine();
  for (int i = 0; i < 19; i++) { runCpuDots(341); apuLine(); }
  preRenderLine();
}
static void nesReset() {
  memset(cpuRam, 0, sizeof(cpuRam)); memset(prgRam, 0, sizeof(prgRam)); memset(nameRam, 0, sizeof(nameRam));
  memset(oamRam, 0, sizeof(oamRam)); memset(palRam, 0, sizeof(palRam));
  ppuCtrl = ppuMask = ppuStatus = ppuFineX = ppuW = ppuBuf = ppuOpen = oamAddr = 0; ppuV = ppuT = 0;
  nmiPending = false; irqMapper = irqFrame = irqDmc = 0; dmaStall = 0; cycBudget = 0; padState = padShift = padStrobe = 0;
  rA = rX = rY = 0; rSP = 0xFD; fC = fZ = fD = fV = fN = 0; fI = 1; rPC = rdw(0xFFFC);
}

// ============================ game mode (buttons, sound, pause menu) ============================
// ---- controls: 2 encoders + 1 button ----
//  A rotary encoder cannot be "held", so every click presses its direction for NES_HOLD_MS and turning
//  continuously keeps it pressed. Encoder presses are A / B; with the standalone button held they become Start / Select.
//  Encoders use the same bounce-proof decoder as the player; the push switches are debounced (25 ms).
static uint32_t holdUntil[4] = {0, 0, 0, 0};                         // 0 up, 1 down, 2 left, 3 right
static int clickN = 0, clickV = 0;                                   // encoder clicks the pause menu has not used yet
static bool stA = false, stB = false, stStart = false, stSelect = false, menuReq = false, chordUsed = false, btnPrev = false;

static void nesPollInput() {
  hubPoll();                                                   // the game controller arrives over the serial link
  bN.poll(); bV.poll(); bB.poll();
  uint32_t now = millis();
  int cN = encDelta(eN), cV = encDelta(eV);
  clickN += cN; clickV += cV;
  if (cN > 0) { holdUntil[3] = now + NES_HOLD_MS; holdUntil[2] = 0; }          // Encoder 1 clockwise = Right
  else if (cN < 0) { holdUntil[2] = now + NES_HOLD_MS; holdUntil[3] = 0; }     // counter-clockwise   = Left
  if (cV > 0) { holdUntil[1] = now + NES_HOLD_MS; holdUntil[0] = 0; }          // Encoder 2 clockwise = Down
  else if (cV < 0) { holdUntil[0] = now + NES_HOLD_MS; holdUntil[1] = 0; }     // counter-clockwise   = Up
  bool m = bB.stable, a = bN.stable, b = bV.stable;
  if (m && !btnPrev) chordUsed = false;                              // the standalone button just went down
  if (m && (a || b)) chordUsed = true;                               // ... and an encoder was pressed with it
  if (!m && btnPrev && !chordUsed) menuReq = true;                   // released on its own = open the pause menu
  btnPrev = m;
  stStart = m && a; stSelect = m && b;
  stA = a && !m; stB = b && !m;
}
static uint8_t nesPadBits() {
  uint32_t now = millis(); uint8_t s = 0;
  if (stA) s |= 0x01;  if (stB) s |= 0x02;  if (stSelect) s |= 0x04;  if (stStart) s |= 0x08;
  if ((int32_t)(holdUntil[0] - now) > 0) s |= 0x10;
  if ((int32_t)(holdUntil[1] - now) > 0) s |= 0x20;
  if ((int32_t)(holdUntil[2] - now) > 0) s |= 0x40;
  if ((int32_t)(holdUntil[3] - now) > 0) s |= 0x80;
  return s | hubPadBits();                                     // plus the game controller
}

static i2s_chan_handle_t nesTx = nullptr;
static void nesI2sInit() {
  i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
  cc.dma_desc_num = 4; cc.dma_frame_num = 512; cc.auto_clear = true;
  if (i2s_new_channel(&cc, &nesTx, NULL) != ESP_OK) { nesTx = nullptr; return; }
  i2s_std_config_t sc = {};
  i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(NES_RATE);
  i2s_std_slot_config_t slot = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
  sc.clk_cfg = clk; sc.slot_cfg = slot;
  sc.gpio_cfg.mclk = I2S_GPIO_UNUSED; sc.gpio_cfg.bclk = (gpio_num_t)PIN_I2S_BCK;
  sc.gpio_cfg.ws = (gpio_num_t)PIN_I2S_WS; sc.gpio_cfg.dout = (gpio_num_t)PIN_I2S_DOUT; sc.gpio_cfg.din = I2S_GPIO_UNUSED;
  i2s_channel_init_std_mode(nesTx, &sc); i2s_channel_enable(nesTx);
}

static void nesExit() {                                              // back to the music player (restores folder + track)
  if (retroSaveHook) retroSaveHook();                                // keep the game's save file
  savePrefs(); prefs.putBool("rs_game", true);
  tft.fillScreen(0); delay(50); ESP.restart();
}
static void nesFail(const char* msg) {
  tft.fillScreen(0); tft.setFont(F_UI); tft.setTextSize(1);
  tft.setTextColor(C_RED, 0); tft.drawString("NES error:", 20, 100);
  tft.setTextColor(C_WHITE, 0); tft.drawString(msg, 20, 116); tft.drawString("Returning to the player...", 20, 140);
  delay(3000); nesExit();
}
static void launchRetro(const String& path, const char* key) {       // called from the file browser (NES, Game Boy, Genesis)
  drawBusy("Starting game...");
  sendCmd(A_STOP, 0, nullptr); recClose(); mapSavePos(); saveResume(); savePrefs();
  prefs.putBool("rs_game", true); prefs.putString(key, path);
  delay(300); SD.end(); ESP.restart();
}
static void launchNes(const String& path) { launchRetro(path, "nes_rom"); }

static void drawNesMenu(int sel) {
  char b[10][32]; char bar[12];
  snprintf(b[0], 32, "+--------------------+");
  snprintf(b[1], 32, "| GAME PAUSED        |");
  snprintf(b[2], 32, "+--------------------+");
  snprintf(b[3], 32, "|%cVolume             |", sel == 0 ? '#' : ' ');
  int f = (optVol * 10 + 20) / 21; for (int i = 0; i < 10; i++) bar[i] = i < f ? '#' : '-'; bar[10] = 0;
  snprintf(b[4], 32, "|  [%s] %2d   |", bar, (int)optVol);
  snprintf(b[5], 32, "|%cBrightness         |", sel == 1 ? '#' : ' ');
  f = (optBright + 5) / 10; for (int i = 0; i < 10; i++) bar[i] = i < f ? '#' : '-'; bar[10] = 0;
  snprintf(b[6], 32, "|  [%s] %3d%% |", bar, (int)optBright);
  snprintf(b[7], 32, "|%cExit game          |", sel == 2 ? '#' : ' ');
  snprintf(b[8], 32, "+--------------------+");
  tft.setFont(F_UI); tft.setTextSize(1);
  for (int i = 0; i < 9; i++) {
    bool hi = (i == 3 || i == 4) ? sel == 0 : (i == 5 || i == 6) ? sel == 1 : (i == 7) ? sel == 2 : false;
    if (hi) tft.setTextColor(C_BG, C_ACC); else if (i == 1) tft.setTextColor(C_YEL, RGB(14, 18, 30)); else tft.setTextColor(C_WHITE, RGB(14, 18, 30));
    tft.drawString(b[i], 2, 24 + i * 10);
  }
  tft.setTextColor(C_DIM, RGB(14, 18, 30));
  tft.drawString("E2 move  E1 change/OK ", 2, 24 + 9 * 10 + 4);
  tft.drawString("Button: resume        ", 2, 24 + 10 * 10 + 4);
}
static void nesMenu() {                                              // the game is frozen while this runs
  for (int i = 0; i < 4; i++) holdUntil[i] = 0;
  clickN = clickV = 0; menuReq = false; padState = 0;
  int sel = 0; bool prevA = stA;
  drawNesMenu(sel);
  for (;;) {
    nesPollInput(); bool redraw = false;
    if (clickV) { sel = ((sel + clickV) % 3 + 3) % 3; clickV = 0; redraw = true; }          // Encoder 2: up / down
    if (clickN) {                                                                            // Encoder 1: change the value
      int adj = clickN; clickN = 0;
      if (sel == 0) { optVol = (uint8_t)constrain((int)optVol + adj, 0, 21); redraw = true; }
      else if (sel == 1) { optBright = (uint8_t)constrain((int)optBright + adj * 5, 5, 100); applyBrightness(); redraw = true; }
    }
    if (stA && !prevA && sel == 2) { savePrefs(); nesExit(); }                               // Encoder 1 press on "Exit game"
    prevA = stA;
    if (menuReq) { menuReq = false; break; }                                                 // button on its own = resume
    if (redraw) drawNesMenu(sel);
    delay(4);
  }
  savePrefs();
  tft.fillRect(0, 0, 32, 240, 0);                                    // erase the part of the menu over the black border
  for (int i = 0; i < 4; i++) holdUntil[i] = 0;
  clickN = clickV = 0; padState = 0;
}

static void nesGameMain(const String& path) {                        // never returns
  tft.init(); tft.setRotation(optRot ? 3 : 1); applyBrightness(); tft.fillScreen(0);
  tft.setFont(F_UI); tft.setTextSize(1); tft.setTextColor(C_WHITE, 0); tft.drawString("Loading NES game...", 98, 112);
  initEnc(eN); initEnc(eV);                                          // the two rotary encoders (interrupt decoder)
  bN.begin(PIN_EN_SW, 600); bV.begin(PIN_EV_SW, 600); bB.begin(PIN_BTN, 3000);
  sdSPI.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);
  if (!SD.begin(PIN_SD_CS, sdSPI, 20000000, "/sd", 8)) nesFail("SD card error");
  cfgReady = true;                                                   // volume/brightness changes are saved to /config too
  nesPalInit(); apuInit();
  if (!nesLoad(path)) nesFail(nesErr.c_str());
  stripBuf[0] = (uint16_t*)heap_caps_malloc(256 * 16 * 2, MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
  stripBuf[1] = (uint16_t*)heap_caps_malloc(256 * 16 * 2, MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
  if (!stripBuf[0] || !stripBuf[1]) nesFail("Out of memory");
  nesI2sInit(); hubGameStart(NES_RATE); nesReset();
  tft.fillScreen(0);
  bool skip = false;
  nesPollInput(); padState = nesPadBits(); menuReq = false;
  for (;;) {
    if (menuReq) { menuReq = false; nesMenu(); skip = false; continue; }   // standalone button pressed on its own
    volGain = powf(optVol / 21.0f, 1.5f);
    nSamp = 0;
    uint32_t t0 = micros();
    nesFrame(!skip);                                                 // draw every frame; skip drawing when running late
    uint32_t dt = micros() - t0;
    if (nesTx && nSamp) { size_t w = 0; i2s_channel_write(nesTx, audioBuf, nSamp * 4, &w, 200); }   // blocks = keeps 60 fps pace
    skip = (!skip && dt > 16000);
  }
}
