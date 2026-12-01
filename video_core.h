// ============================================================================
//  video_core.h : the brain of the movie player (no Arduino calls, so it is stress-tested on a PC)
//
//  The sound is the master clock. The picture follows it, frame by frame, skipping frames when the chip is late.
//  Seeking is designed to survive keys hammered back and forth:
//    * every seek key only moves a TARGET; the picture jumps to the target at once (a preview, at most one every 70 ms)
//    * the sound keeps running but SILENT while you scrub (no pause/resume toggling, no old sound leaking out)
//    * only when the keys have been quiet for 300 ms is the sound moved, ONCE, to the final target
//    * after that the picture waits for the sound to report a time near the target before it runs, so a stale time
//      left over from before the seek can never drag the picture back
//    * if the sound never arrives it is asked again twice, then the picture runs on its own clock
//  Env supplies: millis(), audioSec(), audioFailed(), audioEnded(), audioPlay(sec), audioSeek(sec), audioMute(bool),
//                audioPause(bool) (must be idempotent), audioStop(), showFrame(k), overlay(info), keepAwake()
// ============================================================================
#pragma once
#include <stdint.h>

#define VID_SETTLE_MS       300      // seek keys quiet for this long = scrubbing is over
#define VID_PREVIEW_MS       70      // at most one preview picture per this time while scrubbing
#define VID_GATE_PLAY_MS   2500      // while playing, a sound time further than this from our clock is ignored
#define VID_SYNC_LAND_MS   800       // seek is close enough despite the audio library's whole-second clock
#define VID_SYNC_SETTLE_DRIFT_MS 1200 // allow whole-second clock quantization, but reject a stale clock several seconds away
#define VID_SYNC_DEAD_MS    500      // right after asking for a seek / play the sound's clock is not trusted for this long (the seek takes time to land)
#define VID_POST_SEEK_SETTLE_MS 300  // after a seek lands, let the audio clock settle before unmuting/restarting the picture
#define VID_LOCK_TIMEOUT   5000      // ... within this long, or the sound is asked again (patient: asking again makes a slow seek jump back)
#define VID_OVERLAY_MS     3000      // controls stay visible this long after the last key
#define VID_END_MARGIN_MS  1500      // seeking never goes closer to the end than this
#define VID_AV_OFFSET_MS   -280      // startup offset: user-tuned value that aligns the first playback
#define VID_SEEK_AV_OFFSET_MS 200    // seek offset: delay picture because it was leading after position changes
#define VID_AUDIO_CLOCK_ROUND_MS 500 // ESP32-audioI2S returns rounded whole seconds; map each value to its bucket midpoint

enum VidState : uint8_t { VS_IDLE, VS_SYNC, VS_PLAYING, VS_PAUSED, VS_SEEKING, VS_ENDED };
struct VidOverlay { int64_t posMs, durMs, targetMs; uint8_t state; bool wantPlay, visible, silent; };

template <class Env> struct VideoCore {
  Env& e;
  explicit VideoCore(Env& env) : e(env) {}
  uint32_t frames = 0, fps = 20; int64_t durMs = 0; bool hasAudio = true, freeRun = false, audioDead = false;
  VidState st = VS_IDLE;
  uint32_t t0 = 0; int64_t holdMs = 0;                                   // while running: position = now - t0
  uint32_t lastA = 0xFFFFFFFFu, rejectA = 0; bool disciplined = false; uint8_t rejects = 0;
  int64_t target = 0, scrubFrom = 0; uint32_t lastSeekInput = 0, lastPreview = 0, lastInputMs = 0; bool previewDue = false, wantPlay = true, scrubFromPlaying = false;
  bool muted = false, audioSeekPending = false; uint32_t pendingSec = 0;
  uint32_t syncStart = 0, syncDeadUntil = 0, syncSec = 0; uint8_t syncTries = 0; int32_t shown = -1;
  bool syncSettle = false, syncCandidate = false; uint32_t syncCandidateAt = 0, syncSettleUntil = 0; int64_t syncCandidateMs = 0;
  int32_t activeAvOffsetMs = VID_AV_OFFSET_MS;

  // ---------------- helpers ----------------
  int64_t clampPos(int64_t p) const { int64_t hi = durMs - VID_END_MARGIN_MS; if (hi < 0) hi = 0; return p < 0 ? 0 : (p > hi ? hi : p); }
  int64_t audioPosMs(uint32_t sec) const {
    int64_t p = (int64_t)sec * 1000 - VID_AUDIO_CLOCK_ROUND_MS - activeAvOffsetMs;
    return p < 0 ? 0 : p;
  }
  uint32_t frameAt(int64_t ms) const { int64_t k = ms * fps / 1000; if (k < 0) k = 0; if (k >= (int64_t)frames) k = (int64_t)frames - 1; return (uint32_t)k; }
  void show(uint32_t k) { e.showFrame(k); shown = (int32_t)k; }
  void setMute(bool m) { if (m != muted) { muted = m; e.audioMute(m); } }
  int64_t pos(uint32_t now) const {
    switch (st) {
      case VS_PLAYING: { int64_t p = (int32_t)(now - t0); return p < 0 ? 0 : p; }
      case VS_SEEKING: return target;
      case VS_ENDED:   return durMs;
      default:         return holdMs;                                    // SYNC, PAUSED
    }
  }
  uint32_t positionSec(uint32_t now) const { return (uint32_t)(pos(now) / 1000); }
  void touch() { lastInputMs = e.millis(); }

  // ---------------- start / stop ----------------
  void begin(uint32_t nFrames, uint32_t framesPerSec, bool audio, uint32_t startSec) {
    frames = nFrames; fps = framesPerSec; durMs = (int64_t)frames * 1000 / fps; hasAudio = audio; freeRun = false; audioDead = false;
    uint32_t now = e.millis(); lastInputMs = now; wantPlay = true; shown = -1; muted = false; audioSeekPending = false; scrubFromPlaying = false;
    int64_t start = clampPos((int64_t)startSec * 1000); if (hasAudio) start = (start / 1000) * 1000;
    holdMs = start; show(frameAt(start));
    if (hasAudio) { setMute(true); e.audioPlay((uint32_t)(start / 1000)); startSync(now, (uint32_t)(start / 1000)); }   // silent until the sound is where it should be
    else { t0 = now - (uint32_t)start; st = VS_PLAYING; }
  }
  int64_t stop() {
    uint32_t now = e.millis(); int64_t p = pos(now);
    if (st != VS_IDLE) { e.audioStop(); muted = false; }
    st = VS_IDLE; return p;
  }

  // ---------------- clock ----------------
  void startSync(uint32_t now, uint32_t sec, bool settleAfterSeek = false) {
    holdMs = (int64_t)sec * 1000; syncSec = sec; syncStart = now;
    syncDeadUntil = now + VID_SYNC_DEAD_MS; syncTries = 0;
    activeAvOffsetMs = settleAfterSeek ? VID_SEEK_AV_OFFSET_MS : VID_AV_OFFSET_MS;
    syncSettle = settleAfterSeek; syncCandidate = false; st = VS_SYNC;
    lastA = 0xFFFFFFFFu; disciplined = false; rejects = 0;
  }
  void enterRun(uint32_t now, int64_t p, bool unmute) {                   // leave SYNC: the picture starts moving (or waits, if the user paused meanwhile)
    holdMs = p;
    if (hasAudio && !freeRun) { lastA = e.audioSec(); }
    if (wantPlay) { if (unmute) setMute(false); t0 = now - (uint32_t)p; disciplined = false; rejects = 0; st = VS_PLAYING; }
    else { if (hasAudio && !freeRun) e.audioPause(true); if (unmute) setMute(false); st = VS_PAUSED; }          // pause first, so nothing is heard
  }
  void tickSync(uint32_t now) {
    if (hasAudio && !freeRun && e.audioFailed()) freeRun = true;
    if (freeRun || !hasAudio) { enterRun(now, holdMs, false); return; }          // (a sound that failed stays silent)
    if ((int32_t)(now - syncDeadUntil) < 0) return;                                  // too soon after the request: the sound's clock may still show the old place
    if (!e.audioReady()) {
      if ((int32_t)(now - syncStart) > VID_LOCK_TIMEOUT) {
        if (syncTries < 2) { syncTries++; e.audioSeek(syncSec); syncStart = now; syncDeadUntil = now + VID_SYNC_DEAD_MS; }
        else { freeRun = true; enterRun(now, holdMs, false); }
      }
      return;
    }
    uint32_t a = e.audioSec();
    int64_t am = audioPosMs(a), d = am - holdMs;
    int64_t ad = d < 0 ? -d : d;
    if (ad <= VID_SYNC_LAND_MS) {
      if (!syncSettle) { enterRun(now, am, true); return; }
      if (!syncCandidate) {
        syncCandidate = true; syncCandidateMs = am; syncCandidateAt = now;
        syncSettleUntil = now + VID_POST_SEEK_SETTLE_MS;
      }
    } else {
      syncCandidate = false;
    }
    if (syncCandidate) {
      if ((int32_t)(now - syncSettleUntil) < 0) return;
      // Do not trust the single clock value that first appeared near the target.
      // A seek can leave a stale timestamp visible while the decoder/output catches up.
      // Re-read after settling and verify that it advanced with the candidate timeline.
      int64_t expectedMs = syncCandidateMs + (int32_t)(now - syncCandidateAt);
      int64_t settledMs = audioPosMs(e.audioSec());
      int64_t driftMs = settledMs - expectedMs;
      if (driftMs < 0) driftMs = -driftMs;
      if (driftMs > VID_SYNC_SETTLE_DRIFT_MS) {
        syncCandidate = false;
        if (syncTries < 2) {
          syncTries++; e.audioSeek(syncSec); syncStart = now;
          syncDeadUntil = now + VID_SYNC_DEAD_MS;
        }
        return;
      }
      syncSettle = false; syncCandidate = false; enterRun(now, expectedMs, true); return;
    }
    if ((int32_t)(now - syncStart) > VID_LOCK_TIMEOUT) {
      if (syncTries < 2) { syncTries++; e.audioSeek(syncSec); syncStart = now; syncDeadUntil = now + VID_SYNC_DEAD_MS; }          // the sound did not follow: ask again
      else { freeRun = true; enterRun(now, holdMs, false); }                               // give up: run on our own clock, and keep the sound silent (it is in the wrong place)
    }
  }
  void discipline(uint32_t now) {                                         // called while playing: pull our clock to the sound, once per second
    uint32_t a = e.audioSec(); if (a == lastA) return;
    lastA = a;
    int64_t am = audioPosMs(a);
    int64_t cur = (int32_t)(now - t0), d = am - cur, ad = d < 0 ? -d : d;
    if (ad > VID_GATE_PLAY_MS) {                                          // stale, or the sound stalled and came back far behind
      if (rejects > 0 && a == rejectA + 1) rejects++; else rejects = 1;
      rejectA = a;
      if (rejects >= 2) { t0 = now - (uint32_t)am; rejects = 0; disciplined = true; }   // two readings in a row that advance: the sound is really there, follow it
      return;
    }
    rejects = 0;
    if (!disciplined || ad > 80) { t0 = now - (uint32_t)am; disciplined = true; }       // snap after a late frame; smaller errors are eased out
    else t0 = now - (uint32_t)(cur + d / 4);                                              // otherwise a gentle pull
  }
  void toEnded() { e.audioStop(); muted = false; audioDead = true; holdMs = durMs; st = VS_ENDED; }
  void tickPlay(uint32_t now) {
    if (hasAudio && !freeRun) {
      if (e.audioFailed()) freeRun = true;
      else if (e.audioEnded()) { toEnded(); return; }
      else discipline(now);
    }
    int64_t p = pos(now);
    if (p >= durMs) { toEnded(); return; }
    uint32_t k = frameAt(p);                                                // one picture per call; a late chip simply skips ahead
    int32_t back = shown - (int32_t)k;
    if (back < 0 || shown < 0 || back > (int32_t)(2 * fps)) { if ((int32_t)k != shown) show(k); }   // a small step back (a clock correction) holds the picture instead of jumping back
  }

  // ---------------- seeking ----------------
  void enterScrub() {
    uint32_t now = e.millis(); lastInputMs = now;
    if (st == VS_SEEKING) return;
    int64_t cur = pos(now);
    scrubFromPlaying = (st == VS_PLAYING);
    if (st == VS_PLAYING || st == VS_ENDED) wantPlay = true; else if (st == VS_PAUSED) wantPlay = false;   // (SYNC keeps its intent)
    if (hasAudio && !freeRun && (st == VS_PLAYING || st == VS_SYNC)) setMute(true);                        // the sound runs on, silent
    scrubFrom = cur; target = cur; st = VS_SEEKING;
  }
  void seekBy(int64_t deltaMs) { if (st == VS_IDLE) return; enterScrub(); target = clampPos(target + deltaMs); lastSeekInput = e.millis(); previewDue = true; }
  void seekTo(int64_t ms)      { if (st == VS_IDLE) return; enterScrub(); target = clampPos(ms);           lastSeekInput = e.millis(); previewDue = true; }
  void finishSeek(uint32_t now) {
    if (!hasAudio || freeRun) {
      uint32_t k = frameAt(target); if ((int32_t)k != shown) show(k);
      holdMs = target; if (wantPlay) { t0 = now - (uint32_t)target; disciplined = false; st = VS_PLAYING; } else st = VS_PAUSED;
      return;
    }
    // This audio library seeks in whole seconds. Snap the final picture to the
    // nearest second too; leaving the scrub preview frame on screen can put
    // the video almost a second ahead while the sound starts at the lower second.
    uint32_t sec = (uint32_t)((target + 500) / 1000);
    int64_t tgt = (int64_t)sec * 1000;
    tgt = clampPos(tgt);
    uint32_t k = frameAt(tgt); if ((int32_t)k != shown) show(k);
    holdMs = tgt;
    if (wantPlay) {
      setMute(true); e.audioPause(false);
      if (audioDead) e.audioPlay(sec); else e.audioSeek(sec);
      audioDead = false; startSync(now, sec, true);
    } else {
      e.audioPause(true); setMute(false);                                  // paused: nothing audible; the sound is moved when playing resumes
      audioSeekPending = true; pendingSec = sec; st = VS_PAUSED;
    }
  }
  void tickSeek(uint32_t now) {
    if (previewDue && (uint32_t)(now - lastPreview) >= VID_PREVIEW_MS) { uint32_t k = frameAt(target); if ((int32_t)k != shown) show(k); lastPreview = now; previewDue = false; }
    if ((uint32_t)(now - lastSeekInput) >= VID_SETTLE_MS) finishSeek(now);
  }

  // ---------------- pause ----------------
  void resumeFromPause(uint32_t now) {
    wantPlay = true;
    if (!hasAudio || freeRun) { t0 = now - (uint32_t)holdMs; disciplined = false; st = VS_PLAYING; return; }
    if (audioSeekPending) {
      setMute(true); e.audioPause(false);
      if (audioDead) e.audioPlay(pendingSec); else e.audioSeek(pendingSec);
      audioDead = false; audioSeekPending = false; startSync(now, pendingSec, true); return;
    }
    e.audioPause(false); t0 = now - (uint32_t)holdMs; disciplined = false; lastA = e.audioSec(); st = VS_PLAYING;
  }
  void togglePause() {
    uint32_t now = e.millis(); lastInputMs = now;
    switch (st) {
      case VS_PLAYING: holdMs = pos(now); st = VS_PAUSED; wantPlay = false; if (hasAudio && !freeRun) e.audioPause(true); break;
      case VS_PAUSED:  resumeFromPause(now); break;
      case VS_SEEKING:
      case VS_SYNC:    wantPlay = !wantPlay; break;
      case VS_ENDED:   enterScrub(); target = 0; lastSeekInput = now - VID_SETTLE_MS; previewDue = true; break;    // play again from the start
      default: break;
    }
  }

  // ---------------- main call ----------------
  void tick() {
    if (st == VS_IDLE) return;
    uint32_t now = e.millis();
    e.keepAwake();
    switch (st) { case VS_SYNC: tickSync(now); break; case VS_PLAYING: tickPlay(now); break; case VS_SEEKING: tickSeek(now); break; default: break; }
    VidOverlay o; o.posMs = pos(now); o.durMs = durMs; o.targetMs = target; o.state = st; o.wantPlay = wantPlay; o.silent = freeRun || !hasAudio;
    o.visible = (st != VS_PLAYING) || (int32_t)(now - lastInputMs) < VID_OVERLAY_MS;
    e.overlay(o);
  }
};
