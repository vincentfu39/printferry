// 端對端：真正的 App/Api + 模擬 Marlin
#include "../core/api.h"
#include "cJSON.h"
#include "../sim/sim_marlin.h"
#include "../sim/sim_platform.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
using namespace xlb;
static std::atomic<int> checks{0}, fails{0};
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Rig {
  std::string root, sd, fs; SimPlatform plat; SimMarlin mar; SimSd port; Printer pr; std::unique_ptr<App> app; std::unique_ptr<Api> api;
  std::atomic<bool> run{true}; std::thread a, b, c;
  std::atomic<App *> live{nullptr}; std::mutex tick_m;      // 拿到 tick_m 才確定上一輪 tick 已經做完
  void pause_tick() { live = nullptr; std::lock_guard<std::mutex> l(tick_m); }
  std::atomic<bool> hold{false}, held{false}, no_tx{false}; std::atomic<unsigned> loops{0};
  bool calm() { const unsigned n = loops; usleep(500000); const unsigned d = loops - n; if (d > 400) printf("  半秒空轉 %u 次\n", d); return d <= 400; }      // 沒事做時不能一直空轉
  // 這塊板子送到一半就沒電：送出含有 cut_at 的那一次時，只送前 cut 個位元組，之後什麼都送不出去
  std::mutex cut_m; std::string cut_at; size_t cut = 0, cut_len = 0; std::atomic<bool> dead{false};
  std::function<void(const std::string &)> before; void hook(std::function<void(const std::string &)> f) { std::lock_guard<std::mutex> l(cut_m); before = std::move(f); }      // 送出前插一手
  std::atomic<bool> glue{false}, slow{false}, drop{false};      // drop：下一個 ok 收不到。glue：下一個 ok 和「Not SD printing」一起到
  bool send(const char *d, size_t n) { std::lock_guard<std::mutex> l(cut_m); if (before) before(std::string(d, n)); if (no_tx) return false; if (dead) return true; if (!cut_at.empty() && std::string(d, n).find(cut_at) != std::string::npos) { cut_len = n; dead = true; n = std::min(n, cut); cut_at.clear(); } mar.input(d, n); return true; }
  // 插座真的關掉：印表機斷電，之後再打開
  void power_cycle() { pr.disconnected(); mar.reset_board(); pr.connected(); }
  Rig(const char *tag, double rate) : root(std::string(getenv("OUT") ? getenv("OUT") : "/tmp/xlb") + "/app-" + std::to_string(getpid()) + "-" + tag), sd(root + "/sd"), fs(root + "/fs"), plat(fs), mar(sd, rate), port(mar, sd),
    pr([this](const char *d, size_t n) { return send(d, n); }, [this] { return plat.ms(); }) {
    system(("mkdir -p '" + sd + "' '" + fs + "/meta'").c_str());      // 每次執行都是全新的資料夾，只刪自己建立的
    mar.out = [this](const std::string &o) { if (o == "ok\n" && drop.exchange(false)) return; const std::string s = o == "ok\n" && glue.exchange(false) ? "ok\nNot SD printing\n" : o; pr.rx(s.data(), s.size()); };
    app.reset(new App(plat, port, pr)); api.reset(new Api(*app)); app->begin(); live = app.get(); pr.connected();
    a = std::thread([this] { while (run) { mar.step(10); usleep(slow ? 50000 : 2000); } });      // 模擬時間約快 5 倍
    b = std::thread([this] { while (run) { if (hold) { held = true; usleep(1000); continue; } held = false; loops++; pr.step(); pr.wait_activity(20); } });
    c = std::thread([this] { while (run) { { std::lock_guard<std::mutex> l(tick_m); if (auto *p = live.load()) p->tick(); } usleep(50000); } });
  }
  ~Rig() { run = false; a.join(); b.join(); c.join(); system(("rm -rf '" + root + "'").c_str()); }
  // 只重開 ESP32；中間可以讓印表機自己做別的事
  void reboot_esp(std::function<void()> meanwhile = {}) {
    hold = true; while (!held) usleep(1000); pause_tick(); usleep(150000); pr.disconnected(); api.reset(); app.reset();
    if (meanwhile) meanwhile();
    dead = false;
    app.reset(new App(plat, port, pr)); api.reset(new Api(*app)); app->begin(); pr.connected(); live = app.get(); hold = false;
  }
};
// 按下畫面上的「刪除」：帶上目前顯示的檔名
static OpResult clean(App &a) {
  const std::string s = a.state_json(); const size_t p = s.find("\"left\":\""); const std::string f = p == std::string::npos ? "none" : s.substr(p + 8, s.find('"', p + 8) - p - 8);
  cJSON *j = cJSON_CreateObject(); cJSON_AddStringToObject(j, "file", f.c_str()); const OpResult x = a.control("clean_left", j); cJSON_Delete(j); return x;
}
struct FakeReq : Req {
  std::map<std::string, std::string> h; std::string body; size_t p = 0; size_t cut = SIZE_MAX;
  std::string header(const char *n) override { auto i = h.find(n); return i == h.end() ? "" : i->second; }
  int read(char *b, size_t n) override { if (p >= cut) return -1; n = std::min({n, body.size() - p, cut - p}); memcpy(b, body.data() + p, n); p += n; return n; }
};
static bool has(const std::string &s, const char *x) { return s.find(x) != std::string::npos; }
static double left_g(const std::string &s) { const size_t p = s.find("\"spool\":{"); return p == std::string::npos ? -1 : atof(s.c_str() + s.find("\"left\":", p) + 7); }      // 使用中的那捲剩幾克
static std::string cookie;
static Reply call(Api &a, const std::string &m, const std::string &u, const std::string &body = "", std::map<std::string, std::string> extra = {}, size_t cut = SIZE_MAX) {
  FakeReq r; r.method = m; const size_t q = u.find('?'); r.path = u.substr(0, q); r.query = q == std::string::npos ? "" : u.substr(q + 1); r.body = body; r.length = body.size(); r.ip = "1.2.3.4"; r.cut = cut;
  if (!cookie.empty()) r.h["Cookie"] = "x=1; " + cookie; if (m == "POST") r.h["X-XLB"] = "1"; for (auto &x : extra) r.h[x.first] = x.second;
  // 像真的網頁一樣帶上畫面目前看到的列印與校正；測試自己寫了 job 或 gen 就不補
  if (r.path == "/api/cmd" && body.size() > 2 && body.back() == '}') {
    const std::string s = call(a, "GET", "/api/state").body;
    for (const char *k : {"job_id", "gen", "rev", "sess", "ask"}) {
      const std::string to = std::string("\"") + (*k == 'j' ? "job" : k) + "\":", from = std::string("\"") + k + "\":"; const size_t p = s.find(from);
      if (p != std::string::npos && r.body.find(to) == std::string::npos) r.body.insert(r.body.size() - 1, "," + to + std::to_string(strtoul(s.c_str() + p + from.size(), nullptr, 10)));
    }
    if (has(body, "wiz_pick") || has(body, "wiz_cancel")) { const size_t p = s.find("\"wiz\":{\"id\":"); if (p != std::string::npos && !has(body, "\"id\":")) r.body.insert(r.body.size() - 1, ",\"id\":" + std::to_string(strtoul(s.c_str() + p + 12, nullptr, 10))); }
    r.length = r.body.size();
  }
  return a.handle(r);
}
template <class F> static bool wait(F f, int ms = 8000) { for (int i = 0; i < ms / 10; i++) { if (f()) return true; usleep(10000); } return false; }
static bool exists(const std::string &p) { struct stat s; return !stat(p.c_str(), &s); }

int main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  std::string g; { std::ifstream f(argc > 1 ? argv[1] : "", std::ios::binary); std::stringstream s; s << f.rdbuf(); g = s.str(); }
  if (g.empty()) { puts("需要一個含多個零件的 G-code"); return 2; }
  const bool all = argc < 3;
  if (all || !strcmp(argv[2], "1")) {
    Rig r("t1", 15); Api &a = *r.api;
    CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle; }));
    CHECK(wait([&] { return r.pr.state().firmware == "Marlin 2.1.3"; }));
    // 未設定前不能做任何事
    CHECK(call(a, "GET", "/api/state").status == 403); CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"stop\"}").status == 403);
    r.plat.ap = false; CHECK(call(a, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"password1\"}").status == 403); r.plat.ap = true;
    CHECK(call(a, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"short\"}").status == 400);
    CHECK(call(a, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"password1\"}").status == 200);
    CHECK(call(a, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"password2\"}").status == 403);
    CHECK(call(a, "GET", "/api/state").status == 401); CHECK(call(a, "GET", "/api/version").status == 403);
    const std::string key = r.app->settings().api_key;
    CHECK(has(call(a, "GET", "/api/version", "", {{"X-Api-Key", key}}).body, "OctoPrint")); CHECK(call(a, "GET", "/api/settings", "", {{"X-Api-Key", key}}).status == 401);
    CHECK(call(a, "POST", "/api/login", "{\"password\":\"password1\"}", {{"X-XLB", ""}}).status == 403);
    for (int i = 0; i < 5; i++) CHECK(call(a, "POST", "/api/login", "{\"password\":\"nope\"}").status == 401);
    CHECK(call(a, "POST", "/api/login", "{\"password\":\"password1\"}").status == 429);
    { FakeReq q; q.method = "POST"; q.path = "/api/login"; q.ip = "9.9.9.9"; q.h["X-XLB"] = "1"; q.body = "{\"password\":\"password1\"}"; q.length = q.body.size(); const Reply x = a.handle(q); CHECK(x.status == 200); cookie = x.cookie.substr(0, x.cookie.find(';')); }
    CHECK(call(a, "GET", "/api/state").status == 200); CHECK(!has(call(a, "GET", "/api/settings").body, "pw_hash")); CHECK(!has(call(a, "GET", "/api/settings").body, "wifi_pass"));
    { std::string raw; read_file(r.fs + "/settings.json", raw); CHECK(!has(raw, "password1")); }

    // 拒絕不該收的檔案；拒絕後印表機仍持有 SD 卡
    CHECK(call(a, "POST", "/api/upload?name=firmware.bin", "xx").status == 409); CHECK(!r.mar.released());
    CHECK(call(a, "POST", "/api/upload?name=a.gcode", "; no motion\n").status == 409); CHECK(!r.mar.released()); CHECK(!exists(r.sd + "/XLBUP.TMP") && !exists(r.sd + "/a.gcode"));
    // 傳到一半斷線
    { const Reply x = call(a, "POST", "/api/upload?name=a.gcode&print=1", g, {}, 200000); CHECK(x.status == 400); if (x.status != 400) puts(x.body.c_str()); } CHECK(!r.mar.released()); CHECK(!exists(r.sd + "/XLBUP.TMP") && !exists(r.sd + "/a.gcode")); CHECK(r.mar.starts == 0);
    // 空間不足、掛載失敗
    r.port.space = 1000; CHECK(has(call(a, "POST", "/api/upload?name=a.gcode", g).body, "空間不足")); r.port.space = 8ull << 30; CHECK(!r.mar.released());
    r.port.fail_mounts = 9; CHECK(call(a, "POST", "/api/upload?name=a.gcode", g).status == 409); r.port.fail_mounts = 0; CHECK(!r.mar.released());

    // OrcaSlicer 上傳並列印
    const std::string b = "----b1"; auto mp = [&](const char *pr, const std::string &fn) { return "--" + b + "\r\nContent-Disposition: form-data; name=\"print\"\r\n\r\n" + pr + "\r\n--" + b + "\r\nContent-Disposition: form-data; name=\"path\"\r\n\r\n\r\n--" + b + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"" + fn + "\"\r\nContent-Type: application/octet-stream\r\n\r\n" + g + "\r\n--" + b + "--\r\n"; };
    const std::map<std::string, std::string> ho = {{"X-Api-Key", key}, {"Content-Type", "multipart/form-data; boundary=" + b}, {"X-XLB", ""}, {"Cookie", ""}};
    const Reply up = call(a, "POST", "/api/files/local", mp("true", "鍵帽 25 個.gcode"), ho);
    CHECK(up.status == 201); if (up.status != 201) puts(up.body.c_str());
    CHECK(r.mar.starts == 1 && r.mar.printing()); CHECK(exists(r.sd + "/鍵帽 25 個.gcode"));
    CHECK(wait([&] { auto j = r.app->job(); return j.active && j.meta; })); CHECK(r.app->job().name == "鍵帽 25 個.gcode");
    CHECK(wait([&] { return has(call(a, "GET", "/api/state").body, "\"job\":\"printing\""); }));
    std::string mj = call(a, "GET", "/api/job/meta").body; CHECK(has(mj, "\"hull\":[["));
    // 列印中一律不碰 SD 卡
    CHECK(call(a, "POST", "/api/upload?name=b.gcode", g).status == 409); CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"home\"}").status == 409);
    for (const char *c : {"M22", "m22", "M21", " M23 x", "G28", "M486 P1", "M997", "M104 S0\\nM22", "N1 M22"}) CHECK(call(a, "POST", "/api/cmd", std::string("{\"op\":\"gcode\",\"line\":\"") + c + "\"}").status == 409);
    CHECK(!r.mar.released() && r.mar.printing());
    // 停止印壞的零件
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"object\",\"index\":99,\"cancel\":true}").status == 409);
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"object\",\"index\":3,\"cancel\":true}").status == 200); CHECK(r.mar.canceled == 8);
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"object\",\"index\":5,\"cancel\":true}").status == 200); CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"object\",\"index\":5,\"cancel\":false}").status == 200);
    CHECK(r.mar.canceled == 8); CHECK(has(call(a, "GET", "/api/state").body, "\"cancelled\":[3]"));
    const long at = r.mar.ext(3);
    // 暫停：暫停中上傳不能毀掉列印
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"pause\"}").status == 200); CHECK(r.pr.state().job == Job::Paused);
    CHECK(call(a, "POST", "/api/upload?name=b.gcode", g).status == 409); CHECK(r.mar.m22_while_open == 0);
    // ESP32 突然重開：列印檔與取消紀錄要能接回來
    CHECK(wait([&] { return exists(r.fs + "/job.json"); }));
    r.reboot_esp();
    Api &a2 = *r.api;
    CHECK(wait([&] { return r.app->job().cancelled == 8 && r.app->job().meta && r.pr.state().job == Job::Paused; })); CHECK(r.mar.open_);
    CHECK(call(a2, "GET", "/api/state").status == 401);
    { FakeReq q; q.method = "POST"; q.path = "/api/login"; q.ip = "9.9.9.9"; q.h["X-XLB"] = "1"; q.body = "{\"password\":\"password1\"}"; q.length = q.body.size(); const Reply x = a2.handle(q); cookie = x.cookie.substr(0, x.cookie.find(';')); }
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"resume\"}").status == 200); CHECK(r.mar.printing() && r.mar.canceled == 8 && r.mar.starts == 1);
    r.mar.rate_ = 600;
    CHECK(wait([&] { return !r.mar.printing(); }, 60000));
    CHECK(r.mar.ext(3) == at); CHECK(r.mar.ext(5) > at); CHECK(r.mar.ext(24) > at);
    CHECK(wait([&] { return has(call(a2, "GET", "/api/history").body, "\"ok\":true"); })); CHECK(has(call(a2, "GET", "/api/history").body, "\"cancelled\":1"));
    CHECK(wait([&] { return !exists(r.fs + "/job.json"); }));

    // 檔案清單、從清單開始、停止、急停
    r.mar.rate_ = 15;
    const std::string fl = call(a2, "GET", "/api/files?refresh=1").body; CHECK(has(fl, "鍵帽 25 個.gcode") && has(fl, "\"objects\":25"));
    const size_t p = fl.find("\"file\":\"") + 8; const std::string sfn = fl.substr(p, fl.find('"', p) - p);
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"start\",\"file\":\"" + sfn + "\"}").status == 200); CHECK(wait([&] { auto j = r.app->job(); return j.active && j.meta && !j.cancelled; }));
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"delete\",\"file\":\"" + sfn + "\"}").status == 409);
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"stop\"}").status == 200); CHECK(wait([&] { return r.pr.state().job == Job::Idle; })); CHECK(!r.mar.open_); CHECK(wait([&] { return has(call(a2, "GET", "/api/history").body, "手動停止"); }));
    CHECK(wait([&] { return call(a2, "POST", "/api/cmd", "{\"op\":\"temp\",\"nozzle\":200,\"bed\":60}").status == 200; })); CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"temp\",\"nozzle\":300}").status == 409);
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"home\"}").status == 200);
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"start\",\"file\":\"NOPE~1.GCO\"}").status == 409);
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"start\",\"file\":\"a b;M112.gco\"}").status == 409);
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"delete\",\"file\":\"" + sfn + "\"}").status == 200); CHECK(!exists(r.sd + "/鍵帽 25 個.gcode"));
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"estop\"}").status == 200); CHECK(wait([&] { return r.pr.state().halted; }));
    CHECK(call(a2, "POST", "/api/cmd", "{\"op\":\"home\"}").status == 409);
    r.mar.reset_board(); CHECK(wait([&] { return r.pr.state().ready && !r.pr.state().halted && r.pr.state().job == Job::Idle; }));
    // 印表機沒聲音：指令要回報失敗，不能卡住
    r.mar.mute = true; const uint64_t t0 = r.plat.ms(); const Reply q = call(a2, "POST", "/api/cmd", "{\"op\":\"home\"}"); CHECK(q.status == 409 && r.plat.ms() - t0 < 61000); r.mar.mute = false;
    r.pr.disconnected(); CHECK(call(a2, "POST", "/api/upload?name=b.gcode", g).status == 409);
  }
  if (all || !strcmp(argv[2], "2")) {
    cookie.clear(); Rig r("t2", 15); Api &a = *r.api;
    CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle; }));
    CHECK(call(a, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"password1\"}").status == 200);
    auto login = [&](const char *pw) { cookie.clear(); const Reply x = call(a, "POST", "/api/login", std::string("{\"password\":\"") + pw + "\"}"); return x.status == 200 ? x.cookie.substr(0, x.cookie.find(';')) : std::string(); };
    const std::string c1 = login("password1"), c2 = login("password1"); CHECK(!c1.empty() && !c2.empty() && c1 != c2);
    // 改密碼：要舊密碼；其他裝置登出，目前這台保留
    cookie = c1; CHECK(call(a, "POST", "/api/settings", "{\"password\":\"bad\",\"new_password\":\"newpass123\"}").status == 403); CHECK(call(a, "POST", "/api/settings", "{\"new_password\":\"newpass123\"}").status == 403);
    CHECK(call(a, "POST", "/api/settings", "{\"password\":\"password1\",\"new_password\":\"newpass123\"}").status == 200); CHECK(call(a, "GET", "/api/state").status == 200); cookie = c2; CHECK(call(a, "GET", "/api/state").status == 401);
    CHECK(login("password1").empty()); cookie = login("newpass123"); CHECK(!cookie.empty());
    // 設定檢查
    CHECK(call(a, "POST", "/api/settings", "{\"camera\":\"javascript:alert(1)\"}").status == 400); CHECK(call(a, "POST", "/api/settings", "{\"ssid\":\"other\"}").status == 403); CHECK(call(a, "POST", "/api/settings", "{\"mqtt_port\":0}").status == 400);
    CHECK(call(a, "POST", "/api/settings", "{\"name\":\"<b>x\",\"mqtt_on\":true,\"mqtt_host\":\"10.0.0.2\",\"mqtt_pass\":\"sekret\"}").status == 200); CHECK(!has(call(a, "GET", "/api/settings").body, "sekret"));
    const std::string k0 = r.app->settings().api_key; CHECK(call(a, "POST", "/api/settings", "{\"new_api_key\":true}").status == 200); CHECK(r.app->settings().api_key != k0 && r.app->settings().api_key.size() == 32);
    // 更新檔檢查
    CHECK(call(a, "POST", "/api/ota", std::string(200000, 'x')).status == 400); CHECK(r.plat.restarts == 1); CHECK(call(a, "POST", "/api/ota", "\xE9" + std::string(200000, 'x')).status == 200); CHECK(r.plat.restarts == 2);
    CHECK(has(call(a, "POST", "/api/upload?name=b.gcode", g).body, "重新啟動")); CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"home\"}").status == 409); r.app->maint_end();      // 更新完成到重開之間不能再開始傳檔
    // 只有註解的檔案：看得到零件，但明確說明不能停止
    { std::string c = "G90\nM83\n"; for (int l = 0; l < 3000; l++) c += "; printing object A.stl id:0 copy 0\nG1 X10 Y10\nG1 X20 Y10 E1\n; stop printing object\n";
      CHECK(call(a, "POST", "/api/upload?name=cmt.gcode&print=1", c).status == 200); { std::string t; read_file(r.sd + "/cmt.gcode", t, 1 << 24); CHECK(t == c); }
      CHECK(wait([&] { return r.app->job().meta != nullptr; })); CHECK(has(call(a, "GET", "/api/job/meta").body, "\"comments\":true")); CHECK(has(call(a, "POST", "/api/cmd", "{\"op\":\"object\",\"index\":0}").body, "物件排除")); CHECK(r.mar.canceled == 0);
      CHECK(call(a, "POST", "/api/stop").status == 200); CHECK(wait([&] { return r.pr.state().job == Job::Idle; })); r.mar.starts = 0; }
    const std::string g2 = [] { std::string s = "G90\nM83\nM104 S200\n"; for (int l = 0; l < 400; l++) { s += ";LAYER_CHANGE\n;Z:" + std::to_string(l * .2 + .2) + "\nG1 Z" + std::to_string(l * .2 + .2) + "\n"; for (int o = 0; o < 3; o++) { const std::string n = "M486 S" + std::to_string(o) + "\nM486 A盒子 " + std::to_string(o) + ".stl\n"; s += n + "G1 E-1\nG1 X" + std::to_string(10 + o * 30) + " Y10\nG1 E1\n"; for (int q = 0; q < 40; q++) s += "G1 X" + std::to_string(10 + o * 30 + q % 20) + " Y" + std::to_string(10 + q) + " E.1\n"; s += "M486 S-1\n"; } } return s; }();
    CHECK(call(a, "POST", "/api/upload?name=box.gcode&print=1", g2).status == 200); CHECK(wait([&] { auto j = r.app->job(); return j.meta && j.meta->objects.size() == 3; })); CHECK(r.app->job().meta->objects[1].name == "盒子 1");
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"object\",\"index\":1}").status == 200); usleep(100000); const long e1 = r.mar.ext(1);
    // USB 線鬆脫再插回：印表機照印，取消紀錄保留
    r.pr.disconnected(); CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"pause\"}").status == 409); CHECK(r.mar.printing()); usleep(300000); r.pr.connected();
    CHECK(wait([&] { auto j = r.app->job(); return r.pr.state().job == Job::Printing && j.meta && j.cancelled == 2; }));
    // 從印表機螢幕暫停
    r.mar.panel_pause(); CHECK(wait([&] { return r.pr.state().job == Job::Paused; })); CHECK(call(a, "POST", "/api/upload?name=b.gcode", g2).status == 409); CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"resume\"}").status == 200);
    CHECK(r.mar.printing());
    // 暫停中：一般指令要明確拒絕；停止零件先記下，繼續後生效；久停後要重新加熱
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"pause\"}").status == 200); CHECK(wait([&] { return r.pr.state().parked; }));
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"speed\",\"value\":90}").status == 409); r.mar.heat_timeout = 100;
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"object\",\"index\":0,\"cancel\":true}").status == 200); CHECK(r.mar.canceled == 2); CHECK(wait([&] { return r.pr.state().step == 'h'; }));
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"resume\"}").status == 200); CHECK(wait([&] { return r.mar.printing() && r.mar.canceled == 3; })); CHECK(r.mar.reheat_seen);
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"object\",\"index\":0,\"cancel\":false}").status == 200); CHECK(r.mar.canceled == 2); CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"speed\",\"value\":90}").status == 200);
    // 暫停後馬上按繼續（停車還沒完成）
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"pause\"}").status == 200); CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"resume\"}").status == 200); CHECK(wait([&] { return r.mar.printing() && r.pr.state().job == Job::Printing; }));
    r.mar.rate_ = 200; CHECK(wait([&] { return !r.mar.printing() && r.pr.state().job == Job::Idle; }, 30000)); CHECK(r.mar.ext(1) == e1); CHECK(r.mar.ext(2) > e1); CHECK(r.mar.m22_while_open == 0);
    CHECK(wait([&] { const std::string z = call(a, "GET", "/api/history").body; return has(z, "\"ok\":true") && has(z, "\"cancelled\":1"); }));
    // 兩個上傳同時來：只能有一個成功開始
    std::atomic<int> okc{0}; std::thread th[3]; const std::string ck = cookie; for (int i = 0; i < 3; i++) th[i] = std::thread([&, i] { FakeReq q; q.method = "POST"; q.path = "/api/upload"; q.query = "print=1&name=c" + std::to_string(i) + ".gcode"; q.h["Cookie"] = ck; q.h["X-XLB"] = "1"; q.body = g2; q.length = g2.size(); if (a.handle(q).status == 200) okc++; }); for (auto &t : th) t.join(); CHECK(okc == 1); CHECK(r.mar.starts == 2 && !r.mar.released());
    // 暫停中按停止
    r.mar.rate_ = 5; CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"pause\"}").status == 200); CHECK(wait([&] { return r.pr.state().parked; }));
    CHECK(call(a, "POST", "/api/cmd", "{\"op\":\"stop\"}").status == 200); CHECK(wait([&] { return r.pr.state().job == Job::Idle; })); CHECK(!r.mar.open_);
    CHECK(wait([&] { return call(a, "POST", "/api/cmd", "{\"op\":\"home\"}").status == 200; }));
  }
  if (all || !strcmp(argv[2], "3")) {        // 換線、斷料、PID、Z 校正、四角調平、參數、斷電續印
    cookie.clear(); Rig r("t3", 5); Api &a = *r.api;
    CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle; }));
    CHECK(call(a, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"password1\"}").status == 200);
    { const Reply x = call(a, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = x.cookie.substr(0, x.cookie.find(';')); }
    auto op = [&](const std::string &j) { const std::string q = has(j, "fil_answer") && !has(j, "prompt") ? fmtf(",\"prompt\":%d", r.pr.state().prompt) : ""; const Reply x = call(a, "POST", "/api/cmd", "{\"op\":" + j + q + "}"); return x.status == 200; };
    auto say = [&](const std::string &j) { return call(a, "POST", "/api/cmd", "{\"op\":" + j + "}").body; };
    auto fil = [&](Fil f) { return wait([&] { return r.pr.state().fil == f; }); };
    auto st = [&] { return call(a, "GET", "/api/state").body; };
    // 閒置時退料、進料
    CHECK(op("\"fil_unload\",\"temp\":210")); CHECK(fil(Fil::Unload)); CHECK(!op("\"home\"")); CHECK(call(a, "POST", "/api/upload?name=b.gcode", g).status == 409); CHECK(fil(Fil::None));
    CHECK(!op("\"fil_load\",\"temp\":300")); CHECK(op("\"fil_load\",\"temp\":210"));
    CHECK(wait([&] { const Fil f = r.pr.state().fil; return f == Fil::Insert || f == Fil::Ask; })); if (r.pr.state().fil == Fil::Insert) CHECK(op("\"fil_answer\",\"step\":\"insert\""));
    CHECK(fil(Fil::Ask)); CHECK(has(st(), "\"step\":\"ask\"") && has(st(), "\"load\":true"));
    { const int n = r.mar.purges; CHECK(op("\"fil_answer\",\"step\":\"ask\",\"more\":true")); CHECK(!op("\"fil_answer\",\"step\":\"ask\",\"more\":true")); CHECK(wait([&] { return r.mar.purges == n + 1 && r.pr.state().fil == Fil::Ask; })); }
    CHECK(op("\"fil_answer\",\"step\":\"ask\",\"more\":false")); CHECK(fil(Fil::None)); CHECK(wait([&] { return op("\"home\""); })); CHECK(!has(st(), "filament"));
    // 列印中換線
    CHECK(!op("\"fil_change\"")); CHECK(call(a, "POST", "/api/upload?name=a.gcode&print=1", g).status == 200); CHECK(wait([&] { return r.app->job().meta != nullptr; }));
    CHECK(!op("\"fil_load\"")); CHECK(op("\"fil_change\"")); CHECK(fil(Fil::Insert)); CHECK(r.pr.state().job == Job::Paused); CHECK(has(say("\"resume\""), "換線")); CHECK(!op("\"fil_change\""));
    CHECK(!op("\"fil_answer\",\"step\":\"ask\"")); CHECK(op("\"object\",\"index\":2,\"cancel\":true"));
    CHECK(op("\"fil_answer\",\"step\":\"insert\"")); CHECK(fil(Fil::Ask)); CHECK(op("\"fil_answer\",\"step\":\"ask\""));
    CHECK(wait([&] { return r.mar.printing() && r.pr.state().job == Job::Printing; })); CHECK(wait([&] { return r.mar.canceled == 4; })); CHECK(op("\"speed\",\"value\":95")); CHECK(r.pr.state().fil == Fil::None); CHECK(r.mar.starts == 1);
    // 線材用完，久放後噴頭降溫；感測器仍偵測不到
    r.mar.heat_timeout = 1500; r.mar.runout(); CHECK(wait([&] { return r.pr.state().runout; })); CHECK(fil(Fil::Insert)); CHECK(has(st(), "\"runout\":true")); CHECK(fil(Fil::Heat)); CHECK(op("\"fil_answer\",\"step\":\"heat\"")); CHECK(fil(Fil::Insert));
    CHECK(op("\"fil_answer\",\"step\":\"insert\"")); CHECK(fil(Fil::Ask)); CHECK(wait([&] { return has(st(), "\"empty\":true"); })); CHECK(op("\"fil_answer\",\"step\":\"ask\"")); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); CHECK(has(call(a, "GET", "/api/tune").body, "\"runout\":false")); r.mar.heat_timeout = 45000;
    // 一半在網頁、一半在印表機螢幕上按
    CHECK(op("\"fil_change\"")); CHECK(fil(Fil::Insert)); usleep(700000); r.mar.panel_ok(); CHECK(fil(Fil::Ask)); r.mar.panel_ok(); CHECK(wait([&] { return r.pr.state().job == Job::Printing && r.pr.state().fil == Fil::None; }));
    // 換線途中 ESP32 斷線再接回：印表機會再報一次目前的步驟
    CHECK(op("\"fil_change\"")); CHECK(fil(Fil::Insert)); r.pr.disconnected(); CHECK(r.pr.state().fil == Fil::None); r.pr.connected(); CHECK(fil(Fil::Insert)); CHECK(!op("\"resume\"")); CHECK(op("\"fil_answer\",\"step\":\"insert\"")); CHECK(fil(Fil::Ask)); CHECK(op("\"fil_answer\",\"step\":\"ask\"")); CHECK(wait([&] { return r.pr.state().job == Job::Printing; }));
    // 檔案裡寫的換線，做完的那一行沒收到：不能一直以為還在換線
    // 詢問時線材剛好用完，問題變成「關閉斷料偵測」：舊畫面的「繼續」不能算數
    r.mar.panel_cmd("M412 S1"); CHECK(op("\"fil_change\"")); CHECK(fil(Fil::Insert)); CHECK(op("\"fil_answer\",\"step\":\"insert\"")); CHECK(fil(Fil::Ask)); { const int old = r.pr.state().prompt, n = r.mar.disabled_by_answer; r.mar.run_out_quietly(); CHECK(wait([&] { return r.pr.state().prompt != old; })); CHECK(!op(fmtf("\"fil_answer\",\"step\":\"ask\",\"prompt\":%d", old))); CHECK(!op("\"fil_answer\",\"step\":\"ask\",\"prompt\":0")); usleep(100000); CHECK(r.mar.disabled_by_answer == n && r.pr.state().fil == Fil::Ask); r.mar.filament_in(); CHECK(wait([&] { return !r.pr.state().runout_open; })); }
    r.mar.lose_end = true; CHECK(op("\"fil_answer\",\"step\":\"ask\"")); CHECK(wait([&] { return r.mar.printing(); })); CHECK(wait([&] { return r.pr.state().job == Job::Printing && !r.pr.state().parked; }, 14000)); CHECK(op("\"speed\",\"value\":100"));
    // 問題編號是 8 位元，繞一圈會跳過 0
    r.mar.set_prompt(0x3FFF); CHECK(op("\"pause\"")); CHECK(wait([&] { return r.pr.state().prompt == 1; })); CHECK(op("\"resume\"")); CHECK(wait([&] { return r.pr.state().job == Job::Printing; }));
    // 選單上按停止：不能卡住，也不能再印
    CHECK(op("\"fil_change\"")); CHECK(fil(Fil::Insert)); CHECK(op("\"fil_answer\",\"step\":\"insert\"")); CHECK(fil(Fil::Ask)); CHECK(op("\"stop\"")); CHECK(wait([&] { return r.pr.state().job == Job::Idle; })); CHECK(!r.mar.open_); CHECK(r.pr.state().fil == Fil::None);
    CHECK(wait([&] { return op("\"temp\",\"nozzle\":0"); }));
    // PID
    CHECK(wait([&] { return r.pr.state().nozzle < 60; }, 30000)); CHECK(!op("\"pid\",\"temp\":300")); CHECK(op("\"pid\",\"temp\":210")); CHECK(!op("\"home\"")); CHECK(!op("\"gcode\",\"line\":\"M105\"")); CHECK(wait([&] { return r.pr.state().pid.cycle == 2; }));
    CHECK(wait([&] { return r.pr.state().pid.st == PidRun::Done; }, 15000)); CHECK(std::fabs(r.pr.state().pid.p - 51.53) < .01 && r.pr.state().pid.cycle == 5); CHECK(wait([&] { return op("\"save\""); }));
    CHECK(wait([&] { return op("\"pid\",\"temp\":210"); }, 20000)); CHECK(wait([&] { return r.pr.state().pid.cycle == 1; })); r.mar.pid_end_partial = true; CHECK(op("\"pid_cancel\"")); CHECK(op("\"pid_cancel\"")); CHECK(wait([&] { return has(st(), "已取消"); })); CHECK(wait([&] { return op("\"motors_off\""); }));
    r.mar.pid_fail = true; CHECK(wait([&] { return op("\"pid\",\"temp\":210"); }, 20000)); CHECK(wait([&] { return has(st(), "超過時間"); })); CHECK(op("\"pid_clear\"")); CHECK(!has(st(), "\"pid\""));
    // 參數
    CHECK(wait([&] { return has(call(a, "GET", "/api/tune").body, "\"k\":0.050"); })); { const std::string t = call(a, "GET", "/api/tune").body; CHECK(has(t, "\"fx\":40.000") && has(t, "\"dy\":0.150") && has(t, "\"plr\":false") && has(t, "\"z_offset\":0.000")); }
    CHECK(op("\"tune\",\"k\":0.08,\"fy\":55.5,\"plr\":true")); CHECK(r.mar.saved("k") == 0.08 && r.mar.saved("fy") == 55.5 && r.mar.saved("fx") == 40 && r.mar.saved("plr") == 1);
    CHECK(!op("\"tune\",\"k\":9")); CHECK(!op("\"tune\",\"k\":\"1\"")); CHECK(!op("\"tune\",\"fx\":3")); CHECK(!op("\"tune\"")); CHECK(!op("\"tune\",\"plr\":1")); CHECK(r.mar.saved("k") == 0.08);
    // 紙片校正：感測器觸發時噴頭離床 1.2 mm，正確偏移永遠是 -1.20，和原本的值無關，重做一次也一樣
    CHECK(!op("\"zcal_move\",\"mm\":-0.1"));
    const double contact = r.mar.bed_at;         // 夾住紙的實際高度
    auto down = [&](const char *kind) { for (int i = 0; i < 400; i++) { const double left = r.mar.get("Z") - contact; if (left < 0.005) break; if (left > 1.0 && op(std::string("\"") + kind + "_move\",\"mm\":-1")) continue; if (!op(std::string("\"") + kind + "_move\",\"mm\":" + (left > 0.0999 ? "-0.1" : left > 0.0199 ? "-0.02" : "-0.01"))) return false; } return std::fabs(r.mar.get("Z") - contact) < 0.006; };
    for (int round = 0; round < 3; round++) {
      if (round == 1) { CHECK(!op("\"tune\",\"z_offset\":-2.5")); CHECK(!op("\"gcode\",\"line\":\"M851 Z-2.5\"")); }        // 只改偏移會和九點資料對不上
      if (round == 2) { r.mar.panel_cmd("M851 Z-2.5"); }
      CHECK(op("\"zcal_start\"")); CHECK(has(st(), "\"mode\":\"zcal\"")); CHECK(r.mar.get("lev") == 0 && r.mar.get("timeout") == 0); CHECK(!op("\"jog\",\"axis\":\"Z\",\"mm\":-10")); CHECK(!op("\"tram_go\",\"at\":\"lf\"")); CHECK(!op("\"zcal_save\",\"clear\":true")); CHECK(r.mar.get("Z") > r.mar.bed_at + r.mar.gap);
      CHECK(!op("\"zcal_move\",\"mm\":-5")); CHECK(call(a, "POST", "/api/upload?name=b.gcode", g).status == 409);
      CHECK(down("zcal")); CHECK(!op("\"zcal_move\",\"mm\":-1")); CHECK(has(say("\"zcal_save\""), "紙拿開"));
      const int hm = r.mar.homes; CHECK(op("\"zcal_save\",\"clear\":true")); CHECK(r.mar.homes == hm + 1);
      CHECK(std::fabs(r.mar.saved("z") + 1.20) < 0.011); CHECK(std::fabs(r.mar.saved("mesh_z") + 1.20) < 0.011);      // 調平資料也是用新的偏移重量的
      CHECK(r.mar.saved("lev") == 1 && r.mar.get("lev") == 1 && r.mar.get("timeout") == 120); CHECK(!has(st(), "\"bed\":{")); CHECK(!r.mar.cal());
    }
    // 重新調平失敗：不能存檔，回到原本的偏移
    { const double keep = r.mar.saved("z"); CHECK(op("\"zcal_start\"")); CHECK(op("\"zcal_move\",\"mm\":-1")); CHECK(down("zcal")); CHECK(op("\"zcal_move\",\"mm\":0.1")); r.mar.g29_fail = true; CHECK(!op("\"zcal_save\",\"clear\":true")); r.mar.g29_fail = false; CHECK(r.mar.saved("z") == keep && std::fabs(r.mar.get("z") - keep) < 0.006 && r.mar.saved("mesh_z") == r.mar.get("mesh_z") && r.mar.saved("lev") == 1); CHECK(!has(st(), "\"bed\":{")); CHECK(wait([&] { return r.mar.get("lev") == 1; })); }
    // 四角調平：換位置只到 2 mm，之後一步一步降，不能低於量到的床面
    CHECK(op("\"tram_start\"")); CHECK(op("\"tram_go\",\"at\":\"r\"")); CHECK(r.mar.get("Z") >= r.mar.bed_at + 1.99); CHECK(!op("\"tram_go\",\"at\":\"zz\"")); CHECK(down("tram")); CHECK(!op("\"tram_move\",\"mm\":-0.1")); CHECK(r.mar.get("Z") > r.mar.bed_at - 0.02);
    CHECK(op("\"tram_go\",\"at\":\"c\"")); CHECK(op("\"tram_end\"")); CHECK(r.mar.get("Z") > 9 && r.mar.get("lev") == 1);
    // 原本就沒開調平：結束後仍是關的，但馬達逾時要恢復
    CHECK(op("\"gcode\",\"line\":\"M420 S0\"")); CHECK(op("\"tram_start\"")); CHECK(op("\"tram_end\"")); CHECK(r.mar.get("lev") == 0 && r.mar.get("timeout") == 120); CHECK(op("\"gcode\",\"line\":\"M420 S1\""));
    // 途中斷線：校正作廢，不能接著動；補償要開回來
    CHECK(op("\"tram_start\"")); CHECK(r.mar.get("lev") == 0); r.pr.disconnected(); r.pr.connected(); CHECK(!op("\"tram_move\",\"mm\":-0.1")); CHECK(wait([&] { return r.mar.get("lev") == 1 && !r.mar.cal(); }));
    // 校正途中有人動了螢幕：移動、歸零、放鬆馬達都要讓校正作廢，不能用舊高度往下走
    CHECK(wait([&] { return op("\"zcal_start\""); })); r.mar.panel_move(-3); CHECK(!r.mar.cal() && r.mar.get("lev") == 1 && r.mar.get("timeout") == 120); { const double z = r.mar.get("Z"); CHECK(has(say("\"zcal_move\",\"mm\":-1"), "中斷")); CHECK(r.mar.get("Z") == z && r.mar.get("lev") == 1); }
    for (const char *x : {"G28", "M84"}) { CHECK(wait([&] { return op("\"tram_start\""); })); r.mar.panel_cmd(x); const double z = r.mar.get("Z"); CHECK(!op("\"tram_move\",\"mm\":-0.1")); CHECK(r.mar.get("Z") == z && r.mar.get("lev") == 1 && !r.mar.cal()); }
    CHECK(wait([&] { return op("\"home\""); }));
    // 舊畫面：上一次校正的按鈕、移動之前開的儲存視窗，都不能動到現在這一次
    CHECK(wait([&] { return op("\"zcal_start\""); })); { const std::string old = "\"zcal_move\",\"mm\":-1,\"gen\":" + std::to_string(r.pr.state().cal); CHECK(op("\"zcal_end\"")); CHECK(wait([&] { return op("\"zcal_start\""); })); double z = r.mar.get("Z"); CHECK(!op(old)); CHECK(r.mar.get("Z") == z);
      const size_t p = st().find("\"rev\":"); const std::string rev = std::to_string(atoi(st().c_str() + p + 6)); CHECK(rev.size() > 3); CHECK(op("\"zcal_move\",\"mm\":-1")); z = r.mar.get("Z"); CHECK(!op("\"zcal_move\",\"mm\":-1,\"rev\":" + rev)); CHECK(!op("\"zcal_save\",\"clear\":true,\"rev\":" + rev)); CHECK(r.mar.get("Z") == z);
      // 讀參數不能打斷校正
      call(a, "GET", "/api/tune"); CHECK(r.mar.cal());
      // 板子斷線再接回：調平要開回來，但不能自己移動噴頭
      r.pr.disconnected(); r.pr.connected(); CHECK(wait([&] { return !r.mar.cal(); }, 20000)); CHECK(r.mar.get("Z") == z && r.mar.get("lev") == 1); }
    // 印表機存檔失敗要說出來，並換回原本的設定
    { const double keep = r.mar.saved("z"); CHECK(wait([&] { return op("\"zcal_start\""); })); CHECK(down("zcal")); r.mar.store_fail = true; CHECK(has(say("\"zcal_save\",\"clear\":true"), "存檔失敗")); CHECK(!op("\"save\"")); r.mar.store_fail = false; CHECK(r.mar.saved("z") == keep && r.mar.get("z") == keep && r.mar.get("lev") == 1); }
    // 感測器量不到、放著不管：印表機自己恢復調平，板子跟著結束
    r.mar.probe_fail = true; CHECK(has(say("\"zcal_start\""), "感測器")); r.mar.probe_fail = false; CHECK(r.mar.get("lev") == 1 && r.mar.get("timeout") == 120);
    CHECK(wait([&] { return op("\"zcal_start\""); })); r.mar.cal_timeout = 500; CHECK(wait([&] { return r.mar.get("lev") == 1; })); CHECK(wait([&] { return !has(st(), "\"bed\":{"); })); r.mar.cal_timeout = 900000;
    // 放鬆馬達後，最後一次歸零的座標不能再用來移動
    CHECK(wait([&] { return op("\"home\""); })); CHECK(op("\"jog\",\"axis\":\"Z\",\"mm\":15")); r.mar.panel_cmd("M84"); CHECK(!op("\"jog\",\"axis\":\"Z\",\"mm\":-10")); CHECK(op("\"home\""));
    // 第二組線性擠出使用中：讀到的與寫入的都是使用中的那組
    CHECK(op("\"gcode\",\"line\":\"M900 S1\"")); CHECK(has(call(a, "GET", "/api/tune").body, "\"k\":0.000")); CHECK(op("\"tune\",\"k\":0.03,\"runout\":null,\"fx\":null")); CHECK(r.mar.saved("L") == 0.03 && r.mar.saved("k") == 0.08); CHECK(op("\"gcode\",\"line\":\"M900 S0\""));
    // 斷電續印
    CHECK(!op("\"plr_resume\"")); r.mar.set_plr(true); CHECK(wait([&] { return has(st(), "\"plr\":true"); }));
    r.mar.clear_trace(); CHECK(has(call(a, "POST", "/api/upload?name=a.gcode", g).body, "斷電")); CHECK(!op("\"home\"")); for (auto &x : r.mar.trace()) CHECK(!has(x, " M22"));      // 還沒決定前，不能換掉那個檔案
    // 加熱期間就要顯示正在恢復，而且停得下來
    // 檔案換過：不能假裝正在恢復，但要能放棄
    r.mar.plr_changed = true; CHECK(has(say("\"plr_resume\""), "只能放棄")); r.mar.plr_changed = false; CHECK(wait([&] { return has(st(), "\"plr\":true"); }));
    r.mar.recover_ms = 30000; CHECK(op("\"plr_resume\"")); CHECK(wait([&] { return has(st(), "\"recover\":true"); }, 1000)); CHECK(r.mar.recovering());
    // 加熱途中板子重開：重新連上後仍要知道正在恢復，也停得下來；停止後調平要開回來
    r.pr.disconnected(); r.pr.connected(); CHECK(wait([&] { return has(st(), "\"recover\":true") && r.pr.state().job_id; }, 3000)); CHECK(r.mar.get("lev") == 0); CHECK(call(a, "POST", "/api/stop?job=" + std::to_string(r.pr.state().job_id)).status == 200); CHECK(wait([&] { return !r.mar.recovering(); }, 1000)); CHECK(wait([&] { return !has(st(), "\"recover\"") && r.pr.state().job == Job::Idle; })); CHECK(!r.mar.printing() && r.mar.get("lev") == 1); r.mar.recover_ms = 3000; r.mar.set_plr(true); CHECK(wait([&] { return has(st(), "\"plr\":true"); }));
    CHECK(op("\"plr_resume\"")); CHECK(wait([&] { return r.mar.get("plr_resumed") == 1; })); CHECK(!op("\"home\"")); CHECK(wait([&] { return !has(st(), "\"plr\":true") && r.pr.state().job == Job::Printing; }, 15000));
  }
  if (all || !strcmp(argv[2], "4")) {        // 審查發現的問題，逐項防止再發生
    { // 只認編號：多出來的 ok、逾時指令的遲到回覆、別人的回覆，都不能算到目前的指令頭上
      std::vector<std::string> tx; std::mutex tm; std::atomic<int> framed{0}; std::atomic<bool> drop{false}; std::atomic<uint64_t> clk{1000}; Printer p([&](const char *d, size_t n) { if (drop) return false; std::lock_guard<std::mutex> l(tm); std::string s(d, n - 1); if (s[0] == 0x18) { framed++; s.erase(0, s[1] == '\n' ? 2 : 1); } tx.push_back(s); return true; }, [&] { return clk.load(); });
      auto rx = [&](const std::string &s) { const std::string x = s + "\n"; p.rx(x.data(), x.size()); }; auto last = [&] { std::lock_guard<std::mutex> l(tm); return tx.empty() ? std::string() : tx.back(); };
      auto num = [&](const std::string &c, char k) { const size_t q = c.find(std::string(" ") + k); return q == std::string::npos ? std::string("?") : std::to_string(strtoul(c.c_str() + q + 2, nullptr, 10)); };
      std::string mode = "idle", job = "77";
      auto status = [&](const std::string &id) { rx("XLB t=" + id + " v=2 st=" + mode + " job=" + job + " mask=0 homed=1 sd=1 mnt=1 plr=0 lev=1 cal=0 z=5"); rx("ok"); };
      // 替背景查詢回答，直到出現要找的指令
      auto until = [&](const char *want) { for (int i = 0; i < 60; i++) { p.step(); const std::string w = last(); if (has(w, want)) return w; if (starts_with(w, "M7999")) status(num(w, 'T')); else { rx("XLB run r=" + num(w, 'R')); rx("XLB done r=" + num(w, 'R')); rx("ok"); } usleep(3000); } return std::string(); };
      p.seed(4000000000u); p.connected(); p.step(); CHECK(last() == "M7999 T4000000001" && framed == 1); CHECK(p.emergency() && last() == "M112" && framed == 2); p.seed(4000000000u); p.connected(); p.step(); CHECK(last() == "M7999 T4000000001"); clk += 9000; p.step(); clk += 60000; p.step(); p.step(); const std::string t = last(); CHECK(t != "M7999 T4000000001" && starts_with(t, "M7999 T"));
      rx("ok"); status("4000000001"); CHECK(!p.state().ready); status(num(t, 'T')); CHECK(p.state().ready && p.state().link == Link::Ok); { const int f = framed; until("M7993 R"); CHECK(framed == f); } CHECK(!has(until("M221"), "?")); rx("XLB run r=" + num(last(), 'R')); rx("XLB done r=" + num(last(), 'R'));
      CmdResult res; std::atomic<bool> fin{false}; auto go = [&](std::function<CmdResult()> f) { fin = false; return std::thread([&, f] { res = f(); fin = true; }); };
      { std::thread h = go([&] { return p.cmd("M400", 5000); }); usleep(20000); const std::string c = until("M400"), id = num(c, 'R'); CHECK(starts_with(c, "M7993 R")); rx("ok"); rx("ok T:20.0 /0.0 B:20.0 /0.0 @:0 B@:0"); rx("XLB done r=" + std::to_string(strtoul(id.c_str(), nullptr, 10) - 1)); rx("XLB run r=" + id); rx("ok"); usleep(50000); CHECK(!fin); rx("XLB done r=" + id); h.join(); CHECK(res.ok()); }
      { std::thread h = go([&] { return p.idle_cmd("G28", 5000); }); usleep(20000); const std::string id = num(until("G28"), 'R'); rx("XLB run r=" + id); rx("XLB done r=1"); rx("ok"); usleep(50000); CHECK(!fin); rx("XLB refused r=1 job"); usleep(20000); CHECK(!fin); rx("XLB refused r=" + id + " job"); h.join(); CHECK(res.status == CmdStatus::Refused && res.refused == "job"); }
      // PID 取消後「完成」那一行黏在別的文字後面：不管溫度回報多頻繁，都要在時間內放手，而且取消綁定這一次校正，沒送到會再送
      { p.pid_begin(210, 5); std::thread h = go([&] { return p.start_idle("M303 E0 S210 C5"); }); usleep(20000); const std::string id = num(until("M303"), 'R'); rx("XLB run r=" + id); h.join(); CHECK(res.ok()); const std::string cancel = "M108 R" + id; drop = true; CHECK(!p.pid_abort()); drop = false; { std::lock_guard<std::mutex> l(tm); tx.push_back("-"); } const int f = framed; clk += 2100; p.step(); CHECK(last() == cancel && framed == f + 1); CHECK(p.pid_abort() && last() == cancel && framed == f + 1);
        rx(" bias: 100 d: 100 min: 200 max: 215XLB done r=" + id); for (int i = 0; i < 12 && p.state().pid.st == PidRun::Running; i++) { clk += 2000; rx(" T:23.0 /0.0 B:22.0 /0.0 @:0 B@:0"); rx("Not SD printing"); p.step(); } CHECK(p.state().pid.st == PidRun::Failed && has(p.state().pid.why, "不確定")); CHECK(starts_with(last(), "M7999 T")); status(num(last(), 'T')); p.pid_begin(0, 0); }
      // 開始執行才算成功；一直沒開始就說還不確定
      { std::thread h = go([&] { return p.start_idle("M701"); }); usleep(20000); until("M701"); rx("ok"); clk += 9000; h.join(); CHECK(res.status == CmdStatus::Pending); rx("XLB done r=" + num(last(), 'R')); }
      { std::thread h = go([&] { return p.start_idle("M702"); }); usleep(20000); const std::string id = num(until("M702"), 'R'); rx("XLB run r=" + id); h.join(); CHECK(res.ok()); rx("XLB done r=" + id); }
      // 停止帶著編號；看不懂的步驟不能猜；回答綁定畫面上的那一題
      mode = "print"; clk += 6000; until("M7999"); status(num(last(), 'T')); CHECK(p.state().job == Job::Printing); CHECK(!p.stop_print(76));
      rx("XLB pause step=112 chg=0 id=7 out=0 run=0 act=2 job=77 mask=0"); CHECK(p.state().step == 0 && p.state().job == Job::Printing);
      rx("XLB pause step=a chg=1 id=8 out=0 run=0 act=2 job=77 mask=0"); CHECK(p.state().fil == Fil::Ask); rx("XLB pause step=a chg=1 id=9 out=1 run=0 act=2 job=77 mask=0"); { const std::string was = last(); CHECK(p.filament_answer(Fil::Ask, false, 8, p.state().ask) == CmdStatus::NotSent && last() == was); CHECK(p.filament_answer(Fil::Ask, false, 9, p.state().ask) == CmdStatus::Ok && last() == "M876 S1 P9"); }
      { // 印表機的問題編號用完一輪又回到同一個：舊畫面的回答不能算數。插線材時感測器跳動不算換題
        auto q = [&](int id, char st, int out) { rx(fmtf("XLB pause step=%c chg=1 id=%d out=%d run=1 act=2 job=77 mask=0", st, id, out)); };
        q(10, 'i', 1); const uint32_t i0 = p.state().ask; q(10, 'i', 0); q(10, 'i', 1); CHECK(i0 && p.state().ask == i0);
        q(11, 'a', 0); const uint32_t old = p.state().ask; CHECK(old != i0); q(11, 'a', 0); CHECK(p.state().ask == old); for (int n = 1; n <= 16383; n++) q(1 + (10 + n) % 16383, 'a', 1);
        CHECK(p.state().prompt == 11 && p.state().ask != old); const std::string was = last(); CHECK(p.filament_answer(Fil::Ask, false, 11, old) == CmdStatus::NotSent && last() == was);
        // 兩次線材用完之間隔得很短也分得出來；斷線重接是同一次
        const uint32_t n0 = p.state().runouts; q(12, 'i', 1); CHECK(p.state().runouts == n0); rx("XLB pause step=-"); q(13, 'i', 1); CHECK(p.state().runouts == n0 + 1);
        p.disconnected(); p.connected(); q(13, 'i', 1); CHECK(p.state().runouts == n0 + 1);
        rx("XLB pause step=a chg=1 id=9 out=1 run=0 act=2 job=77 mask=0"); const int fr = framed; CHECK(p.filament_answer(Fil::Ask, false, 9, p.state().ask) == CmdStatus::Ok && last() == "M876 S1 P9" && framed == fr + 1); }
      // 印表機已經繼續印，但結束的那一行沒收到
      CHECK(p.state().parked); clk += 11000; p.step(); CHECK(!p.state().parked); until("M7999"); status(num(last(), 'T')); CHECK(p.state().job == Job::Printing);
      CHECK(p.stop_print(77) && last() == "M524 J77");
      // 斷電續印：主動通知立刻生效，不必等查詢
      mode = "idle"; until("M7999"); status(num(last(), 'T')); CHECK(p.state().job == Job::Idle); rx("XLB plr=resume job=78"); CHECK(p.state().recover && p.state().job_id == 78); CHECK(p.stop_print(78) && last() == "M524 J78"); rx("XLB plr=end job=78"); CHECK(!p.state().recover);
      // 恢復途中才接上：還不知道編號時不送沒有編號的停止，聽到重複通知後就能停
      p.disconnected(); p.connected(); p.step(); rx("echo:busy: processing"); CHECK(!p.stop_print(0)); rx("XLB plr=resume job=79"); CHECK(p.state().recover && p.state().job_id == 79); CHECK(p.stop_print(0) && last() == "M524 J79");
      // 印表機在我們送出任何東西之前就先開口：第一次送出仍然要先丟掉殘留的半行；沒送成功的下一次也一樣
      for (const char *first : {"XLB plr=resume job=80", "XLB pause step=p chg=0 id=5 out=0 run=0 act=2 job=80 mask=0"}) for (bool fail : {false, true}) {
        p.disconnected(); p.connected(); rx(first); CHECK(p.state().link == Link::Ok); int f = framed; if (fail) { drop = true; p.stop_print(80); drop = false; rx(first); CHECK(framed == f); }
        CHECK(p.stop_print(80) && last() == "M524 J80" && framed == f + 1); f = framed; clk += 21000; rx(first); CHECK(p.stop_print(80) && framed == f);
      }
      p.disconnected(); p.connected(); rx("XLB pause step=p chg=0 id=5 out=0 run=0 act=2 job=80 mask=0"); rx("XLB pause step=-"); { const int f = framed; p.step(); CHECK(starts_with(last(), "M7999 T") && framed == f + 1); drop = true; clk += 40000; p.step(); clk += 3000; p.step(); drop = false; p.step(); p.step(); }
    }
    cookie.clear(); Rig r("t4", 15); Api &a = *r.api;
    CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle; })); CHECK(call(a, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"password1\"}").status == 200);
    auto login = [&] { cookie.clear(); const Reply x = call(*r.api, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = x.cookie.substr(0, x.cookie.find(';')); };
    auto op = [&](const std::string &j) { return call(*r.api, "POST", "/api/cmd", "{\"op\":" + j + "}").status == 200; };
    auto up = [&](const char *n, const std::string &d, bool pr = false) { return call(*r.api, "POST", std::string("/api/upload?name=") + n + (pr ? "&print=1" : ""), d); };
    auto sent = [&](const char *x) { for (auto &c : r.mar.trace()) if (has(c, x)) return true; return false; };
    auto idle = [&] { return wait([&] { return r.pr.state().job == Job::Idle && !r.app->job().active; }); };
    login(); CHECK(!Api::is_slow("POST", "/api/stop") && !Api::is_slow("POST", "/api/estop") && Api::is_slow("GET", "/api/tune"));
    // 1：ESP32 不在時，同一個檔案停掉又重印；暫停中還沒送出的變更也不能帶過去
    CHECK(up("a.gcode", g, true).status == 200); CHECK(wait([&] { return r.app->job().meta != nullptr; })); CHECK(op("\"object\",\"index\":2")); CHECK(r.mar.canceled == 4); CHECK(op("\"pause\"")); CHECK(op("\"object\",\"index\":4")); CHECK(wait([&] { return exists(r.fs + "/job.json"); })); const uint32_t oldjob = r.pr.state().job_id;
    r.reboot_esp([&] { r.mar.input("M524\n", 5); usleep(100000); CHECK(r.mar.panel_start("a.gcode")); r.mar.clear_trace(); usleep(300000); }); login();
    CHECK(wait([&] { return r.app->job().meta != nullptr; })); usleep(1500000); CHECK(r.app->job().cancelled == 0 && r.mar.canceled == 0); CHECK(!sent("M486"));
    // 舊畫面或舊的 HA 指令指的是上一次列印：不能動到現在這一次；晚到的 M524 也一樣
    CHECK(call(*r.api, "POST", "/api/stop?job=" + std::to_string(oldjob)).status == 409); for (const char *x : {"pause", "stop"}) CHECK(!op(fmtf("\"%s\",\"job\":%u", x, (unsigned)oldjob))); { const std::string m = fmtf("M524 J%u\n", (unsigned)oldjob); r.mar.input(m.data(), m.size()); } usleep(100000); CHECK(r.mar.printing());
    // 停在確認視窗時列印換了一個：零件、換線、速度都不能套到新的列印；沒說是哪一次也不收
    r.mar.clear_trace(); for (const std::string &j : {std::to_string(oldjob), std::string("0")}) { for (const char *x : {"\"object\",\"index\":2", "\"fil_change\"", "\"speed\",\"value\":90", "\"babystep\",\"z\":0.05", "\"gcode\",\"line\":\"M106 S0\""}) CHECK(!op(std::string(x) + ",\"job\":" + j)); } CHECK(!sent("M486") && !sent("M600") && !sent("M220") && !sent("M290") && r.mar.printing());
    // 同一次列印、只有板子重開：暫停中還沒送出的變更作廢，畫面以印表機為準
    CHECK(op("\"object\",\"index\":1")); CHECK(op("\"pause\"")); CHECK(op("\"object\",\"index\":6")); r.reboot_esp(); login(); CHECK(wait([&] { return r.app->job().meta != nullptr && r.pr.state().step == 'p'; })); CHECK(r.app->job().cancelled == 2); CHECK(op("\"resume\"")); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); usleep(300000); CHECK(r.mar.canceled == 2);
    // 列印中主控台只開放安全的指令
    for (const char *c : {"M1001", "M7998 G28", "M7995 S1 /A", "M410", "M17", "M500", "M42 P1", "M302 S0", "G92 E0", "T0", "M999"}) CHECK(!op(std::string("\"gcode\",\"line\":\"") + c + "\"")); CHECK(op("\"gcode\",\"line\":\"M105\"")); CHECK(op("\"gcode\",\"line\":\"M114\""));
    CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle());
    // 2：校正到一半斷線，有人從螢幕開始列印：不能動補償、逾時或位置，印完才恢復
    CHECK(op("\"tram_start\"")); r.reboot_esp([&] { CHECK(r.mar.get("lev") == 0); CHECK(r.mar.panel_start("a.gcode")); CHECK(r.mar.get("lev") == 1 && r.mar.get("timeout") == 120); r.mar.clear_trace(); }); login(); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); CHECK(!op("\"tram_move\",\"mm\":-0.1")); usleep(1000000);
    CHECK(!sent("M420") && !sent("M84") && !sent("G1") && !sent("M7996") && !sent("M7994")); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(r.mar.get("lev") == 1);
    // 校正到一半板子重開、沒人動印表機：重新連線後替它收尾
    CHECK(wait([&] { return op("\"zcal_start\""); })); r.reboot_esp(); login(); CHECK(wait([&] { return !r.mar.cal() && r.mar.get("lev") == 1; }, 20000));
    // 5b：校正和其他動作同時按下，只能有一個成立
    { std::atomic<int> okc{0}; std::vector<std::thread> v; const std::string f = r.mar.sfn_of("a.gcode"); call(*r.api, "GET", "/api/files?refresh=1"); CHECK(wait([&] { return op("\"home\""); })); for (const std::string &j : {std::string("\"zcal_start\""), "\"start\",\"file\":\"" + f + "\""}) v.emplace_back([&, j] { if (op(j)) okc++; }); for (auto &t : v) t.join(); CHECK(okc == 1); CHECK(r.mar.cal() != r.mar.printing()); if (r.mar.cal()) CHECK(op("\"zcal_end\"")); else { CHECK(op("\"stop\"")); CHECK(idle()); } }
    // 6：螢幕搶先開始列印，網頁還以為閒置：檔案、動作、設定都由印表機擋下
    r.hold = true; while (!r.held) usleep(1000); CHECK(r.mar.panel_start("a.gcode")); r.mar.clear_trace(); const std::string sfn = r.mar.sfn_of("a.gcode");
    { std::atomic<int> okc{0}; std::vector<std::thread> v; for (const std::string &j : {"\"delete\",\"file\":\"" + sfn + "\"", std::string("\"home\""), std::string("\"temp\",\"nozzle\":0,\"bed\":0"), std::string("\"save\"")}) v.emplace_back([&, j] { if (op(j)) okc++; }); usleep(50000); r.hold = false; for (auto &t : v) t.join(); CHECK(okc == 0); }
    CHECK(exists(r.sd + "/a.gcode") && r.mar.printing()); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle());
    // 5：移動要先歸零，Z 不能低於 0
    CHECK(op("\"motors_off\"")); CHECK(!op("\"jog\",\"axis\":\"Z\",\"mm\":-1")); CHECK(op("\"home\"")); CHECK(op("\"jog\",\"axis\":\"Z\",\"mm\":-10")); CHECK(r.mar.get("Z") == 0);
    // 8：沒有完全放開就不能還卡；還卡失敗會自動再試。整段期間不能有兩邊同時持有
    r.port.fail_unmounts = 1; CHECK(up("b.gcode", g, true).status == 409); CHECK(!r.mar.printing()); CHECK(wait([&] { return !r.mar.released(); }, 20000)); CHECK(exists(r.sd + "/b.gcode"));
    r.mar.refuse_m21h = 1; CHECK(up("b.gcode", g).status == 409); CHECK(wait([&] { return !r.mar.released(); }, 20000)); CHECK(!r.port.overlap); CHECK(wait([&] { return op("\"home\""); }));
    // 9：螢幕收回又放開 SD 卡：舊的 USB 連線不能再寫，要重新要一次
    r.mar.panel_release(); CHECK(!r.mar.usb_owned()); { std::string e; CHECK(!r.port.mount(e)); } r.mar.panel_mount(); CHECK(wait([&] { return op("\"home\""); }));
    // 20：取代檔案途中斷電：下次會把舊檔救回來；紀錄跟著卡片走；不認得的備份不動，也不能蓋掉
    const std::string bak = r.sd + "/XLBOLD.BAK", rec = r.sd + "/XLBOLD.TXT"; auto put = [](const std::string &p, const char *d) { std::ofstream f(p, std::ios::binary); f << d; };
    CHECK(!rename((r.sd + "/b.gcode").c_str(), bak.c_str())); put(rec, "b.gcode"); CHECK(up("c.gcode", g).status == 200); CHECK(exists(r.sd + "/b.gcode") && !exists(bak) && !exists(rec));
    CHECK(up("b.gcode", g).status == 200); CHECK(!exists(bak) && !exists(rec));
    put(bak, "old"); put(rec, "b.gcode"); CHECK(up("c.gcode", g).status == 200); CHECK(!exists(bak) && !exists(rec));                              // 新檔已就位：備份收掉
    put(rec, "b.gcode"); CHECK(up("c.gcode", g).status == 200); CHECK(exists(r.sd + "/b.gcode") && !exists(rec));
    put(bak, "unknown"); CHECK(has(up("b.gcode", g).body, "XLBOLD.BAK")); CHECK(exists(r.sd + "/b.gcode")); { std::string t; read_file(bak, t); CHECK(t == "unknown"); } CHECK(up("n.gcode", g).status == 200); CHECK(!unlink(bak.c_str())); CHECK(up("b.gcode", g).status == 200);
    // 21：傳檔途中記憶體不足：要還卡、刪暫存檔、解鎖
    { struct Boom : FakeReq { int n = 0; int read(char *b, size_t k) override { if (++n > 3) throw std::bad_alloc(); return FakeReq::read(b, k); } } q; q.method = "POST"; q.path = "/api/upload"; q.query = "name=d.gcode"; q.h["Cookie"] = cookie; q.h["X-XLB"] = "1"; q.body = g; q.length = g.size(); bool threw = false; try { r.api->handle(q); } catch (const std::bad_alloc &) { threw = true; } CHECK(threw); }
    CHECK(!r.mar.released() && !exists(r.sd + "/XLBUP.TMP") && !r.app->uploading()); CHECK(up("d.gcode", g).status == 200);
    CHECK(!r.port.overlap);
    // 檔案大小和清單不同：不能開始
    CHECK(call(*r.api, "GET", "/api/files?refresh=1").status == 200); { std::ofstream f(r.sd + "/d.gcode", std::ios::app); f << "\n;x\n"; } { const int n = r.mar.starts; CHECK(!op("\"start\",\"file\":\"" + r.mar.sfn_of("d.gcode") + "\"")); CHECK(r.mar.starts == n && !r.mar.printing()); }
    // 舊韌體：看得到狀態、可以停止，其他一律說明要先更新
    CHECK(r.mar.panel_start("a.gcode")); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); CHECK(!op("\"object\",\"index\":1")); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(wait([&] { return !r.mar.printing() && r.pr.state().job == Job::Idle; }));
  }
  if (all || !strcmp(argv[2], "5")) {        // 手機通知、再印一次、累計、SD 卡測試
    cookie.clear(); Rig r("t5", 60); auto login = [&] { cookie.clear(); const Reply x = call(*r.api, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = x.cookie.substr(0, x.cookie.find(';')); return x.status == 200; };
    auto op = [&](const std::string &j) { return call(*r.api, "POST", "/api/cmd", "{\"op\":" + j + "}"); }; auto good = [&](const std::string &j) { return op(j).status == 200; };
    auto idle = [&] { return wait([&] { const PState s = r.pr.state(); return s.ready && s.job == Job::Idle && !r.mar.printing(); }, 60000); };
    auto pushed = [&](const char *x) { r.app->notify_tick(); std::lock_guard<std::mutex> l(r.plat.pm); for (auto &p : r.plat.pushed) if (has(p, x)) return true; return false; };
    auto forget = [&] { std::lock_guard<std::mutex> l(r.plat.pm); r.plat.pushed.clear(); };
    CHECK(idle()); CHECK(call(*r.api, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"password1\"}").status == 200); CHECK(login());
    // 設定：預設關閉；打開時自動產生猜不到的主題；格式不對要擋下
    CHECK(has(call(*r.api, "GET", "/api/settings").body, "\"ntfy_on\":false")); CHECK(call(*r.api, "POST", "/api/notify/test").status == 409);
    CHECK(call(*r.api, "POST", "/api/settings", "{\"ntfy_server\":\"ftp://x\"}").status == 400); CHECK(call(*r.api, "POST", "/api/settings", "{\"ntfy_topic\":\"a/b\"}").status == 400);
    CHECK(call(*r.api, "POST", "/api/settings", "{\"ntfy_on\":true,\"ntfy_server\":\"https://n.example/\"}").status == 200); const std::string tp = r.app->settings().ntfy_topic; CHECK(tp.size() == 22 && starts_with(tp, "ferry-")); CHECK(r.app->settings().ntfy_server == "https://n.example");
    CHECK(call(*r.api, "POST", "/api/notify/test").status == 200); CHECK(pushed("測試通知") && pushed(("\"topic\":\"" + tp + "\"").c_str()) && pushed("https://n.example {")); forget();
    CHECK(call(*r.api, "POST", "/api/notify/test", "", {{"X-XLB", ""}}).status == 403); { const std::string c = cookie; cookie.clear(); CHECK(call(*r.api, "POST", "/api/notify/test").status == 401); CHECK(call(*r.api, "GET", "/api/stats").status == 401); cookie = c; }
    r.plat.push_result = 2; CHECK(call(*r.api, "POST", "/api/notify/test").status == 409); r.plat.push_result = 0;
    // SD 卡測試：正確時還卡、刪檔；任何一種失敗也一樣
    const std::string tmp = r.sd + "/XLBUP.TMP"; auto clean_sd = [&] { return !r.mar.released() && !exists(tmp) && !r.app->uploading() && !r.port.overlap; };
    { const Reply x = op("\"sdtest\""); CHECK(x.status == 200 && has(x.body, "讀寫都正確")); if (x.status != 200) puts(x.body.c_str()); } CHECK(clean_sd()); CHECK(!has(call(*r.api, "GET", "/api/files?refresh=1").body, "測試"));
    { std::atomic<bool> stop{false}; std::thread t([&] { while (!stop) { struct stat st; if (!stat(tmp.c_str(), &st) && st.st_size >= 4 * 1024 * 1024) { const int fd = open(tmp.c_str(), O_WRONLY); if (fd >= 0) { const char z[4] = {1, 2, 3, 4}; pwrite(fd, z, 4, 4 * 1024 * 1024 - 100); close(fd); } } usleep(100); } }); const Reply x = op("\"sdtest\""); stop = true; t.join(); CHECK(x.status == 409 && has(x.body, "不一樣")); } CHECK(clean_sd());
    r.port.space = 1000; CHECK(has(op("\"sdtest\"").body, "空間不足")); r.port.space = 8ull << 30; CHECK(clean_sd());
    r.mar.refuse_m21h = 1; CHECK(has(op("\"sdtest\"").body, "沒有重新載入")); CHECK(wait([&] { return clean_sd(); }, 20000)); CHECK(wait([&] { return good("\"home\""); }));
    // 印完：通知、累計、再印一次
    r.mar.rate_ = 4000; CHECK(call(*r.api, "POST", "/api/upload?name=box.gcode&print=1", g).status == 200); CHECK(wait([&] { return has(call(*r.api, "GET", "/api/history").body, "\"ok\":true"); }, 60000)); CHECK(idle());
    CHECK(wait([&] { return pushed("印完了"); })); CHECK(pushed("box，花了")); forget();
    { const std::string t = call(*r.api, "GET", "/api/stats").body; CHECK(has(t, "\"jobs\":1,\"ok\":1")); const std::string s = call(*r.api, "GET", "/api/state").body; CHECK(has(s, "\"last\":{\"name\":\"box.gcode\"") && has(s, ("\"file\":\"" + r.mar.sfn_of("box.gcode") + "\"").c_str())); }
    CHECK(wait([&] { std::ifstream f(r.fs + "/stats.json"); std::stringstream s; s << f.rdbuf(); return has(s.str(), "\"jobs\":1"); }));      // 重開等於直接斷電，要等 tick 寫好
    r.reboot_esp(); login(); CHECK(idle()); CHECK(has(call(*r.api, "GET", "/api/stats").body, "\"jobs\":1,\"ok\":1"));                 // 重開後還在
    const std::string f = "\"start\",\"file\":\"" + r.mar.sfn_of("box.gcode") + "\"", sz = ",\"size\":" + std::to_string(g.size());
    CHECK(!good(f)); { const int n = r.mar.starts; CHECK(!good(f + ",\"size\":123")); CHECK(r.mar.starts == n && !r.mar.printing()); }                       // 還沒讀過清單；大小不同
    r.mar.rate_ = 20; CHECK(good(f + sz)); CHECK(wait([&] { const JobInfo j = r.app->job(); return r.mar.printing() && j.active && j.meta && j.name == "box.gcode"; })); CHECK(!good("\"sdtest\"")); CHECK(!r.mar.released());
    // 線材用完要通知一次；自己按的停止不通知
    r.mar.runout(); CHECK(wait([&] { return pushed("線材用完了"); })); forget(); usleep(500000); CHECK(!pushed("線材用完了")); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(wait([&] { return has(call(*r.api, "GET", "/api/stats").body, "\"jobs\":2,\"ok\":1"); })); usleep(200000); CHECK(!pushed("沒有印完"));
    // 網路不通先留著，之後再送；被伺服器拒絕就不再試
    r.plat.push_result = 1; r.mar.set_plr(true); r.pr.disconnected(); r.pr.connected(); CHECK(wait([&] { return r.pr.state().plr; })); usleep(300000); r.app->notify_tick(); r.plat.push_result = 0; CHECK(!pushed("斷電前")); 
    CHECK(op("\"plr_cancel\"").status == 200);
    // 關掉通知：不再送，也不會留到下次打開
    CHECK(call(*r.api, "POST", "/api/settings", "{\"ntfy_on\":false}").status == 200); r.app->notify_tick(); CHECK(call(*r.api, "POST", "/api/settings", "{\"ntfy_on\":true}").status == 200); CHECK(!pushed("斷電前")); CHECK(r.app->settings().ntfy_topic == tp);
    CHECK(good("\"serviced\"")); { const std::string t = call(*r.api, "GET", "/api/stats").body; CHECK(has(t, "\"svc\":[[0,") && !has(t, "[0,0]")); }
    // 舊分頁按結束：照樣結束校正，但不移動噴頭
    CHECK(wait([&] { return good("\"zcal_start\""); })); { const double z = r.mar.get("Z"); CHECK(has(op("\"zcal_end\",\"rev\":1").body, "沒有移動")); CHECK(r.mar.get("Z") == z && !r.mar.cal() && r.mar.get("lev") == 1); }
    // 重試中的通知不擋住新的緊急通知；換主題後舊的作廢；關閉期間發生的不會補送
    auto fake = [&](uint32_t id, bool ok, const char *why) { r.pr.on_job({JobEvent::Started, false, "", id}); r.pr.on_job({JobEvent::Ended, ok, why, id}); }; auto set = [&](const char *j) { CHECK(call(*r.api, "POST", "/api/settings", j).status == 200); };
    forget(); r.plat.push_result = 1; fake(8, true, ""); r.app->notify_tick(); r.plat.push_result = 0; fake(9, false, "壞了"); CHECK(pushed("壞了")); CHECK(!pushed("印完了"));
    set("{\"ntfy_on\":false}"); fake(10, true, ""); set("{\"ntfy_on\":true,\"ntfy_topic\":\"two\"}"); usleep(50000); CHECK(!pushed("印完了"));
    // 保養時間不需要列印紀錄也會保留；很快就寫進內部儲存
    { r.app->flush_now(); unlink((r.fs + "/history.json").c_str()); r.reboot_esp(); login(); CHECK(idle()); CHECK(!has(call(*r.api, "GET", "/api/stats").body, ",0]")); }
    // 按下保養、重開板子之前就要寫好，不能等下一輪；上一次寫入失敗正在等重試時也一樣
    { r.pause_tick(); const std::string sj = r.fs + "/stats.json"; unlink(sj.c_str()); CHECK(good("\"serviced\"")); CHECK(exists(sj));
      unlink(sj.c_str()); chmod(r.fs.c_str(), 0555); { const Reply x = op("\"serviced\""); CHECK(x.status == 200 && has(x.body, "還沒存進")); } chmod(r.fs.c_str(), 0755); CHECK(!exists(sj)); CHECK(call(*r.api, "POST", "/api/restart").status == 200); CHECK(exists(sj)); r.app->maint_end(); r.live = r.app.get(); }
    // 換了同名、同大小的檔案，但零件資料存不進去：不能拿舊的零件圖來用
    { std::string a, b; for (int i = 0; i < 2000; i++) { a += "G1 X01 Y01 E1\n"; b += "G1 X99 Y99 E2\n"; } const std::string meta = r.fs + "/meta";
      auto up = [&](const std::string &x) { return call(*r.api, "POST", "/api/upload?name=swap.gcode", x); }; CHECK(up(a).status == 200); const std::string s1 = r.mar.sfn_of("swap.gcode"); CHECK(r.app->meta_for(s1, a.size()) != nullptr);
      const std::string disk = r.sd + "/swap.gcode"; auto now = [&] { std::ifstream f(disk); std::stringstream s; s << f.rdbuf(); return s.str(); };
      chmod(meta.c_str(), 0555); { const Reply x = up(b); CHECK(x.status != 200 && has(x.body, "沒有更換檔案")); } chmod(meta.c_str(), 0755); CHECK(now() == a && r.app->meta_for(s1, a.size())); CHECK(!r.mar.released() && !r.app->uploading());       // 刪不掉舊圖：不換
      system(("mkdir -p '" + meta + "/'\"$(ls '" + meta + "' | grep -i swap | head -1)\".new").c_str()); { const Reply x = up(b); CHECK(x.status == 200 && has(x.body, "沒存成功")); } CHECK(now() == b && !r.app->meta_for(s1, b.size()));       // 刪掉了但新的寫不進去：不顯示
      system(("rmdir '" + meta + "'/*.new").c_str()); CHECK(up(b).status == 200); { auto m = r.app->meta_for(s1, b.size()); CHECK(m && m->max_x > 90); } }
    // 空間只要 5 MB；暫存檔刪不掉時要說出來，而且照樣還卡
    r.port.space = 6 * 1024 * 1024; CHECK(good("\"sdtest\"")); r.port.space = 8ull << 30;
    { std::atomic<bool> stop{false}; std::thread t([&] { while (!stop && !exists(tmp)) usleep(100); chmod(r.sd.c_str(), 0555); }); const Reply x = op("\"sdtest\""); stop = true; t.join(); chmod(r.sd.c_str(), 0755); CHECK(x.status == 409 && has(x.body, "沒有刪掉")); CHECK(!r.mar.released() && !r.app->uploading()); unlink(tmp.c_str()); }
    // 同一個檔名換了內容：舊紀錄不能再印一次。資料夾裡的同名檔案不能當成根目錄的那一個
    auto hist = [&] { return call(*r.api, "GET", "/api/history").body; }; const std::string sf = r.mar.sfn_of("box.gcode");
    r.mar.rate_ = 20; CHECK(good(f + sz)); CHECK(wait([&] { return r.app->job().exact; })); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(has(hist(), ("\"file\":\"" + sf).c_str())); CHECK(call(*r.api, "POST", "/api/upload?name=box.gcode", g).status == 200); CHECK(!has(hist(), ("\"file\":\"" + sf).c_str()));
    r.mar.folder = "SUB/"; CHECK(r.mar.panel_start("box.gcode")); CHECK(wait([&] { return r.app->job().exact; })); CHECK(r.app->job().sfn == "SUB/" + sf && !r.app->job().meta); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(has(hist(), ("\"file\":\"SUB/" + sf).c_str())); r.mar.folder.clear();
    // 兩次線材用完就通知兩次；中間斷線又接回來不算新的
    CHECK(good(f + sz)); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); forget(); auto count = [&] { r.app->notify_tick(); std::lock_guard<std::mutex> l(r.plat.pm); int n = 0; for (auto &p : r.plat.pushed) n += has(p, "線材用完了"); return n; };
    r.mar.runout(); CHECK(wait([&] { return count() == 1; })); r.pr.disconnected(); r.pr.connected(); CHECK(wait([&] { return r.pr.state().fil == Fil::Insert; })); usleep(300000); CHECK(count() == 1);
    { auto ans = [&](const char *step, const char *more) { return good(fmtf("\"fil_answer\",\"step\":\"%s\",\"more\":%s,\"prompt\":%d", step, more, r.pr.state().prompt)); }; CHECK(!good(fmtf("\"fil_answer\",\"step\":\"insert\",\"sess\":1,\"prompt\":%d", r.pr.state().prompt))); r.mar.filament_in(); CHECK(ans("insert", "false")); CHECK(wait([&] { return r.pr.state().fil == Fil::Ask; })); CHECK(ans("ask", "false")); CHECK(wait([&] { return r.pr.state().job == Job::Printing && r.pr.state().fil == Fil::None; })); }
    usleep(200000); r.mar.runout(); CHECK(wait([&] { return count() == 2; })); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle());
    // 緊急停止：只通知一次停機
    forget(); r.mar.rate_ = 20; CHECK(wait([&] { return good(f + sz); })); CHECK(wait([&] { return r.app->job().active; })); CHECK(call(*r.api, "POST", "/api/estop").status == 200); CHECK(wait([&] { return pushed("印表機已停機"); })); CHECK(!pushed("沒有印完")); CHECK(r.calm());      // 停機後也不能空轉
    r.power_cycle(); CHECK(wait([&] { return r.pr.state().ready && !r.pr.state().halted; })); r.no_tx = true; op("\"home\""); CHECK(r.calm()); r.no_tx = false; CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle; }));
  }
  // 6：一般的 Marlin（標準模式）。檔案經序列埠寫進印表機的卡片
  if (all || !strcmp(argv[2], "6")) {
    Rig r("std", 2); r.mar.old_fw = true; r.pr.disconnected(); r.pr.connected(); cookie.clear();
    CHECK(call(*r.api, "POST", "/api/setup", "{\"ssid\":\"h\",\"wifi_pass\":\"12345678\",\"password\":\"password1\"}").status == 200); { const Reply x = call(*r.api, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = x.cookie.substr(0, x.cookie.find(';')); }
    auto idle = [&] { return wait([&] { return r.pr.state().link == Link::Std && r.pr.state().job == Job::Idle; }); }; auto op = [&](const std::string &b) { return call(*r.api, "POST", "/api/cmd", "{\"op\":" + b + "}"); };
    auto st = [&] { return call(*r.api, "GET", "/api/state").body; }; auto up = [&](const std::string &n, const std::string &d, bool p = false) { return call(*r.api, "POST", "/api/upload?name=" + n + (p ? "&print=1" : ""), d); };
    const std::string part = r.fs + "/partial.txt";
    CHECK(idle()); CHECK(wait([&] { return r.pr.state().area_y == 210 && r.pr.state().ep == 1; })); CHECK(has(st(), "\"std\":true") && has(st(), "\"area\":[220,210]"));
    // 小檔：有註解、CRLF、名稱標記、控制字元、空行；卡片上的內容要一模一樣
    std::string s = "; layer\r\nM486 T2\nM486 S0\nM486 ACube*(1)\nG1 X10 Y10 E1 ; go\n\n  M117 a*b;c M29 (x)\nM486 S-1\n;LAYER_CHANGE\n;Z:0.2\nG1 X20 Y10 E2\n"; const std::string want = "M486 T2\r\nM486 S0\r\nG1 X10 Y10 E1\r\nM117 a_b_c m29 _x_\r\nM486 S-1\r\nG1 X20 Y10 E2\r\n";
    auto file = [&](const std::string &sfn) { std::ifstream f(r.sd + "/" + sfn); std::stringstream x; x << f.rdbuf(); return x.str(); }; auto sfn_in = [](const std::string &b) { const size_t p = b.find("\"file\":\""); return p == std::string::npos ? std::string() : b.substr(p + 8, b.find('"', p + 8) - p - 8); };
    Reply x = up("My cube.gcode", s); CHECK(x.status == 200); if (x.status != 200) puts(x.body.c_str()); const std::string sf = sfn_in(x.body); CHECK(sf.size() == 12 && file(sf) == want && !r.mar.saving() && !exists(part));
    { auto m = r.app->meta_for(sf, want.size()); CHECK(m && m->objects.size() == 1 && m->objects[0].name == "Cube*(1)" && m->layers.size() == 1 && m->layers[0].offset == want.find("G1 X20") && m->bytes == want.size()); }
    CHECK(has(call(*r.api, "GET", "/api/files?refresh=1").body, "My cube.gcode"));
    // 線路雜訊、回答不見：重送後內容仍正確，不會多一行也不會少一行
    std::string big; for (int i = 0; i < 400; i++) big += fmtf("G1 X%d Y%d E%d\n", i % 100, i % 90, i + 1); std::string bigw; for (char c : big) { if (c == '\n') bigw += '\r'; bigw += c; }
    { std::thread t([&] { wait([&] { return r.mar.saving(); }); usleep(50000); r.mar.lose_ok = 1; }); r.mar.noise = 11; x = up("noise.gcode", big); r.mar.noise = 0; t.join(); r.mar.garble = r.mar.lose_ok = 0; CHECK(x.status == 200); if (x.status != 200) puts(x.body.c_str()); CHECK(file(sfn_in(x.body)) == bigw); }
    // 印表機少存了幾個位元組、檔案裡有危險指令、卡片不見、中途斷線：都不能留下檔案
    r.mar.cut_size = 1; x = up("cut.gcode", big); CHECK(x.status == 409 && has(x.body, "大小不對") && !exists(part) && idle());
    for (const char *bad : {"M112", "M108", "M29", "M524 J3", "M110 N5"}) { x = up("bad.gcode", s + bad + "\nG1 X1 Y1 E3\n"); CHECK(x.status != 200 && has(x.body, "不能使用") && !r.mar.saving() && !exists(part)); }
    CHECK(up("long.gcode", s + "G1 X" + std::string(90, '1') + "\n").status != 200); CHECK(up("nomotion.gcode", "G28\n").status == 409); CHECK(!r.mar.saving() && !exists(part));
    { FakeReq q; q.method = "POST"; q.path = "/api/upload"; q.query = "name=half.gcode"; q.body = big; q.length = big.size(); q.cut = 3000; q.h["Cookie"] = cookie; q.h["X-XLB"] = "1"; CHECK(r.api->handle(q).status == 400); CHECK(!r.mar.saving() && !exists(part)); }
    { int n = 0; if (DIR *d = opendir(r.sd.c_str())) { while (dirent *e = readdir(d)) n += e->d_name[0] != '.'; closedir(d); } CHECK(n == 2); }
    // 寫到一半 ESP32 重開：印表機還在寫檔狀態，也要能恢復；不完整的檔案等使用者按了才刪
    { std::string w; CHECK(r.app->upload_begin("crash.gcode", 1000).ok); CHECK(r.app->upload_write(big.data(), 2000)); CHECK(r.mar.saving() && exists(part)); r.reboot_esp(); CHECK(idle()); CHECK(!r.mar.saving()); usleep(2000000); CHECK(exists(part)); CHECK(clean(*r.app).ok); CHECK(!exists(part)); int n = 0; if (DIR *d = opendir(r.sd.c_str())) { while (dirent *e = readdir(d)) n += e->d_name[0] != '.'; closedir(d); } CHECK(n == 2); }
    // 列印、停止零件、暫停、繼續、停止
    auto login = [&] { const Reply l = call(*r.api, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = l.cookie.substr(0, l.cookie.find(';')); }; login();
    if (g.size() > 1500000) g.resize(g.rfind('\n', 1500000) + 1);       // 逐行確認很慢，前面幾層就夠
    x = up("parts.gcode", g, true); CHECK(x.status == 200); if (x.status != 200) puts(x.body.c_str()); const std::string pf = sfn_in(x.body); CHECK(wait([&] { return r.pr.state().job == Job::Printing && r.app->job().meta; })); CHECK(r.app->job().sfn == pf && r.app->job().exact && has(st(), "parts.gcode"));
    CHECK(op("\"object\",\"index\":1,\"cancel\":true").status == 200); CHECK(r.mar.canceled == 2 && has(st(), "\"cancelled\":[1]")); CHECK(op("\"object\",\"index\":1,\"cancel\":false").status == 200); CHECK(r.mar.canceled == 0);
    CHECK(op("\"home\"").status != 200 && op("\"jog\",\"axis\":\"X\",\"mm\":5").status != 200 && up("x.gcode", s).status == 409 && r.mar.printing());
    for (bool park : {false, true}) for (bool quiet : {false, true}) {
      r.mar.std_park = park; r.mar.quiet_pause = quiet; CHECK(op("\"pause\"").status == 200); CHECK(!r.mar.printing() && r.pr.state().job == Job::Paused); usleep(1500000); CHECK(r.pr.state().job == Job::Paused);
      CHECK(op("\"resume\"").status == 200); CHECK(wait([&] { return r.mar.printing() && r.pr.state().job == Job::Printing; })); CHECK(r.app->job().sfn == pf);
    }
    r.mar.std_park = true; CHECK(op("\"pause\"").status == 200); usleep(600000); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(!r.mar.printing()); CHECK(wait([&] { return has(call(*r.api, "GET", "/api/history").body, "手動停止"); }));
    // ESP32 列印中重開：照樣印，接回來認得同一個檔案，舊編號的指令不會執行
    CHECK(call(*r.api, "GET", "/api/files?refresh=1").status == 200); CHECK(op("\"start\",\"file\":\"" + pf + "\"").status == 200); CHECK(wait([&] { return r.app->job().meta && r.pr.state().job == Job::Printing; })); const uint32_t old = r.pr.state().job_id; const int ns = r.mar.starts;
    r.reboot_esp(); login(); CHECK(wait([&] { return r.app->job().active && r.app->job().meta; })); CHECK(r.mar.printing() && r.mar.starts == ns && r.app->job().sfn == pf && r.pr.state().job_id != old);
    CHECK(op(fmtf("\"stop\",\"job\":%u", (unsigned)old)).status != 200 && r.mar.printing()); r.mar.rate_ = 4000; CHECK(idle()); CHECK(wait([&] { return has(call(*r.api, "GET", "/api/history").body, "\"ok\":true"); })); r.mar.rate_ = 2;
    // 閒置時的操作；不支援的功能要說清楚
    CHECK(op("\"jog\",\"axis\":\"Z\",\"mm\":5").status != 200); CHECK(op("\"home\"").status == 200); r.mar.clear_trace(); CHECK(op("\"jog\",\"axis\":\"X\",\"mm\":5").status == 200); { const auto t = r.mar.trace(); CHECK(t.size() >= 3 && t[t.size() - 3] == "G91" && starts_with(t[t.size() - 2], "G1 X5.00") && t.back() == "G90"); }
    CHECK(op("\"motors_off\"").status == 200 && op("\"jog\",\"axis\":\"X\",\"mm\":5").status != 200);
    for (const char *o : {"\"sdtest\"", "\"zcal_start\"", "\"tram_start\"", "\"fil_load\""}) CHECK(has(op(o).body, "強化版韌體")); CHECK(op("\"temp\",\"nozzle\":260").status != 200); CHECK(call(*r.api, "POST", "/api/settings", "{\"nozzle_max\":280,\"bed_x\":300,\"bed_y\":300}").status == 200); CHECK(op("\"temp\",\"nozzle\":260").status == 200 && has(st(), "\"area\":[300,300]") && op("\"temp\",\"nozzle\":0").status == 200);
    CHECK(call(*r.api, "POST", "/api/settings", "{\"nozzle_max\":900}").status == 400 && call(*r.api, "POST", "/api/settings", "{\"bed_x\":12.5}").status == 400);
    CHECK(wait([&] { return r.pr.state().nozzle < 60; }, 60000)); CHECK(op("\"pid\",\"temp\":210").status == 200); CHECK(wait([&] { return r.pr.state().pid.cycle >= 1; })); CHECK(op("\"pid_cancel\"").status == 200); CHECK(wait([&] { return r.pr.state().pid.st == PidRun::Failed; })); CHECK(idle());
    CHECK(op("\"delete\",\"file\":\"" + pf + "\"").status == 200 && !exists(r.sd + "/" + pf));
  }
  // 7、8：校正精靈（強化、標準模式）；9、10：線材管理、自動關插座、語言（強化、標準模式）
  for (int part = 7; part <= 10; part++) {
    if (!all && atoi(argv[2]) != part) continue;
    const bool std_fw = part % 2 == 0; Rig r(fmtf("p%d", part).c_str(), 1); if (std_fw) { r.mar.old_fw = true; r.pr.disconnected(); r.pr.connected(); } cookie.clear();
    auto login = [&] { cookie.clear(); const Reply x = call(*r.api, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = x.cookie.substr(0, x.cookie.find(';')); };
    CHECK(call(*r.api, "POST", "/api/setup", "{\"ssid\":\"h\",\"wifi_pass\":\"12345678\",\"password\":\"password1\",\"lang\":\"zh\"}").status == 200); login();
    auto op = [&](const std::string &b) { return call(*r.api, "POST", "/api/cmd", "{\"op\":" + b + "}"); }; auto good = [&](const std::string &b) { const Reply x = op(b); if (x.status != 200) printf("  %s → %s\n", b.c_str(), x.body.c_str()); return x.status == 200; };
    auto st = [&] { return call(*r.api, "GET", "/api/state").body; }; auto set = [&](const char *j) { return call(*r.api, "POST", "/api/settings", j); };
    auto idle = [&] { return wait([&] { const PState s = r.pr.state(); return s.ready && s.job == Job::Idle && !r.mar.printing(); }, 30000); };
    auto choose = [&] { return wait([&] { return has(st(), "\"state\":\"choose\""); }, 45000); };
    auto same = [&](double fx, double fy, double a) { return std::abs(r.mar.get("fx") - fx) < .05 && std::abs(r.mar.get("fy") - fy) < .05 && r.mar.get("ax") == a && r.mar.get("ap") == a && r.mar.get("at") == a; };
    const std::string wj = r.fs + "/wizard.json";
    CHECK(idle()); CHECK(wait([&] { return r.pr.state().area_x > 0; }));
    if (part < 9) {
    // 不合理的要求不會開始
    for (const char *b : {"\"wiz_start\"", "\"wiz_start\",\"kind\":\"x\"", "\"wiz_start\",\"kind\":\"shaper\",\"nozzle\":150", "\"wiz_start\",\"kind\":\"shaper\",\"nozzle\":400", "\"wiz_start\",\"kind\":\"shaper\",\"bed\":200", "\"wiz_start\",\"kind\":\"shaper\",\"lo\":40,\"hi\":41", "\"wiz_start\",\"kind\":\"advance\",\"lo\":-1", "\"wiz_pick\",\"k\":3"}) CHECK(op(b).status != 200);
    r.mar.no_tune = true; CHECK(has(op("\"wiz_start\",\"kind\":\"shaper\"").body, "INPUT_SHAPING") && has(op("\"wiz_start\",\"kind\":\"advance\"").body, "LIN_ADVANCE")); r.mar.no_tune = false; CHECK(!exists(wj) && !r.mar.printing());
    CHECK(set("{\"bed_x\":90,\"bed_y\":90}").status == 200); r.mar.old_fw = r.mar.old_fw.load();
    CHECK(set("{\"bed_x\":0,\"bed_y\":0}").status == 200);
    // 印共振塔：印的時候參數會變，印完要還原，再選結果
    CHECK(good("\"spool_save\",\"left\":500,\"use\":true")); CHECK(good("\"wiz_start\",\"kind\":\"shaper\"")); CHECK(exists(wj) && has(st(), "\"kind\":\"shaper\",\"state\":\"print\""));
    CHECK(wait([&] { return r.mar.get("fx") != 40 && r.mar.get("ap") == 2000; }, 20000)); CHECK(op("\"wiz_cancel\"").status != 200 && op("\"wiz_pick\",\"x\":3").status != 200 && op("\"tune\",\"fx\":50").status != 200);
    r.mar.rate_ = 12; CHECK(choose()); CHECK(idle()); CHECK(same(40, 40, 1000)); CHECK(has(st(), "\"unsure\":false") && has(st(), "\"old\":[40,40]"));
    CHECK(op("\"wiz_pick\"").status != 200 && op("\"wiz_pick\",\"x\":12").status != 200 && op("\"wiz_pick\",\"x\":1.5").status != 200 && op("\"wiz_pick\",\"k\":2").status != 200);
    { const std::string x = st(); const double g = left_g(x); CHECK(g < 495 && g > 485); }
    // 重開也還記得要選；只選 Y 時不動 X；選完存進印表機
    r.reboot_esp(); login(); CHECK(idle()); CHECK(has(st(), "\"state\":\"choose\"")); CHECK(good("\"wiz_pick\",\"y\":11")); CHECK(same(40, 80, 1000)); CHECK(!has(st(), "\"wiz\"") && !exists(wj));
    // 手動停止：還原，不要求選
    if (std_fw) { r.mar.rate_ = 1; CHECK(good("\"wiz_start\",\"kind\":\"shaper\"")); CHECK(has(st(), "\"job\":\"printing\"")); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(wait([&] { return same(40, 80, 1000) && !has(st(), "\"wiz\""); })); }
    r.mar.rate_ = 1; CHECK(good("\"wiz_start\",\"kind\":\"shaper\",\"lo\":30,\"hi\":45")); CHECK(wait([&] { return r.mar.get("fx") != 40; }, 20000)); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(wait([&] { return same(40, 80, 1000) && !has(st(), "\"wiz\""); })); CHECK(!exists(wj));
    // 印到一半 ESP32 重開：照樣印完、還原、可以選
    CHECK(good("\"wiz_start\",\"kind\":\"shaper\"")); CHECK(wait([&] { return r.mar.get("fx") != 40; }, 20000)); { const int n = r.mar.starts; r.reboot_esp(); login(); CHECK(wait([&] { return r.app->job().active; })); CHECK(r.mar.printing() && r.mar.starts == n); }
    r.mar.rate_ = 12; CHECK(choose()); CHECK(same(40, 80, 1000)); CHECK(good("\"wiz_cancel\"")); CHECK(!has(st(), "\"wiz\"") && !exists(wj) && same(40, 80, 1000));
    // 停在半路、ESP32 又不在：參數還沒還原之前，別的檔案不能開始印
    r.mar.rate_ = 1; CHECK(good("\"wiz_start\",\"kind\":\"shaper\"")); CHECK(wait([&] { return r.mar.get("fx") != 40; }, 20000));
    r.reboot_esp([&] { r.mar.input("M524\n", 5); usleep(300000); }); login(); CHECK(idle()); CHECK(r.mar.get("fx") != 40);
    { std::string s = "G28\n"; for (int i = 0; i < 3000; i++) s += fmtf("G1 X%d Y%d E%d\n", 20 + i % 100, 20 + i % 90, i + 1); CHECK(wait([&] { return call(*r.api, "POST", "/api/upload?name=after.gcode&print=1", s).status == 200; }, 20000)); }
    CHECK(same(40, 80, 1000)); CHECK(wait([&] { return r.mar.printing(); })); r.mar.rate_ = 12; CHECK(idle()); CHECK(wait([&] { return !r.app->job().active; })); if (has(st(), "\"wiz\"")) CHECK(good("\"wiz_cancel\""));
    // 線性擠出：有兩組時改使用中的那一組
    for (int slot = 0; slot < 2; slot++) {
      r.mar.input(slot ? "M900 S1\n" : "M900 S0\n", 8); usleep(200000); const double k0 = r.mar.get("k"), l0 = r.mar.get("L");
      CHECK(good(std::string("\"wiz_start\",\"kind\":\"advance\"") + (slot ? ",\"bowden\":true" : ""))); CHECK(choose()); CHECK(idle()); CHECK(std::abs(r.mar.get("k") - k0) < .001 && std::abs(r.mar.get("L") - l0) < .001);
      CHECK(good("\"wiz_pick\",\"k\":4")); CHECK(std::abs(r.mar.get(slot ? "L" : "k") - (slot ? .4 : .04)) < .002 && std::abs(r.mar.get(slot ? "k" : "L") - (slot ? .04 : l0)) < .002);
    }
    continue;
    }
    // 線材不夠：只提醒，不擋列印
    auto pushed = [&](const char *x) { r.app->notify_tick(); std::lock_guard<std::mutex> l(r.plat.pm); for (auto &p : r.plat.pushed) if (has(p, x)) return true; return false; };
    CHECK(set("{\"ntfy_on\":true,\"ntfy_server\":\"https://ntfy.sh\",\"ntfy_topic\":\"abc-test-123\"}").status == 200); CHECK(op("\"spool_save\",\"left\":-5").status != 200 && op("\"spool_save\"").status != 200); CHECK(good("\"spool_save\",\"left\":1,\"use\":true")); r.mar.rate_ = 1;
    CHECK(good("\"wiz_start\",\"kind\":\"shaper\"")); CHECK(wait([&] { return has(st(), "\"short\":true"); })); CHECK(wait([&] { return pushed("線材可能不夠"); })); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(wait([&] { return !has(st(), "\"wiz\""); }));
    CHECK(good("\"spool_use\",\"id\":0") && !has(st(), "\"spool\""));
    // 自動關插座
    if (!std_fw) {
    CHECK(set("{\"off_on\":true,\"off_url\":\"ftp://x\"}").status == 400); CHECK(set("{\"off_on\":true,\"off_url\":\"http://10.0.0.9/relay/0?turn=off\"}").status == 200); r.app->off_wait_ms = 2500;
    r.plat.on_fetch = [&] { if (!r.plat.fetch_result) { CHECK(r.mar.killed && !r.mar.printing() && r.mar.target() == 0); r.power_cycle(); } };      // 送出的那一刻一定沒在印、沒在加熱，而且從螢幕也不能開始
    auto fetched = [&] { r.app->notify_tick(); std::lock_guard<std::mutex> l(r.plat.pm); return r.plat.fetched.size(); };
    std::string s = "G28\nM104 S0\nM140 S0\n"; for (int i = 0; i < 300; i++) s += fmtf("G1 X%d Y%d E%d\n", 20 + i % 100, 20 + i % 90, i + 1); r.mar.rate_ = 3;
    auto print = [&] { const Reply x = call(*r.api, "POST", "/api/upload?name=off.gcode&print=1", s); if (x.status != 200) puts(x.body.c_str()); return x.status == 200 && wait([&] { return has(st(), "\"off_in\":"); }, 20000); };
    CHECK(print() && fetched() == 0); CHECK(wait([&] { return fetched() == 1; }, 60000)); usleep(300000); CHECK(fetched() == 1 && !has(st(), "off_in")); CHECK(idle()); CHECK(wait([&] { fetched(); return !has(st(), "off_wait"); }));
    CHECK(print()); CHECK(good("\"off_cancel\"")); for (int i = 0; i < 35; i++) { fetched(); usleep(100000); } CHECK(fetched() == 1);
    CHECK(print()); fetched(); CHECK(good("\"temp\",\"nozzle\":100")); for (int i = 0; i < 35; i++) { fetched(); usleep(100000); } CHECK(fetched() == 1); CHECK(good("\"temp\",\"nozzle\":0")); CHECK(wait([&] { return fetched() == 2; }, 60000)); CHECK(idle()); CHECK(wait([&] { fetched(); return !has(st(), "off_wait"); }));
    CHECK(print()); r.mar.rate_ = .2; CHECK(call(*r.api, "POST", "/api/upload?name=off2.gcode&print=1", s).status == 200); CHECK(!has(st(), "off_in")); for (int i = 0; i < 30; i++) { fetched(); usleep(100000); } CHECK(fetched() == 2); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); for (int i = 0; i < 35; i++) { fetched(); usleep(100000); } CHECK(fetched() == 2);
    r.mar.rate_ = 3; CHECK(print()); r.plat.fetch_result = 2; CHECK(wait([&] { fetched(); return !has(st(), "off_in"); }, 60000)); r.plat.fetch_result = 0; CHECK(wait([&] { return pushed("插座沒有關掉"); })); CHECK(fetched() == 2); CHECK(r.mar.killed && has(st(), "\"halted\":true")); r.power_cycle(); CHECK(idle());      // 停機後才被拒絕：重開印表機就恢復
    CHECK(print()); r.plat.offline = true; for (int i = 0; i < 60; i++) { fetched(); usleep(100000); } CHECK(!r.mar.killed && fetched() == 2 && !has(st(), "off_in")); r.plat.offline = false; CHECK(idle());      // 插座不在線上：不停機，也不會一直試
    }
    // 換成英文：通知和狀態跟著換
    CHECK(set("{\"lang\":\"fr\"}").status == 400); CHECK(set("{\"lang\":\"en\"}").status == 200); CHECK(has(call(*r.api, "GET", "/api/settings").body, "\"lang\":\"en\"")); CHECK(good("\"spool_save\",\"left\":0,\"use\":true")); r.mar.rate_ = 1; CHECK(good("\"wiz_start\",\"kind\":\"advance\"")); CHECK(wait([&] { return pushed("Filament may run out"); })); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle());
  }
  // 11：取代同名檔案時的各種失敗。任何情況都不能把舊的零件圖配上新的檔案，也不能說「沒有更換」卻其實換了
  if (all || !strcmp(argv[2], "11")) {
    std::string a = "G1 X01 Y01 E1\n", b = "G1 X99 Y99 E2\n"; for (int i = 0; i < 6; i++) { a += a; b += b; }
    for (int mode = 0; mode < 6; mode++) {
      Rig r(fmtf("swap%d", mode).c_str(), .1); std::string sf; const std::string file = r.sd + "/cube.gcode", old = r.sd + "/XLBOLD.BAK", meta = r.fs + "/meta"; CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle; }));
      auto up = [&](const std::string &s) { CHECK(r.app->upload_begin("cube.gcode", s.size()).ok); CHECK(r.app->upload_write(s.data(), s.size())); return r.app->upload_finish(false, &sf); };
      auto card = [&] { std::string x; read_file(file, x); return x; }; auto lock = [](const std::string &d, bool on) { CHECK(!chmod(d.c_str(), on ? 0555 : 0755)); };
      CHECK(up(a).ok); CHECK(r.app->meta_for(sf, a.size()) != nullptr); r.port.names = 0; const std::string was = sf;
      // 0 一直讀不到短檔名 1 換好之後才讀不到 2 換好之後讀不到而且收不回來 3 舊圖刪不掉 4 同 2，板子又重開 5 偶爾讀不到一次
      const bool stuck = mode == 2 || mode == 4;
      r.port.name_hook = [&, mode](int n) { if (mode == 5) return n % 2 == 0; if (mode == 3) return true; if (!mode) return false; if (n == 2 && stuck) lock(r.sd, true); return n < 2; };
      if (mode == 3) lock(meta, true);
      const OpResult x = up(b); r.port.name_hook = nullptr; lock(r.sd, false); lock(meta, false);
      if (mode == 5) { CHECK(x.ok && card() == b); auto m = r.app->meta_for(sf, b.size()); CHECK(m && m->max_x == 99); continue; }
      CHECK(!x.ok); CHECK(has(x.msg, "沒有更換") == (card() == a)); CHECK(exists(old) == stuck); if (stuck) CHECK(card() == b && has(x.msg, "先不要列印"));
      CHECK(!r.mar.released());
      if (mode == 4) r.reboot_esp(); CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle; }));
      // 從螢幕開始列印：要嘛是對的圖，要嘛沒有圖
      CHECK(r.mar.panel_start("cube.gcode")); CHECK(wait([&] { return r.app->job().active; })); usleep(1200000); { const auto j = r.app->job(); CHECK(!j.meta || j.meta->max_x == (card() == a ? 1 : 99)); if (mode == 3) CHECK(j.meta); }
      r.mar.rate_ = 50; CHECK(wait([&] { return r.pr.state().job == Job::Idle && !r.app->job().active; }));
      // 之後再傳一次就恢復正常，備份也收掉
      CHECK(up(b).ok && card() == b && !exists(old)); { auto m = r.app->meta_for(sf, b.size()); CHECK(m && m->max_x == 99); }
    }
    // 紀錄寫不進去時不能默默重開
    Rig r("n1", 10); cookie.clear(); CHECK(wait([&] { return r.pr.state().job == Job::Idle; })); CHECK(call(*r.api, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"password1\"}").status == 200); { const Reply x = call(*r.api, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = x.cookie.substr(0, x.cookie.find(';')); }
    CHECK(!mkdir((r.fs + "/stats.json.new").c_str(), 0755)); const int n = r.plat.restarts; CHECK(has(call(*r.api, "POST", "/api/cmd", "{\"op\":\"serviced\"}").body, "還沒存"));
    { const Reply x = call(*r.api, "POST", "/api/restart"); CHECK(x.status == 409 && has(x.body, "\"unsaved\":true") && r.plat.restarts == n); } CHECK(call(*r.api, "POST", "/api/cmd", "{\"op\":\"spool_save\",\"left\":5}").status == 200);
    CHECK(call(*r.api, "POST", "/api/restart?force=1").status == 200 && r.plat.restarts == n + 1);
  }
  // 12：標準模式的斷線與傳檔保護（第 7 輪審查找到的問題）
  if (all || !strcmp(argv[2], "12")) {
    Rig r("cut", .02); r.mar.old_fw = true; r.pr.disconnected(); r.pr.connected();
    auto idle = [&] { return wait([&] { return r.pr.state().link == Link::Std && r.pr.state().job == Job::Idle; }); }; CHECK(idle());
    std::string a = "G1 X1 Y1 E1\n", sf; for (int i = 0; i < 11; i++) a += a;
    auto up = [&](const std::string &n, const std::string &s, bool p = false) { OpResult x = r.app->upload_begin(n, s.size()); if (!x.ok) return x; if (!r.app->upload_write(s.data(), s.size())) { x = {false, r.app->upload_why()}; r.app->upload_abort(); return x; } return r.app->upload_finish(p, &sf); };
    auto op = [&](const std::string &o) { cJSON *j = cJSON_Parse(("{" + o + "}").c_str()); const PState s = r.pr.state(); if (s.job_id && !cJSON_HasObjectItem(j, "job")) cJSON_AddNumberToObject(j, "job", s.job_id); const OpResult x = r.app->control(cJSON_GetObjectItem(j, "op")->valuestring, j); cJSON_Delete(j); return x; };
    // 列印中改溫度，指令送到一半 ESP32 沒電：不管斷在哪個位元組，溫度只能是原本的或完整的新值，列印也不受影響
    CHECK(up("long.gcode", a, true).ok); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); const int ns = r.mar.starts; size_t len = 30;
    for (size_t k = 0; k <= len; k++) {
      r.mar.panel_cmd("M104 S210"); CHECK(wait([&] { return r.pr.state().job == Job::Printing && r.pr.state().ready; }));
      { std::lock_guard<std::mutex> l(r.cut_m); r.cut = k; r.cut_at = "M104 S205"; }
      std::thread t([&] { op("\"op\":\"temp\",\"nozzle\":205"); }); CHECK(wait([&] { return r.dead.load(); })); len = r.cut_len; usleep(20000);
      r.pr.disconnected(); t.join(); r.reboot_esp(); CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Printing; }, 25000)); usleep(30000);
      const double v = r.mar.target(); if (v != 210 && v != 205) printf("  斷在第 %zu 個位元組，溫度變成 %g\n", k, v); CHECK(v == 210 || v == 205); if (k < len - 4) CHECK(v == 210); CHECK(r.mar.printing() && r.mar.starts == ns);
    }
    // 沒斷線時，壞掉的一行會自動重送，不會執行錯的內容
    r.mar.panel_cmd("M104 S210"); r.mar.garble = 1; CHECK(op("\"op\":\"temp\",\"nozzle\":207").ok); CHECK(r.mar.target() == 207); r.mar.garble = 0;
    // 暫停時不說話的版本：重新接上之後不能當成閒置
    r.mar.quiet_pause = true; CHECK(op("\"op\":\"pause\"").ok); r.reboot_esp(); CHECK(wait([&] { return r.pr.state().unsure; })); { std::string why; CHECK(!r.app->idle_ready(why) && has(why, "暫停中的列印")); } CHECK(!r.app->start_file(sf, r.app->job().size + 1).ok && r.mar.starts == ns); CHECK(has(r.app->state_json(), "\"unsure\":true"));
    r.mar.panel_cmd("M24"); CHECK(wait([&] { return r.pr.state().job == Job::Printing && !r.pr.state().unsure; }, 12000)); CHECK(r.mar.starts == ns);
    // 從螢幕停掉：檔案關了，自己就知道是閒置
    CHECK(op("\"op\":\"pause\"").ok); r.reboot_esp(); CHECK(wait([&] { return r.pr.state().unsure; })); r.mar.input("M524\n", 5); CHECK(wait([&] { return r.pr.state().job == Job::Idle; }, 25000)); CHECK(!op("\"op\":\"still_idle\"").ok);
    // 分不出來的版本：使用者看過才放行
    r.mar.m27c = false; r.reboot_esp(); CHECK(wait([&] { return r.pr.state().unsure; })); CHECK(op("\"op\":\"still_idle\"").ok); CHECK(idle()); r.mar.m27c = true;
    // 舊檔刪不掉：不能開始寫，也不能記成「沒傳完」，否則重開後會刪掉好的檔案
    { CHECK(up("keep.gcode", "G1 X1 Y1 E1\nG1 X2 Y2 E2\n").ok); const std::string f = r.sd + "/" + sf; chmod(r.sd.c_str(), 0555); chmod(f.c_str(), 0444); CHECK(!up("keep.gcode", "G1 X9 Y9 E9\n").ok); CHECK(!exists(r.fs + "/partial.txt")); chmod(r.sd.c_str(), 0755); chmod(f.c_str(), 0644); r.reboot_esp(); if (!wait([&] { return r.pr.state().job == Job::Idle; }, 3000)) op("\"op\":\"still_idle\""); CHECK(idle()); usleep(600000); CHECK(exists(f)); }
    // 上次沒傳完的還刪不掉：紀錄留著，不能被新的上傳蓋掉
    { std::ofstream(r.sd + "/OLD12345.GCO") << "G1\n"; r.mar.sfn_of("OLD12345.GCO"); r.pause_tick(); std::ofstream(r.fs + "/partial.txt") << "OLD12345.GCO"; chmod(r.sd.c_str(), 0555); CHECK(!up("m.gcode", "G1 X1 Y1 E1\n").ok); CHECK(exists(r.fs + "/partial.txt")); chmod(r.sd.c_str(), 0755); CHECK(up("m.gcode", "G1 X1 Y1 E1\n").ok); CHECK(!exists(r.fs + "/partial.txt") && !exists(r.sd + "/OLD12345.GCO")); r.live = r.app.get(); }
    // 重開後發現有沒傳完的檔案：背景不送任何會動到卡片的指令，也不能拿來印；使用者按了才刪
    { std::ofstream(r.sd + "/OLD22222.GCO") << "G1\n"; r.mar.sfn_of("OLD22222.GCO"); r.reboot_esp([&] { std::ofstream(r.fs + "/partial.txt") << "OLD22222.GCO"; r.mar.clear_trace(); }); if (!wait([&] { return r.pr.state().job == Job::Idle; }, 3000)) op("\"op\":\"still_idle\""); CHECK(idle()); usleep(2500000);
      for (auto &l : r.mar.trace()) if (has(l, "M30") || has(l, "M23") || has(l, "M28") || has(l, "M22 ") || has(l, "M112")) { printf("  背景送出 %s\n", l.c_str()); CHECK(false); }
      CHECK(exists(r.sd + "/OLD22222.GCO") && has(r.app->state_json(), "\"left\":\"OLD22222.GCO\"")); const int ns2 = r.mar.starts; CHECK(!r.app->start_file("OLD22222.GCO", 3).ok && r.mar.starts == ns2);
      CHECK(clean(*r.app).ok && !exists(r.sd + "/OLD22222.GCO") && !exists(r.fs + "/partial.txt") && !has(r.app->state_json(), "\"left\":")); }
    // 換鮑率還沒完成：不能開始傳檔
    r.plat.settled = false; CHECK(has(up("m.gcode", "G1 X1 Y1 E1\n").msg, "鮑率")); r.plat.settled = true;
    // 準備傳檔時印表機剛好重開：之後要能恢復
    { r.pause_tick(); { std::lock_guard<std::mutex> l(r.cut_m); r.cut_at = "M115"; r.cut = 0; } std::thread t([&] { r.pr.cmd("M115", 5000); }); CHECK(wait([&] { return r.dead.load(); })); std::string why; bool on = true; std::thread q([&] { on = r.pr.save_begin("Z.GCO", why); }); usleep(50000); r.dead = false; r.mar.reset_board(); t.join(); q.join(); CHECK(!on); CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle; }, 15000)); r.live = r.app.get(); }
    // 行號後面沒有空格也要讀得懂；看不懂的整份拒絕
    { std::string s; CHECK(up("n.gcode", "G1 X1 Y1 E1\nN2G1X50Y50E3\nN3 G1 X2 Y3 E5\n").ok); std::ifstream f(r.sd + "/" + sf); std::stringstream x; x << f.rdbuf(); CHECK(x.str() == "G1 X1 Y1 E1\r\nG1X50Y50E3\r\nG1 X2 Y3 E5\r\n"); auto m = r.app->meta_for(sf, x.str().size()); CHECK(m && m->max_x == 50); CHECK(has(up("n2.gcode", "G1 X1 Y1 E1\nNG1X50\n").msg, "行號看不懂")); }
    // 很長的註解，不管網路怎麼切都一樣
    for (size_t cut : {16u, 256u, 1024u, 5000u}) { const std::string s = "G1 X1 Y1 E1\n;" + std::string(700, 'x') + "\n  ;" + std::string(900, 'y') + "\nG1 X2 Y2 E2\n"; std::string got; GcodeScanner sc([](const char *, size_t) { return true; }); sc.lines = [&](const std::string &l) { got += l + "|"; return true; }; bool ok = true; for (size_t p = 0; p < s.size(); p += cut) ok = sc.write(s.data() + p, std::min(cut, s.size() - p)) && ok; CHECK(ok && sc.finish() && got == "G1 X1 Y1 E1|G1 X2 Y2 E2|"); }
    { GcodeScanner sc([](const char *, size_t) { return true; }); sc.lines = [](const std::string &) { return true; }; const std::string s = "G1 X" + std::string(900, '1') + "\n"; CHECK(!sc.write(s.data(), s.size())); }
    // 線路雜訊很多：檔案留著，但不自動開始
    { std::string b; for (int i = 0; i < 300; i++) b += fmtf("G1 X%d Y%d E%d\n", i % 100, i % 90, i + 1); r.mar.noise = 15; const OpResult x = up("bad.gcode", b, true); r.mar.noise = 0; r.mar.garble = 0; CHECK(!x.ok && has(x.msg, "雜訊太多") && !r.mar.printing()); }
    // 重傳同名檔案：開始寫之前就重開，紀錄不能害好的檔案被刪；紀錄清不掉時不能說成功
    CHECK(up("keep.gcode", a).ok); const std::string keep = r.sd + "/" + sf; CHECK(exists(keep)); r.reboot_esp(); CHECK(idle()); usleep(1000000); CHECK(exists(keep));
    // 舊的零件圖：清單是空的也要作廢；作廢不了就不能傳
    { const std::string p(a), q = [&] { std::string z = a; for (size_t i = 0; (i = z.find("X1", i)) != std::string::npos; i++) z[i + 1] = '9'; return z; }(); CHECK(up("same.gcode", p).ok); const std::string sn = sf; const uint32_t n = p.size() + std::count(p.begin(), p.end(), '\n'); CHECK(r.app->meta_for(sn, n)); r.reboot_esp(); CHECK(idle());
      chmod((r.fs + "/meta").c_str(), 0555); CHECK(!up("same.gcode", q).ok); chmod((r.fs + "/meta").c_str(), 0755); auto m = r.app->meta_for(sn, n); CHECK(m && m->max_x == 1); CHECK(up("same.gcode", q).ok); m = r.app->meta_for(sn, n); CHECK(m && m->max_x == 9); }
    // 傳檔前手上還有指令：它的回答是它的，不能害傳檔等到逾時
    { std::thread t([&] { for (int i = 0; i < 20; i++) r.pr.cmd("M115", 3000); }); const uint64_t t0 = r.plat.ms(); CHECK(up("busy.gcode", "G1 X1 Y1 E1\nG1 X2 Y2 E2\n").ok); CHECK(r.plat.ms() - t0 < 6000); t.join(); }
  }
  // 13：關插座的保護
  for (int std_fw = 0; std_fw < 2; std_fw++) if (all || !strcmp(argv[2], std_fw ? "13s" : "13")) {
    Rig r(std_fw ? "plug1" : "plug0", 3); if (std_fw) { r.mar.old_fw = true; r.pr.disconnected(); r.pr.connected(); } cookie.clear();
    CHECK(call(*r.api, "POST", "/api/setup", "{\"ssid\":\"h\",\"wifi_pass\":\"12345678\",\"password\":\"password1\"}").status == 200); { const Reply x = call(*r.api, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = x.cookie.substr(0, x.cookie.find(';')); }
    auto op = [&](const std::string &b) { return call(*r.api, "POST", "/api/cmd", "{\"op\":" + b + "}"); }; auto st = [&] { return call(*r.api, "GET", "/api/state").body; };
    auto idle = [&] { return wait([&] { const PState s = r.pr.state(); return s.ready && s.job == Job::Idle && !r.mar.printing(); }, 30000); }; CHECK(idle());
    CHECK(call(*r.api, "POST", "/api/settings", "{\"off_on\":true,\"off_url\":\"http://10.0.0.9/off\",\"ntfy_on\":true,\"ntfy_topic\":\"abc-test-123\"}").status == 200); r.app->off_wait_ms = 1000; r.app->off_gone_ms = 1000;
    auto sent = [&] { std::lock_guard<std::mutex> l(r.plat.pm); return r.plat.fetched.size(); }; auto on_card = [&] { return !r.mar.released(); };
    std::string s = "G28\n"; for (int i = 0; i < 300; i++) s += fmtf("G1 X%d Y%d E%d\n", 20 + i % 100, 20 + i % 90, i + 1);
    CHECK(wait([&] { return r.pr.state().nozzle < 40; }, 60000));
    // 正在加熱、溫度讀不到：手動按也不能關，而且卡片要還回去
    CHECK(op("\"temp\",\"nozzle\":210").status == 200); { const Reply x = op("\"off_now\""); CHECK(x.status != 200 && sent() == 0); } CHECK(op("\"temp\",\"nozzle\":0").status == 200); CHECK(op("\"temp\",\"bed\":60").status == 200); CHECK(op("\"off_now\"").status != 200 && sent() == 0); CHECK(op("\"temp\",\"bed\":0").status == 200); CHECK(wait([&] { return r.pr.state().nozzle < 40; }, 60000)); CHECK(on_card());
    // 溫度回報壞掉：舊的低溫不能算數。插座不在線上：不停機
    { r.pause_tick(); r.mar.panel_cmd("M104 S210"); r.mar.bad_temp = true; CHECK(op("\"off_now\"").status != 200 && sent() == 0 && !r.mar.killed); r.mar.bad_temp = false; r.mar.panel_cmd("M104 S0"); r.live = r.app.get(); CHECK(wait([&] { return r.pr.state().nozzle < 40 && r.pr.state().nozzle_set == 0; }, 60000)); }
    r.plat.offline = true; CHECK(op("\"off_now\"").status != 200 && sent() == 0 && !r.mar.killed && on_card() && !has(st(), "off_wait")); r.plat.offline = false; CHECK(op("\"temp\",\"nozzle\":30").status == 200 && op("\"temp\",\"nozzle\":0").status == 200);
    if (std_fw) {                              // 一般的 Marlin 不能保證不切斷列印：不提供，也不會自動關
      const Reply x = op("\"off_now\""); CHECK(x.status != 200 && has(x.body, "標準模式") && sent() == 0 && !r.mar.killed && on_card()); r.mar.rate_ = 20; CHECK(call(*r.api, "POST", "/api/upload?name=auto.gcode&print=1", s).status == 200); CHECK(idle()); CHECK(wait([&] { return !r.app->job().active; })); for (int i = 0; i < 25; i++) { r.app->notify_tick(); usleep(100000); } CHECK(sent() == 0 && !r.mar.killed && !has(st(), "off_in"));
    } else {
    // 印表機沒有停機、韌體太舊：都不關
    r.mar.no_kill = true; CHECK(op("\"off_now\"").status != 200 && sent() == 0 && !has(st(), "off_wait")); r.mar.no_kill = false; CHECK(idle()); r.mar.no_off = true; CHECK(has(op("\"off_now\"").body, "韌體太舊") && sent() == 0 && !r.mar.killed); r.mar.no_off = false;
    // 停機指令輪到之前剛好有人從螢幕開始列印：印表機自己拒絕，列印不受影響
    CHECK(call(*r.api, "POST", "/api/upload?name=race.gcode", s).status == 200); r.mar.rate_ = .2; r.mar.panel_race = true; { const int a = r.mar.starts; CHECK(op("\"off_now\"").status != 200); CHECK(r.mar.starts == a + 1 && r.mar.printing() && !r.mar.killed && sent() == 0 && !has(st(), "off_wait")); } CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); r.mar.rate_ = 3; CHECK(wait([&] { return r.pr.state().nozzle < 40; }, 60000));
    // 送出請求的同時有人想列印或加熱：一律擋下。從印表機螢幕重新載入卡片也開始不了
    CHECK(call(*r.api, "POST", "/api/upload?name=p.gcode", s).status == 200); std::atomic<int> tried{0}; const std::string real = [&] { std::string n; if (DIR *d = opendir(r.sd.c_str())) { while (dirent *e = readdir(d)) if (e->d_name[0] != '.') n = e->d_name; closedir(d); } return n; }(); CHECK(!real.empty());
    auto attack = [&] { tried++; std::thread([&] { CHECK(call(*r.api, "POST", "/api/upload?name=q.gcode&print=1", s).status != 200); CHECK(op("\"temp\",\"nozzle\":200").status != 200); CHECK(op("\"home\"").status != 200); }).join(); r.mar.panel_mount(); CHECK(!r.mar.panel_start(real)); r.mar.panel_cmd("M104 S200"); CHECK(r.mar.killed && !r.mar.printing() && r.mar.target() == 0); };
    r.plat.on_fetch = attack; const int st0 = r.mar.starts; { const Reply x = op("\"off_now\""); CHECK(x.status == 200 && tried == 1 && sent() == 1); } CHECK(r.mar.starts == st0 && has(st(), "\"off_wait\":1")); CHECK(call(*r.api, "POST", "/api/upload?name=q.gcode&print=1", s).status != 200);
    // 沒有真的斷電：說清楚；不會另外報一次「緊急停止」。重開印表機後一切照常
    CHECK(wait([&] { r.app->notify_tick(); return has(st(), "\"off_wait\":2"); })); r.app->notify_tick(); { std::lock_guard<std::mutex> l(r.plat.pm); CHECK(!r.plat.pushed.empty() && has(r.plat.pushed.back(), "還有電")); for (auto &p : r.plat.pushed) CHECK(!has(p, "需要你處理")); }
    { const Reply x = op("\"off_release\""); CHECK(x.status == 200 && has(x.body, "重開") == false && has(x.body, "關機再開機") && !has(st(), "off_wait")); } auto again = [&] { r.power_cycle(); return idle() && wait([&] { r.app->notify_tick(); return !has(st(), "off_wait"); }) && on_card() && wait([&] { return r.pr.state().has_temp; }); }; CHECK(again()); CHECK(op("\"temp\",\"nozzle\":30").status == 200 && op("\"temp\",\"nozzle\":0").status == 200);
    // 連不上插座：不確定有沒有收到，停在停機，不自動重送
    r.plat.on_fetch = nullptr; r.plat.fetch_result = 1; CHECK(op("\"off_now\"").status != 200 && has(st(), "off_wait") && r.mar.killed); r.plat.fetch_result = 0; usleep(1200000); r.app->notify_tick(); CHECK(sent() == 1); CHECK(again());
    r.plat.fetch_result = 2; { const Reply x = op("\"off_now\""); CHECK(x.status != 200 && has(x.body, "關機再開機") && !has(st(), "off_wait")); } r.plat.fetch_result = 0; CHECK(again());
    // 真的斷電又打開：自動解除
    r.plat.on_fetch = [&] { r.power_cycle(); }; CHECK(op("\"off_now\"").status == 200); CHECK(idle()); CHECK(wait([&] { r.app->notify_tick(); return !has(st(), "off_wait"); })); CHECK(on_card()); r.plat.on_fetch = nullptr;
    // 自動關：只送一次。沒收到也不重送，印表機停在安全的停機狀態，並通知使用者
    auto wait_auto = [&] { r.mar.rate_ = 20; CHECK(call(*r.api, "POST", "/api/upload?name=auto.gcode&print=1", s).status == 200); CHECK(wait([&] { r.app->notify_tick(); return has(st(), "off_wait") || r.mar.killed; }, 60000)); }; auto spin = [&] { for (int i = 0; i < 25; i++) { r.app->notify_tick(); usleep(100000); } };
    const size_t n0 = sent(); std::atomic<int> asked{0}; r.plat.on_fetch = [&] { asked++; }; r.plat.fetch_result = 1; wait_auto(); r.plat.fetch_result = 0; spin(); CHECK(asked == 1 && sent() == n0 && r.mar.killed && has(st(), "\"off_wait\":2")); CHECK(again());
    r.plat.on_fetch = [&] { r.power_cycle(); }; r.mar.rate_ = 20; CHECK(call(*r.api, "POST", "/api/upload?name=auto.gcode&print=1", s).status == 200); CHECK(wait([&] { r.app->notify_tick(); return sent() == n0 + 1; }, 60000)); CHECK(idle()); CHECK(wait([&] { r.app->notify_tick(); return !has(st(), "off_wait"); })); spin(); CHECK(sent() == n0 + 1);
    }
    // 沒印完也要照進度扣線材
    r.plat.on_fetch = nullptr; r.mar.rate_ = 1; CHECK(op("\"spool_save\",\"left\":500,\"use\":true").status == 200); { const std::string big = [&] { std::string z; for (int i = 0; i < 20; i++) z += s; return z + "; filament used [g] = 100\n"; }(); CHECK(call(*r.api, "POST", "/api/upload?name=big.gcode&print=1", big).status == 200); } CHECK(wait([&] { return r.app->job().meta && r.pr.state().pos > 8000; }, 40000)); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(wait([&] { return !r.app->job().active; })); { const std::string x = st(); const double g = left_g(x); if (!(g < 497 && g > 420)) printf("  剩 %g g\n", g); CHECK(g < 497 && g > 420); }
  }
  // 14：校正精靈與零件圖的保護
  for (int std_fw = 0; std_fw < 2; std_fw++) if (all || !strcmp(argv[2], std_fw ? "14s" : "14")) {
    Rig r(std_fw ? "keep1" : "keep0", 1); if (std_fw) { r.mar.old_fw = true; r.pr.disconnected(); r.pr.connected(); } cookie.clear();
    CHECK(call(*r.api, "POST", "/api/setup", "{\"ssid\":\"h\",\"wifi_pass\":\"12345678\",\"password\":\"password1\"}").status == 200); auto login = [&] { cookie.clear(); const Reply x = call(*r.api, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = x.cookie.substr(0, x.cookie.find(';')); }; login();
    auto op = [&](const std::string &b) { return call(*r.api, "POST", "/api/cmd", "{\"op\":" + b + "}"); }; auto st = [&] { return call(*r.api, "GET", "/api/state").body; }; auto stop = [&] { return call(*r.api, "POST", "/api/stop").status == 200; };
    auto idle = [&] { return wait([&] { const PState s = r.pr.state(); return s.ready && s.job == Job::Idle && !r.mar.printing(); }, 30000); }; CHECK(idle()); auto same = [&] { return r.mar.get("fx") == 40 && r.mar.get("fy") == 40 && r.mar.get("ap") == 1000; };
    auto tests = [&] { int n = 0; if (DIR *d = opendir(r.sd.c_str())) { while (dirent *e = readdir(d)) n += starts_with(e->d_name, "PF"); closedir(d); } return n; }; const std::string wj = r.fs + "/wizard.json", start = "\"wiz_start\",\"kind\":\"shaper\"";
    // 不知道床面大小、原點在中央：不能印
    r.mar.no_area = true; r.power_cycle(); CHECK(idle()); usleep(400000); CHECK(has(op(start).body, "床面多大")); CHECK(call(*r.api, "POST", "/api/settings", "{\"bed_x\":120,\"bed_y\":120}").status == 200); r.mar.origin = -110; CHECK(has(op(start).body, "原點")); r.mar.origin = 0; CHECK(op(start).status == 200); CHECK(stop() && idle()); CHECK(wait([&] { return !has(st(), "\"wiz\"") && same(); })); r.mar.no_area = false; r.power_cycle(); CHECK(idle()); CHECK(wait([&] { return r.pr.state().zero_origin; }));
    // 一般的 Marlin 刪檔時不管有沒有剛開始的列印：標準模式不在背景刪，板子重開也不碰卡片，要使用者按了才刪
    auto cleaned = [&] {
      if (!std_fw) return wait([&] { return tests() == 0; }, 40000);
      if (!wait([&] { return has(st(), "\"left\":"); })) return false;
      const int n = tests(); usleep(2500000); if (tests() != n || !n) return false;
      return clean(*r.app).ok && tests() == 0 && !has(st(), "\"left\":");
    };
    // 測試件用完就刪，也不能從清單直接印；檔名也不能拿來用
    CHECK(cleaned()); CHECK(op(start).status == 200 && tests() == 1); CHECK(wait([&] { return r.app->job().exact; })); const std::string tf = r.app->job().sfn; const uint32_t tz = r.app->job().size; CHECK(stop() && idle()); CHECK(op(fmtf("\"start\",\"file\":\"%s\",\"size\":%u", tf.c_str(), (unsigned)tz)).status != 200); CHECK(!has(call(*r.api, "GET", "/api/history").body, ("\"file\":\"" + tf).c_str())); CHECK(call(*r.api, "POST", "/api/upload?name=pfshaper.gco", "G1 X1 Y1 E1\n").status != 200); CHECK(cleaned());
    // 參數還沒還原時，任何會存檔的動作都要先還原
    for (const char *o : {"\"level\"", "\"save\"", "\"gcode\",\"line\":\"M500\""}) { CHECK(op(start).status == 200); CHECK(wait([&] { return r.mar.get("ap") == 2000; }, 20000)); { r.pause_tick(); CHECK(stop() && idle()); CHECK(op(o).status == 200); CHECK(same() && r.mar.saved("ap") == 1000 && r.mar.saved("fx") == 40); r.live = r.app.get(); } CHECK(wait([&] { return !has(st(), "\"wiz\""); })); }
    // 紀錄寫不進去：不能說已經還原，也不能讓人選；之後恢復正常
    CHECK(op(start).status == 200); CHECK(wait([&] { return r.mar.get("ap") == 2000; }, 20000)); chmod(r.fs.c_str(), 0555); r.mar.rate_ = 100; CHECK(wait([&] { return !r.app->job().active; }, 30000)); usleep(800000); CHECK(!has(st(), "\"state\":\"choose\"")); CHECK(op("\"home\"").status != 200); chmod(r.fs.c_str(), 0755); CHECK(wait([&] { return has(st(), "\"state\":\"choose\""); }, 20000)); CHECK(same());
    // 舊畫面的選擇不能用在新的一次；選好後紀錄清不掉，重開也不會把選的值改回去
    CHECK(op("\"wiz_pick\",\"x\":0,\"id\":12345").status != 200 && op("\"wiz_cancel\",\"id\":12345").status != 200); chmod(r.fs.c_str(), 0555); { const Reply x = op("\"wiz_pick\",\"x\":0"); CHECK(x.status == 200 && has(x.body, "還沒存進板子")); } CHECK(r.mar.get("fx") == 20 && r.mar.saved("fx") == 20); r.reboot_esp([&] { chmod(r.fs.c_str(), 0755); }); login(); CHECK(idle()); r.mar.rate_ = 50; CHECK(call(*r.api, "POST", "/api/upload?name=n.gcode&print=1", "G1 X1 Y1 E1\nG1 X2 Y2 E2\n").status == 200); CHECK(idle()); CHECK(r.mar.get("fx") == 20); if (has(st(), "\"wiz\"")) CHECK(op("\"wiz_cancel\"").status == 200);
    // 紀錄壞掉：請印表機讀回存好的設定
    r.mar.panel_cmd("M593 X F99"); r.reboot_esp([&] { std::ofstream(wj) << "{\"kind\":0,"; }); login(); CHECK(idle()); CHECK(wait([&] { return r.mar.get("fx") == 20 && !has(st(), "\"wiz\"") && !exists(wj); }));
    // 紀錄少了內容：不能當成已經還原
    for (const char *j : {"{}", "{\"id\":5,\"kind\":0,\"st\":1,\"dirty\":true,\"vals\":[20,30],\"old\":[40,40],\"n\":4,\"cmds\":[\"M593 X F40.00 D0.150\",\"M593 Y F40.00 D0.150\"]}", "{\"id\":5,\"kind\":0,\"st\":2,\"dirty\":false}"}) { r.mar.panel_cmd("M593 X F99"); r.mar.panel_cmd("M204 P2000"); r.reboot_esp([&] { std::ofstream(wj) << j; }); login(); CHECK(idle()); CHECK(wait([&] { return r.mar.get("fx") == 20 && r.mar.get("ap") == 1000 && !has(st(), "\"wiz\"") && !exists(wj); })); }
    // 設定的床面比印表機說的大：以小的為準
    CHECK(call(*r.api, "POST", "/api/settings", "{\"bed_x\":400,\"bed_y\":400}").status == 200); CHECK(op(start).status == 200); { std::string g; double my = 0; if (DIR *d = opendir(r.sd.c_str())) { while (dirent *e = readdir(d)) if (starts_with(e->d_name, "PF")) read_file(r.sd + "/" + e->d_name, g, 9000000); closedir(d); } std::stringstream x(g); for (std::string l; std::getline(x, l);) { const size_t p = l.find(" Y"); if (starts_with(l, "G1") && p != std::string::npos) my = std::max(my, atof(l.c_str() + p + 2)); } CHECK(my > 50 && my <= r.pr.state().area_y); } CHECK(stop() && idle()); CHECK(wait([&] { return !has(st(), "\"wiz\""); }));
    // 前一個測試檔還刪不掉：不能開始另一種測試而忘了它
    { r.pause_tick(); const int left = tests(); if (left) { chmod(r.sd.c_str(), 0555); CHECK(has(op("\"wiz_start\",\"kind\":\"advance\"").body, "刪不掉")); chmod(r.sd.c_str(), 0755); } CHECK(op("\"wiz_start\",\"kind\":\"advance\"").status == 200 && tests() == 1); r.live = r.app.get(); CHECK(stop() && idle()); CHECK(wait([&] { return !has(st(), "\"wiz\""); })); }
    CHECK(op("\"wiz_start\",\"kind\":\"advance\",\"lo\":0,\"hi\":2.5").status != 200);
    if (std_fw) continue;
    // 刪檔後同名同大小的新檔案換不乾淨，重開之後也不能配到舊圖
    std::string a = "G1 X01 Y01 E1\n", b = "G1 X99 Y99 E2\n", sf; for (int i = 0; i < 6; i++) { a += a; b += b; } auto up = [&](const std::string &s) { CHECK(r.app->upload_begin("cube.gcode", s.size()).ok); CHECK(r.app->upload_write(s.data(), s.size())); return r.app->upload_finish(false, &sf); };
    r.mar.rate_ = .1; CHECK(up(a).ok); const std::string was = sf; r.reboot_esp(); login(); CHECK(idle()); CHECK(r.app->delete_file(was).ok); CHECK(!r.app->meta_for(was, a.size())); CHECK(up(a).ok); r.reboot_esp(); login(); CHECK(idle());
    r.port.names = 0; r.port.name_hook = [&](int n) { if (n == 2) chmod(r.sd.c_str(), 0555); return n < 2; }; CHECK(!up(b).ok); r.port.name_hook = nullptr; chmod(r.sd.c_str(), 0755); r.reboot_esp(); login(); CHECK(idle()); CHECK(!r.app->meta_for(was, a.size())); CHECK(up(b).ok); { auto m = r.app->meta_for(sf, b.size()); CHECK(m && m->max_x == 99); } CHECK(!exists(r.fs + "/nometa.json"));
  }
  // 15：第 10 輪審查找到的問題
  if (all || !strcmp(argv[2], "15")) {
    std::vector<std::thread> ts; auto part = [&](std::function<void()> f) { ts.emplace_back(std::move(f)); };
    auto ready = [](Rig &r, bool std_fw) { if (std_fw) { r.mar.old_fw = true; r.pr.disconnected(); r.pr.connected(); } return wait([&] { const PState s = r.pr.state(); return s.ready && s.job == Job::Idle && s.has_temp && s.link == (std_fw ? Link::Std : Link::Ok); }, 15000); };
    auto put = [](Rig &r, const std::string &f, const char *body) { std::ofstream(r.sd + "/" + f) << body; r.mar.sfn_of(f); };
    const std::string A = [] { std::string a = "G1 X1 Y1 E1\n"; for (int i = 0; i < 9; i++) a += a; return a; }();
    auto up = [&](Rig &r, const std::string &n, bool p, std::string *sf) { OpResult x = r.app->upload_begin(n, A.size()); if (!x.ok) return x; if (!r.app->upload_write(A.data(), A.size())) { x = {false, r.app->upload_why()}; r.app->upload_abort(); return x; } return r.app->upload_finish(p, sf); };
    part([&] {      // 暫停的 ok 和「Not SD printing」一起到：是暫停，不是印完，不能開始另一個列印
      Rig r("pause", .02); CHECK(ready(r, true)); r.pause_tick(); std::string sf; CHECK(up(r, "a.gcode", true, &sf).ok); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); r.mar.quiet_pause = true;
      r.hook([&](const std::string &x) { if (has(x, "M25")) r.glue = true; }); const uint32_t job = r.pr.state().job_id; CHECK(r.app->pause(job).ok); CHECK(!r.glue && r.pr.state().job == Job::Paused); r.hook(nullptr);
      CHECK(!r.app->start_file(sf, 0).ok && r.mar.starts == 1); usleep(2500000); CHECK(r.pr.state().job == Job::Paused && r.pr.state().job_id == job); CHECK(r.app->resume(job).ok); CHECK(wait([&] { return r.mar.printing(); }));
      // ok 沒收到：之後的回報不能當成印完
      const int ns = r.mar.starts; r.hook([&](const std::string &x) { if (has(x, "M25")) r.drop = true; }); CHECK(!r.app->pause(job).ok || r.pr.state().job == Job::Paused); CHECK(!r.drop && !r.mar.printing()); r.hook(nullptr); CHECK(wait([&] { return r.pr.state().job == Job::Paused; }, 40000)); CHECK(!r.app->start_file(sf, 0).ok && r.mar.starts == ns);
      CHECK(r.pr.stop_print(job)); CHECK(wait([&] { return r.pr.state().job == Job::Idle; }));
    });
    part([&] {      // 暫停還在排隊時又往前印了一段：不能因此忘了正在暫停
      Rig r("queued", .02); CHECK(ready(r, true)); r.pause_tick(); std::string sf; CHECK(up(r, "a.gcode", true, &sf).ok); CHECK(wait([&] { return r.pr.state().job == Job::Printing && r.pr.state().pos; })); r.mar.quiet_pause = true;
      r.hook([&](const std::string &x) { if (has(x, "M25")) r.glue = true; }); const PState s0 = r.pr.state(); r.hold = true; CHECK(wait([&] { return r.held.load(); })); std::atomic<bool> ok{false}; std::thread t([&] { ok = r.app->pause(s0.job_id).ok; });
      CHECK(wait([&] { return r.pr.state().pos > s0.pos + 20; })); r.hold = false; t.join(); CHECK(ok && r.pr.state().job == Job::Paused); CHECK(!r.app->start_file(sf, 0).ok && r.mar.starts == 1);
    });
    for (int mode = 0; mode < 2; mode++) part([&, mode] {      // 第一個暫停的回答沒收到，又按一次（同時按，或等逾時再按）：不能忘了可能已經暫停
      Rig r(mode ? "again1" : "again0", .02); CHECK(ready(r, true)); r.pause_tick(); std::string sf; CHECK(up(r, "a.gcode", true, &sf).ok); CHECK(wait([&] { return r.pr.state().job == Job::Printing && r.pr.state().pos; })); r.mar.quiet_pause = true; const uint32_t job = r.pr.state().job_id;
      std::atomic<int> n{0}; r.hook([&](const std::string &x) { if (has(x, "M25") && !n++) r.drop = true; }); auto ask = [&] { r.app->pause(job); };
      std::thread a(ask); CHECK(wait([&] { return n && !r.drop && !r.mar.printing(); })); if (mode) CHECK(r.pr.pause_print(1, job) == CmdStatus::Pending); else usleep(300000); std::thread b(ask);
      for (int i = 0; i < 100; i++) { CHECK(r.pr.state().job != Job::Idle); usleep(20000); } CHECK(!r.app->start_file(sf, 0).ok && r.mar.starts == 1); a.join(); b.join(); CHECK(wait([&] { return r.pr.state().job == Job::Paused; }, 30000)); CHECK(!r.app->start_file(sf, 0).ok && r.mar.starts == 1); r.hook(nullptr); CHECK(r.app->resume(job).ok && r.mar.starts == 1);
    });
    part([&] {      // 沒有回答之後重新對齊、還沒看到回報時又按一次：同樣不能忘
      Rig r("again2", .02); CHECK(ready(r, true)); r.pause_tick(); std::string sf; CHECK(up(r, "a.gcode", true, &sf).ok); CHECK(wait([&] { return r.pr.state().job == Job::Printing && r.pr.state().pos; })); r.mar.input("M27 S0\n", 7); r.mar.quiet_pause = true; const uint32_t job = r.pr.state().job_id;
      std::atomic<int> n{0}; r.hook([&](const std::string &x) { if (has(x, "M25") && !n++) r.drop = true; }); r.app->pause(job); CHECK(!r.mar.printing()); CHECK(r.pr.state().job != Job::Idle);
      if (r.pr.state().job == Job::Printing) r.app->pause(job); CHECK(wait([&] { return r.pr.state().job == Job::Paused; }, 40000)); CHECK(!r.app->start_file(sf, 0).ok && r.mar.starts == 1); r.hook(nullptr);
    });
    part([&] {      // 暫停送到之前就印完了：是印完，不能卡在暫停
      Rig r("eof", .5); CHECK(ready(r, true)); r.pause_tick(); std::string sf; CHECK(up(r, "a.gcode", true, &sf).ok); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); r.hook([&](const std::string &x) { if (has(x, "M25")) CHECK(!r.mar.printing()); });
      r.hold = true; CHECK(wait([&] { return r.held.load(); })); const uint32_t job = r.pr.state().job_id; r.mar.input("M27 S0\n", 7); std::string msg; std::thread t([&] { msg = r.app->pause(job).msg; }); CHECK(wait([&] { return !r.mar.printing(); }, 20000)); usleep(100000); r.hold = false; t.join(); CHECK(wait([&] { return r.pr.state().job == Job::Idle; })); CHECK(!r.mar.printing()); if (has(msg, "沒有連線")) puts(msg.c_str()); CHECK(!has(msg, "沒有連線"));
    });
    auto cfg = [](Rig &r) { auto c = r.app->settings(); c.off_url = "http://10.0.0.9/off"; c.off_on = true; CHECK(r.app->save_settings(c, false)); };
    auto fetched = [](Rig &r) { std::lock_guard<std::mutex> l(r.plat.pm); return r.plat.fetched.size(); };
    part([&] {      // 關電源的要求還沒輪到，印表機就因為別的原因停機：是緊急狀況，不能關插座
      Rig r("emerg", 1); CHECK(ready(r, false)); r.pause_tick(); cfg(r); r.hook([&](const std::string &x) { if (has(x, "M7992")) { r.mar.panel_cmd("M104 S210"); r.mar.input("M112\n", 5); } });
      const OpResult x = r.app->control("off_now", nullptr); CHECK(!x.ok && fetched(r) == 0 && !r.app->off_waiting()); CHECK(wait([&] { return r.pr.state().halted; })); bool push; CHECK(has(r.app->attention(r.pr.state(), push), "關機再開機") && push);
    });
    part([&] {      // 另一台主機正在列印：沒有開著的 SD 檔案，也要拒絕
      Rig r("host", 1); CHECK(ready(r, false)); r.pause_tick(); cfg(r); r.mar.serial_job = true; CHECK(!r.app->control("off_now", nullptr).ok && !r.mar.killed && fetched(r) == 0); r.mar.serial_job = false; CHECK(r.app->control("off_now", nullptr).ok && r.mar.killed && fetched(r) == 1);
    });
    part([&] {      // 印表機正在忙，停機要求晚了才執行：不關插座，也要說清楚為什麼停機
      Rig r("late", 1); CHECK(ready(r, false)); r.pause_tick(); cfg(r); r.hook([&](const std::string &x) { if (has(x, "M7992")) { r.slow = true; r.mar.panel_cmd("G28"); } });
      for (int other = 0; other < 2; other++) {      // 等的時候又真的緊急停機：要說真正的原因
      if (other) { r.power_cycle(); CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle && r.pr.state().has_temp; })); r.hook([&](const std::string &x) { if (has(x, "M7992")) { r.slow = true; r.mar.panel_cmd("G28"); } }); }
      CHECK(!r.app->control("off_now", nullptr).ok && fetched(r) == 0 && !r.app->off_waiting()); r.hook(nullptr); if (other) { r.mar.input("M112\n", 5); CHECK(wait([&] { return r.pr.state().halted; })); r.slow = false; bool push; CHECK(!has(r.app->attention(r.pr.state(), push), "插座") && push && fetched(r) == 0); continue; }
      CHECK(wait([&] { r.app->notify_tick(); return r.pr.state().halted; }, 30000)); r.slow = false; bool push; CHECK(has(r.app->attention(r.pr.state(), push), "插座沒有關") && push && fetched(r) == 0);
      }
      r.power_cycle(); CHECK(wait([&] { return r.pr.state().ready && r.pr.state().job == Job::Idle; })); r.app->notify_tick(); r.mar.input("M112\n", 5); CHECK(wait([&] { return r.pr.state().halted; })); bool push; CHECK(!has(r.app->attention(r.pr.state(), push), "插座"));
    });
    part([&] {      // 強化版韌體沒有的功能，包在裡面執行也要說不支援
      Rig r("unsup", 1); CHECK(ready(r, false)); r.pause_tick(); r.mar.no_tune = true; const CmdResult x = r.pr.idle_cmd("M900"); CHECK(!x.ok() && x.refused == "unsupported"); r.mar.no_tune = false; CHECK(r.pr.idle_cmd("M900").ok());
    });
    part([&] {      // 清單讀不完整：不能當成已經刪掉。之後出現也不能印，重新傳完才行
      Rig r("susp", 5); CHECK(ready(r, true)); std::string sf; CHECK(up(r, "a.gcode", false, &sf).ok); const std::string full = r.sd + "/" + sf; r.pause_tick(); r.reboot_esp([&] { std::ofstream(r.fs + "/partial.txt") << sf; }); r.pause_tick(); CHECK(ready(r, true)); OpResult res;
      CHECK(!has(r.app->files_json(true, res), sf.c_str())); chmod(r.sd.c_str(), 0); clean(*r.app); chmod(r.sd.c_str(), 0755); CHECK(!exists(r.fs + "/partial.txt") && exists(full));
      for (int i = 0; i < 2; i++) { CHECK(!has(r.app->files_json(true, res), ("\"file\":\"" + sf).c_str())); CHECK(has(r.app->state_json(), ("\"left\":\"" + sf).c_str())); for (auto &n : {sf, lower(sf), "/" + sf}) CHECK(!r.app->start_file(n, 9).ok); if (!i) { r.reboot_esp(); r.pause_tick(); if (!ready(r, true)) CHECK(r.app->control("still_idle", nullptr).ok); } }
      CHECK(r.mar.starts == 0); CHECK(up(r, "a.gcode", false, &sf).ok); CHECK(!exists(r.fs + "/suspect.txt") && has(r.app->files_json(true, res), ("\"file\":\"" + sf).c_str()) && !has(r.app->state_json(), "\"left\":"));
      // 使用者按刪除：真的刪掉才解除
      r.reboot_esp([&] { std::ofstream(r.fs + "/suspect.txt") << lower(sf) << "\n"; }); r.pause_tick(); if (!ready(r, true)) CHECK(r.app->control("still_idle", nullptr).ok); r.app->files_json(true, res); CHECK(clean(*r.app).ok && !exists(full) && !exists(r.fs + "/suspect.txt") && !has(r.app->state_json(), "\"left\":"));
    });
    part([&] {      // 紀錄讀不到：不知道是哪個檔案，先都不能印；使用者清除之後才恢復
      Rig r("lost", 5); CHECK(ready(r, true)); put(r, "LEFT0001.GCO", "G1 X8 Y8 E1\n"); const std::string mark = r.fs + "/partial.txt"; r.reboot_esp([&] { std::ofstream(mark) << "LEFT0001.GCO"; chmod(mark.c_str(), 0); }); r.pause_tick(); CHECK(ready(r, true)); OpResult res; r.app->files_json(true, res);
      CHECK(has(r.app->state_json(), "\"left\":\"?\"")); CHECK(has(r.app->start_file("LEFT0001.GCO", 12).msg, "紀錄") && r.mar.starts == 0); std::string sf; CHECK(!up(r, "a.gcode", true, &sf).ok); chmod(mark.c_str(), 0644); CHECK(has(r.app->start_file("LEFT0001.GCO", 12).msg, "沒有傳完")); chmod(mark.c_str(), 0);
      CHECK(!clean(*r.app).ok);      // 按下時畫面還是舊的：不動作，先換成新的畫面
      const OpResult x = clean(*r.app); CHECK(x.ok && has(x.msg, "重新上傳")); CHECK(!has(r.app->state_json(), "\"left\":") && up(r, "a.gcode", false, &sf).ok);
    });
    part([&] {      // 紀錄壞了或滿了：先都不能印，清除之後才恢復。清除紀錄不會刪檔案
      Rig r("torn", 5); CHECK(ready(r, true)); put(r, "LEFT0001.GCO", "G1 X8 Y8 E1\n"); const std::string sus = r.fs + "/suspect.txt", mark = r.fs + "/partial.txt"; OpResult res; std::string sf, many; for (int i = 0; i < 64; i++) many += fmtf("old%05d.gco\n", i);
      for (int k = -1; k < 3; k++) { r.pause_tick(); r.reboot_esp([&] { std::ofstream(sus) << (k < 0 ? "" : k == 0 ? "left0001.gco" : k == 1 ? "LEFT0001.GCO\n" : many.c_str()); if (k == 2) std::ofstream(mark) << "NEW00001.GCO"; }); r.pause_tick(); CHECK(ready(r, true)); r.app->files_json(true, res);
        CHECK(has(r.app->state_json(), "\"left\":\"?\"") && !r.app->start_file("LEFT0001.GCO", 12).ok && !up(r, "a.gcode", false, &sf).ok && r.mar.starts == 0); CHECK(clean(*r.app).ok && !exists(sus) && exists(r.sd + "/LEFT0001.GCO")); }
      CHECK(has(r.app->state_json(), "\"left\":\"NEW00001.GCO\"")); CHECK(has(clean(*r.app).msg, "不能確定")); CHECK(up(r, "a.gcode", false, &sf).ok);
    });
    part([&] {      // 兩個要處理的檔案：一次只刪畫面上說的那一個
      Rig r("two", 5); CHECK(ready(r, true)); put(r, "ABCE1234.GCO", "G1 X8 Y8 E1\n"); put(r, "XYZF5678.GCO", "G1 X8 Y8 E1\n"); r.pause_tick(); r.reboot_esp([&] { std::ofstream(r.fs + "/partial.txt") << "ABCE1234.GCO"; std::ofstream(r.fs + "/suspect.txt") << "xyzf5678.gco\n"; }); r.pause_tick(); CHECK(ready(r, true)); OpResult res; r.app->files_json(true, res);
      auto del = [&](const char *f) { cJSON *j = cJSON_CreateObject(); cJSON_AddStringToObject(j, "file", f); const OpResult x = r.app->control("clean_left", j); cJSON_Delete(j); return x.ok; };
      CHECK(!r.app->control("clean_left", nullptr).ok && exists(r.sd + "/ABCE1234.GCO")); CHECK(!del("XYZF5678.GCO")); CHECK(del("ABCE1234.GCO") && !exists(r.sd + "/ABCE1234.GCO") && exists(r.sd + "/XYZF5678.GCO")); CHECK(!del("ABCE1234.GCO")); CHECK(has(r.app->state_json(), "\"left\":\"XYZF5678.GCO\"")); CHECK(del("XYZF5678.GCO") && !exists(r.sd + "/XYZF5678.GCO") && !has(r.app->state_json(), "\"left\":"));
    });
    part([&] {      // 重新傳好了，紀錄卻改不掉：標準模式算失敗並刪掉；強化模式可以印，也會解除
      Rig r("keep", 5); CHECK(ready(r, true)); r.pause_tick(); std::string sf; OpResult res; CHECK(up(r, "a.gcode", false, &sf).ok); const std::string sus = r.fs + "/suspect.txt", two = lower(sf) + "\nother001.gco\n"; r.reboot_esp([&] { std::ofstream(sus) << two; }); r.pause_tick(); if (!ready(r, true)) CHECK(r.app->control("still_idle", nullptr).ok);
      CHECK(system(("mkdir '" + sus + ".new'").c_str()) == 0); CHECK(!up(r, "a.gcode", false, &sf).ok); rmdir((sus + ".new").c_str()); CHECK(!has(r.app->files_json(true, res), sf.c_str())); CHECK(up(r, "a.gcode", false, &sf).ok && has(r.app->files_json(true, res), sf.c_str()));
      Rig e("keep2", 5); CHECK(ready(e, false)); e.pause_tick(); CHECK(up(e, "b.gcode", false, &sf).ok); e.reboot_esp([&] { std::ofstream(e.fs + "/suspect.txt") << lower(sf) << "\n"; }); e.pause_tick(); CHECK(ready(e, false)); CHECK(!has(e.app->files_json(true, res), ("\"file\":\"" + sf).c_str())); CHECK(up(e, "b.gcode", false, &sf).ok && has(e.app->files_json(true, res), ("\"file\":\"" + sf).c_str()) && !exists(e.fs + "/suspect.txt"));
      // 兩種紀錄都有這個檔名、又改不掉：這段期間可以用，重讀紀錄也不會又被擋或被刪；之後自動補寫
      const std::string es = e.fs + "/suspect.txt"; e.reboot_esp([&] { std::ofstream(es) << lower(sf) << "\nother001.gco\n"; std::ofstream(e.fs + "/partial.txt") << sf; }); e.pause_tick(); CHECK(ready(e, false)); CHECK(system(("mkdir '" + es + ".new'").c_str()) == 0);
      { const OpResult x = up(e, "b.gcode", false, &sf); CHECK(x.ok && has(x.msg, "還沒存進")); } CHECK(has(e.app->files_json(true, res), ("\"file\":\"" + sf).c_str()) && !has(e.app->state_json(), "\"left\":")); clean(*e.app); CHECK(exists(e.sd + "/b.gcode")); CHECK(has(e.app->files_json(true, res), ("\"file\":\"" + sf).c_str()));
      rmdir((es + ".new").c_str()); e.live = e.app.get(); CHECK(wait([&] { std::ifstream f(es); std::stringstream x; x << f.rdbuf(); return x.str() == "other001.gco\n"; }, 20000)); CHECK(!exists(e.fs + "/partial.txt"));
    });
    part([&] {      // 紀錄還沒清掉的完整檔案，換成一般的 Marlin 又重傳同名、傳到一半：不能印，要刪掉
      for (int m = 0; m < 2; m++) {
        Rig r(m ? "reuse1" : "reuse0", 5); CHECK(ready(r, false)); r.pause_tick(); const std::string sfn = "ABC0C1BA.GCO", sus = r.fs + "/suspect.txt", mark = r.fs + "/partial.txt"; std::string sf, body = "G1 X1 Y1 E1\n"; for (int i = 0; i < 6; i++) body += body;
        r.reboot_esp([&] { std::ofstream(sus) << lower(sfn) << "\nother001.gco\n"; }); r.pause_tick(); CHECK(ready(r, false)); if (m) CHECK(!mkdir((sus + ".new").c_str(), 0755));
        CHECK(r.app->upload_begin(sfn, body.size(), -1, true).ok && r.app->upload_write(body.data(), body.size())); { const OpResult x = r.app->upload_finish(false, &sf); CHECK(x.ok && sf == sfn && has(x.msg, "還沒存進") == !!m); }
        r.mar.old_fw = true; r.pr.disconnected(); r.pr.connected(); CHECK(ready(r, true)); CHECK(r.app->upload_begin("ABCE1234.GCO", body.size()).ok && r.app->upload_write(body.data(), body.size() / 2)); { std::ifstream f(mark); std::string n; f >> n; CHECK(n == sfn); }
        r.app->upload_abort(); OpResult res; CHECK(!has(r.app->files_json(true, res), ("\"file\":\"" + sfn).c_str())); CHECK(!r.app->start_file(sfn, 0).ok && r.mar.starts == 0); CHECK(!exists(r.sd + "/" + sfn) || has(r.app->state_json(), "\"left\":"));
      }
    });
    part([&] {      // 剛傳完時一時讀不到紀錄：讀得到之後，完整的檔案不能又被當成沒傳完
      for (int m = 0; m < 2; m++) {
        Rig r(m ? "blind1" : "blind0", 5); CHECK(ready(r, false)); r.pause_tick(); std::string sf; OpResult res; CHECK(up(r, "b.gcode", false, &sf).ok); const std::string rec = r.fs + (m ? "/suspect.txt" : "/partial.txt");
        r.reboot_esp([&] { std::ofstream(rec) << (m ? lower(sf) + "\nother001.gco\n" : sf); }); r.pause_tick(); CHECK(ready(r, false)); std::string body = "G1 X2 Y2 E1\n"; for (int i = 0; i < 6; i++) body += body;
        CHECK(r.app->upload_begin("b.gcode", body.size(), -1, true).ok && r.app->upload_write(body.data(), body.size())); chmod(rec.c_str(), 0); { const OpResult x = r.app->upload_finish(false, &sf); CHECK(x.ok && has(x.msg, "還沒存進")); }
        CHECK(!r.app->start_file(sf, 0).ok); chmod(rec.c_str(), 0644); r.app->files_json(true, res); CHECK(has(r.app->files_json(true, res), ("\"file\":\"" + sf).c_str())); clean(*r.app); CHECK(exists(r.sd + "/b.gcode"));
        r.live = r.app.get(); CHECK(wait([&] { std::ifstream f(rec); std::stringstream x; x << f.rdbuf(); return x.str() == (m ? "other001.gco\n" : ""); }, 20000)); r.pause_tick(); const OpResult x = r.app->start_file(sf, 0); if (!x.ok) puts(x.msg.c_str()); CHECK(x.ok);
      }
    });
    part([&] {      // 兩個人一起按暫停，先等不下去的把還沒送出的指令收回：另一個也要馬上知道沒有送出
      Rig r("share", .02); CHECK(ready(r, true)); r.pause_tick(); std::string sf; CHECK(up(r, "a.gcode", true, &sf).ok); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); r.mar.quiet_pause = true; const uint32_t job = r.pr.state().job_id;
      r.hold = true; CHECK(wait([&] { return r.held.load(); })); std::atomic<int> sent{0}; r.hook([&](const std::string &x) { if (has(x, "M25")) sent++; }); CmdStatus x, y; std::thread p([&] { x = r.pr.pause_print(300, job); }); usleep(100000); std::thread q([&] { y = r.pr.pause_print(5000, job); }); p.join(); q.join();
      r.hold = false; CHECK(x == CmdStatus::NotSent && y == CmdStatus::NotSent); usleep(300000); r.hook(nullptr); CHECK(!sent && r.mar.printing());
    });
    part([&] {      // 第一次暫停的回答不見了，又按一次還在排隊時確認已經暫停：有人按了繼續之後，不能再被舊的暫停停住
      Rig r("late", .02); CHECK(ready(r, true)); r.pause_tick(); std::string sf; CHECK(up(r, "a.gcode", true, &sf).ok); CHECK(wait([&] { return r.pr.state().job == Job::Printing && r.pr.state().pos; })); r.mar.quiet_pause = true; const uint32_t job = r.pr.state().job_id;
      std::atomic<bool> lost{false}, stuck{false}, block{true}; std::atomic<int> sent{0};
      r.hook([&](const std::string &x) { if (has(x, "M25")) { if (!sent++) { r.drop = true; lost = true; } } else if (has(x, "M7999") && lost && !stuck.exchange(true)) while (block) usleep(1000); });
      CHECK(!r.app->pause(job).ok); CHECK(wait([&] { return stuck.load(); })); CHECK(r.app->pause(job).ok && r.pr.state().job == Job::Paused); r.mar.panel_cmd("M24"); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); block = false; usleep(1500000); r.hook(nullptr);
      CHECK(sent == 1 && r.mar.printing() && r.pr.state().job == Job::Printing);
    });
    part([&] {      // 等暫停的時候列印換了一個：前一個等不下去時，只能收回自己的，下一個列印的暫停照樣要送出
      Rig r("next", .02); CHECK(ready(r, false)); r.pause_tick(); std::string sf; CHECK(up(r, "a.gcode", true, &sf).ok); CHECK(wait([&] { return r.pr.state().job == Job::Printing; })); const uint32_t job = r.pr.state().job_id;
      std::atomic<bool> in{false}, go{false}; r.hook([&](const std::string &x) { if (has(x, "M7999") && !in.exchange(true)) { r.hold = true; while (!go) usleep(1000); } });
      std::thread f([&] { r.pr.refresh(); }); CHECK(wait([&] { return in.load(); })); CmdStatus x, y; std::thread p([&] { x = r.pr.pause_print(1500, job); }); usleep(100000); r.mar.panel_cmd("M524"); CHECK(r.mar.panel_start("a.gcode")); go = true; f.join();
      CHECK(wait([&] { return r.held.load() && r.pr.state().job == Job::Printing && r.pr.state().job_id != job; }, 1200)); const uint32_t next = r.pr.state().job_id; std::thread q([&] { y = r.pr.pause_print(6000, next); }); p.join(); usleep(100000); r.hold = false; q.join(); r.hook(nullptr);
      CHECK(next != job && x == CmdStatus::NotSent && y == CmdStatus::Ok && r.pr.state().job == Job::Paused);
    });
    part([&] {      // 卡片上檔案很多：還是能傳新的。用過的測試件不會出現在清單裡
      Rig r("many", 20); CHECK(ready(r, true)); r.pause_tick(); put(r, "PFSHAPER.GCO", "G1 X1 Y1 E1\n"); OpResult res; CHECK(!has(r.app->files_json(true, res), "PFSHAPER")); for (int i = 0; i < 620; i++) put(r, fmtf("N%d.GCO", 10000 + i), "G1\n"); std::string sf; const OpResult x = up(r, "cube.gcode", false, &sf); if (!x.ok) puts(x.msg.c_str()); CHECK(x.ok);
    });
    for (auto &t : ts) t.join();
  }
  // 16：線材、佇列、保養、花費、第一層通知與照片
  if (all || !strcmp(argv[2], "16")) {
    cookie.clear(); Rig r("t16", 20); auto login = [&] { cookie.clear(); const Reply x = call(*r.api, "POST", "/api/login", "{\"password\":\"password1\"}"); cookie = x.cookie.substr(0, x.cookie.find(';')); };
    auto op = [&](const std::string &j) { return call(*r.api, "POST", "/api/cmd", "{\"op\":" + j + "}"); }; auto good = [&](const std::string &j) { const Reply x = op(j); if (x.status != 200) puts(x.body.c_str()); return x.status == 200; };
    auto get = [&](const char *u) { return call(*r.api, "GET", std::string("/api/") + u).body; }; auto st = [&] { return get("state"); }; auto set = [&](const std::string &j) { return call(*r.api, "POST", "/api/settings", j).status; };
    auto idle = [&] { return wait([&] { const PState s = r.pr.state(); return s.ready && s.job == Job::Idle && !r.mar.printing() && !r.app->job().active; }, 60000); };
    auto count = [&](const char *x) { for (int i = 0; i < 6; i++) r.app->notify_tick(); int n = 0; std::lock_guard<std::mutex> l(r.plat.pm); for (auto &p : r.plat.pushed) n += has(p, x); return n; };
    auto photos = [&] { count(""); std::lock_guard<std::mutex> l(r.plat.pm); return r.plat.photos; }; auto forget = [&] { std::lock_guard<std::mutex> l(r.plat.pm); r.plat.pushed.clear(); r.plat.photos.clear(); };
    auto num = [](const std::string &s, const char *k, size_t from = 0) { const size_t p = s.find(k, from); return p == std::string::npos ? -999 : atof(s.c_str() + p + strlen(k)); };
    // 100 g、PETG、三層
    auto file = [](int per, const char *mat = "PETG") { std::string s = "G28\nM104 S0\nM140 S0\n"; for (int k = 0; k < 3; k++) { s += fmtf(";LAYER_CHANGE\nG1 Z%.1f\n", .2 + k * .2); for (int i = 0; i < per; i++) s += fmtf("G1 X%d Y%d E%d\n", 20 + i % 90, 20 + i % 80, i + 1); } return s + "; filament used [g] = 100\n; filament_type = " + mat + "\n; estimated printing time (normal mode) = 1h 0m 0s\n"; };
    auto put = [&](const char *n, const std::string &g, bool print) { return call(*r.api, "POST", std::string("/api/upload?name=") + n + (print ? "&print=1" : ""), g); };
    CHECK(idle()); CHECK(call(*r.api, "POST", "/api/setup", "{\"ssid\":\"x\",\"password\":\"password1\"}").status == 200); login();
    for (const char *u : {"/api/spools", "/api/queue"}) { const std::string c = cookie; cookie.clear(); CHECK(call(*r.api, "GET", u).status == 401); cookie = c; }

    // 線材：新增、修改、選用、刪除。格式不對要擋下，也不能動到原本的
    CHECK(get("spools") == "{\"use\":0,\"list\":[]}" && !has(st(), "\"spool\"") && !has(st(), "\"cur\""));
    CHECK(good("\"spool_save\",\"name\":\"白 & \\\"亮\\\"\",\"material\":\"PLA+\",\"color\":\"#FFffff\",\"left\":1000,\"price\":600,\"use\":true"));
    const int a = (int)num(get("spools"), "\"id\":"); CHECK(a > 0 && num(st(), "\"use\":") == -999 && left_g(st()) == 1000 && has(st(), "PLA+") && has(st(), "\\\"亮\\\""));
    for (const char *b : {"\"left\":-1", "\"left\":20001", "\"left\":\"5\"", "\"left\":1,\"price\":-1", "\"left\":1,\"price\":\"x\"", "\"left\":1,\"color\":\"red\"", "\"left\":1,\"color\":\"#12345g\"", "\"left\":1,\"id\":7", "\"name\":\"沒有重量\""}) CHECK(op(std::string("\"spool_save\",") + b).status == 409);
    CHECK(good("\"spool_save\",\"left\":50,\"material\":\"PETG\",\"price\":1000")); const std::string two = get("spools"); const int b = (int)num(two, "\"id\":", two.find("\"id\":") + 5); CHECK(b != a && b > 0 && num(two, "\"use\":") == a);
    CHECK(good("\"spool_save\",\"id\":" + std::to_string(a) + ",\"name\":\"" + [] { std::string z; for (int i = 0; i < 40; i++) z += "線"; return z; }() + "\"")); { const std::string x = get("spools"); CHECK(num(x, "\"left\":") == 1000 && num(x, "\"price\":") == 600 && has(x, "線\",") && !has(x, "?")); }      // 沒帶的欄位不變；截短不切斷中文字
    CHECK(op("\"spool_use\",\"id\":7").status == 409 && op("\"spool_use\"").status == 409 && op("\"spool_use\",\"id\":0").status == 200 && !has(st(), "\"spool\"")); CHECK(good("\"spool_use\",\"id\":" + std::to_string(a)));
    CHECK(op("\"spool_del\"").status == 409 && op("\"spool_del\",\"id\":-3").status == 409);

    // 花費：線材加電費。設定的範圍要檢查
    for (const char *b : {"\"watts\":-1", "\"watts\":9999", "\"kwh\":-1", "\"kwh\":\"x\"", "\"cur\":\"1234567890123\"", "\"svc_oil\":-1", "\"svc_belt\":1.5", "\"photo_on\":true", "\"snap\":\"ftp://x\""}) CHECK(set(std::string("{") + b + "}") == 400);
    CHECK(set("{\"watts\":100,\"kwh\":3.5,\"cur\":\"NT$\",\"ntfy_on\":true,\"ntfy_topic\":\"t16\",\"ntfy_server\":\"https://n.example\"}") == 200); CHECK(has(st(), "\"elec\":0.3500") && has(st(), "\"cur\":\"NT$\"")); CHECK(has(get("settings"), "\"kwh\":3.5"));

    // 第一層印完通知一次。線材種類不同也要說
    r.mar.rate_ = .6; CHECK(put("a.gcode", file(600), true).status == 200); CHECK(wait([&] { return has(st(), "\"layer\":1,"); }, 20000)); CHECK(count("線材種類不同") == 1); CHECK(count("第一層") == 0);
    { const std::string x = call(*r.api, "GET", "/api/job").body; CHECK(has(x, "\"printferry\":{\"state\":\"printing\",\"job\":") && has(x, "\"layers\":3}")); }
    CHECK(wait([&] { return has(st(), "\"layer\":2,"); }, 30000)); CHECK(wait([&] { return count("第一層印好了") == 1; })); CHECK(has(st(), "\"short\"") == false);
    // 印到一半換一捲：前面的算在舊的，後面的算在新的；重開板子也不會重算
    CHECK(good("\"spool_use\",\"id\":" + std::to_string(b))); const double g1 = 1000 - num(get("spools"), "\"left\":"); CHECK(g1 > 25 && g1 < 90 && left_g(st()) == 50); r.reboot_esp(); login();
    CHECK(wait([&] { const JobInfo j = r.app->job(); return j.active && j.meta; })); CHECK(std::abs(r.app->job().charged - g1) < .2 && r.app->job().paid > 0); CHECK(has(st(), "\"short\":true") == (100 - g1 > 50));
    r.mar.rate_ = 20; CHECK(idle()); CHECK(count("第一層") == 1); CHECK(count("印完了") == 1);
    { const std::string x = get("spools"); const double l = num(x, "\"left\":", x.find("\"left\":") + 7), e = std::max(0.0, 50 - (100 - g1)); CHECK(std::abs(num(x, "\"left\":") - (1000 - g1)) < .2 && std::abs(l - e) < .3); if (std::abs(l - e) >= .3) printf("  %g %g\n", l, e);
      const double c = num(get("history"), "\"cost\":"), want = g1 * .6 + (100 - g1); CHECK(c >= want - .3 && c < want + .3); CHECK(std::abs(num(get("stats"), "\"cost\":") - c) < .02); }
    CHECK(r.app->flush_now()); r.reboot_esp(); login(); CHECK(num(get("history"), "\"cost\":") > 50 && num(get("stats"), "\"cost\":") > 50); CHECK(idle());
    // 改使用中那捲的重量：以剛秤的為準，之前用的不再扣
    CHECK(good("\"spool_save\",\"left\":500,\"use\":true,\"material\":\"petg\"")); forget(); r.mar.rate_ = .6; CHECK(put("a.gcode", file(600), true).status == 200); CHECK(wait([&] { return has(st(), "\"layer\":2,"); }, 30000)); CHECK(count("線材種類不同") == 0);
    { const std::string s = st(); const int id = (int)num(s, "\"id\":", s.find("\"spool\":{")); CHECK(good("\"spool_save\",\"id\":" + std::to_string(id) + ",\"left\":400")); CHECK(left_g(st()) == 400); const double done = r.app->job().charged; CHECK(done > 25); r.mar.rate_ = 20; CHECK(idle()); CHECK(std::abs(left_g(st()) - (400 - (100 - done))) < .3);
      CHECK(good("\"spool_del\",\"id\":" + std::to_string(id)) && !has(st(), "\"spool\"")); CHECK(op("\"spool_use\",\"id\":" + std::to_string(id)).status == 409); }

    // 照片：通知改用照片送，網址裡的字要編碼；攝影機連不到就只送文字。關掉第一層通知就不送
    CHECK(wait([&] { return count("印完了") >= 1; })); CHECK(set("{\"photo_on\":true,\"snap\":\"http://cam/capture\"}") == 200); forget(); CHECK(call(*r.api, "POST", "/api/notify/test").status == 200 && count("測試通知") == 1 && photos().size() == 1);
    r.plat.photo_result = 1; { const Reply x = call(*r.api, "POST", "/api/notify/test"); CHECK(x.status == 409 && has(x.body, "照片沒有成功")); } r.plat.photo_result = 0; forget();
    r.mar.rate_ = 1; CHECK(put("b%20%26%231.gcode", file(400), true).status == 200); CHECK(wait([&] { return photos().size() == 1; }, 30000)); { const std::string p = photos().empty() ? "" : photos()[0]; CHECK(starts_with(p, "http://cam/capture https://n.example/t16?") && has(p, "message=b%20%26%231%E3%80%82") && p.find(' ', 19) == std::string::npos); }
    CHECK(count("第一層") == 0); r.plat.photo_result = 1; r.mar.rate_ = 20; CHECK(idle()); CHECK(wait([&] { return count("印完了") == 1; })); r.plat.photo_result = 0; CHECK(photos().size() == 1);
    CHECK(set("{\"first_on\":false,\"photo_on\":false}") == 200); forget(); r.mar.rate_ = 1; CHECK(put("a.gcode", file(400), true).status == 200); r.mar.rate_ = 5; CHECK(idle()); CHECK(wait([&] { return count("印完了") == 1; })); CHECK(count("第一層") == 0 && photos().empty()); CHECK(set("{\"first_on\":true}") == 200);
    // 接手時已經超過第一層：不補送
    forget(); r.mar.rate_ = .6; CHECK(put("a.gcode", file(600), true).status == 200); r.pause_tick(); CHECK(wait([&] { return r.pr.state().pos > r.pr.state().size / 2; }, 30000)); r.reboot_esp(); login(); CHECK(wait([&] { return has(st(), "\"layer\":"); })); r.mar.rate_ = 20; CHECK(idle()); CHECK(count("第一層") == 0);

    // 保養：跨過設定的時數才通知一次；一項一項重新計時
    CHECK(set("{\"svc_oil\":1,\"svc_belt\":1,\"svc_nozzle\":0}") == 200); auto job = [&](uint32_t id, uint32_t secs) { r.pause_tick(); r.pr.on_job({JobEvent::Started, false, "", id}); r.app->tick(); (void)secs; r.pr.on_job({JobEvent::Ended, true, "", id}); r.live = r.app.get(); };
    { r.app->flush_now(); r.pause_tick(); std::string t; const std::string sj = r.fs + "/stats.json"; CHECK(read_file(sj, t)); const size_t p = t.find("\"svc\":["); CHECK(p != std::string::npos); t = t.substr(0, p) + "\"svc\":[[3599.7,5],[100,6],[9999,7]]}"; CHECK(write_file_atomic(sj, t)); r.reboot_esp(); login(); CHECK(idle()); }
    CHECK(!has(st(), "\"due\"")); forget(); r.mar.rate_ = 2; CHECK(put("c.gcode", file(600), true).status == 200); CHECK(idle()); if (num(get("stats"), "\"svc\":[[") < 3600) { r.mar.rate_ = 1; CHECK(put("c.gcode", file(900), true).status == 200); CHECK(idle()); }
    CHECK(wait([&] { return count("該保養了") == 1; })); CHECK(count("光軸上油") == 1 && count("檢查皮帶") == 0); CHECK(has(st(), "\"due\":[\"oil\"]")); r.mar.rate_ = 20; CHECK(put("c.gcode", file(600), true).status == 200); CHECK(idle()); CHECK(count("該保養了") == 1);
    CHECK(op("\"serviced\",\"item\":\"x\"").status == 409); CHECK(good("\"serviced\",\"item\":\"oil\"") && !has(st(), "\"due\"")); { const std::string t = get("stats"); CHECK(has(t, "\"svc\":[[0,") && !has(t, "[0,5]") && has(t, ",6]") && has(t, ",7]") && has(t, "\"every\":[1,1,0]")); } (void)job;

    // 佇列：不會自己開始；開始成功才移除；檔案換過就不能印
    CHECK(set("{\"ntfy_on\":false}") == 200); CHECK(set("{\"ntfy_on\":true}") == 200); forget(); const std::string A = file(300), B = file(301); CHECK(put("qa.gcode", A, false).status == 200 && put("qb.gcode", B, false).status == 200);
    { const Reply x = put("qb.gcode", B, false); CHECK(has(x.body, ("\"size\":" + std::to_string(B.size())).c_str())); } CHECK(idle());
    const std::string sa = r.mar.sfn_of("qa.gcode"), sb = r.mar.sfn_of("qb.gcode"); auto add = [&](const std::string &f, size_t z) { return op("\"queue_add\",\"file\":\"" + f + "\",\"size\":" + std::to_string(z)).status; }; auto ids = [&] { std::vector<int> v; const std::string q = get("queue"); for (size_t p = 0; (p = q.find("{\"id\":", p)) != std::string::npos; p += 6) v.push_back(atoi(q.c_str() + p + 6)); return v; }; auto qop = [&](const char *o, int id) { std::string more; if (!strcmp(o, "queue_start")) { const std::string q = get("queue"), k = "{\"id\":" + std::to_string(id) + ","; const size_t p = q.find(k); if (p != std::string::npos) { const size_t e = q.find(",\"name\"", p); more = "," + q.substr(p + k.size(), e - p - k.size()); } } return op(std::string("\"") + o + "\",\"id\":" + std::to_string(id) + more); };
    CHECK(add("a b;M112", 5) == 409 && add(sa, 0) == 409 && add("PFSHAPER.GCO", 50) == 409 && get("queue") == "[]"); CHECK(add(sa, A.size()) == 200 && add("/" + sb, B.size()) == 200 && add(sa, A.size()) == 200); { const std::string q = get("queue"); CHECK(ids().size() == 3 && has(q, "qa.gcode") && has(q, "qb.gcode") && !has(q, "\"/")); }
    std::vector<int> v = ids(); CHECK(qop("queue_up", v[1]).status == 200 && ids()[0] == v[1] && qop("queue_up", v[1]).status == 200 && ids()[0] == v[1]); CHECK(qop("queue_up", 1).status == 409 && qop("queue_del", 1).status == 409 && qop("queue_start", 1).status == 409 && op("\"queue_start\"").status == 409);
    CHECK(r.app->flush_now()); r.reboot_esp(); login(); CHECK(idle()); CHECK(ids().size() == 3 && ids()[0] == v[1] && has(st(), "\"queue\":{\"n\":3")); usleep(1500000); CHECK(!r.mar.printing());      // 重開也不會自己開始
    r.mar.rate_ = 1; int n = r.mar.starts; CHECK(qop("queue_start", v[1]).status == 200 && r.mar.starts == n + 1); CHECK(ids().size() == 2); CHECK(wait([&] { return r.app->job().name == "qb.gcode"; })); CHECK(qop("queue_start", v[0]).status == 409 && ids().size() == 2);      // 正在印：不能開始，也不移除
    r.mar.rate_ = 20; CHECK(idle()); CHECK(wait([&] { return count("佇列裡還有 2 個") == 1; })); usleep(1000000); CHECK(!r.mar.printing() && r.mar.starts == n + 1);
    CHECK(put("qa.gcode", B + "; x\n", false).status == 200); CHECK(ids().size() == 2 && has(get("queue"), "\"file\":\"\"")); n = r.mar.starts; { const Reply x = qop("queue_start", v[0]); CHECK(x.status == 409 && has(x.body, "換過或刪除") && r.mar.starts == n); }
    CHECK(qop("queue_del", v[0]).status == 200 && qop("queue_del", v[2]).status == 200 && get("queue") == "[]"); CHECK(add(sa, 77) == 200 && ids()[0] != v[0] && ids()[0] != v[2]); CHECK(qop("queue_start", ids()[0]).status == 409 && r.mar.starts == n && ids().size() == 1);      // 大小不對：印表機不會開始。編號不重複使用
    for (int i = 0; i < 19; i++) CHECK(add(sb, B.size()) == 200); CHECK(add(sb, B.size()) == 409); CHECK(op("\"delete\",\"file\":\"" + sb + "\"").status == 200); CHECK(!has(get("queue"), sb.c_str()));
    // 寫不進內部儲存：要說清楚，之後自己補寫
    { r.app->flush_now(); r.pause_tick(); const std::string q = r.fs + "/queue.json", s = r.fs + "/spools.json"; chmod(r.fs.c_str(), 0555); CHECK(has(qop("queue_del", ids()[0]).body, "還沒存進")); CHECK(has(op("\"spool_save\",\"left\":9").body, "還沒存進")); chmod(r.fs.c_str(), 0755); CHECK(r.app->flush_now()); std::string t; CHECK(read_file(q, t) && t == get("queue")); CHECK(read_file(s, t) && t == get("spools")); }
    // 從 0.4 升級：那一捲線材和保養時間都要接過來，而且只搬一次
    { r.reboot_esp([&] { ::unlink((r.fs + "/spools.json").c_str()); write_file_atomic(r.fs + "/stats.json", "{\"jobs\":3,\"ok\":2,\"secs\":100,\"grams\":7.5,\"svc_secs\":4000,\"svc_at\":77,\"spool\":321.5}"); }); login(); CHECK(left_g(st()) == 321.5); const std::string t = get("stats"); CHECK(has(t, "\"jobs\":3,") && has(t, "\"svc\":[[4000,77],[4000,77],[4000,77]]"));
      const std::string s = get("spools"); CHECK(good("\"spool_del\",\"id\":" + std::to_string((int)num(s, "\"id\":")))); r.reboot_esp(); login(); CHECK(get("spools") == "{\"use\":0,\"list\":[]}"); }
    // 內容壞掉的紀錄不能讓板子開不起來
    for (const char *bad : {"", "[", "{}", "[1,2,{\"id\":\"x\"},null]", "{\"use\":5,\"list\":[{\"id\":-1},{\"id\":1e99},7]}", "{\"list\":3,\"svc\":[[1],7]}"}) { r.reboot_esp([&] { for (const char *f : {"/spools.json", "/queue.json", "/stats.json"}) write_file_atomic(r.fs + f, bad); }); r.app->rec_retry_ms = 1; login(); CHECK(wait([&] { return op("\"queue_del\",\"id\":1").body.find("讀不到") == std::string::npos && r.app->flush_now(); })); cJSON *j = cJSON_Parse(st().c_str()); CHECK(j); cJSON_Delete(j); j = cJSON_Parse(get("stats").c_str()); CHECK(j); cJSON_Delete(j); }
    // 標準模式：卡片裡的檔案沒有註解，大小和原檔不同；加入佇列要用回傳的大小
    { r.mar.old_fw = true; r.mar.rate_ = 20; r.pr.disconnected(); r.pr.connected(); CHECK(wait([&] { return r.pr.state().ready && r.pr.state().link == Link::Std; }, 30000)); CHECK(wait([&] { std::string w; return r.app->idle_ready(w); }, 20000)); const Reply x = put("s.gcode", A, false); CHECK(x.status == 200); if (x.status != 200) puts(x.body.c_str());
      const size_t p = x.body.find("\"file\":\"") + 8; const std::string f = x.body.substr(p, x.body.find('"', p) - p); const int z = (int)num(x.body, "\"size\":"); CHECK(z > 0 && z != (int)A.size()); while (!ids().empty()) CHECK(qop("queue_del", ids()[0]).status == 200); CHECK(add(f, z) == 200); n = r.mar.starts; CHECK(qop("queue_start", ids()[0]).status == 200); CHECK(ids().empty() && r.mar.starts == n + 1); CHECK(idle()); }
  }
  // 17：編號、換檔、重開與讀寫失敗時，佇列和線材的紀錄不能弄錯
  if (all || !strcmp(argv[2], "17")) {
    auto file = [](int per, const char *mat = "PETG") { std::string s = "G28\nM104 S0\nM140 S0\n"; for (int k = 0; k < 3; k++) { s += fmtf(";LAYER_CHANGE\nG1 Z%.1f\n", .2 + k * .2); for (int i = 0; i < per; i++) s += fmtf("G1 X%d Y%d E%d\n", 20 + i % 90, 20 + i % 80, i + 1); } return s + "; filament used [g] = 100\n; filament_type = " + mat + "\n"; };
    struct T { Rig r; std::string sf; uint32_t size = 0; T(const char *n, double rate = 20) : r(n, rate) { CHECK(idle()); }
      bool idle() { return wait([&] { std::string w; return r.pr.state().ready && r.pr.state().job == Job::Idle && !r.mar.printing() && !r.app->job().active && r.app->idle_ready(w); }, 60000); }
      OpResult op(const std::string &o, const std::string &b) { cJSON *j = cJSON_Parse(b.c_str()); CHECK(j); const OpResult x = r.app->control(o, j); cJSON_Delete(j); return x; }
      OpResult put(const std::string &n, const std::string &g, bool print = false) { OpResult x = r.app->upload_begin(n, g.size()); if (!x.ok) return x; CHECK(r.app->upload_write(g.data(), g.size())); return r.app->upload_finish(print, &sf, &size); }
      std::string row() { return fmtf("\"file\":\"%s\",\"size\":%u", sf.c_str(), (unsigned)size); }
      bool add() { return op("queue_add", "{" + row() + "}").ok; }
      std::string first() { const std::string q = r.app->queue_json(); const size_t p = q.find("\"id\":"); return p == std::string::npos ? "" : q.substr(p, q.find(',', p) - p); }
      bool spool(const char *n, int price) { return op("spool_save", fmtf("{\"name\":\"%s\",\"use\":true,\"price\":%d,\"left\":1000}", n, price)).ok; }
      double used(int i) { const std::string q = r.app->spools_json(); size_t p = 0; for (; i >= 0; i--) p = q.find("\"left\":", p) + 7; return 1000 - atof(q.c_str() + p); }
      bool part() { return wait([&] { const PState s = r.pr.state(); return r.app->job().meta && s.size && s.pos > s.size * .25; }, 40000); }
      bool known() { return wait([&] { return r.app->job().active && r.app->job().meta && r.pr.state().size; }, 20000); }
      double cost() { const std::string h = r.app->history_json(); return atof(h.c_str() + h.find("\"cost\":") + 7); } };
    std::vector<std::thread> ts; auto part = [&](std::function<void()> f) { ts.emplace_back(f); };
    part([&] {      // 舊畫面的確認不能印到別的檔案；欄位型別不對也不能動到東西
      T t("q-id"); CHECK(t.put("alpha.gcode", file(100)).ok && t.add()); const std::string id = t.first(), old = "{" + id + "," + t.row() + "}"; CHECK(t.op("queue_del", "{" + id + "}").ok);
      t.r.reboot_esp(); CHECK(t.idle()); CHECK(t.put("beta.gcode", file(300)).ok && t.add()); CHECK(t.first() != id); const int n = t.r.mar.starts; CHECK(!t.op("queue_start", old).ok); const std::string now = t.first(), good = t.row();
      CHECK(!t.op("queue_start", "{" + now + old.substr(old.find(",\"file"))).ok && !t.op("queue_start", "{" + now + "}").ok); for (const char *z : {".5", "e30"}) CHECK(!t.op("queue_start", "{" + now + z + "," + good + "}").ok); CHECK(!t.op("queue_start", "{\"id\":\"" + now.substr(5) + "\"," + good + "}").ok); CHECK(t.r.mar.starts == n && !t.r.mar.printing());
      CHECK(t.spool("a", 100)); const std::string sp = t.r.app->spools_json(), st = t.r.app->stats_json(); CHECK(!t.op("spool_use", "{\"id\":\"5\"}").ok && !t.op("spool_use", "{}").ok && !t.op("spool_use", "{\"id\":null}").ok && !t.op("spool_save", "{\"left\":5,\"use\":1}").ok && !t.op("spool_save", "{\"left\":5,\"name\":3}").ok && !t.op("serviced", "{\"item\":3}").ok); CHECK(sp == t.r.app->spools_json() && st == t.r.app->stats_json());
      CHECK(t.op("queue_start", "{" + now + "," + good + "}").ok && t.r.mar.starts == n + 1 && t.r.app->queue_json() == "[]");
    });
    for (bool old_fw : {false, true}) part([&, old_fw] {      // 作廢的紀錄存不進去：不能換檔，舊檔要還在
      T t(old_fw ? "q-swap-std" : "q-swap"); if (old_fw) { t.r.mar.old_fw = true; t.r.reboot_esp(); CHECK(t.idle()); }
      CHECK(t.put("alpha.gcode", file(100)).ok && t.add()); const std::string q = t.r.app->queue_json(), sf = t.sf, id = t.first(), row = t.row(); auto card = [&] { std::string b; read_file(t.r.sd + "/" + (old_fw ? sf : "alpha.gcode"), b); return b; }; const std::string was = card(); CHECK(!was.empty());
      std::string other = file(100); for (size_t p = 0; (p = other.find("X20 ", p)) != std::string::npos; p++) other.replace(p, 3, "X50"); CHECK(!mkdir((t.r.fs + "/queue.json.new").c_str(), 0755)); const OpResult x = t.put("alpha.gcode", other); CHECK(!x.ok && has(x.msg, "內部儲存")); CHECK(card() == was);
      rmdir((t.r.fs + "/queue.json.new").c_str()); CHECK(wait([&] { return t.r.app->flush_now(); })); CHECK(t.put("alpha.gcode", other).ok && card() != was); t.r.reboot_esp(); CHECK(t.idle()); CHECK(has(t.r.app->queue_json(), "\"file\":\"\"")); CHECK(!t.op("queue_start", "{" + id + "," + row + "}").ok && !t.r.mar.printing());
    });
    for (bool late : {false, true}) part([&, late] {      // 換檔的途中，舊檔不能又排進佇列：有人按加入，或剛好這時才讀到之前的紀錄
      T t(late ? "q-reload" : "q-overlap"); t.r.mar.old_fw = true; t.r.reboot_esp(); CHECK(t.idle()); CHECK(t.put("alpha.gcode", file(100)).ok && t.add()); const std::string id = t.first(), row = t.row(); CHECK(t.r.app->flush_now()); std::string other = file(100); other.replace(other.find("X20"), 3, "X50");
      if (!late) { std::atomic<int> tried{0}, in{0}; t.r.hook([&](const std::string &s) { if (has(s, "M21") && !tried++) in = t.op("queue_add", "{" + row + "}").ok; }); CHECK(t.put("alpha.gcode", other).ok); t.r.hook(nullptr); CHECK(tried > 0 && !in); }
      else { const std::string p = t.r.fs + "/queue.json", keep = p + ".keep"; std::string b; t.r.reboot_esp([&] { chmod(p.c_str(), 0); }); CHECK(t.idle()); chmod(p.c_str(), 0600); CHECK(!rename(p.c_str(), keep.c_str()) && !mkfifo(p.c_str(), 0600) && read_file(keep, b)); int fd = -1; CHECK(wait([&] { return (fd = open(p.c_str(), O_WRONLY | O_NONBLOCK)) >= 0; }, 9000)); unlink(p.c_str()); rename(keep.c_str(), p.c_str());
        std::thread w([&] { usleep(400000); if (write(fd, b.data(), b.size())) {} close(fd); }); CHECK(!t.put("alpha.gcode", other).ok); w.join(); CHECK(wait([&] { return has(t.r.app->queue_json(), id.c_str()); })); CHECK(t.idle()); CHECK(t.put("alpha.gcode", other).ok); }
      const std::string q = t.r.app->queue_json(); CHECK(has(q, "\"file\":\"\"") && !has(q, row.c_str())); CHECK(!t.op("queue_start", "{" + id + "," + row + "}").ok && !t.r.mar.printing());
    });
    for (int k = 0; k < 4; k++) part([&, k] {      // 換捲之後重開：0 標準模式 1 強化模式 2 線材存不進去 3 列印紀錄存不進去。兩捲加起來都要剛好 100 g
      T t(fmtf("s-boot%d", k).c_str(), .5); if (!k) { t.r.mar.old_fw = true; t.r.reboot_esp(); CHECK(t.idle()); } CHECK(t.spool("a", 100)); const time_t t0 = time(nullptr); CHECK(t.put("part.gcode", file(k ? 450 : 100), true).ok); CHECK(t.part()); t.r.mar.rate_ = .001; CHECK(t.r.app->flush_now());
      const std::string block = t.r.fs + (k == 2 ? "/spools.json.new" : "/job.json.new"); if (k > 1) CHECK(!mkdir(block.c_str(), 0755)); CHECK(t.spool("b", 200)); const double g = t.r.app->job().charged; if (!k) usleep(4000000); CHECK(g > 20 && g < 90 && std::abs(t.used(0) - g) < .2); CHECK(has(t.r.app->state_json(), fmtf("\"charged\":%.2f,\"paid\":%.4f", g, t.r.app->job().paid).c_str()));
      t.r.reboot_esp([&] { rmdir(block.c_str()); }); CHECK(t.known()); t.r.mar.rate_ = 10000; CHECK(t.idle()); const double a = t.used(0), b = k == 2 ? 0 : t.used(1), want = k == 2 ? 10 : (g * 100 + (100 - g) * 200) / 1000; if (std::abs(a + b - 100) > .5 || std::abs(t.cost() - want) > .1) printf("  %d: %g %g %g %g\n", k, a, b, t.cost(), want);
      CHECK(std::abs(a + b - 100) < .5 && std::abs(t.cost() - want) < .1 && (k == 2 || std::abs(a - g) < .3));
      // 印完之後再印同一個檔案：重新算
      if (!k) { const std::string h = t.r.app->history_json(); const int s = atoi(h.c_str() + h.find("\"secs\":") + 7), w = (int)(time(nullptr) - t0); CHECK(s >= w - 2 && w >= 4); if (s < w - 2) printf("  %d of %d s\n", s, w); }      // 標準模式重開後，時間也要接著算
      CHECK(t.r.app->flush_now()); { std::string z; CHECK(read_file(t.r.fs + "/spools.json", z) && !has(z, "\"job\"")); } t.r.mar.rate_ = .5; CHECK(t.op("start", "{" + t.row() + "}").ok); CHECK(t.known()); t.r.mar.rate_ = 10000; CHECK(t.idle()); CHECK(std::abs(t.used(0) + (k == 2 ? 0 : t.used(1)) - 200) < .5);
    });
    part([&] {      // 印表機斷線時不知道用了多少：不能換捲，接回來再換
      T t("s-off", .5); CHECK(t.spool("a", 100) && t.op("spool_save", "{\"left\":1000}").ok); const std::string q = t.r.app->spools_json(); const std::string b = q.substr(q.rfind("{\"id\":") + 1, q.find(',', q.rfind("{\"id\":")) - q.rfind("{\"id\":") - 1); CHECK(t.put("part.gcode", file(450), true).ok); CHECK(t.part()); t.r.mar.rate_ = .001; t.r.pr.disconnected();
      for (int i = 0; i < 2; i++) { CHECK(!t.op("spool_use", "{" + b + "}").ok && !t.op("spool_save", "{\"left\":7,\"use\":true}").ok && !t.op("spool_save", "{" + q.substr(q.find("\"id\":"), q.find(',', q.find("\"id\":")) - q.find("\"id\":")) + ",\"left\":7}").ok && t.r.app->spools_json() == q); if (!i) { t.r.reboot_esp(); t.r.pr.disconnected(); } }
      t.r.pr.connected(); CHECK(t.known()); CHECK(wait([&] { return t.op("spool_use", "{" + b + "}").ok; })); t.r.mar.rate_ = 10000; CHECK(t.idle()); CHECK(t.used(0) > 20 && t.used(1) > 5 && std::abs(t.used(0) + t.used(1) - 100) < .5);
    });
    part([&] {      // 開機時一時讀不到紀錄：不能用空的蓋掉；一直讀不到就另外留著
      T t("rec", .5); CHECK(t.spool("a", 100) && t.put("alpha.gcode", file(60), true).ok && t.known()); t.r.mar.rate_ = 10000; CHECK(t.idle() && t.add()); CHECK(t.r.app->flush_now()); const char *N[] = {"/history.json", "/stats.json", "/spools.json", "/queue.json"}; const std::string sp = t.r.app->spools_json(), q = t.r.app->queue_json(), id = t.first();
      auto lock = [&](int m) { for (auto n : N) chmod((t.r.fs + n).c_str(), m); }; t.r.reboot_esp([&] { lock(0); }); CHECK(t.idle());
      CHECK(!t.op("serviced", "{\"item\":\"belt\"}").ok && !t.op("spool_save", "{\"left\":5}").ok && !t.add() && !t.op("queue_del", "{" + id + "}").ok); CHECK(!t.put("alpha.gcode", file(61)).ok); lock(0644);
      CHECK(wait([&] { return t.r.app->spools_json() == sp && t.r.app->queue_json() == q && has(t.r.app->stats_json(), "\"jobs\":1,") && has(t.r.app->history_json(), "alpha"); }, 15000)); CHECK(t.r.app->flush_now() && t.op("serviced", "{\"item\":\"belt\"}").ok && t.op("spool_save", "{\"left\":5}").ok); CHECK(has(t.r.app->stats_json(), "\"jobs\":1,") && has(t.r.app->spools_json(), "\"name\":\"a\""));
      // 讀不到的時候印完一次：讀到之後合在一起
      t.r.reboot_esp([&] { chmod((t.r.fs + N[0]).c_str(), 0); chmod((t.r.fs + N[1]).c_str(), 0); }); CHECK(t.idle()); CHECK(t.put("new.gcode", file(60), true).ok == false); for (int i = 0; i < 2; i++) { CHECK(t.op("start", "{" + t.row() + "}").ok); CHECK(t.idle()); } usleep(1500000); lock(0644); CHECK(wait([&] { return has(t.r.app->stats_json(), "\"jobs\":3,"); }, 15000)); { const std::string h = t.r.app->history_json(); size_t n = 0; for (size_t p = 0; (p = h.find("\"name\"", p)) != std::string::npos; p++) n++; CHECK(n == 3); }
      CHECK(t.r.app->flush_now()); t.r.reboot_esp([&] { chmod((t.r.fs + N[3]).c_str(), 0); write_file_atomic(t.r.fs + N[2], "{\"use\":1,"); }); t.r.app->rec_retry_ms = 1; CHECK(wait([&] { return exists(t.r.fs + "/queue.json.bad") && exists(t.r.fs + "/spools.json.bad"); })); CHECK(wait([&] { return t.op("spool_save", "{\"left\":5}").ok; })); CHECK(t.idle() && t.add());
    });
    part([&] {      // 標準模式：印完時這塊板子在重開。看到閒置之後，下一次列印不能接著算上一次的時間
      T t("s-idle", .5); t.r.mar.old_fw = true; t.r.reboot_esp(); CHECK(t.idle()); CHECK(t.put("part.gcode", file(100), true).ok && t.known()); CHECK(t.r.app->flush_now()); const time_t was = t.r.app->job().started; CHECK(exists(t.r.fs + "/job.json"));
      t.r.reboot_esp([&] { t.r.mar.rate_ = 10000; CHECK(wait([&] { return !t.r.mar.printing(); })); }); CHECK(t.idle()); CHECK(wait([&] { return !exists(t.r.fs + "/job.json"); })); usleep(3000000);
      t.r.mar.mute = true; t.r.pr.disconnected(); t.r.mar.rate_ = .1; CHECK(t.r.mar.panel_start(t.sf)); usleep(700000); t.r.mar.mute = false; t.r.pr.connected(); CHECK(t.known()); CHECK(t.r.app->job().started >= was + 3); t.r.mar.rate_ = 10000; CHECK(t.idle());
    });
    part([&] {      // 佇列的開始還沒有結果時又傳檔並列印：不能把別的結果當成它的
      T t("late-two", 1); CHECK(t.put("alpha.gcode", file(100)).ok && t.add()); const std::string b = "{" + t.first() + "," + t.row() + "}", q = t.r.app->queue_json(); CHECK(!unlink((t.r.sd + "/alpha.gcode").c_str())); t.r.hook([&](const std::string &s) { if (has(s, "M7995")) usleep(15700000); });
      CHECK(t.op("queue_start", b).pending); t.put("beta.gcode", file(300), true); t.r.hook(nullptr); usleep(1500000); CHECK(t.r.app->queue_json() == q); t.r.mar.rate_ = 10000; CHECK(t.idle()); CHECK(t.r.app->queue_json() == q); CHECK(!t.op("queue_start", b).ok && t.r.app->queue_json() == q);
    });
    for (bool gone : {true, false}) part([&, gone] {      // 印表機很久才回答：沒有開始就留著，真的開始了才移除。等的時候不能再按一次
      T t(gone ? "late-no" : "late-yes", 1); CHECK(t.put("alpha.gcode", file(400)).ok && t.add()); if (gone) CHECK(!unlink((t.r.sd + "/alpha.gcode").c_str())); std::atomic<bool> once{true}; t.r.hook([&](const std::string &s) { if (has(s, "M7995") && once.exchange(false)) usleep(16500000); });
      const std::string b = "{" + t.first() + "," + t.row() + "}"; const OpResult x = t.op("queue_start", b); CHECK(x.ok && x.pending && t.r.app->queue_json() != "[]"); CHECK(!t.op("queue_start", b).ok);
      if (gone) t.r.hook([&](const std::string &s) { if (has(s, "M7999")) usleep(460000); });      // 狀態回答得慢也要知道結果
      if (gone) { CHECK(wait([&] { const OpResult y = t.op("queue_start", b); return !y.ok && !has(y.msg, "還沒回答") && !has(y.msg, "忙"); }, 15000)); CHECK(t.r.app->queue_json() != "[]" && !t.r.mar.printing()); }
      else { CHECK(wait([&] { return t.r.app->queue_json() == "[]"; }, 15000)); CHECK(t.r.app->job().active && t.r.mar.starts == 1); }
      t.r.hook(nullptr);
    });
    for (auto &x : ts) x.join();
  }
  printf("%d checks, %d failed\n", checks.load(), fails.load());
  return fails != 0;
}
