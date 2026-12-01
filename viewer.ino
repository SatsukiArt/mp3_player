// ============================================================================
//  viewer : JPG / JPEG / PNG / GIF viewer with touch pan and encoder zoom
//           (own small GIF decoder, animated GIFs supported)
// ============================================================================

struct GifPlayer {
  uint8_t* data; size_t len, pos0, pos;
  int w, h, frames, pdisp, px, py, pw, ph; uint32_t delayMs;
  uint16_t* canvas; uint16_t gct[256]; int gctN; bool animated;
};
static GifPlayer GP;
static uint32_t gifNextAt = 0;
// LZW tables (static: too big for the stack)
static uint16_t lzwPrefix[4096]; static uint8_t lzwSuffix[4096]; static uint8_t lzwStack[4100];

static void gifFree() {
  if (GP.data) { free(GP.data); GP.data = nullptr; }
  if (GP.canvas) { free(GP.canvas); GP.canvas = nullptr; }
  GP.animated = false;
}
static inline int rd16(const uint8_t* p) { return p[0] | (p[1] << 8); }

// decodes the next frame into GP.canvas. returns false at the end of the file
static bool gifNextFrame() {
  uint8_t* d = GP.data; size_t n = GP.len; int transIdx = -1, disposal = 0; uint32_t delayMs = 100;
  if (GP.pdisp == 2 && GP.pw > 0) {                        // previous frame wants its area cleared
    for (int yy = 0; yy < GP.ph; yy++) for (int xx = 0; xx < GP.pw; xx++) {
      int X = GP.px + xx, Y = GP.py + yy; if (X < GP.w && Y < GP.h) GP.canvas[Y * GP.w + X] = 0;
    }
  }
  while (GP.pos < n) {
    uint8_t b = d[GP.pos++];
    if (b == 0x21) {                                       // extension
      if (GP.pos >= n) return false;
      uint8_t label = d[GP.pos++];
      if (label == 0xF9 && GP.pos + 5 <= n) {              // graphic control extension
        uint8_t fl = d[GP.pos + 1]; delayMs = rd16(d + GP.pos + 2) * 10;
        transIdx = (fl & 1) ? d[GP.pos + 4] : -1; disposal = (fl >> 2) & 7;
      }
      while (GP.pos < n) { uint8_t sz = d[GP.pos++]; if (!sz) break; GP.pos += sz; }
    } else if (b == 0x2C) {                                // image descriptor
      if (GP.pos + 9 > n) return false;
      int fx = rd16(d + GP.pos), fy = rd16(d + GP.pos + 2), fw = rd16(d + GP.pos + 4), fh = rd16(d + GP.pos + 6);
      uint8_t fl = d[GP.pos + 8]; GP.pos += 9;
      uint16_t pal[256]; memcpy(pal, GP.gct, sizeof(pal));
      if (fl & 0x80) {
        int ln = 1 << ((fl & 7) + 1);
        for (int i = 0; i < ln && GP.pos + 3 <= n; i++) { pal[i] = RGB(d[GP.pos], d[GP.pos + 1], d[GP.pos + 2]); GP.pos += 3; }
      }
      bool interlace = (fl & 0x40) != 0;
      if (GP.pos >= n) return false;
      int minCode = d[GP.pos++]; if (minCode < 2 || minCode > 8) return false;

      size_t bp = GP.pos; int blkLeft = 0;
      int clearC = 1 << minCode, eoi = clearC + 1, nextC = clearC + 2, codeSize = minCode + 1, codeMask = (1 << codeSize) - 1;
      uint32_t bitBuf = 0; int bitCnt = 0, old = -1, first = 0;
      int px = 0, row = 0, pass = 0; bool done = false;
      static const int stepT[4] = {8, 8, 4, 2}, startT[4] = {0, 4, 2, 1};

      while (!done) {
        while (bitCnt < codeSize) {
          if (blkLeft == 0) { if (bp >= n) { done = true; break; } blkLeft = d[bp++]; if (blkLeft == 0) { done = true; break; } }
          if (bp >= n) { done = true; break; }
          bitBuf |= (uint32_t)d[bp++] << bitCnt; bitCnt += 8; blkLeft--;
        }
        if (done) break;
        int code = bitBuf & codeMask; bitBuf >>= codeSize; bitCnt -= codeSize;
        if (code == clearC) { codeSize = minCode + 1; codeMask = (1 << codeSize) - 1; nextC = clearC + 2; old = -1; continue; }
        if (code == eoi) break;
        int sp = 0, cur = code;
        if (old == -1) { lzwStack[sp++] = (uint8_t)code; old = code; first = code; }
        else {
          if (code >= nextC) { lzwStack[sp++] = (uint8_t)first; cur = old; }
          while (cur >= clearC && sp < 4090) { lzwStack[sp++] = lzwSuffix[cur]; cur = lzwPrefix[cur]; }
          first = cur; lzwStack[sp++] = (uint8_t)cur;
          if (nextC < 4096) {
            lzwPrefix[nextC] = (uint16_t)old; lzwSuffix[nextC] = (uint8_t)first; nextC++;
            if (nextC > codeMask && codeSize < 12) { codeSize++; codeMask = (1 << codeSize) - 1; }
          }
          old = code;
        }
        while (sp > 0) {                                   // output pixels (stack is reversed)
          uint8_t idx = lzwStack[--sp];
          if (row < fh) {
            int X = fx + px, Y = fy + row;
            if (X < GP.w && Y < GP.h && !(transIdx >= 0 && idx == transIdx)) GP.canvas[Y * GP.w + X] = pal[idx];
          }
          if (++px >= fw) {
            px = 0;
            if (interlace) { row += stepT[pass]; if (row >= fh) { pass++; row = pass < 4 ? startT[pass] : fh; } }
            else row++;
          }
        }
      }
      while (true) {                                       // skip remaining sub-blocks
        if (blkLeft > 0) { bp += blkLeft; blkLeft = 0; }
        if (bp >= n) break;
        uint8_t sz = d[bp++]; if (!sz) break; bp += sz;
      }
      GP.pos = bp;
      GP.pdisp = disposal; GP.px = fx; GP.py = fy; GP.pw = fw; GP.ph = fh; GP.delayMs = delayMs;
      if (GP.frames < 2) GP.frames++;
      return true;
    } else if (b == 0x3B) return false;                    // trailer
  }
  return false;
}
static bool gifOpen(const String& path) {
  gifFree();
  File f = SD.open(path); if (!f) return false;
  size_t n = f.size(); if (n < 20 || n > 6 * 1024 * 1024) { f.close(); return false; }
  GP.data = bigAlloc(n); if (!GP.data) { f.close(); return false; }
  size_t r = f.read(GP.data, n); f.close();
  if (r != n || memcmp(GP.data, "GIF8", 4) != 0) { gifFree(); return false; }
  uint8_t* d = GP.data; GP.len = n;
  GP.w = rd16(d + 6); GP.h = rd16(d + 8);
  if (GP.w <= 0 || GP.h <= 0 || (long)GP.w * GP.h > MAXPIX / 2) { gifFree(); return false; }
  uint8_t fl = d[10]; size_t p = 13; GP.gctN = 0; memset(GP.gct, 0, sizeof(GP.gct));
  if (fl & 0x80) {
    GP.gctN = 1 << ((fl & 7) + 1);
    for (int i = 0; i < GP.gctN && p + 3 <= n; i++) { GP.gct[i] = RGB(d[p], d[p + 1], d[p + 2]); p += 3; }
  }
  GP.pos0 = GP.pos = p; GP.frames = 0; GP.pdisp = 0; GP.pw = 0; GP.animated = true;
  GP.canvas = (uint16_t*)bigAlloc((size_t)GP.w * GP.h * 2);
  if (!GP.canvas) { gifFree(); return false; }
  memset(GP.canvas, 0, (size_t)GP.w * GP.h * 2);
  img.setColorDepth(16); img.setPsram(true);
  if (!img.createSprite(GP.w, GP.h)) { gifFree(); return false; }
  if (!gifNextFrame()) { img.deleteSprite(); gifFree(); return false; }
  img.pushImage(0, 0, GP.w, GP.h, GP.canvas);
  imgW = GP.w; imgH = GP.h; gifNextAt = millis() + std::max<uint32_t>(GP.delayMs, 40);
  return true;
}

// ---------------------------- JPEG header (size, progressive, EXIF orientation) ----------------------------
static bool jpegInfoFile(const String& path, int& w, int& h, bool& prog, int& orient) {
  File f = SD.open(path); if (!f) return false;
  uint8_t b[4];
  if (f.read(b, 2) != 2 || b[0] != 0xFF || b[1] != 0xD8) { f.close(); return false; }
  orient = 1; uint32_t pos = 2; bool ok = false;
  for (int guard = 0; guard < 64; guard++) {
    f.seek(pos); if (f.read(b, 4) != 4) break;
    if (b[0] != 0xFF) { pos++; continue; }
    uint8_t m = b[1];
    if (m == 0xFF) { pos++; continue; }
    if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { pos += 2; continue; }
    uint16_t L = (b[2] << 8) | b[3];
    if (m == 0xE1 && L >= 16) {                                   // EXIF
      uint8_t ex[256]; size_t el = std::min<size_t>((size_t)L - 2, sizeof(ex));
      if (f.read(ex, el) == el && el >= 20 && memcmp(ex, "Exif\0\0", 6) == 0) {
        bool le = (ex[6] == 'I');
        auto r16 = [&](int o) -> int { return le ? (ex[o] | (ex[o + 1] << 8)) : ((ex[o] << 8) | ex[o + 1]); };
        uint32_t ifd = le ? (ex[10] | (ex[11] << 8) | (ex[12] << 16) | ((uint32_t)ex[13] << 24))
                          : (((uint32_t)ex[10] << 24) | (ex[11] << 16) | (ex[12] << 8) | ex[13]);
        int o = 6 + (int)ifd;
        if (o + 2 <= (int)el) {
          int cnt = r16(o); o += 2;
          for (int i = 0; i < cnt && o + 12 <= (int)el; i++, o += 12) if (r16(o) == 0x0112) { orient = r16(o + 8); break; }
        }
      }
    }
    if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
      uint8_t s[5]; f.seek(pos + 4); if (f.read(s, 5) != 5) break;
      h = (s[1] << 8) | s[2]; w = (s[3] << 8) | s[4]; prog = (m == 0xC2); ok = true; break;
    }
    if (m == 0xDA) break;
    pos += 2 + L;
  }
  f.close(); return ok;
}

// ---------------------------- viewer core ----------------------------
static void freeImage() {
  img.deleteSprite(); gifFree(); imgOk = false; imgIsGif = false;
}
static void fitImage() {
  float dw = (imgAngle == 90 || imgAngle == 270) ? (float)imgH : (float)imgW;
  float dh = (imgAngle == 90 || imgAngle == 270) ? (float)imgW : (float)imgH;
  vwFit = std::min(320.0f / dw, 226.0f / dh); if (vwFit > 4.0f) vwFit = 4.0f;
  vwZoom = vwFit; vwPanX = 0; vwPanY = 0;
}
static void loadImage(const String& path) {
  freeImage(); imgErr = ""; imgAngle = 0; vwPanX = vwPanY = 0;
  drawBusy("Loading image...");
  String low = path; low.toLowerCase();
  if (low.endsWith(".gif")) {
    imgIsGif = true;
    imgOk = gifOpen(path);
    if (!imgOk) { imgIsGif = false; imgErr = "GIF too large or invalid"; }
  } else if (low.endsWith(".jpg") || low.endsWith(".jpeg")) {
    int w = 0, h = 0, orient = 1; bool prog = false;
    if (!jpegInfoFile(path, w, h, prog, orient)) imgErr = "Not a valid JPEG";
    else if (prog) imgErr = "Progressive JPEG not supported";
    else {
      float s = 1.0f; if ((long)w * h > MAXPIX) s = sqrtf((float)MAXPIX / ((float)w * (float)h));
      int dw = std::max(1, (int)(w * s)), dh = std::max(1, (int)(h * s));
      img.setColorDepth(16); img.setPsram(true);
      if (!img.createSprite(dw, dh)) imgErr = "Out of memory";
      else {
        img.fillSprite(0);
        imgOk = img.drawJpgFile(SD, path.c_str(), 0, 0, dw, dh, 0, 0, s, s);
        if (!imgOk) { img.deleteSprite(); imgErr = "JPEG decode failed"; }
        else { imgW = dw; imgH = dh; imgAngle = (orient == 3) ? 180 : (orient == 6) ? 90 : (orient == 8) ? 270 : 0; }
      }
    }
  } else if (low.endsWith(".png")) {
    uint8_t hd[24]; int w = 0, h = 0;
    File f = SD.open(path);
    if (f && f.read(hd, 24) == 24 && hd[1] == 'P') { w = ((int)hd[16] << 24) | (hd[17] << 16) | (hd[18] << 8) | hd[19]; h = ((int)hd[20] << 24) | (hd[21] << 16) | (hd[22] << 8) | hd[23]; }
    if (f) f.close();
    if (w <= 0 || h <= 0 || w > 8000 || h > 8000) imgErr = "Not a valid PNG";
    else {
      float s = 1.0f; if ((long)w * h > MAXPIX) s = sqrtf((float)MAXPIX / ((float)w * (float)h));
      int dw = std::max(1, (int)(w * s)), dh = std::max(1, (int)(h * s));
      img.setColorDepth(16); img.setPsram(true);
      if (!img.createSprite(dw, dh)) imgErr = "Out of memory";
      else {
        img.fillSprite(0);
        imgOk = img.drawPngFile(SD, path.c_str(), 0, 0, dw, dh, 0, 0, s, s);
        if (!imgOk) { img.deleteSprite(); imgErr = "PNG decode failed"; }
        else { imgW = dw; imgH = dh; }
      }
    }
  } else imgErr = "Unsupported format";
  if (imgOk) { img.setPivot(imgW / 2.0f, imgH / 2.0f); fitImage(); }
  vwInfoUntil = millis() + 2500; dirty = true;
}
static void viewerNavigate(int d) {
  int n = imgList.size(); if (n < 2) return;
  imgIdx = ((imgIdx + d) % n + n) % n;
  loadImage(imgList[imgIdx]);
}
static void viewerZoom(int d) {
  if (!imgOk) return;
  vwZoom *= powf(1.15f, (float)d);
  if (vwZoom < vwFit * 0.3f) vwZoom = vwFit * 0.3f;
  if (vwZoom > vwFit * 16.0f) vwZoom = vwFit * 16.0f;
  vwInfoUntil = millis() + 1500; dirty = true;
}
static void viewerTick() {
  if (!imgOk || !imgIsGif || !GP.animated || millis() < gifNextAt) return;
  if (!gifNextFrame()) {                                           // end of file: loop
    if (GP.frames <= 1) { GP.animated = false; return; }
    GP.pos = GP.pos0; GP.pdisp = 0; GP.pw = 0; memset(GP.canvas, 0, (size_t)GP.w * GP.h * 2);
    if (!gifNextFrame()) { GP.animated = false; return; }
  }
  img.pushImage(0, 0, GP.w, GP.h, GP.canvas);
  gifNextAt = millis() + std::max<uint32_t>(GP.delayMs, 40); dirty = true;
}
static void drawViewer() {
  g.fillScreen(0x0000);
  if (imgOk) {
    img.pushRotateZoom(&g, 160.0f + vwPanX, 127.0f + vwPanY, (float)imgAngle, vwZoom, vwZoom);
  } else {
    g.setFont(F_UI); g.setTextColor(C_RED);
    String m = imgErr.length() ? imgErr : String("Cannot open image");
    g.drawString(m.c_str(), (320 - g.textWidth(m.c_str())) / 2, 120);
  }
  drawTopBar("IMAGE");
  if (millis() < vwInfoUntil || !imgOk) {                          // caption
    g.fillRect(0, 222, 320, 18, RGB(10, 12, 20));
    g.setFont(F_NRM); g.setTextColor(C_WHITE);
    String cap = baseName(imgList.empty() ? String("") : imgList[imgIdx]);
    g.drawString(fitText(cap, 210).c_str(), 4, 225);
    g.setFont(F_UI); g.setTextColor(C_ACC);
    char st[32]; snprintf(st, sizeof(st), "%d/%d  %d%%", imgIdx + 1, (int)imgList.size(), (int)(vwZoom / (vwFit > 0 ? vwFit : 1) * 100));
    g.drawString(st, 316 - g.textWidth(st), 228);
    animNeeded = true;
  }
  if (imgOk && imgIsGif && GP.animated) animNeeded = true;
}
