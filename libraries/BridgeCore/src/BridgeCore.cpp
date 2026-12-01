#include "BridgeCore.h"
#include <USB.h>
#include <USBMIDI.h>
#include <NimBLEDevice.h>
#include <stdarg.h>
#include <Preferences.h>
#include "bandbox.h"
#include "effects.h"
#include "config.h"

static const char *SERVICE_UUID = "65786365-6c70-6f69-6e74-2e636f6d0000";
static const char *WRITE_UUID   = "65786365-6c70-6f69-6e74-2e636f6d0002";
static const char *NOTIFY_UUID  = "65786365-6c70-6f69-6e74-2e636f6d0001";

static USBMIDI MIDI("Chocolate+ Bridge");
static BridgeUi *ui = nullptr;

// ---- state -------------------------------------------------------------------------------
static int page = 0;
static int presetNo = 1;
static bool tunerOn = false, loopRecording = false, loopHasTake = false, loopPlaying = false, boostOn = false;
static uint32_t lastKeyMs[4], lastUndoMs = 0, loopActMs = 0, loopPollMs = 0;
static uint8_t loopPollStep = 0;
static bool loopRecRead = false;  // 0x3140 read once per visit of the looper page
static bool loopQuiet = false;
// The amp's 0x3143/0x3146 values are not time (500 for a ~12 s loop, 3214 for ~9.6 s) and read replies arrive in bursts.
// The loop phase is kept locally: period = time between the amp's wrap notifications (0x3146 = 0, pushed at each wrap).
static uint32_t loopPeriodMs = 0, loopWrapAt = 0, loopRecAt = 0, loopFrozen = 0;
static String lastEvent = "-", lastNotify = "-", ampName = "-";
static uint8_t ampChannel = CHANNEL_TRIO;
static volatile bool dirty = true;
static bool usbSeen = false;
static volatile bool hbPending = false;
// preset inventory (feature 0x3440): repeated [id, genre, name length, UTF-8 name], may span several packets
static const int MAX_PRESETS = 48;
static uint8_t invBuf[1600]; static size_t invLen = 0;
static uint8_t presetIds[MAX_PRESETS]; static String presetNames[MAX_PRESETS]; static int presetCount = 0;
static volatile bool needInit = false;
static float tunerHz = 0; static int tunerString = 0; static uint32_t tunerMs = 0;
// practice tools (drum machine / metronome), touch-only page; values follow the amp's replies and notifications
static int practiceTarget = 0;  // 0 drum, 1 metronome
static bool drumOn = false, metroOn = false;
static int drumBpm = 0, metroBpm = 0;  // 0 = not read yet
static uint8_t drumPat = bandbox::DRUM_PATTERN_MIN, metroMeter = 2;
static uint32_t practiceActMs = 0, practicePollMs = 0; static uint8_t practicePollStep = 0;
// effect chain of the current preset (saved detail, kept in step with our own changes and the amp's reports)
static fx::Preset fxp; static int fxBank = 0; static uint32_t fxReqAt = 0;  // fxReqAt: when to (re)request the detail, 0 = never
// backing music volume (0..32) and pitch shift (-3..3)
static int musicVol = -1, pitch = 0; static bool pitchKnown = false; static uint32_t toolsActMs = 0, toolsPollMs = 0; static uint8_t toolsPollStep = 0;
// the amp's favourite presets (hardware preset buttons)
static uint8_t favIds[32]; static int favCount = 0;
static const char *DRUM_NAMES[bandbox::DRUM_PATTERN_COUNT] = {"blues 1", "blues 2", "country", "funk", "metal", "pop", "punk", "rnb", "reggae", "rock 1", "rock 2", "jazz"};
static const char *METER_NAMES[bandbox::METER_COUNT] = {"2/4", "3/4", "4/4", "6/8"};

static volatile BleState bleState = B_SCAN;
static NimBLEAddress foundAddr;
static NimBLEClient *client = nullptr;
static NimBLERemoteCharacteristic *wChr = nullptr;

// ---- diagnostics log (shown on screen; there is no serial port in USB-MIDI mode) ------------
static String logLines[8]; static int logN = 0;
static void dlog(const char *fmt, ...) {
  char b[80]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
  if (logN == 8) { for (int i = 1; i < 8; i++) logLines[i - 1] = logLines[i]; logN = 7; }
  logLines[logN++] = b; dirty = true; Serial.println(b);
}

// ---- BLE ---------------------------------------------------------------------------------
// Unnamed devices (opt-in setting): the Solo can advertise with no name and no manufacturer data. Such a device is probed by
// connecting and checking for the amp's service; rejected addresses are remembered, the first accepted one is pinned in flash.
static bool foundUnnamed = false;
static std::string rejected[16]; static int rejectedN = 0; static std::string pinnedAddr;
static BridgeSettings settings = {true, EXPR_INVERT, 3, 2, 0, false, false};
static bool isRejected(const std::string &a) { for (int i = 0; i < rejectedN && i < 16; i++) if (rejected[i] == a) return true; return false; }
class ScanCb : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice *d) override {
    if (bleState != B_SCAN) return;
    std::string n = d->getName();
    bool unnamed = false;
    if (n.empty()) {
      if (!settings.anonScan || d->haveManufacturerData()) return;
      std::string a = d->getAddress().toString();
      if (isRejected(a) || (!pinnedAddr.empty() && a != pinnedAddr)) return;
      unnamed = true; n = "(unnamed)";
    } else if (n.find(AMP_NAME_MATCH) == std::string::npos) return;
    dlog("found %s %s", n.c_str(), d->getAddress().toString().c_str());
    ampName = n.c_str(); foundUnnamed = unnamed;
    ampChannel = (n.find("Trio") != std::string::npos) ? CHANNEL_TRIO : (n.find("Solo") != std::string::npos || unnamed) ? CHANNEL_SOLO : CHANNEL_TRIO;
    foundAddr = d->getAddress();
    bleState = B_FOUND;
    NimBLEDevice::getScan()->stop();
  }
} scanCb;

class ClientCb : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient *, int reason) override {
    dlog("disconnected r=%d", reason);
    wChr = nullptr; bleState = B_SCAN; dirty = true;
  }
} clientCb;

static void notifyCb(NimBLERemoteCharacteristic *, uint8_t *d, size_t n, bool) {
  uint16_t cmd = n >= 4 ? d[2] | (d[3] << 8) : 0;
  if (cmd == 4) return;  // keepalive: not logged
  // read replies (cmd 1) may be fragmented: header = cmd:2 count index len:2, payload = status:2 feature:2 vlen:2 value
  if (cmd == 1 && n >= 8) {
    uint8_t count = d[4], idx = d[5];
    if (idx == 0) invLen = 0;
    if (invLen + (n - 8) <= sizeof invBuf) { memcpy(invBuf + invLen, d + 8, n - 8); invLen += n - 8; }
    if (idx + 1 >= count && invLen >= 6 && invBuf[2] == 0x40 && invBuf[3] == 0x34) {
      size_t vl = invBuf[4] | (invBuf[5] << 8), pos = 6, end = 6 + vl < invLen ? 6 + vl : invLen;
      int c = 0;
      while (pos + 3 <= end && c < MAX_PRESETS) {
        uint8_t id = invBuf[pos], len = invBuf[pos + 2]; pos += 3;
        if (pos + len > end) break;
        presetIds[c] = id; presetNames[c] = String(std::string((char *)invBuf + pos, len).c_str()); pos += len; c++;
      }
      presetCount = c; dlog("presets: %d names", c); dirty = true;
    }
    if (idx + 1 >= count && invLen >= 6 && invBuf[2] == 0x44 && invBuf[3] == 0x34) {  // saved preset detail (effect chain)
      size_t vl = invBuf[4] | (invBuf[5] << 8);
      if (6 + vl <= invLen && fx::parseDetail(invBuf + 6, vl, fxp)) { dlog("fx: %s", fxp.name); dirty = true; }
      else dlog("fx detail not parsed (%u bytes)", (unsigned)vl);
    }
  }
  // amp-side preset selection report (0x3442: channel, preset)
  for (size_t o2 = 10; n >= 8 && o2 + 4 <= n;) {
    uint16_t ft = d[o2] | (d[o2 + 1] << 8), vl2 = d[o2 + 2] | (d[o2 + 3] << 8);
    if (o2 + 4 + vl2 > n) break;
    if (ft == 0x3442 && vl2 >= 2 && d[o2 + 4] == ampChannel) {
      if (presetNo != d[o2 + 5]) { presetNo = d[o2 + 5]; fxp.valid = false; fxReqAt = millis() + 300; }
      dirty = true;
    }
    o2 += 4 + vl2;
  }
  // tuner measurement (feature 0x3106): f32 freq, u8 string, f32 result, u8 signal
  bool tuner = false;
  size_t o = 10;  // after header(8) + status(2)
  while (n >= 8 && o + 4 <= n) {
    uint16_t feat = d[o] | (d[o + 1] << 8), vl = d[o + 2] | (d[o + 3] << 8);
    if (o + 4 + vl > n) break;
    if (feat == 0x0002 && cmd == 3) hbPending = true;  // answered from the main loop
    if ((cmd == 1 || cmd == 3) && vl >= 1 && (feat == 0x3140 || feat == 0x3145 || feat == 0x3148) && millis() - loopActMs > 600) {
      uint8_t v = d[o + 4]; bool rec = loopRecording, pl = loopPlaying, take = loopHasTake;
      if (feat == 0x3140 && v <= 3) rec = v != 0;        // 1..3 recording (first/second/third layer)
      if (feat == 0x3145 && v <= 3) pl = v == 1 || v == 3;
      if (feat == 0x3148) take = v > 0;
      if (rec != loopRecording || pl != loopPlaying || take != loopHasTake) {
        loopRecording = rec; loopPlaying = pl; loopHasTake = take; dirty = true;
        dlog("looper state: rec %d play %d layers>0 %d", rec, pl, take);
      }
      loopQuiet = true;
    }
    if (cmd == 3 && vl == 2 && feat == 0x3146 && d[o + 4] == 0 && d[o + 5] == 0) {  // loop wrapped
      uint32_t now = millis(), gap = now - loopWrapAt;
      if (loopWrapAt && (!loopPeriodMs || (gap > loopPeriodMs * 3 / 4 && gap < loopPeriodMs * 5 / 4))) loopPeriodMs = loopPeriodMs ? (loopPeriodMs + gap) / 2 : gap;
      loopWrapAt = now; loopQuiet = true; dirty = true;
    }
    if ((cmd == 1 || cmd == 3) && vl >= 1 && ((feat >= 0x3000 && feat <= 0x3002) || (feat >= 0x3040 && feat <= 0x3042)) && millis() - practiceActMs > 600) {
      uint8_t v = d[o + 4]; bool changed = false;
      if (feat == 0x3000 && v <= 1) { changed = drumOn != (v == 1); drumOn = v == 1; }
      if (feat == 0x3040 && v <= 1) { changed = metroOn != (v == 1); metroOn = v == 1; }
      if (feat == 0x3001 && v >= bandbox::BPM_MIN && v <= bandbox::BPM_MAX) { changed = drumBpm != v; drumBpm = v; }
      if (feat == 0x3041 && v >= bandbox::BPM_MIN && v <= bandbox::BPM_MAX) { changed = metroBpm != v; metroBpm = v; }
      if (feat == 0x3002 && v >= bandbox::DRUM_PATTERN_MIN && v < bandbox::DRUM_PATTERN_MIN + bandbox::DRUM_PATTERN_COUNT) { changed = drumPat != v; drumPat = v; }
      if (feat == 0x3042 && v < bandbox::METER_COUNT) { changed = metroMeter != v; metroMeter = v; }
      if (changed) { dirty = true; dlog("practice %04X = %u", feat, v); }
      loopQuiet = true;
    }
    if (cmd == 3 && feat == 0x3444 && vl >= 4 && fx::parseDetail(d + o + 4, vl, fxp)) { dlog("fx: %s", fxp.name); dirty = true; }
    if ((cmd == 1 || cmd == 3) && feat == 0x3445 && vl >= 8 && d[o + 4] == ampChannel) {  // effect change report
      if (d[o + 4 + 4] != 255 && fxp.valid && d[o + 4 + 3] < fx::SLOTS && fxp.slots[d[o + 4 + 3]].present &&
          (d[o + 4 + 4] != fxp.slots[d[o + 4 + 3]].algo || d[o + 4 + 5] != fxp.slots[d[o + 4 + 3]].config)) fxReqAt = millis() + 200;  // model changed: re-read
      else if (fx::applyReport(fxp, d + o + 4, vl)) dirty = true;
    }
    if ((cmd == 1 || cmd == 3) && feat == 0x3449 && vl >= 2 && vl == 2u + d[o + 5]) {  // favourite presets: [?, count, ids...]
      int c = d[o + 5] < 32 ? d[o + 5] : 32; for (int i = 0; i < c; i++) favIds[i] = d[o + 6 + i];
      if (c != favCount) dlog("favourites: %d", c);
      favCount = c; dirty = true;
    }
    if ((cmd == 1 || cmd == 3) && vl >= 1 && feat == 0x2D42 && d[o + 4] <= 32 && millis() - toolsActMs > 600) {
      if (musicVol != d[o + 4]) { musicVol = d[o + 4]; dirty = true; }
      if (cmd == 1) loopQuiet = true;
    }
    if ((cmd == 1 || cmd == 3) && vl >= 1 && feat == 0x30C1 && (int8_t)d[o + 4] >= -3 && (int8_t)d[o + 4] <= 3 && millis() - toolsActMs > 600) {
      if (!pitchKnown || pitch != (int8_t)d[o + 4]) { pitch = (int8_t)d[o + 4]; pitchKnown = true; dirty = true; }
      if (cmd == 1) loopQuiet = true;
    }
    if (feat == 0x3106 && vl == 10) {
      float f; memcpy(&f, d + o + 4, 4);
      tuner = true; tunerHz = d[o + 13] ? f : 0; tunerString = d[o + 8]; tunerMs = millis(); dirty = true;
    }
    if (feat == 0x3804 && vl >= 2 && d[o + 4] == 1 && d[o + 5] != 2 && tunerOn) { tunerOn = false; lastEvent = "tuner closed by amp"; dlog("EXIT: amp page state %u", d[o + 5]); }
    o += 4 + vl;
  }
  if (tuner) return;  // ~10 per second: keep out of the log
  if (loopQuiet) { loopQuiet = false; return; }  // looper poll replies: only state changes are logged
  char b[56]; int k = 0;
  size_t m = n > 24 ? 24 : n;
  k += snprintf(b, sizeof b, "N%u c%u ", (unsigned)n, cmd);
  for (size_t i = 8; i < m; i++) k += snprintf(b + k, sizeof b - k, "%02X", d[i]);
  lastNotify = b; dlog("%s", b);
  if (n > 24) { k = 0; for (size_t i = 24; i < n && i < 48; i++) k += snprintf(b + k, sizeof b - k, "%02X", d[i]); dlog("  +%s", b); }
}

static void startScan() {
  auto *s = NimBLEDevice::getScan();
  s->setScanCallbacks(&scanCb, true);
  s->setActiveScan(true);   // the name is in the scan response
  s->setInterval(100); s->setWindow(99);
  s->clearResults();
  s->start(0, false);
}

static bool bleConnect() {
  if (!client) {
    client = NimBLEDevice::createClient(); client->setClientCallbacks(&clientCb, false);
    client->setConnectTimeout(8000);
  }
  dlog("connecting...");
  if (!client->connect(foundAddr)) { dlog("connect failed e=%d", client->getLastError()); return false; }
  dlog("connected, discovering");
  auto *svc = client->getService(SERVICE_UUID);
  if (!svc) {
    dlog("service not found");
    for (auto *x : client->getServices(true)) dlog("svc %s", x->getUUID().toString().c_str());
    if (foundUnnamed) { rejected[rejectedN % 16] = foundAddr.toString(); rejectedN++; if (rejectedN >= 32) rejectedN = 16; }
    client->disconnect(); return false;
  }
  wChr = svc->getCharacteristic(WRITE_UUID);
  auto *nChr = svc->getCharacteristic(NOTIFY_UUID);
  dlog("write chr %s, notify chr %s", wChr ? "ok" : "MISSING", nChr ? "ok" : "MISSING");
  if (nChr && nChr->canNotify()) dlog("subscribe %s", nChr->subscribe(true, notifyCb) ? "ok" : "failed");
  if (!wChr) { client->disconnect(); return false; }
  if (foundUnnamed && pinnedAddr.empty()) {  // first unnamed amp accepted: pin it
    pinnedAddr = foundAddr.toString();
    Preferences pr; if (pr.begin("bridge", false)) { pr.putString("anonAddr", pinnedAddr.c_str()); pr.end(); }
    dlog("pinned unnamed amp %s", pinnedAddr.c_str());
  }
  bleState = B_CONNECTED; dlog("AMP READY"); needInit = true; return true;
}

static bool send(const uint8_t *f, size_t n) {
  if (bleState != B_CONNECTED || !wChr) { lastEvent += " (no amp)"; return false; }
  bool ok = wChr->writeValue(f, n, true);  // Write Request; the JBL app does the same
  if (!ok) { lastEvent += " (write failed)"; dlog("write failed"); }
  return ok;
}

// ---- actions -----------------------------------------------------------------------------
// Effect slot an action toggles: the Stomp page keys are fixed (COM 1, MOD 5, DLY 6; Stomp 2: GAT 0, WAH 2, RVB 7),
// the Effects page keys follow the bank.
static int fxSlotOf(Action a) {
  switch (a) {
    case ACT_FX_COM: return 1; case ACT_FX_MOD: return 5; case ACT_FX_DLY: return 6;
    case ACT_FX_GAT: return 0; case ACT_FX_WAH: return 2; case ACT_FX_RVB: return 7;
    default: return fxBank * 4 + (a - ACT_FX_SLOT_A);
  }
}
static bool isStompPage(int pg) { return pg == PG_STOMP || pg == PG_STOMP2; }

// Next/previous preset: all 1..27, or only the amp's favourites when that setting is on and the list is known.
static int stepPreset(int dir) {
  if (settings.favOnly && favCount > 0) {
    int best = -1;
    for (int i = 0; i < favCount; i++) {  // nearest favourite in the direction, else wrap to the far end
      int id = favIds[i];
      if (dir > 0 && id > presetNo && (best < 0 || id < best)) best = id;
      if (dir < 0 && id < presetNo && (best < 0 || id > best)) best = id;
    }
    if (best < 0) for (int i = 0; i < favCount; i++) { int id = favIds[i]; if (best < 0 || (dir > 0 ? id < best : id > best)) best = id; }
    return best;
  }
  return dir > 0 ? (presetNo >= bandbox::PRESETS ? 1 : presetNo + 1) : (presetNo <= 1 ? bandbox::PRESETS : presetNo - 1);
}

static void doAction(Action a) {
  uint8_t f[96]; size_t n = 0; char ev[40] = "";
  switch (a) {
    case ACT_PRESET_PREV: presetNo = stepPreset(-1); goto preset;
    case ACT_PRESET_NEXT: presetNo = stepPreset(1);
    preset: fxp.valid = false; fxReqAt = millis() + 800; n = bandbox::preset(f, ampChannel, presetNo); snprintf(ev, sizeof ev, "preset %d", presetNo); break;
    case ACT_TUNER: {
      tunerOn = !tunerOn; tunerMs = millis(); if (tunerOn) page = 0;
      snprintf(ev, sizeof ev, "tuner %s", tunerOn ? "on" : "off");
      lastEvent = ev; dirty = true;
      uint8_t p[16];
      if (tunerOn) {  // same order as the JBL One app: claim page, then start
        send(p, bandbox::pageInUse(p, 1, 2)); delay(150);
        for (uint16_t ft : {0x3102, 0x3101, 0x3104, 0x3103}) {  // app reads instrument, mode, string, reference first
          send(p, bandbox::readFeature(p, ft)); delay(100);
        }
        send(f, bandbox::tuner(f, true));
      } else {
        send(f, bandbox::tuner(f, false)); delay(150);
        send(p, bandbox::pageInUse(p, 1, 0));
      }
      delay(300); uint8_t r[10]; send(r, bandbox::readFeature(r, bandbox::F_TUNER));  // read-back, reply is logged
      return; }
    case ACT_LOOP_REC_STOP:
      loopActMs = millis();
      loopRecording = !loopRecording;
      if (loopRecording && !loopHasTake) loopRecAt = millis();
      if (!loopRecording) {
        if (!loopHasTake && loopRecAt) { loopPeriodMs = millis() - loopRecAt; loopWrapAt = millis(); }  // first estimate; wraps refine it
        loopHasTake = true; loopPlaying = true;
      }  // first take closed: loop plays, next press is a dub
      n = loopRecording ? bandbox::looperRecord(f) : bandbox::looperStop(f);
      snprintf(ev, sizeof ev, "loop %s", loopRecording ? "rec" : "stop"); break;
    case ACT_LOOP_PLAY_PAUSE:
      loopActMs = millis();
      loopPlaying = !loopPlaying;
      n = loopPlaying ? bandbox::looperPlay(f) : bandbox::looperPause(f);
      snprintf(ev, sizeof ev, "loop %s", loopPlaying ? "play" : "pause"); break;
    case ACT_LOOP_UNDO_CLEAR:
      if (millis() - lastUndoMs < CLEAR_WINDOW_MS) { lastUndoMs = 0; doAction(ACT_LOOP_CLEAR); return; }
      lastUndoMs = millis(); doAction(ACT_LOOP_UNDO); return;
    case ACT_LOOP_UNDO: n = bandbox::looperUndo(f); strcpy(ev, "loop undo"); break;
    case ACT_LOOP_CLEAR: loopActMs = millis(); loopHasTake = loopRecording = loopPlaying = false; loopPeriodMs = loopWrapAt = loopRecAt = loopFrozen = 0; n = bandbox::looperClear(f); strcpy(ev, "loop clear"); break;
    case ACT_BOOST: {
      boostOn = !boostOn;
      const uint8_t *src = boostOn ? BOOST_ON : BOOST_OFF; size_t len = boostOn ? sizeof BOOST_ON : sizeof BOOST_OFF;
      if (!len) { lastEvent = "boost: not set"; dirty = true; return; }
      lastEvent = boostOn ? "boost on" : "boost off"; send(src, len); dirty = true; return; }
    case ACT_PAGE_TOGGLE: {  // next pedal page (PRESETS -> LOOPER -> STOMP -> STOMP 2 -> ...); from a touch-only page back to PRESETS
      int pg = PAGE_TOUCH_ONLY[page] ? PAGE_COUNT - 1 : page;
      do pg = (pg + 1) % PAGE_COUNT; while (PAGE_TOUCH_ONLY[pg]);
      page = pg; lastEvent = String("page ") + PAGE_NAMES[page]; dirty = true;
      if (isStompPage(page) && !fxp.valid && !fxReqAt) fxReqAt = millis() + 50;
      return; }
    case ACT_GOTO_LOOPER: case ACT_GOTO_STOMP2:
      page = a == ACT_GOTO_LOOPER ? PG_LOOPER : PG_STOMP2; lastEvent = String("page ") + PAGE_NAMES[page]; dirty = true;
      if (page == PG_STOMP2 && !fxp.valid && !fxReqAt) fxReqAt = millis() + 50;
      return;
    case ACT_PAGE_NEXT:
      page = (page + 1) % PAGE_COUNT; lastEvent = String("page ") + PAGE_NAMES[page]; dirty = true;
      if ((isStompPage(page) || page == PG_EFFECTS) && !fxp.valid && !fxReqAt) fxReqAt = millis() + 50;
      return;
    case ACT_PRACTICE_TARGET: practiceTarget ^= 1; practicePollStep = 0; lastEvent = practiceTarget ? "metronome" : "drum"; dirty = true; return;
    case ACT_FAV_TOGGLE:
      settings.favOnly = !settings.favOnly; bridgeSaveSettings();
      lastEvent = settings.favOnly ? (favCount ? "prev/next: favourites" : "favourites: list not read") : "prev/next: all"; dirty = true; return;
    case ACT_FX_BANK: fxBank ^= 1; lastEvent = fxBank ? "effects CAB MOD DLY RVB" : "effects GAT COM WAH AMP"; dirty = true; return;
    case ACT_FX_SLOT_A: case ACT_FX_SLOT_B: case ACT_FX_SLOT_C: case ACT_FX_SLOT_D: case ACT_FX_COM: case ACT_FX_MOD: case ACT_FX_DLY:
    case ACT_FX_GAT: case ACT_FX_WAH: case ACT_FX_RVB: {
      int slot = fxSlotOf(a);
      if (!fxp.valid || !fxp.slots[slot].present) {  // no data for this slot: read the preset detail again
        lastEvent = String(fx::slotKey(slot)) + (fxp.valid ? ": no effect" : ": reading preset"); dirty = true;
        if (!fxp.valid) fxReqAt = millis() + 50;
        return;
      }
      fx::Slot &s = fxp.slots[slot]; bool on = !s.active();
      n = fx::bypassFrame(f, ampChannel, fxp.presetId, s, on);
      s.bypass = on ? 0 : 1;  // the amp's report confirms or corrects this
      snprintf(ev, sizeof ev, "%s %s", fx::slotKey(slot), on ? "on" : "off"); break; }
    case ACT_MUSIC_DOWN: case ACT_MUSIC_UP:
      if (musicVol < 0) { send(f, bandbox::readFeature(f, 0x2D42)); lastEvent = "reading music volume"; dirty = true; return; }
      toolsActMs = millis(); musicVol += a == ACT_MUSIC_UP ? MUSIC_STEP : -MUSIC_STEP; musicVol = musicVol < 0 ? 0 : musicVol > 32 ? 32 : musicVol;
      n = bandbox::frame1(f, 0x2D42, musicVol); snprintf(ev, sizeof ev, "music %d", musicVol); break;
    case ACT_PITCH_DOWN: case ACT_PITCH_UP:
      if (!pitchKnown) { send(f, bandbox::readFeature(f, 0x30C1)); lastEvent = "reading pitch"; dirty = true; return; }
      toolsActMs = millis(); pitch += a == ACT_PITCH_UP ? 1 : -1; pitch = pitch < -3 ? -3 : pitch > 3 ? 3 : pitch;
      n = bandbox::frame1(f, 0x30C1, (uint8_t)(int8_t)pitch); snprintf(ev, sizeof ev, "pitch %+d", pitch); break;
    case ACT_PRACTICE_PLAY: {
      practiceActMs = millis();
      bool &on = practiceTarget ? metroOn : drumOn; on = !on;
      n = practiceTarget ? bandbox::metronomeEnable(f, on) : bandbox::drumEnable(f, on);
      snprintf(ev, sizeof ev, "%s %s", practiceTarget ? "metro" : "drum", on ? "on" : "off"); break; }
    case ACT_PRACTICE_BPM_DOWN: case ACT_PRACTICE_BPM_UP: {
      int &bpm = practiceTarget ? metroBpm : drumBpm;
      if (!bpm) {  // tempo unknown: read it first rather than guess
        send(f, bandbox::readFeature(f, practiceTarget ? bandbox::F_METRO_BPM : bandbox::F_DRUM_BPM));
        lastEvent = "reading tempo"; dirty = true; return;
      }
      practiceActMs = millis();
      bpm = bandbox::clampBpm(bpm + (a == ACT_PRACTICE_BPM_UP ? PRACTICE_BPM_STEP : -PRACTICE_BPM_STEP));
      n = practiceTarget ? bandbox::metronomeBpm(f, bpm) : bandbox::drumBpm(f, bpm);
      snprintf(ev, sizeof ev, "%s %d bpm", practiceTarget ? "metro" : "drum", bpm); break; }
    case ACT_PRACTICE_OPTION:
      practiceActMs = millis();
      if (practiceTarget) {
        metroMeter = (metroMeter + 1) % bandbox::METER_COUNT;
        n = bandbox::metronomeMeter(f, metroMeter); snprintf(ev, sizeof ev, "meter %s", METER_NAMES[metroMeter]);
      } else {
        drumPat = bandbox::DRUM_PATTERN_MIN + (drumPat - bandbox::DRUM_PATTERN_MIN + 1) % bandbox::DRUM_PATTERN_COUNT;
        n = bandbox::drumPattern(f, drumPat); snprintf(ev, sizeof ev, "style %s", DRUM_NAMES[drumPat - bandbox::DRUM_PATTERN_MIN]);
      }
      break;
    default: return;
  }
  lastEvent = ev; send(f, n); dirty = true;
  Serial.println(lastEvent);
}

static uint32_t lastActMs = 0;
static void onAction(Action a) {  // MIDI bound directly to an action (ACTION_MAP)
  uint32_t now = millis(); if (now - lastActMs < DEBOUNCE_MS) return;
  lastActMs = now; doAction(a);
}

// Pending press of a key with a long action (pedal, release-capable input only): actions captured at press time.
static int holdKey = -1; static uint32_t holdMs = 0; static Action holdShort = ACT_NONE, holdLong = ACT_NONE;

// canHold: the input will also report the release (looper-mode CC); touch and PC / CC Switch presses act at once.
static void onKey(int key, bool touch, bool canHold = false) {
  if (key == 4) { doAction(ACT_PAGE_TOGGLE); return; }  // page toggle key
  if (key < 0 || key > 3) return;
  if (!touch && PAGE_TOUCH_ONLY[page]) return;          // no pedal mapping on touch-only pages
  uint32_t now = millis();
  if (now - lastKeyMs[key] < DEBOUNCE_MS) return;
  lastKeyMs[key] = now;
  Action lg = PAGES_LONG[page][key];
  if (!touch && canHold && lg != ACT_NONE) { holdKey = key; holdMs = now; holdShort = PAGES[page][key]; holdLong = lg; return; }
  doAction(PAGES[page][key]);
}
static void onKeyRelease(int key) {  // short press: release before HOLD_MS
  if (key != holdKey) return;
  holdKey = -1; doAction(holdShort);
}
static void pollHold() {  // long press: fire once at HOLD_MS, the later release is ignored
  if (holdKey >= 0 && millis() - holdMs >= HOLD_MS) { holdKey = -1; doAction(holdLong); }
}

// ---- USB MIDI in -------------------------------------------------------------------------
BridgeSettings &bridgeSettings() { return settings; }
void bridgeSaveSettings() {
  Preferences pr; if (!pr.begin("bridge", false)) return;
  pr.putBool("exprOn", settings.exprEnabled); pr.putBool("exprInv", settings.exprInvert);
  pr.putUChar("exprTgt", settings.exprTarget); pr.putUChar("exprSlot", settings.exprFxSlot); pr.putUChar("exprPar", settings.exprFxParam);
  pr.putBool("favOnly", settings.favOnly); pr.putBool("anon", settings.anonScan); pr.end();
}
static void loadSettings() {
  Preferences pr; if (!pr.begin("bridge", true)) return;
  settings.exprEnabled = pr.getBool("exprOn", settings.exprEnabled);
  settings.exprInvert = pr.getBool("exprInv", settings.exprInvert);
  settings.exprTarget = pr.getUChar("exprTgt", settings.exprTarget) % 4; settings.exprFxSlot = pr.getUChar("exprSlot", settings.exprFxSlot) % fx::SLOTS;
  settings.exprFxParam = pr.getUChar("exprPar", settings.exprFxParam) % fx::MAX_PARAMS;
  settings.favOnly = pr.getBool("favOnly", settings.favOnly); settings.anonScan = pr.getBool("anon", settings.anonScan);
  pinnedAddr = pr.getString("anonAddr", "").c_str(); pr.end();
}

// exprRaw: pedal position 0..127 (after invert); exprNew: it moved since the last send (a target change alone sends nothing); exprSent: last value sent
static int exprRaw = -1, exprSent = -1; static bool exprNew = false; static uint32_t exprMs = 0;

// Auto expression target: the WAH slot (slot 2: Auto-Wah, Touch-Wah or Precision Drive) when the preset has one, else the guitar level.
// Parameter: Freq for the wahs, Drive for Precision Drive, otherwise the first parameter.
static const int WAH_SLOT = 2;
static int autoParamIndex(const fx::Slot &s) {
  int n = fx::paramCount(s), drive = -1;
  for (int i = 0; i < n; i++) {
    const FxParamInfo *pi = fx::paramInfo(s, i);
    if (pi && pi->name && !strcmp(pi->name, "Freq")) return i;
    if (pi && pi->name && !strcmp(pi->name, "Drive")) drive = i;
  }
  return drive >= 0 ? drive : 0;
}
static int fxParamCount(int slot) { int c = fx::paramCount(fxp.slots[slot]); return c > 0 ? c : 1; }
static const char *exprTargetName() { static const char *n[4] = {"LEVEL", "MUSIC", "FX", "AUTO"}; return n[settings.exprTarget & 3]; }

int bridgeSettingCount() { return 7; }
String bridgeSettingName(int i) {
  static const char *n[7] = {"Expression pedal", "Expression invert", "Expression target", "FX slot", "FX parameter", "Prev/Next", "Unnamed amp"};
  return i >= 0 && i < 7 ? n[i] : "";
}
String bridgeSettingValue(int i) {
  switch (i) {
    case 0: return settings.exprEnabled ? "ON" : "OFF";
    case 1: return settings.exprInvert ? "ON" : "OFF";
    case 2: return exprTargetName();
    case 3: { String r = fx::slotKey(settings.exprFxSlot); if (fxp.valid && fxp.slots[settings.exprFxSlot].present) r += String(" ") + fx::modelName(fxp.slots[settings.exprFxSlot]); return r; }
    case 4: {
      const FxParamInfo *pi = fxp.valid ? fx::paramInfo(fxp.slots[settings.exprFxSlot], settings.exprFxParam) : nullptr;
      return pi && pi->name ? String(pi->name) : String("#") + (settings.exprFxParam + 1); }
    case 5: return settings.favOnly ? "FAVS" : "ALL";
    case 6: return settings.anonScan ? "ON" : "OFF";
  }
  return "";
}
void bridgeSettingCycle(int i) {
  switch (i) {
    case 0: settings.exprEnabled = !settings.exprEnabled; break;
    case 1: settings.exprInvert = !settings.exprInvert; break;
    case 2: settings.exprTarget = (settings.exprTarget + 1) % 4; break;
    case 3: settings.exprFxSlot = (settings.exprFxSlot + 1) % fx::SLOTS; settings.exprFxParam = 0; break;
    case 4: settings.exprFxParam = (settings.exprFxParam + 1) % (fxp.valid ? fxParamCount(settings.exprFxSlot) : 1); break;
    case 5: settings.favOnly = !settings.favOnly; break;
    case 6: settings.anonScan = !settings.anonScan; if (!settings.anonScan) { pinnedAddr.clear(); rejectedN = 0; Preferences pr; if (pr.begin("bridge", false)) { pr.remove("anonAddr"); pr.end(); } } break;
    default: return;
  }
  exprSent = -1; bridgeSaveSettings(); dirty = true;
}

static void pollMidi() {
  midiEventPacket_t p;
  while (MIDI.readPacket(&p)) {
    usbSeen = true; dirty = true;
    uint8_t cin = p.header & 0x0F, d1 = p.byte2, d2 = p.byte3;
    MidiKind k; bool press;
    if (cin == 0xB) { k = M_CC; press = d2 > 0; }
    else if (cin == 0xC) { k = M_PC; press = true; }
    else if (cin == 0x9) { k = M_NOTE; press = d2 > 0; }
    else continue;
    if (cin == 0xB && d1 == EXPR_CC) { if (settings.exprEnabled) { exprRaw = settings.exprInvert ? 127 - d2 : d2; exprNew = true; } continue; }  // not logged: streams
    dlog("MIDI %X %02X %02X", cin, d1, d2);
    if (k == M_CC && d1 == 100 && d2 == 127) { uint8_t r[10]; send(r, bandbox::readFeature(r, bandbox::F_TUNER)); dlog("read 3100"); }
    // debug reads (harmless): CC101 v = page_in_use(page v: 1 tuner,2 looper,3 drum,4 metronome); CC105 v = read feature 0x3100+v
    if (k == M_CC && d1 == 101 && d2 >= 1 && d2 <= 4) { uint8_t r[16]; send(r, bandbox::frame1(r, 0x3803, d2)); dlog("read page %u", d2); }
    if (k == M_CC && d1 == 107 && d2 == 127) { uint8_t r[16]; send(r, bandbox::frame1(r, 0x3441, ampChannel)); dlog("read preset"); }
    if (k == M_CC && d1 == 105 && d2 <= 127) { uint8_t r[10]; send(r, bandbox::readFeature(r, 0x3100 + d2)); dlog("read 31%02X", d2); }
    if (k == M_CC && d1 == 119 && d2 == 127) { dlog("rebooting to download mode"); delay(300); usb_persist_restart(RESTART_BOOTLOADER); }
    for (const auto &m : INPUT_MAP)
      if (m.kind == k && m.number == d1) {
        if (press || (m.anyValue && k == M_CC)) onKey(m.key, false, k == M_CC && !m.anyValue);
        else if (k == M_CC) onKeyRelease(m.key);
        break;
      }
    for (const auto &m : ACTION_MAP)
      if (m.action != ACT_NONE && m.kind == k && m.number == d1 && (press || (m.anyValue && k == M_CC))) { onAction(m.action); break; }
  }
}

// ---- glue --------------------------------------------------------------------------------
static const char *actionLabel(Action a) {
  switch (a) {
    case ACT_PRESET_PREV: return "Pr-"; case ACT_PRESET_NEXT: return "Pr+";
    case ACT_BOOST: return "Boost"; case ACT_TUNER: return "Tune";
    case ACT_LOOP_REC_STOP: return loopRecording ? "Stop" : loopHasTake ? "Dub" : "Rec"; case ACT_LOOP_PLAY_PAUSE: return loopPlaying ? "Pause" : "Play";
    case ACT_LOOP_UNDO_CLEAR: return "Undo\nClr"; case ACT_LOOP_UNDO: return "Undo";
    case ACT_LOOP_CLEAR: return "Clear"; case ACT_PAGE_TOGGLE: return "Page";
    case ACT_PRACTICE_PLAY: return (practiceTarget ? metroOn : drumOn) ? "Stop" : "Start";
    case ACT_PRACTICE_BPM_DOWN: return "BPM-"; case ACT_PRACTICE_BPM_UP: return "BPM+";
    case ACT_PRACTICE_OPTION: return practiceTarget ? "Meter" : "Style";
    case ACT_FX_SLOT_A: case ACT_FX_SLOT_B: case ACT_FX_SLOT_C: case ACT_FX_SLOT_D: case ACT_FX_COM: case ACT_FX_MOD: case ACT_FX_DLY:
    case ACT_FX_GAT: case ACT_FX_WAH: case ACT_FX_RVB: {
      static char lb[8][8]; int slot = fxSlotOf(a), i = slot;  // one buffer per slot: the four labels of a page never share a slot
      if (!fxp.valid || !fxp.slots[slot].present) snprintf(lb[i], sizeof lb[i], "%s-", fx::slotKey(slot));
      else if (fxp.slots[slot].active()) snprintf(lb[i], sizeof lb[i], "%s+", fx::slotKey(slot));
      else { const char *k = fx::slotKey(slot); snprintf(lb[i], sizeof lb[i], "%c%c%c-", k[0] + 32, k[1] + 32, k[2] + 32); }
      return lb[i]; }
    case ACT_MUSIC_DOWN: return "Mus-"; case ACT_MUSIC_UP: return "Mus+";
    case ACT_PITCH_DOWN: return "Pit-"; case ACT_PITCH_UP: return "Pit+";
    default: return "-";
  }
}

static void drawNow() {
  BridgeStatus s;
  s.page = page; s.pageName = PAGE_NAMES[page]; s.presetNo = presetNo; s.ble = bleState;
  s.usbSeen = usbSeen; s.lastEvent = lastEvent; s.lastNotify = lastNotify; s.ampName = ampName;
  s.ampChannel = ampChannel;
  s.presetName = "";
  for (int i = 0; i < presetCount; i++) if (presetIds[i] == presetNo) { s.presetName = presetNames[i]; break; }
  s.tunerOn = tunerOn; s.tunerString = tunerString;
  s.tunerHz = (millis() - tunerMs < 600) ? tunerHz : 0;
  s.loopState = loopRecording ? (loopHasTake ? "DUB" : "REC") : !loopHasTake ? "EMPTY" : loopPlaying ? "PLAY" : "PAUSE";
  s.loopLenMs = loopPeriodMs; s.loopSecs = loopPeriodMs / 1000.0f; s.loopPosMs = 0;
  if (loopPeriodMs && loopHasTake) {
    uint32_t ph = (loopPlaying || loopRecording) ? (millis() - loopWrapAt) % loopPeriodMs : loopFrozen;
    s.loopPosMs = loopFrozen = ph;
  }
  s.practiceTarget = practiceTarget ? "METRONOME" : "DRUM";
  s.practiceOn = practiceTarget ? metroOn : drumOn; s.practiceBpm = practiceTarget ? metroBpm : drumBpm;
  { int di = drumPat - bandbox::DRUM_PATTERN_MIN; bool dok = di >= 0 && di < bandbox::DRUM_PATTERN_COUNT;
    s.practiceOption = practiceTarget ? METER_NAMES[metroMeter % bandbox::METER_COUNT] : dok ? DRUM_NAMES[di] : "?"; }
  s.fxBank = fxBank; s.fxValid = fxp.valid; s.musicVol = musicVol; s.pitch = pitch; s.pitchKnown = pitchKnown;
  for (int i = 0; i < 4; i++) {
    int slot = fxBank * 4 + i; bool has = fxp.valid && fxp.slots[slot].present;
    s.fxRow[i] = String(fx::slotKey(slot)) + " " + (has ? fx::modelName(fxp.slots[slot]) : "-");
    s.fxRowOn[i] = has && fxp.slots[slot].active();
  }
  { static const int stompSlots[2][3] = {{1, 5, 6}, {0, 2, 7}};
    for (int i = 0; i < 3; i++) {
      int slot = stompSlots[page == PG_STOMP2][i]; bool has = fxp.valid && fxp.slots[slot].present;
      s.stompRow[i] = String(fx::slotKey(slot)) + " " + (has ? fx::modelName(fxp.slots[slot]) : "-");
      s.stompOn[i] = has && fxp.slots[slot].active();
    } }
  if (page == PG_PRACTICE) s.pageText = String(s.practiceTarget) + (s.practiceOn ? " ON  " : " OFF  ") + (s.practiceBpm ? String(s.practiceBpm) : String("---")) + " bpm  " + s.practiceOption;
  else if (isStompPage(page)) { s.pageText = fxp.valid ? String(fxp.name) + ": " : String("reading preset... "); for (int i = 0; i < 3; i++) s.pageText += s.stompRow[i] + (s.stompOn[i] ? " on" : " off") + (i < 2 ? " | " : ""); }
  else if (page == PG_EFFECTS) { s.pageText = fxp.valid ? String(fxp.name) + ": " : String("reading preset... "); for (int i = 0; i < 4; i++) s.pageText += s.fxRow[i] + (s.fxRowOn[i] ? " on" : " off") + (i < 3 ? " | " : ""); }
  else s.pageText = String("music ") + (musicVol >= 0 ? String(musicVol) : String("--")) + "/32   pitch " + (pitchKnown ? String(pitch) : String("--"));
  for (int i = 0; i < 4; i++) s.labels[i] = actionLabel(PAGES[page][i]);
  s.logCount = logN; for (int i = 0; i < logN; i++) s.log[i] = logLines[i];
  dirty = false;
  ui->draw(s);
}

static RTC_NOINIT_ATTR uint32_t bootMagic, bootCount;

void bridgeBegin(BridgeUi *u) {
  ui = u; loadSettings();
  ui->begin();
  Serial.begin(115200);
  // reset diagnostics: visible on screen even when running from the pedal's USB port (1 poweron, 4 panic, 6 brownout...)
  if (bootMagic != 0xB007B007) { bootMagic = 0xB007B007; bootCount = 0; }
  bootCount++;
  dlog("boot #%u reset=%d", (unsigned)bootCount, (int)esp_reset_reason());
  USB.productName("Chocolate+ Bridge"); USB.manufacturerName("lucanenni");
  MIDI.begin(); USB.begin();
  NimBLEDevice::init("choc-bridge");
  startScan();
}

void bridgeLoop() {
  pollMidi(); pollHold();
  int t = ui->pollTouch();
  if (t >= 0 && t < 4) onKey(t, true);
  else if (t == 5) doAction(ACT_PAGE_NEXT);
  else if (t == 6 && page == PG_PRACTICE) doAction(ACT_PRACTICE_TARGET);
  else if (t == 6 && page == PG_EFFECTS) doAction(ACT_FX_BANK);
  else if (t == -2) dirty = true;  // UI changed its own view (debug screen toggle)
  if (bleState == B_FOUND) {
    drawNow();
    if (!bleConnect()) { bleState = B_SCAN; startScan(); }
    dirty = true;
  } else if (bleState == B_SCAN && !NimBLEDevice::getScan()->isScanning()) {
    startScan();
  }
  if (tunerOn && millis() - tunerMs > 10000) { tunerOn = false; lastEvent = "tuner stopped (no data)"; dlog("EXIT: no data 10s"); }
  if (exprRaw >= 0 && exprNew && millis() - exprMs >= EXPR_MIN_INTERVAL_MS && bleState == B_CONNECTED) {
    exprNew = false;
    // effective target: 0 level, 1 music, 2 effect parameter (slot / parameter index)
    int tgt = settings.exprTarget, slot = settings.exprFxSlot, pidx = settings.exprFxParam;
    if (tgt == 3) {
      bool wah = fxp.valid && fxp.slots[WAH_SLOT].present;
      tgt = wah ? 2 : 0; slot = WAH_SLOT; pidx = wah ? autoParamIndex(fxp.slots[WAH_SLOT]) : 0;
    }
    static int lastTgt = -1, lastSlot = -1, lastPidx = -1, lastPreset = -1;
    if (tgt != lastTgt || slot != lastSlot || pidx != lastPidx || (int)fxp.presetId != lastPreset) { exprSent = -1; lastTgt = tgt; lastSlot = slot; lastPidx = pidx; lastPreset = fxp.presetId; }
    int q = tgt == 2 ? exprRaw : (exprRaw * bandbox::MIXER_STEPS + 63) / 127;  // level/music 0..32, effect parameter 0..127
    if (q != exprSent) {
      uint8_t v[96]; exprMs = millis(); exprSent = q;
      if (tgt == 0) {
        if (send(v, bandbox::channelLevel(v, ampChannel, EXPR_INPUT_TYPE, q))) { lastEvent = String("vol ") + q; dirty = true; }
      } else if (tgt == 1) {
        toolsActMs = millis(); musicVol = q;
        if (send(v, bandbox::frame1(v, 0x2D42, q))) { lastEvent = String("music ") + q; dirty = true; }
      } else {
        fx::Slot &s = fxp.slots[slot];
        const FxParamInfo *pi = fxp.valid && s.present ? fx::paramInfo(s, pidx) : nullptr;
        int k = -1; if (pi) for (int i = 0; i < s.count; i++) if (s.params[i].id == pi->id) k = i;
        if (k < 0) { if (!fxp.valid && !fxReqAt) fxReqAt = millis() + 50; }
        else {
          float val = pi->wireMin + (pi->wireMax - pi->wireMin) * q / 127.0f;
          s.params[k].value = val;
          if (send(v, fx::paramFrame(v, ampChannel, fxp.presetId, s, pi->id, val))) { lastEvent = String(fx::slotKey(slot)) + " " + (pi->name ? pi->name : "param") + " " + (int)val; dirty = true; }
        }
      }
    }
  }
  if (needInit && bleState == B_CONNECTED) {  // names and current selection, once per connection
    needInit = false; uint8_t q[16];
    send(q, bandbox::readFeature(q, 0x3440)); delay(200);
    send(q, bandbox::frame1(q, 0x3441, ampChannel)); delay(200);
    send(q, bandbox::frame1(q, 0x3448, ampChannel));  // favourite presets
    fxReqAt = millis() + 500;
  }
  if (fxReqAt && millis() >= fxReqAt && bleState == B_CONNECTED && !tunerOn) {  // saved detail of the current preset
    fxReqAt = 0; uint8_t q[16]; send(q, bandbox::frame1(q, fx::F_DETAIL_QUERY, presetNo));
  }
  if (page == PG_TOOLS && !tunerOn && bleState == B_CONNECTED && millis() - toolsPollMs >= 400) {  // follow the amp's music volume and pitch
    toolsPollMs = millis(); uint8_t q[16];
    send(q, bandbox::readFeature(q, toolsPollStep ? 0x30C1 : 0x2D42)); toolsPollStep ^= 1;
  }
  if (page != PG_LOOPER) loopRecRead = false;
  if (page == PG_LOOPER && !tunerOn && bleState == B_CONNECTED && millis() - loopPollMs >= 250) {  // follow the amp's own looper state
    loopPollMs = millis(); uint8_t q[16];
    // 0x3140 (recording) is notified by the amp: read it once on entering the page, then poll only playback and layers
    static const uint16_t pf[2] = {0x3145, 0x3148};
    if (!loopRecRead) { send(q, bandbox::readFeature(q, 0x3140)); loopRecRead = true; }
    else { send(q, bandbox::readFeature(q, pf[loopPollStep])); loopPollStep = (loopPollStep + 1) % 2; }
    dirty = true;
  }
  if (page == PG_PRACTICE && !tunerOn && bleState == B_CONNECTED && millis() - practicePollMs >= 300) {  // follow the amp's own drum/metronome state
    practicePollMs = millis(); uint8_t q[16];
    static const uint16_t df[3] = {bandbox::F_DRUM_ON, bandbox::F_DRUM_BPM, bandbox::F_DRUM_PATTERN};
    static const uint16_t mf[3] = {bandbox::F_METRO_ON, bandbox::F_METRO_BPM, bandbox::F_METRO_METER};
    send(q, bandbox::readFeature(q, (practiceTarget ? mf : df)[practicePollStep])); practicePollStep = (practicePollStep + 1) % 3;
  }
  if (hbPending) { hbPending = false; uint8_t h[16]; if (bleState == B_CONNECTED && wChr) wChr->writeValue(h, bandbox::heartbeatReply(h), true); }
  static uint32_t lastDraw = 0;
  if (dirty && millis() - lastDraw > 50) { drawNow(); lastDraw = millis(); }
  delay(2);
}
