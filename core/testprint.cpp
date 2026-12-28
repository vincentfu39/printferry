#include "testprint.h"
#include "util.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace xlb {

std::vector<float> test_values(TestPrint::Kind k, float lo, float hi) {
  std::vector<float> v; const int n = k == TestPrint::Shaper ? SHAPER_N : ADVANCE_N;
  for (int i = 0; i < n; i++) {
    const float f = (float)i / (n - 1);
    v.push_back(k == TestPrint::Shaper ? std::round(lo * std::pow(hi / lo, f) * 10) / 10 : std::round((lo + (hi - lo) * f) * 1000) / 1000);
  }
  return v;
}

namespace {
struct Pen {
  const std::function<bool(const std::string &)> &out;
  float x = 0, y = 0, z = 0, mm = 0, sec = 0, w = .45f, h = .2f, ret; bool ok = true, up = false;
  Pen(const std::function<bool(const std::string &)> &o, float r) : out(o), ret(r) {}
  void put(const std::string &s) { if (ok) ok = out(s); }
  float per_mm() const { return ((w - h) * h + 3.14159265f * h * h / 4) / (3.14159265f * 1.75f * 1.75f / 4); }     // 1.75 mm 線材
  void draw(float nx, float ny, float speed) {
    const float d = std::hypot(nx - x, ny - y), e = d * per_mm(); x = nx; y = ny; mm += e; sec += d / speed + .05f;
    put(fmtf("G1 X%.3f Y%.3f E%.5f F%.0f", x, y, e, speed * 60));
  }
  void go(float nx, float ny) {              // 不擠料的移動：先回抽、抬高
    if (std::hypot(nx - x, ny - y) < .01f) return;
    const bool far = std::hypot(nx - x, ny - y) > 2; sec += std::hypot(nx - x, ny - y) / 120 + (far ? .3f : 0);
    if (far) { put(fmtf("G1 E-%.2f F2100", ret)); put(fmtf("G1 Z%.2f F600", z + .4f)); }
    x = nx; y = ny; put(fmtf("G0 X%.3f Y%.3f F7200", x, y));
    if (far) { put(fmtf("G1 Z%.2f F600", z)); put(fmtf("G1 E%.2f F2100", ret)); }
  }
  void layer(float nz) { z = nz; put(";LAYER_CHANGE"); put(fmtf(";Z:%.2f", z)); put(fmtf("G1 Z%.2f F600", z)); }
};
// 左前角切掉 6 mm 的方塊，用來分辨方向。從切角開始，前 → 右 → 後 → 左
void ring(Pen &p, float cx, float cy, float s, float inset, float speed) {
  const float a = s / 2 - inset, c = 6 - inset * .586f;      // 切角往內縮時和其他邊保持相同距離
  p.go(cx - a + c, cy - a);
  p.draw(cx + a, cy - a, speed); p.draw(cx + a, cy + a, speed); p.draw(cx - a, cy + a, speed); p.draw(cx - a, cy - a + c, speed); p.draw(cx - a + c, cy - a, speed);
}
// 七段數字，高 3 寬 1.6
void digit(Pen &p, float x, float y, int n) {
  static const char *D[] = {"abcdef", "bc", "abged", "abgcd", "fgbc", "afgcd", "afgedc", "abc", "abcdefg", "gfabcd"};
  const float W = 1.6f, H = 1.5f;
  for (const char *s = D[n % 10]; *s; s++) switch (*s) {
    case 'a': p.go(x, y + 2 * H); p.draw(x + W, y + 2 * H, 20); break;
    case 'b': p.go(x + W, y + 2 * H); p.draw(x + W, y + H, 20); break;
    case 'c': p.go(x + W, y + H); p.draw(x + W, y, 20); break;
    case 'd': p.go(x, y); p.draw(x + W, y, 20); break;
    case 'e': p.go(x, y + H); p.draw(x, y, 20); break;
    case 'f': p.go(x, y + 2 * H); p.draw(x, y + H, 20); break;
    case 'g': p.go(x, y + H); p.draw(x + W, y + H, 20); break;
  }
}
}

bool test_print(const TestPrint &t, const std::function<bool(const std::string &)> &line, std::string &why) {
  const bool la = t.kind == TestPrint::Advance; const int n = (int)t.vals.size();
  if (n < 2) { why = "沒有要測試的值"; return false; }
  if (t.bed_x < 90 || t.bed_y < 90) { why = "床面太小，至少要 90 × 90 mm"; return false; }
  Pen p(line, t.bowden ? 4 : .8f);
  p.put(la ? "; PrintFerry linear advance test" : "; PrintFerry input shaping test");
  for (const char *s : {"G21", "G90", "M83", "M107"}) p.put(s);
  if (t.bed) p.put(fmtf("M140 S%d", t.bed));
  p.put("M104 S150");
  if (t.bed) p.put(fmtf("M190 S%d", t.bed));
  p.put("G28"); if (t.mesh) p.put("M420 S1");
  p.put("G1 Z5 F600"); p.put("G0 X5 Y5 F6000"); p.put(fmtf("M109 S%d", t.nozzle)); p.put("G92 E0");
  // 先擠一條線把噴頭裡的舊料清掉
  p.x = 5; p.y = 5; p.z = .3f; p.w = .6f; p.h = .3f; p.put("G1 Z0.30 F600"); p.draw(5 + std::min(70.f, t.bed_x - 20), 5, 15); p.draw(p.x, 5.6f, 15); p.draw(5, 5.6f, 15);
  p.sec += 240; const float cx = t.bed_x / 2, cy = t.bed_y / 2;

  if (la) {
    p.w = .5f; p.h = .2f; const float L = std::min(80.f, t.bed_x - 34), x0 = cx - L / 2 - 3, gap = std::min(5.f, (t.bed_y - 30) / (n - 1)), y0 = cy - gap * (n - 1) / 2;
    p.put(fmtf("M900 %c0", t.k_letter)); p.layer(.2f);
    // 外框先把線材壓穩
    p.go(x0 - 3, y0 - 4); p.draw(x0 + L + 9, y0 - 4, 20); p.go(x0 - 3, y0 + gap * (n - 1) + 4); p.draw(x0 + L + 9, y0 + gap * (n - 1) + 4, 20);
    for (int i = 0; i < n && p.ok; i++) {
      const float y = y0 + gap * i;
      p.go(x0, y); p.put(fmtf("M900 %c%.3f", t.k_letter, t.vals[i]));
      p.draw(x0 + L * .25f, y, 20); p.draw(x0 + L * .75f, y, 80); p.draw(x0 + L, y, 20);
      p.put(fmtf("M900 %c0", t.k_letter));
      if (i + 1 >= 10) digit(p, x0 + L + 2, y - 1.5f, (i + 1) / 10);
      digit(p, x0 + L + 4.8f, y - 1.5f, (i + 1) % 10);
    }
  }
  else {
    const float s = std::max(40.f, std::min(70.f, std::min(t.bed_x, t.bed_y) / 2)); const int base = 5, per = 14;
    if (t.accel) { p.put("M201 X2000 Y2000"); p.put("M204 P2000 T2000"); }      // 轉彎夠急，振紋才看得清楚
    p.w = .45f; p.h = .2f; p.layer(.2f); p.put(fmtf("M593 F%.1f", t.vals[0]));
    for (int i = 5; i >= 0; i--) ring(p, cx, cy, s, (1 - i) * .45f, 25);
    for (int k = 1; k < base + per * n && p.ok; k++) {
      const int sec = std::max(0, (k - base) / per); const bool first = k >= base && (k - base) % per == 0 && sec;
      if (k == 1 && t.fan) p.put(fmtf("M106 S%d", t.fan * 255 / 100));
      p.layer(.2f * (k + 1));
      if (first) p.put(fmtf("M593 F%.1f", t.vals[sec]));
      const float in = sec && (k - base) % per < 2 ? .4f : 0;                     // 每段開頭內縮兩層，看得出分段
      ring(p, cx, cy, s, in + .45f, 80); ring(p, cx, cy, s, in, 80);
    }
  }
  p.put(fmtf("G1 E-%.2f F2100", p.ret + 1)); p.put(fmtf("G1 Z%.2f F600", p.z + 10));
  for (auto &c : t.restore) p.put(c);
  for (const char *s : {"M107", "M104 S0", "M140 S0"}) p.put(s);
  p.put(fmtf("G0 X5 Y%.0f F6000", t.bed_y - 5)); p.put("M84");
  p.put(fmtf("; filament used [mm] = %.1f", p.mm)); p.put(fmtf("; filament used [g] = %.2f", p.mm * 2.405f * 1.24f / 1000));
  p.put(fmtf("; estimated printing time (normal mode) = %dm %ds", (int)p.sec / 60, (int)p.sec % 60));
  if (!p.ok) why = "檔案沒有寫完";
  return p.ok;
}

} // namespace xlb
