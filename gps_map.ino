// ============================================================================
//  gps_map : GY-GPS6MV2 parsing, GPS clock sync, offline tile map,
//            trail, waypoints, GPX track recording
//  Map tiles on the SD card:  /maps/<zoom>/<x>/<y>.jpg   (or .png)
// ============================================================================

static std::vector<TileEnt> tiles;
static File recFile;
static const char* GPX_FOOT = "</trkseg></trk></gpx>\n";
static uint32_t lastTrailMs = 0, lastPosSave = 0, lastGpsSync = 0;
static bool gpsSynced = false;

static void ubxSend(uint8_t cls, uint8_t id, const uint8_t* pl, uint16_t len) {
  uint8_t a = 0, b = 0;
  auto put = [&](uint8_t v) { gpsSerial.write(v); a += v; b += a; };
  gpsSerial.write(0xB5); gpsSerial.write(0x62);
  put(cls); put(id); put(len & 0xFF); put(len >> 8);
  for (uint16_t i = 0; i < len; i++) put(pl[i]);
  gpsSerial.write(a); gpsSerial.write(b);
}
static void gpsWake() { if (!HAS_GPS) return; for (int i = 0; i < 4; i++) gpsSerial.write((uint8_t)0xFF); }   // any UART activity wakes backup mode
static void gpsInit() {
  if (!HAS_GPS) return;                              // no GPS wired: leave UART1 (and its default pins) alone
  gpsSerial.setRxBufferSize(2048);
  gpsSerial.begin(9600, SERIAL_8N1, PIN_GPS_RX, PIN_GPS_TX);
  gpsWake();
}
static void gpsSleep() {                           // UBX-RXM-PMREQ: software backup (needs the ESP TX -> GPS RXD wire)
  static const uint8_t pl[8] = {0, 0, 0, 0, 2, 0, 0, 0};
  if (!HAS_GPS) return;
  ubxSend(0x02, 0x41, pl, 8); gpsSerial.flush(); delay(50);
}
static void gpsForceSync() { gpsSynced = false; }

// ---------------------------- waypoints ----------------------------
static void loadWaypoints() {
  wps.clear();
  File f = SD.open("/gps/waypoints.csv"); if (!f) return;
  while (f.available() && wps.size() < 60) {
    String line = f.readStringUntil('\n'); line.trim(); if (!line.length()) continue;
    Waypoint w; w.name[0] = 0; float la, lo;
    if (sscanf(line.c_str(), "%f,%f,%19[^\r\n]", &la, &lo, w.name) >= 2) { w.lat = la; w.lon = lo; if (!w.name[0]) strcpy(w.name, "WP"); wps.push_back(w); }
  }
  f.close();
}
static void saveWaypoints() {
  SD.mkdir("/gps");
  File f = SD.open("/gps/waypoints.csv", FILE_WRITE); if (!f) return;
  for (auto& w : wps) f.printf("%.6f,%.6f,%s\n", w.lat, w.lon, w.name);
  f.close();
}
static void mapAddWp() {
  if (!gpsValid) { toastMsg("No GPS fix yet", 1200); return; }
  if (wps.size() >= 60) { toastMsg("Waypoint list full", 1200); return; }
  Waypoint w; w.lat = (float)gpsLat; w.lon = (float)gpsLon; snprintf(w.name, sizeof(w.name), "WP %02d", (int)wps.size() + 1);
  wps.push_back(w); saveWaypoints(); wpSel = (int)wps.size() - 1;
  toastMsg(String("Saved ") + w.name, 1200);
}
static void mapDelWp() {
  if (wpSel < 0 || wpSel >= (int)wps.size()) return;
  wps.erase(wps.begin() + wpSel); saveWaypoints(); wpSel = -1; mapFollow = true;
  toastMsg("Waypoint deleted", 1000);
}

// ---------------------------- track recording (GPX) ----------------------------
static void recClose() { if (recFile) recFile.close(); recOn = false; }
static void recWrite(float lat, float lon) {
  if (!recFile) return;
  recFile.seek(recFile.position() - strlen(GPX_FOOT));            // overwrite the footer, file stays valid after every point
  recFile.printf("<trkpt lat=\"%.6f\" lon=\"%.6f\"><ele>%.1f</ele>", lat, lon, gpsAlt);
  if (gps.date.isValid() && gps.time.isValid())
    recFile.printf("<time>%04d-%02d-%02dT%02d:%02d:%02dZ</time>", gps.date.year(), gps.date.month(), gps.date.day(), gps.time.hour(), gps.time.minute(), gps.time.second());
  recFile.print("</trkpt>\n"); recFile.print(GPX_FOOT); recFile.flush();
}
static void mapToggleRec() {
  if (recOn) { recClose(); toastMsg("Recording stopped", 1200); return; }
  SD.mkdir("/gps");
  char name[48];
  if (timeIsSet()) { time_t t = time(nullptr); struct tm tm; localtime_r(&t, &tm); strftime(name, sizeof(name), "/gps/track_%Y%m%d_%H%M%S.gpx", &tm); }
  else snprintf(name, sizeof(name), "/gps/track_%lu.gpx", (unsigned long)millis());
  recFile = SD.open(name, FILE_WRITE);
  if (!recFile) { toastMsg("Cannot create file", 1200); return; }
  recFile.print("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<gpx version=\"1.1\" creator=\"ESP32 MP3\" xmlns=\"http://www.topografix.com/GPX/1/1\"><trk><name>ESP32 track</name><trkseg>\n");
  recFile.print(GPX_FOOT); recFile.flush();
  recOn = true; toastMsg("Recording track...", 1200);
}

// ---------------------------- GPS polling ----------------------------
static void mapSavePos() {
  if (gpsValid) { prefs.putFloat("lat", (float)gpsLat); prefs.putFloat("lon", (float)gpsLon); }
}
static void onNewFix(uint32_t now) {
  float lat = (float)gpsLat, lon = (float)gpsLon; bool add = false;
  if (trail.empty()) add = true;
  else {
    double d = TinyGPSPlus::distanceBetween(trail.back().lat, trail.back().lon, lat, lon);
    if (d > 8.0 && now - lastTrailMs > 900) add = true;
  }
  if (add) {
    if (trail.size() >= 4000) trail.erase(trail.begin(), trail.begin() + 500);
    trail.push_back({lat, lon}); lastTrailMs = now;
    if (recOn) recWrite(lat, lon);
  }
  if (now - lastPosSave > 60000) { lastPosSave = now; mapSavePos(); }
}
static void gpsTick() {
  if (HAS_GPS) while (gpsSerial.available()) gps.encode(gpsSerial.read());
  uint32_t now = millis();
  if (gps.location.isUpdated()) {
    gpsLat = gps.location.lat(); gpsLon = gps.location.lng();
    if (gps.speed.isValid()) gpsSpeed = gps.speed.kmph();
    if (gps.altitude.isValid()) gpsAlt = gps.altitude.meters();
    if (gps.course.isValid()) gpsCourse = gps.course.deg();
    if (gps.satellites.isValid()) gpsSats = gps.satellites.value();
    gpsHdop = gps.hdop.isValid() ? gps.hdop.hdop() : 99.0f;
    if (gps.location.isValid()) { gpsValid = true; onNewFix(now); }
  }
  if (gpsValid && gps.location.age() > 4000) gpsValid = false;
  // GPS time -> system clock (local time = UTC + timezone)
  if (optGpsTime && gpsValid && (!gpsSynced || now - lastGpsSync > 1800000UL) &&
      gps.date.isValid() && gps.time.isValid() && gps.date.year() >= 2024 && gps.time.age() < 1500) {
    struct tm tm; memset(&tm, 0, sizeof(tm));
    tm.tm_year = gps.date.year() - 1900; tm.tm_mon = gps.date.month() - 1; tm.tm_mday = gps.date.day();
    tm.tm_hour = gps.time.hour(); tm.tm_min = gps.time.minute(); tm.tm_sec = gps.time.second();
    time_t utc = mktime(&tm);                      // TZ is UTC on the ESP32, so this is plain UTC
    struct timeval tv = {utc + (time_t)optTz2 * 1800, 0};
    settimeofday(&tv, nullptr); rtcPushTime();
    gpsSynced = true; lastGpsSync = now; dirty = true;
  }
}

// ---------------------------- web-mercator helpers ----------------------------
static double lon2px(double lon, int z) { return (lon + 180.0) / 360.0 * (256.0 * (double)(1 << z)); }
static double lat2px(double lat, int z) {
  double s = sin(lat * M_PI / 180.0);
  return (0.5 - log((1.0 + s) / (1.0 - s)) / (4.0 * M_PI)) * (256.0 * (double)(1 << z));
}
static double px2lon(double px, int z) { return px / (256.0 * (double)(1 << z)) * 360.0 - 180.0; }
static double px2lat(double py, int z) {
  double n = M_PI - 2.0 * M_PI * py / (256.0 * (double)(1 << z));
  return 180.0 / M_PI * atan(0.5 * (exp(n) - exp(-n)));
}

// ---------------------------- tile cache ----------------------------
static void freeTiles() {
  for (auto& t : tiles) if (t.spr) { t.spr->deleteSprite(); delete t.spr; }
  tiles.clear();
}
static TileEnt* tileFind(int z, int x, int y) {
  for (auto& t : tiles) if (t.z == z && t.x == x && t.y == y) { t.used = millis(); return &t; }
  return nullptr;
}
static TileEnt* tileLoad(int z, int x, int y) {
  if (tiles.size() >= 16) {
    size_t oldest = 0; for (size_t i = 1; i < tiles.size(); i++) if (tiles[i].used < tiles[oldest].used) oldest = i;
    if (tiles[oldest].spr) { tiles[oldest].spr->deleteSprite(); delete tiles[oldest].spr; }
    tiles.erase(tiles.begin() + oldest);
  }
  TileEnt t; t.z = (int16_t)z; t.x = x; t.y = y; t.used = millis(); t.spr = nullptr;
  char p[48]; const char* ext[2] = {"jpg", "png"};
  for (int e = 0; e < 2 && !t.spr; e++) {
    snprintf(p, sizeof(p), "/maps/%d/%d/%d.%s", z, x, y, ext[e]);
    if (!SD.exists(p)) continue;
    LGFX_Sprite* s = new LGFX_Sprite(&tft); s->setColorDepth(16); s->setPsram(true);
    if (s->createSprite(256, 256)) {
      bool ok = (e == 0) ? s->drawJpgFile(SD, p, 0, 0) : s->drawPngFile(SD, p, 0, 0);
      if (ok) t.spr = s; else { s->deleteSprite(); delete s; }
    } else delete s;
  }
  tiles.push_back(t);                              // missing tiles are cached too (spr == nullptr)
  return &tiles.back();
}

// ---------------------------- map screen logic ----------------------------
static void mapEnter() {
  mapZmin = 99; mapZmax = -1;
  File d = SD.open("/maps");
  if (d && d.isDirectory()) {
    while (true) {
      File f = d.openNextFile(); if (!f) break;
      if (f.isDirectory()) { String n = f.name(); int z = n.toInt(); if (z > 0 || n == "0") { if (z < mapZmin) mapZmin = z; if (z > mapZmax) mapZmax = z; } }
      f.close();
    }
  }
  if (d) d.close();
  mapHasTiles = (mapZmax >= 0);
  if (!mapHasTiles) { mapZmin = 3; mapZmax = 19; }
  mapZ = constrain(MAP_DEFAULT_Z, mapZmin, mapZmax);
  loadWaypoints();
  if (gpsValid) { mapLat = gpsLat; mapLon = gpsLon; }
  else { mapLat = prefs.getFloat("lat", 0); mapLon = prefs.getFloat("lon", 0); }
  mapFollow = true; wpSel = -1; dirty = true;
}
static void mapLeave() { freeTiles(); }
static void mapZoom(int d) {
  int nz = constrain(mapZ + d, mapZmin, mapZmax);
  if (nz != mapZ) { mapZ = nz; toastMsg("Zoom " + String(mapZ), 700); }
  dirty = true;
}
static void mapResetZoom() { mapZ = constrain(MAP_DEFAULT_Z, mapZmin, mapZmax); toastMsg("Zoom " + String(mapZ), 700); dirty = true; }
static void mapRecenter() {
  wpSel = -1; mapFollow = true;
  if (gpsValid) { mapLat = gpsLat; mapLon = gpsLon; toastMsg("My position", 800); }
  else toastMsg("No GPS fix yet", 1000);
  dirty = true;
}
static void mapSelectWp(int d) {
  int total = (int)wps.size() + 1; if (total <= 1) { toastMsg("No waypoints saved", 1000); return; }
  int idx = ((wpSel + 1 + d) % total + total) % total;
  wpSel = idx - 1;
  if (wpSel < 0) mapRecenter();
  else { mapLat = wps[wpSel].lat; mapLon = wps[wpSel].lon; mapFollow = false; }
  dirty = true;
}
static void mapPan(int dx, int dy) {
  double cx = lon2px(mapLon, mapZ) - dx, cy = lat2px(mapLat, mapZ) - dy;
  mapLon = px2lon(cx, mapZ); mapLat = px2lat(cy, mapZ);
  if (mapLat > 85.0) mapLat = 85.0; if (mapLat < -85.0) mapLat = -85.0;
  mapFollow = false; dirty = true;
}

static void drawMap() {
  g.fillScreen(RGB(28, 32, 40));
  if (mapFollow && wpSel < 0 && gpsValid) { mapLat = gpsLat; mapLon = gpsLon; }
  double cx = lon2px(mapLon, mapZ), cy = lat2px(mapLat, mapZ);
  int n = 1 << mapZ, loadsLeft = 2;
  int tx0 = (int)floor((cx - 160) / 256), tx1 = (int)floor((cx + 160) / 256);
  int ty0 = (int)floor((cy - 113) / 256), ty1 = (int)floor((cy + 113) / 256);
  for (int ty = ty0; ty <= ty1; ty++) {
    if (ty < 0 || ty >= n) continue;
    for (int tx = tx0; tx <= tx1; tx++) {
      int txw = ((tx % n) + n) % n;
      int px = (int)(160 + (tx * 256.0 - cx)), py = (int)(127 + (ty * 256.0 - cy));
      TileEnt* t = tileFind(mapZ, txw, ty);
      if (!t && loadsLeft > 0 && mapHasTiles) { t = tileLoad(mapZ, txw, ty); loadsLeft--; }
      if (t && t->spr) t->spr->pushSprite(&g, px, py);
      else { g.drawRect(px, py, 256, 256, RGB(40, 46, 58)); if (!t && mapHasTiles) animNeeded = true; }
    }
  }
  // trail
  g.setClipRect(0, 14, 320, 226);
  if (trail.size() > 1) {
    bool havePrev = false; int lx = 0, ly = 0;
    for (auto& p : trail) {
      int sx = (int)(160 + (lon2px(p.lon, mapZ) - cx)), sy = (int)(127 + (lat2px(p.lat, mapZ) - cy));
      if (havePrev && sx > -400 && sx < 720 && sy > -400 && sy < 640) { g.drawLine(lx, ly, sx, sy, C_RED); g.drawLine(lx + 1, ly, sx + 1, sy, C_RED); }
      lx = sx; ly = sy; havePrev = true;
    }
  }
  // waypoints
  for (size_t i = 0; i < wps.size(); i++) {
    int sx = (int)(160 + (lon2px(wps[i].lon, mapZ) - cx)), sy = (int)(127 + (lat2px(wps[i].lat, mapZ) - cy));
    bool sel = ((int)i == wpSel);
    g.fillCircle(sx, sy, sel ? 6 : 4, C_YEL); g.drawCircle(sx, sy, sel ? 7 : 5, RGB(20, 20, 20));
    if (sel) { g.setFont(F_UI); g.setTextColor(C_WHITE); g.drawString(wps[i].name, sx + 9, sy - 4); }
  }
  // my position
  if (gpsValid) {
    int ux = (int)(160 + (lon2px(gpsLon, mapZ) - cx)), uy = (int)(127 + (lat2px(gpsLat, mapZ) - cy));
    g.fillCircle(ux, uy, 7, C_WHITE); g.fillCircle(ux, uy, 5, RGB(30, 110, 255));
    if (gpsSpeed > 2.0f) {
      float a = gpsCourse * (float)M_PI / 180.0f;
      g.fillTriangle(ux + (int)(14 * sinf(a)), uy - (int)(14 * cosf(a)),
                     ux + (int)(7 * sinf(a + 2.5f)), uy - (int)(7 * cosf(a + 2.5f)),
                     ux + (int)(7 * sinf(a - 2.5f)), uy - (int)(7 * cosf(a - 2.5f)), RGB(30, 110, 255));
    }
  }
  g.clearClipRect();
  // info overlays
  g.setFont(F_UI);
  char b[64];
  if (!mapHasTiles) {
    g.fillRect(20, 80, 280, 50, RGB(14, 18, 30)); g.drawRect(20, 80, 280, 50, C_YEL);
    g.setTextColor(C_YEL); g.drawString("No map tiles found on the SD card", 44, 90);
    g.setTextColor(C_WHITE); g.drawString("Put them in /maps/{z}/{x}/{y}.jpg", 44, 106);
  }
  g.fillRect(0, 14, 320, 12, RGB(10, 12, 20));
  g.setTextColor(C_ACC); snprintf(b, sizeof(b), "Z%d  %s", mapZ, mapFollow ? "FOLLOW" : "FREE"); g.drawString(b, 4, 17);
  if (wpSel >= 0 && wpSel < (int)wps.size() && gpsValid) {
    double dist = TinyGPSPlus::distanceBetween(gpsLat, gpsLon, wps[wpSel].lat, wps[wpSel].lon);
    double crs = TinyGPSPlus::courseTo(gpsLat, gpsLon, wps[wpSel].lat, wps[wpSel].lon);
    if (dist >= 1000) snprintf(b, sizeof(b), "%s  %.2f km %s", wps[wpSel].name, dist / 1000.0, TinyGPSPlus::cardinal(crs));
    else snprintf(b, sizeof(b), "%s  %d m %s", wps[wpSel].name, (int)dist, TinyGPSPlus::cardinal(crs));
    g.setTextColor(C_YEL); g.drawString(b, 316 - g.textWidth(b), 17);
  } else if (wpSel >= 0 && wpSel < (int)wps.size()) { g.setTextColor(C_YEL); g.drawString(wps[wpSel].name, 316 - g.textWidth(wps[wpSel].name), 17); }
  g.fillRect(0, 216, 320, 24, RGB(10, 12, 20));
  g.setTextColor(C_WHITE);
  snprintf(b, sizeof(b), "%.1f km/h  ALT %dm  SAT %d  HDOP %.1f", gpsSpeed, (int)gpsAlt, gpsSats, gpsHdop);
  g.drawString(b, 4, 219);
  if (gpsValid) { snprintf(b, sizeof(b), "%.5f, %.5f", gpsLat, gpsLon); g.setTextColor(C_DIM); }
  else { snprintf(b, sizeof(b), "Searching satellites (%d)... go outside", gpsSats); g.setTextColor(C_YEL); }
  g.drawString(b, 4, 230);
  drawTopBar("MAP");
}
