// ============================================================================
//  video_player.ino : plays a movie made by video_tools/convert_for_esp.sh
//      name.idx   frame index            name.mjpg  the picture (one JPEG per frame)         name.mp3  the sound (optional)
//  The clever part (the clock, scrubbing, sync with the sound) is in video_core.h and is stress-tested on a PC.
//  This file connects it to the SD card, the screen, the audio engine, the encoders, the touch screen and the controller.
//
//  Controls:  encoder 1 turn = seek (10 s, faster when turned fast)     encoder 1 press / Start / A = play, pause
//             encoder 2 turn = volume       back button = leave (the place is remembered)
//             controller: L / R = -30 s / +30 s,  Left / Right = -10 s / +10 s,  Up / Down = volume
//             touch: tap the bottom strip = jump there, tap elsewhere = play / pause     earbuds: tap = pause, double tap = +-30 s
// ============================================================================
#include "video_index.h"
#include "video_core.h"

static File vidFile;                                           // the .mjpg
static uint32_t* vidOffs = nullptr;                            // frames + 1 offsets (from the .idx), in PSRAM
static uint8_t* vidBuf = nullptr; static uint32_t vidBufSize = 0;   // one JPEG frame, sized for the biggest frame of this movie
static LGFX_Sprite vidSpr(&tft);                               // the decoded picture, in PSRAM
static bool vidSprOk = false;
static VidIndexInfo vidInfo;
static int vidX = 0, vidY = 0;
static String vidIdxPath, vidAudioPath;
static bool vidHasAudio = false, vidMuted = false;
static uint32_t vidSeq = 0, vidLastSave = 0;
static volatile bool vidEnded = false, vidFailed = false;      // set by the audio events
static int32_t vidLastK = -1;
static bool vidOvStale = true;
static uint8_t vidPrevState = VS_IDLE;
static uint16_t vidPadPrev = 0;

struct VidEnv {
  uint32_t millis() { return ::millis(); }
  uint32_t audioSec() { return gCur; }
  bool audioReady() { return gDur > 0; }
  bool audioFailed() { return vidFailed; }
  bool audioEnded() { return vidEnded; }
  void audioPlay(uint32_t sec) { vidEnded = vidFailed = false; vidSeq = ++trackSeq; gCur = 0; sendCmdEx(A_PLAY, (int32_t)vidSeq, vidAudioPath.c_str(), (int32_t)sec, false); }
  void audioSeek(uint32_t sec) { sendCmd(A_SEEK, (int32_t)sec, nullptr); }
  void audioMute(bool m) { vidMuted = m; sendCmd(A_VOL, m ? 0 : optVol, nullptr); }
  void audioPause(bool p) { sendCmd(A_PAUSESET, p ? 1 : 0, nullptr); }
  void audioStop() { sendCmd(A_STOP, 0, nullptr); }
  bool showFrame(uint32_t k);
  void overlay(const VidOverlay& o);
  void keepAwake() { lastInput = millis(); }                   // the screen must not go to sleep during a movie
};
static VidEnv vidEnv;
static VideoCore<VidEnv> vidCore(vidEnv);

bool VidEnv::showFrame(uint32_t k) {
  if (!vidOffs || !vidBuf || !vidSprOk || k >= vidInfo.frames) return false;
  uint32_t o = vidOffs[k], n = vidOffs[k + 1] - o;
  if (n > vidBufSize) return false;
  if ((uint32_t)vidFile.position() != o && !vidFile.seek(o)) return false;       // frames are read in order, so this seek is rare
  if (vidFile.read(vidBuf, n) != n) { vidFile.seek(0); return false; }
  vidLastK = (int32_t)k;
  vidSpr.drawJpg(vidBuf, n, 0, 0);
  vidSpr.pushSprite(vidX, vidY);
  vidOvStale = true;                                                              // the picture may have covered the controls
  return true;
}
static void vidFmt(char* b, size_t cap, int64_t ms) { uint32_t s = (uint32_t)(ms / 1000); snprintf(b, cap, "%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)((s / 60) % 60), (unsigned)(s % 60)); }
void VidEnv::overlay(const VidOverlay& o) {
  static bool wasVisible = false; static uint32_t lastDraw = 0; static int64_t lastSec = -1; static uint8_t lastSt = 255, lastVol = 255; static bool lastWant = false, lastSilent = false;
  uint32_t now = ::millis();
  if (!o.visible) {                                                               // controls hidden: clear the strip, and put the picture back if it was under it
    if (wasVisible) { wasVisible = false; tft.fillRect(0, 214, 320, 26, 0); if (vidY + (int)vidInfo.h > 214 && vidLastK >= 0) showFrame((uint32_t)vidLastK); }
    return;
  }
  int64_t p = (o.state == VS_SEEKING) ? o.targetMs : o.posMs, sec = p / 1000;
  bool changed = !wasVisible || vidOvStale || sec != lastSec || o.state != lastSt || (uint8_t)optVol != lastVol || o.wantPlay != lastWant || o.silent != lastSilent;
  if (!changed || (uint32_t)(now - lastDraw) < 60) return;                        // at most ~16 redraws a second while scrubbing
  wasVisible = true; vidOvStale = false; lastDraw = now; lastSec = sec; lastSt = o.state; lastVol = (uint8_t)optVol; lastWant = o.wantPlay; lastSilent = o.silent;
  char t1[16], t2[16], line[80];
  vidFmt(t1, sizeof t1, p); vidFmt(t2, sizeof t2, o.durMs);
  const char* sym = o.state == VS_PLAYING ? ">" : o.state == VS_PAUSED ? "||" : o.state == VS_SEEKING ? "<>" : o.state == VS_SYNC ? ".." : "[]";
  if (o.state == VS_ENDED) snprintf(line, sizeof line, "[] THE END   press to play again   VOL %d", (int)optVol);
  else snprintf(line, sizeof line, "%s %s / %s%s   VOL %d%s", sym, t1, t2, o.silent ? "  (no sound)" : "", (int)optVol, (o.state == VS_SEEKING && !o.wantPlay) ? "  (paused)" : "");
  const int W = 50; char bar[W + 3]; int fill = o.durMs > 0 ? (int)(p * W / o.durMs) : 0; if (fill < 0) fill = 0; if (fill > W) fill = W;
  bar[0] = '['; for (int i = 0; i < W; i++) bar[1 + i] = (i < fill) ? '#' : '-'; bar[W + 1] = ']'; bar[W + 2] = 0;
  tft.fillRect(0, 214, 320, 26, 0);
  tft.setFont(F_UI); tft.setTextSize(1);
  tft.setTextColor(C_WHITE, 0); tft.drawString(line, 6, 216);
  tft.setTextColor(C_ACC, 0);   tft.drawString(bar, 6, 228);
}

// ---------------------------- remembering where you stopped ----------------------------
static String vidKey() {                                       // "vp" + 8 hex digits of a hash of the file name (short enough for NVS)
  uint32_t h = 2166136261u; for (size_t i = 0; i < vidIdxPath.length(); i++) { char c = vidIdxPath[i]; if (c >= 'A' && c <= 'Z') c += 32; h = (h ^ (uint8_t)c) * 16777619u; }
  char b[16]; snprintf(b, sizeof b, "vp%08x", (unsigned)h); return String(b);
}
static void videoSavePlace() {
  if (videoH264Active()) return; // the first H.264 experiment is linear playback; MJPEG keeps its resume support
  if (vidCore.st == VS_IDLE) return;
  uint32_t now = millis(); String k = vidKey(); uint32_t sec = vidCore.positionSec(now), durSec = (uint32_t)(vidCore.durMs / 1000);
  if (vidCore.st == VS_ENDED || sec < 10 || sec + 30 > durSec) prefs.remove(k.c_str()); else prefs.putUInt(k.c_str(), sec);
  vidLastSave = now;
}
static void videoSaveNow() { videoSavePlace(); }               // before deep sleep

// ---------------------------- start / leave ----------------------------
static void videoFree() {
  vidFile.close();
  if (vidOffs) { free(vidOffs); vidOffs = nullptr; }
  if (vidBuf) { free(vidBuf); vidBuf = nullptr; }
  if (vidSprOk) { vidSpr.deleteSprite(); vidSprOk = false; }
  vidBufSize = 0; vidLastK = -1;
}
static bool videoFail(const char* msg) { videoFree(); toastMsg(msg, 2500); dirty = true; return false; }
static bool videoStart(const String& idxPath) {
  videoFree();
  File fi = SD.open(idxPath);
  if (!fi) return videoFail("Cannot open the .idx file");
  uint8_t hdr[16];
  if (fi.read(hdr, 16) != 16 || !vidIndexHeader(hdr, &vidInfo)) { fi.close(); return videoFail("Not a valid movie index"); }
  size_t n = (size_t)(vidInfo.frames + 1) * 4;
  if ((size_t)fi.size() != 16 + n) { fi.close(); return videoFail("The .idx file is damaged"); }
  vidOffs = (uint32_t*)heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); if (!vidOffs) vidOffs = (uint32_t*)malloc(n);
  if (!vidOffs) { fi.close(); return videoFail("Out of memory (index)"); }
  if (fi.read((uint8_t*)vidOffs, n) != n) { fi.close(); return videoFail("Could not read the .idx file"); }
  fi.close();
  int dot = idxPath.lastIndexOf('.'); String base = idxPath.substring(0, dot);
  vidFile = SD.open(base + ".mjpg");
  if (!vidFile) return videoFail("The .mjpg file is missing");
  if (!vidIndexCheck(vidOffs, vidInfo.frames, (uint32_t)vidFile.size(), &vidInfo.maxFrame)) return videoFail("The .idx does not match the .mjpg");
  vidBufSize = vidInfo.maxFrame;
  vidBuf = (uint8_t*)heap_caps_malloc(vidBufSize + 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); if (!vidBuf) vidBuf = (uint8_t*)malloc(vidBufSize + 8);
  if (!vidBuf) return videoFail("Out of memory (frame)");
  vidSpr.setColorDepth(16); vidSpr.setPsram(true);
  if (!vidSpr.createSprite(vidInfo.w, vidInfo.h)) return videoFail("Out of memory (picture)");
  vidSprOk = true;
  vidX = (320 - (int)vidInfo.w) / 2; vidY = (240 - (int)vidInfo.h) / 2;
  vidIdxPath = idxPath; vidAudioPath = base + ".mp3"; vidHasAudio = SD.exists(vidAudioPath);
  uint32_t resume = prefs.getUInt(vidKey().c_str(), 0), durSec = vidInfo.frames / vidInfo.fps;
  if (resume < 10 || resume + 30 > durSec) resume = 0;
  sendCmd(A_STOP, 0, nullptr);                                  // the music stops: the movie's sound takes over the audio engine
  sendCmd(A_VOL, optVol, nullptr); vidMuted = false;
  plActive = false; paused = false; stoppedEnd = false;
  tft.fillScreen(0); vidOvStale = true; vidPadPrev = hubPad; vidPrevState = VS_IDLE; vidLastSave = millis();
  screen = S_VIDEO;
  vidCore.begin(vidInfo.frames, vidInfo.fps, vidHasAudio, resume);
  return true;
}
static void videoExit() {
  if (videoH264Standalone()) { videoH264Exit(); return; }
  if (videoH264Active()) {
    videoH264Stop(); tft.fillScreen(0); screen = S_BROWSER; dirty = true; return;
  }
  videoSavePlace();
  vidCore.stop();
  sendCmd(A_VOL, optVol, nullptr); vidMuted = false;            // the volume may have been left at 0 by a scrub
  videoFree();
  tft.fillScreen(0); screen = S_BROWSER; dirty = true;
}
static void startVideo(const String& idxPath) {
  String lower = idxPath; lower.toLowerCase();
  if (lower.endsWith(".h264")) { videoH264Launch(idxPath); return; }
  videoStart(idxPath);
}

// ---------------------------- while playing ----------------------------
static void videoAudioEvent(uint8_t ev, uint32_t seq) {        // called by the main loop for audio events while a movie is on
  if (videoH264Active()) { videoH264AudioEvent(ev, seq); return; }
  if (seq != vidSeq) return;                                   // an event of some earlier sound
  if (ev == 1) vidEnded = true; else vidFailed = true;
}
static void videoVolume(int d) {
  optVol = constrain(optVol + d, 0, 21);
  if (!vidMuted) sendCmd(A_VOL, optVol, nullptr);              // while the sound is muted for a seek the new volume is applied when it comes back
  prefsDirtyAt = millis(); vidCore.touch();
}
static void videoTogglePause() { if (screen == S_VIDEO) { if (videoH264Active()) videoH264TogglePause(); else vidCore.togglePause(); } }
static void videoPauseOnly()   { if (screen == S_VIDEO) { if (videoH264Active()) videoH264PauseOnly(); else if (vidCore.st == VS_PLAYING) vidCore.togglePause(); } }
static void videoSeekBy(int64_t ms) { if (screen == S_VIDEO) { if (videoH264Active()) videoH264SeekBy((int32_t)(ms / 1000)); else vidCore.seekBy(ms); } }
static void videoInput(int dN, bool press) {
  if (videoH264Active()) { if (dN) videoH264SeekBy(dN * 10); if (press) videoH264TogglePause(); return; }
  static uint32_t lastClick = 0; static int lastDir = 0, streak = 0;
  if (dN) {
    uint32_t now = millis(); int dir = dN > 0 ? 1 : -1;
    if (dir == lastDir && (int32_t)(now - lastClick) < 160) { if (streak < 5) streak++; } else streak = 0;   // turning fast makes the steps bigger: 10 s, 20 s ... 60 s
    lastClick = now; lastDir = dir;
    vidCore.seekBy((int64_t)dN * 10000LL * (1 + streak));
  }
  if (press) vidCore.togglePause();
}
static void videoTouch(int x, int y) {
  if (videoH264Active()) { if (y >= 210) videoH264SeekTo((uint32_t)((uint64_t)x * gDur / 320)); else videoH264TogglePause(); return; }
  if (y >= 210) vidCore.seekTo((int64_t)x * vidCore.durMs / 320); else vidCore.togglePause();
}
static void videoTick() {
  if (videoH264Active()) {
    uint16_t cur = hubPad, edge = cur & ~h264PadPrev; h264PadPrev = cur;
    if (edge & (BT_PAD_START | BT_PAD_A | BT_PAD_X)) videoH264TogglePause();
    if (edge & BT_PAD_L) videoH264SeekBy(-30); if (edge & BT_PAD_R) videoH264SeekBy(30);
    if (edge & BT_PAD_LEFT) videoH264SeekBy(-10); if (edge & BT_PAD_RIGHT) videoH264SeekBy(10);
    if (edge & BT_PAD_UP) videoVolume(1); if (edge & BT_PAD_DOWN) videoVolume(-1);
    videoH264Tick(); return;
  }
  vidCore.tick();
  uint16_t cur = hubPad, edge = cur & ~vidPadPrev; vidPadPrev = cur;                       // controller buttons: act on the press, not while held
  if (edge & (BT_PAD_START | BT_PAD_A | BT_PAD_X)) vidCore.togglePause();
  if (edge & BT_PAD_L) vidCore.seekBy(-30000);   if (edge & BT_PAD_R) vidCore.seekBy(30000);
  if (edge & BT_PAD_LEFT) vidCore.seekBy(-10000); if (edge & BT_PAD_RIGHT) vidCore.seekBy(10000);
  if (edge & BT_PAD_UP) videoVolume(1);          if (edge & BT_PAD_DOWN) videoVolume(-1);
  uint32_t now = millis();
  if ((vidCore.st == VS_PAUSED && vidPrevState != VS_PAUSED) || vidCore.st == VS_ENDED && vidPrevState != VS_ENDED || (vidCore.st == VS_PLAYING && (uint32_t)(now - vidLastSave) >= 30000)) videoSavePlace();   // when pausing, at the end, and every 30 s
  vidPrevState = vidCore.st;
}
