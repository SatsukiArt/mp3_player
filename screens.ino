// ============================================================================
//  screens : everything that draws into the 320x240 back buffer `g`
// ============================================================================

static uint16_t shade(uint8_t r, uint8_t gg, uint8_t b, float f) {
  if (f < 0) f = 0; if (f > 1) f = 1;
  return RGB((uint8_t)(r * f), (uint8_t)(gg * f), (uint8_t)(b * f));
}
// Avoid measuring/drawing unbounded ID3 and filename strings every screen
// refresh. Cut only at a UTF-8 character boundary and mark the shortened tail.
static String displayText(const String& s) {
  const size_t maxBytes = 192;
  if (s.length() <= maxBytes) return s;
  size_t cut = maxBytes - 3;
  while (cut > 0 && (((uint8_t)s[cut] & 0xC0) == 0x80)) --cut;
  String out = s.substring(0, cut); out += "..."; return out;
}
static String fitText(const String& s, int maxW) {
  String t = displayText(s);
  if (g.textWidth(t.c_str()) <= maxW) return t;
  while (t.length() > 1) {
    int i = t.length() - 1; while (i > 0 && (t[i] & 0xC0) == 0x80) i--;
    t.remove(i);
    String u = t + "..."; if (g.textWidth(u.c_str()) <= maxW) return u;
  }
  return t;
}
static void marquee(const String& s, int x, int y, int w, uint16_t col, uint32_t t0) {
  g.setTextColor(col);
  String shown = displayText(s);
  int tw = g.textWidth(shown.c_str());
  if (tw <= w) { g.drawString(shown.c_str(), x, y); return; }
  animNeeded = true;
  uint32_t el = millis() - t0; int cyc = tw + 40, off = 0;
  if (el > 1200) off = ((el - 1200) / 22) % cyc;
  g.setClipRect(x, y - 1, w, g.fontHeight() + 2);
  g.drawString(shown.c_str(), x - off, y);
  g.drawString(shown.c_str(), x - off + cyc, y);
  g.clearClipRect();
}

// ---------------------------- top bar: time, date, title, REC, battery ----------------------------
static void drawTopBar(const char* title) {
  g.fillRect(0, 0, 320, 14, C_BAR);
  g.setFont(F_UI); g.setTextSize(1);
  g.setTextColor(C_WHITE); g.drawString(timeStr().c_str(), 4, 3);
  g.setTextColor(C_DIM);   g.drawString(dateStr().c_str(), 38, 3);
  g.setTextColor(C_ACC);   g.drawString(title, (320 - g.textWidth(title)) / 2, 3);
  if (recOn && ((millis() / 500) & 1)) { g.setTextColor(C_RED); g.drawString("REC", 214, 3); }
  uint16_t bc = battPct > 40 ? C_GRN : (battPct > 15 ? C_YEL : C_RED);
  g.drawRect(262, 3, 20, 8, C_DIM); g.fillRect(282, 5, 2, 4, C_DIM);
  int fw = (16 * battPct) / 100; if (fw > 0) g.fillRect(264, 5, fw, 4, bc);
  char pb[8]; snprintf(pb, sizeof(pb), "%d%%", battPct);
  g.setTextColor(bc); g.drawString(pb, 316 - g.textWidth(pb), 3);
}

// ---------------------------- file browser ----------------------------
static void drawMiniPlayer() {
  if (!plActive) return;
  g.fillRect(0, 220, 320, 20, C_BAR);
  g.setFont(F_NRM);
  marquee(String((paused || stoppedEnd) ? "|| " : "> ") + trTitle, 6, 224, 250, C_ACC, trackT0);
  g.setFont(F_UI); g.setTextColor(C_DIM);
  uint32_t cur = gCur, dur = gDur;
  String t = fmtTime(cur); g.drawString(t.c_str(), 314 - g.textWidth(t.c_str()), 227);
  if (dur > 0) g.fillRect(0, 238, (int)(320ULL * std::min<uint32_t>(cur, dur) / dur), 2, C_ACC);
}
static void drawBrowser() {
  g.fillScreen(C_BG);
  g.fillRect(0, LIST_CY - 13, 320, 26, C_BAND);                   // fixed highlight band
  g.fillRect(0, LIST_CY - 13, 3, 26, C_ACC);
  int n = items.size();
  int lo = std::max(0, (int)floorf(scrollPos) - 5), hi = std::min(n - 1, (int)ceilf(scrollPos) + 5);
  for (int i = lo; i <= hi; i++) {
    float d = fabsf(i - scrollPos);
    float yc = LIST_CY + (i - scrollPos) * ROW_H;
    bool sel = (i == selIdx);
    float f = d <= 1 ? 1.0f - 0.38f * d : std::max(0.16f, 0.62f - 0.14f * (d - 1));   // darker when far
    Entry& e = items[i];
    uint8_t r = 235, gg = 240, b = 250;
    if (e.name == "..") { r = 150; gg = 200; b = 255; }
    else if (e.dir) { r = 255; gg = 205; b = 90; }
    else if (e.img) { r = 140; gg = 230; b = 160; }
    else if (isNesName(e.name)) { r = 255; gg = 140; b = 220; }
    else if (isGbName(e.name)) { r = 170; gg = 235; b = 120; }
    else if (isVideoName(e.name)) { r = 110; gg = 200; b = 255; }
    uint16_t col = shade(r, gg, b, f);
    g.setFont(sel ? F_SEL : F_NRM);                               // selected = bigger, others smaller
    String label = (e.name == "..") ? String("../") : (e.dir ? e.name + "/" : e.name);
    int y = (int)yc - g.fontHeight() / 2;
    if (sel) marquee(label, 14, y, 296, col, selSince);
    else { g.setTextColor(col); g.drawString(fitText(label, 296).c_str(), 14, y); }
  }
  int off = (curDir != "/") ? 1 : 0;
  if ((int)items.size() - off <= 0) { g.setFont(F_UI); g.setTextColor(C_DIM); g.drawString("(no folders / music / images here)", 60, 150); }
  g.fillRect(0, 14, 320, 12, C_BG);
  g.setFont(F_UI); g.setTextColor(C_DIM);
  String p = curDir; if (p.length() > 40) p = "..." + p.substring(p.length() - 37);
  g.drawString(p.c_str(), 4, 17);
  char cnt[16]; snprintf(cnt, sizeof(cnt), "%d/%d", std::max(0, selIdx - off + 1), (int)items.size() - off);
  g.drawString(cnt, 316 - g.textWidth(cnt), 17);
  drawTopBar("FILES");
  drawMiniPlayer();
}

// ---------------------------- player ----------------------------
static void drawNoteIcon(int x, int y) {
  g.fillRoundRect(x, y, 96, 96, 6, RGB(30, 36, 54));
  uint16_t c = RGB(120, 170, 230);
  g.fillEllipse(x + 36, y + 68, 10, 7, c); g.fillEllipse(x + 66, y + 62, 10, 7, c);
  g.fillRect(x + 44, y + 26, 4, 43, c);     g.fillRect(x + 74, y + 18, 4, 45, c);
  for (int k = 0; k < 6; k++) g.drawLine(x + 44, y + 26 + k, x + 78, y + 18 + k, c);
}
static void drawSlot(int i, const char* label, bool active) {
  int x = 2 + i * 45, y = 212, w = 42, h = 20; bool foc = (focus == i);
  g.setFont(F_UI);
  if (foc) { g.fillRoundRect(x, y, w, h, 3, C_ACC); g.setTextColor(C_BG); }
  else { g.drawRoundRect(x, y, w, h, 3, C_DARK); g.setTextColor(active ? C_ACC : C_DIM); }
  g.drawString(label, x + (w - g.textWidth(label)) / 2, y + 6);
}
static void drawVisualizer() {                                    // shown when the track has no lyrics
  int x0 = 8, y0 = 120, w = 304, h = 70, bw = 10;
  float gap = (float)(w - 24 * bw) / 23.0f;
  g.drawFastHLine(x0, y0 + h, w, C_DARK);
  for (int i = 0; i < 24; i++) {
    int x = x0 + (int)(i * (bw + gap)), bh = (int)(vizBar[i] * h);
    int s1 = std::min(bh, (int)(0.60f * h)), s2 = std::min(bh, (int)(0.85f * h));
    if (s1 > 0) g.fillRect(x, y0 + h - s1, bw, s1, C_ACC);
    if (s2 > s1) g.fillRect(x, y0 + h - s2, bw, s2 - s1, C_YEL);
    if (bh > s2) g.fillRect(x, y0 + h - bh, bw, bh - s2, C_RED);
    int py = y0 + h - (int)(vizPeak[i] * h) - 3; if (py < y0) py = y0;
    g.fillRect(x, py, bw, 2, C_WHITE);
  }
  if (plActive && !paused && !stoppedEnd) {
    animNeeded = true;
    char tag[8]; if (vizLive) snprintf(tag, sizeof(tag), "FFT%d", (int)vizHook); else strcpy(tag, "LVL");   // FFTn = real spectrum (n = which library hook delivers it), LVL = overall level only
    g.setFont(F_UI); g.setTextColor(vizLive ? C_DIM : C_YEL); g.drawString(tag, 314 - g.textWidth(tag), 108);
  }
}
static void drawPlayer() {
  g.fillScreen(C_BG);
  if (coverOk) cover.pushSprite(&g, 8, 20); else drawNoteIcon(8, 20);
  g.setFont(F_SEL); marquee(trTitle, 114, 20, 198, C_WHITE, trackT0);
  g.setFont(F_NRM);
  g.setTextColor(C_ACC); g.drawString(fitText(trArtist.length() ? trArtist : String("Unknown artist"), 198).c_str(), 114, 42);
  g.setTextColor(C_DIM); g.drawString(fitText(trAlbum.length() ? trAlbum : String("-"), 198).c_str(), 114, 58);
  g.setTextColor(shade(255, 205, 90, 0.8f)); g.drawString(fitText("/" + plName, 198).c_str(), 114, 78);
  g.setFont(F_UI); g.setTextColor(C_DIM);
  char info[48]; snprintf(info, sizeof(info), "TRK %d/%d   VOL %d/21", ordPos + 1, (int)order.size(), optVol);
  g.drawString(info, 114, 98);
  String flags = String(optShuffle ? "SHUF " : "") + (optRep == 1 ? "RPT-ALL " : (optRep == 2 ? "LOOP-1 " : ""));
  g.setTextColor(C_ACC); g.drawString(flags.c_str(), 114, 108);
  // lyrics or visualizer
  int n = lyr.size();
  if (n == 0) drawVisualizer();
  else {
    g.setFont(F_NRM);
    int idx = lyManual ? lyManualIdx : lyCurrentIdx(); int ge = idx;
    while (ge + 1 < n && lyr[ge + 1].cont) ge++;
    for (int r = -2; r <= 2; r++) {
      int li = idx + r; if (li < 0 || li >= n) continue;
      int dist = li < idx ? idx - li : (li > ge ? li - ge : 0);
      float f = dist == 0 ? 1.0f : (dist == 1 ? 0.5f : (dist == 2 ? 0.3f : 0.2f));
      uint16_t col = dist == 0 ? (lyManual ? C_YEL : C_WHITE) : shade(150, 160, 190, f);
      g.setTextColor(col);
      int w = g.textWidth(lyr[li].s.c_str());
      g.drawString(lyr[li].s.c_str(), (320 - w) / 2, 122 + (r + 2) * 14);
    }
  }
  // progress bar (touchable)
  uint32_t cur = seekPending ? seekTarget : gCur, dur = gDur; if (dur && cur > dur) cur = dur;
  g.setFont(F_UI); g.setTextColor(C_DIM);
  g.drawString(fmtTime(cur).c_str(), 6, 198);
  String ds = dur ? fmtTime(dur) : String("--:--"); g.drawString(ds.c_str(), 314 - g.textWidth(ds.c_str()), 198);
  g.fillRoundRect(44, 200, 232, 4, 2, C_DARK);
  if (dur) { int w = (int)(232ULL * cur / dur); if (w > 0) g.fillRoundRect(44, 200, w, 4, 2, C_ACC); g.fillCircle(44 + w, 202, 4, C_WHITE); }
  // controls
  drawSlot(0, optLyr == 0 ? "LYR X" : (optLyr == 1 ? "LYR 1" : "LYR 2"), optLyr != 0 && n > 0);
  drawSlot(1, lyManual ? "SCRL*" : "SCRL", lyManual);
  drawSlot(2, "SHUF", optShuffle);
  drawSlot(3, "|<<", false);
  drawSlot(4, (paused || stoppedEnd) ? "|>" : "||", false);
  drawSlot(5, ">>|", false);
  drawSlot(6, optRep == 0 ? "RPT" : (optRep == 1 ? "RPT:A" : "LOOP:1"), optRep != 0);
  drawTopBar(stoppedEnd ? "ENDED" : (paused ? "PAUSED" : "PLAYING"));
}

// ---------------------------- menus / dialogs ----------------------------
static void drawPanel(int x, int y, int w, int h) {
  g.fillRoundRect(x, y, w, h, 6, RGB(14, 18, 30)); g.drawRoundRect(x, y, w, h, 6, C_ACC);
}
static void drawMenu() {
  int n = menuItems.size(); menuW = 250; int h = 28 + n * 16 + 8; menuX = 35; menuY = (240 - h) / 2;
  drawPanel(menuX, menuY, menuW, h);
  g.setFont(F_NRM); g.setTextColor(C_YEL); g.drawString(fitText(menuHeader, menuW - 16).c_str(), menuX + 8, menuY + 7);
  g.setFont(F_UI);
  for (int i = 0; i < n; i++) {
    int ry = menuY + 28 + i * 16;
    if (i == menuSel) { g.fillRect(menuX + 4, ry - 3, menuW - 8, 14, C_ACC); g.setTextColor(C_BG); } else g.setTextColor(C_WHITE);
    g.drawString(menuItems[i].label.c_str(), menuX + 10, ry);
  }
}
static void drawConfirm() {
  int w = 270, h = 110, x = 25, y = 65;
  drawPanel(x, y, w, h); g.drawRoundRect(x, y, w, h, 6, C_RED);
  g.setFont(F_UI); g.setTextColor(C_RED);
  g.drawString(confirmIsDir ? (confirmStep == 1 ? "DELETE FOLDER?" : "REALLY DELETE EVERYTHING INSIDE?") : "DELETE FILE?", x + 10, y + 8);
  g.setFont(F_NRM); g.setTextColor(C_WHITE); g.drawString(fitText(menuTarget.name, w - 20).c_str(), x + 10, y + 26);
  g.setFont(F_UI); g.setTextColor(C_DIM); g.drawString("This cannot be undone.", x + 10, y + 46);
  const char* lab[2] = {"NO", "YES"};
  for (int i = 0; i < 2; i++) {
    int bx = x + 40 + i * 110;
    if (confirmSel == i) { g.fillRoundRect(bx, y + 70, 80, 24, 4, i ? C_RED : C_ACC); g.setTextColor(C_BG); }
    else { g.drawRoundRect(bx, y + 70, 80, 24, 4, C_DARK); g.setTextColor(C_WHITE); }
    g.drawString(lab[i], bx + (80 - g.textWidth(lab[i])) / 2, y + 79);
  }
}

// ---------------------------- settings / about ----------------------------
static const char* MON[12] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
static String settingValue(int id) {
  char b[32];
  switch (id) {
    case ST_BRIGHT: { String s = "["; int fill = (optBright + 5) / 10; for (int k = 0; k < 10; k++) s += (k < fill) ? '#' : '-'; return s + "] " + String(optBright) + "%"; }
    case ST_ROTATE: return optRot ? "Rotated 180" : "Normal";
    case ST_LYRICS: return optLyr == 0 ? "Off" : (optLyr == 1 ? "Lyric 1" : "Lyric 2");
    case ST_HIDDEN: return optHidden ? "ON" : "OFF";
    case ST_MONO:   return optMono ? "ON" : "OFF (stereo)";
    case ST_SLEEP:  return SLEEP_S[optSleep] == 0 ? String("never") : (SLEEP_S[optSleep] >= 60 ? String(SLEEP_S[optSleep] / 60) + " min" : String(SLEEP_S[optSleep]) + " s");
    case ST_IDLE_ACTION: return optIdleAction == 0 ? "Turn off" : (optIdleAction == 1 ? "Clock (10 s)" : "Reaction" );
    case ST_TZ: { int a = abs((int)optTz2); snprintf(b, sizeof(b), "UTC%c%d%s", optTz2 < 0 ? '-' : '+', a / 2, (a % 2) ? ":30" : ""); return String(b); }
    case ST_GPSTIME: return optGpsTime ? "ON" : "OFF";
    case ST_TIME:
      if (editMode == EM_HOUR) snprintf(b, sizeof(b), "[%02d]:%02d", tmpH, tmpM);
      else if (editMode == EM_MIN) snprintf(b, sizeof(b), "%02d:[%02d]", tmpH, tmpM);
      else return timeStr();
      return String(b);
    case ST_DATE:
      if (editMode == EM_DAY) snprintf(b, sizeof(b), "[%02d] %s %d", tmpD, MON[tmpMo - 1], tmpY);
      else if (editMode == EM_MON) snprintf(b, sizeof(b), "%02d [%s] %d", tmpD, MON[tmpMo - 1], tmpY);
      else if (editMode == EM_YEAR) snprintf(b, sizeof(b), "%02d %s [%d]", tmpD, MON[tmpMo - 1], tmpY);
      else {
        if (!timeIsSet()) return String("--");
        time_t t = time(nullptr); struct tm tm; localtime_r(&t, &tm);
        strftime(b, sizeof(b), "%d %b %Y", &tm);
      }
      return String(b);
    case ST_TOUCH: return "run";
    case ST_BT:    return !optBt ? String("OFF") : (btState == BH_CONNECTED ? String("ON: ") + btName : String("ON"));
  }
  return "";
}
static void drawSettings() {
  g.fillScreen(C_BG); drawTopBar("SETTINGS");
  const char* labels[ST_COUNT] = {"Brightness", "Rotate screen 180", "Lyrics", "Show hidden files", "Mono output", "Screen off after", "Idle display",
                                  "Timezone",
                                  "Time from GPS", "Set time", "Set date", "Calibrate touch", "Bluetooth audio", "About / Info", "Back"};
  g.setFont(F_UI);
  for (int i = 0; i < ST_COUNT; i++) {
    int y = 16 + i * SETTINGS_ROW_H; bool sel = (i == setSel);
    if (sel) { g.fillRect(0, y, 320, SETTINGS_ROW_H - 1, C_BAND); g.fillRect(0, y, 3, SETTINGS_ROW_H - 1, C_ACC); }
    g.setTextColor(sel ? C_WHITE : C_DIM); g.drawString(labels[i], 12, y + 3);
    String v = settingValue(i);
    bool editing = sel && ((i == ST_BRIGHT && editMode == EM_BRIGHT) || (i == ST_TZ && editMode == EM_TZ) ||
                           (i == ST_TIME && (editMode == EM_HOUR || editMode == EM_MIN)) ||
                           (i == ST_DATE && (editMode == EM_DAY || editMode == EM_MON || editMode == EM_YEAR)));
    if (editing) v = "< " + v + " >";
    g.setTextColor(editing ? C_YEL : (sel ? C_ACC : C_DIM));
    g.drawString(v.c_str(), 312 - g.textWidth(v.c_str()), y + 3);
  }
}
static void infoRow(int y, const char* k, const String& v) {
  g.setFont(F_UI); g.setTextColor(C_DIM); g.drawString(k, 16, y);
  g.setTextColor(C_WHITE); g.drawString(v.c_str(), 100, y);
}
static void drawAbout() {
  g.fillScreen(C_BG); drawTopBar("ABOUT");
  if (aboutPage != 1) qrFree();                    // the QR image is only kept in memory while its page is shown
  g.setFont(F_UI);
  uint64_t mac = ESP.getEfuseMac(); char id[20]; snprintf(id, sizeof(id), "%04X%08X", (uint16_t)(mac >> 32), (uint32_t)mac);
  if (aboutPage == 0) {
    static const char* LOGO[] = {
      R"( __  __ ____ _____ )",
      R"(|  \/  |  _ \___ / )",
      R"(| |\/| | |_) ||_ \ )",
      R"(| |  | |  __/___) |)",
      R"(|_|  |_|_|  |____/ )"};
    g.setTextSize(LOGO_SCALE);
    int cw = 6 * LOGO_SCALE, lh = 9 * LOGO_SCALE;
    for (int i = 0; i < 5; i++) {
      g.setTextColor(shade(80, 200, 255, 1.0f - i * 0.12f));
      g.drawString(LOGO[i], (320 - 20 * cw) / 2, 50 + i * lh);
    }
    g.setTextSize(1);
    g.setTextColor(C_WHITE); g.drawString(devName.c_str(), (320 - g.textWidth(devName.c_str())) / 2, 50 + 5 * lh + 14);
    g.setTextColor(C_DIM);
    String v = String("v") + FW_VERSION + "  by " + devOwner;
    g.drawString(v.c_str(), (320 - g.textWidth(v.c_str())) / 2, 50 + 5 * lh + 30);
  } else if (aboutPage == 1) {
    qrDrawPage();                                  // shows /config/qr.png from the SD card
  } else if (aboutPage == 2) {
    infoRow(40, "Name", devName); infoRow(58, "Owner", devOwner); infoRow(76, "Device ID", id);
    infoRow(94, "Firmware", String(FW_VERSION) + " (" + __DATE__ + ")");
    infoRow(112, "Chip", String(ESP.getChipModel()) + " rev" + String(ESP.getChipRevision()) + " @" + String(ESP.getCpuFreqMHz()) + "MHz");
    infoRow(130, "Flash", String(ESP.getFlashChipSize() / 1048576) + " MB");
    infoRow(148, "PSRAM", String(ESP.getPsramSize() / 1048576) + " MB");
  } else {
    infoRow(40, "SD size", String((uint32_t)(SD.cardSize() / 1048576)) + " MB");
    infoRow(58, "SD used", String((uint32_t)(SD.usedBytes() / 1048576)) + " MB");
    infoRow(76, "Free heap", String(ESP.getFreeHeap() / 1024) + " KB");
    infoRow(94, "Free PSRAM", String(ESP.getFreePsram() / 1024) + " KB");
    infoRow(112, "Battery", String(battMv) + " mV (" + String(battPct) + "%)");
    infoRow(130, "GPS", gpsValid ? (String(gpsSats) + " sats, fix OK") : String("no fix"));
    infoRow(148, "Uptime", fmtTime(millis() / 1000) + " (mm:ss)");
  }
  g.setFont(F_UI); g.setTextColor(C_ACC);
  char pg[16]; snprintf(pg, sizeof(pg), "< %d/4 >", aboutPage + 1);
  g.drawString(pg, (320 - g.textWidth(pg)) / 2, 228);
}

// ---------------------------- overlays + render ----------------------------
static void drawToast() {
  if (millis() >= toastUntil) return;
  g.setFont(F_UI); int w = g.textWidth(toast.c_str()) + 20, x = (320 - w) / 2, y = 104;
  g.fillRoundRect(x, y, w, 22, 5, RGB(10, 14, 24)); g.drawRoundRect(x, y, w, 22, 5, C_ACC);
  g.setTextColor(C_WHITE); g.drawString(toast.c_str(), x + 10, y + 7);
}
static void drawSleepHold() {                       // progress while the button is held
  uint32_t now = millis();
  if (!bB.stable || bB.used || now - bB.tDown < 800) return;
  animNeeded = true;
  float f = (float)(now - bB.tDown - 800) / 2200.0f; if (f > 1) f = 1;
  g.fillRoundRect(60, 100, 200, 40, 6, RGB(14, 18, 30)); g.drawRoundRect(60, 100, 200, 40, 6, C_YEL);
  g.setFont(F_UI); g.setTextColor(C_YEL); g.drawString("Hold to sleep...", 118, 108);
  g.drawRect(76, 124, 168, 8, C_DIM); g.fillRect(77, 125, (int)(166 * f), 6, C_YEL);
}
static uint8_t idleDigitMask(char c) {
  switch (c) {
    case '0': return 0x3F; case '1': return 0x06; case '2': return 0x5B; case '3': return 0x4F;
    case '4': return 0x66; case '5': return 0x6D; case '6': return 0x7D; case '7': return 0x07;
    case '8': return 0x7F; case '9': return 0x6F; case '-': return 0x40; default: return 0;
  }
}
static void drawIdleDigit(char c, int x, int y, uint16_t color) {
  const int w = 38, h = 116, t = 11, vh = (h - 3 * t) / 2;
  uint8_t m = idleDigitMask(c);
  if (m & 0x01) g.fillRoundRect(x + t, y, w - 2 * t, t, 4, color);
  if (m & 0x02) g.fillRoundRect(x + w - t, y + t + 1, t, vh, 4, color);
  if (m & 0x04) g.fillRoundRect(x + w - t, y + 2 * t + vh + 1, t, vh, 4, color);
  if (m & 0x08) g.fillRoundRect(x + t, y + h - t, w - 2 * t, t, 4, color);
  if (m & 0x10) g.fillRoundRect(x, y + 2 * t + vh + 1, t, vh, 4, color);
  if (m & 0x20) g.fillRoundRect(x, y + t + 1, t, vh, 4, color);
  if (m & 0x40) g.fillRoundRect(x + t, y + (h - t) / 2, w - 2 * t, t, 4, color);
}
static void drawIdleClockDigits(const char* s, uint16_t color) {
  int x = 67;
  for (int i = 0; s[i]; i++) {
    if (s[i] == ':') {
      g.fillRoundRect(x + 2, 94, 7, 7, 3, color);
      g.fillRoundRect(x + 2, 139, 7, 7, 3, color);
      x += 14;
    } else { drawIdleDigit(s[i], x, 62, color); x += 43; }
  }
}
static void renderIdleClock() {
  animNeeded = false;
  char clock[6] = "--:--";
  if (timeIsSet()) {
    time_t t = time(nullptr); struct tm tm; localtime_r(&t, &tm);
    snprintf(clock, sizeof(clock), "%02d:%02d", tm.tm_hour, tm.tm_min);
  }
  g.fillScreen(C_BG);
  drawIdleClockDigits(clock, C_EYE);
  g.pushSprite(0, 0);
}
static void drawRobotEye(int baseX, bool rightEye, uint32_t now) {
  const int size = 82, baseY = 77;
  uint32_t elapsed = now - idleExprSince, duration = idleExprUntil - idleExprSince;
  uint32_t remaining = elapsed < duration ? duration - elapsed : 0;
  int x = baseX, y = baseY, h = size;
  if (idleExpr == IDLE_EXPR_LOOK) {
    const uint32_t ramp = 260;
    float f = elapsed < ramp ? (float)elapsed / ramp : (remaining < ramp ? (float)remaining / ramp : 1.0f);
    if (f < 0) f = 0; if (f > 1) f = 1;
    int side = rightEye ? 1 : 0;
    x += (int)((idleLookX + (side ? 2 : 0)) * f);
    y += (int)(idleLookY * f);
  } else if (idleExpr == IDLE_EXPR_ZONE) {
    h = 48;
    int drift = (int)(elapsed < 1300 ? 12 * elapsed / 1300 : (remaining < 650 ? 12 * remaining / 650 : 12));
    y += 13 + drift;
    x += rightEye ? 4 : -4;
  } else if (idleExpr == IDLE_EXPR_BOUNCE) {
    float phase = elapsed * 0.012f + (rightEye ? 1.4f : 0.0f);
    y += (int)(sinf(phase) * 11.0f);
    h = 70 + (int)(sinf(phase + 1.0f) * 7.0f);
  }
  if (idleBlinking) {
    uint32_t blinkElapsed = now - idleBlinkSince;
    if (blinkElapsed < 70) h = size - (int)((size - 8) * blinkElapsed / 70);
    else if (blinkElapsed < 125) h = 8;
    else h = 8 + (int)((size - 8) * std::min<uint32_t>(blinkElapsed - 125, 105) / 105);
  }
  if (y + h > 236) y = 236 - h;
  if (x < 0) x = 0; if (x + size > 320) x = 320 - size;
  g.fillRoundRect(x, y + (size - h) / 2, size, h, 9, C_EYE);
}
static void renderIdleReaction() {
  animNeeded = false;
  uint32_t now = millis();
  g.fillScreen(C_BG);
  drawRobotEye(43, false, now); drawRobotEye(195, true, now);
  uint32_t elapsed = now - idleExprSince, duration = idleExprUntil - idleExprSince;
  uint32_t remaining = elapsed < duration ? duration - elapsed : 0;
  if (idleBlinking || idleExpr == IDLE_EXPR_BOUNCE ||
      (idleExpr == IDLE_EXPR_LOOK && (elapsed < 280 || remaining < 280)) ||
      (idleExpr == IDLE_EXPR_ZONE && (elapsed < 1300 || remaining < 650))) animNeeded = true;
  g.pushSprite(0, 0);
}

static void drawBg(Screen s) {
  switch (s) {
    case S_PLAYER: drawPlayer(); break;
    case S_VIEWER: drawViewer(); break;
    case S_MAP:    drawMap(); break;
    case S_RECORDER: drawAudioRecorder(); break;
    default:       drawBrowser(); break;
  }
}
static void render() {
  animNeeded = false;
  switch (screen) {
    case S_BROWSER:  drawBrowser(); break;
    case S_PLAYER:   drawPlayer(); break;
    case S_VIEWER:   drawViewer(); break;
    case S_MAP:      drawMap(); break;
    case S_MENU:     drawBg(menuBg); drawMenu(); break;
    case S_CONFIRM:  drawBrowser(); drawConfirm(); break;
    case S_SETTINGS: drawSettings(); break;
    case S_ABOUT:    drawAbout(); break;
    case S_BT:       drawBt(); break;
    case S_RECORDER: drawAudioRecorder(); break;
  }
  drawToast(); drawSleepHold();
  g.pushSprite(0, 0);
}
static void drawBusy(const char* msg) {
  g.setFont(F_UI); int w = g.textWidth(msg) + 30, x = (320 - w) / 2;
  g.fillRoundRect(x, 100, w, 34, 6, RGB(14, 18, 30)); g.drawRoundRect(x, 100, w, 34, 6, C_YEL);
  g.setTextColor(C_YEL); g.drawString(msg, x + 15, 113); g.pushSprite(0, 0);
}
static void splash(const char* l1, const char* l2) {
  g.fillScreen(C_BG); g.setFont(F_UI); g.setTextSize(1);
  g.setTextColor(C_ACC); g.drawString(devName.c_str(), (320 - g.textWidth(devName.c_str())) / 2, 100);
  g.setTextColor(C_WHITE); g.drawString(l1, (320 - g.textWidth(l1)) / 2, 125);
  g.setTextColor(C_RED); g.drawString(l2, (320 - g.textWidth(l2)) / 2, 140);
  g.pushSprite(0, 0);
}
