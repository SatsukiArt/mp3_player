/*
  ESP32-S3 (N16R8)  MP3 PLAYER + IMAGE VIEWER + OFFLINE GPS MAP        v2.0
  ---------------------------------------------------------------------------
  Put ALL the .ino files of this folder together in one sketch folder named
  "mp3_player". Tabs: mp3_player (this file: config/state/setup/loop),
  audio_engine, browser, gps_map, input_power, screens, viewer.

  Libraries : LovyanGFX, ESP32-audioI2S (schreibfaul1, 3.0.x), TinyGPSPlus
  Board     : ESP32S3 Dev Module | PSRAM: OPI PSRAM | Flash: 16MB |
              Partition: 16MB (3MB APP / 9.9MB FATFS) | core 3.x

  CONTROLS
   Encoder 1 (navigation) : rotate = scroll / move / next image / waypoint
                            (player: 3 clicks within 2 s = next / previous song, 1 s cooldown;
                             hold + rotate = choose a player button)
                            press  = open / select / activate
                            long   = "Go to" menu (Files, Player, Map ...)
   Encoder 2 (volume)     : rotate = volume (hold + rotate = seek in player)
                            press  = options menu (files) / play-pause (player)
                            long   = Settings
     in IMAGE VIEWER and MAP: rotate = zoom, press = reset zoom,
                              hold + rotate = volume
     image viewer: Enc1 rotate = next/prev image, Enc1 press = recenter
     map         : Enc1 rotate = waypoints,        Enc1 press = my position
   Button (GPIO13)        : short = back,   hold 3 s = deep sleep
   NES games              : pick a .nes file (see nes_core.ino); Back button = pause menu
   Touch                  : drag image/map, tap progress bar / controls / rows

  TEST MODE (TEST_BUTTONS 1, HAS_TOUCH 0): only ESP32 + TFT/SD + 7 push buttons.
  Wire one leg of each button to the GPIO, the other leg to GND:
     GPIO1  Nav up      GPIO2  Nav down     GPIO21 Nav press (hold = Go-to menu)
     GPIO41 Vol -       GPIO40 Vol +        GPIO39 Vol press (options / play-pause, hold = Settings)
     GPIO13 Back (short = back, hold 3 s = deep sleep)
  Holding Nav/Vol buttons auto-repeats. Set TEST_BUTTONS to 0 for the real encoders.
*/

#define VIDEO_H264_EXPERIMENT 1 // requires codec-h264-ESP32S3; MJPEG stays available as a separate path
#include <Arduino.h>
#if VIDEO_H264_EXPERIMENT
#include <H264Decoder.h> // included here so Arduino's generated function prototypes see its callback type
#endif
#include <SPI.h>
#include <SD.h>
#include <Preferences.h>
#include <vector>
#include <algorithm>
#include <math.h>
#include <sys/time.h>
#include <time.h>
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_sleep.h"
#include "driver/i2s_std.h"
#include "Audio.h"
#include <TinyGPSPlus.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include "compat.h"         // helpers for different versions of the audio library
#include "types.h"          // shared types (must come before any function: Arduino auto-prototypes use them)
#include "audio_mix.h"      // stereo -> mono mix for the Mono output option
#include "video_index.h"    // movie player: frame index reader and the seek / sync logic (both tested on a PC)
#include "video_core.h"
#include "bt_proto.h"      // Bluetooth hub protocol (same file as in the bt_hub sketch); its types are used by function signatures

// S3 recorder page and its narrow integration points with the hub UART.
static void audioRecorderEnter();
static void audioRecorderToggle();
static void audioRecorderStop();
static void audioRecorderShutdown();
static void audioRecorderTick();
static void audioRecorderHubReady();
static bool audioRecorderHandleHubLine(const char* line);
static void audioRecorderHandleHubFrame(const uint8_t* frame);
static void hubRecorderBegin();
static bool hubRecorderReady();
static void hubRecorderCommand(bool start);
static void drawAudioRecorder();
static void hubPoll();
static bool videoH264Active();
static bool videoH264Start(const String& path);
static void videoH264Launch(const String& path);
static bool videoH264Standalone();
static void videoH264Exit();
static void videoH264StandaloneMain(const String& path);
static void videoTick();
static void videoH264Stop();
static void videoH264TogglePause();
static void videoH264PauseOnly();
static void videoH264SeekNotice();
static bool videoH264BackAllowed();
static bool videoH264ErrorActive();
static void videoH264Tick();
static void videoH264AudioEvent(uint8_t ev, uint32_t seq);
static void videoH264SeekBy(int32_t seconds);
static void videoH264SeekTo(uint32_t seconds);
static uint16_t h264PadPrev = 0;
static void audioTask(void*);
static void configInit();
static bool loadTouchCal();

#if VIDEO_H264_EXPERIMENT
SET_LOOP_TASK_STACK_SIZE(32 * 1024); // software H.264's first-frame decode uses a deeper call stack
#else
SET_LOOP_TASK_STACK_SIZE(16 * 1024);
#endif

// ============================ CONFIG ============================
#define FW_VERSION    "2.0"
#define DEVICE_NAME   "ESP32 MP3 Player"
#define DEVICE_OWNER  "Satsuki"
// QR code on the About page: put your own image at /config/qr.png on the SD card (see Settings > About)
#define LOGO_SCALE    1          // text size of the ASCII logo
#define HAS_TOUCH     1          // touch wired (T_CS 42, T_DO 47). Run Settings > Calibrate touch once
#define HAS_GPS       0          // 1 once the GY-GPS6MV2 is wired (needs PIN_GPS_RX / PIN_GPS_TX below)
#define MAP_DEFAULT_Z 16         // default map zoom ("normal size")
#define MAXPIX        1500000    // max decoded image pixels (RGB565 in PSRAM)
#define TEST_BUTTONS  0          // 0 = real EC11 encoders (1 = 7 push buttons test mode)
#define BL_INVERT     1          // backlight PWM: 1 = via PNP transistor, 0 = LED pin straight to GPIO14

// ==================== PIN MAP (2x EC11 + 1 button + touch, no GPS) ====================
//  Only "safe" GPIOs are used: no strapping (0,3,45,46), USB (19,20), UART0 (43,44),
//  flash/PSRAM (26-37) and no onboard-LED pins (38,48).
//   TFT   : SCK 12 | MOSI(SDI) 11 | DC 9 | CS 10 | RST 8 | LED(backlight) 14   (MISO/SDO not connected)
//   SD    : CS 15 | MOSI 17 | MISO 16 | SCK 18                    (the SD slot on the TFT module)
//   PCM5102: BCK 4 | LCK(WS) 5 | DIN 6                            (SCK pin of the PCM5102 -> GND)
//   Enc 1 (navigation) : A 1 | B 2 | SW 21       (EC11 middle pin -> GND)
//   Enc 2 (volume)     : A 41 | B 40 | SW 39     (EC11 middle pin -> GND)
//   Button (back/sleep): 13 -> GND
//   Battery divider    : 7  (100k/100k + 100nF)
//   Touch (XPT2046)    : T_CS 42 | T_DO 47 | T_CLK -> GPIO12 and T_DIN -> GPIO11 (shared with the TFT) | T_IRQ not connected
//   Free               : 38, 48 (left unused: onboard RGB LED pins on some boards)
// ---- TFT (SPI2) ----
#define PIN_TFT_SCLK 12
#define PIN_TFT_MOSI 11
#define PIN_TFT_DC   9
#define PIN_TFT_CS   10
#define PIN_TFT_RST  8
#define PIN_TFT_BL   14          // through PNP transistor => PWM inverted
// ---- Touch (XPT2046, shares SCLK/MOSI with the TFT) ----
#define PIN_TCH_CS   42          // T_CS
#define PIN_TCH_DO   47          // T_DO (touch MISO). T_CLK shares GPIO12, T_DIN shares GPIO11
// ---- SD (SPI3 / HSPI) ----
#define PIN_SD_CS    15
#define PIN_SD_MOSI  17
#define PIN_SD_MISO  16
#define PIN_SD_SCK   18
// ---- PCM5102 (I2S) ----
#define PIN_I2S_BCK  4
#define PIN_I2S_WS   5
#define PIN_I2S_DOUT 6
// ---- Controls ----
#define PIN_EN_A  2              // Encoder 1 = navigation
#define PIN_EN_B  1
#define PIN_EN_SW 21
#define PIN_EV_A  40             // Encoder 2 = volume / zoom
#define PIN_EV_B  41
#define PIN_EV_SW 39
#define PIN_BTN   13             // back / deep-sleep (RTC GPIO => can wake the chip)
// ---- GPS (GY-GPS6MV2) ----
#define PIN_GPS_RX -1            // unused (HAS_GPS 0). <- GPS TXD, e.g. 47
#define PIN_GPS_TX -1            // unused (HAS_GPS 0). -> GPS RXD, e.g. 48
// ---- Misc ----
#define PIN_BAT     7            // 100k/100k divider + 100nF to GND
#define PIN_AMP_SD  -1           // optional: PAM8302 SD pin (e.g. 45): the speaker is muted while Bluetooth earbuds are connected. -1 = not wired

#define ENC_STEPS 4              // quadrature counts per click (use 2 if a click skips 2 items)
#define ENC_DIR   1              // -1 reverses rotation

// ============================ DISPLAY CONFIG ============================
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9341 _panel;
  lgfx::Bus_SPI _bus;
  lgfx::Light_PWM _light;
#if HAS_TOUCH
  lgfx::Touch_XPT2046 _touch;
#endif
public:
  LGFX() {
    { auto c = _bus.config();
      c.spi_host = SPI2_HOST; c.spi_mode = 0;
      c.freq_write = 40000000; c.freq_read = 16000000;
      c.spi_3wire = false; c.use_lock = true; c.dma_channel = SPI_DMA_CH_AUTO;
      c.pin_sclk = PIN_TFT_SCLK; c.pin_mosi = PIN_TFT_MOSI; c.pin_miso = -1; c.pin_dc = PIN_TFT_DC;
      _bus.config(c); _panel.setBus(&_bus); }
    { auto c = _panel.config();
      c.pin_cs = PIN_TFT_CS; c.pin_rst = PIN_TFT_RST; c.pin_busy = -1;
      c.panel_width = 240; c.panel_height = 320; c.offset_x = 0; c.offset_y = 0; c.offset_rotation = 0;
      c.readable = false; c.invert = false; c.rgb_order = false; c.dlen_16bit = false;
      c.bus_shared = true;
      _panel.config(c); }
    { auto c = _light.config();
      c.pin_bl = PIN_TFT_BL; c.invert = (BL_INVERT != 0); c.freq = 5000; c.pwm_channel = 7;
      _light.config(c); _panel.setLight(&_light); }
#if HAS_TOUCH
    { auto c = _touch.config();
      c.x_min = 300; c.x_max = 3900; c.y_min = 200; c.y_max = 3700;
      c.pin_int = -1; c.bus_shared = true; c.offset_rotation = 0;
      c.spi_host = SPI2_HOST; c.freq = 1000000;
      c.pin_sclk = PIN_TFT_SCLK; c.pin_mosi = PIN_TFT_MOSI; c.pin_miso = PIN_TCH_DO; c.pin_cs = PIN_TCH_CS;
      _touch.config(c); _panel.setTouch(&_touch); }
#endif
    setPanel(&_panel);
  }
};

// ============================ COLORS / FONTS ============================
#define RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | (((b) & 0xFF) >> 3)))
const uint16_t C_BG = RGB(6, 8, 14), C_BAR = RGB(22, 26, 38), C_BAND = RGB(18, 24, 40);
const uint16_t C_ACC = RGB(80, 200, 255), C_WHITE = 0xFFFF, C_DIM = RGB(110, 116, 132);
const uint16_t C_DARK = RGB(50, 55, 70), C_RED = RGB(255, 90, 90), C_GRN = RGB(90, 220, 120), C_YEL = RGB(255, 205, 90);
const uint16_t C_EYE = RGB(0, 232, 250);

#define F_UI  (&fonts::Font0)                    // ASCII 6x8, text size 1
#define F_SEL (&fonts::lgfxJapanGothicP_16)      // selected item (UTF-8 / Japanese)
#define F_NRM (&fonts::lgfxJapanGothicP_12)      // other items, lyrics, titles

// ============================ GLOBAL STATE ============================
LGFX tft;
LGFX_Sprite g(&tft);        // full-screen back buffer
LGFX_Sprite cover(&tft);    // 96x96 album art
LGFX_Sprite img(&tft);      // image viewer bitmap
Audio audio;
SPIClass sdSPI(HSPI);
Preferences prefs;
TinyGPSPlus gps;
HardwareSerial gpsSerial(1);
String devName = DEVICE_NAME, devOwner = DEVICE_OWNER, qrCaption;   // can be changed in /config/settings.cfg
bool cfgReady = false;                                          // true once the SD card is mounted and /config exists

// settings
uint8_t optBright = 80, optVol = 12, optRep = 0, optSleep = 2, optLyr = 1;   // optLyr: 0 = off, 1 = Lyric 1, 2 = Lyric 2
uint8_t optIdleAction = 0;                                           // 0 = turn off, 1 = show a 10 s clock, 2 = animated robot eyes
uint8_t optRot = 0;                                                // 0 = normal, 1 = screen rotated 180 degrees
int8_t optTz2 = 14;                              // timezone in half hours (14 = UTC+7)
bool optHidden = false, optMono = true, optShuffle = false, optGpsTime = true;
bool optBt = false, optBtAuto = true;          // Bluetooth earbuds through the hub: on/off, reconnect to the last pair automatically
const uint16_t SLEEP_S[5] = {0, 15, 30, 60, 300};

// input
Enc eN = {PIN_EN_A, PIN_EN_B, 0, 0, 0}, eV = {PIN_EV_A, PIN_EV_B, 0, 0, 0};
Btn bN, bV, bB;
TouchState tch;
bool tchSwallow = false;
DRAM_ATTR static const int8_t ENC_TAB[16] = {0,-1,1,0, 1,0,0,-1, -1,0,0,1, 0,1,-1,0};

// audio task <-> UI
QueueHandle_t audioQ;
volatile bool audioMonoMix = false;                    // audio-task state read by the I2S processing callback
volatile uint32_t gCur = 0, gDur = 0, gEvtSeq = 0, gSampleRate = 44100;
volatile uint8_t gEvt = 0;                       // 1 = track ended, 2 = failed to open
volatile int16_t vizRing[2048];
volatile uint32_t vizHead = 0, vizLastMs = 0;
volatile uint8_t vizHook = 0;                    // 1 = the ESP32-audioI2S 3.x PCM callback
bool vizLive = false;                            // true = bars are a real spectrum (FFT), false = plain level meter
float vizBar[24], vizPeak[24];

// UI
Screen screen = S_BROWSER, prevScreen = S_BROWSER, backTo = S_BROWSER, menuBg = S_BROWSER;
bool dirty = true, animNeeded = false, screenOff = false, sleepRequested = false;
IdleDisplayMode idleDisplayMode = IDLE_NONE;
IdleExpression idleExpr = IDLE_EXPR_NORMAL;
bool idleBlinking = false;
uint32_t idleDisplaySince = 0, idleNextExpr = 0, idleExprSince = 0, idleExprUntil = 0;
uint32_t idleNextBlink = 0, idleBlinkSince = 0;
int8_t idleLookX = 0, idleLookY = 0;
uint32_t lastDraw = 0, lastInput = 0, lastBatt = 0, prefsDirtyAt = 0;
String toast; uint32_t toastUntil = 0;
int battMv = 0, battPct = 0;

// browser
String curDir = "/";
std::vector<Entry> items;
int selIdx = 0, dragAcc = 0; float scrollPos = 0; uint32_t selSince = 0;
static const int LIST_CY = 106, ROW_H = 24;

// menus / settings
std::vector<MItem> menuItems; int menuSel = 0, menuKind = MK_ITEM; String menuHeader; Entry menuTarget;
int menuX = 0, menuY = 0, menuW = 0;
int confirmSel = 0, confirmStep = 1; bool confirmIsDir = false;
int setSel = 0, editMode = EM_NONE, aboutPage = 0;
int tmpH = 0, tmpM = 0, tmpD = 1, tmpMo = 1, tmpY = 2026;
bool needRefresh = false;

// playlist / player
std::vector<String> playlist; std::vector<uint16_t> order;
int ordPos = 0, focus = 4, failCount = 0;
bool plActive = false, paused = false, stoppedEnd = false, plSrcRec = false, coverOk = false;
uint32_t trackSeq = 0, trackT0 = 0;
String plName, plSrcDir, curPath, trTitle, trArtist, trAlbum;
std::vector<LyLine> lyr; bool lySynced = false, lyManual = false; int lyManualIdx = 0;
String lyRaw[2], lyName[2]; int lyCount = 0;                      // up to 2 embedded lyrics frames of the current track
bool seekPending = false, barDrag = false; uint32_t seekTarget = 0, seekDeadline = 0;
uint32_t lastTrackChangeMs = 0, swipeT0 = 0; int swipeCount = 0, swipeDir = 0;   // song-change gesture + cooldown

// image viewer
std::vector<String> imgList; int imgIdx = 0, imgW = 0, imgH = 0, imgAngle = 0;
bool imgOk = false, imgIsGif = false; String imgErr;
float vwZoom = 1, vwFit = 1, vwPanX = 0, vwPanY = 0; uint32_t vwInfoUntil = 0;

// GPS / map
bool gpsValid = false, mapHasTiles = false, mapFollow = true, recOn = false;
double gpsLat = 0, gpsLon = 0, mapLat = 0, mapLon = 0;
float gpsSpeed = 0, gpsAlt = 0, gpsCourse = 0, gpsHdop = 99;
int gpsSats = 0, mapZ = 16, mapZmin = 0, mapZmax = 0, wpSel = -1;
std::vector<Waypoint> wps; std::vector<TrkPt> trail;

// ============================ SMALL SHARED HELPERS ============================
static int u8len(uint8_t b) { if (b < 0x80) return 1; if ((b >> 5) == 6) return 2; if ((b >> 4) == 14) return 3; if ((b >> 3) == 30) return 4; return 1; }
static String fmtTime(uint32_t s) { char b[12]; snprintf(b, sizeof(b), "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60)); return String(b); }
static void toastMsg(const String& s, uint32_t ms) { toast = s; toastUntil = millis() + ms; dirty = true; }
static void applyBrightness() { tft.setBrightness((uint8_t)(optBright * 255 / 100)); }
static bool timeIsSet() { return time(nullptr) > 1700000000; }
static String timeStr() {
  if (!timeIsSet()) return String("--:--");
  time_t t = time(nullptr); struct tm tm; localtime_r(&t, &tm);
  char b[8]; snprintf(b, sizeof(b), "%02d:%02d", tm.tm_hour, tm.tm_min); return String(b);
}
static String dateStr() {
  if (!timeIsSet()) return String("");
  time_t t = time(nullptr); struct tm tm; localtime_r(&t, &tm);
  char b[16]; strftime(b, sizeof(b), "%d %b %y", &tm); return String(b);
}

static void loadPrefs() {
  prefs.begin("mp3", false);
  optBright = prefs.getUChar("br", 80); if (optBright < 5) optBright = 5; if (optBright > 100) optBright = 100;
  optVol = prefs.getUChar("vol", 12); optRep = prefs.getUChar("rep", 0); optSleep = prefs.getUChar("slp", 2);
  optLyr = prefs.getUChar("lyr", 1); if (optLyr > 2) optLyr = 1;
  optIdleAction = prefs.getUChar("ia", 0); if (optIdleAction > 2) optIdleAction = 0;
  optRot = prefs.getUChar("rot", 0) ? 1 : 0;
  optTz2 = prefs.getChar("tz", 14);
  optHidden = prefs.getBool("hid", false); optMono = prefs.getBool("mono", true);
  optShuffle = prefs.getBool("shuf", false); optGpsTime = prefs.getBool("gpst", true);
  optBt = prefs.getBool("bt", false); optBtAuto = prefs.getBool("btauto", true);
  if (optSleep > 4) optSleep = 2; if (optVol > 21) optVol = 21; if (optRep > 2) optRep = 0;
  if (optTz2 < -24 || optTz2 > 28) optTz2 = 14;
}
static void savePrefsNvs() {                       // settings kept inside the chip
  prefs.putUChar("br", optBright); prefs.putUChar("vol", optVol); prefs.putUChar("rep", optRep); prefs.putUChar("slp", optSleep);
  prefs.putUChar("lyr", optLyr); prefs.putUChar("rot", optRot);
  prefs.putUChar("ia", optIdleAction);
  prefs.putChar("tz", optTz2);
  prefs.putBool("hid", optHidden); prefs.putBool("mono", optMono);
  prefs.putBool("shuf", optShuffle); prefs.putBool("gpst", optGpsTime);
  prefs.putBool("bt", optBt); prefs.putBool("btauto", optBtAuto);
}
static void savePrefs() { savePrefsNvs(); cfgSave(); }   // chip + the settings file on the SD card

// ---- encoders (interrupt based quadrature decoder) ----
static void IRAM_ATTR encISR(void* arg) {
  Enc* e = (Enc*)arg;
  uint8_t cur = (gpio_get_level((gpio_num_t)e->a) << 1) | gpio_get_level((gpio_num_t)e->b);
  uint8_t idx = ((e->st << 2) | cur) & 0x0F;
  e->count = e->count + ENC_TAB[idx];
  e->st = cur;
}
static void initEnc(Enc& e) {
  pinMode(e.a, INPUT_PULLUP); pinMode(e.b, INPUT_PULLUP);
#if !TEST_BUTTONS
  e.st = (digitalRead(e.a) << 1) | digitalRead(e.b);
  attachInterruptArg(digitalPinToInterrupt(e.a), encISR, &e, CHANGE);
  attachInterruptArg(digitalPinToInterrupt(e.b), encISR, &e, CHANGE);
#endif
}
static int encDelta(Enc& e) {
#if TEST_BUTTONS
  // test mode: pin A button = one click back, pin B button = one click forward (hold = auto-repeat)
  static bool raw[4], stab[4]; static uint32_t tEdge[4], tNext[4];
  int base = (&e == &eN) ? 0 : 2, d = 0; uint32_t now = millis();
  for (int k = 0; k < 2; k++) {
    int i = base + k; bool r = !digitalRead(k == 0 ? e.a : e.b);
    if (r != raw[i]) { raw[i] = r; tEdge[i] = now; }
    if (now - tEdge[i] > 25 && stab[i] != raw[i]) {
      stab[i] = raw[i];
      if (stab[i]) { d += (k == 0 ? -1 : 1); tNext[i] = now + 400; }
    }
    if (stab[i] && now > tNext[i]) { d += (k == 0 ? -1 : 1); tNext[i] = now + 120; }
  }
  return d * ENC_DIR;
#else
  int32_t c = e.count; int32_t d = (c - e.last) / ENC_STEPS;
  if (d) e.last += d * ENC_STEPS;
  return d * ENC_DIR;
#endif
}

// ---- battery ----
static const uint16_t BT_MV[] = {3300, 3600, 3700, 3750, 3800, 3850, 3900, 3950, 4000, 4100, 4200};
static const uint8_t  BT_PC[] = {0, 5, 15, 25, 40, 55, 65, 72, 80, 92, 100};
static int pctFromMv(int mv) {
  if (mv <= BT_MV[0]) return 0;
  for (int i = 1; i < 11; i++)
    if (mv <= BT_MV[i]) return BT_PC[i - 1] + (BT_PC[i] - BT_PC[i - 1]) * (mv - BT_MV[i - 1]) / (BT_MV[i] - BT_MV[i - 1]);
  return 100;
}
static void updateBattery() {
  uint32_t sum = 0; for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(PIN_BAT);
  int mv = (sum / 16) * 2;
  battMv = battMv ? (battMv * 3 + mv) / 4 : mv;
  battPct = pctFromMv(battMv);
}

// ============================ SETUP ============================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_BTN, INPUT_PULLUP);

  // --- waking from deep sleep: only boot fully if the button is held for 1 s ---
  bool wokeFromSleep = false;
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) {
    uint32_t t = millis(); bool held = true;
    while (millis() - t < 1000) { if (digitalRead(PIN_BTN)) { held = false; break; } delay(10); }
    if (!held) armWakeAndSleep();                  // accidental press: back to sleep
    wokeFromSleep = true;
  }
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)PIN_TFT_BL);          // release the backlight pin that was held "off" during deep sleep
  if (PIN_AMP_SD >= 0) { gpio_hold_dis((gpio_num_t)PIN_AMP_SD); pinMode(PIN_AMP_SD, OUTPUT); digitalWrite(PIN_AMP_SD, HIGH); }
  hubBegin();                                      // serial link to the hub: controller, clock, Bluetooth (the hub keeps its own connection to the earbuds)

  loadPrefs();
  { String h264Stage = prefs.getString("h264_stage", "");
    if (h264Stage.length()) { toastMsg("H.264 stopped at: " + h264Stage, 8000); prefs.remove("h264_stage"); }
  }
  { String h264Boot = prefs.getString("h264_boot", "");
    if (h264Boot.length()) { prefs.remove("h264_boot"); videoH264StandaloneMain(h264Boot); }
  }
  {                                                // a NES game was requested: restart is done, run it (never returns)
    String nesRom = prefs.getString("nes_rom", "");
    if (nesRom.length()) { prefs.putString("nes_rom", ""); nesGameMain(nesRom); }
  }
  {                                                // a Game Boy / Game Boy Color game was requested
    String gbRom = prefs.getString("gb_rom", "");
    if (gbRom.length()) { prefs.putString("gb_rom", ""); gbGameMain(gbRom); }
  }
  bool backFromGame = prefs.getBool("rs_game", false);
  if (backFromGame) prefs.putBool("rs_game", false);
  tft.init(); tft.setRotation(optRot ? 3 : 1); applyBrightness();
  randomSeed(esp_random());
  g.setColorDepth(16); g.setPsram(true); g.createSprite(320, 240);
  cover.setColorDepth(16); cover.createSprite(96, 96); cover.fillSprite(RGB(20, 24, 36));
#if HAS_TOUCH
  loadTouchCal();                                  // calibration is stored separately for each screen orientation
#endif
  splash("Starting...", "");

  initEnc(eN); initEnc(eV);
  bN.begin(PIN_EN_SW, 600); bV.begin(PIN_EV_SW, 600); bB.begin(PIN_BTN, 3000);
  analogReadResolution(12); analogSetPinAttenuation(PIN_BAT, ADC_11db); updateBattery();
  initViz();
  gpsInit();

  sdSPI.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);
  while (!SD.begin(PIN_SD_CS, sdSPI, 20000000, "/sd", 12)) {
    splash("Starting...", "NO SD CARD - insert card");
    SD.end(); delay(1000);
  }
  configInit();                                    // creates /config on the card and loads/saves settings.cfg
  audio.setPinout(PIN_I2S_BCK, PIN_I2S_WS, PIN_I2S_DOUT);
  audio.setVolume(optVol); audioMonoMix = optMono; audio.forceMono(optMono);
  audioQ = xQueueCreate(16, sizeof(AudioCmd));
  xTaskCreatePinnedToCore(audioTask, "audio", 12288, nullptr, 3, nullptr, 0);

  lastInput = millis();
  restoreResume(wokeFromSleep || backFromGame);
  refreshDir("");
}

// ============================ LOOP ============================
void loop() {
  gpsTick();
  hubPoll();
  audioRecorderTick();
  handleInput();
  uint32_t now = millis();           // read AFTER handleInput(): times saved inside it (lastInput, prefsDirtyAt...) can never be newer than "now"
  if (sleepRequested) enterDeepSleep();            // never returns

  if (seekPending && !barDrag && now > seekDeadline) { sendCmd(A_SEEK, (int32_t)seekTarget, nullptr); seekPending = false; }

  if (gEvt) {                                      // track ended / failed
    uint8_t ev = gEvt; gEvt = 0;
    if (screen == S_VIDEO) videoAudioEvent(ev, gEvtSeq);          // the movie's own sound ended or failed
    else if (gEvtSeq == trackSeq && plActive && !stoppedEnd) {
      if (ev == 1) { failCount = 0; nextTrack(true); }
      else {
        failCount++;
        if (failCount >= (int)order.size()) { stoppedEnd = true; paused = true; toastMsg("Cannot play these files", 2000); }
        else nextTrack(false);
      }
    }
  }
  if (now - lastBatt > 2000) { updateBattery(); lastBatt = now; }
  if (prefsDirtyAt && (int32_t)(now - prefsDirtyAt) > 2000) { savePrefs(); prefsDirtyAt = 0; }
  if (!screenOff && idleDisplayMode == IDLE_NONE && SLEEP_S[optSleep] &&
      (int32_t)(now - lastInput) > (int32_t)(SLEEP_S[optSleep] * 1000UL)) {
    if (optIdleAction == 0) { screenOff = true; tft.setBrightness(0); }
    else if (optIdleAction == 1) { idleDisplayMode = IDLE_CLOCK; idleDisplaySince = now; dirty = true; }
    else {
      idleDisplayMode = IDLE_REACTION; idleExpr = IDLE_EXPR_NORMAL;
      idleNextExpr = now + (uint32_t)random(18000, 33001); dirty = true;
      idleBlinking = false; idleNextBlink = now + (uint32_t)random(2500, 7001);
    }
  }
  if (idleDisplayMode == IDLE_CLOCK && (uint32_t)(now - idleDisplaySince) >= 10000) {
    idleDisplayMode = IDLE_NONE; screenOff = true; tft.setBrightness(0);
  }
  if (idleDisplayMode == IDLE_REACTION) {
    if (!idleBlinking && (int32_t)(now - idleNextBlink) >= 0) {
      idleBlinking = true; idleBlinkSince = now; dirty = true;
    } else if (idleBlinking && (uint32_t)(now - idleBlinkSince) >= 230) {
      idleBlinking = false; idleNextBlink = now + (uint32_t)random(2500, 7001); dirty = true;
    }
    if (idleExpr != IDLE_EXPR_NORMAL && (int32_t)(now - idleExprUntil) >= 0) {
      idleExpr = IDLE_EXPR_NORMAL; idleNextExpr = now + (uint32_t)random(18000, 33001); dirty = true;
    } else if (idleExpr == IDLE_EXPR_NORMAL && (int32_t)(now - idleNextExpr) >= 0) {
      idleExpr = (IdleExpression)random((int)IDLE_EXPR_LOOK, (int)IDLE_EXPR_BOUNCE + 1);
      idleLookX = (int8_t)random(-20, 21); idleLookY = (int8_t)random(-12, 13);
      idleExprSince = now;
      uint32_t showMs = idleExpr == IDLE_EXPR_LOOK ? (uint32_t)random(1500, 2401) :
                        idleExpr == IDLE_EXPR_ZONE ? (uint32_t)random(4500, 6501) : (uint32_t)random(1200, 1801);
      idleExprUntil = now + showMs; dirty = true;
    }
  }

  if (screen == S_VIEWER) viewerTick();
  if (screen == S_VIDEO) videoTick();                                   // the movie draws itself (render() would paint the old screen over it)

  bool scrolling = false;
  if (screen == S_BROWSER || screen == S_CONFIRM || (screen == S_MENU && menuBg == S_BROWSER)) {
    float diff = (float)selIdx - scrollPos;
    if (fabsf(diff) > 0.01f) { scrollPos += diff * 0.32f; scrolling = true; } else scrollPos = selIdx;
  }
  if (!screenOff && screen != S_VIDEO && (dirty || scrolling || now - lastDraw >= (animNeeded ? 30u : 500u))) {
    if (screen == S_PLAYER || (screen == S_MENU && menuBg == S_PLAYER)) updateViz();
    if (idleDisplayMode == IDLE_CLOCK) renderIdleClock();
    else if (idleDisplayMode == IDLE_REACTION) renderIdleReaction();
    else render();
    lastDraw = millis(); dirty = false;
  }
  delay(1);
}
