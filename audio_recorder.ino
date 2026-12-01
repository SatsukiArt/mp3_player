// ============================================================================
//  audio_recorder : S3-side Bluetooth microphone recorder
//  Hub packets: A5 5A | seq LE16 | 01 (8 kHz mu-law) | 3C | 60 mu-law bytes
//  Saved files: ordinary mono, 8 kHz, 16-bit PCM WAV under /Recordings.
// ============================================================================

enum AudioRecState : uint8_t { AR_IDLE, AR_WAIT_HUB, AR_STARTING, AR_LINKED, AR_RECORDING, AR_STOPPING, AR_ERROR };
static File audioRecFile;
static AudioRecState audioRecState = AR_IDLE;
static char audioRecPath[80] = "";
static char audioRecMessage[64] = "Press encoder 1 or tap to start";
static uint32_t audioRecPcmBytes = 0, audioRecPackets = 0, audioRecLostPackets = 0;
static uint32_t audioRecWaitSince = 0, audioRecLastFlush = 0;
static uint32_t audioRecFileBytes = 0, audioRecLastUi = 0;
static uint8_t audioRecPcmBuffer[512];
static uint16_t audioRecPcmUsed = 0;
static uint16_t audioRecExpectedSeq = 0;
static bool audioRecHaveSeq = false, audioRecCommandSent = false, audioRecWaitHub = false, audioRecWriteFailed = false;
static bool audioRecResumeMusic = false;

static void audioRecWriteLe16(uint16_t v) { uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)}; audioRecFile.write(b, sizeof(b)); }
static void audioRecWriteLe32(uint32_t v) { uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)}; audioRecFile.write(b, sizeof(b)); }
static void audioRecHeader(uint32_t dataBytes) {
  if (!audioRecFile) return;
  audioRecFile.seek(0);
  audioRecFile.write((const uint8_t*)"RIFF", 4); audioRecWriteLe32(36 + dataBytes);
  audioRecFile.write((const uint8_t*)"WAVEfmt ", 8); audioRecWriteLe32(16);
  audioRecWriteLe16(1); audioRecWriteLe16(1); audioRecWriteLe32(8000);
  audioRecWriteLe32(16000); audioRecWriteLe16(2); audioRecWriteLe16(16);
  audioRecFile.write((const uint8_t*)"data", 4); audioRecWriteLe32(dataBytes);
}
static bool audioRecFlushPcm() {
  if (!audioRecPcmUsed) return true;
  if (!audioRecFile || audioRecWriteFailed) { audioRecPcmUsed = 0; return false; }
  size_t n = audioRecFile.write(audioRecPcmBuffer, audioRecPcmUsed);
  if (n != audioRecPcmUsed) { audioRecWriteFailed = true; audioRecPcmUsed = 0; return false; }
  audioRecFileBytes += n; audioRecPcmUsed = 0; return true;
}
static int16_t audioRecUlawToPcm(uint8_t u) {
  u = (uint8_t)~u;
  int32_t t = ((u & 0x0F) << 3) + 0x84;
  t <<= (u & 0x70) >> 4;
  return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}
static bool audioRecCreateFile() {
  SD.mkdir("/Recordings");
  char stem[48]; time_t now = time(nullptr);
  if (now > 1700000000) {
    struct tm tmv; localtime_r(&now, &tmv);
    snprintf(stem, sizeof(stem), "REC_%04d%02d%02d_%02d%02d%02d", tmv.tm_year + 1900,
             tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
  } else snprintf(stem, sizeof(stem), "REC_%08lu", (unsigned long)millis());
  audioRecPath[0] = 0;
  for (int suffix = 0; suffix < 1000; suffix++) {
    if (suffix == 0) snprintf(audioRecPath, sizeof(audioRecPath), "/Recordings/%s.wav", stem);
    else snprintf(audioRecPath, sizeof(audioRecPath), "/Recordings/%s_%03d.wav", stem, suffix);
    if (!SD.exists(audioRecPath)) break;
    audioRecPath[0] = 0;
  }
  if (!audioRecPath[0]) return false;
  audioRecFile = SD.open(audioRecPath, FILE_WRITE);
  if (!audioRecFile) return false;
  audioRecPcmBytes = audioRecPackets = audioRecLostPackets = 0;
  audioRecFileBytes = 0; audioRecPcmUsed = 0; audioRecLastUi = millis();
  audioRecHaveSeq = false; audioRecExpectedSeq = 0; audioRecLastFlush = millis(); audioRecWriteFailed = false;
  audioRecHeader(0); audioRecFile.flush();
  return true;
}
static void audioRecFinalize(bool keepEmpty = false) {
  if (!audioRecFile) return;
  if (!audioRecWriteFailed) audioRecFlushPcm();
  if (audioRecFileBytes || keepEmpty) {
    audioRecHeader(audioRecFileBytes); audioRecFile.flush(); audioRecFile.close();
  } else {
    audioRecFile.close(); SD.remove(audioRecPath);
  }
}
static void audioRecPauseMusic() {
  audioRecResumeMusic = plActive && !paused && !stoppedEnd;
  if (audioRecResumeMusic) { sendCmd(A_PAUSESET, 1, nullptr); paused = true; }
}
static void audioRecResumePlayer() {
  if (audioRecResumeMusic && plActive && paused && !stoppedEnd) {
    sendCmd(A_PAUSESET, 0, nullptr); paused = false;
  }
  audioRecResumeMusic = false;
}
static void audioRecorderEnter() {
  if (optBt) hubRecorderBegin();
  screen = S_RECORDER; dirty = true;
  if (audioRecFile) return;                    // returning to the page while recording shows the live session
  audioRecState = AR_IDLE; audioRecMessage[0] = 0;
  if (!optBt) strlcpy(audioRecMessage, "Enable Bluetooth audio in Settings first", sizeof(audioRecMessage));
  else strlcpy(audioRecMessage, "Press encoder 1 or tap to start", sizeof(audioRecMessage));
}
static void audioRecorderToggle() {
  if (audioRecFile) { audioRecorderStop(); return; }
  if (!optBt) {
    audioRecState = AR_ERROR; strlcpy(audioRecMessage, "Turn Bluetooth audio on in Settings", sizeof(audioRecMessage));
    toastMsg(audioRecMessage, 1800); dirty = true; return;
  }
  hubRecorderBegin();
  if (!audioRecCreateFile()) {
    audioRecState = AR_ERROR; strlcpy(audioRecMessage, "Could not create WAV file", sizeof(audioRecMessage));
    toastMsg(audioRecMessage, 1800); dirty = true; return;
  }
  audioRecPauseMusic();
  audioRecCommandSent = false; audioRecWaitHub = true; audioRecWaitSince = millis();
  audioRecState = hubRecorderReady() ? AR_STARTING : AR_WAIT_HUB;
  strlcpy(audioRecMessage, hubRecorderReady() ? "Starting Bluetooth microphone..." : "Waiting for Bluetooth hub...", sizeof(audioRecMessage));
  if (hubRecorderReady()) audioRecorderHubReady();
  dirty = true;
}
static void audioRecorderStop() {
  audioRecWaitHub = false;
  if (!audioRecFile) { if (audioRecState != AR_ERROR) audioRecState = AR_IDLE; dirty = true; return; }
  if (audioRecCommandSent) {
    audioRecState = AR_STOPPING; strlcpy(audioRecMessage, "Stopping and saving WAV...", sizeof(audioRecMessage));
    hubRecorderCommand(false);
  } else {
    audioRecFinalize(); audioRecResumePlayer(); audioRecState = AR_IDLE;
    strlcpy(audioRecMessage, "Recording cancelled", sizeof(audioRecMessage));
  }
  dirty = true;
}
static void audioRecorderHubReady() {
  if (!audioRecFile || !audioRecWaitHub || audioRecCommandSent || !hubRecorderReady()) return;
  audioRecWaitHub = false; audioRecCommandSent = true; audioRecWaitSince = millis(); audioRecState = AR_STARTING;
  strlcpy(audioRecMessage, "Connecting to microphone...", sizeof(audioRecMessage));
  hubRecorderCommand(true); dirty = true;
}
static bool audioRecorderHandleHubLine(const char* line) {
  if (!line || strncmp(line, "REC ", 4)) return false;
  if (!strcmp(line, "REC STARTING")) {
    audioRecState = AR_STARTING; strlcpy(audioRecMessage, "Starting Bluetooth microphone...", sizeof(audioRecMessage));
  } else if (!strcmp(line, "REC READY")) {
    audioRecState = AR_STARTING; strlcpy(audioRecMessage, "Pairing / connecting microphone...", sizeof(audioRecMessage));
  } else if (!strcmp(line, "REC LINK")) {
    audioRecState = AR_LINKED; strlcpy(audioRecMessage, "Microphone linked; waiting for audio...", sizeof(audioRecMessage));
  } else if (!strcmp(line, "REC WAIT")) {
    if (audioRecFile) audioRecState = AR_STARTING;
    strlcpy(audioRecMessage, "Waiting for microphone...", sizeof(audioRecMessage));
  } else if (!strcmp(line, "REC STOPPING")) {
    if (!audioRecFile) return true;
    if (!audioRecWriteFailed) { audioRecState = AR_STOPPING; strlcpy(audioRecMessage, "Stopping and saving WAV...", sizeof(audioRecMessage)); }
  } else if (!strcmp(line, "REC STOPPED")) {
    if (!audioRecFile) return true;
    bool hadAudio = audioRecPcmBytes != 0;
    audioRecFinalize(); audioRecCommandSent = false; audioRecWaitHub = false;
    audioRecResumePlayer();
    audioRecState = hadAudio && !audioRecWriteFailed ? AR_IDLE : AR_ERROR;
    strlcpy(audioRecMessage, audioRecWriteFailed ? "Partial WAV saved after an SD write error" :
            (hadAudio ? "WAV saved to /Recordings" : "No microphone audio received"), sizeof(audioRecMessage));
  } else if (!strncmp(line, "REC ERROR", 9)) {
    if (audioRecCommandSent) hubRecorderCommand(false);
    audioRecFinalize(); audioRecCommandSent = false; audioRecWaitHub = false;
    audioRecResumePlayer();
    audioRecState = AR_ERROR; strlcpy(audioRecMessage, line, sizeof(audioRecMessage));
  } else if (!strncmp(line, "REC AUDIO ", 10) && audioRecFile) {
    if (strcmp(line, "REC AUDIO OFF") && audioRecState != AR_RECORDING && audioRecState != AR_STOPPING) {
      audioRecState = AR_LINKED; strlcpy(audioRecMessage, "Microphone connected; receiving audio...", sizeof(audioRecMessage));
    }
  }
  dirty = true; return true;
}
static void audioRecorderHandleHubFrame(const uint8_t* frame) {
  // Keep draining already-buffered UART audio until the hub's ordered STOPPED
  // line arrives; otherwise pressing stop would discard the recording's tail.
  if (!frame || !audioRecFile || frame[4] != 1 || frame[5] != 60 || audioRecWriteFailed) return;
  uint16_t seq = (uint16_t)(frame[2] | ((uint16_t)frame[3] << 8));
  if (audioRecHaveSeq && seq != audioRecExpectedSeq) audioRecLostPackets += (uint16_t)(seq - audioRecExpectedSeq);
  audioRecExpectedSeq = (uint16_t)(seq + 1); audioRecHaveSeq = true;
  int16_t pcm[60]; for (int i = 0; i < 60; i++) pcm[i] = audioRecUlawToPcm(frame[6 + i]);
  const uint8_t* src = (const uint8_t*)pcm; size_t remain = sizeof(pcm);
  while (remain) {
    size_t room = sizeof(audioRecPcmBuffer) - audioRecPcmUsed;
    size_t take = remain < room ? remain : room;
    memcpy(audioRecPcmBuffer + audioRecPcmUsed, src, take);
    audioRecPcmUsed += take; src += take; remain -= take;
    if (audioRecPcmUsed == sizeof(audioRecPcmBuffer) && !audioRecFlushPcm()) break;
  }
  if (audioRecWriteFailed) {
    audioRecWriteFailed = true; audioRecState = AR_ERROR; strlcpy(audioRecMessage, "SD write failed; stopping recording", sizeof(audioRecMessage));
    audioRecWaitHub = false; hubRecorderCommand(false); dirty = true; return;
  }
  audioRecPcmBytes += sizeof(pcm); audioRecPackets++;
  if (audioRecPackets == 1) { audioRecState = AR_RECORDING; strlcpy(audioRecMessage, "Recording microphone audio", sizeof(audioRecMessage)); }
  if ((uint32_t)(millis() - audioRecLastFlush) >= 250) { audioRecFile.flush(); audioRecLastFlush = millis(); }
  if ((uint32_t)(millis() - audioRecLastUi) >= 250) { dirty = true; audioRecLastUi = millis(); }
}
static void audioRecorderTick() {
  if (audioRecWaitHub && (uint32_t)(millis() - audioRecWaitSince) > 15000) {
    audioRecWaitHub = false; audioRecFinalize(); audioRecState = AR_ERROR;
    audioRecResumePlayer();
    strlcpy(audioRecMessage, "Bluetooth hub did not respond", sizeof(audioRecMessage)); dirty = true;
  } else if (audioRecFile && audioRecCommandSent && !audioRecPackets &&
             (uint32_t)(millis() - audioRecWaitSince) > 45000) {
    hubRecorderCommand(false); audioRecFinalize(); audioRecCommandSent = false;
    audioRecState = AR_ERROR; audioRecResumePlayer();
    strlcpy(audioRecMessage, "No microphone audio received", sizeof(audioRecMessage)); dirty = true;
  }
}
static void audioRecorderShutdown() {
  if (!audioRecFile) return;
  audioRecorderStop();
  uint32_t start = millis();
  while (audioRecFile && audioRecState == AR_STOPPING && (uint32_t)(millis() - start) < 350) {
    hubPoll(); delay(2);
  }
  if (audioRecFile) audioRecFinalize();
  audioRecResumeMusic = false;                 // don't restart music while the board is entering deep sleep
}
static void drawAudioRecorder() {
  g.fillScreen(C_BG); drawTopBar("VOICE RECORDER"); g.setFont(F_UI);
  uint16_t col = audioRecState == AR_RECORDING ? C_RED : audioRecState == AR_ERROR ? C_YEL : C_ACC;
  g.fillCircle(160, 58, 17, audioRecState == AR_RECORDING ? C_RED : C_DARK);
  g.drawCircle(160, 58, 24, col);
  const char* state = "READY";
  switch (audioRecState) {
    case AR_WAIT_HUB: state = "WAITING FOR HUB"; break;
    case AR_STARTING: state = "CONNECTING"; break;
    case AR_LINKED: state = "MIC CONNECTED"; break;
    case AR_RECORDING: state = "RECORDING"; break;
    case AR_STOPPING: state = "SAVING"; break;
    case AR_ERROR: state = "ERROR"; break;
    default: break;
  }
  g.setTextColor(col); g.drawString(state, (320 - g.textWidth(state)) / 2, 92);
  String msg = fitText(String(audioRecMessage), 300);
  g.setTextColor(C_WHITE); g.drawString(msg.c_str(), (320 - g.textWidth(msg.c_str())) / 2, 116);
  char tm[24]; uint32_t secs = audioRecPcmBytes / 16000;
  snprintf(tm, sizeof(tm), "%02u:%02u  %lu dropped", (unsigned)(secs / 60), (unsigned)(secs % 60), (unsigned long)audioRecLostPackets);
  g.setTextColor(C_ACC); g.drawString(tm, (320 - g.textWidth(tm)) / 2, 145);
  if (audioRecPath[0]) g.drawString(fitText(String(audioRecPath), 300).c_str(), 10, 174);
  else { g.setTextColor(C_DIM); g.drawString("Files are saved as 8 kHz mono WAV", 10, 174); }
  g.setTextColor(C_DIM); g.drawString(audioRecFile ? "Encoder 1 / tap: stop and save" : "Encoder 1 / tap: start recording", 24, 208);
  g.drawString("Back button stops and returns to files", 25, 224);
}
