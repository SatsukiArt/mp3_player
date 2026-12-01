// ============================================================================
//  config_qr : the /config folder on the SD card
//     /config/settings.cfg   all settings, plain text, one key=value per line
//     /config/qr.png         the QR image shown on  Settings > About > page 2
// ============================================================================
static const char* CFG_DIR  = "/config";
static const char* CFG_FILE = "/config/settings.cfg";
static const char* CFG_TMP  = "/config/settings.tmp";

static String calToText(const char* key) {            // touch calibration -> "a,b,c,d,e,f,g,h" (or "" if none)
  uint16_t cd[8];
  if (prefs.getBytes(key, cd, sizeof(cd)) != sizeof(cd)) return String("");
  String t;
  for (int i = 0; i < 8; i++) { if (i) t += ","; t += String((unsigned)cd[i]); }
  return t;
}
static bool textToCal(const String& v, uint16_t* cd) {
  int n = 0, start = 0, len = (int)v.length();
  for (int i = 0; i <= len && n < 8; i++)
    if (i == len || v[i] == ',') { cd[n++] = (uint16_t)v.substring(start, i).toInt(); start = i + 1; }
  return n == 8;
}

// writes every setting to the card (to a temp file first, so a power cut cannot ruin the old file)
static bool cfgSave() {
  if (!cfgReady) return false;
  if (!SD.exists(CFG_DIR)) SD.mkdir(CFG_DIR);
  File f = SD.open(CFG_TMP, FILE_WRITE);
  if (!f) return false;
  f.print("# ESP32 MP3 player settings. One key=value per line. You may edit this file on a PC.\n");
  f.printf("brightness=%d\n", (int)optBright);                 // 5 - 100
  f.printf("volume=%d\n", (int)optVol);                        // 0 - 21
  f.printf("repeat=%d\n", (int)optRep);                        // 0 off, 1 all, 2 one song
  f.printf("shuffle=%d\n", optShuffle ? 1 : 0);
  f.printf("lyrics=%d\n", (int)optLyr);                        // 0 off, 1 Lyric 1, 2 Lyric 2
  f.printf("screen_off_seconds=%d\n", (int)SLEEP_S[optSleep]); // 0, 15, 30, 60 or 300
  f.printf("idle_action=%d\n", (int)optIdleAction);           // 0 off, 1 clock for 10 s then off, 2 robot face stays on
  f.printf("rotate_180=%d\n", (int)optRot);
  f.printf("timezone_hours=%.1f\n", optTz2 / 2.0f);            // for example 7 or 5.5
  f.printf("hidden_files=%d\n", optHidden ? 1 : 0);
  f.printf("mono=%d\n", optMono ? 1 : 0);
  f.printf("gps_time=%d\n", optGpsTime ? 1 : 0);
  f.printf("bluetooth=%d\n", optBt ? 1 : 0);
  f.printf("bluetooth_auto=%d\n", optBtAuto ? 1 : 0);
  f.printf("device_name=%s\n", devName.c_str());
  f.printf("owner=%s\n", devOwner.c_str());
  f.printf("qr_caption=%s\n", qrCaption.c_str());              // text under the QR image
  String c1 = calToText("tcal"), c2 = calToText("tcal3");
  if (c1.length()) f.printf("touch_cal=%s\n", c1.c_str());
  if (c2.length()) f.printf("touch_cal_180=%s\n", c2.c_str());
  f.close();
  SD.remove(CFG_FILE);
  return SD.rename(CFG_TMP, CFG_FILE);
}

// reads the settings file; unknown keys and bad lines are ignored, values are kept in range
static bool cfgLoad() {
  File f = SD.open(CFG_FILE);
  if (!f) return false;
  while (f.available()) {
    String line = f.readStringUntil('\n'); line.trim();
    if (!line.length() || line[0] == '#') continue;
    int eq = line.indexOf('=');
    if (eq <= 0) continue;
    String k = line.substring(0, eq), v = line.substring(eq + 1);
    k.trim(); v.trim(); k.toLowerCase();
    int iv = v.toInt();
    if (k == "brightness") optBright = (uint8_t)constrain(iv, 5, 100);
    else if (k == "volume") optVol = (uint8_t)constrain(iv, 0, 21);
    else if (k == "repeat") optRep = (uint8_t)constrain(iv, 0, 2);
    else if (k == "shuffle") optShuffle = (iv != 0);
    else if (k == "lyrics") optLyr = (uint8_t)constrain(iv, 0, 2);
    else if (k == "screen_off_seconds") { int best = 0; for (int i = 1; i < 5; i++) if (abs((int)SLEEP_S[i] - iv) < abs((int)SLEEP_S[best] - iv)) best = i; optSleep = (uint8_t)best; }
    else if (k == "idle_action") optIdleAction = (uint8_t)constrain(iv, 0, 2);
    else if (k == "rotate_180") optRot = (iv != 0) ? 1 : 0;
    else if (k == "timezone_hours") { int h2 = (int)lroundf(v.toFloat() * 2.0f); optTz2 = (int8_t)constrain(h2, -24, 28); }
    else if (k == "hidden_files") optHidden = (iv != 0);
    else if (k == "mono") optMono = (iv != 0);
    else if (k == "gps_time") optGpsTime = (iv != 0);
    else if (k == "bluetooth") optBt = (iv != 0);
    else if (k == "bluetooth_auto") optBtAuto = (iv != 0);
    else if (k == "device_name") { if (v.length()) devName = v; }
    else if (k == "owner") { if (v.length()) devOwner = v; }
    else if (k == "qr_caption") qrCaption = v;
    else if (k == "touch_cal" || k == "touch_cal_180") {
      uint16_t cd[8];
      if (textToCal(v, cd)) prefs.putBytes(k == "touch_cal" ? "tcal" : "tcal3", cd, sizeof(cd));
    }
  }
  f.close();
  return true;
}

// called once after the SD card is mounted
static void configInit() {
  if (!SD.exists(CFG_DIR)) SD.mkdir(CFG_DIR);        // the folder is created automatically
  cfgReady = true;
  if (cfgLoad()) {                                   // this card already has settings: they win over the chip's copy
    savePrefsNvs();                                  // keep the chip's copy in sync
    applyBrightness(); tft.setRotation(optRot ? 3 : 1); loadTouchCal();
  } else cfgSave();                                  // first time with this card: write the current settings
}

// ---------------------------- QR image (Settings > About > page 2) ----------------------------
static String qrErr;
static LGFX_Sprite* qrSpr = nullptr;
static int qrW = 0, qrH = 0;
static bool qrTried = false, qrOk = false, qrBright = false;

static float qrZoom(int w, int h) {                  // whole-number zoom when it fits (sharp squares), otherwise shrink
  float z = std::min(224.0f / w, 188.0f / h);
  return z >= 1.0f ? floorf(z) : z;
}
static void qrBrightness(bool on) {                  // full backlight while a QR is on screen: easier to scan
  if (on == qrBright) return;
  qrBright = on;
  if (on) tft.setBrightness(255); else applyBrightness();
}
static void qrFree() {
  if (qrSpr) { qrSpr->deleteSprite(); delete qrSpr; qrSpr = nullptr; }
  qrTried = false; qrOk = false; qrErr = "";
  qrBrightness(false);
}
static void qrLoad() {
  qrTried = true; qrOk = false; qrErr = "";
  static const char* names[3] = {"/config/qr.png", "/config/qr.jpg", "/config/qr.jpeg"};
  for (int n = 0; n < 3; n++) {
    if (!SD.exists(names[n])) continue;
    String path = names[n]; int w = 0, h = 0; bool png = (n == 0);
    if (png) {
      uint8_t hd[24]; File f = SD.open(path);
      if (f && f.read(hd, 24) == 24 && hd[1] == 'P') {
        w = ((int)hd[16] << 24) | (hd[17] << 16) | (hd[18] << 8) | hd[19];
        h = ((int)hd[20] << 24) | (hd[21] << 16) | (hd[22] << 8) | hd[23];
      }
      if (f) f.close();
    } else {
      bool prog = false; int orient = 1;
      if (!jpegInfoFile(path, w, h, prog, orient)) { qrErr = "Not a valid JPEG file"; return; }
      if (prog) { qrErr = "Progressive JPEG is not supported"; return; }
    }
    if (w <= 0 || h <= 0 || w > 1500 || h > 1500 || (long)w * h > 700000) { qrErr = "Image too big - use about 180 x 180 px"; return; }
    qrSpr = new LGFX_Sprite(&tft); qrSpr->setColorDepth(16); qrSpr->setPsram(true);
    if (!qrSpr->createSprite(w, h)) { delete qrSpr; qrSpr = nullptr; qrErr = "Out of memory"; return; }
    qrSpr->fillSprite(0xFFFF);                       // white behind transparent PNGs
    bool ok = png ? qrSpr->drawPngFile(SD, path.c_str(), 0, 0) : qrSpr->drawJpgFile(SD, path.c_str(), 0, 0);
    if (!ok) { qrSpr->deleteSprite(); delete qrSpr; qrSpr = nullptr; qrErr = "Cannot read the image (PNG must not be interlaced)"; return; }
    qrW = w; qrH = h; qrSpr->setPivot(w / 2.0f, h / 2.0f); qrOk = true;
    return;
  }
}
static void qrDrawPage() {
  if (!qrTried) qrLoad();
  g.setFont(F_UI); g.setTextSize(1);
  auto ctr = [&](const char* s, int y, uint16_t col) { g.setTextColor(col); g.drawString(s, (320 - g.textWidth(s)) / 2, y); };
  if (qrOk && qrSpr) {
    qrBrightness(true);
    float z = qrZoom(qrW, qrH); int dw = (int)(qrW * z), dh = (int)(qrH * z), cx = 160, cy = 115;
    g.fillRoundRect(cx - dw / 2 - 6, cy - dh / 2 - 6, dw + 12, dh + 12, 5, 0xFFFF);      // white quiet zone around the code
    qrSpr->pushRotateZoom(&g, (float)cx, (float)cy, 0.0f, z, z);
    if (qrCaption.length()) ctr(qrCaption.c_str(), 218, C_WHITE);
  } else {
    qrBrightness(false);
    ctr("No QR image found", 62, C_YEL);
    ctr("Copy your QR image onto the SD card as:", 90, C_WHITE);
    ctr("/config/qr.png   (or qr.jpg)", 106, C_ACC);
    ctr("Best size: about 180 x 180 pixels,", 134, C_DIM);
    ctr("black on white, with a white border.", 146, C_DIM);
    ctr("Then leave this page and open it again.", 162, C_DIM);
    if (qrErr.length()) ctr(qrErr.c_str(), 190, C_RED);
  }
}
