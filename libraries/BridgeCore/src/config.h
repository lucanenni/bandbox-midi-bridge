// Mapping and tunables. Edit here; no other file needs to change.
#pragma once
#include <stdint.h>

enum Action : uint8_t {
  ACT_NONE, ACT_PRESET_PREV, ACT_PRESET_NEXT, ACT_BOOST, ACT_TUNER,
  ACT_LOOP_REC_STOP,    // toggle: record <-> stop
  ACT_LOOP_PLAY_PAUSE,  // toggle: play <-> pause
  ACT_LOOP_UNDO_CLEAR,  // press = undo, second press within CLEAR_WINDOW_MS = clear
  ACT_LOOP_UNDO, ACT_LOOP_CLEAR, ACT_PAGE_TOGGLE,
  ACT_PRACTICE_PLAY,      // start/stop the selected practice tool (drum machine or metronome)
  ACT_PRACTICE_BPM_DOWN, ACT_PRACTICE_BPM_UP,
  ACT_PRACTICE_OPTION,    // next drum style / next metronome meter
  ACT_PRACTICE_TARGET,    // switch the practice page between drum machine and metronome
  ACT_FX_SLOT_A, ACT_FX_SLOT_B, ACT_FX_SLOT_C, ACT_FX_SLOT_D,  // toggle effect slot (bank * 4 + 0..3); bank 0 = GAT COM WAH AMP, 1 = CAB MOD DLY RVB
  ACT_FX_BANK,            // switch between the two effect banks
  ACT_FX_COM, ACT_FX_MOD, ACT_FX_DLY,  // toggle compressor / modulation / delay (the Stomp page)
  ACT_FX_GAT, ACT_FX_WAH, ACT_FX_RVB,  // toggle noise gate / wah slot / reverb (the Stomp 2 page)
  ACT_MUSIC_DOWN, ACT_MUSIC_UP,    // backing-music (Bluetooth/USB/AUX) volume, 0..32
  ACT_PITCH_DOWN, ACT_PITCH_UP,    // pitch shift, -3..+3 semitones
  ACT_PAGE_NEXT,          // cycle all pages
  ACT_FAV_TOGGLE,         // preset prev/next: all presets <-> favourites only
  ACT_GOTO_LOOPER, ACT_GOTO_STOMP2,  // jump straight to the Looper / Stomp 2 page
};

// Pedal key (0..3 = A..D) -> action, per page.
static const int PAGE_COUNT = 7;
static const Action PAGES[PAGE_COUNT][4] = {
  {ACT_PRESET_PREV,     ACT_PRESET_NEXT,      ACT_TUNER,           ACT_PAGE_TOGGLE},
  {ACT_LOOP_REC_STOP,   ACT_LOOP_PLAY_PAUSE,  ACT_LOOP_UNDO_CLEAR, ACT_PAGE_TOGGLE},
  {ACT_FX_COM,          ACT_FX_MOD,           ACT_FX_DLY,          ACT_PAGE_TOGGLE},
  {ACT_FX_GAT,          ACT_FX_WAH,           ACT_FX_RVB,          ACT_PAGE_TOGGLE},
  {ACT_PRACTICE_PLAY,   ACT_PRACTICE_BPM_DOWN, ACT_PRACTICE_BPM_UP, ACT_PRACTICE_OPTION},
  {ACT_FX_SLOT_A,       ACT_FX_SLOT_B,        ACT_FX_SLOT_C,       ACT_FX_SLOT_D},
  {ACT_MUSIC_DOWN,      ACT_MUSIC_UP,         ACT_PITCH_DOWN,      ACT_PITCH_UP},
};
// Long press (pedal only), per page. ACT_NONE = no long action: the key acts at once on press. A key with a long action
// acts on release when released within HOLD_MS, else the long action fires once HOLD_MS is reached, key still down.
// Needs a release message: in looper mode the Chocolate sends CC 20..23 = 0 on release (also after a long hold, which
// it does not report itself). Program Switch and CC Switch modes send no release, so there these keys act at once.
static const uint32_t HOLD_MS = 600;
static const Action PAGES_LONG[PAGE_COUNT][4] = {
  {ACT_NONE, ACT_NONE, ACT_GOTO_LOOPER, ACT_GOTO_STOMP2},  // Presets: C long = Looper, D long = Stomp 2 (as the Nexfoot)
  {ACT_NONE, ACT_NONE, ACT_NONE, ACT_NONE}, {ACT_NONE, ACT_NONE, ACT_NONE, ACT_NONE}, {ACT_NONE, ACT_NONE, ACT_NONE, ACT_NONE},
  {ACT_NONE, ACT_NONE, ACT_NONE, ACT_NONE}, {ACT_NONE, ACT_NONE, ACT_NONE, ACT_NONE}, {ACT_NONE, ACT_NONE, ACT_NONE, ACT_NONE},
};
static const char *PAGE_NAMES[PAGE_COUNT] = {"PRESETS", "LOOPER", "STOMP", "STOMP 2", "PRACTICE", "EFFECTS", "TOOLS"};
// Pages whose keys answer to the touch screen only (no MIDI from the pedal is mapped to them). The pedal's page-toggle key
// (INPUT_MAP key 4, and ACT_PAGE_TOGGLE on key D) cycles PRESETS -> LOOPER -> STOMP -> STOMP 2 -> PRESETS, and returns from a touch-only page to PRESETS.
static const bool PAGE_TOUCH_ONLY[PAGE_COUNT] = {false, false, false, false, true, true, true};
static const int PRACTICE_BPM_STEP = 5, MUSIC_STEP = 2;

// Incoming USB-MIDI message -> pedal key. Any channel. A CC counts as a press when value > 0, unless anyValue is set
// (then any value counts, including 0). Defaults match the pedal's built-in looper mode (CC 20..23), Program Switch
// (PC 0..3) and CC Switch mode (bank 1: CC 0..3, always value 0). Other CC Switch banks (CC 4..127) are not mapped:
// CC 7 is the expression pedal and CC 20..24 collide with looper mode, where value 0 is a release.
enum MidiKind : uint8_t { M_CC, M_PC, M_NOTE };
struct InMap { MidiKind kind; uint8_t number; uint8_t key; bool anyValue = false; };
static const InMap INPUT_MAP[] = {
  {M_CC, 20, 0}, {M_CC, 21, 1}, {M_CC, 22, 2}, {M_CC, 23, 3},
  {M_PC, 0, 0},  {M_PC, 1, 1},  {M_PC, 2, 2},  {M_PC, 3, 3},
  {M_CC, 0, 0, true}, {M_CC, 1, 1, true}, {M_CC, 2, 2, true}, {M_CC, 3, 3, true},  // CC Switch mode, bank 1
  {M_CC, 24, 4},  // key index 4 = page toggle; in looper mode the Chocolate sends CC 24 for A+B pressed together (static analysis)
};

// Any action can also be bound directly to an incoming MIDI message, independent of pages (same press rule as INPUT_MAP).
// Empty by default: the new touch-only functions have no MIDI assignment yet. Examples:
//   {M_CC, 30, ACT_FX_SLOT_C}              // CC 30 toggles the WAH-slot effect (e.g. Precision Drive as a boost)
//   {M_CC, 31, ACT_FX_SLOT_C, true}        // same, but any CC value counts as a press
struct ActMap { MidiKind kind; uint8_t number; Action action; bool anyValue = false; };
static const ActMap ACTION_MAP[] = {
  {M_CC, 255, ACT_NONE},  // sentinel (no real message matches); keep at least one entry
};

// Amp selection. Scan matches this substring of the advertised name.
static const char *AMP_NAME_MATCH = "BandBox";
static const uint8_t CHANNEL_TRIO = 3, CHANNEL_SOLO = 1;  // preset-select channel byte

static const uint32_t CLEAR_WINDOW_MS = 700;
// Expression pedal (Chocolate TRS input): CC 0..127 -> guitar channel level 0..32
static const uint8_t EXPR_CC = 7, EXPR_INPUT_TYPE = 2;
static const uint32_t EXPR_MIN_INTERVAL_MS = 50;
static const bool EXPR_INVERT = true;  // the Chocolate's TRS input reports 0 with the pedal down; flip so down = loud
static const uint32_t DEBOUNCE_MS = 120;  // ignore a repeated key within this window

// ACT_BOOST is not mapped on any page. It has no native BandBox model; supply raw frames (hex captured from the JBL app or
// bandbox-studio effect_controls) to enable it. Leave empty to show "boost: not set".
static const uint8_t BOOST_ON[] = {};
static const uint8_t BOOST_OFF[] = {};
