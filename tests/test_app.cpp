// 端對端：真正的 App/Api + 模擬 Marlin
#include "../core/api.h"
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
static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Rig {
  std::string root, sd, fs; SimPlatform plat; SimMarlin mar; SimSd port; Printer pr; std::unique_ptr<App> app; std::unique_ptr<Api> api;
  std::atomic<bool> run{true}; std::thread a, b, c;
  std::atomic<App *> live{nullptr}; std::mutex tick_m;      // 拿到 tick_m 才確定上一輪 tick 已經做完
  void pause_tick() { live = nullptr; std::lock_guard<std::mutex> l(tick_m); }
  std::atomic<bool> hold{false}, held{false};
  Rig(const char *tag, double rate) : root(std::string(getenv("OUT") ? getenv("OUT") : "/tmp/xlb") + "/app-" + std::to_string(getpid()) + "-" + tag), sd(root + "/sd"), fs(root + "/fs"), plat(fs), mar(sd, rate), port(mar, sd),
    pr([this](const char *d, size_t n) { mar.input(d, n); return true; }, [this] { return plat.ms(); }) {
    system(("mkdir -p '" + sd + "' '" + fs + "/meta'").c_str());      // 每次執行都是全新的資料夾，只刪自己建立的
    mar.out = [this](const std::string &s) { pr.rx(s.data(), s.size()); };
    app.reset(new App(plat, port, pr)); api.reset(new Api(*app)); app->begin(); live = app.get(); pr.connected();
    a = std::thread([this] { while (run) { mar.step(10); usleep(2000); } });      // 模擬時間約快 5 倍
    b = std::thread([this] { while (run) { if (hold) { held = true; usleep(1000); continue; } held = false; pr.step(); pr.wait_activity(20); } });
    c = std::thread([this] { while (run) { { std::lock_guard<std::mutex> l(tick_m); if (auto *p = live.load()) p->tick(); } usleep(50000); } });
  }
  ~Rig() { run = false; a.join(); b.join(); c.join(); system(("rm -rf '" + root + "'").c_str()); }
  // 只重開 ESP32；中間可以讓印表機自己做別的事
  void reboot_esp(std::function<void()> meanwhile = {}) {
    hold = true; while (!held) usleep(1000); pause_tick(); usleep(150000); pr.disconnected(); api.reset(); app.reset();
    if (meanwhile) meanwhile();
    app.reset(new App(plat, port, pr)); api.reset(new Api(*app)); app->begin(); pr.connected(); live = app.get(); hold = false;
  }
};
struct FakeReq : Req {
  std::map<std::string, std::string> h; std::string body; size_t p = 0; size_t cut = SIZE_MAX;
  std::string header(const char *n) override { auto i = h.find(n); return i == h.end() ? "" : i->second; }
  int read(char *b, size_t n) override { if (p >= cut) return -1; n = std::min({n, body.size() - p, cut - p}); memcpy(b, body.data() + p, n); p += n; return n; }
};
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
    r.length = r.body.size();
  }
  return a.handle(r);
}
template <class F> static bool wait(F f, int ms = 8000) { for (int i = 0; i < ms / 10; i++) { if (f()) return true; usleep(10000); } return false; }
static bool has(const std::string &s, const char *x) { return s.find(x) != std::string::npos; }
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
    CHECK(good("\"serviced\"")); { const std::string t = call(*r.api, "GET", "/api/stats").body; CHECK(has(t, "\"svc_secs\":0,") && !has(t, "\"svc_at\":0}")); }
    // 舊分頁按結束：照樣結束校正，但不移動噴頭
    CHECK(wait([&] { return good("\"zcal_start\""); })); { const double z = r.mar.get("Z"); CHECK(has(op("\"zcal_end\",\"rev\":1").body, "沒有移動")); CHECK(r.mar.get("Z") == z && !r.mar.cal() && r.mar.get("lev") == 1); }
    // 重試中的通知不擋住新的緊急通知；換主題後舊的作廢；關閉期間發生的不會補送
    auto fake = [&](uint32_t id, bool ok, const char *why) { r.pr.on_job({JobEvent::Started, false, "", id}); r.pr.on_job({JobEvent::Ended, ok, why, id}); }; auto set = [&](const char *j) { CHECK(call(*r.api, "POST", "/api/settings", j).status == 200); };
    forget(); r.plat.push_result = 1; fake(8, true, ""); r.app->notify_tick(); r.plat.push_result = 0; fake(9, false, "壞了"); CHECK(pushed("壞了")); CHECK(!pushed("印完了"));
    set("{\"ntfy_on\":false}"); fake(10, true, ""); set("{\"ntfy_on\":true,\"ntfy_topic\":\"two\"}"); usleep(50000); CHECK(!pushed("印完了"));
    // 保養時間不需要列印紀錄也會保留；很快就寫進內部儲存
    { r.app->flush_now(); unlink((r.fs + "/history.json").c_str()); r.reboot_esp(); login(); CHECK(idle()); CHECK(!has(call(*r.api, "GET", "/api/stats").body, "\"svc_at\":0}")); }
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
    forget(); r.mar.rate_ = 20; CHECK(wait([&] { return good(f + sz); })); CHECK(wait([&] { return r.app->job().active; })); CHECK(call(*r.api, "POST", "/api/estop").status == 200); CHECK(wait([&] { return pushed("印表機已停機"); })); CHECK(!pushed("沒有印完"));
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
    { std::atomic<bool> stop{false}; std::thread t([&] { for (int i = 0; !stop; i++) { usleep(20000); r.mar.garble = 1; if (i == 2) r.mar.lose_ok = 1; } }); x = up("noise.gcode", big); stop = true; t.join(); r.mar.garble = r.mar.lose_ok = 0; CHECK(x.status == 200); if (x.status != 200) puts(x.body.c_str()); CHECK(file(sfn_in(x.body)) == bigw); }
    // 印表機少存了幾個位元組、檔案裡有危險指令、卡片不見、中途斷線：都不能留下檔案
    r.mar.cut_size = 1; x = up("cut.gcode", big); CHECK(x.status == 409 && has(x.body, "大小不對") && !exists(part) && idle());
    for (const char *bad : {"M112", "M108", "M29", "M524 J3", "M110 N5"}) { x = up("bad.gcode", s + bad + "\nG1 X1 Y1 E3\n"); CHECK(x.status != 200 && has(x.body, "不能使用") && !r.mar.saving() && !exists(part)); }
    CHECK(up("long.gcode", s + "G1 X" + std::string(90, '1') + "\n").status != 200); CHECK(up("nomotion.gcode", "G28\n").status == 409); CHECK(!r.mar.saving() && !exists(part));
    { FakeReq q; q.method = "POST"; q.path = "/api/upload"; q.query = "name=half.gcode"; q.body = big; q.length = big.size(); q.cut = 3000; q.h["Cookie"] = cookie; q.h["X-XLB"] = "1"; CHECK(r.api->handle(q).status == 400); CHECK(!r.mar.saving() && !exists(part)); }
    { int n = 0; if (DIR *d = opendir(r.sd.c_str())) { while (dirent *e = readdir(d)) n += e->d_name[0] != '.'; closedir(d); } CHECK(n == 2); }
    // 寫到一半 ESP32 重開：印表機還在寫檔狀態，也要能恢復，並刪掉不完整的檔案
    { std::string w; CHECK(r.app->upload_begin("crash.gcode", 1000).ok); CHECK(r.app->upload_write(big.data(), 2000)); CHECK(r.mar.saving() && exists(part)); r.reboot_esp(); CHECK(idle()); CHECK(!r.mar.saving()); CHECK(wait([&] { return !exists(part); })); int n = 0; if (DIR *d = opendir(r.sd.c_str())) { while (dirent *e = readdir(d)) n += e->d_name[0] != '.'; closedir(d); } CHECK(n == 2); }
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
    r.mar.std_park = true; CHECK(op("\"pause\"").status == 200); usleep(600000); CHECK(call(*r.api, "POST", "/api/stop").status == 200); CHECK(idle()); CHECK(!r.mar.printing()); CHECK(has(call(*r.api, "GET", "/api/history").body, "手動停止"));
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
  printf("%d checks, %d failed\n", checks, fails);
  return fails != 0;
}
