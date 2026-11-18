// Host test: g++ -std=c++17 -o /tmp/te libraries/BridgeCore/test/test_effects.cpp && /tmp/te
#include <cstdio>
#include <cstring>
#include "../src/effects.h"
static int fails = 0;
static void check(const char *name, bool ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", name); if (!ok) fails++; }
static void expect(const char *name, const uint8_t *got, size_t n, const uint8_t *want, size_t m) { check(name, n == m && !memcmp(got, want, m)); }
int main() {
  // vector from bandbox-studio test_current_preset.py: preset 1 "Clean", one slot (3, algo 6, cfg 0, active) with params 0 = 25.5, 3 = 70.0
  const uint8_t detail[] = {0x01,0x02,0x05,'C','l','e','a','n',0x01, 0x03,0x06,0x00,0x00,0x02, 0x00,0x00,0x00,0xCC,0x41, 0x03,0x00,0x00,0x8C,0x42};
  fx::Preset p;
  check("parse detail", fx::parseDetail(detail, sizeof detail, p) && p.valid && p.presetId == 1 && !strcmp(p.name, "Clean"));
  check("slot 3 fields", p.slots[3].present && p.slots[3].algo == 6 && p.slots[3].count == 2 && p.slots[3].active() && p.slots[3].params[0].value == 25.5f && p.slots[3].params[1].id == 3 && p.slots[3].params[1].value == 70.0f);
  check("other slots absent", !p.slots[0].present && !p.slots[7].present);
  check("model name", !strcmp(fx::modelName(p.slots[3]), "American Clean") && !strcmp(fx::slotKey(3), "AMP"));
  check("param info", fx::paramCount(p.slots[3]) > 0 && fx::paramInfo(p.slots[3], 0) && !strcmp(fx::paramInfo(p.slots[3], 0)->name, "Drive"));
  bool prefixOk = true;
  for (size_t n = 0; n < sizeof detail; n++) { fx::Preset q; if (fx::parseDetail(detail, n, q)) prefixOk = false; }
  check("truncated prefixes rejected", prefixOk);
  { uint8_t extra[sizeof detail + 1]; memcpy(extra, detail, sizeof detail); extra[sizeof detail] = 0; fx::Preset q; check("trailing byte rejected", !fx::parseDetail(extra, sizeof extra, q)); }
  uint8_t b[160];
  { size_t n = fx::bypassFrame(b, 3, 1, p.slots[3], false);
    const uint8_t w[] = {0x00,0xDD,0x02,0x00,0x01,0x00,0x16,0x00,0x45,0x34,0x12,0x00,
                         0x03,0x01,0x01,0x03,0x06,0x00,0x01,0x02, 0x00,0x00,0x00,0xCC,0x41, 0x03,0x00,0x00,0x8C,0x42};
    expect("bypass frame", b, n, w, sizeof w); }
  { size_t n = fx::paramFrame(b, 3, 1, p.slots[3], 0, 55.0f);
    const uint8_t w[] = {0x00,0xDD,0x02,0x00,0x01,0x00,0x11,0x00,0x45,0x34,0x0D,0x00,
                         0x03,0x01,0x04,0x03,0x06,0x00,0x00,0x01, 0x00,0x00,0x00,0x5C,0x42};
    expect("param frame", b, n, w, sizeof w); }
  { const uint8_t rep[] = {0x03,0x01,0x01,0x03,0x06,0x00,0x01,0x00};  // bypass report: slot 3 bypassed, no params
    check("apply report", fx::applyReport(p, rep, sizeof rep) && !p.slots[3].active()); }
  { const uint8_t rep[] = {0x03,0x02,0x01,0x03,0x06,0x00,0x00,0x00};  // other preset: ignored
    check("report for other preset ignored", !fx::applyReport(p, rep, sizeof rep)); }
  return fails;
}
