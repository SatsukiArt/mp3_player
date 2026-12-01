// ============================================================================
//  input_power : touch, encoders, buttons, settings logic, clock editing,
//                deep sleep (button hold 3 s) and wake-up
// ============================================================================

// ---------------------------- deep sleep ----------------------------
static void armWakeAndSleep() {
  gpio_deep_sleep_hold_en();                                   // keeps the (optional) amp shutdown pin low
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BTN, 0);        // button to GND wakes the chip
  rtc_gpio_pullup_en((gpio_num_t)PIN_BTN); rtc_gpio_pulldown_dis((gpio_num_t)PIN_BTN);
  esp_deep_sleep_start();
}
static void enterDeepSleep() {
  g.fillScreen(C_BG); g.setFont(F_UI); g.setTextSize(1);
  g.setTextColor(C_YEL); g.drawString("Saving state... release the button", 54, 112);
  g.pushSprite(0, 0);
  sendCmd(A_STOP, 0, nullptr);                                 // stop audio
  audioRecorderShutdown();                                     // close a valid WAV and tell the hub to leave HFP
  recClose(); mapSavePos(); saveResume(); savePrefs();         // keep everything the ESP needs to resume
  gpsSleep();                                                  // GPS -> backup mode (~45 mA saved)
  hubSleep();                                                  // tell the Bluetooth hub to drop the earbuds
  if (screen == S_VIDEO) videoSaveNow();                       // remember the place in the movie
  delay(250);
  SD.end();
  uint32_t t = millis();                                       // wait for release, otherwise it would wake at once
  while (!digitalRead(PIN_BTN) && millis() - t < 5000) delay(10);
  delay(150);
  g.fillScreen(0x0000); g.pushSprite(0, 0);
  tft.setBrightness(0); tft.sleep();                           // panel in sleep mode, backlight PWM to "off"
  { gpio_num_t bl = (gpio_num_t)PIN_TFT_BL;                    // then take the backlight pin away from the PWM and HOLD it "off":
    gpio_reset_pin(bl); gpio_set_direction(bl, GPIO_MODE_OUTPUT);   // a floating pin turns many backlights fully ON (white screen)
    gpio_set_level(bl, BL_INVERT ? 1 : 0); gpio_hold_en(bl); }
  if (PIN_AMP_SD >= 0) { digitalWrite(PIN_AMP_SD, LOW); gpio_hold_en((gpio_num_t)PIN_AMP_SD); }
  armWakeAndSleep();                                           // never returns
}

// ---------------------------- clock helpers ----------------------------
static int daysInMonth(int y, int m) {
  static const int dm[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
  return dm[m - 1];
}
static void buildTm(struct tm* tm) {                           // compile date, used as the editor's starting point
  static const char* mn = "JanFebMarAprMayJunJulAugSepOctNovDec";
  memset(tm, 0, sizeof(*tm)); const char* d = __DATE__; int mo = 0;
  for (int i = 0; i < 12; i++) if (strncmp(d, mn + 3 * i, 3) == 0) mo = i;
  tm->tm_mon = mo; tm->tm_mday = atoi(d + 4); tm->tm_year = atoi(d + 7) - 1900;
  const char* t = __TIME__; tm->tm_hour = atoi(t); tm->tm_min = atoi(t + 3);
}
static void loadTmpTime() {
  struct tm tm; time_t t = time(nullptr);
  if (!timeIsSet()) buildTm(&tm); else localtime_r(&t, &tm);
  tmpH = tm.tm_hour; tmpM = tm.tm_min; tmpD = tm.tm_mday; tmpMo = tm.tm_mon + 1; tmpY = tm.tm_year + 1900;
}
static void applyDateTime() {
  int dim = daysInMonth(tmpY, tmpMo); if (tmpD > dim) tmpD = dim;
  struct tm tm; memset(&tm, 0, sizeof(tm));
  tm.tm_year = tmpY - 1900; tm.tm_mon = tmpMo - 1; tm.tm_mday = tmpD; tm.tm_hour = tmpH; tm.tm_min = tmpM;
  struct timeval tv = {mktime(&tm), 0}; settimeofday(&tv, nullptr);
  rtcPushTime();                                               // store it in the DS3231 too
  if (optGpsTime) { optGpsTime = false; savePrefs(); toastMsg("Clock set (GPS time sync turned off)", 1800); }
  else toastMsg("Clock set", 1200);
}
// ---------------------------- screen rotation (touch calibration is stored per orientation) ----------------------------
static bool loadTouchCal() {
#if HAS_TOUCH
  uint16_t cd[8];
  if (prefs.getBytes(optRot ? "tcal3" : "tcal", cd, sizeof(cd)) == sizeof(cd)) { tft.setTouchCalibrate(cd); return true; }
#endif
  return false;
}
static void runTouchCal();
static void applyRotation() {                                        // 180 degrees = rotation 1 <-> 3
  tft.setRotation(optRot ? 3 : 1);
#if HAS_TOUCH
  if (!loadTouchCal()) {
    if (prefs.isKey("tcal") || prefs.isKey("tcal3")) runTouchCal();  // touch is known to work: calibrate this orientation now
    else toastMsg("Run Calibrate touch for this orientation", 2500);
  }
#endif
  dirty = true;
}
static void runTouchCal() {
#if HAS_TOUCH
  uint16_t cd[8];
  tft.fillScreen(0x0000); tft.setFont(F_UI); tft.setTextColor(C_YEL); tft.drawString("TOUCH CALIBRATION", 100, 96);
  tft.setTextColor(C_WHITE); tft.drawString("Touch the arrow at each corner", 56, 116); delay(1200);
  uint16_t calFg = C_WHITE, calBg = 0x0000;
  tft.calibrateTouch(cd, calFg, calBg, 15);
  tft.setTouchCalibrate(cd); prefs.putBytes(optRot ? "tcal3" : "tcal", cd, sizeof(cd));
  cfgSave();                                                         // keep a copy on the SD card too
  tch.down = true; tch.miss = 0; tchSwallow = true;                  // ignore the finger that is still on the screen
  toastMsg("Touch calibrated", 1200);
#else
  toastMsg("Touch is disabled in the code", 1200);
#endif
  dirty = true;
}

// ---------------------------- settings ----------------------------
static void settingsInput(int dN, bool press, bool back) {
  if (dN) {
    switch (editMode) {
      case EM_BRIGHT: optBright = (uint8_t)constrain((int)optBright + dN * 5, 5, 100); applyBrightness(); break;
      case EM_HOUR:   tmpH = ((tmpH + dN) % 24 + 24) % 24; break;
      case EM_MIN:    tmpM = ((tmpM + dN) % 60 + 60) % 60; break;
      case EM_DAY:    { int dim = daysInMonth(tmpY, tmpMo); tmpD = ((tmpD - 1 + dN) % dim + dim) % dim + 1; } break;
      case EM_MON:    tmpMo = ((tmpMo - 1 + dN) % 12 + 12) % 12 + 1; if (tmpD > daysInMonth(tmpY, tmpMo)) tmpD = daysInMonth(tmpY, tmpMo); break;
      case EM_YEAR:   tmpY = constrain(tmpY + dN, 2024, 2099); if (tmpD > daysInMonth(tmpY, tmpMo)) tmpD = daysInMonth(tmpY, tmpMo); break;
      case EM_TZ:     optTz2 = (int8_t)constrain((int)optTz2 + dN, -24, 28); break;
      default:        setSel = constrain(setSel + dN, 0, ST_COUNT - 1); break;
    }
    dirty = true;
  }
  if (press) {
    switch (setSel) {
      case ST_BRIGHT: if (editMode == EM_BRIGHT) { editMode = EM_NONE; savePrefs(); } else editMode = EM_BRIGHT; break;
      case ST_ROTATE: optRot ^= 1; savePrefs(); applyRotation(); break;
      case ST_LYRICS: optLyr = (optLyr + 1) % 3; applyLyricChoice(); savePrefs(); break;
      case ST_HIDDEN: optHidden = !optHidden; needRefresh = true; savePrefs(); break;
      case ST_MONO:   optMono = !optMono; sendCmd(A_MONO, optMono ? 1 : 0, nullptr); hubSendMono(); savePrefs(); break;
      case ST_SLEEP:  optSleep = (optSleep + 1) % 5; savePrefs(); break;
      case ST_IDLE_ACTION: optIdleAction = (optIdleAction + 1) % 3; savePrefs(); break;
      case ST_TZ:     if (editMode == EM_TZ) { editMode = EM_NONE; savePrefs(); gpsForceSync(); } else editMode = EM_TZ; break;
      case ST_GPSTIME: optGpsTime = !optGpsTime; savePrefs(); if (optGpsTime) gpsForceSync(); break;
      case ST_TIME:
        if (editMode == EM_NONE) { loadTmpTime(); editMode = EM_HOUR; }
        else if (editMode == EM_HOUR) editMode = EM_MIN;
        else { applyDateTime(); editMode = EM_NONE; }
        break;
      case ST_DATE:
        if (editMode == EM_NONE) { loadTmpTime(); editMode = EM_DAY; }
        else if (editMode == EM_DAY) editMode = EM_MON;
        else if (editMode == EM_MON) editMode = EM_YEAR;
        else { applyDateTime(); editMode = EM_NONE; }
        break;
      case ST_TOUCH:  runTouchCal(); break;
      case ST_BT:     screen = S_BT; btSel = 0; btTop = 0; break;
      case ST_ABOUT:  screen = S_ABOUT; aboutPage = 0; break;
      case ST_BACK:   back = true; break;
    }
    dirty = true;
  }
  if (back) {
    if (editMode != EM_NONE) { if (editMode == EM_BRIGHT || editMode == EM_TZ) savePrefs(); editMode = EM_NONE; }
    else { savePrefs(); screen = prevScreen; if (needRefresh) { refreshDir(""); needRefresh = false; } }
    dirty = true;
  }
}

// ---------------------------- song change: 3 clicks within 2 s, then a 1 s cooldown ----------------------------
static bool trackChangeAllowed() { return millis() - lastTrackChangeMs >= 1000; }
static void prevTrackForce() { int n = order.size(); if (n) startTrackAt(ordPos > 0 ? ordPos - 1 : n - 1); }
static void playerSongGesture(int d) {            // d = encoder clicks since the last check (+ = clockwise)
  int dir = d > 0 ? 1 : -1, n = abs(d);
  for (int i = 0; i < n; i++) {
    uint32_t now = millis();
    if (dir != swipeDir || now - swipeT0 > 2000) { swipeDir = dir; swipeCount = 0; swipeT0 = now; }   // new direction or too slow: start over
    swipeCount++;
    if (swipeCount >= 3) {
      swipeCount = 0; swipeDir = 0;
      if (!plActive) return;
      if (!trackChangeAllowed()) { toastMsg("Wait a moment...", 700); return; }
      if (dir > 0) nextTrack(false); else prevTrackForce();
      return;
    }
    toastMsg(String(dir > 0 ? "Next song " : "Previous song ") + swipeCount + "/3", 1000);
  }
}

// ---------------------------- player controls ----------------------------
static void playerActivate() {
  switch (focus) {
    case 0: {                                                      // lyrics: Off -> Lyric 1 -> Lyric 2 -> Off
      optLyr = (optLyr + 1) % 3; applyLyricChoice(); savePrefs();
      if (optLyr == 0) toastMsg("Lyrics off (visualizer)", 1000);
      else if (lyRaw[optLyr - 1].length() == 0) toastMsg(String("This song has no Lyric ") + (int)optLyr, 1400);
      else toastMsg(String("Lyric ") + (int)optLyr + ": " + lyName[optLyr - 1], 1400);
    } break;
    case 1: if (!lyr.empty()) { lyManual = true; lyManualIdx = lyCurrentIdx(); } else toastMsg("No lyrics on screen", 900); break;
    case 2: optShuffle = !optShuffle; if (!order.empty()) rebuildOrder(order[ordPos]); savePrefs(); toastMsg(optShuffle ? "Shuffle ON" : "Shuffle OFF", 800); break;
    case 3: if (!trackChangeAllowed()) { toastMsg("Wait a moment...", 700); break; } prevTrack(); break;
    case 4: togglePause(); break;
    case 5: if (!trackChangeAllowed()) { toastMsg("Wait a moment...", 700); break; } nextTrack(false); break;
    case 6: optRep = (optRep + 1) % 3; savePrefs(); toastMsg(optRep == 0 ? "Repeat OFF" : (optRep == 1 ? "Repeat ALL (this folder)" : "Loop ONE track"), 1000); break;
  }
  dirty = true;
}

// ---------------------------- back button ----------------------------
static void backPressed() {
  switch (screen) {
    case S_MENU:     screen = menuBg; break;
    case S_CONFIRM:  screen = S_BROWSER; break;
    case S_PLAYER:   screen = S_BROWSER; break;
    case S_VIEWER:   freeImage(); screen = S_BROWSER; break;
    case S_MAP:      { Screen t = backTo; mapLeave(); screen = (t == S_PLAYER && plActive) ? S_PLAYER : S_BROWSER; } break;
    case S_SETTINGS: settingsInput(0, false, true); return;
    case S_ABOUT:    qrFree(); screen = S_SETTINGS; break;
    case S_BT:       screen = S_SETTINGS; break;
    case S_VIDEO:    videoExit(); break;
    case S_RECORDER: audioRecorderStop(); screen = S_BROWSER; break;
    case S_BROWSER:  if (curDir != "/") goUp(); else toastMsg("Already at the root folder", 800); break;
  }
  dirty = true;
}

// ---------------------------- touch ----------------------------
static void pollTouch() {
#if HAS_TOUCH
  static uint32_t last = 0; uint32_t now = millis();
  tch.start = tch.end = tch.tap = false; tch.dx = tch.dy = 0;
  if (now - last < 12) return;
  last = now;
  int32_t tx = 0, ty = 0; bool d = tft.getTouch(&tx, &ty) > 0;
  if (d) {
    tch.miss = 0;
    if (!tch.down) { tch.down = true; tch.start = true; tch.x0 = tch.lx = (int)tx; tch.y0 = tch.ly = (int)ty; tch.t0 = now; tch.moved = false; }
    tch.dx = (int)tx - tch.lx; tch.dy = (int)ty - tch.ly; tch.lx = (int)tx; tch.ly = (int)ty; tch.x = (int)tx; tch.y = (int)ty;
    if (abs((int)tx - tch.x0) > 8 || abs((int)ty - tch.y0) > 8) tch.moved = true;
  } else if (tch.down) {
    if (++tch.miss >= 2) { tch.down = false; tch.end = true; tch.tap = !tch.moved && (now - tch.t0 < 600); }
  }
#endif
}
static void handleTouch() {
#if HAS_TOUCH
  if (tchSwallow) { if (!tch.down) tchSwallow = false; return; }
  if (tch.start && !prefs.isKey(optRot ? "tcal3" : "tcal")) { runTouchCal(); return; }   // very first touch: calibrate right away
  uint32_t now = millis();
  switch (screen) {
    case S_BROWSER: {
      if (tch.start) dragAcc = 0;
      if (tch.down && tch.moved && !items.empty()) {                      // drag = scroll
        dragAcc += tch.dy;
        while (dragAcc >= ROW_H) { browserMoveSelection(-1, now); dragAcc -= ROW_H; }
        while (dragAcc <= -ROW_H) { browserMoveSelection(1, now); dragAcc += ROW_H; }
        dirty = true;
      }
      if (tch.tap) {
        if (tch.y >= 220 && plActive) gotoScreen(S_PLAYER);                 // mini player strip
        else if (tch.y >= 26 && tch.y < 220 && !items.empty()) {
          int i = (int)floorf((tch.y - LIST_CY) / (float)ROW_H + scrollPos + 0.5f);
          if (i >= 0 && i < (int)items.size()) { if (i == selIdx) activateItem(); else { selIdx = i; selSince = now; } dirty = true; }
        }
      }
    } break;
    case S_PLAYER: {
      bool inBar = tch.y >= 188 && tch.y <= 210 && tch.x >= 28 && tch.x <= 292;
      uint32_t dur = gDur;
      if (tch.start && inBar && dur > 0 && plActive) barDrag = true;
      if (barDrag && tch.down) {                                          // touch / drag the progress bar
        float f = (tch.x - 44) / 232.0f; f = f < 0 ? 0 : (f > 1 ? 1 : f);
        seekTarget = (uint32_t)(f * (float)(dur > 0 ? dur - 1 : 0)); seekPending = true; seekDeadline = 0xFFFFFFFFu; dirty = true;
      }
      if (barDrag && tch.end) { barDrag = false; seekDeadline = millis(); }
      if (tch.tap && tch.y >= 212 && tch.y <= 234 && tch.x >= 2) {       // tap a control button
        int i = (tch.x - 2) / 45; if (i >= 0 && i < 7) { focus = i; playerActivate(); }
      }
    } break;
    case S_VIEWER:
      if (tch.down && tch.moved && imgOk) { vwPanX += tch.dx; vwPanY += tch.dy; dirty = true; }
      break;
    case S_MAP:
      if (tch.down && tch.moved) mapPan(tch.dx, tch.dy);
      break;
    case S_SETTINGS:
      if (tch.tap && tch.y >= 16 && tch.y < 16 + ST_COUNT * SETTINGS_ROW_H) { setSel = (tch.y - 16) / SETTINGS_ROW_H; settingsInput(0, true, false); }
      break;
    case S_BT:
      if (tch.tap) btTouch(tch.y);
      break;
    case S_VIDEO:
      if (tch.tap) videoTouch(tch.x, tch.y);
      break;
    case S_RECORDER:
      if (tch.tap) audioRecorderToggle();
      break;
    case S_MENU:
      if (tch.tap && tch.x >= menuX && tch.x < menuX + menuW && tch.y >= menuY + 28) {
        int row = (tch.y - (menuY + 28)) / 16;
        if (row >= 0 && row < (int)menuItems.size()) { menuSel = row; optionsSelect(); }
      } else if (tch.tap && (tch.y < menuY || tch.x < menuX || tch.x >= menuX + menuW)) { screen = menuBg; dirty = true; }
      break;
    case S_CONFIRM:
      if (tch.tap && tch.y >= 135 && tch.y <= 159) {
        if (tch.x >= 65 && tch.x <= 145) { confirmSel = 0; confirmActivate(); }
        else if (tch.x >= 175 && tch.x <= 255) { confirmSel = 1; confirmActivate(); }
      }
      break;
    default: break;
  }
#endif
}

// ---------------------------- main input handler ----------------------------
static void handleInput() {
  bN.poll(); bV.poll(); bB.poll();
  int dN = encDelta(eN), dV = encDelta(eV);
  pollTouch();
  uint32_t now = millis();
  bool any = dN || dV || bN.ev_short || bN.ev_long || bV.ev_short || bV.ev_long || bB.ev_short || bB.ev_long ||
             bN.stable || bV.stable || bB.stable || tch.down || tch.end;
  if (any) {
    lastInput = now;
    if (screenOff) {                                                      // first input only wakes the screen
      screenOff = false; applyBrightness();
      bN.used = bV.used = bB.used = true; tchSwallow = tch.down; dirty = true;
      return;
    }
    if (idleDisplayMode != IDLE_NONE) {                                   // any input returns from the clock/robot idle display
      idleDisplayMode = IDLE_NONE; applyBrightness();
      bN.used = bV.used = bB.used = true; tchSwallow = tch.down; dirty = true;
      return;
    }
  }
  Screen sc = screen;
  handleTouch();

  // ---- Encoder 2: volume / seek / zoom ----
  if (dV) {
    if (sc == S_PLAYER && bV.stable && plActive && gDur > 0) {            // hold + rotate = seek
      bV.used = true;
      if (!seekPending) { seekTarget = gCur; seekPending = true; }
      int dur = (int)gDur; int t = (int)seekTarget + dV * 5; seekTarget = (uint32_t)constrain(t, 0, dur - 1);
      seekDeadline = now + 400; dirty = true;
    } else if ((sc == S_VIEWER || sc == S_MAP) && !bV.stable) {           // zoom
      if (sc == S_VIEWER) viewerZoom(dV); else mapZoom(dV);
    } else if (sc == S_VIDEO) { videoVolume(dV); } else { if (bV.stable) bV.used = true; setVolume(optVol + dV); }     // volume (hold + rotate in viewer/map)
  }

  // ---- Encoder 1: navigation ----
  switch (sc) {
    case S_BROWSER:
      if (dN) browserMoveSelection(dN, now);
      if (bN.ev_short) activateItem();
      break;
    case S_PLAYER:
      if (lyManual) {
        if (dN) { lyManualIdx = constrain(lyManualIdx + dN, 0, (int)lyr.size() - 1); dirty = true; }
        if (bN.ev_short) { lyManual = false; dirty = true; }
      } else {
        if (dN) {
          if (bN.stable) { bN.used = true; focus = ((focus + dN) % 7 + 7) % 7; dirty = true; }   // hold + rotate = choose a button
          else playerSongGesture(dN);                                                          // plain rotate: 3 clicks / 2 s = change song
        }
        if (bN.ev_short) playerActivate();
      }
      break;
    case S_VIEWER:
      if (dN) viewerNavigate(dN > 0 ? 1 : -1);
      if (bN.ev_short) { vwPanX = 0; vwPanY = 0; vwInfoUntil = now + 1500; dirty = true; }      // back to original location
      break;
    case S_MAP:
      if (dN) mapSelectWp(dN > 0 ? 1 : -1);
      if (bN.ev_short) mapRecenter();                                                        // back to my position
      break;
    case S_MENU:
      if (dN) { menuSel = constrain(menuSel + dN, 0, (int)menuItems.size() - 1); dirty = true; }
      if (bN.ev_short) optionsSelect();
      break;
    case S_CONFIRM:
      if (dN) { confirmSel ^= 1; dirty = true; }
      if (bN.ev_short) confirmActivate();
      break;
    case S_SETTINGS:
      settingsInput(dN, bN.ev_short, false);
      break;
    case S_BT:
      btInput(dN, bN.ev_short, false);
      break;
    case S_VIDEO:
      videoInput(dN, bN.ev_short);
      break;
    case S_RECORDER:
      if (bN.ev_short) audioRecorderToggle();
      break;
    case S_ABOUT:
      if (dN) { aboutPage = ((aboutPage + dN) % 4 + 4) % 4; dirty = true; }
      if (bN.ev_short) { qrFree(); screen = S_SETTINGS; dirty = true; }
      break;
  }

  bool mainScr = (sc == S_BROWSER || sc == S_PLAYER || sc == S_VIEWER || sc == S_MAP || sc == S_RECORDER);
  if (bV.ev_short) {                                                      // Encoder 2 press
    switch (sc) {
      case S_BROWSER: openOptions(); break;
      case S_PLAYER:  togglePause(); break;
      case S_VIEWER:  if (imgOk) { vwZoom = vwFit; vwInfoUntil = now + 1500; dirty = true; } break;
      case S_MAP:     mapResetZoom(); break;
      default: break;
    }
  }
  if (bV.ev_long && mainScr) openSettings();                              // Encoder 2 long press
  if (bN.ev_long && mainScr) openGoto();                                  // Encoder 1 long press
  bool videoBackAllowed = sc != S_VIDEO || !videoH264Active() || videoH264BackAllowed();
  if (bB.ev_short) {
    if (sc == S_VIDEO && videoH264ErrorActive()) bB.used = true;          // require deliberate long press on H.264 error screen
    else if (videoBackAllowed) backPressed();                             // button: back
    else bB.used = true;                                                  // discard a stale press/release on H.264 error
  }
  if (bB.ev_long) {
    if (sc == S_VIDEO && videoH264ErrorActive()) {
      if (videoBackAllowed) backPressed();                                // long Back exits the H.264 error screen
      else bB.used = true;
    } else if (videoBackAllowed) sleepRequested = true;                   // button held 3 s: deep sleep
    else bB.used = true;
  }
}
