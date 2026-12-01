// UI-independent bridge logic: USB-MIDI in (pedal), BLE central out (BandBox), actions, state.
// A front-end implements BridgeUi (display + touch) and calls bridgeBegin / bridgeLoop.
#pragma once
#include <Arduino.h>

enum BleState { B_SCAN, B_FOUND, B_CONNECTED };
// Page order (keep in step with PAGES in config.h). Pages from PG_PRACTICE on are touch only.
enum PageId { PG_PRESETS, PG_LOOPER, PG_STOMP, PG_STOMP2, PG_PRACTICE, PG_EFFECTS, PG_TOOLS };

struct BridgeStatus {
  int page;                 // PageId
  const char *pageName;
  int presetNo;
  BleState ble;
  bool usbSeen;
  String lastEvent, lastNotify, ampName, presetName;  // presetName empty until the amp's list is read
  uint8_t ampChannel;
  String log[8];            // newest last; diagnostics (BLE steps, MIDI in, notifications)
  int logCount;
  bool tunerOn;
  float tunerHz;            // 0 = no signal
  int tunerString;          // amp's string number 1..6
  const char *loopState;    // EMPTY REC DUB PLAY PAUSE
  uint32_t loopLenMs, loopPosMs;  // recorded length and position in the amp's units (use as a fraction), 0 = unknown
  float loopSecs;                 // measured loop duration in seconds, 0 = not measured yet
  const char *practiceTarget;     // "DRUM" or "METRONOME"
  bool practiceOn;
  int practiceBpm;                // 0 = not read yet
  String practiceOption;          // drum style or metronome meter
  String pageText;                // one-line summary of pages 2..4 for small displays
  String stompRow[3];             // stomp pages: COM, MOD, DLY (Stomp) or GAT, WAH, RVB (Stomp 2) as "KEY model"
  bool stompOn[3];
  int fxBank;                     // effects page: 0 = GAT COM WAH AMP, 1 = CAB MOD DLY RVB
  String fxRow[4];                // "KEY model" of the four slots shown; "KEY -" when the preset has none or is not read yet
  bool fxRowOn[4];
  bool fxValid;                   // preset detail read for the current preset
  int musicVol;                   // 0..32, -1 = not read yet
  int pitch; bool pitchKnown;     // semitones -3..+3
  const char *labels[4];    // action label of each pedal key on the current page
};

class BridgeUi {
 public:
  virtual ~BridgeUi() {}
  virtual void begin() = 0;                       // init display/touch (called first)
  virtual void draw(const BridgeStatus &s) = 0;   // redraw when state changed
  // 0..3 = key A..D, 5 = next page, 6 = switch practice tool / effect bank, -2 = UI view changed (redraw), -1 = none
  virtual int pollTouch() = 0;
};

// User settings, kept in flash (NVS). Front-ends list them with bridgeSettingCount/Name/Value and change one with
// bridgeSettingCycle (toggle or next value, saved at once); the struct is also available directly.
struct BridgeSettings {
  bool exprEnabled;   // expression pedal (CC EXPR_CC) active
  bool exprInvert;    // flip the pedal direction
  uint8_t exprTarget; // 0 guitar channel level, 1 backing-music volume, 2 one effect parameter, 3 auto (WAH-slot effect if the preset has one, else level)
  uint8_t exprFxSlot; // effect slot 0..7 for target 2
  uint8_t exprFxParam;// parameter index (position in that model's parameter list) for target 2
  bool favOnly;       // preset prev/next only steps through the amp's favourites
  bool anonScan;      // also probe unnamed BLE devices for the amp's service (the Solo can advertise without a name)
};
BridgeSettings &bridgeSettings();
void bridgeSaveSettings();
int bridgeSettingCount();
String bridgeSettingName(int i);
String bridgeSettingValue(int i);
void bridgeSettingCycle(int i);

void bridgeBegin(BridgeUi *ui);
void bridgeLoop();
