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
  // 隨便湊的內容：能送的每一行，印表機收到後都不會再改（不管它有沒有打開括號註解），也不會當成關檔或重設行號；一般指令只能少掉分號之後的註解
  {
    uint32_t seed = 7; auto rnd = [&](uint32_t n) { seed = seed * 1664525 + 1013904223; return (seed >> 8) % n; };
    const char *W[] = {"M29", "M2", "9", "0", "M110", "M1", "10", "M", "N4", "M117 ", "M118 ", "M0 ", "M1 ", "M16 ", "G28", "G1 ", "X", "Y2", "(", ")", "\\", "\"", ";", "*", " ", "\t", "\r", "\b", "x", "字", "M290", "M104 S200", "xxxxxxxxxxxxxxxxxxxx", "xxxxxxx"};
    int sent = 0, wrong = 0;
    for (int k = 0; k < 300000; k++) {
      std::string s; for (uint32_t n = 1 + rnd(9); n--;) s += W[rnd(sizeof W / sizeof *W)];
      std::string o, w; if (serial_line(s.c_str(), o, w) <= 0) continue;
      sent++; bool ok = o.size() <= 72 && o.find("M110") == std::string::npos && o.find_first_of("\\();*") == std::string::npos;
      for (unsigned char c : o) ok &= (c >= ' ' || c == '\t') && c != 0x7F;
      for (size_t p = 0; (p = o.find("M29", p)) != std::string::npos; p++) ok &= o[p + 3] >= '0' && o[p + 3] <= '9';
      const int code = o[0] == 'M' ? atoi(o.c_str() + 1) : -1;
      if (code != 117 && code != 118) {
        ok &= o[0] != '\t';
        auto sp = [](std::string a) { while (!a.empty() && (a.back() == ' ' || a.back() == '\t')) a.pop_back(); return a.substr(std::min(a.find_first_not_of(' '), a.size())); };
        std::string a = s;
        a = a.substr(0, a.find(';')); const size_t st = a.find('*');
        if (st != std::string::npos) { ok &= sp(a.substr(st + 1)).find_first_not_of("0123456789") == std::string::npos; a.resize(st); }
        a = sp(a); if (a[0] == 'N') a = sp(a.substr(a.find_first_not_of("0123456789", 1))); ok &= a == o;
      }
      if (!ok && wrong++ < 5) printf("FAIL [%s] -> [%s]\n", s.c_str(), o.c_str());
    }
    CHECK(sent > 20000); CHECK(!wrong);
  }
  // 一般 Marlin 的傳檔：CR、LF、CRLF 都是換行，怎麼切塊都一樣。藏在中間的空字元、行尾的退格不能默默丟掉
  {
    auto send = [](const std::string &in, size_t chunk, std::string &got) {
      got.clear(); GcodeScanner sc([](const char *, size_t) { return true; }); sc.lines = [&](const std::string &l) { got += l + "|"; return true; };
      bool ok = true; for (size_t i = 0; ok && i < in.size(); i += chunk) ok = sc.write(in.data() + i, std::min(chunk, in.size() - i));
      return ok && sc.finish();
    };
    const std::string body = "G28|M117 Done|M104 S0|M140 S0|M0 Swap|G28 X|M84|", longc = "; " + std::string(5000, 'x');
    for (const char *e : {"\n", "\r", "\r\n"}) for (const char *f : {"\n", "\r", "\r\n"}) for (size_t c : {1, 2, 7, 20000}) {
      const std::string in = std::string("G28") + e + longc + f + "M117 Done" + e + "; off" + f + "M104 S0" + f + "M140 S0" + e + "M0 Swap" + f + "G28 X" + e + "M84"; std::string got;
      CHECK(send(in, c, got) && got == body); CHECK(send(in + f, c, got) && got == body);
    }
    std::string got;
    for (const std::string &x : {std::string("G28\0 X\n", 7), std::string("\0G28\n", 5), std::string("M104 S200\b\n"), std::string("(\bM104 S0)\n"), std::string("G1 X20\b"), std::string("M0 Insert magnet (P1)\n"), std::string("M0 \"Insert; magnet\" P1\n"), "M0 " + std::string(66, 'a') + " S600\n", std::string("M1 Wait * S5\n"), std::string("M0 Fit M29 nut\n"), std::string("\tG28\n"), std::string("N5\tG28\n"), std::string(" \tM117 x\n")}) CHECK(!send("G90\n" + x, 7, got) && got == "G90|");
    CHECK(send("M0 Insert P\t1\nM104 S\t195\t; x\nG1\tX90\t\n\t; c\n\t\nM486 ACube C\n", 7, got) && got == "M0 Insert P\t1|M104 S\t195|G1\tX90|");      // Tab 照原樣：換成空格，P、S 就變成有值
    CHECK(send("M0 Insert magnet\nM0 P5000 Insert\nM1 S3 ; (P1)\nN3 M0 \"Fit P1\"*55\n", 7, got) && got == "M0 Insert magnet|M0 P5000 Insert|M1 S3|M0 \"Fit P1\"|");
  }
  // 印表機怎麼分行、哪些行會執行，零件分析就要一樣，不然會停錯零件；檔案內容不能改
  {
    const std::string base = std::string("G90\nM83\nM486 T2\nM486 S0\nM486 ACube\nG1 X10 Y10\nG1 X20 Y20 E1\n; next object") + std::string(600, 'x') + "\nM486 S1\nM486 ABox\nG1 X130 Y130\nG1 X140 Y140 E1\n;LAYER_CHANGE\n;Z:0.2\nM486 S0\nG1 X10 Y10\nG1 X20 Y20 E1\n";
    for (int v = 0; v < 5; v++) for (size_t c : {1, 2, 7, 20000}) {
      std::string in; int k = 0; for (char ch : base) { if (ch != '\n') { in += ch; continue; } k++; in += v == 0 ? "\n" : v == 1 ? "\r\n" : v == 2 ? "\r" : v == 3 ? (k % 3 ? "\n" : "\r") : (k % 2 ? "\r" : "\r\n"); }
      GcodeMeta g; CHECK(scan(in, g, c) == in && g.bytes == in.size());
      CHECK(g.objects.size() == 2 && g.objects[0].name == "Cube" && g.objects[1].name == "Box" && g.max_x == 140 && g.layers.size() == 1 && g.layers[0].offset == in.find(";LAYER") && fabs(g.layers[0].z - 0.2) < 1e-5);
      CHECK(g.obj_at(in.find("G1 X140")) == 1 && g.obj_at(in.find("G1 X20")) == 0 && g.obj_at(in.rfind("G1 X20")) == 0);
    }
    GcodeMeta g; scan("M83\nM486 S0\nM486 ACube\n\tM486 S1\nN5\tM486 S1\nG1 X1 Y1 E1\n", g, 7); CHECK(g.objects.size() == 1 && g.objects[0].name == "Cube" && g.obj_at(g.bytes) == 0);
  }
  // 零件標記：和印表機的解讀要一致；看不懂就不讓人單獨停止，會誤停零件的不收
  for (const char *mode : {"", "x"}) {
    auto run = [&](const std::string &x, GcodeMeta &g) {
      const std::string in = "M83\nM486 T2\nM486 S0\nM486 ACube\nG1 X1 Y1 E1\n" + x + "\nG1 X9 Y9 E1\n";
      GcodeScanner sc([](const char *, size_t) { return true; }); if (*mode) sc.lines = [](const std::string &) { return true; };
      const bool ok = sc.write(in.data(), in.size()) && sc.finish(); CHECK(ok || !sc.bad.empty()); g = sc.meta(); return ok; };
    struct { const char *x; int n, at; const char *name; bool can; } good[] = {
      {"M486 S1\nM486 ABox", 2, 1, "Box", true}, {"N5 M486 S1\nN6 M486 ABox.stl*92", 2, 1, "Box", true}, {"M486 S1 ; x\nM486 ABox ; a note", 2, 1, "Box", true}, {"M486S1\nM486ABox*2", 2, 1, "Box*2", true}, {"M486 T2 S1\nM486 ABox", 2, 1, "Box", true},
      {"M486 S\t1", 0, 0, "", false}, {"M486 T2\nM486 ABox", 1, -1, "Cube", true}, {"M486 T2", 1, -1, "Cube", true}, {"M486 S-1", 1, -1, "Cube", true}, {"M486 P0", 1, 0, "Cube", false}, {"M486 C", 1, 0, "Cube", false}, {"m486 s1", 1, 0, "Cube", false}, {"M486 S1 x", 2, 1, "", false}, {"M486 T\nM486 S1\nM486 ABox", 2, 1, "Box", true}, {"M486 S+1\nM486 ABox (1)", 2, 1, "Box (1)", true}, {"M486 S1\nM486 AD:\\a\\Box", 2, 1, "D:\\a\\Box", true}};
    for (auto &c : good) { GcodeMeta g; const bool ok = run(c.x, g); if (!c.n) { CHECK(!ok); continue; }
      const bool t = ok && (int)g.objects.size() == c.n && g.obj_at(g.bytes) == c.at && g.objects.back().name == c.name && g.objects[0].cancellable == c.can; CHECK(t); if (!t) printf("  %s: %d %zu %d %s %d\n", c.x, ok, g.objects.size(), g.obj_at(g.bytes), g.objects.back().name.c_str(), g.objects[0].cancellable); }
    for (const char *x : {"M486\tACube", "M486\tAP0-cap", "M486\tAS0_insert", "M486 S0 S1", "M486 S1 S0", "M486 S1 ASpare", "M486 S1 ACube", "M486 S1 (Cube)", "M486.1 ACube", "M4\\86 S1", "(x) M486 S1", "x\bM486 S1", "M486 S1\b0", "M486 A\b\bS1"}) { GcodeMeta g; CHECK(!run(x, g)); }
    if (!*mode) for (const char *x : {"N+5 M486 S1\nM486 ABox", "N-5 M486 S1\nM486 ABox"}) { GcodeMeta g; CHECK(run(x, g) && g.objects.size() == 2 && g.objects[0].name == "Cube" && g.objects[1].name == "Box" && g.obj_at(g.bytes) == 1 && g.objects[1].cancellable); }
    for (const char *x : {"M104 S195*106", "G28 X", "G1 Z10"}) { GcodeMeta g; CHECK(run("N2" + std::string(89, ' ') + x, g) == !*mode); CHECK(run("N2" + std::string(20, ' ') + x, g)); }      // 行號和後面的空格也算在 95 個字裡
    { std::string z; for (int i = 0; i < 35; i++) z += "組"; GcodeMeta g; CHECK(run("M486 A" + z + "左 (1).stl ; x\nM486 S1\nM486 A" + z + "右", g) && g.objects[0].name == z + "左 (1)" && g.objects[1].name == z + "右" && g.objects[1].cancellable); }      // 長名稱不能切斷
    { GcodeMeta g; CHECK(!run(std::string(89, ' ') + "M486 S1", g)); CHECK(!run(std::string(89, ' ') + "G1 X1 Y1 E1", g) == !!*mode); CHECK(!run("M486 S1" + std::string(90, ' ') + "x", g)); CHECK(run("M486 S1" + std::string(90, ' ') + "; x\nM117 Cube (M1) \\ " + std::string(90, 'x'), g) && g.obj_at(g.bytes) == 1 && g.objects[0].cancellable); }
    if (!*mode) { GcodeMeta g; CHECK(run("(" + std::string(600, 'x') + ")M486 S1", g) && !g.objects[0].cancellable); CHECK(run("G1 X1 ; (" + std::string(600, 'x'), g) && g.objects[0].cancellable); }
    // 超過 512 個字的一行：後面是註解，前面的指令照樣會執行
    if (!*mode) for (size_t c : {1, 2, 7, 500, 513, 20000}) for (const char *x : {"M486 S1 ;", "M486\tACube ;", "M486 S0 S1 ;", "G1 X50 Y50 E1 ;"}) {
      const std::string in = std::string("M83\nM486 S0\nM486 ACube\nG1 X1 Y1 E1\n") + x + std::string(520, 'x') + "\nG1 X9 Y9 E1\n"; std::string got;
      GcodeScanner sc([&](const char *d, size_t k) { got.append(d, k); return true; }); bool ok = true; for (size_t i = 0; ok && i < in.size(); i += c) ok = sc.write(in.data() + i, std::min(c, in.size() - i)); ok = ok && sc.finish(); auto &g = sc.meta();
      if (x[4] == '\t' || x[8] == 'S') CHECK(!ok && !sc.bad.empty()); else CHECK(ok && got == in && g.bytes == in.size() && g.obj_at(g.bytes) == (x[0] == 'M') && g.max_x == (x[0] == 'M' ? 9 : 50) && g.objects[0].cancellable && g.obj_at(in.find(x)) == (x[0] == 'M')); }
  }
  printf("%d checks, %d failed\n", checks, fails);
  return fails != 0;
}
