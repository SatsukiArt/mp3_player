// ============================================================================
//  browser : directory listing, navigation, options menu, go-to menu, delete
// ============================================================================

static String joinPath(const String& d, const String& n) { return d == "/" ? String("/") + n : d + "/" + n; }
static String baseName(const String& p) { int i = p.lastIndexOf('/'); return p.substring(i + 1); }
static String stripExt(const String& n) { int i = n.lastIndexOf('.'); return i > 0 ? n.substring(0, i) : n; }

static bool isHiddenName(const String& n) { return n.length() && (n[0] == '.' || n == "System Volume Information"); }
static String extOf(const String& n) {
  int d = n.lastIndexOf('.'); if (d < 0) return String("");
  String e = n.substring(d + 1); e.toLowerCase(); return e;
}
static bool isAudioName(const String& n) {
  String e = extOf(n);
  return e == "mp3" || e == "flac" || e == "wav" || e == "aac" || e == "m4a" || e == "ogg" || e == "opus";
}
static bool isNesName(const String& n) { return extOf(n) == "nes"; }
static bool isGbName(const String& n) { String e = extOf(n); return e == "gb" || e == "gbc"; }
static bool isVideoName(const String& n) { String e = extOf(n); return e == "idx" || e == "h264"; } // MJPEG index or optional H.264 elementary stream
static bool isImageName(const String& n) {
  String e = extOf(n);
  return e == "jpg" || e == "jpeg" || e == "png" || e == "gif";
}

// lists folders + audio + image files, folders first, case-insensitive
static bool listDir(const String& path, std::vector<Entry>& out, bool hidden) {
  File d = SD.open(path.length() ? path.c_str() : "/");
  if (!d) return false;
  if (!d.isDirectory()) { d.close(); return false; }
  while (out.size() < 2500) {
    File f = d.openNextFile(); if (!f) break;
    String n = f.name(); bool isd = f.isDirectory(); f.close();
    if (!hidden && (isHiddenName(n) || (path == "/" && n == "config"))) continue;
    bool im = !isd && isImageName(n);
    if (!isd && !im && !isAudioName(n) && !isNesName(n) && !isGbName(n) && !isVideoName(n)) continue;
    out.push_back({n, isd, im});
  }
  d.close();
  {                                                            // a movie's sound (name.mp3 next to name.idx) belongs to the movie: not listed, not a song, not in shuffle
    std::vector<String> movies;
    for (auto& e : out) if (!e.dir && !e.img && isVideoName(e.name)) { String b = e.name.substring(0, e.name.lastIndexOf('.')); b.toLowerCase(); movies.push_back(b); }
    if (!movies.empty()) out.erase(std::remove_if(out.begin(), out.end(), [&](const Entry& e) {
      if (e.dir || e.img || extOf(e.name) != "mp3") return false;
      String b = e.name.substring(0, e.name.lastIndexOf('.')); b.toLowerCase();
      for (auto& m : movies) if (m == b) return true;
      return false; }), out.end());
  }
  std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) {
    if (a.dir != b.dir) return a.dir;
    return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
  });
  return true;
}

// collects AUDIO files of a folder (optionally with subfolders) into `playlist`
static void collectDir(const String& dir, bool rec, int depth) {
  if (depth > 8 || playlist.size() >= 3000) return;
  std::vector<Entry> v; if (!listDir(dir, v, optHidden)) return;
  for (auto& e : v) if (!e.dir && !e.img && !isNesName(e.name) && !isGbName(e.name) && !isVideoName(e.name) && playlist.size() < 3000) playlist.push_back(joinPath(dir, e.name));
  if (rec) for (auto& e : v) if (e.dir) collectDir(joinPath(dir, e.name), rec, depth + 1);
}

static void refreshDir(const String& selectName) {
  items.clear();
  if (curDir != "/") items.push_back({String(".."), true, false});
  std::vector<Entry> v; listDir(curDir, v, optHidden);
  items.insert(items.end(), v.begin(), v.end());
  selIdx = 0;
  if (selectName.length()) for (size_t i = 0; i < items.size(); i++) if (items[i].name == selectName) { selIdx = (int)i; break; }
  scrollPos = (float)selIdx; selSince = millis(); dirty = true;
}
static void browserMoveSelection(int delta, uint32_t now) {
  int count = (int)items.size(); if (!count || !delta) return;
  int next = (selIdx + delta % count) % count; if (next < 0) next += count;
  if (next != selIdx) { selIdx = next; selSince = now; dirty = true; }
}
static void goUp() {
  String child = baseName(curDir); int i = curDir.lastIndexOf('/');
  curDir = (i <= 0) ? String("/") : curDir.substring(0, i);
  refreshDir(child);
}

// playing a file => playlist is ONLY the audio files of that file's folder
static void startFromFile(const String& fullPath) {
  if (isNesName(fullPath)) { launchNes(fullPath); return; }          // .nes = start the NES emulator
  if (isGbName(fullPath)) { launchRetro(fullPath, "gb_rom"); return; }   // .gb / .gbc = Game Boy (Pokemon...)
  if (isVideoName(fullPath)) { startVideo(fullPath); return; }          // .idx = MJPEG, .h264 = optional software-decoded H.264 test
  playlist.clear(); collectDir(curDir, false, 0);
  int idx = 0; for (size_t i = 0; i < playlist.size(); i++) if (playlist[i] == fullPath) { idx = (int)i; break; }
  if (playlist.empty()) { toastMsg("No music here", 1200); return; }
  plSrcDir = curDir; plSrcRec = false;
  startPlaylist(idx, curDir == "/" ? String("/") : baseName(curDir));
}
static void startFromFolder(const String& dir, bool rec) {
  playlist.clear(); collectDir(dir, rec, 0);
  if (playlist.empty()) { toastMsg("No music found", 1200); return; }
  plSrcDir = dir; plSrcRec = rec;
  startPlaylist(optShuffle ? (int)(esp_random() % playlist.size()) : 0, baseName(dir) + (rec ? " (all)" : ""));
}
static void openViewerFor(const String& file) {
  imgList.clear(); std::vector<Entry> v; listDir(curDir, v, optHidden);
  int idx = 0;
  for (auto& e : v) if (e.img) { if (e.name == file) idx = (int)imgList.size(); imgList.push_back(joinPath(curDir, e.name)); }
  if (imgList.empty()) return;
  imgIdx = idx; backTo = S_BROWSER; screen = S_VIEWER; loadImage(imgList[imgIdx]); dirty = true;
}
static void activateItem() {
  if (items.empty()) return;
  Entry e = items[selIdx];
  if (e.name == "..") goUp();
  else if (e.dir) { curDir = joinPath(curDir, e.name); refreshDir(""); }
  else if (e.img) openViewerFor(e.name);
  else startFromFile(joinPath(curDir, e.name));
}

static bool delRec(const String& path) {
  File d = SD.open(path); if (!d) return false;
  if (!d.isDirectory()) { d.close(); return SD.remove(path); }
  while (true) {
    File e = d.openNextFile(); if (!e) break;
    String p = joinPath(path, e.name()); bool isd = e.isDirectory(); e.close();
    d.close();
    bool ok = isd ? delRec(p) : SD.remove(p);
    if (!ok) return false;
    d = SD.open(path); if (!d) return false;
  }
  d.close(); return SD.rmdir(path);
}
static void doDelete() {
  String full = joinPath(curDir, menuTarget.name); int oldIdx = selIdx;
  if (plActive) {
    bool hit = false;
    for (auto& p : playlist) if (p == full || p.startsWith(full + "/")) { hit = true; break; }
    if (hit) { clearPlaylist(); delay(200); }
  }
  screen = S_BROWSER; drawBusy("Deleting...");
  bool ok = menuTarget.dir ? delRec(full) : SD.remove(full);
  refreshDir(""); selIdx = std::min(oldIdx, (int)items.size() - 1); if (selIdx < 0) selIdx = 0; scrollPos = (float)selIdx;
  toastMsg(ok ? "Deleted" : "Delete failed!", 1500);
}
static void confirmActivate() {
  if (confirmSel == 1) {
    if (confirmIsDir && confirmStep == 1) { confirmStep = 2; confirmSel = 0; dirty = true; }
    else doDelete();
  } else { screen = S_BROWSER; dirty = true; }
}

// ---------------------------- screen switching ----------------------------
static void gotoScreen(Screen s) {
  Screen from = (screen == S_MENU) ? menuBg : screen;
  if (from == S_VIEWER && s != S_VIEWER) freeImage();
  if (from == S_MAP && s != S_MAP) mapLeave();
  if (s == S_MAP) {
    backTo = (from == S_PLAYER) ? S_PLAYER : S_BROWSER;
    mapEnter();
  }
  if (s == S_PLAYER && !plActive) { toastMsg("Nothing playing", 900); screen = from; dirty = true; return; }
  screen = s; dirty = true;
}

// ---------------------------- menus ----------------------------
static void openSettings() {
  prevScreen = (screen == S_MENU) ? menuBg : screen;
  screen = S_SETTINGS; setSel = 0; editMode = EM_NONE; dirty = true;
}
static void openOptions() {                         // Encoder 2 press in the file list
  if (items.empty()) menuTarget = Entry{String(".."), true, false}; else menuTarget = items[selIdx];
  menuItems.clear(); menuSel = 0; menuKind = MK_ITEM; menuBg = S_BROWSER;
  menuHeader = menuTarget.name == ".." ? String("Options") : menuTarget.name;
  if (menuTarget.name != "..") {
    if (menuTarget.dir) { menuItems.push_back({"Play folder + subfolders", M_PLAYALL}); menuItems.push_back({"Play this folder only", M_PLAYDIR}); }
    else if (menuTarget.img) menuItems.push_back({"Open image", M_OPEN});
    else menuItems.push_back({"Play", M_PLAY});
    menuItems.push_back({"Delete...", M_DELETE});
  }
  if (plActive) menuItems.push_back({"Now playing", M_NOWPLAY});
  menuItems.push_back({String("Show hidden files: ") + (optHidden ? "ON" : "OFF"), M_HIDDEN});
  menuItems.push_back({"Settings", M_SETTINGS});
  menuItems.push_back({"Cancel", M_CANCEL});
  screen = S_MENU; dirty = true;
}
static void openGoto() {                            // Encoder 1 long press
  Screen cur = (screen == S_MENU) ? menuBg : screen;
  menuItems.clear(); menuSel = 0; menuKind = MK_GOTO; menuBg = cur; menuHeader = "Go to";
  if (cur != S_BROWSER) menuItems.push_back({"Files", M_GOFILES});
  if (plActive && cur != S_PLAYER) menuItems.push_back({"Now playing", M_GOPLAYER});
  if (cur != S_MAP) menuItems.push_back({"GPS map", M_GOMAP});
  if (cur != S_RECORDER) menuItems.push_back({"Voice recorder", M_GOREC});
  if (cur == S_MAP) {
    menuItems.push_back({"Save waypoint here", M_WPADD});
    if (wpSel >= 0) menuItems.push_back({"Delete selected waypoint", M_WPDEL});
    menuItems.push_back({recOn ? "Stop recording track" : "Record track to SD", M_REC});
    menuItems.push_back({"Clear trail", M_CLEARTRAIL});
  }
  menuItems.push_back({"Settings", M_SETTINGS});
  menuItems.push_back({"Cancel", M_CANCEL});
  screen = S_MENU; dirty = true;
}
static void optionsSelect() {
  int id = menuItems[menuSel].id; String full = joinPath(curDir, menuTarget.name);
  Screen bg = menuBg; screen = bg; dirty = true;     // default: just close the menu
  switch (id) {
    case M_PLAYALL:  startFromFolder(full, true); break;
    case M_PLAYDIR:  startFromFolder(full, false); break;
    case M_PLAY:     startFromFile(full); break;
    case M_OPEN:     openViewerFor(menuTarget.name); break;
    case M_DELETE:   confirmIsDir = menuTarget.dir; confirmStep = 1; confirmSel = 0; screen = S_CONFIRM; break;
    case M_HIDDEN:   optHidden = !optHidden; savePrefs();
                     refreshDir(menuTarget.name == ".." ? String("") : menuTarget.name);
                     toastMsg(String("Hidden files ") + (optHidden ? "shown" : "hidden"), 1000); break;
    case M_SETTINGS: openSettings(); break;
    case M_NOWPLAY:
    case M_GOPLAYER: gotoScreen(S_PLAYER); break;
    case M_GOFILES:  gotoScreen(S_BROWSER); break;
    case M_GOMAP:    gotoScreen(S_MAP); break;
    case M_GOREC:    audioRecorderEnter(); break;
    case M_WPADD:    mapAddWp(); break;
    case M_WPDEL:    mapDelWp(); break;
    case M_REC:      mapToggleRec(); break;
    case M_CLEARTRAIL: trail.clear(); toastMsg("Trail cleared", 900); break;
    default: break;
  }
}
