// ============================================================================
//  audio_engine : audio task (core 0), visualizer samples + FFT, ID3 tags,
//                 lyrics, album art, playlist logic, resume-after-sleep
// ============================================================================

// ---------------------------- audio commands ----------------------------
static void sendCmdEx(uint8_t t, int32_t v, const char* p, int32_t v2, uint8_t f) {
  AudioCmd c; c.t = t; c.f = f; c.v = v; c.v2 = v2; c.path[0] = 0;
  if (p) strlcpy(c.path, p, sizeof(c.path));
  xQueueSend(audioQ, &c, 0);
}
static void sendCmd(uint8_t t, int32_t v, const char* p) { sendCmdEx(t, v, p, -1, 0); }

static void audioTask(void*) {
  bool playing = false, isPaused = false, pendPause = false;
  uint32_t t0 = 0, seq = 0, pendT = 0; int32_t pendSeek = -1; AudioCmd c;
  for (;;) {
    while (xQueueReceive(audioQ, &c, 0) == pdTRUE) {
      switch (c.t) {
        case A_PLAY:
          seq = (uint32_t)c.v; gCur = 0; gDur = 0; isPaused = false; t0 = millis();
          pendSeek = c.v2; pendPause = (c.f != 0); pendT = millis();
          playing = audio.connecttoFS(SD, c.path);
          if (!playing) { gEvtSeq = seq; gEvt = 2; }
          break;
        case A_PAUSE: if (playing) { audio.pauseResume(); isPaused = !isPaused; } break;
        case A_PAUSESET: if (playing && ((c.v != 0) != isPaused)) { audio.pauseResume(); isPaused = (c.v != 0); } break;      // the movie player: explicit, so a lost or repeated command cannot flip it the wrong way
        case A_STOP:  audio.stopSong(); playing = false; isPaused = false; pendSeek = -1; pendPause = false; break;
        case A_VOL:   audio.setVolume(c.v); break;
        case A_SEEK:  audio.setAudioPlayPosition((uint16_t)c.v); break;
        case A_MONO:  audioMonoMix = c.v != 0; audio.forceMono(c.v != 0); break;
      }
    }
    audio.loop();
    if (playing) {
      gCur = audio.getAudioCurrentTime(); gDur = audio.getAudioFileDuration(); gSampleRate = audio.getSampleRate();
      if (pendSeek >= 0 || pendPause) {            // "resume at position, paused" support
        if (gDur > 0 || millis() - pendT > 4000) {
          if (pendSeek > 0 && gDur > 0) audio.setAudioPlayPosition((uint16_t)pendSeek);
          if (pendPause) { audio.pauseResume(); isPaused = true; }
          pendSeek = -1; pendPause = false;
        }
      }
      if (!isPaused && !audio.isRunning() && millis() - t0 > 1500) { playing = false; gEvtSeq = seq; gEvt = 1; }
    }
    vTaskDelay(1);
  }
}

// ---------------------------- visualizer ----------------------------
// The audio library calls one of these hooks with the decoded PCM. Only the one
// that matches your library version is used; the others are simply never called.
static void vizPushFrames(const int16_t* s, int frames, int channels) {
  if (frames > 1152) frames = 1152;                              // never read past the end of the library's buffer
  uint32_t h = vizHead;
  if (channels == 2) for (int i = 0; i < frames; i++) { vizRing[h & 2047] = (int16_t)(((int)s[2 * i] + (int)s[2 * i + 1]) / 2); h++; }
  else               for (int i = 0; i < frames; i++) { vizRing[h & 2047] = s[i]; h++; }                  // a mono file: one sample per frame
  vizHead = h; vizLastMs = millis();
}
// This exact signature matches ESP32-audioI2S 3.x Audio.h. The hook runs on
// decoded PCM just before I2S output, so this both mixes the DAC output and
// gives the visualizer real samples. validSamples is frames per channel.
void audio_process_i2s(int16_t* outBuff, uint16_t validSamples, uint8_t bitsPerSample,
                       uint8_t channels, bool* continueI2S) {
  if (continueI2S) *continueI2S = true;                // false would stop the library's I2S output
  vizHook = 1;
  if (!outBuff || !validSamples || (channels != 1 && channels != 2)) return;
  if (bitsPerSample == 16 && channels == 2 && audioMonoMix && validSamples <= 8192)
    monoMixInPlace(outBuff, validSamples);
  vizPushFrames(outBuff, validSamples, channels);
}

// the library reports what it is doing here (opening files, decoder problems...): open the Serial Monitor at 115200 baud
void audio_info(const char* info) { Serial.print("audio: "); Serial.println(info); }

static float hannW[1024], fftRe[1024], fftIm[1024];
static void initViz() { for (int i = 0; i < 1024; i++) hannW[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / 1023.0f); }
static void fft1024() {
  const int N = 1024;
  for (int i = 1, j = 0; i < N; i++) {
    int bit = N >> 1; for (; j & bit; bit >>= 1) j ^= bit; j ^= bit;
    if (i < j) { std::swap(fftRe[i], fftRe[j]); std::swap(fftIm[i], fftIm[j]); }
  }
  for (int len = 2; len <= N; len <<= 1) {
    float ang = -2.0f * (float)M_PI / len, wr = cosf(ang), wi = sinf(ang);
    for (int i = 0; i < N; i += len) {
      float cr = 1, ci = 0;
      for (int k = 0; k < len / 2; k++) {
        int a = i + k, b = i + k + len / 2;
        float tr = fftRe[b] * cr - fftIm[b] * ci, ti = fftRe[b] * ci + fftIm[b] * cr;
        fftRe[b] = fftRe[a] - tr; fftIm[b] = fftIm[a] - ti; fftRe[a] += tr; fftIm[a] += ti;
        float ncr = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = ncr;
      }
    }
  }
}
static void updateViz() {
  uint32_t now = millis();
  bool playing = plActive && !paused && !stoppedEnd;
  bool live = playing && ((int32_t)(now - vizLastMs) < 200);   // signed: the audio core may stamp a newer time
  vizLive = live;
  float target[24];
  if (live) {
    uint32_t head = vizHead;
    for (int i = 0; i < 1024; i++) { fftRe[i] = (float)vizRing[(head - 1024 + i) & 2047] * hannW[i]; fftIm[i] = 0; }
    fft1024();
    uint32_t srU = gSampleRate; float sr = srU > 8000 ? (float)srU : 44100.0f, binW = sr / 1024.0f;
    for (int b = 0; b < 24; b++) {
      float f0 = 40.0f * powf(400.0f, (float)b / 24.0f), f1 = 40.0f * powf(400.0f, (float)(b + 1) / 24.0f);
      int i0 = (int)(f0 / binW), i1 = (int)(f1 / binW);
      if (i0 > 510) i0 = 510; if (i1 <= i0) i1 = i0 + 1; if (i1 > 511) i1 = 511;
      float m = 0;
      for (int k = i0; k < i1; k++) { float a = sqrtf(fftRe[k] * fftRe[k] + fftIm[k] * fftIm[k]); if (a > m) m = a; }
      float amp = m * 4.0f / 1024.0f / 32768.0f;
      float db = 20.0f * log10f(amp + 1e-9f) + b * 0.5f;
      float v = (db + 72.0f) / 58.0f; target[b] = v < 0 ? 0 : (v > 1 ? 1 : v);
    }
  } else if (playing) {                                  // the library gives no samples: an honest level meter, NOT a spectrum
    uint16_t vu = vuLevel(audio);                        // (0 when this library version has no level meter: the bars then stay flat)
    float lvl = (((vu >> 8) + (vu & 0xFF)) / 2.0f) / 127.0f; if (lvl > 1) lvl = 1; lvl = sqrtf(lvl);
    for (int b = 0; b < 24; b++) target[b] = lvl;        // every bar shows the same overall loudness: no invented frequency pattern
  } else { for (int b = 0; b < 24; b++) target[b] = 0; }
  for (int b = 0; b < 24; b++) {
    float cur = vizBar[b];
    cur = target[b] > cur ? cur + (target[b] - cur) * 0.7f : cur - (cur - target[b]) * 0.15f;
    vizBar[b] = cur;
    if (cur >= vizPeak[b]) vizPeak[b] = cur; else vizPeak[b] = std::max(0.0f, vizPeak[b] - 0.012f);
  }
}

// ---------------------------- ID3 / cover ----------------------------
static uint32_t synchsafe(const uint8_t* b) { return ((uint32_t)(b[0] & 0x7F) << 21) | ((uint32_t)(b[1] & 0x7F) << 14) | ((uint32_t)(b[2] & 0x7F) << 7) | (b[3] & 0x7F); }
static uint32_t be32(const uint8_t* b) { return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3]; }
static void appendUtf8(String& s, uint32_t cp) {
  if (cp < 0x80) s += (char)cp;
  else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
  else if (cp < 0x10000) { s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
  else { s += (char)(0xF0 | (cp >> 18)); s += (char)(0x80 | ((cp >> 12) & 0x3F)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
}
// enc: 0 Latin-1, 1 UTF-16 (BOM), 2 UTF-16BE, 3 UTF-8  ->  always returns UTF-8
static String decodeText(const uint8_t* p, size_t n, uint8_t enc) {
  String s; s.reserve(n + 8);
  if (enc == 0) { for (size_t i = 0; i < n; i++) { if (!p[i]) break; appendUtf8(s, p[i]); } }
  else if (enc == 3) {
    size_t i = 0; if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) i = 3;
    for (; i < n; i++) { if (!p[i]) break; s += (char)p[i]; }
  } else {
    bool be = (enc == 2); size_t i = 0;
    if (n >= 2) { if (p[0] == 0xFF && p[1] == 0xFE) { be = false; i = 2; } else if (p[0] == 0xFE && p[1] == 0xFF) { be = true; i = 2; } }
    for (; i + 1 < n; i += 2) {
      uint32_t u = be ? ((p[i] << 8) | p[i + 1]) : ((p[i + 1] << 8) | p[i]);
      if (u == 0) break;
      if (u >= 0xD800 && u < 0xDC00 && i + 3 < n) {
        uint32_t u2 = be ? ((p[i + 2] << 8) | p[i + 3]) : ((p[i + 3] << 8) | p[i + 2]);
        if (u2 >= 0xDC00 && u2 < 0xE000) { u = 0x10000 + ((u - 0xD800) << 10) + (u2 - 0xDC00); i += 2; }
      }
      appendUtf8(s, u);
    }
  }
  return s;
}
static uint8_t* bigAlloc(size_t n) { void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM); if (!p) p = malloc(n); return (uint8_t*)p; }
static size_t deunsync(uint8_t* b, size_t n) {
  size_t w = 0; for (size_t r = 0; r < n; r++) { b[w++] = b[r]; if (b[r] == 0xFF && r + 1 < n && b[r + 1] == 0x00) r++; } return w;
}
static bool jpegSize(const uint8_t* d, size_t n, int& w, int& h, bool& prog) {
  size_t i = 2;
  while (i + 9 < n) {
    if (d[i] != 0xFF) { i++; continue; }
    uint8_t m = d[i + 1];
    if (m == 0xFF) { i++; continue; }
    if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
    uint16_t L = (d[i + 2] << 8) | d[i + 3];
    if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
      h = (d[i + 5] << 8) | d[i + 6]; w = (d[i + 7] << 8) | d[i + 8]; prog = (m == 0xC2); return true;
    }
    i += 2 + L;
  }
  return false;
}
static bool decodeCover(const uint8_t* d, size_t n) {
  cover.fillSprite(RGB(20, 24, 36));
  int w = 0, h = 0;
  if (n > 16 && d[0] == 0xFF && d[1] == 0xD8) {
    bool prog = false;
    if (!jpegSize(d, n, w, h, prog) || prog || w <= 0 || h <= 0 || w > 2000 || h > 2000) return false;
    float s = std::min(96.0f / w, 96.0f / h); int dw = (int)(w * s), dh = (int)(h * s);
    return cover.drawJpg(d, n, (96 - dw) / 2, (96 - dh) / 2, dw, dh, 0, 0, s, s);
  }
  if (n > 24 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') {
    w = be32(d + 16); h = be32(d + 20);
    if (w <= 0 || h <= 0 || w > 1200 || h > 1200) return false;
    float s = std::min(96.0f / w, 96.0f / h); int dw = (int)(w * s), dh = (int)(h * s);
    return cover.drawPng(d, n, (96 - dw) / 2, (96 - dh) / 2, dw, dh, 0, 0, s, s);
  }
  return false;
}
static void readId3(const char* path) {                    // fills trTitle/Artist/Album, cover and lyRaw[0..1]
  File f = SD.open(path); if (!f) return;
  uint8_t h[10];
  if (f.read(h, 10) != 10 || memcmp(h, "ID3", 3) != 0) { f.close(); return; }
  uint8_t ver = h[3], tflags = h[5];
  if (ver < 2 || ver > 4) { f.close(); return; }
  uint32_t end = 10 + synchsafe(h + 6), pos = 10;
  if (tflags & 0x40) { uint8_t eh[4]; if (f.read(eh, 4) == 4) { uint32_t es = (ver == 4) ? synchsafe(eh) : be32(eh); pos = 10 + ((ver == 4) ? es : es + 4); } }
  bool tagUnsync = (tflags & 0x80);
  const int idLen = (ver == 2) ? 3 : 4, hdr = (ver == 2) ? 6 : 10;
  bool gotCover = false;
  while (pos + hdr <= end) {
    uint8_t fh[10]; f.seek(pos);
    if (f.read(fh, hdr) != (size_t)hdr || fh[0] == 0) break;
    char id[5] = {0}; memcpy(id, fh, idLen);
    uint32_t sz = (ver == 2) ? (((uint32_t)fh[3] << 16) | (fh[4] << 8) | fh[5]) : (ver == 3 ? be32(fh + 4) : synchsafe(fh + 4));
    uint16_t fl = (ver >= 3) ? ((fh[8] << 8) | fh[9]) : 0;
    uint32_t dpos = pos + hdr; pos = dpos + sz;
    if (sz == 0) continue;
    if (dpos + sz > end) break;
    bool compressed = (ver == 3 && (fl & 0xC0)) || (ver == 4 && (fl & 0x000C));
    if (compressed) continue;
    uint32_t skip = (ver == 4 && (fl & 0x0001)) ? 4 : 0;
    if (sz <= skip + 1) continue;
    bool unsync = tagUnsync || (ver == 4 && (fl & 0x0002));
    bool isTit = !strcmp(id, "TIT2") || !strcmp(id, "TT2");
    bool isArt = !strcmp(id, "TPE1") || !strcmp(id, "TP1");
    bool isAlb = !strcmp(id, "TALB") || !strcmp(id, "TAL");
    bool isLy  = !strcmp(id, "USLT") || !strcmp(id, "ULT");
    bool isPic = (!strcmp(id, "APIC") || !strcmp(id, "PIC")) && !gotCover;
    if (!(isTit || isArt || isAlb || isLy || isPic)) continue;
    uint32_t cap = isPic ? 3000000 : (isLy ? 200000 : 2048);
    if (sz > cap) continue;
    size_t len = sz - skip;
    uint8_t* b = bigAlloc(len + 2); if (!b) continue;
    f.seek(dpos + skip);
    if (f.read(b, len) != len) { free(b); continue; }
    b[len] = 0; b[len + 1] = 0;
    if (unsync) len = deunsync(b, len);
    if (len > 1) {
      if (isTit) trTitle = decodeText(b + 1, len - 1, b[0]);
      else if (isArt) trArtist = decodeText(b + 1, len - 1, b[0]);
      else if (isAlb) trAlbum = decodeText(b + 1, len - 1, b[0]);
      else if (isLy && len > 5) {
        uint8_t enc = b[0]; size_t d0 = 4, p = 4;                  // enc, 3-byte language, descriptor, text
        bool wide = !(enc == 0 || enc == 3);
        if (!wide) { while (p < len && b[p]) p++; } else { while (p + 1 < len && !(b[p] == 0 && b[p + 1] == 0)) p += 2; }
        String desc = decodeText(b + d0, p - d0, enc);              // e.g. "Japanese" / "Romaji"
        p += wide ? 2 : 1;
        if (p < len && lyCount < 2) {                               // 1st frame = Lyric 1, 2nd frame = Lyric 2
          String text = decodeText(b + p, len - p, enc);
          if (text.length()) {
            char lang[4] = {(char)b[1], (char)b[2], (char)b[3], 0};
            lyRaw[lyCount] = text; lyName[lyCount] = desc.length() ? desc : String(lang); lyCount++;
          }
        }
      } else if (isPic) {
        uint8_t enc = b[0]; size_t p = 1;
        if (ver == 2) p += 3; else { while (p < len && b[p]) p++; p++; }
        p++;                                       // picture type
        if (enc == 0 || enc == 3) { while (p < len && b[p]) p++; p++; }
        else { while (p + 1 < len && !(b[p] == 0 && b[p + 1] == 0)) p += 2; p += 2; }
        if (p < len) { coverOk = decodeCover(b + p, len - p); gotCover = true; }
      }
    }
    free(b);
  }
  f.close();
}

// ---------------------------- lyrics ----------------------------
static const int LY_W = 300;
static void wrapPush(const String& s, int32_t t) {
  if (s.length() == 0) { lyr.push_back({String(""), t, false}); return; }
  String cur = ""; int lastSp = -1; bool first = true; int i = 0, n = s.length();
  while (i < n) {
    int L = u8len((uint8_t)s[i]); if (i + L > n) L = n - i;
    String ch = s.substring(i, i + L);
    if (ch == " ") lastSp = cur.length();
    String test = cur + ch;
    if (cur.length() && g.textWidth(test.c_str()) > LY_W) {
      if (lastSp > 0) {
        lyr.push_back({cur.substring(0, lastSp), t, !first}); first = false;
        cur = cur.substring(lastSp + 1) + ch; lastSp = -1;
      } else { lyr.push_back({cur, t, !first}); first = false; cur = ch; lastSp = -1; }
    } else cur = test;
    i += L;
  }
  if (cur.length()) lyr.push_back({cur, t, !first});
}
static void parseLyrics(const String& raw) {
  lyr.clear(); lySynced = false; lyManual = false; lyManualIdx = 0;
  if (raw.length() == 0) return;
  std::vector<RawLy> rows; int timed = 0; int n = raw.length(), i = 0;
  while (i <= n && rows.size() < 800) {
    int j = i; while (j < n && raw[j] != '\n' && raw[j] != '\r') j++;
    String line = raw.substring(i, j);
    i = j + 1; if (j < n && raw[j] == '\r' && i < n && raw[i] == '\n') i++;
    std::vector<int32_t> ts; int p = 0;
    while (p < (int)line.length() && line[p] == '[') {
      int q = line.indexOf(']', p); if (q < 0) break;
      String tag = line.substring(p + 1, q); int colon = tag.indexOf(':');
      if (colon > 0 && isdigit(tag[0])) {
        ts.push_back((int32_t)(tag.substring(0, colon).toInt() * 60000 + tag.substring(colon + 1).toFloat() * 1000));
        p = q + 1;
      } else { if (ts.empty()) p = -1; break; }
    }
    if (p < 0) continue;                           // [ar:..] [ti:..] metadata lines
    String text = line.substring(p); text.trim();
    if (!ts.empty()) { for (size_t k = 0; k < ts.size(); k++) { rows.push_back({text, ts[k]}); timed++; } }
    else rows.push_back({text, -1});
  }
  if (rows.empty()) return;
  lySynced = (timed > 0 && timed * 2 >= (int)rows.size());
  if (lySynced) {
    int32_t last = 0; for (auto& r : rows) { if (r.t < 0) r.t = last; else last = r.t; }
    std::stable_sort(rows.begin(), rows.end(), [](const RawLy& a, const RawLy& b) { return a.t < b.t; });
  }
  g.setFont(F_NRM);
  while (!rows.empty() && rows.front().s.length() == 0) rows.erase(rows.begin());
  for (auto& r : rows) wrapPush(r.s, r.t);
}
static int lyCurrentIdx() {
  int n = lyr.size(); if (!n) return 0; int idx = 0;
  uint32_t cur = seekPending ? seekTarget : gCur, dur = gDur;
  if (lySynced) {
    uint32_t ms = cur * 1000;
    for (int i = 0; i < n; i++) { if (lyr[i].t <= (int32_t)ms) idx = i; else break; }
    while (idx > 0 && lyr[idx].cont) idx--;
  } else if (dur > 0) {
    idx = (int)((uint64_t)cur * (n - 1) / dur);
  }
  return idx;
}
// shows the lyric chosen in Settings / on the player (0 = off, 1 = Lyric 1, 2 = Lyric 2)
static void applyLyricChoice() {
  String raw = (optLyr == 1) ? lyRaw[0] : (optLyr == 2) ? lyRaw[1] : String("");
  parseLyrics(raw);                                                // empty text => lyrics list cleared => visualizer is shown
}
static void loadMeta(const String& path) {
  trTitle = ""; trArtist = ""; trAlbum = ""; coverOk = false; cover.fillSprite(RGB(20, 24, 36));
  lyCount = 0; lyRaw[0] = ""; lyRaw[1] = ""; lyName[0] = ""; lyName[1] = "";
  String low = path; low.toLowerCase();
  if (low.endsWith(".mp3")) readId3(path.c_str());                 // lyrics embedded inside the file
  if (lyCount == 0) {                                              // fallback: a sidecar .lrc next to the song
    String lrc = stripExt(path) + ".lrc";
    if (SD.exists(lrc)) {
      File f = SD.open(lrc);
      if (f && f.size() < 100000) { String t; t.reserve(f.size() + 1); while (f.available()) t += (char)f.read(); lyRaw[0] = t; lyName[0] = "LRC"; lyCount = 1; }
      if (f) f.close();
    }
  }
  if (trTitle.length() == 0) trTitle = stripExt(baseName(path));
  applyLyricChoice();
}

// ---------------------------- playlist ----------------------------
// ---- shuffle: every song once per "round"; nothing repeats until all the others have played ----
static std::vector<uint8_t> playedFlag;                 // 1 = already played in the current round
static void resetRound() { playedFlag.assign(playlist.size(), 0); }
static void markPlayed(int idx) { if (idx >= 0 && idx < (int)playedFlag.size()) playedFlag[idx] = 1; }
static void shuffleVec(std::vector<uint16_t>& v) {
  for (int i = (int)v.size() - 1; i > 0; i--) { int j = esp_random() % (i + 1); std::swap(v[i], v[j]); }
}
// Shuffle ON : the current song first, then every song NOT played yet this round (random order),
//              and only after those the songs that were already played.
// Shuffle OFF: normal order, continuing from the current song.
static void rebuildOrder(int curIdx) {
  int n = playlist.size(); order.resize(n);
  if ((int)playedFlag.size() != n) playedFlag.assign(n, 0);
  if (optShuffle && n > 1) {
    std::vector<uint16_t> fresh, used;
    for (int i = 0; i < n; i++) { if (i == curIdx) continue; if (playedFlag[i]) used.push_back((uint16_t)i); else fresh.push_back((uint16_t)i); }
    shuffleVec(fresh); shuffleVec(used);
    int k = 0; order[k++] = (uint16_t)curIdx;
    for (size_t i = 0; i < fresh.size(); i++) order[k++] = fresh[i];
    for (size_t i = 0; i < used.size(); i++) order[k++] = used[i];
    ordPos = 0;
  } else {
    for (int i = 0; i < n; i++) order[i] = (uint16_t)i;
    ordPos = curIdx;
  }
}
// everything has been played: start a new round, but never begin with the song that just ended
static void newShuffleRound(int lastIdx) {
  int n = playlist.size(); if (n < 1) return;
  resetRound();
  rebuildOrder((int)(esp_random() % n));
  if (n > 1 && order[0] == lastIdx) { int j = 1 + (int)(esp_random() % (n - 1)); std::swap(order[0], order[j]); }
}
static void startTrackAtEx(int pos, int32_t startSec, bool startPaused) {
  if (order.empty()) return;
  ordPos = pos; curPath = playlist[order[ordPos]]; markPlayed(order[ordPos]);
  trackSeq++; paused = startPaused; stoppedEnd = false; trackT0 = millis(); seekPending = false; lastTrackChangeMs = millis();
  sendCmdEx(A_PLAY, (int32_t)trackSeq, curPath.c_str(), startSec, startPaused ? 1 : 0);
  loadMeta(curPath); dirty = true;
}
static void startTrackAt(int pos) { startTrackAtEx(pos, -1, false); }
static void startPlaylist(int startIdx, const String& name) {
  plName = name; failCount = 0; plActive = true;
  resetRound(); rebuildOrder(startIdx); startTrackAt(ordPos);
  screen = S_PLAYER; focus = 4;
}
static void nextTrack(bool autoAdv) {
  int n = order.size(); if (!n) return;
  if (autoAdv && optRep == 2) { startTrackAt(ordPos); return; }
  int np = ordPos + 1;
  if (np >= n) {
    if (optRep == 1 || !autoAdv) { if (optShuffle) newShuffleRound(order[ordPos]); np = 0; }
    else { sendCmd(A_STOP, 0, nullptr); stoppedEnd = true; paused = true; dirty = true; return; }
  }
  startTrackAt(np);
}
static void prevTrack() {
  int n = order.size(); if (!n) return;
  uint32_t cur = gCur;
  if (cur > 3 && !stoppedEnd) { startTrackAt(ordPos); return; }
  startTrackAt(ordPos > 0 ? ordPos - 1 : n - 1);
}
static void togglePause() {
  if (!plActive) return;
  if (stoppedEnd) { startTrackAt(0); return; }
  sendCmd(A_PAUSE, 0, nullptr); paused = !paused; dirty = true;
}
static void clearPlaylist() {
  sendCmd(A_STOP, 0, nullptr); plActive = false; playlist.clear(); order.clear(); playedFlag.clear();
  paused = false; stoppedEnd = false; lyr.clear(); coverOk = false;
  if (screen == S_PLAYER) screen = S_BROWSER;
}
static void setVolume(int v) {
  optVol = constrain(v, 0, 21); sendCmd(A_VOL, optVol, nullptr);
  toastMsg("VOL " + String(optVol) + "/21", 800); prefsDirtyAt = millis();
}

// ---------------------------- sleep / resume ----------------------------
static void saveResume() {
  prefs.putString("rs_dir", curDir);
  if (plActive && !stoppedEnd && plSrcDir.length()) {
    uint32_t pos = gCur;
    prefs.putBool("rs_ok", true); prefs.putString("rs_src", plSrcDir); prefs.putBool("rs_rec", plSrcRec);
    prefs.putString("rs_trk", curPath); prefs.putUInt("rs_pos", pos);
  } else prefs.putBool("rs_ok", false);
}
static void restoreResume(bool woke) {
  if (!woke) return;                               // a normal power-on starts in the file manager
  String dir = prefs.getString("rs_dir", "/");
  if (dir.length() && SD.exists(dir)) curDir = dir;
  if (!prefs.getBool("rs_ok", false)) return;
  prefs.putBool("rs_ok", false);
  String src = prefs.getString("rs_src", ""), trk = prefs.getString("rs_trk", "");
  bool rec = prefs.getBool("rs_rec", false); uint32_t pos = prefs.getUInt("rs_pos", 0);
  if (!src.length() || !trk.length() || !SD.exists(trk)) return;
  playlist.clear(); collectDir(src, rec, 0);
  int idx = -1; for (size_t i = 0; i < playlist.size(); i++) if (playlist[i] == trk) { idx = (int)i; break; }
  if (idx < 0) return;
  plSrcDir = src; plSrcRec = rec; plName = baseName(src) + (rec ? " (all)" : ""); failCount = 0; plActive = true;
  resetRound(); rebuildOrder(idx);
  startTrackAtEx(ordPos, (int32_t)pos, true);      // resumes at the saved position, paused
}
