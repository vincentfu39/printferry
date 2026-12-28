// 標準模式傳檔的壓力測試：照 Marlin 2.1.3 queue.cpp 的行為模擬接收緩衝、排隊、重送，加上線路延遲與雜訊。
// 用法：test_serial [只量速度]
#include "../core/printer.h"
#include "../core/util.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
using namespace xlb;
struct Cfg { const char *name; double baud; size_t rx, ring; double noise_to, lose_back; double stall_ms; bool expect; };

// 時間用虛擬的毫秒推進，結果不受電腦快慢影響
struct Wire {
  Cfg c; Printer pr; std::mt19937 rnd{7}; std::mutex m;
  double t = 0; double latency = 1.5;                                       // USB／UART 來回的排程延遲
  std::deque<std::pair<double, char>> up; std::deque<std::pair<double, std::string>> down; double up_free = 0, down_free = 0;
  std::string rxb, line, file; std::deque<std::string> ring; uint32_t last_n = 0; bool saving = false; double busy = 0; int overflow = 0, errors = 0; std::atomic<bool> run{true}; std::thread th;
  double byte_ms() const { return c.baud ? 10000.0 / c.baud : 0.002; }
  explicit Wire(const Cfg &k) : c(k), pr([this](const char *d, size_t n) { return send(d, n); }, [this] { std::lock_guard<std::mutex> l(m); return (uint64_t)t + 1000; }) { th = std::thread([this] { loop(); }); }
  ~Wire() { run = false; th.join(); }
  bool send(const char *d, size_t n) {
    std::lock_guard<std::mutex> l(m); double at = std::max(t + latency, up_free);
    for (size_t i = 0; i < n; i++) { at += byte_ms(); char ch = d[i]; if (saving && std::uniform_real_distribution<>(0, 1)(rnd) < c.noise_to) ch ^= 1 << (rnd() % 7); up.push_back({at, ch}); }
    up_free = at; return true;
  }
  void say(const std::string &s) { if (saving && s == "ok" && std::uniform_real_distribution<>(0, 1)(rnd) < c.lose_back) return; double at = std::max(t + latency, down_free) + byte_ms() * (s.size() + 1); down_free = at; down.push_back({at, s + "\n"}); }
  void bad(const char *w) { errors++; say(fmtf("Error:%s, Last Line: %u", w, last_n)); rxb.clear(); say(fmtf("Resend: %u", last_n + 1)); say("ok"); line.clear(); }
  static bool m29(const std::string &s) { const size_t p = s.find("M29"); return p != std::string::npos && !isdigit((unsigned char)s[p + 3]); }
  void accept() {
    std::string l = line; line.clear(); if (l.empty()) return;
    if (l[0] == 'N') {
      const bool m110 = l.find("M110") != std::string::npos; const char *np = l.c_str(); if (m110) if (const char *q = strchr(np + 4, 'N')) np = q;
      const uint32_t n = strtoul(np + 1, nullptr, 10);
      if (n != last_n + 1 && !m110) { if (n + 1 == last_n || n == last_n) return; return bad("Line Number is not Last Line Number+1"); }
      const size_t s = l.rfind('*'); if (s == std::string::npos) return bad("No Checksum with line number");
      uint8_t cs = 0; for (size_t i = 0; i < s; i++) cs ^= (uint8_t)l[i];
      if (cs != atoi(l.c_str() + s + 1)) return bad("checksum mismatch");
      last_n = n;
    } else if (saving && !m29(l)) return bad("No Checksum with line number");
    ring.push_back(l);
  }
  void exec() {
    std::string l = ring.front(); ring.pop_front();
    if (l[0] == 'N') l = l.substr(l.find(' ') + 1, l.rfind('*') - l.find(' ') - 1);
    if (saving) { if (m29(l)) { saving = false; say("Done saving file."); } else { file += l + "\r\n"; if (c.stall_ms && rnd() % 100 == 0) busy = t + c.stall_ms; } return say("ok"); }
    if (!l.compare(0, 4, "M28 ")) { saving = true; file.clear(); say("Writing to file: " + l.substr(4)); return say("ok"); }
    if (!l.compare(0, 4, "M27 ") || l == "M27") say(l == "M27 C" ? "Current file: (no file)" : "Not SD printing");
    if (l.find("M7999") != std::string::npos) say("echo:Unknown command: \"" + l + "\"");
    if (!l.compare(0, 4, "M105")) return say("ok T:24 /0 B:24 /0");
    say("ok");
  }
  void loop() {
    while (run) {
      std::vector<std::string> out;
      {
        std::lock_guard<std::mutex> l(m); t += .1;
        while (!up.empty() && up.front().first <= t) { if (rxb.size() >= c.rx) overflow++; else rxb += up.front().second; up.pop_front(); }
        if (t >= busy) {
          while (!rxb.empty() && ring.size() < c.ring) { const char ch = rxb[0]; rxb.erase(0, 1); if (ch == 0x18) continue; if (ch == '\n' || ch == '\r') accept(); else line += ch; }
          if (!ring.empty()) { busy = t + .15; exec(); }
        }
        while (!down.empty() && down.front().first <= t) { out.push_back(down.front().second); down.pop_front(); }
      }
      for (auto &s : out) pr.rx(s.data(), s.size());
      // 有東西在動才跑，讓等待的執行緒有機會接手
      std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
  }
  double now() { std::lock_guard<std::mutex> l(m); return t; }
};

int main(int argc, char **) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  const Cfg cs[] = {
    {"115200，正常", 115200, 127, 4, 0, 0, 0, true},
    {"250000，正常", 250000, 127, 4, 0, 0, 0, true},
    {"主機板 USB，正常", 0, 127, 4, 0, 0, 0, true},
    {"115200，卡片偶爾停頓", 115200, 127, 4, 0, 0, 120, true},
    {"115200，接收緩衝只有 63", 115200, 63, 4, 0, 0, 20, true},
    {"115200，線路有雜訊", 115200, 127, 4, .0002, 0, 5, true},
    {"115200，有些 ok 沒收到", 115200, 127, 4, 0, .01, 0, true},
    {"115200，雜訊加漏 ok，大佇列", 115200, 127, 32, .0002, .005, 20, true}};
  int bad = 0, n = 0; std::vector<std::thread> ts; std::vector<std::string> res(sizeof cs / sizeof *cs);
  for (size_t k = 0; k < res.size(); k++) ts.emplace_back([&, k] {
    Wire w(cs[k]); std::atomic<bool> on{true}; std::thread st([&] { while (on) { w.pr.step(); std::this_thread::sleep_for(std::chrono::microseconds(200)); } });
    w.pr.connected();
    for (int i = 0; i < 20000 && !(w.pr.state().ready && w.pr.state().job == Job::Idle); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::string why, want; const int L = argc > 1 ? 3000 : 1500; bool ok = w.pr.save_begin("TEST.GCO", why); const double t0 = w.now();
    for (int i = 0; i < L && ok; i++) { const std::string l = fmtf("G1 X%.3f Y%.3f E%.5f", 10 + i % 97 * .731, 20 + i % 89 * .377, .01234 + i % 7 * .001); want += l + "\r\n"; ok = w.pr.save_line(l); }
    const bool end = w.pr.save_end(); const double dt = w.now() - t0;
    std::string got; { std::lock_guard<std::mutex> l(w.m); got = w.file; }
    const bool good = ok && end && got == want;
    res[k] = fmtf("%s %s：%.1f KB/s（重送 %d 次，緩衝溢出 %d）", good == cs[k].expect ? "PASS" : "FAIL", cs[k].name, want.size() / dt * 1000 / 1024, w.errors, w.overflow) + (why.empty() ? "" : " " + why);
    on = false; st.join();
  });
  for (auto &t : ts) t.join();
  for (auto &r : res) { n++; bad += !r.compare(0, 4, "FAIL"); puts(r.c_str()); }
  printf("%d checks, %d failed\n", n, bad); return bad != 0;
}
