#include "../core/gcode_scan.h"
#include "../core/multipart.h"
#include "../core/util.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
using namespace xlb;
static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static std::string scan(const std::string &in, GcodeMeta &m, size_t chunk) {
  std::string out;
  GcodeScanner s([&](const char *d, size_t n) { out.append(d, n); return true; });
  for (size_t i = 0; i < in.size(); i += chunk) s.write(in.data() + i, std::min(chunk, in.size() - i));
  s.finish(); m = s.meta(); return out;
}
static const char *CMT =
  "G90\nM83\nG28\n;LAYER_CHANGE\n;Z:0.2\nM73 P0 R10\nG1 E-1.7 F2400\n; printing object A cube.stl id:0 copy 0\nM204 S500\nG1 X10 Y10\nG1 Z0.2\nG1 E1.7\n"
  "G1 X20 Y10 E1\nG1 X20 Y20 E1\nG1 X10 Y20 E1\nG1 X10 Y10 E1\n; stop printing object A cube.stl id:0 copy 0\n"
  "; printing object B.stl id:1 copy 0\nG1 E-1.7\n;WIPE_START\nG1 X12 Y10 E-.2\n;WIPE_END\nG1 X50 Y50\nG1 E1.9\nG1 X60 Y60 E1\n; stop printing object B.stl id:1 copy 0\n"
  "G1 E-1.7\n;LAYER_CHANGE\n;Z:0.4\nM73 P50 R5\nG1 Z.4\n; printing object A cube.stl id:0 copy 0\nG1 X10 Y10\nG1 E1.7\nG1 X20 Y10 E1\n; stop printing object A cube.stl id:0 copy 0\nM84\n; filament used [g] = 1.50\n; filament_type = PLA;PETG\n; estimated printing time (normal mode) = 1h 2m 3s\n";

int main(int argc, char **argv) {
  GcodeMeta m;
  std::string out = scan(CMT, m, 1 << 20);
  for (size_t c : {1, 2, 7, 64, 513}) { GcodeMeta k; CHECK(scan(CMT, k, c) == out); CHECK(k.bytes == out.size()); }
  CHECK(out == CMT);                              // 檔案一個位元組都不能改
  CHECK(m.from_comments && !m.markers_native); CHECK(m.objects.size() == 2 && !m.objects[0].cancellable && !m.too_many);
  CHECK(m.objects[0].name == "A cube"); CHECK(m.objects[1].name == "B");
  CHECK(m.objects[0].hull.size() == 4); CHECK(m.max_x == 60 && m.min_x == 10);
  CHECK(m.layers.size() == 2 && fabs(m.layers[1].z - 0.4) < 1e-5 && m.layers[0].rem_min == 10);
  CHECK(m.est_sec == 3723 && m.filament_type == "PLA" && fabs(m.filament_g - 1.5) < 1e-5);
  CHECK(m.layer_at(0) == -1 && m.layer_at(m.layers[1].offset) == 1);
  CHECK(m.obj_at(out.find("G1 X60 Y60")) == 1); CHECK(m.obj_at(out.find("G1 X12 Y10 E-.2")) == 0);
  { // 超過 32 個零件：看得到，但只有原生標記的 0–31 能停止
    std::string g = "G90\nM83\n", n = g; for (int i = 0; i < 40; i++) { g += fmtf("; printing object p%d.stl id:%d copy 0\nG1 X%d Y1\nG1 X%d Y2 E1\n; stop printing object\n", i, i, i, i + 1); n += fmtf("M486 S%d\nM486 Ap%d.stl\nG1 X%d Y1\nG1 X%d Y2 E1\nM486 S-1\n", i, i, i, i + 1); }
    GcodeMeta k; CHECK(scan(g, k, 99) == g); CHECK(k.objects.size() == 40 && k.too_many && !k.objects[0].cancellable);
    GcodeMeta q; CHECK(scan(n, q, 99) == n); CHECK(q.objects.size() == 40 && q.too_many && q.objects[31].cancellable && !q.objects[32].cancellable && q.objects[3].name == "p3"); }
  { GcodeMeta k; scan("M83\nM486 S0\nG1 X1 Y1 E1\nM486 S256\nG1 X9 Y9 E1\nM486 S99999999999\nG1 X9 Y9 E1\n", k, 7); CHECK(k.objects.size() == 1 && k.too_many && k.objects[0].hull.size() <= 2); }
  { std::string big(5000, 'x'); GcodeMeta k; const std::string g = "; cfg = " + big + "\nG1 X1 Y1 E1\nno newline"; CHECK(scan(g, k, 100) == g); }
  { int left = 1; GcodeScanner s([&](const char *, size_t) { return left-- > 0; }); std::string g(20000, '\n'); CHECK(s.write(g.data(), g.size()) && !s.write(g.data(), g.size()) && !s.write(g.data(), 1)); }
  { GcodeMeta k; scan("M82\nG92 E0\nG1 X10 Y0 E1\nG2 X-10 Y0 I-10 J0 E2\nG1 X0 Y0 E1.5\n", k, 9); CHECK(fabs(k.min_y + 10) < 0.01); }

  CHECK(safe_gcode_name("../../firmware.bin") == ""); CHECK(safe_gcode_name("a/b\\皮卡丘:1.GCODE") == "皮卡丘_1.gcode");
  CHECK(safe_gcode_name(".hidden.gcode") == "hidden.gcode"); CHECK(safe_gcode_name("x.g") == "x.gcode"); CHECK(safe_gcode_name("firmware.bin.gcode") == "firmware.bin.gcode");
  { std::string l(200, 'a'); CHECK(safe_gcode_name(l + ".gcode").size() == 60); }
  CHECK(json_escape("a\"\\\n\xff中") == "a\\\"\\\\\\n?中"); CHECK(query_param("a=1&name=%E4%B8%AD+x", "name") == "中 x");

  { const std::string body = "--XX\r\nContent-Disposition: form-data; name=\"print\"\r\n\r\ntrue\r\n--XX\r\nContent-Disposition: form-data; name=\"path\"\r\n\r\n\r\n--XX\r\nContent-Disposition: form-data; name=\"file\"; filename=\"t \\\"q\\\".gcode\"\r\nContent-Type: application/octet-stream\r\n\r\nG1 X1\r\n--X\r\n--XY\r\n--XX--\r\n";
    for (size_t c = 1; c < 60; c++) {
      Multipart mp("multipart/form-data; boundary=XX"); std::string f, n; bool end = false;
      mp.on_file_begin = [&](const std::string &a, const std::string &b) { n = a + "|" + b; return true; };
      mp.on_file_data = [&](const char *d, size_t k) { f.append(d, k); return true; }; mp.on_file_end = [&] { end = true; return true; };
      bool good = true; for (size_t i = 0; i < body.size(); i += c) good &= mp.feed(body.data() + i, std::min(c, body.size() - i));
      CHECK(good && mp.done() && end); CHECK(mp.fields["print"] == "true" && mp.fields.count("path") && mp.fields["path"].empty());
      CHECK(n == "file|t \"q\".gcode"); CHECK(f == "G1 X1\r\n--X\r\n--XY" || c == 0); }
    Multipart bad("text/plain"); CHECK(!bad.valid()); }

  for (int i = 1; i < argc; i++) {
    std::ifstream f(argv[i], std::ios::binary); std::stringstream ss; ss << f.rdbuf(); const std::string in = ss.str();
    GcodeMeta k; const std::string o = scan(in, k, 4096);
    CHECK(!in.empty() && o == in); CHECK(o.size() == k.bytes);
    const char *b = strrchr(argv[i], '/');
    printf("%s\n  native=%d comments=%d obj=%zu layers=%zu segs=%zu thumb=%zu est=%us %.2fg %s x[%.1f %.1f] y[%.1f %.1f] z%.2f fits rem0=%d mid=%d\n", b ? b + 1 : argv[i], k.markers_native, k.from_comments, k.objects.size(), k.layers.size(), k.segs.size(), k.thumb.size(), k.est_sec, k.filament_g, k.filament_type.c_str(), k.min_x, k.max_x, k.min_y, k.max_y, k.max_z, k.remaining_min_at(0), k.remaining_min_at(k.bytes / 2));
    for (size_t q = 0; q < k.objects.size() && q < 3; q++) printf("   %zu %s hull=%zu can=%d\n", q, k.objects[q].name.c_str(), k.objects[q].hull.size(), k.objects[q].cancellable);
  }
  printf("%d checks, %d failed\n", checks, fails);
  return fails != 0;
}
