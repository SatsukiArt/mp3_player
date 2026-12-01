// Optional H.264 playback experiment. It boots into a small dedicated loop;
// the original MJPEG player stays in video_player.ino/video_core.h.
#if VIDEO_H264_EXPERIMENT
#include <H264Decoder.h> // codec-h264-ESP32S3 by pschatzmann (Espressif esp_h264 wrapper)
#include "esp_rom_sys.h"

// Write directly to UART0, bypassing ESP-IDF tag and log-level filtering.
#define H264_DIAG(...) do { esp_rom_printf("[H264_DIAG] "); esp_rom_printf(__VA_ARGS__); esp_rom_printf("\r\n"); } while (0)

static File h264File;
static esp_h264::H264DecoderPSRAM h264Decoder;
static esp_h264::H264DecoderPSRAM::Config h264Cfg;
static uint16_t* h264RgbFrame = nullptr;
static uint8_t* h264NalBuf = nullptr;
static const size_t H264_NAL_CAP = 256 * 1024;
static bool h264NalStarted = false, h264NalEof = false;
static size_t h264NalLen = 0;
static bool h264Active = false, h264Paused = false, h264PlaybackEnded = false;
static bool h264StandaloneMode = false;
static bool h264HasAudio = false, h264AudioReady = false, h264AudioStarting = false;
static bool h264Seeking = false, h264AudioPaused = false;
static bool h264AudioPauseSent = false, h264AudioResetSent = false;
static bool h264SeekPending = false;
static String h264Path, h264AudioPath;
struct H264Keyframe { uint32_t frame, offset; };
static H264Keyframe* h264Keys = nullptr;
static uint32_t h264KeyCount = 0, h264FrameCount = 0;
// The companion MP3 duration and indexed video frame count determine the actual fps.
static uint32_t h264Fps = 20, h264FrameNo = 0;
static bool h264FpsFromDuration = false;
static uint32_t h264StartMs = 0;
static uint32_t h264AudioSeq = 0, h264SeekFrame = 0, h264SeekSec = 0;
static uint32_t h264AudioClockSec = 0, h264AudioClockMark = 0;
static uint32_t h264SeekQueuedSec = 0, h264SeekInputMs = 0;
static uint32_t h264HeldClockMs = 0;
static uint32_t h264LastHud = 0;
static volatile bool h264FrameError = false;
static bool h264ErrorShown = false;
static bool h264BackArmed = true;
static bool h264FirstDecodeLogged = false, h264FirstProcessReturnLogged = false;
static void h264MarkStage(const char* stage) { prefs.putString("h264_stage", stage); }
static void h264SetFrameError() { h264FrameError = true; h264BackArmed = false; }

static uint32_t h264ClockMs() {
  if (!h264AudioReady) return (uint32_t)(millis() - h264StartMs);
  uint32_t sec = gCur;
  if (h264AudioPaused || h264Paused) return h264HeldClockMs;
  if (sec != h264AudioClockSec) { h264AudioClockSec = sec; h264AudioClockMark = millis(); }
  uint32_t tail = millis() - h264AudioClockMark;
  if (tail > 999) tail = 999;
  return sec * 1000 + tail;
}

static bool h264InitDecoder() {
  h264Decoder.setInputStream(&h264File);
  return h264Decoder.begin(h264Cfg);
}

// Index IDR frames once so seeking can restart decoding from the nearest
// keyframe instead of replaying the stream from byte zero each time.
static bool h264BuildKeyIndex() {
  if (h264Keys) { free(h264Keys); h264Keys = nullptr; }
  h264KeyCount = h264FrameCount = 0;
  File f = SD.open(h264Path, FILE_READ);
  if (!f) return false;
  const uint32_t cap = 8192;
  h264Keys = (H264Keyframe*)heap_caps_malloc(cap * sizeof(H264Keyframe), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!h264Keys) h264Keys = (H264Keyframe*)malloc(cap * sizeof(H264Keyframe));
  if (!h264Keys) { f.close(); return false; }
  uint8_t buf[4096]; uint32_t pos = 0, zeroRun = 0, spsOffset = 0, prefixOffset = 0;
  bool expectHeader = false;
  while (true) {
    int got = f.read(buf, sizeof(buf));
    if (got <= 0) break;
    for (int i = 0; i < got; ++i, ++pos) {
      uint8_t c = buf[i];
      if (expectHeader) {
        uint8_t type = c & 0x1F;
        if (type == 7) spsOffset = prefixOffset;
        else if (type == 1 || type == 5) {
          uint32_t frame = h264FrameCount++;
          if (type == 5 && h264KeyCount < cap) {
            h264Keys[h264KeyCount].frame = frame;
            h264Keys[h264KeyCount].offset = spsOffset;
            ++h264KeyCount;
          }
        }
        expectHeader = false;
      }
      if (c == 0) { if (zeroRun < 4) ++zeroRun; continue; }
      if (c == 1 && zeroRun >= 2) {
        prefixOffset = pos - (zeroRun >= 3 ? 3 : 2);
        expectHeader = true; zeroRun = 0; continue;
      }
      zeroRun = 0;
    }
  }
  f.close();
  return h264FrameCount > 0 && h264KeyCount > 0;
}

// Read one whole Annex-B NAL unit. The library's stream helper sends arbitrary
// byte chunks into tinyH264; on this file that splits NALs and corrupts parsing.
static bool h264ReadNal(size_t* outLen) {
  if (!outLen || !h264NalBuf || h264NalEof) return false;
  *outLen = 0;
  if (!h264NalStarted) {
    int zeroRun = 0, c;
    bool found = false;
    while ((c = h264File.read()) >= 0) {
      if (c == 0) { zeroRun++; continue; }
      if (c == 1 && zeroRun >= 2) { found = true; break; }
      zeroRun = 0;
    }
    if (!found) { h264NalEof = true; return false; }
    h264NalStarted = true; // the start code is consumed; write a canonical 4-byte prefix below
  }
  h264NalLen = 0;
  h264NalBuf[h264NalLen++] = 0; h264NalBuf[h264NalLen++] = 0;
  h264NalBuf[h264NalLen++] = 0; h264NalBuf[h264NalLen++] = 1;
  int zeroRun = 0, c;
  while ((c = h264File.read()) >= 0) {
    if (c == 0) { zeroRun++; continue; }
    if (c == 1 && zeroRun >= 2) {
      // This delimiter belongs to the next unit and is already consumed.
      *outLen = h264NalLen;
      return h264NalLen > 4;
    }
    while (zeroRun-- > 0) {
      if (h264NalLen >= H264_NAL_CAP) { h264SetFrameError(); return false; }
      h264NalBuf[h264NalLen++] = 0;
    }
    zeroRun = 0;
    if (h264NalLen >= H264_NAL_CAP) { h264SetFrameError(); return false; }
    h264NalBuf[h264NalLen++] = (uint8_t)c;
  }
  // EOF: any held zero bytes are Annex-B trailing_zero_8bits, not payload.
  h264NalEof = true; h264NalStarted = false;
  *outLen = h264NalLen;
  return h264NalLen > 4;
}

static bool h264DecodeNextNal() {
  size_t n = 0;
  if (!h264ReadNal(&n)) return false;
  if (!h264Decoder.decode(h264NalBuf, n)) {
    H264_DIAG("NAL decode failed at file offset %lu, size %lu",
              (unsigned long)h264File.position(), (unsigned long)n);
    h264SetFrameError(); return false;
  }
  return true;
}

static void h264DrawFrame(const uint8_t* pixels, uint32_t w, uint32_t h, esp_h264_raw_format_t format) {
  // The ESP32-S3 software decoder outputs I420; convert to RGB565 for LovyanGFX.
  bool doubleSize = (w == 160 && h == 96);
  if (!pixels || !h264RgbFrame || format != ESP_H264_RAW_FMT_I420 ||
      !((w == 320 && h == 192) || doubleSize) || (w & 1) || (h & 1)) {
    h264SetFrameError(); return;
  }
  uint32_t no = h264FrameNo++;
  if (no == 0) { h264MarkStage("callback"); H264_DIAG("first decoded frame %lux%lu, format=%d", (unsigned long)w, (unsigned long)h, (int)format); }
  int64_t ptsMs = (int64_t)no * 1000 / h264Fps;
  if (h264Seeking) {
    if (no < h264SeekFrame) return; // decode from the indexed IDR, but only display the requested frame
    uint32_t waitAudio = millis();
    while (h264Active && h264HasAudio && (uint32_t)(millis() - waitAudio) < 3000 && gCur != h264SeekSec) delay(1);
    if (!h264Active) return;
    if (h264HasAudio) {
      sendCmd(A_PAUSESET, 0, nullptr); sendCmd(A_VOL, optVol, nullptr);
      h264AudioPaused = false; h264AudioReady = true; h264AudioStarting = false;
      h264AudioClockSec = gCur; h264AudioClockMark = millis();
    }
    h264HeldClockMs = (uint32_t)ptsMs;
    h264StartMs = millis() - (uint32_t)ptsMs;
    h264Paused = false; h264Seeking = false;
  }
  uint32_t waitStart = millis();
  while (h264Active && !h264Paused) {
    int64_t clockMs = h264ClockMs();
    if (clockMs + 15 >= ptsMs || (uint32_t)(millis() - waitStart) > 2500) break;
    delay(1);
  }
  if (!h264Active || h264Paused) return;
  // Always present each decoded picture. If this ESP32 falls behind the audio
  // clock, dropping every late frame makes the display look frozen; let it show
  // frames at its sustainable decode rate instead.
  const uint8_t* yPlane = pixels;
  const uint8_t* uPlane = yPlane + w * h;
  const uint8_t* vPlane = uPlane + (w * h) / 4;
  for (uint32_t row = 0; row < h; row++) {
    for (uint32_t col = 0; col < w; col++) {
      int yy = (int)yPlane[row * w + col] - 16;
      if (yy < 0) yy = 0;
      int uu = (int)uPlane[(row / 2) * (w / 2) + col / 2] - 128;
      int vv = (int)vPlane[(row / 2) * (w / 2) + col / 2] - 128;
      // The encoded stream is limited-range BT.709 (checked with ffprobe).
      int r = (298 * yy + 459 * vv + 128) >> 8;
      int g = (298 * yy - 55 * uu - 136 * vv + 128) >> 8;
      int b = (298 * yy + 541 * uu + 128) >> 8;
      if (r < 0) r = 0; else if (r > 255) r = 255;
      if (g < 0) g = 0; else if (g > 255) g = 255;
      if (b < 0) b = 0; else if (b > 255) b = 255;
      uint16_t px = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
      if (doubleSize) {
        uint32_t out = (row * 2) * 320 + col * 2;
        h264RgbFrame[out] = px; h264RgbFrame[out + 1] = px;
        h264RgbFrame[out + 320] = px; h264RgbFrame[out + 321] = px;
      } else h264RgbFrame[row * 320 + col] = px;
    }
  }
  if (no == 0) h264MarkStage("display");
  // These RGB565 pixels are assembled as 16-bit values in native ESP32 memory.
  // LovyanGFX needs byte swapping when sending this layout over the SPI bus.
  tft.setSwapBytes(true);
  tft.pushImage(0, 11, 320, 192, h264RgbFrame);
  tft.setSwapBytes(false);
  if ((no + 1) % 20 == 0) H264_DIAG("rendered frame %lu at %lu ms", (unsigned long)(no + 1), (unsigned long)h264ClockMs());
  if (no == 0) { prefs.remove("h264_stage"); H264_DIAG("first frame rendered"); }
}

static bool videoH264Active() { return h264Active; }
static bool videoH264Standalone() { return h264StandaloneMode; }
static bool videoH264BackAllowed() {
  if (!h264Active || (!h264FrameError && !h264PlaybackEnded)) return true;
  // Ignore the release of a Back press already in progress when decoding failed.
  if (!h264BackArmed && (bB.ev_short || bB.ev_long)) H264_DIAG("ignored stale Back event on error screen");
  if (!h264BackArmed && !bB.stable && !bB.ev_short && !bB.ev_long) {
    h264BackArmed = true;
    H264_DIAG("Back re-armed after release; press again to exit");
  }
  return h264BackArmed;
}
static bool videoH264ErrorActive() { return h264Active && (h264FrameError || h264PlaybackEnded); }
static void videoH264Launch(const String& path) {
  saveResume(); savePrefs();
  prefs.putString("h264_boot", path);
  sendCmd(A_STOP, 0, nullptr); delay(250);
  SD.end(); delay(50); ESP.restart();
}
static void videoH264Exit() {
  H264_DIAG("BUILD 2026-12-01-DIAG: exit path entered");
  videoH264Stop();
  prefs.remove("h264_stage");
  if (!h264StandaloneMode) { screen = S_BROWSER; dirty = true; return; }
  h264StandaloneMode = false;
  prefs.putBool("rs_game", true); savePrefs();
  delay(150); SD.end(); delay(50); ESP.restart();
}
static void videoH264StandaloneMain(const String& path) {
  H264_DIAG("BUILD 2026-12-01-DIAG: standalone entry");
  h264StandaloneMode = true;
  h264MarkStage("standalone");
  tft.init(); tft.setRotation(optRot ? 3 : 1); applyBrightness(); tft.fillScreen(0);
  tft.setFont(F_UI); tft.setTextSize(1); tft.setTextColor(C_WHITE, 0); tft.drawString("Starting H.264 video...", 76, 112);
  initEnc(eN); initEnc(eV); bN.begin(PIN_EN_SW, 600); bV.begin(PIN_EV_SW, 600); bB.begin(PIN_BTN, 3000);
#if HAS_TOUCH
  loadTouchCal();
#endif
  sdSPI.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);
  while (!SD.begin(PIN_SD_CS, sdSPI, 20000000, "/sd", 8)) { tft.fillScreen(0); tft.drawString("SD card error", 108, 112); delay(1000); }
  configInit();
  // H.264 boots before the normal setup path, so start the shared audio worker here.
  audio.setPinout(PIN_I2S_BCK, PIN_I2S_WS, PIN_I2S_DOUT);
  audio.setVolume(optVol); audioMonoMix = optMono; audio.forceMono(optMono);
  if (!audioQ) audioQ = xQueueCreate(16, sizeof(AudioCmd));
  if (audioQ) xTaskCreatePinnedToCore(audioTask, "audio", 12288, nullptr, 3, nullptr, 0);
  if (!videoH264Start(path)) {
    tft.fillScreen(0); tft.setTextColor(C_RED, 0); tft.drawString("H.264 start failed", 88, 104);
    tft.setTextColor(C_WHITE, 0); tft.drawString("Check Serial Monitor", 81, 124); delay(3000); videoH264Exit();
  }
  lastInput = millis();
  for (;;) {
    hubPoll(); handleInput();
    if (gEvt) { uint8_t ev = gEvt; uint32_t seq = gEvtSeq; gEvt = 0; videoH264AudioEvent(ev, seq); }
    videoTick(); delay(1);
  }
}
static void videoH264AudioEvent(uint8_t ev, uint32_t seq) {
  if (seq != h264AudioSeq) return;
  if (ev == 2) { h264HasAudio = h264AudioReady = h264AudioStarting = false; H264_DIAG("companion MP3 failed; continuing silently"); }
  else if (ev == 1 && !h264PlaybackEnded) { h264HasAudio = h264AudioReady = false; H264_DIAG("companion MP3 ended"); }
}
static bool videoH264Start(const String& path) {
  if (h264Active) videoH264Stop();
  h264Path = path;
  h264File = SD.open(h264Path, FILE_READ);
  if (!h264File) { toastMsg("Cannot open H.264 file", 2500); return false; }
  h264BuildKeyIndex();
  H264_DIAG("key index: %lu keyframes, %lu single-slice frames", (unsigned long)h264KeyCount, (unsigned long)h264FrameCount);
  int dot = h264Path.lastIndexOf('.');
  String base = dot >= 0 ? h264Path.substring(0, dot) : h264Path;
  h264AudioPath = base + ".mp3";
  // Also accept the diagnostic *_s3_single_slice.h264 name with videos.mp3 beside it.
  if (!SD.exists(h264AudioPath) && base.endsWith("_s3_single_slice")) h264AudioPath = base.substring(0, base.length() - 16) + ".mp3";
  h264HasAudio = SD.exists(h264AudioPath); h264AudioReady = false; h264AudioStarting = false;
  h264AudioPaused = false; h264Seeking = false;
  h264NalBuf = (uint8_t*)heap_caps_malloc(H264_NAL_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!h264NalBuf) h264NalBuf = (uint8_t*)malloc(H264_NAL_CAP);
  if (!h264NalBuf) { h264File.close(); toastMsg("No H.264 parser memory", 2500); return false; }
  h264NalStarted = false; h264NalEof = false; h264NalLen = 0;
  h264RgbFrame = (uint16_t*)heap_caps_malloc(320 * 240 * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!h264RgbFrame) h264RgbFrame = (uint16_t*)malloc(320 * 240 * sizeof(uint16_t));
  if (!h264RgbFrame) { free(h264NalBuf); h264NalBuf = nullptr; h264File.close(); toastMsg("No memory for H.264 frame", 2500); return false; }
  h264Cfg = h264Decoder.defaultConfig();
  h264Cfg.output_format = ESP_H264_RAW_FMT_I420;
  h264Cfg.output_buffer_size = 320 * 240 * 3 / 2;
  h264Cfg.input_buffer_size = 96 * 1024;
  h264Cfg.max_read_bytes = 8192; // unused by our complete-NAL reader; retained for the library config
  h264Cfg.frame_callback = h264DrawFrame;
  h264Decoder.setInputStream(&h264File);
  h264MarkStage("decoder_init");
  H264_DIAG("begin, free heap=%lu, free PSRAM=%lu; companion audio=%s", (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getFreePsram(), h264HasAudio ? h264AudioPath.c_str() : "none");
  if (!h264InitDecoder()) { h264Decoder.end(); h264File.close(); free(h264RgbFrame); h264RgbFrame = nullptr; free(h264NalBuf); h264NalBuf = nullptr; toastMsg("H.264 decoder init failed", 3000); return false; }

  h264FrameNo = 0; h264Paused = false; h264FrameError = false; h264ErrorShown = false; h264PlaybackEnded = false; h264BackArmed = true;
  h264StartMs = millis(); h264LastHud = 0; h264PadPrev = hubPad;
  h264AudioSeq = ++trackSeq; gEvt = 0; gCur = 0; gDur = 0;
  h264Fps = 20; h264FpsFromDuration = false;
  h264AudioPauseSent = h264AudioResetSent = false; h264HeldClockMs = 0;
  if (h264HasAudio && audioQ) {
    sendCmd(A_VOL, 0, nullptr);
    sendCmdEx(A_PLAY, (int32_t)h264AudioSeq, h264AudioPath.c_str(), -1, 0); // open muted, then pause at the audio task boundary
    h264AudioStarting = true;
  } else h264HasAudio = false;
  h264FirstDecodeLogged = false; h264FirstProcessReturnLogged = false;
  plActive = false; paused = false; stoppedEnd = false;
  tft.fillScreen(0); h264Active = true; screen = S_VIDEO; dirty = true;
  return true;
}

static void videoH264Stop() {
  if (!h264Active && !h264File) return;
  if (h264AudioStarting || h264AudioReady) sendCmd(A_STOP, 0, nullptr);
  h264AudioStarting = h264AudioReady = h264HasAudio = false;
  h264Active = false; h264Paused = false;
  h264Decoder.end(); h264File.close();
  if (h264RgbFrame) { free(h264RgbFrame); h264RgbFrame = nullptr; }
  if (h264NalBuf) { free(h264NalBuf); h264NalBuf = nullptr; }
  if (h264Keys) { free(h264Keys); h264Keys = nullptr; h264KeyCount = h264FrameCount = 0; }
  tft.fillScreen(0);
}

static void videoH264TogglePause() {
  if (!h264Active) return;
  if (h264Seeking) return;
  if (!h264Paused) h264HeldClockMs = h264ClockMs();
  h264Paused = !h264Paused;
  if (h264AudioReady) {
    sendCmd(A_PAUSESET, h264Paused ? 1 : 0, nullptr); h264AudioPaused = h264Paused;
    h264AudioClockSec = gCur;
    uint32_t fractional = h264HeldClockMs > gCur * 1000 ? h264HeldClockMs - gCur * 1000 : 0;
    h264AudioClockMark = millis() - fractional;
  } else if (!h264Paused) h264StartMs = millis() - (uint32_t)(h264FrameNo * 1000 / h264Fps);
  h264LastHud = 0;
}
static void videoH264PauseOnly() { if (h264Active && !h264Paused) videoH264TogglePause(); }
static void videoH264SeekNotice() { toastMsg("H.264 seek needs companion MP3", 1400); }

static void h264PerformSeek(uint32_t seconds) {
  uint32_t requestedFrame = seconds * h264Fps;
  uint32_t keyOffset = 0, keyFrame = 0;
  for (uint32_t i = 0; i < h264KeyCount; ++i) {
    if (h264Keys[i].frame > requestedFrame) break;
    keyFrame = h264Keys[i].frame; keyOffset = h264Keys[i].offset;
  }
  h264SeekFrame = keyFrame; h264SeekSec = keyFrame / h264Fps;
  h264Decoder.end();
  if (!h264File.seek(keyOffset)) { h264SetFrameError(); return; }
  h264NalStarted = false; h264NalEof = false; h264NalLen = 0; h264FrameNo = keyFrame;
  if (!h264InitDecoder()) { H264_DIAG("decoder reinit failed during seek"); h264SetFrameError(); return; }
  h264Paused = true; h264Seeking = true; h264AudioPaused = true; h264HeldClockMs = h264SeekSec * 1000;
  sendCmd(A_VOL, 0, nullptr); sendCmd(A_PAUSESET, 1, nullptr); sendCmd(A_SEEK, (int32_t)h264SeekSec, nullptr);
  H264_DIAG("seek requested %lu s; resume at keyframe %lu (byte %lu)", (unsigned long)seconds, (unsigned long)h264SeekSec, (unsigned long)keyOffset);
  h264LastHud = 0;
}
static void videoH264SeekTo(uint32_t seconds) {
  if (!h264Active || !h264HasAudio || !gDur) { videoH264SeekNotice(); return; }
  if (seconds >= gDur) seconds = gDur ? gDur - 1 : 0;
  h264SeekQueuedSec = seconds; h264SeekInputMs = millis(); h264SeekPending = true;
}
static void videoH264SeekBy(int32_t seconds) {
  if (!h264Active || !h264HasAudio || !gDur) { videoH264SeekNotice(); return; }
  int64_t now = h264SeekPending ? h264SeekQueuedSec : (h264AudioReady ? h264ClockMs() / 1000 : 0);
  int64_t target = now + seconds;
  if (target < 0) target = 0;
  if (target >= gDur) target = gDur - 1;
  videoH264SeekTo((uint32_t)target);
}
static void videoH264Tick() {
  if (!h264Active) return;
  if (h264SeekPending && (uint32_t)(millis() - h264SeekInputMs) >= 300) {
    uint32_t target = h264SeekQueuedSec; h264SeekPending = false; h264PerformSeek(target);
  }
  // Keep the player open on decoder errors or end-of-file so it can be inspected.
  if (h264FrameError || h264PlaybackEnded) {
    h264Paused = true;
    if (!h264ErrorShown) {
      const char* why = h264FrameError ? "decoder error" : "video ended";
      H264_DIAG("BUILD 2026-12-01-DIAG: held on screen (%s); hold Back 3s to exit", why);
      tft.fillScreen(0);
      tft.setFont(F_UI); tft.setTextSize(1); tft.setTextColor(C_RED, 0);
      tft.drawString(h264FrameError ? "H.264 decode error" : "H.264 video ended", 82, 94);
      tft.setTextColor(C_WHITE, 0);
      tft.drawString("Playback paused; check Serial Monitor", 34, 116);
      tft.drawString("Hold Back 3s to exit", 79, 140);
      h264ErrorShown = true;
    }
    return;
  }
  if (h264AudioStarting && !h264Seeking) {
    if (gDur > 0) {
      if (!h264FpsFromDuration && h264FrameCount) {
        uint32_t measuredFps = (h264FrameCount + gDur / 2) / gDur;
        if (measuredFps >= 5 && measuredFps <= 30) h264Fps = measuredFps;
        h264FpsFromDuration = true;
        H264_DIAG("timing: %lu frames / %lu s => %lu fps", (unsigned long)h264FrameCount, (unsigned long)gDur, (unsigned long)h264Fps);
      }
      if (!h264AudioPauseSent) {
        sendCmd(A_PAUSESET, 1, nullptr); h264AudioPauseSent = true;
        h264AudioClockSec = gCur; h264AudioClockMark = millis();
      } else if (!h264AudioResetSent && (uint32_t)(millis() - h264AudioClockMark) >= 30) {
        sendCmd(A_SEEK, 0, nullptr); h264AudioResetSent = true; h264AudioClockMark = millis();
      } else if (h264AudioResetSent && (uint32_t)(millis() - h264AudioClockMark) >= 30) {
        sendCmd(A_PAUSESET, 0, nullptr); sendCmd(A_VOL, optVol, nullptr);
        h264AudioStarting = false; h264AudioReady = true; h264AudioPaused = false;
        h264AudioClockSec = gCur; h264AudioClockMark = millis(); h264StartMs = millis(); h264HeldClockMs = 0;
      }
    } else if ((uint32_t)(millis() - h264StartMs) > 5000) {
      H264_DIAG("MP3 did not report duration; continuing video silently");
      sendCmd(A_STOP, 0, nullptr); h264HasAudio = h264AudioStarting = false;
    } else return;
  }
  if (h264AudioStarting && !h264Seeking) return;
  if (h264Paused && !h264Seeking) return;
  if (!h264FirstDecodeLogged) { h264MarkStage("first_decode"); H264_DIAG("before first decode, stack watermark=%u", (unsigned)uxTaskGetStackHighWaterMark(nullptr)); h264FirstDecodeLogged = true; }
  bool more = h264DecodeNextNal();
  if (h264FrameNo > 0 && !h264FirstProcessReturnLogged) { H264_DIAG("decode returned after first frame"); h264FirstProcessReturnLogged = true; }
  if (h264FrameError) return; // handled at the top of the next tick
  if (!more && h264File.position() >= h264File.size()) {
    h264PlaybackEnded = true;
    h264BackArmed = false;
    if (h264AudioStarting || h264AudioReady) sendCmd(A_STOP, 0, nullptr);
    h264AudioStarting = h264AudioReady = h264HasAudio = false;
  }
  uint32_t now = millis();
  if ((uint32_t)(now - h264LastHud) >= 500) {
    h264LastHud = now;
    uint32_t sec = h264ClockMs() / 1000;
    char line[64];
    if (h264Seeking) snprintf(line, sizeof line, "Seeking %u:%02u / %u:%02u", h264SeekSec / 60, h264SeekSec % 60, gDur / 60, gDur % 60);
    else if (gDur) snprintf(line, sizeof line, "H.264 %s %u:%02u / %u:%02u  frame %lu", h264Paused ? "||" : ">", sec / 60, sec % 60, gDur / 60, gDur % 60, (unsigned long)h264FrameNo);
    else snprintf(line, sizeof line, "H.264 %s %u:%02u  frame %lu", h264Paused ? "||" : ">", sec / 60, sec % 60, (unsigned long)h264FrameNo);
    tft.fillRect(0, 214, 320, 26, 0); tft.setFont(F_UI); tft.setTextSize(1); tft.setTextColor(C_WHITE, 0); tft.drawString(line, 6, 216);
    if (gDur) {
      uint32_t shownSec = sec < gDur ? sec : gDur;
      int fill = (int)((uint64_t)shownSec * 304 / gDur);
      tft.drawFastHLine(8, 235, 304, C_DIM);
      if (fill > 0) tft.drawFastHLine(8, 235, fill, C_ACC);
    }
  }
}

#else
static bool videoH264Active() { return false; }
static bool videoH264Start(const String&) { toastMsg("Enable H.264 experiment in mp3_player.ino", 2500); return false; }
static void videoH264Launch(const String&) { toastMsg("Enable H.264 experiment in mp3_player.ino", 2500); }
static bool videoH264Standalone() { return false; }
static bool videoH264BackAllowed() { return true; }
static bool videoH264ErrorActive() { return false; }
static void videoH264Exit() {}
static void videoH264StandaloneMain(const String&) {}
static void videoH264Stop() {}
static void videoH264TogglePause() {}
static void videoH264PauseOnly() {}
static void videoH264SeekNotice() {}
static void videoH264Tick() {}
static void videoH264AudioEvent(uint8_t, uint32_t) {}
static void videoH264SeekBy(int32_t) {}
static void videoH264SeekTo(uint32_t) {}
#endif
