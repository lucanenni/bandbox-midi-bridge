// Effect chain: parse the saved preset detail (feature 0x3444) and build effect changes (feature 0x3445).
// Pure C++, no Arduino deps (host-testable). Layouts follow bandbox-studio's current_preset.py / effect_controls.py.
// Detail value: preset_id, genre, name_len, name, slot_count, then per slot: slot_id, algo, config, bypass_raw, n, n * (id, f32 LE).
// 0x3445 value: channel, preset_id, change, slot_id, algo, config, bypass, count, count * (id, f32 LE).
// change: 1 = bypass (the app resends the full parameter list), 4 = one parameter. bypass_raw: 0 = active, 1 = bypassed, 255 = omitted.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "bandbox.h"
#include "effect_catalog.h"

namespace fx {

constexpr uint16_t F_DETAIL_QUERY = 0x3443, F_DETAIL = 0x3444, F_EFFECT = 0x3445;
constexpr int SLOTS = 8, MAX_PARAMS = 8;

struct Param { uint8_t id; float value; };
struct Slot {
  bool present = false;
  uint8_t id = 0, algo = 0, config = 0, bypass = 0, count = 0;  // bypass: 0 active, 1 bypassed
  Param params[MAX_PARAMS];
  bool active() const { return bypass == 0; }
};
struct Preset {
  bool valid = false;
  uint8_t presetId = 0, genre = 0;
  char name[24] = "";
  Slot slots[SLOTS];
};

inline const FxModelInfo *findModel(uint8_t slot, uint8_t algo, uint8_t config) {
  for (int i = 0; i < FX_MODEL_COUNT; i++)
    if (FX_MODELS[i].slot == slot && FX_MODELS[i].algo == algo && FX_MODELS[i].config == config) return &FX_MODELS[i];
  return nullptr;
}
inline const char *slotKey(int slot) { return slot >= 0 && slot < SLOTS ? FX_SLOT_KEYS[slot] : "?"; }
inline const char *modelName(const Slot &s) { const FxModelInfo *m = findModel(s.id, s.algo, s.config); return m ? m->name : "?"; }

// Info for parameter index `idx` (position in the catalog list of the slot's current model); nullptr if out of range.
inline const FxParamInfo *paramInfo(const Slot &s, int idx) {
  const FxModelInfo *m = findModel(s.id, s.algo, s.config);
  if (!m || idx < 0 || idx >= m->paramCount) return nullptr;
  return &FX_PARAMS[m->firstParam + idx];
}
inline int paramCount(const Slot &s) { const FxModelInfo *m = findModel(s.id, s.algo, s.config); return m ? m->paramCount : 0; }

inline float readF32(const uint8_t *p) { float f; memcpy(&f, p, 4); return f; }

// Parse a complete 0x3444 value. Returns false (and leaves `out` invalid) on any truncation or trailing byte.
inline bool parseDetail(const uint8_t *v, size_t n, Preset &out) {
  out = Preset();
  if (n < 4) return false;
  out.presetId = v[0]; out.genre = v[1];
  size_t nameLen = v[2], pos = 3;
  if (pos + nameLen >= n) return false;
  size_t cp = nameLen < sizeof out.name - 1 ? nameLen : sizeof out.name - 1;
  memcpy(out.name, v + pos, cp); out.name[cp] = 0;
  pos += nameLen;
  uint8_t slotCount = v[pos++];
  for (uint8_t i = 0; i < slotCount; i++) {
    if (pos + 5 > n) return false;
    uint8_t sid = v[pos], algo = v[pos + 1], cfg = v[pos + 2], byp = v[pos + 3], cnt = v[pos + 4];
    pos += 5;
    if (pos + (size_t)cnt * 5 > n) return false;
    Slot tmp; tmp.present = true; tmp.id = sid; tmp.algo = algo; tmp.config = cfg; tmp.bypass = byp;
    tmp.count = cnt < MAX_PARAMS ? cnt : MAX_PARAMS;  // keep what fits; more than 8 never occurs in the catalog (max 6)
    for (uint8_t k = 0; k < cnt; k++, pos += 5)
      if (k < MAX_PARAMS) { tmp.params[k].id = v[pos]; tmp.params[k].value = readF32(v + pos + 1); }
    if (cnt > MAX_PARAMS) return false;
    if (sid < SLOTS) out.slots[sid] = tmp;
  }
  if (pos != n) return false;
  out.valid = true;
  return true;
}

inline size_t effectFrame(uint8_t *out, uint8_t channel, uint8_t presetId, uint8_t change, const Slot &s, uint8_t bypassByte,
                          const Param *params, uint8_t count) {
  uint8_t v[8 + MAX_PARAMS * 5]; size_t n = 0;
  v[n++] = channel; v[n++] = presetId; v[n++] = change; v[n++] = s.id; v[n++] = s.algo; v[n++] = s.config; v[n++] = bypassByte; v[n++] = count;
  for (uint8_t i = 0; i < count; i++) { v[n++] = params[i].id; memcpy(v + n, &params[i].value, 4); n += 4; }
  return bandbox::frame(out, F_EFFECT, v, (uint16_t)n);
}
// Set the slot active/bypassed: the app resends the slot with its complete current parameter list.
inline size_t bypassFrame(uint8_t *out, uint8_t channel, uint8_t presetId, const Slot &s, bool active) {
  return effectFrame(out, channel, presetId, 1, s, active ? 0 : 1, s.params, s.count);
}
// Change one parameter (wire value, float32), keeping the slot's model and bypass state.
inline size_t paramFrame(uint8_t *out, uint8_t channel, uint8_t presetId, const Slot &s, uint8_t paramId, float wireValue) {
  Param p = {paramId, wireValue};
  return effectFrame(out, channel, presetId, 4, s, s.bypass, &p, 1);
}

// Apply an amp-side 0x3445 report (or our own change) to the local snapshot. Returns true if anything changed.
inline bool applyReport(Preset &pr, const uint8_t *v, size_t n) {
  if (n < 8 || !pr.valid || v[1] != pr.presetId) return false;
  uint8_t sid = v[3], byp = v[6], cnt = v[7];
  if (sid >= SLOTS || !pr.slots[sid].present || n < 8 + (size_t)cnt * 5) return false;
  Slot &s = pr.slots[sid]; bool changed = false;
  if (v[4] != s.algo || v[5] != s.config) return false;  // model change: the snapshot is stale, caller re-reads
  if (byp <= 1 && s.bypass != byp) { s.bypass = byp; changed = true; }
  for (uint8_t i = 0; i < cnt; i++) {
    uint8_t id = v[8 + i * 5]; float f = readF32(v + 9 + i * 5);
    for (uint8_t k = 0; k < s.count; k++) if (s.params[k].id == id && s.params[k].value != f) { s.params[k].value = f; changed = true; }
  }
  return changed;
}

}  // namespace fx
