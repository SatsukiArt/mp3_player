// ============================================================================
//  hub_link.ino : serial link to the Bluetooth hub (the second ESP32) + the Settings > Bluetooth screen
//    - scans / connects / disconnects Bluetooth earbuds (the hub does the Bluetooth, this chip only gives orders)
//    - receives the earbuds' own buttons: tap = play/pause, double tap = next / previous (what each gesture sends is
//      decided by the earbuds, many can be re-assigned in their app)
//    - mutes the speaker amplifier while earbuds are connected (only if PIN_AMP_SD is wired)
//    - receives the game controller (the hub reads the two 74HC165 chips) and feeds it into the NES / Game Boy input
//    - keeps the clock: takes the time from the hub's DS3231 at start-up and stores the time there when you set it
//  Wiring: S3 GPIO38 (TX) -> hub GPIO16,  S3 GPIO48 (RX) <- hub GPIO17,  GND <-> GND.   (needs HAS_GPS 0: both use UART1)
// ============================================================================
#include "bt_proto.h"
#define PIN_HUB_TX 38
#define PIN_HUB_RX 48

struct BtDev { char mac[18]; char name[33]; int rssi; };
static BtDev btDevs[BT_MAX_DEV];
static int btDevN = 0, btSel = 0, btTop = 0;
static BtHubState btState = BH_IDLE;
static char btName[33] = "", btNote[40] = "";
static bool hubStarted = false, hubUp = false, btScanning = false;
static uint32_t hubLastRx = 0, hubLastPing = 0, btConnectedAt = 0, btScanUntil = 0, btKeyLastMs = 0;
static int btKeyLast = -1;
static uint16_t hubPad = 0;                                    // game controller buttons held right now (BT_PAD_* bits)
static bool hubInGame = false, rtcSynced = false;

static void rtcOnTime(const BtMsg& m);
static void hubSend(const char* s) { if (!hubStarted) return; Serial1.print(s); Serial1.print('\n'); }

static void hubSendMono() { hubSend(optMono ? "MONO 1" : "MONO 0"); }       // the earbuds follow the Mono output option too
static void hubSendAuto() { hubSend((optBt && optBtAuto) ? "AUTO 1" : "AUTO 0"); }   // the hub only reconnects by itself when Bluetooth is on
static void btApplyMute() {                                    // speaker off while earbuds are connected
  if (PIN_AMP_SD < 0) return;
  bool earbuds = optBt && hubUp && btState == BH_CONNECTED;
  gpio_hold_dis((gpio_num_t)PIN_AMP_SD); pinMode(PIN_AMP_SD, OUTPUT); digitalWrite(PIN_AMP_SD, earbuds ? LOW : HIGH);
}
static void hubBegin() {
  if (hubStarted) return;
  Serial1.setRxBufferSize(4096);                           // absorb bursts while SD writes a microphone packet
  Serial1.begin(115200, SERIAL_8N1, PIN_HUB_RX, PIN_HUB_TX);
  gpio_set_pull_mode((gpio_num_t)PIN_HUB_RX, GPIO_PULLUP_ONLY); // an unplugged or unpowered hub must not look like line noise
  hubStarted = true; hubLastRx = millis(); hubLastPing = 0;
  hubSend("PING"); hubSendAuto(); hubSendMono();
}
static void hubRecorderBegin() { hubBegin(); }
static bool hubRecorderReady() { return hubUp; }
static void hubRecorderCommand(bool start) { hubBegin(); hubSend(start ? "REC 1" : "REC 0"); }
static void btSetState(BtHubState st, const char* name) {
  BtHubState old = btState; bool changed = (old != st) || strcmp(btName, name) != 0;
  btState = st; strncpy(btName, name, sizeof(btName) - 1); btName[sizeof(btName) - 1] = 0;
  if (!changed) return;                                        // the hub repeats its state every second
  if (st == BH_CONNECTED && old != BH_CONNECTED) { btConnectedAt = millis(); toastMsg(String("Bluetooth: ") + btName, 1500); }
  else if (st != BH_CONNECTED && old == BH_CONNECTED) toastMsg("Bluetooth disconnected", 1500);
  if ((old == BH_CONNECTED) != (st == BH_CONNECTED)) prefs.putBool("btlive", st == BH_CONNECTED);   // game mode reads this
  btApplyMute(); dirty = true;
}

// ---------------------------- the earbuds' buttons ----------------------------
static void btKeyAction(int code) {
  uint32_t now = millis();
  if (!optBt || hubInGame) return;                           // (in a game the player's audio is not running)
  if (btState == BH_CONNECTED && (int32_t)(now - btConnectedAt) < 1500) return;      // some earbuds send "play" right after connecting
  if (code == btKeyLast && (int32_t)(now - btKeyLastMs) < 300) return;               // the same press reported twice
  btKeyLast = code; btKeyLastMs = now;
  if (screen == S_VIDEO) {                                     // watching a movie: the earbuds control it
    switch (code) {
      case BT_KEY_PLAY: case BT_KEY_PAUSE: videoTogglePause(); break;
      case BT_KEY_STOP:  videoPauseOnly(); break;
      case BT_KEY_NEXT:  videoSeekBy(30000); break;
      case BT_KEY_PREV:  videoSeekBy(-30000); break;
      case BT_KEY_VOLUP: videoVolume(1); break;
      case BT_KEY_VOLDN: videoVolume(-1); break;
      default: break;
    }
    return;
  }
  switch (code) {
    case BT_KEY_PLAY:
    case BT_KEY_PAUSE: togglePause(); break;                   // BOTH toggle: the hub always streams, so earbuds always believe "playing" and send PAUSE even while we are paused
    case BT_KEY_STOP:  if (plActive && !paused && !stoppedEnd) togglePause(); break;
    case BT_KEY_NEXT:  nextTrack(false); break;
    case BT_KEY_PREV:  prevTrack(); break;
    case BT_KEY_VOLUP: setVolume(optVol + 1); break;
    case BT_KEY_VOLDN: setVolume(optVol - 1); break;
    default: break;                                            // mute, fast-forward ... not used
  }
  dirty = true;
}

// ---------------------------- messages from the hub ----------------------------
static void hubHandleLine(const char* line) {
  if (audioRecorderHandleHubLine(line)) { hubLastRx = millis(); return; }
  BtMsg m = btParseMsg(line);
  if (m.t == BM_NONE || m.t == BM_BAD) return;                 // noise on the wire is ignored
  hubLastRx = millis();
  if (!hubUp) {
    hubUp = true; dirty = true; hubSendAuto(); hubSendMono(); if (!optBt) hubSend("DISC");
    audioRecorderHubReady();
  }   // Bluetooth off: make sure the hub is not streaming
  switch (m.t) {
    case BM_STATE:   btSetState(m.st, m.name); break;
    case BM_DEV:
      strcpy(btDevs[m.a].mac, m.mac); strcpy(btDevs[m.a].name, m.name); btDevs[m.a].rssi = m.b;
      if (m.a >= btDevN) btDevN = m.a + 1;
      dirty = true; break;
    case BM_SCANEND: btScanning = false; dirty = true; break;
    case BM_ERR:     strncpy(btNote, m.name, sizeof(btNote) - 1); btNote[sizeof(btNote) - 1] = 0; btScanning = false; toastMsg(String("Hub: ") + m.name, 1800); dirty = true; break;
    case BM_KEY:     btKeyAction(m.a); break;
    case BM_PAD:     hubPad = (uint16_t)m.a; break;
    case BM_TIME:    rtcOnTime(m); break;
    default: break;                                            // READY, PONG, STAT
  }
}
static void hubPoll() {
  if (!hubStarted) return;
  static char line[80]; static int n = 0; static bool over = false;
  static uint8_t frame[66]; static uint8_t frameN = 0;
  while (Serial1.available()) {
    uint8_t b = (uint8_t)Serial1.read();
    if (frameN == 0) {
      if (b == 0xA5) { frame[0] = b; frameN = 1; continue; }
    } else if (frameN == 1) {
      if (b == 0x5A) { frame[1] = b; frameN = 2; continue; }
      frameN = 0;                                       // failed marker: treat both bytes as ordinary line data
      if (!over && n < (int)sizeof(line) - 1) line[n++] = (char)0xA5; else over = true;
    } else {
      frame[frameN++] = b;
      if (frameN == sizeof(frame)) {
        if (frame[4] == 0x01 && frame[5] == 60) {
          hubLastRx = millis(); audioRecorderHandleHubFrame(frame);
        }
        frameN = 0; continue;
      }
      continue;
    }
    char c = (char)b;
    if (c == '\r') continue;
    if (c == '\n') { if (!over && n) { line[n] = 0; hubHandleLine(line); } n = 0; over = false; continue; }
    if (n < (int)sizeof(line) - 1) line[n++] = c; else over = true;
  }
  uint32_t now = millis();
  if (hubUp && (int32_t)(now - hubLastRx) > 3500) { hubUp = false; btScanning = false; hubPad = 0; btSetState(BH_IDLE, ""); dirty = true; }   // hub is off, unplugged or crashed
  if (!hubUp && (int32_t)(now - hubLastPing) > 2000) { hubLastPing = now; hubSend("PING"); }
  if (btScanning && (int32_t)(now - btScanUntil) > 0) { btScanning = false; dirty = true; }
}
static void hubSleep() {                                       // before deep sleep: let the earbuds go
  if (!hubStarted || !optBt) return;
  hubSend("DISC"); Serial1.flush();
}
static void hubGameStart(int rate) {                           // game mode: the hub kept streaming while this chip restarted
  hubInGame = true;                                            // the controller is on the hub, so the link is needed even without Bluetooth
  hubBegin();
  uint32_t t0 = millis();
  while (!hubUp && millis() - t0 < 600) { hubPoll(); delay(5); }       // PING is answered with the current state
  if (hubUp && optBt) { char b[24]; snprintf(b, sizeof(b), "RATE %d", rate); hubSend(b); }
  btApplyMute();
}
// game controller -> NES / Game Boy button bits (A 1, B 2, Select 4, Start 8, Up 16, Down 32, Left 64, Right 128). X and Y repeat A and B.
// L and R (the shoulder buttons) have no NES / Game Boy equivalent: they are carried in hubPad for other uses (video seek, Genesis) and ignored here.
static uint8_t hubPadBits() {
  uint16_t p = hubPad; uint8_t s = 0;
  if (p & (BT_PAD_A | BT_PAD_X)) s |= 0x01;  if (p & (BT_PAD_B | BT_PAD_Y)) s |= 0x02;  if (p & BT_PAD_SELECT) s |= 0x04;  if (p & BT_PAD_START) s |= 0x08;
  if (p & BT_PAD_UP) s |= 0x10;  if (p & BT_PAD_DOWN) s |= 0x20;  if (p & BT_PAD_LEFT) s |= 0x40;  if (p & BT_PAD_RIGHT) s |= 0x80;
  return s;
}
// ---------------------------- clock (DS3231 on the hub) ----------------------------
// The system clock holds the wall-clock time shown on screen, and the DS3231 holds exactly that.
static void rtcOnTime(const BtMsg& m) {
  if (m.a == 1) {                                              // the DS3231 has a valid time
    time_t now = time(nullptr); long diff = (long)((int64_t)m.epoch - (int64_t)now);
    if (!rtcSynced && (!timeIsSet() || diff > 3 || diff < -3)) { struct timeval tv = {(time_t)m.epoch, 0}; settimeofday(&tv, nullptr); toastMsg("Clock set from the DS3231", 1500); dirty = true; }
    rtcSynced = true;
  } else if (m.a == 0 && !rtcSynced && timeIsSet() && hubStarted) {   // the DS3231 lost power or is new: give it our time (m.a == -1 = no chip at all: nothing to do)
    char b[32]; snprintf(b, sizeof(b), "SETTIME %lu", (unsigned long)time(nullptr)); hubSend(b); rtcSynced = true;
  }
}
static void rtcPushTime() {                                    // call after the clock was set by hand (or by GPS)
  if (!hubStarted || !timeIsSet()) return;
  char b[32]; snprintf(b, sizeof(b), "SETTIME %lu", (unsigned long)time(nullptr)); hubSend(b);
}

// ---------------------------- Settings > Bluetooth screen ----------------------------
static int btRows() { return 4 + btDevN + 1; }                 // 0 on/off, 1 auto, 2 scan, 3 disconnect, then the devices, then Back
static void btActivate(int row) {
  if (row == 0) {
    optBt = !optBt; savePrefs();
    if (optBt) { hubBegin(); hubSendAuto(); toastMsg("Bluetooth audio ON", 900); }                   // with auto-connect the hub now reconnects the last earbuds
    else { hubSend("DISC"); hubSendAuto(); btScanning = false; btApplyMute(); toastMsg("Bluetooth audio OFF", 900); }
  } else if (row == 1) {
    optBtAuto = !optBtAuto; savePrefs(); hubSendAuto();
  } else if (row == 2) {
    if (!optBt) { toastMsg("Turn Bluetooth audio ON first", 1500); return; }
    if (!hubUp) { toastMsg("Hub not answering: check wires/power", 1800); return; }
    btDevN = 0; btScanning = true; btScanUntil = millis() + 17000; btNote[0] = 0; hubSend("SCAN");
  } else if (row == 3) {
    hubSend("DISC");
  } else if (row < 4 + btDevN) {
    if (!optBt || !hubUp) { toastMsg("Turn Bluetooth audio ON first", 1500); return; }
    char b[16]; snprintf(b, sizeof(b), "CONN %d", row - 4); hubSend(b);
    toastMsg(String("Connecting: ") + btDevs[row - 4].name, 1500);
  } else screen = S_SETTINGS;
  dirty = true;
}
static void btInput(int dN, bool press, bool back) {
  if (back) { screen = S_SETTINGS; dirty = true; return; }
  if (dN) { btSel = constrain(btSel + dN, 0, btRows() - 1); dirty = true; }
  if (press) btActivate(btSel);
}
static void btTouch(int y) {
  if (y < 48) return;
  int row = btTop + (y - 48) / 16;
  if (row >= 0 && row < btRows()) { btSel = row; btActivate(row); }
}
static void drawBt() {
  g.fillScreen(C_BG); drawTopBar("BLUETOOTH"); g.setFont(F_UI);
  g.setTextColor(C_DIM); g.drawString("Hub:", 12, 20);
  g.setTextColor(hubUp ? C_ACC : (hubStarted ? C_RED : C_DIM));
  g.drawString(hubUp ? "connected" : (hubStarted ? "NOT FOUND (check wires + power)" : "not started (turn Bluetooth on)"), 60, 20);
  String st = String(btStateName(btState)); if (btName[0]) st += String(": ") + btName; if (btNote[0]) st += String("  [") + btNote + "]";
  g.setTextColor(C_DIM); g.drawString("State:", 12, 32);
  g.setTextColor(btState == BH_CONNECTED ? C_ACC : (btState == BH_FAILED ? C_RED : C_WHITE)); g.drawString(st.c_str(), 60, 32);
  const int VIS = 12, rows = btRows();
  if (btSel < btTop) btTop = btSel; if (btSel >= btTop + VIS) btTop = btSel - VIS + 1; if (btTop < 0) btTop = 0;
  for (int r = 0; r < VIS; r++) {
    int idx = btTop + r; if (idx >= rows) break;
    int y = 48 + r * 16; bool sel = (idx == btSel);
    if (sel) { g.fillRect(0, y, 320, 15, C_BAND); g.fillRect(0, y, 3, 15, C_ACC); }
    String label, value; bool onoff = false;
    if (idx == 0) { label = "Bluetooth audio"; value = optBt ? "ON" : "OFF"; onoff = true; }
    else if (idx == 1) { label = "Auto-connect"; value = optBtAuto ? "ON" : "OFF"; onoff = true; }
    else if (idx == 2) { label = "Scan for earbuds"; value = btScanning ? "scanning..." : (btDevN ? String(btDevN) + " found" : "press"); }
    else if (idx == 3) { label = "Disconnect"; value = (btState == BH_CONNECTED && btName[0]) ? String(btName) : String("-"); }
    else if (idx < 4 + btDevN) {
      const BtDev& d = btDevs[idx - 4]; bool cur = (btState == BH_CONNECTED && !strcmp(btName, d.name));
      label = String(cur ? "* " : "  ") + String(d.name).substring(0, 24);
      int bars = d.rssi > -50 ? 5 : d.rssi > -60 ? 4 : d.rssi > -70 ? 3 : d.rssi > -80 ? 2 : 1; value = "[";
      for (int k = 0; k < 5; k++) value += (k < bars) ? '#' : '-'; value += "] " + String(d.rssi);
    } else label = "Back";
    g.setTextColor(sel ? C_WHITE : C_DIM); g.drawString(label.c_str(), 12, y + 4);
    if (value.length()) { g.setTextColor(sel ? C_ACC : C_DIM); g.drawString(value.c_str(), 312 - g.textWidth(value.c_str()), y + 4); }
    (void)onoff;
  }
}
