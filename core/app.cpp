#include "app.h"
#include "testprint.h"
#include "cj.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <sys/stat.h>
#include <unistd.h>

namespace xlb {

static constexpr size_t WR_CHUNK = 16384;
// 板子自己做的檔案。剛好是 8.3 格式，在卡片上的短檔名就是它自己，不管從哪裡看到都認得出來
static const char *SHAPER_NAME = "PFSHAPER.GCO", *ADVANCE_NAME = "PFADVANC.GCO", *SDTEST_NAME = "PFSDTEST.GCO";
static const char *CUT = "上次送出停止之類的指令時，不確定印表機有沒有收完整，所以先不連線。請看網頁最上面的說明";
static const char *PANIC = "已送出緊急停止，但印表機還沒回報停機。請直接關掉印表機的電源";
static const char *HALTED = "印表機已停機；要繼續用，請把印表機關機再開機";
static const char *TMP_NAME = "XLBUP.TMP", *OLD_NAME = "XLBOLD.BAK", *REC_NAME = "XLBOLD.TXT";
static constexpr uint64_t BED_IDLE_MS = 13 * 60000;     // 校正放著沒動多久就收起來（印表機自己是 15 分鐘）

// ---------------------------------------------------------------- 檔案小工具
bool write_file_atomic(const std::string &path, const std::string &data) {
  const std::string t = path + ".new";
  FILE *f = fopen(t.c_str(), "wb");
  if (!f) return false;
  bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
  ok = fflush(f) == 0 && ok; ok = fsync(fileno(f)) == 0 && ok; ok = fclose(f) == 0 && ok;
  if (!ok || rename(t.c_str(), path.c_str()) != 0) { ::unlink(t.c_str()); return false; }
  return true;
}
bool read_file(const std::string &path, std::string &out, size_t max) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  out.clear();
  char b[1024]; size_t n;
  while ((n = fread(b, 1, sizeof b, f)) > 0 && out.size() + n <= max) out.append(b, n);
  const bool ok = !ferror(f) && n == 0;
  fclose(f);
  return ok;
}

App::App(Platform &p, SdPort &sd, Printer &printer) : plat(p), pr(printer), sd_(sd) {
  pr.on_job = [this](const JobEvent &e) { on_job(e); };
  uint32_t r = 0; plat.random((uint8_t *)&r, sizeof r); pr.seed(r);
  pr.on_cut = [this](bool on) { return plat.cut(on); }; if (plat.cut()) pr.hold_tx();
  plat.random((uint8_t *)&r, sizeof r); bed_rev_ = (int)(r & 0x3FFFFFFF); custom_rev_ = r >> 2; cfg_.rev = r >> 3;       // 重開後不會和舊分頁的編號相同
}

void App::begin() {
  load_settings(); unread_ = (1 << RECS) - 1; job_known_ = !::access(dir("job.json").c_str(), F_OK); load_records(); wiz_load(); left_read();
  std::string t; if (!read_file(dir("nometa.json"), t)) return;
  cJSON *a = cJSON_Parse(t.c_str());
  { std::lock_guard<std::mutex> l(m_); for (const cJSON *o = a ? a->child : nullptr; o; o = o->next) no_meta_.insert({(uint32_t)jn(o, "size", 0), js(o, "name")}); }
  cJSON_Delete(a);
}

// ---------------------------------------------------------------- 設定
void App::load_settings() {
  std::string t;
  if (!read_file(dir("settings.json"), t)) return;
  cJSON *o = cJSON_Parse(t.c_str());
  if (!o) return;
  Settings s;
  s.name = js(o, "name", s.name); s.ssid = js(o, "ssid"); s.wifi_pass = js(o, "wifi_pass");
  s.pw_salt = js(o, "pw_salt"); s.pw_hash = js(o, "pw_hash"); s.pw_iter = (int)jn(o, "pw_iter", 0);
  s.api_key = js(o, "api_key");
  auto in = [&](const char *k, int d, int lo, int hi) { const int v = (int)jn(o, k, d); return v < lo || v > hi ? d : v; };
  s.bed_x = in("bed_x", 0, 50, 1000); s.bed_y = in("bed_y", 0, 50, 1000); s.nozzle_max = in("nozzle_max", 250, 180, 320); s.bed_max = in("bed_max", 110, 0, 150); s.baud = in("baud", 115200, 9600, 2000000);
  s.mqtt_on = jb(o, "mqtt_on", false); s.mqtt_host = js(o, "mqtt_host"); s.mqtt_port = (int)jn(o, "mqtt_port", 1883);
  s.mqtt_user = js(o, "mqtt_user"); s.mqtt_pass = js(o, "mqtt_pass"); s.camera = js(o, "camera");
  s.ntfy_on = jb(o, "ntfy_on", false); s.ntfy_server = js(o, "ntfy_server", s.ntfy_server); s.ntfy_topic = js(o, "ntfy_topic");
  s.first_on = jb(o, "first_on", true); s.photo_on = jb(o, "photo_on", false); s.snap = js(o, "snap");
  s.svc_h[0] = in("svc_oil", 100, 0, 10000); s.svc_h[1] = in("svc_belt", 200, 0, 10000); s.svc_h[2] = in("svc_nozzle", 500, 0, 10000);
  s.watts = in("watts", 0, 0, 5000); s.kwh = std::max(0.0, std::min(100000.0, jn(o, "kwh", 0))); s.cur = js(o, "cur", s.cur);
  s.done_on = jb(o, "done_on", true); s.fail_on = jb(o, "fail_on", true); s.svc_on = jb(o, "svc_on", true); s.host = js(o, "host"); if (!valid_host(s.host)) s.host = "printferry";
  s.off_on = jb(o, "off_on", false); s.off_url = js(o, "off_url"); s.lang = js(o, "lang") == "en" ? "en" : "zh";
  cJSON_Delete(o);
  std::lock_guard<std::mutex> l(m_); s.rev = cfg_.rev; cfg_ = s; note_config(s);
}
Settings App::settings() const { std::lock_guard<std::mutex> l(m_); return cfg_; }
bool App::save_settings(const Settings &s, bool network) {
  std::string j = "{\"name\":" + jstr(s.name) + ",\"ssid\":" + jstr(s.ssid) + ",\"wifi_pass\":" + jstr(s.wifi_pass) +
    ",\"pw_salt\":" + jstr(s.pw_salt) + ",\"pw_hash\":" + jstr(s.pw_hash) + ",\"pw_iter\":" + std::to_string(s.pw_iter) +
    fmtf(",\"bed_x\":%d,\"bed_y\":%d,\"nozzle_max\":%d,\"bed_max\":%d,\"baud\":%d", s.bed_x, s.bed_y, s.nozzle_max, s.bed_max, s.baud) +
    ",\"api_key\":" + jstr(s.api_key) + ",\"mqtt_on\":" + (s.mqtt_on ? "true" : "false") + ",\"mqtt_host\":" + jstr(s.mqtt_host) +
    ",\"mqtt_port\":" + std::to_string(s.mqtt_port) + ",\"mqtt_user\":" + jstr(s.mqtt_user) + ",\"mqtt_pass\":" + jstr(s.mqtt_pass) +
    ",\"camera\":" + jstr(s.camera) + ",\"ntfy_on\":" + (s.ntfy_on ? "true" : "false") + ",\"ntfy_server\":" + jstr(s.ntfy_server) + ",\"ntfy_topic\":" + jstr(s.ntfy_topic) +
    ",\"first_on\":" + (s.first_on ? "true" : "false") + ",\"photo_on\":" + (s.photo_on ? "true" : "false") + ",\"snap\":" + jstr(s.snap) +
    fmtf(",\"svc_oil\":%d,\"svc_belt\":%d,\"svc_nozzle\":%d,\"watts\":%d,\"kwh\":%.4f", s.svc_h[0], s.svc_h[1], s.svc_h[2], s.watts, s.kwh) + ",\"cur\":" + jstr(s.cur) +
    ",\"done_on\":" + (s.done_on ? "true" : "false") + ",\"fail_on\":" + (s.fail_on ? "true" : "false") + ",\"svc_on\":" + (s.svc_on ? "true" : "false") + ",\"host\":" + jstr(s.host) +
    ",\"off_on\":" + (s.off_on ? "true" : "false") + ",\"off_url\":" + jstr(s.off_url) + ",\"lang\":" + jstr(s.lang) + "}";
  if (!write_file_atomic(dir("settings.json"), j)) return false;
  { std::lock_guard<std::mutex> l(m_); const uint32_t rev = cfg_.rev + 1; cfg_ = s; cfg_.rev = rev; note_config(s); }
  plat.settings_changed(network);
  return true;
}
std::string App::random_hex(size_t n) { std::vector<uint8_t> b(n); plat.random(b.data(), n); return hex(b.data(), n); }
bool App::set_password(Settings &s, const std::string &pw) {
  if (pw.size() < 8 || pw.size() > 64) return false;
  uint8_t salt[16], h[32];
  plat.random(salt, 16);
  s.pw_iter = 10000;
  plat.pbkdf2(pw, salt, 16, s.pw_iter, h);
  s.pw_salt = hex(salt, 16); s.pw_hash = hex(h, 32);
  return true;
}
bool App::check_password(const std::string &pw) const {
  const Settings s = settings();
  uint8_t salt[16], h[32];
  if (!s.configured() || pw.size() > 64 || s.pw_iter < 1 || !unhex(s.pw_salt, salt, 16)) return false;
  plat.pbkdf2(pw, salt, 16, s.pw_iter, h);
  return const_eq(hex(h, 32), s.pw_hash);
}

// ---------------------------------------------------------------- 分析資料
std::string App::meta_path(const std::string &sfn, uint32_t size) const {
  std::string k;
  for (char c : sfn) k += (isalnum((unsigned char)c) || c == '~' || c == '_' || c == '-') ? c : '.';
  return dir("meta/") + k.substr(0, 40) + "_" + std::to_string(size);
}
template <class T> static void put(std::string &o, const T &v) { o.append((const char *)&v, sizeof v); }
static void puts_(std::string &o, const std::string &s) { const uint16_t n = std::min<size_t>(s.size(), 200); put(o, n); o.append(s, 0, n); }
struct Rd {
  const std::string &b; size_t p = 0; bool ok = true;
  template <class T> T get() { T v{}; if (p + sizeof v > b.size()) { ok = false; return v; } memcpy(&v, b.data() + p, sizeof v); p += sizeof v; return v; }
  std::string str() { const uint16_t n = get<uint16_t>(); if (!ok || p + n > b.size()) { ok = false; return ""; } p += n; return b.substr(p - n, n); }
  bool room(size_t n) { if (p + n > b.size()) ok = false; return ok; }
};
static constexpr uint32_t META_MAGIC = 0x334D4C58, META_V2 = 0x324D4C58;   // "XLM3"；"XLM2" 是 0.5.0 以前的，零件可能對錯號

bool App::save_meta(const std::string &sfn, uint32_t size, const std::string &name, const GcodeMeta &m) try {
  std::string o; o.reserve(m.thumb.size() + m.segs.size() * 5 + m.layers.size() * 10 + 4096);
  put(o, META_MAGIC); puts_(o, name);
  put(o, m.bytes); put(o, m.est_sec); put(o, m.filament_g); put(o, m.filament_mm); puts_(o, m.filament_type);
  put(o, m.min_x); put(o, m.min_y); put(o, m.max_x); put(o, m.max_y); put(o, m.max_z);
  const uint8_t fl = m.markers_native | m.from_comments << 1 | m.has_motion << 2 | m.too_many << 3; put(o, fl);
  put(o, (uint16_t)m.objects.size());
  for (auto &b : m.objects) { puts_(o, b.name); put(o, (uint8_t)b.cancellable); put(o, (uint16_t)b.hull.size()); for (auto &p : b.hull) { put(o, p.x); put(o, p.y); } }
  put(o, (uint32_t)m.layers.size());
  for (auto &l : m.layers) { put(o, l.offset); put(o, l.z); put(o, l.rem_min); }
  put(o, (uint32_t)m.segs.size());
  for (auto &s : m.segs) { put(o, s.offset); put(o, s.obj); }
  put(o, (uint32_t)m.thumb.size());
  o.append((const char *)m.thumb.data(), m.thumb.size());
  prune_meta();
  return write_file_atomic(meta_path(sfn, size), o);
} catch (const std::bad_alloc &) { return false; }      // 只是少了零件圖，檔案照樣可以印

std::shared_ptr<GcodeMeta> App::load_meta(const std::string &path, std::string *name) const try {
  std::string b; struct stat sb;
  if (::stat(path.c_str(), &sb) || (uint64_t)sb.st_size > plat.room() / 2) return nullptr;
  if (!read_file(path, b, 1024 * 1024)) return nullptr;
  Rd r{b};
  const uint32_t magic = r.get<uint32_t>(); if (magic != META_MAGIC && magic != META_V2) return nullptr;
  auto m = std::make_shared<GcodeMeta>();
  const std::string nm = r.str(); if (name) *name = nm;
  m->bytes = r.get<uint32_t>(); m->est_sec = r.get<uint32_t>(); m->filament_g = r.get<float>(); m->filament_mm = r.get<float>(); m->filament_type = r.str();
  m->min_x = r.get<float>(); m->min_y = r.get<float>(); m->max_x = r.get<float>(); m->max_y = r.get<float>(); m->max_z = r.get<float>();
  const uint8_t fl = r.get<uint8_t>(); m->markers_native = fl & 1; m->from_comments = fl & 2; m->has_motion = fl & 4; m->too_many = fl & 8;
  const uint16_t no = r.get<uint16_t>();
  for (int i = 0; i < no && r.ok; i++) {
    ObjInfo ob; ob.name = r.str(); ob.cancellable = r.get<uint8_t>();
    const uint16_t nh = r.get<uint16_t>(); if (!r.room(nh * 8u)) break;
    for (int k = 0; k < nh; k++) { Pt p; p.x = r.get<float>(); p.y = r.get<float>(); ob.hull.push_back(p); }
    m->objects.push_back(std::move(ob));
  }
  const uint32_t nl = r.get<uint32_t>(); if (nl > 10000 || !r.room(nl * 10)) return nullptr;
  m->layers.resize(nl); for (auto &l : m->layers) { l.offset = r.get<uint32_t>(); l.z = r.get<float>(); l.rem_min = r.get<uint16_t>(); }
  const uint32_t ns = r.get<uint32_t>(); if (ns > 50000 || !r.room(ns * 5)) return nullptr;
  m->segs.resize(ns); for (auto &s : m->segs) { s.offset = r.get<uint32_t>(); s.obj = r.get<int8_t>(); }
  const uint32_t nt = r.get<uint32_t>(); if (!r.room(nt)) return nullptr;
  m->thumb.assign(b.begin() + r.p, b.begin() + r.p + nt);
  if (magic == META_V2) { for (auto &o : m->objects) o.cancellable = false; std::vector<Seg>().swap(m->segs); }      // 名稱和圖還是照樣顯示，重新上傳才能單獨停止
  return r.ok ? m : nullptr;
} catch (const std::bad_alloc &) { return nullptr; }

// 只留最近 40 份，避免內部空間用完
void App::prune_meta() {
  std::vector<std::pair<time_t, std::string>> v;
  const std::string d = dir("meta");
  if (DIR *p = opendir(d.c_str())) {
    while (dirent *e = readdir(p)) {
      if (e->d_name[0] == '.') continue;
      const std::string f = d + "/" + e->d_name; struct stat st;
      if (!stat(f.c_str(), &st)) v.push_back({st.st_mtime, f});
    }
    closedir(p);
  }
  if (v.size() < 40) return;
  std::sort(v.begin(), v.end());
  std::string keep; { std::lock_guard<std::mutex> l(m_); if (job_.active) keep = meta_path(job_.sfn, job_.size); }
  for (size_t i = 0; i + 39 < v.size(); i++) if (v[i].second != keep) ::unlink(v[i].second.c_str());
}

std::shared_ptr<GcodeMeta> App::meta_for(const std::string &sfn, uint32_t size) {
  { std::lock_guard<std::mutex> l(m_); if (job_.active && job_.sfn == sfn && job_.size == size) return job_.meta; }
  return find_meta(sfn, size, nullptr);
}

// ---------------------------------------------------------------- 傳檔
// 背景檢查只會佔用一下子，稍等就好；真的在傳檔就直接拒絕
bool App::flow_wait(std::string &why) {
  why = "印表機正在處理另一個動作，請稍後再試";
  const char *OFF = pr.state().halted ? "印表機已停機，正在等插座斷電。要繼續用，請把印表機關機再開機" : "正在關掉插座，請稍後再試";
  if (maint_) { why = "PrintFerry 正在更新或重新啟動"; return false; }
  if (off_hold_) { why = OFF; return false; }
  for (const uint64_t t = plat.ms(); !flow_.try_lock(); usleep(20000)) if (up_.active || plat.ms() - t > 4000) return false;
  if (maint_ || off_hold_) { flow_.unlock(); why = maint_ ? "PrintFerry 正在更新或重新啟動" : OFF; return false; }
  return true;
}
bool App::enter(std::string &why) {
  if (!idle_ready(why) || !flow_wait(why)) return false;
  struct G { std::mutex &m; bool on = true; ~G() { if (on) m.unlock(); } } g{flow_};      // 記憶體不足而中途離開也要解鎖
  if (!idle_ready(why)) return false;           // 等待期間可能有人開始校正或列印
  // 校正精靈改過的參數一定要先還原，之後的動作才不會用到，也不會被存進印表機
  bool dirty; { std::lock_guard<std::mutex> l(m_); dirty = wiz_.dirty; }
  if (dirty) {
    if (!wiz_restore()) { why = "校正前的參數還沒還原好，請稍後再試；一直這樣請重新啟動 PrintFerry"; return false; }
    wiz_settle(true);                            // 接著可能印別的檔案，不能把它的結果當成測試件的
  }
  g.on = false;
  return true;
}
bool App::maint_begin(std::string &why, bool force) {
  if (up_.active) { why = "正在傳檔，請稍後再試"; return false; }
  if (bed_mode_ && !force) { why = "正在校正床面，請先完成或結束"; return false; }
  if (!flow_wait(why)) return false;
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  if (bed_mode_ && !force) { why = "正在校正床面，請先完成或結束"; return false; }
  maint_ = true;                               // 之後的傳檔與校正都會被拒絕
  return true;
}
bool App::idle_ready(std::string &why) const {
  if (!idle_raw(why)) return false;
  if (off_hold_) { why = "印表機已停機，正在等插座斷電。要繼續用，請把印表機關機再開機"; return false; }
  return true;
}
bool App::idle_raw(std::string &why) const {
  const PState s = pr.state();
  if (!s.connected) why = "印表機沒有連線，請檢查 USB 線和電源";
  else if (s.halted) why = "印表機已緊急停止，請先關機再開機";
  else if (s.panic) why = PANIC;
  else if (s.cut) why = CUT;
  else if (!s.ready) why = "印表機還沒有回應";
  else if (s.job == Job::Printing || s.job == Job::Paused) why = "正在列印，等列印結束後再試";
  else if (s.fil != Fil::None || s.parked) why = "正在換線，完成後再試";
  else if (s.recover) why = "正在從斷電的地方恢復列印";
  else if (s.plr) why = "請先處理斷電前沒印完的列印";
  else if (s.blind && s.job == Job::Idle) why = "有一段時間沒聽到印表機，正在確認它的狀態，請幾秒後再試";
  else if (s.unsure) why = "印表機裡有一個檔案還開著，可能是暫停中的列印。請先看印表機，再到「列印」頁確認";
  else if (s.link == Link::Unknown || s.job != Job::Idle || s.settling) why = "正在確認印表機狀態，請稍後再試";
  else if (s.pid.st == PidRun::Running) why = "正在校正 PID，完成後再試";
  else if (bed_mode_) why = "正在校正床面，請先完成或結束";
  else if (s.cal) why = "正在結束上次的床面校正，請稍後再試";
  else return true;
  return false;
}

// 畫面上的名字。使用者的檔案都有副檔名，沒有副檔名的就是這裡取的，網頁才會翻譯
static std::string label(const std::string &n) {
  const std::string l = lower(n);
  return l == lower(SHAPER_NAME) ? "共振補償測試塔" : l == lower(ADVANCE_NAME) ? "線性擠出測試線" : l == lower(SDTEST_NAME) ? "SD 卡測試" : n;
}
const char *UNSAVED = "（紀錄還沒存進板子，會自動再試；暫時不要拔電）";
static const char *STOPPED = "傳檔時按了緊急停止，沒有開始列印";
struct Defer { std::function<void()> f; bool on = true; ~Defer() { if (on) f(); } };

OpResult App::upload_begin(const std::string &raw, int64_t expected, int64_t need, bool own) {
  if (need < 0) need = expected;
  const std::string name = own ? raw : safe_gcode_name(raw);
  if (name.empty()) return {false, "只接受 .gcode、.gco 或 .g 檔案"};
  if (!own && (test_file(name) || lower(name) == lower(SDTEST_NAME))) return {false, "這個檔名保留給 PrintFerry 使用，請換一個"};
  std::string why;
  if (!enter(why)) return {false, why};
  up_.estop = estop_;
  Defer drop{[this] { upload_drop(); }};         // 從這裡開始，任何離開方式（包含記憶體不足）都會還卡並解鎖
  up_.serial = up_.unsaved = false; up_.sfn.clear(); up_.fd = -1; up_.mounted = up_.released = up_.swap_ok = up_.made = false; up_.err.clear(); up_.t0 = plat.ms();
  up_.buf.clear(); up_.buf.reserve(WR_CHUNK + 4096);
  up_.scan.reset(new GcodeScanner([this](const char *d, size_t n) { up_.buf.append(d, n); return flush_upload(false); }));
  up_.scan->budget(plat.room());
  up_.tmp = sd_.path() + "/" + TMP_NAME;
  { std::lock_guard<std::mutex> l(m_); up_.name = name; up_.expected = expected; up_.received = 0; up_.active = true; }
  OpResult res{true, name};                      // 先準備好，成功之後就不再配置記憶體

  // 以印表機剛剛回報的狀態為準；M7998 再由印表機自己把關一次，螢幕上搶先開始列印也不會動到 SD 卡
  if (!plat.link_settled()) return {false, "正在換鮑率，請稍後再傳"};
  if (!pr.refresh() || !idle_ready(why)) return {false, why.empty() ? "印表機沒有回應" : why};
  if (pr.state().link == Link::Std) { const OpResult r = std_upload(name, need); if (!r.ok) return r; drop.on = false; return res; }
  if (!sd_.usable()) return {false, "這塊板子用 UART 連接，只能傳給一般的 Marlin。強化版韌體請改用 USB（ESP32-S2 或 S3）"};
  if (pr.state().sd == 0) pr.idle_cmd("M21", 15000);
  up_.released = true;
  if (pr.state().sd != 2) {
    const CmdResult r = pr.idle_cmd("M22 H");
    if (!r.ok()) return {false, "無法放開 SD 卡：" + r.why()};
  }
  if (!pr.refresh() || pr.state().sd != 2) return {false, "印表機沒有放開 SD 卡，請確認已插好卡片"};
  std::string err;
  for (int i = 0; i < 5 && !(up_.mounted = sd_.mount(err)); i++) { const uint64_t t = plat.ms(); while (plat.ms() - t < 600) usleep(20000); }
  if (!up_.mounted) return {false, "無法讀取印表機的 SD 卡：" + err};
  up_.swap_ok = swap_recover();
  const uint64_t fr = sd_.free_bytes();
  if (need > 0 && fr < (uint64_t)need + 1024 * 1024) return {false, fmtf("SD 卡空間不足，剩下 %.1f MB", fr / 1048576.0)};
  up_.fd = ::open(up_.tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (up_.fd < 0) return {false, "無法在 SD 卡建立檔案（可能是防寫或已滿）"};
  up_.made = true;
  drop.on = false;
  return res;
}

static bool write_plain(const std::string &path, const std::string &data) {
  FILE *f = fopen(path.c_str(), "wb");
  if (!f) return false;
  bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
  ok = fflush(f) == 0 && ok; ok = fsync(fileno(f)) == 0 && ok;
  return fclose(f) == 0 && ok;
}

// 上次取代同名檔案時中斷：新檔不在就把舊檔改回來。紀錄和備份放在同一張卡上，換卡也不會搞混。
// 回傳 false：有一份不能確定的備份，兩邊都不動，這次也不能再取代同名檔案
bool App::swap_recover() {
  std::string n; const std::string old = sd_.path() + "/" + OLD_NAME, rec = sd_.path() + "/" + REC_NAME;
  struct stat st;
  if (::stat(old.c_str(), &st) == 0) {
    if (!read_file(rec, n, 512) || safe_gcode_name(n) != n || n.empty()) return false;
    const std::string target = sd_.path() + "/" + n;
    if (::stat(target.c_str(), &st) != 0) { if (errno != ENOENT || ::rename(old.c_str(), target.c_str())) return false; }
    else {                                        // 新檔已經就位。確定它不會配到舊的零件圖，才能刪備份
      std::string a; const uint32_t size = (uint32_t)st.st_size;
      if (!card_name(n, a) || !drop_metas(a)) { block_meta(size, n); return false; }
      if (::unlink(old.c_str())) return false;
    }
  }
  else if (errno != ENOENT) return false;
  return !::unlink(rec.c_str()) || errno == ENOENT;
}

// 剛改名時偶爾讀不到短檔名，多試幾次
bool App::card_name(const std::string &name, std::string &sfn) {
  for (int i = 0; i < 3; i++) { sfn.clear(); if (sd_.short_name(name, sfn) && !sfn.empty()) return true; }
  return false;
}
// 不看檔案清單：重開之後清單是空的，舊資料還在
bool App::drop_metas(const std::string &sfn) {
  const std::string head = lower(meta_path(sfn, 0)).substr(dir("meta/").size()), key = head.substr(0, head.size() - 1);
  DIR *p = opendir(dir("meta").c_str()); if (!p) return false;
  std::vector<std::string> v;
  while (dirent *e = readdir(p)) { const std::string n = e->d_name; if (n.size() > key.size() && lower(n.substr(0, key.size())) == key && n.find_first_not_of("0123456789", key.size()) == std::string::npos) v.push_back(n); }
  closedir(p);
  bool ok = true; for (auto &n : v) if (::unlink((dir("meta/") + n).c_str()) && errno != ENOENT) ok = false;
  return ok;
}
// 不確定卡片上是哪個檔案：這個大小的檔案都不顯示零件圖，免得停錯零件。同名檔案重新傳好之後才解除
bool App::block_meta(uint32_t size, const std::string &name) { { std::lock_guard<std::mutex> l(m_); no_meta_.insert({size, name}); } return store_blocks(); }
void App::unblock_meta(const std::string &name) {
  { std::lock_guard<std::mutex> l(m_); for (auto i = no_meta_.begin(); i != no_meta_.end();) if (i->second == name) i = no_meta_.erase(i); else ++i; }
  store_blocks();                                // 沒寫成功：重開之後這個檔案會看不到零件圖，但不會用錯
}
bool App::store_blocks() {
  std::string o; { std::lock_guard<std::mutex> l(m_); for (auto &x : no_meta_) o += fmtf("%s{\"size\":%u,\"name\":", o.empty() ? "[" : ",", (unsigned)x.first) + jstr(x.second) + "}"; }
  return o.empty() ? !::unlink(dir("nometa.json").c_str()) || errno == ENOENT : write_file_atomic(dir("nometa.json"), o + "]");
}
std::shared_ptr<GcodeMeta> App::find_meta(const std::string &sfn, uint32_t size, std::string *name) const {
  { std::lock_guard<std::mutex> l(m_); const auto i = no_meta_.lower_bound({size, ""}); if (i != no_meta_.end() && i->first == size) return nullptr; }
  return load_meta(meta_path(sfn, size), name);
}

bool App::flush_upload(bool all) {
  size_t off = 0;
  while (up_.buf.size() - off >= WR_CHUNK || (all && off < up_.buf.size())) {
    const size_t n = std::min(WR_CHUNK, up_.buf.size() - off);
    if (::write(up_.fd, up_.buf.data() + off, n) != (ssize_t)n) { up_.err = "寫入 SD 卡失敗（卡片已滿，或印表機又載入了 SD 卡）"; return false; }
    off += n;
  }
  up_.buf.erase(0, off);
  return true;
}

bool App::upload_write(const char *d, size_t n) {
  if (!up_.active || !up_.scan || !up_.scan->bad.empty()) return false;
  up_.received += n;
  return up_.scan->write(d, n);
}

// ---------------------------------------------------------------- 標準模式傳檔
// 一般的 Marlin 只收 8.3 短檔名，而且不能改名。用檔名加上雜湊，同一個檔案每次都一樣，不同檔案幾乎不會相同
static std::string std_sfn(const std::string &name) {
  std::string b; for (unsigned char c : name.substr(0, name.rfind('.'))) if (isalnum(c) && b.size() < 3) b += (char)toupper(c);
  uint32_t x = 2166136261u; for (unsigned char c : name) x = (x ^ c) * 16777619u;
  return b + fmtf("%05X", (unsigned)((x ^ x >> 20) & 0xFFFFF)) + ".GCO";
}
bool App::test_file(const std::string &sfn) {
  const std::string l = lower(sfn);
  for (const char *n : {SHAPER_NAME, ADVANCE_NAME}) if (l == lower(n) || l == lower(std_sfn(n))) return true;
  return false;
}
static bool has_unsupported(const CmdResult &r) { return r.refused == "unsupported"; }

// 先在板子裡記下正在寫哪個檔案：中途斷電或斷線，下次連上就把那個不完整的檔案刪掉
bool valid_sfn(const std::string &s);
static const char *LEFT_BAD = "板子讀不到「沒傳完的檔案」紀錄，或是紀錄太多了。不知道哪個檔案不完整，所以先不能列印或傳檔。請到「檔案」頁處理";
// 在檔案清單裡找根目錄的檔案。只讀不開，不會動到印表機目前打開的檔案。清單沒收完整就是 Unknown
App::Gone App::sd_listed(const std::string &sfn, uint32_t &size) {
  const CmdResult r = pr.list_find(sfn, 60000); bool in = false;
  if (!r.ok()) return Gone::Unknown;
  for (auto &l : r.lines) {
    if (l.find("Begin file list") != std::string::npos) in = true;
    else if (l.find("End file list") != std::string::npos) return in ? Gone::Absent : Gone::Unknown;
    else if (unsigned n; in && starts_with(lower(l), lower(sfn + " ").c_str()) && sscanf(l.c_str() + sfn.size(), " %u", &n) == 1) { size = n; return Gone::No; }
  }
  return Gone::Unknown;
}
// 刪掉根目錄的檔案。「刪除失敗」可能是本來就沒有，也可能是刪不掉，再看清單
App::Gone App::sd_gone(const std::string &sfn, uint32_t epoch) {
  const CmdResult d = pr.idle_cmd("M30 /" + sfn, 10000, epoch); uint32_t z;
  return !d.ok() ? Gone::Unknown : d.has("File deleted") ? Gone::Yes : d.has("Deletion failed") ? sd_listed(sfn, z) : Gone::Unknown;
}
// 讀板子裡的一筆紀錄。-1：有，但讀不到
static int read_mark(const std::string &p, std::string &f, size_t max) {
  struct stat sb; f.clear();
  if (::stat(p.c_str(), &sb)) return errno == ENOENT ? 0 : -1;
  if (read_file(p, f, max)) return 1;
  f.clear(); return -1;
}
static constexpr size_t MAX_SUSPECTS = 64;
// 每行一個小寫檔名，最後一定有換行。有一點不對就整份不能信
static bool parse_suspects(const std::string &t, std::vector<std::string> &v) {
  v.clear(); if (t.empty()) return false;         // 沒有名字的時候整個檔案會刪掉，空的就是壞了
  for (size_t i = 0, e; i < t.size(); i = e + 1) {
    if ((e = t.find('\n', i)) == std::string::npos) return false;
    const std::string f = t.substr(i, e - i); if (!valid_sfn(f) || lower(f) != f) return false;
    v.push_back(f);
  }
  return v.size() <= MAX_SUSPECTS;
}
// 記下或移除一個可能不完整的檔案。回傳 false：沒寫進板子
bool App::suspect(const std::string &sfn, bool add) {
  std::vector<std::string> v; { std::lock_guard<std::mutex> l(m_); if (left_bad_ && add) return false; v = suspects_; }
  const size_t n = v.size(); const std::string k = lower(sfn);
  v.erase(std::remove(v.begin(), v.end(), k), v.end());
  if (add) { if (v.size() >= MAX_SUSPECTS) return false; v.push_back(k); } else if (v.size() == n) return true;
  std::string t; for (auto &x : v) t += x + "\n";
  const std::string p = dir("suspect.txt");
  if (t.empty() ? ::unlink(p.c_str()) && errno != ENOENT : !write_file_atomic(p, t)) return false;
  std::lock_guard<std::mutex> l(m_); suspects_ = v; if (add) retired_.erase(std::remove(retired_.begin(), retired_.end(), k), retired_.end()); if (!add && lower(suspect_seen_) == k) suspect_seen_.clear();
  return true;
}
bool App::no_print(const std::string &sfn) const {      // 需持有 m_
  const std::string k = lower(sfn);
  return test_file(sfn) || (!left_[0].empty() && k == lower(left_[0])) || std::find(suspects_.begin(), suspects_.end(), k) != suspects_.end();
}
// 刪掉上次留下的檔案（partial.txt：沒傳完的；test.txt：校正的測試件），再清掉紀錄。沒有留下也算成功
bool App::clean_left(bool test, bool *sure, uint32_t epoch) {      // sure：印表機說真的刪掉了，不只是清單裡沒有
  std::string f; const std::string p = dir(test ? "test.txt" : "partial.txt"); const int got = read_mark(p, f, 64);
  if (!got) return true;
  if (test && !test_file(f)) {                    // 測試件的檔名是固定的，讀不到紀錄也知道要刪哪些
    for (const char *n : {SHAPER_NAME, ADVANCE_NAME}) { const Gone g = sd_gone(pr.state().link == Link::Std ? std_sfn(n) : n); if (g != Gone::Yes && g != Gone::Absent) return false; }
  }
  else if (bool good = false; !test && ([&] { std::lock_guard<std::mutex> l(m_); good = std::find(retired_.begin(), retired_.end(), lower(f)) != retired_.end(); }(), good)) {}      // 已經重新傳完：只清紀錄，不能刪檔案
  else if (!test && (got < 0 || !valid_sfn(f))) return false;      // 不知道是哪一個檔案：讓使用者決定
  else {
    const Gone g = sd_gone(f, epoch);
    if (g != Gone::Yes && g != Gone::Absent) return false;
    if (!test && !suspect(f, g == Gone::Absent)) return false;
    if (sure) *sure = g == Gone::Yes;
  }
  const bool ok = !::unlink(p.c_str()) || errno == ENOENT;
  if (ok) { if (!f.empty()) forget_file(f); left_read(); }
  return ok;
}
// 同一個短檔名以前記成沒傳完，現在是完整的檔案了：清掉紀錄。
// 回傳 false：沒寫成功，或一時讀不到、不知道裡面有沒有它。先記著，tick 會再試；讀得到之後照樣可以用
bool App::retire(const std::string &sfn) {
  const std::string k = lower(sfn), list = dir("suspect.txt"), part = dir("partial.txt"); std::string f, t; std::vector<std::string> v; bool ok = true;
  const int z = read_mark(list, f, 8192);         // 看檔案裡的，不看記憶體裡的：可能是讀不到的時候留下的
  if (z && (z < 0 || !parse_suspects(f, v))) ok = false;
  else if (std::find(v.begin(), v.end(), k) != v.end()) {
    for (auto &x : v) if (x != k) t += x + "\n";
    ok = t.empty() ? !::unlink(list.c_str()) || errno == ENOENT : write_file_atomic(list, t);
  }
  const int r = read_mark(part, f, 64);
  if (r < 0) ok = false; else if (r && lower(f) == k) ok = (!::unlink(part.c_str()) || errno == ENOENT) && ok;
  { std::lock_guard<std::mutex> l(m_); retired_.erase(std::remove(retired_.begin(), retired_.end(), k), retired_.end()); if (!ok) retired_.push_back(k); if (lower(suspect_seen_) == k) suspect_seen_.clear(); }
  left_read(); return ok;
}
void App::left_read() {                         // 畫面要提醒哪個檔案不能印
  std::string a, b, c; std::vector<std::string> v; const int x = read_mark(dir("partial.txt"), a, 64), z = read_mark(dir("suspect.txt"), c, 8192);
  const bool list = !z || (z > 0 && parse_suspects(c, v)), full = x && v.size() >= MAX_SUSPECTS && std::find(v.begin(), v.end(), lower(a)) == v.end();      // 滿了又多一個，記不下
  const bool bad = x < 0 || !list || (x && !valid_sfn(a)) || full; if (x && !valid_sfn(a)) a.clear();
  read_mark(dir("test.txt"), b, 64); if (!test_file(b)) b.clear();
  std::lock_guard<std::mutex> l(m_);
  auto good = [&](const std::string &f) { return std::find(retired_.begin(), retired_.end(), lower(f)) != retired_.end(); };      // 紀錄是舊的，檔案已經完整
  if (good(a)) a.clear();
  if (!list) v = suspects_;                       // 讀不到就先用記得的
  v.erase(std::remove_if(v.begin(), v.end(), good), v.end());
  left_[0] = a; left_[1] = b; suspects_ = v; left_bad_ = bad;
}
// 畫面上要提醒的那一個。一次只處理一個。?：紀錄讀不到、壞了或滿了。需持有 m_
std::string App::left_name(Link link) const {
  return left_bad_ ? "?" : !left_[0].empty() ? left_[0] : !suspect_seen_.empty() ? suspect_seen_ : link == Link::Std && wiz_.st == Wiz::None && !job_.active ? left_[1] : "";
}
// 使用者按了刪除。want：按下時畫面上的檔名，已經換了就不能刪
OpResult App::clean_now(const std::string &want) {
  left_read(); std::string now; bool part, seen; { std::lock_guard<std::mutex> l(m_); now = left_name(pr.state().link); part = !left_[0].empty(); seen = !part && !suspect_seen_.empty(); files_ok_ = false; }
  if (want.empty()) return {false, "這個網頁是舊的，請重新整理後再試"};      // 不知道使用者看到的是哪一個
  if (now.empty()) return {true, "已經沒有要刪除的檔案"};
  if (want != now) return {false, "要刪除的檔案已經換了，請看最新的畫面再按一次"};
  if (now == "?") {                               // 只清掉不能用的紀錄，不刪檔案
    std::string f; std::vector<std::string> v; const int r = read_mark(dir("partial.txt"), f, 64); bool ok = true;
    if (r < 0 || (r && !valid_sfn(f))) ok = !::unlink(dir("partial.txt").c_str()) || errno == ENOENT;
    const int z = read_mark(dir("suspect.txt"), f, 8192);
    if (z && (z < 0 || !parse_suspects(f, v) || v.size() >= MAX_SUSPECTS)) ok = (!::unlink(dir("suspect.txt").c_str()) || errno == ENOENT) && ok;
    left_read();
    return ok ? OpResult{true, "已清除紀錄。請把最近傳的檔案重新上傳再印"} : OpResult{false, "板子的內部儲存寫不進去，請重新啟動 PrintFerry 再試"};
  }
  bool sure = true, ok;
  if (seen) { const Gone g = sd_gone(now); ok = g == Gone::Yes && suspect(now, false); }
  else ok = clean_left(!part, &sure);
  if (!ok) return {false, "檔案還刪不掉，請確認印表機的 SD 卡已插好、沒有防寫"};
  return {true, sure ? "已刪除" : "卡片上找不到這個檔案，不能確定已經刪除。之後如果又出現，也不能列印，要重新上傳"};
}
OpResult App::std_upload(const std::string &name, int64_t) {
  up_.sfn = std_sfn(name);
  static const char *NO_DISK = "板子的內部儲存寫不進去，沒有開始傳檔";
  std::string why;
  // 舊的零件圖先作廢，檔案換掉之後才不會停錯零件
  if (!drop_metas(up_.sfn) || !forget_saved(up_.sfn)) return {false, NO_DISK};
  up_.unsaved = !flush_records(true);
  pr.idle_cmd("M21", 15000);
  // 同名的舊檔先刪掉，才記下「正在寫這個檔案」：之後任何時候重開，照紀錄刪掉的一定是沒傳完的，不會是好的檔案
  left_read(); { std::lock_guard<std::mutex> l(m_); if (left_bad_) return {false, LEFT_BAD}; }
  // 上次沒傳完的別的檔案：卡片可能已經換過，或檔案已經用電腦補好了，所以不自動刪，只記著不能印。要由使用者在檔案頁按刪除
  std::string old; { std::lock_guard<std::mutex> l(m_); old = left_[0]; }
  if (!old.empty() && lower(old) != lower(up_.sfn) && (!suspect(old, true) || (::unlink(dir("partial.txt").c_str()) && errno != ENOENT))) return {false, "還有沒傳完的檔案要處理，請先到「檔案」頁按「刪除」"};
  switch (sd_gone(up_.sfn)) { case Gone::Yes: case Gone::Absent: break; case Gone::No: return {false, "SD 卡上的同名舊檔刪不掉，請確認卡片沒有防寫"}; default: return {false, "印表機沒有讀到 SD 卡"}; }
  // 這個檔名以前傳完過、只是紀錄還沒清掉：那個檔案已經刪了，從現在起它又是沒傳完的
  { std::lock_guard<std::mutex> l(m_); retired_.erase(std::remove(retired_.begin(), retired_.end(), lower(up_.sfn)), retired_.end()); }
  if (!write_file_atomic(dir("partial.txt"), up_.sfn)) return {false, NO_DISK};
  left_read();
  std::string().swap(up_.buf);                    // 逐行送，不需要大緩衝
  up_.serial = true; up_.closed = false; { const PState s = pr.state(); up_.epoch = s.epoch; up_.cards = s.cards; }
  if (!pr.save_begin("/" + up_.sfn, why)) { up_.serial = false; return {false, why}; }      // 不確定檔案有沒有建立，紀錄留給 tick 去刪
  up_.made = true;
  up_.scan->lines = [this](const std::string &l) { if (pr.save_line(l)) return true; up_.err = "傳到一半印表機沒有回應，或一直收到錯誤的資料"; return false; };
  return {true, ""};
}
OpResult App::std_finish(bool print, std::string *sfn_out, uint32_t *size_out) {      // upload_finish 已經備好收尾
  if (!up_.scan->finish()) return {false, !up_.scan->bad.empty() ? up_.scan->bad : up_.err.empty() ? "寫入 SD 卡失敗" : up_.err};
  auto meta = std::make_shared<GcodeMeta>(std::move(up_.scan->meta()));
  if (!meta->has_motion) return {false, "這個檔案裡沒有列印內容，請確認是切片後的 G-code"};
  if (!pr.save_end()) return {false, "印表機沒有確認存檔，已取消"};
  up_.closed = true; up_.serial = false;                            // 檔案已經關好；之後失敗只要刪檔
  const std::string sfn = up_.sfn, name = up_.name; const uint32_t size = meta->bytes;
  // 讓印表機自己說大小，和送出去的一個位元組都不能差。只傳不印就看檔案清單，不去打開它：
  // 開著的檔案關不掉，這塊板子之後重開會分不出是不是暫停中的列印。清單裡找不到（檔案太多、沒有大小）才打開
  uint32_t got = 0; const Gone in = print ? Gone::Absent : sd_listed(sfn, got); bool open = in == Gone::No; CmdResult r;
  if (!open) r = pr.idle_cmd("M23 /" + sfn, 15000);
  // 中間有哪一次沒回答，印表機就可能重開過、換了卡片：之後就算沒成功，也不能自動刪檔
  if (in == Gone::Unknown || (in != Gone::No && !r.ok())) up_.closed = false;
  for (auto &l : r.lines) { const size_t p = l.find("Size: "); if (l.find("File opened") != std::string::npos && p != std::string::npos) { open = true; got = strtoul(l.c_str() + p + 6, nullptr, 10); } }
  if (!open || got != size) return {false, open ? fmtf("印表機收到的大小不對（%u，應該是 %u），已取消", (unsigned)got, (unsigned)size) : "傳完之後印表機打不開檔案，已取消"};
  if (!suspect(sfn, false) || (::unlink(dir("partial.txt").c_str()) && errno != ENOENT)) return {false, "板子的內部儲存寫不進去，已取消；請重新啟動 PrintFerry 再試"};      // 紀錄還在的話，下次會把這個檔案刪掉
  left_read(); up_.made = false;
  const bool kept = save_meta(sfn, size, name, *meta);
  { std::lock_guard<std::mutex> l(m_);
    files_.erase(std::remove_if(files_.begin(), files_.end(), [&](const FileEntry &f) { return f.sfn == sfn; }), files_.end());
    files_.push_back({sfn, name, size, kept, meta->est_sec, (int)meta->objects.size()}); files_ok_ = false; }
  if (sfn_out) *sfn_out = sfn;
  if (size_out) *size_out = size;
  OpResult res{true, "已傳到印表機 SD 卡"};
  // 檢查碼只有 8 位元，壞得多的時候會有漏網的。雜訊多就不自動開始
  const uint32_t bad = pr.save_noise();
  const bool noisy = bad >= 3 && bad > size / 500000;
  if (print && noisy) res = {false, fmtf("檔案已傳完，但線路雜訊太多（%u 行收到時是壞的），內容可能有錯，所以沒有開始列印。請換一條短的線或降低鮑率，再傳一次", (unsigned)bad)};
  else if (print && up_.estop != estop_) res = {false, STOPPED};
  else if (print) { res = start_on_printer(sfn, size); if (!res.ok) res.msg = "檔案已傳完，但沒有開始列印：" + res.msg; }
  if (!kept) res.msg += "（零件資料沒存成功，這次看不到零件圖）";
  if (up_.unsaved) res.msg += UNSAVED;
  return res;
}

// 回傳 false：設定沒填，印表機也沒回報，220 只是拿來畫圖用的
bool App::area(float &x, float &y) const {
  const Settings c = settings(); const PState s = pr.state();
  x = c.bed_x ? c.bed_x : s.area_x > 0 ? s.area_x : 220; y = c.bed_y ? c.bed_y : s.area_y > 0 ? s.area_y : 220;
  return (c.bed_x || s.area_x > 0) && (c.bed_y || s.area_y > 0);
}

bool App::give_back_sd() {
  if (!sd_.unmount()) return false;             // 還沒完全放開就讓印表機載入，兩邊會同時寫壞卡片
  const CmdResult r = pr.idle_cmd("M21 H", 15000);
  return pr.refresh() && pr.state().sd == 1 && (r.ok() || pr.state().media == 1);
}

bool App::upload_drop() noexcept {
  bool clean = true;
  try {
    if (up_.fd >= 0) { ::close(up_.fd); up_.fd = -1; }
    if (up_.serial) up_.closed = pr.save_end();
    if (up_.made && !up_.sfn.empty()) {           // 標準模式：刪掉不完整的檔案。現在刪不掉，tick 之後會再試
      // 中間斷過線或換過卡片：同名的可能是另一張卡片上的好檔案。紀錄留著，不能印，由使用者決定要不要刪
      // 沒聽到它說檔案關好了也一樣：可能是重開過、換了卡片，只是這邊沒聽到
      const PState s = pr.state(); if (!up_.closed || s.epoch != up_.epoch || s.cards != up_.cards || !clean_left(false, nullptr, up_.epoch)) clean = false;
      up_.made = false;
    }
    up_.serial = false;
    if (up_.made && ::unlink(up_.tmp.c_str()) && errno != ENOENT) clean = false;
    up_.made = false;
    up_.scan.reset(); std::string().swap(up_.buf);
    if (up_.released) give_back_sd();             // 沒成功的話 tick 會再試
  } catch (...) {}
  up_.mounted = up_.released = false; up_.active = false;
  flow_.unlock();
  return clean;
}

void App::upload_abort() { if (up_.active) upload_drop(); }

OpResult App::upload_finish(bool print, std::string *sfn_out, uint32_t *size_out) {
  if (!up_.active) return {false, "沒有進行中的傳檔"};
  Defer drop{[this] { upload_drop(); }};
  if (up_.received == 0) return {false, "檔案是空的"};
  if (up_.serial) return std_finish(print, sfn_out, size_out);
  if (!up_.scan->finish()) return {false, upload_why()};
  if (!flush_upload(true)) return {false, up_.err.empty() ? "寫入 SD 卡失敗" : up_.err};
  auto meta = std::make_shared<GcodeMeta>(std::move(up_.scan->meta()));
  if (!meta->has_motion) return {false, "這個檔案裡沒有列印內容，請確認是切片後的 G-code"};
  const bool synced = ::fsync(up_.fd) == 0;
  const bool closed = ::close(up_.fd) == 0;
  up_.fd = -1;
  struct stat st;
  auto bad = [&](const char *m) { ::unlink(up_.tmp.c_str()); return OpResult{false, m}; };
  if (!synced || !closed || ::stat(up_.tmp.c_str(), &st) || (uint32_t)st.st_size != meta->bytes) return bad("寫入後的檔案大小不對，已刪除");
  const std::string final = sd_.path() + "/" + up_.name, old = sd_.path() + "/" + OLD_NAME, rec = sd_.path() + "/" + REC_NAME;
  const bool replace = ::stat(final.c_str(), &st) == 0;
  std::string sfn; const std::string name = up_.name; const uint32_t size = meta->bytes;
  // 舊的零件圖一定要先作廢：之後任何一步失敗或斷電，都不能把舊圖配上新檔案，否則會停錯零件
  static const char *NO_META = "板子的內部儲存寫不進去，沒有更換檔案；請重新啟動 PrintFerry 再試", *NO_NAME = "讀不到檔案在卡片上的短檔名，沒有更換檔案；請再傳一次";
  const uint32_t was = replace ? (uint32_t)st.st_size : 0; std::string sfn0;
  std::set<std::pair<uint32_t, std::string>> before; { std::lock_guard<std::mutex> l(m_); before = no_meta_; }
  auto unmark = [&] { { std::lock_guard<std::mutex> l(m_); no_meta_ = before; } store_blocks(); };
  if (replace) {                                  // 先把舊檔改名留著，新檔就位後才刪
    // 上次的備份還沒收拾好就不能再用同一個備份檔名，否則會弄丟其中一份
    if (!up_.swap_ok) return bad("SD 卡上有一份沒收拾完的備份 XLBOLD.BAK，沒有取代同名檔案；請換個檔名，或用電腦確認後刪除它");
    if (!card_name(name, sfn0)) return bad(NO_NAME);
    if (!drop_metas(sfn0) || !forget_saved(sfn0)) return bad(NO_META);
  }
  // 換檔之前先在板子裡記下「這個大小的檔案不顯示零件圖」，全部確認完才解除。中途斷電，重開之後也還有效
  if (!block_meta(size, name) || (replace && !block_meta(was, name))) { unmark(); return bad(NO_META); }
  if (replace) {
    if (!write_plain(rec, up_.name)) { unmark(); ::unlink(rec.c_str()); return bad("無法取代同名的舊檔案，舊檔案還在"); }
    if (::rename(final.c_str(), old.c_str())) { unmark(); ::unlink(rec.c_str()); return bad("無法取代同名的舊檔案，舊檔案還在"); }
  }
  if (::rename(up_.tmp.c_str(), final.c_str())) {
    if (!replace) unmark(); else if (!::rename(old.c_str(), final.c_str())) { ::unlink(rec.c_str()); std::string back; if (card_name(name, back) && back == sfn0) unmark(); }
    return bad("無法改成正式檔名");
  }
  up_.made = false;
  const bool named = card_name(name, sfn);
  if (!named || !drop_metas(sfn) || !forget_saved(sfn)) {      // 不能確定新檔案不會配到舊圖或舊紀錄：換回原來的檔案，每一步都要確認成功
    if (!::unlink(final.c_str()) && (!replace || !::rename(old.c_str(), final.c_str()))) {
      std::string back; if (replace) ::unlink(rec.c_str());
      if (!replace || (card_name(name, back) && back == sfn0)) unmark();
      return {false, named ? NO_META : NO_NAME};
    }
    // 備份和紀錄都留在卡片上，下次傳檔時再處理
    return {false, replace ? "檔案只換到一半，卡片上這個檔案可能是新的，也可能不見了。請先不要列印它，重新傳一次；舊檔案留在 XLBOLD.BAK" : "檔案沒有完整處理好。請先不要列印它，重新傳一次"};
  }
  if (replace && !::unlink(old.c_str())) ::unlink(rec.c_str());
  up_.unsaved = !flush_records(true);
  unblock_meta(name);
  const bool kept = save_meta(sfn, size, name, *meta);
  up_.mounted = false;
  const bool back = give_back_sd();
  up_.released = !back;
  { std::lock_guard<std::mutex> l(m_);
    files_.erase(std::remove_if(files_.begin(), files_.end(), [&](const FileEntry &f) { return f.sfn == sfn; }), files_.end());
    files_.push_back({sfn, name, size, kept, meta->est_sec, (int)meta->objects.size()}); files_ok_ = false; }
  if (sfn_out) *sfn_out = sfn;
  if (size_out) *size_out = size;
  if (!retire(sfn)) up_.unsaved = true;
  if (!back) return {false, std::string("檔案已寫入，但印表機沒有重新載入 SD 卡；請在印表機螢幕按「載入儲存卡」") + (up_.unsaved ? UNSAVED : "")};
  OpResult res{true, "已傳到印表機 SD 卡"};
  if (print && up_.estop != estop_) res = {false, STOPPED};
  else if (print) {
    res = start_on_printer(sfn, size);
    if (!res.ok) res.msg = "檔案已傳完，但沒有開始列印：" + res.msg;
  }
  if (!kept) res.msg += "（零件資料沒存成功，這次看不到零件圖）";
  if (up_.unsaved) res.msg += UNSAVED;
  return res;
}

bool valid_host(const std::string &s) {
  return !s.empty() && s.size() <= 32 && s[0] != '-' && s.back() != '-' && std::all_of(s.begin(), s.end(), [](unsigned char c) { return islower(c) || isdigit(c) || c == '-'; });
}
bool valid_sfn(const std::string &s) {
  if (s.empty() || s.size() > 64) return false;          // 加上編號後要放得進印表機一行 95 個字元
  for (unsigned char c : s) if (c <= ' ' || c == 0x7F || strchr("\"*:<>?|;\\", c)) return false;
  const std::string l = lower(s);
  const size_t p = l.rfind('.');
  return p != std::string::npos && (l.compare(p, std::string::npos, ".gco") == 0 || l.compare(p, std::string::npos, ".g") == 0 || l.compare(p, std::string::npos, ".gcode") == 0);
}

// 需持有 flow_。印表機會自己確認閒置、檔案存在、大小相同，才一次完成選檔與開始
OpResult App::start_on_printer(const std::string &sfn, uint32_t size, uint32_t queued) {
  if (!queued) { std::lock_guard<std::mutex> l(m_); queue_settle(); if (queue_wait_) return {false, "印表機還沒回答上一次的開始要求，請稍等"}; }      // 一次只等一個，才不會把別的結果當成它的
  bool dirty; { std::lock_guard<std::mutex> l(m_); dirty = wiz_.dirty; }
  if (dirty && !wiz_own_ && !wiz_restore()) return {false, "校正時改過的參數還沒還原，沒有開始列印；請稍後再試"};
  { std::lock_guard<std::mutex> l(m_); next_sfn_ = sfn; next_size_ = size; next_name_ = sfn; for (auto &f : files_) if (f.sfn == sfn) next_name_ = f.name; }
  if (pr.state().link == Link::Std) {
    if (!pr.refresh() || pr.state().job != Job::Idle) return {false, "印表機不是閒置狀態，沒有開始列印"};
    const CmdResult o = pr.idle_cmd("M23 /" + sfn, 15000);
    if (!o.ok()) return {false, o.why()};
    bool same = false; for (auto &l : o.lines) { const size_t p = l.find("Size: "); if (l.find("File opened") != std::string::npos && p != std::string::npos) same = strtoul(l.c_str() + p + 6, nullptr, 10) == size; }
    if (!same) return {false, o.has("File opened") ? "SD 卡上的檔案大小和清單不同，請重新讀取檔案清單" : "印表機打不開這個檔案"};
    const CmdResult g = pr.idle_cmd("M24", 15000);
    if (!g.ok() && g.status != CmdStatus::Pending) return {false, g.why()};
    return {true, g.ok() ? "開始列印" : "已要求開始列印", !g.ok()};
  }
  const CmdResult r = pr.idle_cmd(fmtf("M7995 S%u /", (unsigned)size) + sfn, 15000);
  if (r.status == CmdStatus::Pending) return {true, "已要求開始列印", true};
  if (!r.ok()) return {false, r.why()};
  pr.refresh();
  return {true, "開始列印"};
}

OpResult App::start_file(const std::string &from, uint32_t want, uint32_t queued) {
  const std::string sfn = from.substr(std::min(from.size(), from.find_first_not_of('/')));      // 前面多一個斜線也是同一個檔案
  if (!valid_sfn(sfn)) return {false, "檔名不正確或資料夾太深"};
  if (test_file(sfn)) return {false, "這是校正用的測試件，請從「校正」頁重新開始，參數才會自動還原"};
  std::string why;
  if (!enter(why)) return {false, why};
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  uint32_t size = 0;
  bool bad; { std::lock_guard<std::mutex> l(m_); bad = left_bad_; } if (bad) left_read();      // 可能只是一時讀不到
  { std::lock_guard<std::mutex> l(m_); if (left_bad_) return {false, LEFT_BAD}; if (no_print(sfn)) return {false, "這個檔案沒有傳完，不能列印"}; }
  { std::lock_guard<std::mutex> l(m_); for (auto &f : files_) if (f.sfn == sfn) size = f.size; }
  // 從紀錄再印一次：印表機會自己確認檔案還在、大小也相同
  if (want) { if (size && size != want) return {false, "SD 卡裡的這個檔案已經換過了，請到「檔案」頁選擇"}; size = want; }
  if (!size) return {false, "清單裡沒有這個檔案，請先重新讀取"};
  {
    std::lock_guard<std::mutex> l(m_);
    queue_settle(); if (queue_wait_) return {false, "印表機還沒回答上一次的開始要求，請稍等"};
    // 等輪到自己的時候，檔案可能剛被換掉
    if (queued && std::none_of(queue_.begin(), queue_.end(), [&](const Queued &q) { return q.id == queued && q.sfn == sfn && q.size == want; })) return {false, "佇列裡的這個檔案已經換過了，請看最新的畫面"};
    queue_wait_ = queued;
  }
  const OpResult r = start_on_printer(sfn, size, queued);
  if (queued && !r.pending) { std::lock_guard<std::mutex> l(m_); queue_wait_ = 0; }
  return r;
}

OpResult App::delete_file(const std::string &sfn, double size) {      // size：畫面上看到的大小
  if (!valid_sfn(sfn)) return {false, "檔名不正確"};
  std::string why;
  if (!enter(why)) return {false, why};
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  if (size >= 0) {                               // 清單可能是之前讀的，卡片也可能換過：刪除前再看一次
    uint32_t z = 0; const Gone g = sd_listed(sfn, z);
    if (g != Gone::No || z != size) {
      std::lock_guard<std::mutex> l(m_); if (g != Gone::Unknown) files_ok_ = false;
      return {false, g == Gone::Unknown ? "讀不到 SD 卡的檔案清單，沒有刪除，請再試一次" : g == Gone::Absent ? "SD 卡裡已經沒有這個檔案" : "這個檔案已經換過了，沒有刪除。請重新讀取檔案清單"};
    }
  }
  if (!drop_metas(sfn)) return {false, "板子的內部儲存寫不進去，沒有刪除；請重新啟動 PrintFerry 再試"};      // 先作廢零件圖，之後同名的檔案才不會用到
  const CmdResult r = pr.idle_cmd("M30 /" + sfn, 10000);
  if (!r.ok()) return {false, r.why()};
  if (!r.has("File deleted")) return {false, "印表機沒有刪除這個檔案"};
  suspect(sfn, false); forget_file(sfn); const bool saved = flush_records(true);
  std::lock_guard<std::mutex> l(m_);
  for (auto it = files_.begin(); it != files_.end(); ++it) if (it->sfn == sfn) { files_.erase(it); break; }
  return {true, std::string("已刪除") + (saved ? "" : UNSAVED)};
}

bool App::refresh_files(OpResult &res) {
  std::string why;
  if (!enter(why)) { res = {false, why}; return false; }
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock); const uint32_t ep = pr.state().epoch;
  CmdResult r = pr.idle_cmd("M20 L", 20000);
  if (r.ok() && r.has("No media")) { if (pr.state().sd == 2) give_back_sd(); else pr.idle_cmd("M21", 15000); r = pr.idle_cmd("M20 L", 20000); }
  if (!r.ok()) { res = {false, r.why()}; return false; }
  if (r.has("No media")) { res = {false, "印表機沒有讀到 SD 卡"}; return false; }
  std::vector<FileEntry> v; bool in = false; std::string seen;
  for (auto &ln : r.lines) {
    if (ln.find("Begin file list") != std::string::npos) { in = true; continue; }
    if (ln.find("End file list") != std::string::npos) break;
    if (!in) continue;
    const size_t a = ln.find(' '); if (a == std::string::npos) continue;
    char *e; const unsigned long sz = strtoul(ln.c_str() + a + 1, &e, 10);
    FileEntry f; f.sfn = ln.substr(0, a); f.size = sz; f.name = trim(e);
    if (f.name.empty()) f.name = f.sfn;
    if (!valid_sfn(f.sfn)) continue;
    { std::lock_guard<std::mutex> l(m_); if (std::find(suspects_.begin(), suspects_.end(), lower(f.sfn)) != suspects_.end()) seen = f.sfn; if (no_print(f.sfn)) continue; }      // 沒傳完的和測試件，不能印
    std::string nm;
    if (auto m = find_meta(f.sfn, f.size, &nm)) { f.has_meta = true; f.est = m->est_sec; f.objects = m->objects.size(); if (!nm.empty()) f.name = nm; }
    v.push_back(std::move(f));
    if (v.size() >= 300) break;
  }
  if (pr.state().epoch != ep) { res = {false, "印表機正在忙，請稍後再試"}; return false; }      // 讀到一半重新接上：不知道是哪一張卡片的
  std::lock_guard<std::mutex> l(m_);
  files_.swap(v); files_ok_ = true; files_epoch_ = ep; suspect_seen_ = seen;
  res = {true, ""};
  return true;
}

// ---------------------------------------------------------------- 列印工作
// 切片軟體沒寫重量時用長度估算（1.75 mm、PLA 密度）
float App::grams_of(const GcodeMeta &m) { return m.filament_g > 0 ? m.filament_g : m.filament_mm * 2.405f * 1.24f / 1000; }
static std::string reason_en(const std::string &w) {
  static const char *T[][2] = {{"手動停止", "stopped by you"}, {"在印表機上停止", "stopped at the printer"}, {"印表機重新啟動", "the printer restarted"}, {"印表機緊急停止", "emergency stop"}};
  for (auto &t : T) if (w == t[0]) return t[1];
  return w.empty() ? "unknown reason" : w;
}
std::string App::reason(const std::string &w) const { return en() ? reason_en(w) : w; }
void App::on_job(const JobEvent &e) {
  if (e.type == JobEvent::Ended) {
    std::lock_guard<std::mutex> l(m_);
    if (job_.active) {
      Hist h;
      h.name = job_.name; h.at = plat.now(); h.secs = (uint32_t)((plat.ms() - job_.started_ms) / 1000);
      h.ok = e.completed; h.why = e.reason; h.grams = job_.meta ? grams_of(*job_.meta) : 0;
      const uint32_t total = e.size ? e.size : job_.size; const double used = h.ok ? h.grams : total ? h.grams * std::min(1.0, (double)e.pos / total) : 0;      // 沒印完就照進度算
      h.cancelled = __builtin_popcount(job_.cancelled); if (job_.exact && !test_file(job_.sfn)) { h.sfn = job_.sfn; h.size = job_.size; }
      stats_.jobs++; stats_.ok += h.ok; stats_.secs += h.secs; stats_.grams += used; charge(used);
      const bool E = cfg_.lang == "en"; const unsigned hh = h.secs / 3600, mm = h.secs / 60 % 60;
      const std::string n = h.name.empty() ? E ? "This print" : "這次列印" : h.name.substr(0, h.name.rfind('.'));
      if (const double e = h.secs / 3600.0 * cfg_.hourly(); job_.paid > 0 || e > 0) { h.cost = (float)(job_.paid + e); stats_.cost += h.cost; }
      wear(h.secs, E);
      const size_t q = queue_.size(); const std::string more = !q ? "" : fmtf(E ? ". %u more in the queue: clear the bed, then start the next one" : "。佇列裡還有 %u 個，清空床面後就可以開始下一個", (unsigned)q);
      if (h.ok) { if (cfg_.done_on) notice(E ? "Print finished" : "印完了", n + (E ? " took " + (hh ? fmtf("%u h ", hh) : "") + fmtf("%u min", mm) : "，花了 " + (hh ? fmtf("%u 小時 ", hh) : "") + fmtf("%u 分", mm)) + more, false, true); }
      else if (cfg_.fail_on && h.why != "手動停止" && h.why != "印表機緊急停止") notice(E ? "Print did not finish" : "沒有印完", n + (E ? ": " + reason_en(h.why) : "：" + h.why), true);     // 自己按的停止不用通知；緊急停止另外會通知
      if (wiz_.st == Wiz::Print) { if (!wiz_.result) wiz_.result = h.ok ? 1 : 2; }
      else if (h.ok && pr.state().link == Link::Ok && cfg_.off_on && !cfg_.off_url.empty() && wiz_.st == Wiz::None) { off_pending_ = true; off_cool_ = 0; off_epoch_ = pr.state().epoch; }      // 校正還沒選好就不關
      hist_.insert(hist_.begin(), h); if (hist_.size() > 50) hist_.pop_back();
      hist_dirty_ = stats_dirty_ = true;
    }
    queue_taken();
    job_ = JobInfo(); find_pending_ = job_known_ = false; job_dirty_ = job_old_ = true; if (paid_.charged > 0) { paid_ = Paid(); spool_dirty_ = true; }
    return;
  }
  std::lock_guard<std::mutex> l(m_);
  job_ = JobInfo(); job_.active = true; job_.epoch = e.epoch; job_.id = e.id; off_pending_ = job_known_ = false;
  if (wiz_.st == Wiz::Print) wiz_.job = e.id;
  job_.started = plat.now(); job_.started_ms = plat.ms();
  if (e.type == JobEvent::Started) { job_dirty_ = true; if (paid_.charged > 0) { paid_ = Paid(); spool_dirty_ = true; } }      // 新的列印，舊的紀錄作廢
  find_pending_ = true; find_restored_ = e.type == JobEvent::Found; find_tries_ = 0;
}

// 在 tick 執行緒：問印表機正在印哪個檔案，並載入零件資料。
// job.json 只有在列印編號完全相同時才採用；同一個檔案重印一次就是不同的編號。
void App::find_job() {
  uint32_t id; { std::lock_guard<std::mutex> l(m_); id = job_.id; }
  const PState ps = pr.state();
  if (!ps.job_id || ps.job_id != id) return;
  std::string sfn, lng, t; uint32_t size = ps.size; time_t started = 0; bool mine = false, exact = false; std::string was; uint32_t was_size = 0; time_t was_at = 0;
  bool old; { std::lock_guard<std::mutex> l(m_); old = job_old_; }
  if (!old && read_file(dir("job.json"), t)) if (cJSON *o = cJSON_Parse(t.c_str())) {
    if (jn(o, "id", 0) == (double)id) { mine = true; sfn = js(o, "sfn"); size = (uint32_t)jn(o, "size", 0); started = (time_t)jn(o, "started", 0); exact = jb(o, "exact", false); }
    else if (jb(o, "exact", false)) { was = js(o, "sfn"); was_size = (uint32_t)jn(o, "size", 0); was_at = (time_t)jn(o, "started", 0); }
    cJSON_Delete(o);
  }
  if (!mine) {
    const CmdResult r = pr.cmd("M27 C", 3000);
    if (r.status == CmdStatus::Parked) return;        // 印表機停在暫停或換線，繼續後再問
    std::string full;
    for (auto &ln : r.lines) {
      if (starts_with(ln, "XLB file=/")) full = trim(ln.substr(10));       // 完整路徑，才分得出不同資料夾裡的同名檔案
      const size_t p = ln.find("Current file: ");
      if (p == std::string::npos) continue;
      const std::string v = trim(ln.substr(p + 14));
      const size_t sp = v.find(' ');
      sfn = v.substr(0, sp); lng = sp == std::string::npos ? "" : trim(v.substr(sp + 1));
    }
    if (!sfn.empty() && sfn[0] != '(' && !full.empty()) { sfn = full; exact = true; }
    size = pr.state().size;
    if (sfn.empty() || sfn[0] == '(') { std::lock_guard<std::mutex> l(m_); if (++find_tries_ > 20) find_pending_ = false; return; }
  }
  if (!size || pr.state().job_id != id) return;
  std::string key = sfn, nm, asked;
  { std::lock_guard<std::mutex> l(m_); if (next_size_ == size) { if (exact && lower(next_sfn_) == lower(sfn)) { asked = next_name_; key = next_sfn_; } } }
  // 標準模式只說得出檔名，不說資料夾。我們傳的檔案名字帶有雜湊，名字和大小都對才認定是它
  if (!mine && pr.state().link == Link::Std) { std::string base = sfn; for (auto &c : base) c = toupper((unsigned char)c); if (base.size() > 6 && find_meta(base, size, &nm)) { exact = true; key = base; } }
  std::shared_ptr<GcodeMeta> m; if (exact) m = find_meta(key, size, &nm);      // 不確定是哪個檔案就不顯示零件，免得停錯
  std::lock_guard<std::mutex> l(m_);
  if (!job_.active || job_.id != id) return;
  job_.sfn = key; job_.size = size; job_.meta = m; job_.exact = exact; const bool same = adopt_paid(pr.state()); queue_taken();
  if (!mine && same && find_restored_ && exact && pr.state().link == Link::Std && was == key && was_size == size) started = was_at;      // 標準模式重開後編號會換：同一個檔案，接著算時間
  job_.name = !nm.empty() ? nm : !asked.empty() ? asked : !lng.empty() ? lng : sfn;
  job_.name = label(job_.name);
  if (started) {
    job_.started = started;
    const time_t n = plat.now();
    if (n > started && n - started < 7 * 86400) job_.started_ms = plat.ms() - (uint64_t)(n - started) * 1000;   // 無號數相減後仍可正確計時
  }
  find_pending_ = false;
  save_job();
  const float need = m ? grams_of(*m) : 0;
  const Spool *sp = spool_in_use(); const bool E = cfg_.lang == "en";
  if (!mine && !find_restored_ && sp && m && !same_material(m->filament_type, sp->material))
    notice(E ? "Different filament" : "線材種類不同", fmtf(E ? "This file was sliced for %s, but the spool in use is %s" : "這個檔案是用 %s 切片的，但使用中的線材是 %s", m->filament_type.c_str(), sp->material.c_str()), true);
  if (!mine && !find_restored_ && sp && need > sp->left) {
    notice(E ? "Filament may run out" : "線材可能不夠", fmtf(E ? "This print needs %.0f g and the spool has about %.0f g left" : "這次要用 %.0f g，這捲大約只剩 %.0f g", need, sp->left), true);
  }
}

std::string App::stats_str(const Stats &s) {
  std::string o = fmtf("{\"jobs\":%u,\"ok\":%u,\"secs\":%.0f,\"grams\":%.1f,\"cost\":%.2f,\"svc\":[", (unsigned)s.jobs, (unsigned)s.ok, s.secs, s.grams, s.cost);
  for (auto &v : s.svc) o += fmtf("%s[%.0f,%lld]", &v == s.svc ? "" : ",", v.secs, (long long)v.at);
  return o + "]}";
}
bool App::flush_records(bool now) {
  std::lock_guard<std::mutex> io(io_m_);
  std::string h, s, j, sp, q; bool wh, ws, wj, wp, wq, gone = false, late = false;
  {
    std::lock_guard<std::mutex> l(m_);
    if (!(hist_dirty_ || stats_dirty_ || job_dirty_ || spool_dirty_ || queue_dirty_)) return true;
    if (!now && plat.ms() < flush_at_) return false;
    // 還讀不到的紀錄先不寫，等讀到之後合在一起再寫
    auto take = [&](bool &d, Rec r) { const bool w = d && !unread(r); if (w) d = false; else late |= d; return w; };
    wh = take(hist_dirty_, HIST); ws = take(stats_dirty_, STATS); wp = take(spool_dirty_, SPOOLS); wq = take(queue_dirty_, QUEUE); wj = job_dirty_; job_dirty_ = false;
    if (late) flush_at_ = plat.ms() + 1000;
    if (wp) { sp = spools_str(); if (paid_.charged > 0) { sp.pop_back(); sp += fmtf(",\"job\":{\"id\":%u,\"size\":%u,\"charged\":%.2f,\"paid\":%.4f,\"file\":", (unsigned)paid_.id, (unsigned)paid_.size, paid_.charged, paid_.paid) + jstr(paid_.sfn) + "}}"; } }
    if (wq) q = queue_str();
    if (wh) { h = "["; for (size_t i = 0; i < hist_.size(); i++) h += (i ? "," : "") + hist_item(hist_[i]); h += "]"; }
    if (ws) s = stats_str(stats_);
    if (wj) {
      if (!job_.active) gone = true;
      else if (!job_.sfn.empty()) j = fmtf("{\"id\":%u,\"sfn\":\"%s\",\"size\":%u,\"started\":%lld,\"exact\":%s}", (unsigned)job_.id, json_escape(job_.sfn).c_str(), (unsigned)job_.size, (long long)job_.started, job_.exact ? "true" : "false");
      else gone = !find_restored_;             // 重新連上、還沒查到檔案時，舊紀錄等一下要用
    }
  }
  if (wp) wp = !write_file_atomic(dir("spools.json"), sp);      // 先寫這個：舊版的線材重量在 stats.json 裡，搬好了才能改寫它
  if (wq) wq = !write_file_atomic(dir("queue.json"), q);
  if (wh) wh = !write_file_atomic(dir("history.json"), h);
  if (ws && !wp) ws = !write_file_atomic(dir("stats.json"), s);
  const bool put = wj && (gone || !j.empty());
  if (wj) wj = gone ? ::unlink(dir("job.json").c_str()) && errno != ENOENT : !j.empty() && !write_file_atomic(dir("job.json"), j);
  if (put && !wj) { std::lock_guard<std::mutex> l(m_); job_old_ = false; }
  if (wh || ws || wj || wp || wq) { std::lock_guard<std::mutex> l(m_); hist_dirty_ |= wh; stats_dirty_ |= ws; job_dirty_ |= wj; spool_dirty_ |= wp; queue_dirty_ |= wq; flush_at_ = plat.ms() + 5000; return false; }      // 沒寫成功，等一下再試
  return !late;
}
bool App::forget_file(const std::string &sfn) {
  std::lock_guard<std::mutex> l(m_);
  const bool all = !unread(HIST) && !unread(QUEUE);      // 要在同一次鎖定裡看：之後才讀進來的沒有清到
  for (auto &h : hist_) if (lower(h.sfn) == lower(sfn)) { h.sfn.clear(); h.size = 0; hist_dirty_ = true; }
  for (auto &q : queue_) if (lower(q.sfn) == lower(sfn)) { q.sfn.clear(); q.size = 0; queue_dirty_ = true; queue_rev_++; }
  return all;
}

bool App::forget_saved(const std::string &sfn) {
  if (!forget_file(sfn)) return false;
  flush_records(true);
  std::lock_guard<std::mutex> l(m_); return !hist_dirty_ && !queue_dirty_;
}

// 印表機回報的遮罩，加上還沒送出的變更
uint32_t App::object_view(const JobInfo &j) const {
  const PState s = pr.state();
  return ((j.id && s.job_id == j.id ? s.mask : j.cancelled) & ~j.pend_off) | j.pend_on;
}
JobInfo App::job() const { std::lock_guard<std::mutex> l(m_); JobInfo j = job_; if (j.active) j.cancelled = object_view(j); return j; }

int App::job_layer(const JobInfo &j, const PState &s) const { return j.meta ? j.meta->layer_at(s.pos) : -1; }
int App::job_remaining_min(const JobInfo &j, const PState &s) const {
  if (j.meta) { const int r = j.meta->remaining_min_at(s.pos); if (r >= 0) return r; }
  if (s.size && s.pos > s.size / 50) {        // 沒有資料時用進度推算
    const double el = (plat.ms() - j.started_ms) / 60000.0;
    return (int)(el * (s.size - s.pos) / s.pos);
  }
  return -1;
}

void App::tick() {
  const uint64_t now = plat.ms();
  if (unread_ && now >= rec_next_) { load_records(); rec_next_ = plat.ms() + rec_retry_ms; }
  flush_records();
  const PState s = pr.state();
  if (s.ready && s.job == Job::Idle) {
    std::lock_guard<std::mutex> l(m_); const PState p = pr.state();
    // 斷線的時候印完了，沒看到結果：不知道有沒有印好，所以不記成績、不扣線材，也不關插座
    if (job_.active && job_.epoch != p.epoch && p.ready && p.job == Job::Idle && p.epoch == s.epoch) { queue_taken(); job_ = JobInfo(); find_pending_ = false; job_known_ = true; }
    if (!job_.active && pr.state().job == Job::Idle) { if (job_known_) job_dirty_ = job_old_ = true; job_known_ = false; if (paid_.charged > 0) { paid_ = Paid(); spool_dirty_ = true; } }      // 沒連上的時候已經印完了
  }
  // 要求開始之後印表機很久才回答。拿得到 flow_ 表示要求的人已經不等了
  bool held; { std::lock_guard<std::mutex> l(m_); held = queue_wait_; }
  if (held && flow_.try_lock()) {
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock); std::lock_guard<std::mutex> l(m_);
    queue_settle();
  }
  if (s.has_temp && now - last_temp_ >= 5000) {
    last_temp_ = now;
    std::lock_guard<std::mutex> l(m_);
    auto q = [](float v) { return (uint16_t)std::max(0.f, std::min(6000.f, v * 10)); };
    temps_.push_back({q(s.nozzle), q(s.nozzle_set), q(s.bed), q(s.bed_set)});
    if (temps_.size() > 360) temps_.erase(temps_.begin());
  }
  {
    // 只在確定印表機狀態時判斷：斷線又接回來還是同一件事，不重複通知；處理完再發生就是新的一次
    if (s.connected && (s.halted || s.cut || (s.ready && s.link != Link::Unknown))) {
      bool push = false; const std::string a = attention(s, push), key = !push ? "" : s.runout ? a + fmtf("#%u", (unsigned)s.runouts) : a;
      if (key != att_ && !key.empty()) notice(en() ? "The printer needs you" : "印表機需要你處理", a, true);
      att_ = key;
    }
  }
  std::string why;
  if (bed_mode_ && flow_.try_lock()) {
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock); std::lock_guard<std::mutex> b(bed_m_);
    const PState p = pr.state();
    if (bed_mode_) {
      // 印表機說這次校正已經結束（有人操作螢幕、逾時或重開），或中途斷線過：跟著結束
      if (p.epoch != bed_.epoch || !p.ready || p.job != Job::Idle || p.cal != bed_.gen) bed_clear();
      else if (plat.ms() - bed_.last > BED_IDLE_MS) { pr.idle_cmd(fmtf("M7994 C%u Q", (unsigned)bed_.gen), 60000); bed_clear(); }
    }
  }
  // 斷線或重開後，印表機還停在上次的校正裡：替它把調平補償開回來。不移動噴頭，因為人可能正在旁邊動手。沒成功印表機自己也會逾時
  if (s.cal && !bed_mode_ && !up_.active && s.job == Job::Idle && now >= bed_next_ && flow_.try_lock()) {
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
    if (!bed_mode_) { pr.idle_cmd(fmtf("M7994 C%u Q", (unsigned)s.cal), 60000); pr.refresh(); bed_next_ = plat.ms() + 5000; }
  }
  // 校正的測試件用完就刪：它會改印表機的參數，不能留著讓人從螢幕再印一次。一般的 Marlin 刪檔時不管有沒有剛開始的列印，
  // 所以標準模式不在背景做，等使用者選完結果、上傳或按刪除時才刪
  bool wiz, spent; { std::lock_guard<std::mutex> l(m_); wiz = wiz_.st == Wiz::Print && !job_.active && (wiz_.result || now - wiz_.at > 30000); spent = wiz_.st != Wiz::Print; }
  if (spent && s.link == Link::Ok && !up_.active && now >= test_next_ && idle_ready(why) && flow_.try_lock()) {
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock); test_next_ = now + 15000;
    { std::lock_guard<std::mutex> l(m_); spent = wiz_.st != Wiz::Print; }
    if (spent && !up_.active && !::access(dir("test.txt").c_str(), F_OK) && clean_left(true)) { std::lock_guard<std::mutex> l(m_); files_ok_ = false; }
  }
  bool late; { std::lock_guard<std::mutex> l(m_); late = !retired_.empty(); }
  if (late && !up_.active && now >= retire_next_ && flow_.try_lock()) {
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock); retire_next_ = now + 5000;
    std::string f; { std::lock_guard<std::mutex> l(m_); if (!retired_.empty()) f = retired_.front(); }      // 拿到 flow_ 才選：剛才那個可能又開始重傳了
    if (!f.empty() && !up_.active) retire(f);
  }
  // 上次傳檔若中途斷電，SD 卡可能還在我們手上：閒置時還回去
  if (s.sd == 2 && !up_.active && now >= sd_try_ && idle_ready(why) && flow_.try_lock()) {
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
    if (!up_.active) { give_back_sd(); sd_try_ = plat.ms() + 15000; }
  }
  if (wiz && s.job == Job::Idle && !up_.active && now >= wiz_next_ && idle_ready(why) && flow_.try_lock()) {
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
    if (wiz_restore()) wiz_settle(); else wiz_next_ = plat.ms() + 5000;
  }
  if (wiz_unsaved_ && now >= wiz_next_) { if (!wiz_store()) wiz_next_ = now + 5000; }
  bool find, diff;
  { std::lock_guard<std::mutex> l(m_);
    if (job_.active) job_.cancelled = object_view(job_);
    find = find_pending_ && job_.active; diff = job_.active && !find_pending_ && (job_.pend_on || job_.pend_off); }
  first_layer(s);
  if (find && s.ready) { find_job(); flush_records(); }      // 一認出檔案就存，板子這時重開也接得回來
  if (diff && s.job == Job::Printing) sync_objects();
}

// ---------------------------------------------------------------- 操作
static const OpResult NEEDS_FW = {false, "這個功能需要 PrintFerry 強化版韌體；標準模式請在印表機螢幕上操作"};
static OpResult from(const CmdResult &r, const char *okmsg) {
  if (r.ok()) return {true, okmsg};
  return {r.status == CmdStatus::Pending, r.why()};
}

static OpResult from(CmdStatus st, const char *okmsg) { CmdResult r; r.status = st; return from(r, okmsg); }

static const OpResult CHANGED = {false, "列印已經換了一個，沒有執行"};
OpResult App::pause(uint32_t job) {
  const PState s = pr.state();
  if (s.panic) return {false, PANIC};
  if (s.job != Job::Printing) return {false, "目前沒有在列印"};
  if (job && job != s.job_id) return CHANGED;
  const CmdStatus st = pr.pause_print(20000, s.job_id); const PState n = pr.state();
  if (st == CmdStatus::Offline && n.connected && n.ready) return {false, n.job == Job::Idle ? "已經印完或停止了，沒有需要暫停的列印" : "沒有暫停成功，請看目前的狀態再試一次"};
  return from(st, "已暫停");
}
OpResult App::resume(uint32_t job) {
  const PState s = pr.state();
  if (s.panic) return {false, PANIC};
  if (s.job != Job::Paused) return {false, "目前沒有暫停的列印"};
  if (job && job != s.job_id) return CHANGED;
  if (s.fil != Fil::None) return {false, "正在換線，請在網頁或印表機螢幕上依步驟完成"};
  static const OpResult HALTING = {false, "已經要求停止，不能再繼續。沒有停下來的話，請在印表機上操作，或按緊急停止"};
  if (s.stopping) return HALTING;
  const CmdStatus st = pr.resume_print(12000, s.job_id);
  if (st == CmdStatus::NoReply && pr.state().no_mark) return {false, "這塊板子的儲存空間壞了，沒辦法安全地繼續，所以沒有送出。請在印表機螢幕上按繼續"};
  if (s.link == Link::Std && st == CmdStatus::Refused) return HALTING;
  if (s.link == Link::Std && st == CmdStatus::Parked) return {false, "印表機在等你確認，請在印表機螢幕上繼續"};
  if (st == CmdStatus::NotSent && pr.state().blind) return {false, "有一段時間沒聽到印表機，不確定還是不是同一次列印，沒有執行。請看印表機螢幕"};
  if (st == CmdStatus::Pending && s.link == Link::Std) return {true, "已送出繼續，但還沒看到印表機動起來。如果沒有開始加熱或移動，請在印表機螢幕上按繼續"};      // 後半段可能沒送到，不能說正在加熱
  if (st == CmdStatus::Pending) return {true, "正在重新加熱，完成後會自動繼續"};
  return from(st, "繼續列印");
}
OpResult App::stop(uint32_t job) {
  if (job && pr.state().job_id != job) return CHANGED;
  const bool held = pr.std_held();
  if (!pr.stop_print(job)) {
    const PState s = pr.state();
    if (s.panic) return {false, PANIC};
    if (s.no_mark) return {false, "這塊板子的儲存空間壞了，沒辦法安全地停止列印，所以沒有送出。請在印表機螢幕上停止；很急的話請按緊急停止或關掉電源"};
    if (s.job == Job::Printing || s.job == Job::Paused) return {false, "停止的指令沒有送出，或上一次的還在等印表機回報。請幾秒後再按一次，或在印表機螢幕上停止；很急的話請按緊急停止或關掉電源"};
    return {false, s.connected && !s.job_id && s.job == Job::Unknown ? "正在確認印表機狀態，請幾秒後再按一次；很急的話請按緊急停止或關掉電源" : "目前沒有在列印"};
  }
  if (held) return {true, "停止送出去了，但印表機正停著等人，不確定有沒有收到。在印表機上按「繼續」可能會先加熱、擠料，甚至接著印，手不要靠近噴頭。印表機螢幕上有「停止列印」的話請用它，並確認真的停了。很急的話請按緊急停止"};
  return {true, "正在停止列印"};
}
OpResult App::emergency() {
  estop_++;                                      // 先記下，正在傳的檔案就不會開始印
  if (!pr.emergency()) return {false, "印表機沒有連線，請直接關掉電源"};
  for (const uint64_t t = plat.ms(); !pr.state().halted; usleep(20000)) if (pr.state().panic_ask || plat.ms() - t > 3000) return {false, "緊急停止沒有得到印表機的確認。還在動或加熱的話，請再按一次，或直接關掉電源"};
  return {true, "印表機已停機；要再使用請把印表機關機再開機"};
}

OpResult App::object(int idx, bool cancel, uint32_t job) {
  const PState s = pr.state();
  if (s.panic) return {false, PANIC};
  if (s.job != Job::Printing && s.job != Job::Paused) return {false, "目前沒有在列印"};
  const JobInfo j = this->job();
  if (!job || j.id != job) return CHANGED;
  if (!j.meta || idx < 0 || idx >= (int)j.meta->objects.size()) return {false, "找不到這個零件"};
  if (idx > 31 || !j.meta->objects[idx].cancellable) return {false, j.meta->from_comments ? "這個檔案沒有零件標記；請在 OrcaSlicer 的「其他」打開「物件排除」再切片" : idx > 31 ? "印表機最多只能單獨停止前 32 個零件" : "不確定這個檔案的零件標記，不能單獨停止零件。請重新上傳；還是一樣就重新切片"};
  const uint32_t bit = 1u << idx;
  const std::string &on = j.meta->objects[idx].name, n = fmtf("第 %d 個零件", idx + 1) + (on.empty() ? "" : "「" + on + "」");
  {
    std::lock_guard<std::mutex> l(m_);
    if (!job_.active || !job_.id || job_.id != j.id) return {false, "列印已經結束"};
    (cancel ? job_.pend_on : job_.pend_off) |= bit; (cancel ? job_.pend_off : job_.pend_on) &= ~bit;
    save_job();
  }
  if (sync_objects()) return {true, cancel ? "已停止列印" + n : "會繼續列印" + n};
  if (pr.state().job == Job::Paused) return {true, "繼續列印後就會" + std::string(cancel ? "停止" : "復原") + n};
  // 沒送成功：放棄這個變更，畫面回到印表機實際的狀態
  std::lock_guard<std::mutex> l(m_);
  if (job_.active && job_.id == j.id) { job_.pend_on &= ~bit; job_.pend_off &= ~bit; save_job(); }
  return {false, "印表機沒有回應，零件狀態沒有改變，請再試一次"};
}

// 把還沒送出的變更送到印表機。指令帶著列印編號，列印換了一次就不會執行。暫停中不收指令，繼續後由 tick 補送。
bool App::sync_objects() {
  std::lock_guard<std::mutex> g(obj_m_);
  uint32_t id, on, off;
  { std::lock_guard<std::mutex> l(m_); if (!job_.active) return false; id = job_.id; on = job_.pend_on; off = job_.pend_off; }
  if (!(on | off)) return true;
  uint32_t sent = 0;
  for (int i = 0; i < 32; i++) {
    if (!((on | off) >> i & 1)) continue;
    if (pr.state().job != Job::Printing) return false;
    const CmdResult r = pr.job_cmd(id, fmtf("M486 %c%d", on >> i & 1 ? 'P' : 'U', i), 20000);
    if (!r.ok()) return false;
    sent |= 1u << i;
  }
  if (!pr.refresh()) return false;              // 以印表機回報的遮罩確認
  std::lock_guard<std::mutex> l(m_);
  const PState s = pr.state();
  if (!job_.active || job_.id != id || s.job_id != id || (s.mask & sent) != (on & sent)) return false;
  job_.pend_on &= ~(sent & on); job_.pend_off &= ~(sent & off);
  job_.cancelled = object_view(job_); save_job();
  return true;
}

OpResult App::console(const std::string &raw, uint32_t job) {
  std::string l = raw, bad;
  if (!gcode_tidy(l, bad)) return {false, bad};
  if (const int code = l[0] == 'M' ? atoi(l.c_str() + 1) : 0; code == 112) return emergency();
  else if (code == 524) return stop(job);
  else if (code == 108) return {false, "請使用畫面上的按鈕"};
  if (const char *w = gcode_reserved(l)) return {false, w};
  const PState s = pr.state();
  if (up_.active) return {false, "正在傳檔，請稍後"};
  if (s.fil != Fil::None || s.pid.st == PidRun::Running || bed_mode_) return {false, "請先完成正在進行的換線或校正"};
  if (!gcode_heat_ok(l, settings(), s.job == Job::Printing || s.job == Job::Paused, bad)) return {false, bad};
  CmdResult r;
  if (s.job == Job::Printing || s.job == Job::Paused) {
    // 列印中只開放確定不會影響動作與進度的指令
    if (!gcode_live(l)) return {false, "列印中不能送這個指令"};
    r = pr.job_cmd(job, l, 15000);
  }
  else {
    std::string why;
    if (!enter(why)) return {false, why};
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
    r = pr.idle_cmd(l, 15000);
  }
  std::string out;
  for (auto &x : r.lines) { if (out.size() > 4000) break; if (x.compare(0, 4, "XLB ")) out += x + "\n"; }
  return {r.ok() || r.status == CmdStatus::Pending, r.ok() ? (out.empty() ? "ok" : out) : r.why()};
}

OpResult App::control(const std::string &op, const cJSON *b) {
  { OpResult r; if (stock_op(op, b, r)) return r; }
  if (op == "custom_save") return custom_save(b);
  if (op == "off_release") {
    for (const uint64_t t = plat.ms(); !flow_.try_lock(); usleep(20000)) if (plat.ms() - t > 15000) return {false, "正在聯絡插座，請稍後再試"};
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock); { std::lock_guard<std::mutex> l(m_); off_pending_ = false; }
    return off_hold_ ? off_release() : OpResult{true, "可以繼續使用印表機了"};
  }
  const uint32_t seen = (uint32_t)std::max(0.0, std::min(4294967295.0, jn(b, "confirm", 0)));      // 使用者看到的是哪一次警告
  if (op == "panic_clear") return pr.panic_clear(seen) ? OpResult{true, "可以使用印表機了"} : OpResult{false, "印表機的狀態已經改變，請看最新的畫面"};
  if (op == "cut_ok") return pr.cut_clear(seen) ? OpResult{true, "正在和印表機連線"} : OpResult{false, "印表機的狀態已經改變，請看最新的畫面"};
  if (op == "still_idle") return pr.assume_idle(seen) ? OpResult{true, "可以使用印表機了"} : OpResult{false, "印表機的狀態已經改變，請看最新的畫面"};
  if (op == "off_cancel") { if (off_hold_) return {false, "已經要求插座關閉電源，來不及取消"}; std::lock_guard<std::mutex> l(m_); off_pending_ = false; return {true, "這次不會關掉插座"}; }
  { std::lock_guard<std::mutex> l(m_); off_cool_ = 0; }                  // 還有人在操作：重新計時
  const uint32_t job = (uint32_t)std::max(0.0, std::min(4294967295.0, jn(b, "job", 0)));
  if (op == "pause") return pause(job);
  if (op == "resume") return resume(job);
  if (op == "stop") return stop(job);
  if (op == "estop") return emergency();
  if (op == "object") {
    const double i = jn(b, "index", -1);
    if (i != std::floor(i)) return {false, "找不到這個零件"};
    return object((int)std::max(-1.0, std::min(1000.0, i)), jb(b, "cancel", true), job);
  }
  // 畫面上看到的是哪一次列印，就只對那一次有效；確認視窗開著時列印換了一個也不會動錯
  { const PState s = pr.state(); if ((s.job == Job::Printing || s.job == Job::Paused) && (!job || job != s.job_id)) return CHANGED; }
  if (op == "gcode") return console(js(b, "line"), job);
  if (op == "macro_run") return macro_run(b, job);
  if (op == "start") return start_file(js(b, "file"), (uint32_t)std::max(0.0, std::min(4294967295.0, jn(b, "size", 0))));
  if (op == "delete") return delete_file(js(b, "file"), jn(b, "size", -1));
  if (up_.active) return {false, "正在傳檔，請稍後"};
  const PState s = pr.state();
  const bool active = s.job == Job::Printing || s.job == Job::Paused;
  if (s.panic) return {false, PANIC};
  if (starts_with(op, "fil_")) return filament(op, b, s, active, job);
  if (op == "pid_cancel") {
    if (pr.pid_abort()) return {true, "正在取消 PID 校正"};
    if (pr.state().pid.st == PidRun::Running) return {false, "取消的指令沒有送出，噴頭可能還在加熱。請再按一次；還是不行的話，請按緊急停止或關掉電源"};
    const PidRun p = pr.state().pid;             // 連按兩次，第二次到的時候已經取消好了
    return p.st == PidRun::Failed && p.why == "已取消" ? OpResult{true, "已取消"} : OpResult{false, "目前沒有在校正 PID"};
  }
  if (op == "pid_clear") { if (s.pid.st != PidRun::Running) pr.pid_begin(0, 0); return {true, ""}; }
  if (s.pid.st == PidRun::Running) return {false, "正在校正 PID，請等它完成或先取消"};
  if (s.fil != Fil::None && !active) return {false, "請先完成換線"};
  if (starts_with(op, "zcal_") || starts_with(op, "tram_")) return active ? OpResult{false, "列印中不能做這個動作"} : bed_op(op, b);
  if (bed_mode_) return {false, "請先完成或結束床面校正"};
  if (op == "sdtest") return active ? OpResult{false, "列印中不能做這個動作"} : sd_test();
  // 列印中的指令綁定這一次列印，其他的只有印表機確認閒置才會執行
  auto run = [&](const std::string &c, uint32_t ms = 8000) { return active ? pr.job_cmd(job, c, ms) : pr.idle_cmd(c, ms); };
  // 閒置時也要輪到自己：不能在關插座的檢查做到一半時加熱
  std::unique_lock<std::mutex> turn; std::string why;
  if (!active && (op == "temp" || op == "speed" || op == "flow" || op == "fan")) { if (!flow_wait(why)) return {false, why}; turn = std::unique_lock<std::mutex>(flow_, std::adopt_lock); }
  if (op == "temp") {
    const double n = jn(b, "nozzle", -1), d = jn(b, "bed", -1);
    if (n < 0 && d < 0) return {false, "沒有指定溫度"};
    const Settings lim = settings();
    if (n > lim.nozzle_max) return {false, fmtf("噴頭最高 %d°C（可以在「設定」改）", lim.nozzle_max)};
    if (d > lim.bed_max) return {false, fmtf("熱床最高 %d°C（可以在「設定」改）", lim.bed_max)};
    if (active && ((n >= 0 && n < 170) )) return {false, "列印中噴頭不能低於 170°C"};
    CmdResult r;
    if (n >= 0) { r = run(fmtf("M104 S%d", (int)n)); if (!r.ok()) return from(r, ""); }
    if (d >= 0) r = run(fmtf("M140 S%d", (int)d));
    return from(r, n == 0 || (n < 0 && d == 0) ? "已關閉加熱" : "已設定溫度");
  }
  if (op == "speed") { const int v = (int)jn(b, "value", 0); if (v < 10 || v > 300) return {false, "速度範圍是 10–300%"}; auto r = run(fmtf("M220 S%d", v)); if (r.ok()) pr.cmd("M220"); return from(r, "已調整速度"); }
  if (op == "flow") { const int v = (int)jn(b, "value", 0); if (v < 50 || v > 150) return {false, "流量範圍是 50–150%"}; auto r = run(fmtf("M221 S%d", v)); if (r.ok()) pr.cmd("M221"); return from(r, "已調整流量"); }
  if (op == "fan") { const int v = (int)jn(b, "value", -1); if (v < 0 || v > 100) return {false, "風扇範圍是 0–100%"}; return from(run(fmtf("M106 S%d", v * 255 / 100)), "已調整風扇"); }
  if (op == "babystep") {
    const double z = jn(b, "z", 0);
    if (!active) return {false, "列印中才能微調高度"};
    if (std::fabs(z) < 0.009 || std::fabs(z) > 0.101) return {false, "一次最多調 0.1 mm"};
    return from(run(fmtf("M290 Z%.2f", z)), z > 0 ? "噴頭抬高了一點" : "噴頭降低了一點");
  }
  if (active) return {false, "列印中不能做這個動作"};
  if (op == "plr_resume" || op == "plr_cancel") {
    if (!flow_wait(why)) return {false, why};
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
    if (!pr.refresh() || !pr.state().plr) return {false, "沒有可以接續的列印"};
    const bool go = op == "plr_resume";
    const CmdResult r = pr.start_any(go ? "M1000" : "M1000 C");
    if (!go) { if (r.ok() && pr.refresh() && pr.state().plr) return {false, "印表機沒有放棄這次列印，請在印表機螢幕上操作"}; }
    else if (r.ok() || r.status == CmdStatus::Error) {      // 被拒絕時可能一下子就做完了。開始恢復時印表機會馬上說
      for (int i = 0; i < 30 && !pr.state().recover && pr.state().job == Job::Idle; i++) usleep(100000);
      if (!pr.state().recover && pr.state().job == Job::Idle) return {false, "印表機沒有開始：檔案不見了，或在斷電之後被換過。只能放棄上次的列印"};
    }
    return from(r, go ? "正在加熱並歸零，接著會從中斷的地方繼續印" : "已放棄上次的列印");
  }
  if (op == "wiz_start") return wiz_start(b);
  if (!enter(why)) return {false, why};
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  if (op == "tune") return tune_set(b);
  if (op == "wiz_pick") return wiz_pick(b);
  if (op == "wiz_cancel") {
    { std::lock_guard<std::mutex> l(m_); if (wiz_.st != Wiz::Choose || wiz_.id != (uint32_t)jn(b, "id", 0)) return {false, "校正已經換了一次，請看最新的畫面"}; }
    wiz_drop(); clean_left(true); return {true, std::string("已結束校正，參數沒有改變") + (wiz_unsaved_ ? UNSAVED : "")};
  }
  if (op == "clean_left") return clean_now(js(b, "file"));
  if (op == "off_now") {
    const Settings c = settings(); std::string err;
    if (c.off_url.empty()) return {false, "請先填插座的網址並儲存"};
    const Platform::Push r = power_off(true, err);
    if (r == Platform::Push::Retry) return {false, err + "；不確定插座有沒有收到。" + HALTED};
    return r == Platform::Push::Ok ? OpResult{true, "已要求插座關閉電源"} : OpResult{false, err};
  }
  if (op == "pid") {
    const int t = (int)jn(b, "temp", 210);
    const int top = std::min(240, settings().nozzle_max);
    if (t < 150 || t > top) return {false, fmtf("校正溫度範圍是 150–%d°C", top)};
    if (s.nozzle > t - 10 || s.nozzle > 60) return {false, "請等噴頭降到 60°C 以下再校正，結果才準"};
    CmdResult r = pr.idle_cmd("M106 S0"); if (!r.ok()) return from(r, "");
    pr.pid_begin(t, 5);
    r = pr.start_idle(fmtf("M303 E0 S%d C5 U1", t));
    if (!r.ok() && r.status != CmdStatus::Pending) { pr.pid_begin(0, 0); return from(r, ""); }
    return {true, "開始校正，大約需要 5 分鐘，請留在印表機旁邊"};
  }
  if (op == "home") {
    const std::string a = js(b, "axes");
    if (a != "" && a != "XY" && a != "Z" && a != "X" && a != "Y") return {false, "軸不正確"};
    std::string c = "G28"; for (char x : a) { c += ' '; c += x; }
    const CmdResult r = pr.idle_cmd(c, 60000); pr.refresh();
    return from(r, "已歸零");
  }
  if (op == "level") {
    CmdResult r = pr.idle_cmd("G28", 90000); if (!r.ok()) return from(r, "");
    r = pr.idle_cmd("G29", 240000); if (!r.ok()) return from(r, "");
    if (s.link == Link::Std) {                    // 標準模式不會自己存，也沒有調平狀態可以問
      if (r.has("ailed")) return {false, "調平沒有完成，請看印表機螢幕上的訊息"};
      const OpResult sv = save_settings_on_printer(); return sv.ok ? OpResult{true, "調平完成，已存到印表機。切片軟體的開始 G-code 要在 G28 後面加上 M420 S1，印表機重開後才會套用"} : sv;
    }
    if (!pr.refresh() || !pr.state().leveling) return {false, "調平沒有完成，請看印表機螢幕上的訊息"};
    return {true, "調平完成，已存到印表機"};
  }
  if (op == "save") return save_settings_on_printer();
  if (op == "motors_off") return from(pr.idle_cmd("M84"), "馬達已放鬆");
  if (op == "jog") {
    const std::string a = js(b, "axis"); const double d = jn(b, "mm", 0);
    if (a.size() != 1 || !strchr("XYZE", a[0])) return {false, "軸不正確"};
    if (d == 0 || std::fabs(d) > 50 || (a[0] == 'E' && std::fabs(d) > 20)) return {false, "移動距離不正確"};
    if (a[0] == 'E' && s.nozzle < 170) return {false, "噴頭要先加熱到 170°C 以上才能進退料"};
    if (s.link == Link::Std) {                    // 先歸零，軟體限位才有作用；相對移動之後一定要改回絕對座標
      if (a[0] != 'E' && !pr.state().homed) return {false, "請先歸零全部軸，再移動"};
      if (a[0] == 'E') { const CmdResult r = pr.idle_cmd("M83"); if (!r.ok()) return from(r, ""); const CmdResult x = pr.idle_cmd(fmtf("G1 E%.2f F180", d), 30000);
        if (!pr.idle_cmd("M82", 15000).ok()) return {false, "移動之後擠出還是相對模式。請先在指令視窗送出 M82"};
        return from(x, "已移動"); }
      CmdResult r = pr.idle_cmd("G91"); if (!r.ok()) { pr.idle_cmd("G90"); return from(r, ""); }
      const CmdResult x = pr.idle_cmd(fmtf("G1 %s%.2f F%d", a.c_str(), d, a[0] == 'Z' ? 300 : 3000), 30000);
      r = pr.idle_cmd("G90", 15000); if (!r.ok()) return {false, "移動之後印表機沒有回到絕對座標。請先在指令視窗送出 G90"};
      return from(x, "已移動");
    }
    // 印表機自己確認已歸零，並限制在床面範圍內、Z 不低於 0
    return from(pr.idle_cmd(fmtf("M7996 %s%.2f F%d", a.c_str(), d, a[0] == 'Z' ? 300 : a[0] == 'E' ? 180 : 3000), 30000), "已移動");
  }
  return {false, "不支援的操作"};
}

// 寫一個暫存檔、讀回來逐一核對，並量出實際速度。借卡、還卡、刪暫存檔都沿用傳檔的流程
OpResult App::sd_test() {
  if (pr.state().link == Link::Std) return NEEDS_FW;
  static constexpr uint32_t TOTAL = 4 * 1024 * 1024;
  std::unique_ptr<uint32_t[]> w(new uint32_t[WR_CHUNK / 4]), rd(new uint32_t[WR_CHUNK / 4]);
  uint32_t seed = 0; plat.random((uint8_t *)&seed, sizeof seed);
  auto fill = [&](uint32_t off) { uint32_t x = (seed ^ (off + 1) * 2654435761u) | 1; for (size_t i = 0; i < WR_CHUNK / 4; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; w[i] = x; } };
  const OpResult b = upload_begin(SDTEST_NAME, TOTAL * 2, TOTAL, true);      // 進度算寫和讀兩趟，空間只要一份
  if (!b.ok) return b;
  Defer done{[this] { upload_drop(); }};
  // 失敗也一樣收尾；暫存檔刪不掉要說出來
  auto end = [&](bool good, std::string m) {
    done.on = false;
    const bool clean = upload_drop(), back = pr.state().sd == 1;
    if (!clean) m += "；另外，卡片裡的暫存檔 XLBUP.TMP 沒有刪掉";
    if (!back) m += "；印表機沒有重新載入 SD 卡，請在印表機螢幕按「載入儲存卡」";
    return OpResult{good && clean && back, m};
  };
  auto bad = [&](const std::string &m) { return end(false, m); };
  const uint64_t t0 = plat.ms(); static constexpr uint64_t LIMIT = 180000;
  const char *slow = "太慢了，3 分鐘還沒做完；請換一張卡片或檢查 USB 線";
  for (uint32_t off = 0; off < TOTAL; off += WR_CHUNK) {
    fill(off);
    if (::write(up_.fd, w.get(), WR_CHUNK) != (ssize_t)WR_CHUNK) return bad("寫入 SD 卡失敗；請檢查 USB 線和卡片");
    up_.received += WR_CHUNK;
    if (plat.ms() - t0 > LIMIT) return bad(slow);
  }
  bool ok = ::fsync(up_.fd) == 0; ok = ::close(up_.fd) == 0 && ok; up_.fd = -1;
  if (!ok) return bad("寫入 SD 卡失敗；請檢查 USB 線和卡片");
  const uint64_t t1 = plat.ms();
  up_.fd = ::open(up_.tmp.c_str(), O_RDONLY);
  if (up_.fd < 0) return bad("寫完之後讀不到測試檔案；請換一張卡片");
  for (uint32_t off = 0; off < TOTAL; off += WR_CHUNK) {
    fill(off);
    if (::read(up_.fd, rd.get(), WR_CHUNK) != (ssize_t)WR_CHUNK) return bad("讀取 SD 卡失敗；請檢查 USB 線和卡片");
    if (memcmp(w.get(), rd.get(), WR_CHUNK)) return bad(fmtf("讀回來的內容和寫進去的不一樣（第 %u KB）。先不要用 WiFi 傳檔，請換一張卡片或 USB 線再測", (unsigned)(off / 1024)));
    up_.received += WR_CHUNK;
    if (plat.ms() - t0 > LIMIT) return bad(slow);
  }
  const uint64_t t2 = plat.ms();
  const bool closed = ::close(up_.fd) == 0; up_.fd = -1;
  if (!closed) return bad("讀取 SD 卡失敗；請檢查 USB 線和卡片");
  const double wr = TOTAL / 1048576.0 / std::max<uint64_t>(1, t1 - t0) * 1000, re = TOTAL / 1048576.0 / std::max<uint64_t>(1, t2 - t1) * 1000;
  return end(true, fmtf("讀寫都正確。寫入每秒 %.2f MB，讀取每秒 %.2f MB；10 MB 的檔案最快約 %.0f 秒", wr, re, std::max(1.0, 10 / wr)));
}

OpResult App::save_settings_on_printer() {
  const CmdResult r = pr.idle_cmd("M500");
  if (r.ok() && !r.has("Settings Stored")) return {false, "印表機沒有確認存檔，請再試一次"};
  return from(r, "已存到印表機");
}

// ---------------------------------------------------------------- 換線
OpResult App::filament(const std::string &op, const cJSON *b, const PState &s, bool active, uint32_t job) {
  if (s.link == Link::Std) return NEEDS_FW;
  if (op == "fil_answer") {
    // 問題編號會重複使用，所以還要是同一次連線看到的那一題
    if (jn(b, "sess", -1) != (double)s.epoch) return {false, "印表機已經進到別的步驟，請看最新的畫面"};
    const std::string at = js(b, "step"); const bool more = jb(b, "more", false);
    const Fil f = at == "heat" ? Fil::Heat : at == "insert" ? Fil::Insert : at == "ask" ? Fil::Ask : Fil::None;
    // 畫面上的步驟要和印表機目前的一致，避免連按兩次跳過步驟
    const CmdStatus st = f == Fil::None ? CmdStatus::NotSent : pr.filament_answer(f, more, (int)jn(b, "prompt", 0), (uint32_t)std::max(0.0, std::min(4294967295.0, jn(b, "ask", 0))));
    if (st == CmdStatus::NotSent) return {false, "印表機已經進到別的步驟，請看最新的畫面"};
    return from(st, f == Fil::Heat ? "正在加熱噴頭" : f == Fil::Insert || more ? "正在擠料" : s.fil_load ? "進料完成" : "正在回到原位繼續列印");
  }
  if (bed_mode_) return {false, "請先完成或結束床面校正"};
  if (s.pid.st == PidRun::Running) return {false, "正在校正 PID，請等它完成或先取消"};
  if (s.fil != Fil::None) return {false, "已經在換線了"};
  if (op == "fil_change") {
    if (s.job == Job::Paused) return {false, "請先繼續列印，再按換線"};
    if (s.job != Job::Printing) return {false, "列印中才需要用這個；平常請用進料和退料"};
    return from(pr.start_job(job, "M600"), "印表機會停車並退出線材");
  }
  if (active) return {false, "列印中請用「換線」"};
  if (op == "fil_load" || op == "fil_unload") {
    const int t = (int)jn(b, "temp", 210);
    if (t < 180 || t > 240) return {false, "進退料溫度範圍是 180–240°C"};
    if (const int m = settings().nozzle_max; t > m) return {false, fmtf("噴頭最高 %d°C（可以在「設定」改）", m)};
    std::string why;
    if (!enter(why)) return {false, why};
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
    CmdResult r = pr.idle_cmd(fmtf("M104 S%d", t)); if (!r.ok()) return from(r, "");
    r = pr.start_idle(op == "fil_load" ? "M701" : "M702");
    if (!r.ok() && r.status != CmdStatus::Pending) pr.idle_cmd("M104 S0");
    return from(r, op == "fil_load" ? "正在加熱，準備進料" : "正在加熱，熱了就會自動退料");
  }
  return {false, "不支援的操作"};
}

// ---------------------------------------------------------------- 可調參數
// 從「M851 X12.00 Y-30.00 Z-1.25」這類回報取出某個字母後面的數字
static bool field(const CmdResult &r, const char *key, char letter, double &v) {
  for (auto &l : r.lines) {
    const size_t p = l.find(key);
    if (p == std::string::npos) continue;
    for (size_t i = p + strlen(key); i + 1 < l.size() && l[i] != ';'; i++) {
      if (l[i] != letter || l[i - 1] != ' ') continue;
      const char *x = l.c_str() + i + 1; if (*x == ':') x++;       // G30 的格式是「Z:1.234」
      char *e; const double d = strtod(x, &e);
      if (e != x && std::isfinite(d)) { v = d; return true; }
    }
  }
  return false;
}
static bool on_off(const CmdResult &r, const char *key, bool &v) {
  for (auto &l : r.lines) { const size_t p = l.find(key); if (p != std::string::npos) { v = lower(trim(l.substr(p + strlen(key)))).compare(0, 2, "on") == 0; return true; } }
  return false;
}

// 「Advance S0 K0.05(S1 K0.00)」：括號前是使用中的那一組。只有一組的韌體回報「Advance K=0.05」
static bool adv_k(const CmdResult &r, double &v, char &slot) {
  for (auto &l : r.lines) {
    const size_t p = l.find("Advance ");
    if (p == std::string::npos) continue;
    const char *x = l.c_str() + p + 8; slot = '0';
    if (*x == 'S') { slot = x[1]; x += 2; while (*x == ' ') x++; }
    if (*x != 'K') continue;
    x++; if (*x == '=') x++;
    v = atof(x); return true;
  }
  return false;
}

std::string App::tune_json(OpResult &res) {
  res = {false, "印表機正在忙，現在讀不到參數"};
  const PState s = pr.state();
  if (!s.ready || s.halted) { res.msg = "印表機沒有連線"; return ""; }
  if (up_.active || bed_mode_ || s.parked || s.fil != Fil::None || s.pid.st == PidRun::Running) return "";
  std::string why;
  if (!flow_wait(why)) { res.msg = why; return ""; }                       // 讀到一半不能開始校正
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  if (bed_mode_ || pr.state().cal) return "";
  { std::lock_guard<std::mutex> l(m_); if (wiz_.dirty) return ""; }          // 讀到的會是測試用的值
  double v; bool b;
  std::string o = "{";
  auto num = [&](const char *k, bool have) { o += std::string(o.size() > 1 ? ",\"" : "\"") + k + "\":" + (have ? fmtf("%.3f", v) : "null"); };
  CmdResult r = pr.cmd("M851", 4000); if (!r.ok() && !has_unsupported(r)) { if (r.status != CmdStatus::NotSent) res.msg = r.why(); return ""; }
  num("z_offset", field(r, "M851", 'Z', v));
  r = pr.cmd("M900", 4000); bool have = false;
  { char slot; have = adv_k(r, v, slot); }
  num("k", have);
  r = pr.cmd("M593", 4000);
  num("fx", field(r, "M593 X", 'F', v)); num("dx", field(r, "M593 X", 'D', v)); num("fy", field(r, "M593 Y", 'F', v)); num("dy", field(r, "M593 Y", 'D', v));
  r = pr.cmd("M413", 4000); have = field(r, "M413", 'S', v); o += std::string(",\"plr\":") + (have ? v > 0 ? "true" : "false" : "null");
  r = pr.cmd("M412", 4000); have = on_off(r, "Filament runout ", b); o += std::string(",\"runout\":") + (have ? b ? "true" : "false" : "null");
  res = {true, ""};
  return o + "}";
}

OpResult App::tune_set(const cJSON *b) {
  struct F { const char *k; double lo, hi; const char *fmt, *name; };
  static const F fs[] = {{"k", 0, 2, "M900 K%.3f", "線性擠出 K"},
    {"fx", 0, 200, "M593 X F%.1f", "X 共振頻率"}, {"dx", 0, 1, "M593 X D%.2f", "X 阻尼"}, {"fy", 0, 200, "M593 Y F%.1f", "Y 共振頻率"}, {"dy", 0, 1, "M593 Y D%.2f", "Y 阻尼"}};
  std::vector<std::string> cmds;
  // 只改偏移會和已經量好的九點對不上，所以一定要走紙片校正，由印表機重新調平後才一起存檔
  if (cJSON_HasObjectItem(b, "z_offset")) return {false, "Z 偏移請用紙片校正，會一起重新調平"};
  for (auto &f : fs) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(b, f.k);
    if (!v || cJSON_IsNull(v)) continue;
    if (!cJSON_IsNumber(v) || !(v->valuedouble >= f.lo && v->valuedouble <= f.hi)) return {false, std::string(f.name) + fmtf(" 的範圍是 %g 到 %g", f.lo, f.hi)};
    if (f.k[0] == 'f' && v->valuedouble > 0 && v->valuedouble < 15) return {false, std::string(f.name) + "要在 15 Hz 以上，或填 0 關閉"};
    std::string c = fmtf(f.fmt, v->valuedouble);
    if (f.k[0] == 'k') {                          // 第二組使用中時，K 要用 L 寫，否則改到沒在用的那組
      double now; char slot = '0';
      if (!adv_k(pr.cmd("M900", 4000), now, slot)) return {false, "讀不到目前的線性擠出設定"};
      if (slot == '1') c[5] = 'L';
    }
    cmds.push_back(c);
  }
  for (auto &t : {std::make_pair("plr", "M413 S%d"), std::make_pair("runout", "M412 S%d")}) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(b, t.first);
    if (v && !cJSON_IsNull(v)) { if (!cJSON_IsBool(v)) return {false, "資料格式不正確"}; cmds.push_back(fmtf(t.second, cJSON_IsTrue(v) ? 1 : 0)); }
  }
  if (cmds.empty()) return {false, "沒有要更改的項目"};
  for (auto &c : cmds) { const CmdResult r = pr.idle_cmd(c); if (!r.ok() || r.has("out of range")) return {false, std::string("只改了一部分，沒有存檔：") + r.why()}; }
  return save_settings_on_printer();
}

// ---------------------------------------------------------------- 校正精靈（共振補償、線性擠出）
// 在鎖裡面才讀目前的內容，最後寫進去的一定是最新的；之前沒寫成功的重試不會蓋掉新的一次校正
bool App::wiz_store() {
  std::lock_guard<std::mutex> g(wiz_io_); Wiz w; { std::lock_guard<std::mutex> l(m_); w = wiz_; }
  const bool ok = wiz_write(w); wiz_unsaved_ = !ok; return ok;
}
void App::wiz_drop() { { std::lock_guard<std::mutex> l(m_); wiz_ = Wiz(); } wiz_store(); }
bool App::wiz_write(const Wiz &w) {
  std::string o;
  if (w.st != Wiz::None) {
    o = fmtf("{\"id\":%u,\"kind\":%d,\"st\":%d,\"result\":%d,\"dirty\":%s,\"vals\":[", (unsigned)w.id, w.kind, (int)w.st, w.result, w.dirty ? "true" : "false");
    for (size_t i = 0; i < w.vals.size(); i++) o += fmtf("%s%g", i ? "," : "", w.vals[i]);
    o += "],\"old\":["; for (size_t i = 0; i < w.old.size(); i++) o += fmtf("%s%g", i ? "," : "", w.old[i]);
    o += fmtf("],\"n\":%u,\"cmds\":[", (unsigned)w.cmds.size()); for (size_t i = 0; i < w.cmds.size(); i++) o += (i ? "," : "") + jstr(w.cmds[i]);
    o += "]}";
  }
  return o.empty() ? !::unlink(dir("wizard.json").c_str()) || errno == ENOENT : write_file_atomic(dir("wizard.json"), o);
}
// 紀錄要完整才能照著還原：少了一條，測試用的數值就會留在印表機裡
static bool wiz_whole(int kind, const std::vector<std::string> &c, size_t vals, size_t old) {
  auto num = [](const std::string &s, const char *f, int n) { double a, b; char e; return sscanf(s.c_str(), f, &a, &b, &e) == n && std::isfinite(a) && (n < 2 || std::isfinite(b)); };
  if (vals < 2 || old != (kind ? 1u : 2u)) return false;
  if (kind) { double a; char k, e; return c.size() == 1 && sscanf(c[0].c_str(), "M900 %c%lf%c", &k, &a, &e) == 2 && (k == 'K' || k == 'L') && std::isfinite(a); }
  return (c.size() == 2 || c.size() == 4) && num(c[0], "M593 X F%lf D%lf%c", 2) && num(c[1], "M593 Y F%lf D%lf%c", 2) && (c.size() == 2 || (num(c[2], "M201 X%lf Y%lf%c", 2) && num(c[3], "M204 P%lf T%lf%c", 2)));
}
void App::wiz_load() {
  std::string t; struct stat sb;
  if (::stat(dir("wizard.json").c_str(), &sb) && errno == ENOENT) return;
  cJSON *o = read_file(dir("wizard.json"), t) ? cJSON_Parse(t.c_str()) : nullptr;
  // 有紀錄但讀不出來：不知道原本的值，請印表機把存好的設定整份讀回來
  auto lost = [&] { std::lock_guard<std::mutex> l(m_); wiz_ = Wiz(); wiz_.kind = 0; wiz_.st = Wiz::Print; wiz_.result = 2; wiz_.dirty = true; wiz_.cmds = {"M501"}; };
  if (!o) return lost();
  Wiz w; w.id = (uint32_t)jn(o, "id", 0); w.kind = (int)jn(o, "kind", 0) ? 1 : 0; w.st = (int)jn(o, "st", 0) == Wiz::Choose ? Wiz::Choose : Wiz::Print; w.dirty = jb(o, "dirty", true); w.at = plat.ms(); w.result = w.st == Wiz::Choose ? 1 : (int)jn(o, "result", 0);
  auto each = [&](const char *k, auto f) { if (const cJSON *a = cJSON_GetObjectItemCaseSensitive(o, k)) for (const cJSON *v = a->child; v; v = v->next) f(v); };
  each("vals", [&](const cJSON *v) { w.vals.push_back((float)v->valuedouble); }); each("old", [&](const cJSON *v) { w.old.push_back((float)v->valuedouble); });
  each("cmds", [&](const cJSON *v) { if (cJSON_IsString(v)) w.cmds.push_back(v->valuestring); });
  const bool whole_n = jn(o, "n", 0) == (double)w.cmds.size();      // 少了幾條也看得出來
  cJSON_Delete(o);
  if (!w.id || !whole_n || !wiz_whole(w.kind, w.cmds, w.vals.size(), w.old.size())) return lost();
  std::lock_guard<std::mutex> l(m_); wiz_ = w;
}
// 測試件結束（或停止、板子重開）之後把參數改回去。檔案結尾也有同樣的指令，重複做沒有關係
bool App::wiz_restore() {
  std::vector<std::string> c; { std::lock_guard<std::mutex> l(m_); if (!wiz_.dirty) return true; c = wiz_.cmds; }
  for (auto &x : c) {
    CmdResult r = pr.idle_cmd(x, 15000);
    if (x == "M501" && has_unsupported(r)) r = pr.idle_cmd("M502", 15000);      // 沒有存檔功能的印表機：開機時用的就是預設值
    if (!r.ok()) return false;
  }
  // 「已經還原」要先寫進板子才算數，否則重開之後會再還原一次，蓋掉之後選好的值
  std::lock_guard<std::mutex> g(wiz_io_); Wiz w; { std::lock_guard<std::mutex> l(m_); w = wiz_; }
  w.dirty = false; if (!wiz_write(w)) return false;
  std::lock_guard<std::mutex> l(m_); wiz_.dirty = false; return true;
}
void App::wiz_settle(bool now) {
  bool drop;
  {
    std::lock_guard<std::mutex> l(m_);
    if (wiz_.st != Wiz::Print || wiz_.dirty || job_.active || (!wiz_.result && !now && plat.ms() - wiz_.at <= 30000)) return;
    drop = wiz_.result == 2 || wiz_.vals.size() < 2; if (!drop) wiz_.st = Wiz::Choose;
  }
  if (drop) wiz_drop(); else wiz_store();
}
OpResult App::wiz_start(const cJSON *b) {
  const Settings lim = settings(); const std::string kind = js(b, "kind"); std::string why;
  if (kind != "shaper" && kind != "advance") return {false, "不支援的操作"};
  TestPrint t; t.kind = kind == "advance" ? TestPrint::Advance : TestPrint::Shaper; const bool la = t.kind == TestPrint::Advance;
  t.nozzle = (int)jn(b, "nozzle", 210); t.bed = (int)jn(b, "bed", 55); t.fan = (int)jn(b, "fan", 100); t.bowden = jb(b, "bowden", false);
  if (!area(t.bed_x, t.bed_y)) return {false, "不知道床面多大。請先到「設定」填床面的寬和深，才能印測試件"};
  { const PState g = pr.state(); if (g.area_x > 0) t.bed_x = std::min(t.bed_x, g.area_x); if (g.area_y > 0) t.bed_y = std::min(t.bed_y, g.area_y); }      // 設定可能是上一台印表機的，以小的為準
  if (t.nozzle < 180 || t.nozzle > lim.nozzle_max) return {false, fmtf("噴頭溫度要在 180 到 %d°C", lim.nozzle_max)};
  if (t.bed < 0 || t.bed > lim.bed_max) return {false, fmtf("熱床最高 %d°C（可以在「設定」改）", lim.bed_max)};
  if (t.fan < 0 || t.fan > 100) return {false, "風扇範圍是 0–100%"};
  const double lo = jn(b, "lo", la ? 0 : 20), hi = jn(b, "hi", la ? t.bowden ? 1.2 : .12 : 80);
  if (la ? lo < 0 || hi > 2 || hi - lo < .0119 : lo < 16 || hi > 200 || hi < lo * 1.05) return {false, "測試範圍不正確"};
  t.vals = test_values(t.kind, lo, hi);
  std::vector<float> old;
  {
    if (!enter(why)) return {false, why};
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
    if (!clean_left(true)) return {false, "上一次的測試檔還刪不掉，請確認印表機的 SD 卡已插好、沒有防寫"};      // 它會改參數，不能留著沒人管
    double x, y, d, e; char slot;
    // 測試件的座標從床面左前角算起；三角洲這類原點在中央的不能用
    { const PState g = pr.state(); bool fit = g.zero_origin;
      if (!fit && !g.other_origin) { const CmdResult r = pr.idle_cmd("M211"); double X, Y; fit = r.ok() && field(r, "Min:", 'X', x) && field(r, "Min:", 'Y', y) && field(r, "Max:", 'X', X) && field(r, "Max:", 'Y', Y) && x > -30 && x < 5 && y > -30 && y < 5 && X >= t.bed_x - 5 && Y >= t.bed_y - 5; }
      if (!fit) return {false, "印表機的座標原點不在床面左前角，或範圍比設定的床面小，不能印測試件"}; }
    if (la) {
      const CmdResult r = pr.idle_cmd("M900"); if (!r.ok() && !has_unsupported(r)) return from(r, "");
      if (!adv_k(r, x, slot)) return {false, "這台印表機的韌體沒有開啟線性擠出（LIN_ADVANCE）"};
      t.k_letter = slot == '1' ? 'L' : 'K'; t.restore = {fmtf("M900 %c%.3f", t.k_letter, x)}; old = {(float)x};
    }
    else {
      CmdResult r = pr.idle_cmd("M593"); if (!r.ok() && !has_unsupported(r)) return from(r, "");
      if (!field(r, "M593 X", 'F', x) || !field(r, "M593 X", 'D', d) || !field(r, "M593 Y", 'F', y) || !field(r, "M593 Y", 'D', e)) return {false, "這台印表機的韌體沒有開啟 X、Y 的共振補償（INPUT_SHAPING）"};
      t.restore = {fmtf("M593 X F%.2f D%.3f", x, d), fmtf("M593 Y F%.2f D%.3f", y, e)}; old = {(float)x, (float)y};
      double ax, ay, ap, at;
      r = pr.idle_cmd("M201"); const bool a = r.ok() && field(r, "M201", 'X', ax) && field(r, "M201", 'Y', ay) && ax > 0 && ay > 0;
      r = pr.idle_cmd("M204"); t.accel = a && r.ok() && field(r, "M204", 'P', ap) && field(r, "M204", 'T', at) && ap > 0 && at > 0;
      if (t.accel) { t.restore.push_back(fmtf("M201 X%.0f Y%.0f", ax, ay)); t.restore.push_back(fmtf("M204 P%.0f T%.0f", ap, at)); }
    }
    const PState s = pr.state(); t.mesh = s.link == Link::Std || s.leveling;
  }
  int64_t bytes = 0;
  if (!test_print(t, [&](const std::string &l) { bytes += l.size() + 1; return true; }, why)) return {false, why};
  const OpResult u = upload_begin(la ? ADVANCE_NAME : SHAPER_NAME, bytes, -1, true);
  if (!u.ok) return u;
  Defer end{[this] { upload_abort(); }};
  if (!test_print(t, [&](const std::string &l) { return upload_write((l + "\n").c_str(), l.size() + 1); }, why)) return {false, upload_why()};
  // 先記好怎麼還原，才開始印
  const std::string file = la ? ADVANCE_NAME : SHAPER_NAME;
  if (!write_file_atomic(dir("test.txt"), up_.serial ? std_sfn(file) : file)) return {false, "板子的內部儲存寫不進去，沒有開始校正"};
  left_read();      // 印完要刪掉的檔案
  Wiz w; do plat.random((uint8_t *)&w.id, sizeof w.id); while (!w.id);
  w.kind = la; w.st = Wiz::Print; w.dirty = true; w.vals = t.vals; w.old = old; w.cmds = t.restore; w.at = plat.ms();
  { std::lock_guard<std::mutex> l(m_); wiz_ = w; }
  if (!wiz_store()) { wiz_drop(); return {false, "板子的內部儲存寫不進去，沒有開始校正"}; }
  end.on = false; wiz_own_ = true; const OpResult f = upload_finish(true); wiz_own_ = false;
  { std::lock_guard<std::mutex> l(m_); wiz_.at = plat.ms(); }
  if (!f.ok) { if (pr.state().job == Job::Idle && !job().active) wiz_drop(); return f; }
  return {true, la ? "開始印測試線，大約 5 分鐘" : "開始印測試塔，大約 25 分鐘"};
}
OpResult App::wiz_pick(const cJSON *b) {
  Wiz w; { std::lock_guard<std::mutex> l(m_); w = wiz_; }
  if (w.st != Wiz::Choose || w.id != (uint32_t)jn(b, "id", 0)) return {false, w.st == Wiz::Choose ? "校正已經換了一次，請看最新的畫面" : "目前沒有要選的校正結果"};
  auto at = [&](const char *k, float &v) { const double i = jn(b, k, -1); if (i < 0 || i >= w.vals.size() || i != std::floor(i)) return false; v = w.vals[(size_t)i]; return true; };
  std::string j; float v;
  if (w.kind) { if (at("k", v)) j = fmtf("{\"k\":%.3f}", v); }
  else { if (at("x", v)) j = fmtf("\"fx\":%.1f", v); if (at("y", v)) j += (j.empty() ? "" : ",") + fmtf("\"fy\":%.1f", v); if (!j.empty()) j = "{" + j + "}"; }
  if (j.empty()) return {false, "請先選一段"};
  cJSON *o = cJSON_Parse(j.c_str()); OpResult r = tune_set(o); cJSON_Delete(o);
  if (r.ok) { wiz_drop(); clean_left(true); if (wiz_unsaved_) r.msg += UNSAVED; }
  return r;
}

// 印完、降溫、沒有人操作一段時間後，關掉智慧插座。由通知工作每秒呼叫，會等網路
void App::off_tick() {
  std::string why, err; uint32_t ep;
  const PState s = pr.state(); const uint64_t now = plat.ms();
  if (off_hold_) {                               // 已經送出，等它真的斷電
    if (!flow_.try_lock()) return;
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
    if (!off_hold_) return;
    auto still = [&] { const PState p = pr.state(); return p.connected && p.halted && p.epoch == off_hold_epoch_; };      // 印表機還停在停機狀態，不可能在列印
    if (!still()) { off_release(); return; }     // 斷電、重開或斷線了：到此為止，不會再送
    if (!off_told_ && now - off_at_ >= off_gone_ms) {
      off_told_ = true;
      notice(en() ? "Could not turn off the plug" : "插座沒有關掉", en() ? "The plug was asked to turn off, but the printer still has power. Check the plug. The printer is halted, so it is safe to switch it off by hand" : "已要求插座關閉電源，但印表機還有電。請檢查插座。印表機已停機，可以直接關掉它的電源", true);
    }
    return;
  }
  { std::lock_guard<std::mutex> l(m_); if (!off_pending_) return; if (!cfg_.off_on || cfg_.off_url.empty()) { off_pending_ = false; return; } ep = off_epoch_; }
  const bool ok = idle_ready(why) && !up_.active && !maint_ && s.has_temp && now - std::min<uint64_t>(now, s.temp_at) < 30000 && s.nozzle < 50 && s.nozzle_set == 0 && s.bed_set == 0;
  {
    std::lock_guard<std::mutex> l(m_);
    if (s.epoch != ep) { off_pending_ = false; return; }                // 已經有人關過或重開過印表機
    if (!ok) { off_cool_ = 0; return; }
    if (!off_cool_) off_cool_ = now;
    if (now - off_cool_ < off_wait_ms) return;
  }
  if (!flow_.try_lock()) return;
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  const Platform::Push r = power_off(false, err);
  if (r != Platform::Push::Rejected) return;
  { std::lock_guard<std::mutex> l(m_); off_cool_ = 0; if (off_sent_) off_pending_ = false; }      // 還沒送出就不成立：重新計時。插座連不上就不再試
  if (off_sent_) notice(en() ? "Could not turn off the plug" : "插座沒有關掉", err, true);
}

// 現在就問溫度，不用之前的。溫度回報沒有檢查碼，所以要連續兩次都是冷的
bool App::cold(std::string &why) {
  for (int i = 0; i < 2; i++) {
    const uint64_t t = plat.ms(); const CmdResult r = pr.cmd("M105", 5000); const PState s = pr.state();
    if (!r.ok() || !s.has_temp || s.temp_at < t) why = "讀不到目前的溫度，沒有關電源";
    else if (!(s.nozzle < 50)) why = "噴頭還沒降到 50°C 以下，先不要關電源";
    else if (s.nozzle_set > 0 || s.bed_set > 0) why = "印表機正在加熱，沒有關電源";
    else continue;
    return false;
  }
  return true;
}
// 需持有 flow_。關插座之前先讓印表機停機：由韌體自己確認沒有在列印、沒有在加熱，然後馬上停機（M7992），中間插不進別的動作。
// 停機後從螢幕也不能開始列印，要重開才會恢復，所以插座多久才斷電都不會切斷列印。一般的 Marlin 做不到，不提供。
// 只送一次，不自動重送。回傳 Rejected 表示沒有關
Platform::Push App::power_off(bool manual, std::string &err) {
  off_sent_ = false;
  if (pr.state().link != Link::Ok || !sd_.usable()) { err = "標準模式不能確保不會切斷列印，所以不能從這裡關電源"; return Platform::Push::Rejected; }
  if (!pr.refresh()) { err = "印表機沒有回應"; return Platform::Push::Rejected; }
  if (!idle_raw(err) || !cold(err)) return Platform::Push::Rejected;
  std::string url; { std::lock_guard<std::mutex> l(m_); url = cfg_.off_url; }
  if (!plat.reach(url, err)) { off_sent_ = true; return Platform::Push::Rejected; }      // 插座不在線上就不要停機
  flush_records(true);                           // 這塊板子可能也接在同一個插座上
  { std::lock_guard<std::mutex> l(m_); if (cfg_.off_url != url || (!manual && (!off_pending_ || !cfg_.off_on))) { err = "已取消"; return Platform::Push::Rejected; } }
  off_told_ = false; off_at_ = plat.ms(); off_hold_epoch_ = pr.state().epoch; off_hold_ = true;
  auto halted = [&] { const PState p = pr.state(); return p.halted && p.epoch == off_hold_epoch_; };
  const CmdResult c = pr.idle_cmd("M7992", 8000);
  // 只有印表機說這個要求做完了、接著停機，才算是自己要求的停機。別的原因停機是緊急狀況，不能當成可以關電源
  if (c.ok()) for (const uint64_t e = plat.ms() + 5000; plat.ms() < e && !halted() && pr.state().epoch == off_hold_epoch_;) usleep(20000);
  if (!c.ok() || !halted()) { off_hold_ = false; err = c.ok() ? "印表機沒有確認停機，沒有關電源" : c.why(); return Platform::Push::Rejected; }
  off_sent_ = true;
  const Platform::Push r = plat.fetch(url, err); off_at_ = plat.ms();
  if (r == Platform::Push::Rejected) { off_release(); err += std::string("。") + HALTED; }
  return r;
}
OpResult App::off_release() {
  off_hold_ = false; { std::lock_guard<std::mutex> l(m_); off_pending_ = false; }
  return {true, pr.state().halted ? HALTED : "可以繼續使用印表機了"};
}

// ---------------------------------------------------------------- 紙片校正 Z、四角調平
// 全部在印表機上執行與把關（韌體的 M7994）。這裡只負責轉達和說明，中途斷線也不會留下沒收拾的狀態。
void App::bed_clear() { bed_ = Bed(); bed_mode_ = 0; bed_publish(); }         // 需持有 bed_m_
void App::bed_publish() { std::lock_guard<std::mutex> l(m_); bed_view_ = {bed_mode_, bed_.gen, (uint32_t)bed_rev_, bed_z_, bed_coarse_}; }

static bool cal_num(const CmdResult &r, const char *key, double &v) {
  for (auto &l : r.lines) if (starts_with(l, "XLB cal ")) { const size_t p = l.find(key); if (p != std::string::npos) { v = atof(l.c_str() + p + strlen(key)); return true; } }
  return false;
}
bool App::bed_read(const CmdResult &r) {        // XLB cal gen=3 z=5.000 low=1.700 off=-1.200
  double z, low;
  if (!cal_num(r, " z=", z) || !cal_num(r, " low=", low)) return false;
  bed_z_ = (int)std::lround(z * 100); bed_coarse_ = (int)std::lround(low * 100); bed_rev_++; bed_publish();
  return true;
}

OpResult App::bed_op(const std::string &op, const cJSON *b) {
  std::string why;
  const bool z = starts_with(op, "zcal_"); const std::string a = op.substr(5);
  if (pr.state().link == Link::Std) return NEEDS_FW;
  if (a == "start" ? !enter(why) : !flow_wait(why)) return {false, why};
  std::lock_guard<std::mutex> f(flow_, std::adopt_lock);
  std::lock_guard<std::mutex> g(bed_m_);
  if (a == "start") {
    const CmdResult r = pr.idle_cmd(fmtf("M7994 B%d", z ? 0 : 1), 240000);
    double gen = 0;
    if (!r.ok()) pr.refresh();
    if (!r.ok()) return {false, r.status == CmdStatus::Pending ? "印表機太久沒有完成，已放棄這次校正" : r.why()};      // 若其實開始了，tick 會替它收尾
    if (!cal_num(r, " gen=", gen) || !bed_read(r) || !pr.refresh() || pr.state().cal != (uint32_t)gen) return {false, "印表機沒有回應，請再試一次"};
    bed_ = Bed(); bed_.mode = z ? Bed::ZCal : Bed::Tram; bed_.gen = (uint32_t)gen; bed_.epoch = pr.state().epoch; bed_.last = plat.ms(); bed_mode_ = bed_.mode; bed_publish();
    return {true, z ? "噴頭已到床面中央上方" : "已歸零並量好床面中央，請選擇要調整的位置"};
  }
  if (!bed_mode_ || bed_.mode != (z ? Bed::ZCal : Bed::Tram)) return {false, "請先按開始"};
  // 只接受從最新畫面按下的操作：另一個分頁或舊的確認視窗，看到的可能是上一次校正或移動前的高度
  if ((uint32_t)jn(b, "gen", 0) != bed_.gen || (a != "end" && (int)jn(b, "rev", -1) != bed_rev_)) return {false, "校正的位置已經改變，請看最新的畫面再按一次"};
  bed_.last = plat.ms();
  auto send = [&](const std::string &x, uint32_t ms) { return pr.idle_cmd(fmtf("M7994 C%u ", (unsigned)bed_.gen) + x, ms); };
  // 印表機說不行但校正還在，就只顯示原因；其他情況都結束，由印表機恢復原狀
  auto fail = [&](const CmdResult &r) { if (r.refused != "low" && r.refused != "range") { bed_clear(); pr.refresh(); } return OpResult{false, r.why()}; };
  if (a == "end") {
    // 從舊畫面按的結束：照樣結束，但不移動噴頭，因為人可能正在另一個畫面前操作
    const bool now = (int)jn(b, "rev", -1) == bed_rev_;
    const CmdResult r = send(now ? "E" : "Q", 60000); bed_clear(); pr.refresh();
    return r.ok() && !now ? OpResult{true, "已結束校正，噴頭沒有移動"} : r.ok() ? OpResult{true, "已結束校正"} : OpResult{false, "校正已經中斷：" + r.why()};
  }
  if (a == "move") {
    const double d = jn(b, "mm", 0), n = bed_z_ / 100.0 + d;
    if (std::fabs(d) < 0.009 || std::fabs(d) > 1.001) return {false, "一次最多移動 1 mm"};
    if (d < (z ? -0.101 : -0.201) && n < bed_coarse_ / 100.0 - 0.001) return {false, "已經靠近床面，請改用較小的移動"};
    if (n < (z ? -3 : 0) - 0.001) return {false, z ? "超出校正範圍；感測器可能裝得太低" : "已經到基準高度，不能再降"};
    const CmdResult r = send(fmtf("Z%.2f", d), 30000);
    return r.ok() && bed_read(r) ? OpResult{true, ""} : fail(r);
  }
  if (z && a == "save") {
    if (!jb(b, "clear", false)) return {false, "請先把紙拿開，再儲存"};
    if (!pr.refresh() || pr.state().cal != bed_.gen) { bed_clear(); return {false, "校正已經中斷，請重新開始"}; }
    // 印表機會抬高、換上新偏移、重新歸零、重新量九點，全部成功才存檔；失敗就換回原本的偏移和九點資料
    const CmdResult r = send("S", 400000);
    if (r.refused == "range") return {false, "噴頭離床面還很遠，請先降到剛好夾住紙"};
    if (r.status == CmdStatus::Pending || r.status == CmdStatus::NoReply || r.status == CmdStatus::Offline) { bed_clear(); return {false, "還沒收到印表機的結果，請稍後到「參數」看 Z 偏移有沒有改變"}; }
    if (!r.ok()) return fail(r);
    double v = 0; const bool got = cal_num(r, " new=", v);
    bed_clear(); pr.refresh();
    return {true, got ? fmtf("Z 偏移已改成 %.2f，並重新調平、儲存", v) : "已重新調平並儲存"};
  }
  if (!z && a == "go") {
    float X, Y; area(X, Y); const double x1 = X - 20, y1 = Y - 20, xm = X / 2, ym = Y / 2;
    const struct { const char *k; double x, y; } pts[] = {{"lf", 20, 20}, {"rf", x1, 20}, {"rb", x1, y1}, {"lb", 20, y1}, {"r", x1, ym}, {"c", xm, ym}};
    const std::string p = js(b, "at");
    for (auto &q : pts) if (p == q.k) {
      // 先抬高再移動，停在 2 mm 以上，最後一段由使用者一步一步降
      const CmdResult r = send(fmtf("X%.1f Y%.1f", q.x, q.y), 60000);
      return r.ok() && bed_read(r) ? OpResult{true, ""} : fail(r);
    }
    return {false, "位置不正確"};
  }
  return {false, "不支援的操作"};
}

// ---------------------------------------------------------------- JSON
std::string App::state_json() {
  const PState s = pr.state();
  const JobInfo j = job();
  static const char *JN[] = {"unknown", "idle", "printing", "paused"};
  std::string o = fmtf("{\"connected\":%s,\"ready\":%s,\"halted\":%s,\"panic\":%s,\"media\":%d,\"job\":\"%s\"", s.connected ? "true" : "false", s.ready ? "true" : "false", s.halted ? "true" : "false", s.panic ? "true" : "false", s.media, JN[(int)s.job]);
  o += ",\"error\":" + jstr(s.error) + ",\"message\":" + jstr(s.message) + ",\"busy\":" + jstr(s.busy) + ",\"firmware\":" + jstr(s.firmware);
  o += fmtf(",\"temp\":%s", s.has_temp ? fmtf("{\"nozzle\":%.1f,\"nozzle_set\":%.0f,\"bed\":%.1f,\"bed_set\":%.0f}", s.nozzle, s.nozzle_set, s.bed, s.bed_set).c_str() : "null");
  o += fmtf(",\"feed\":%d,\"flow\":%d", s.feed, s.flow);
  static const char *FN[] = {"", "unload", "heat", "heating", "insert", "feed", "ask", "resume"};
  if (s.fil != Fil::None) o += fmtf(",\"filament\":{\"step\":\"%s\",\"runout\":%s,\"empty\":%s,\"load\":%s,\"prompt\":%d,\"ask\":%u}", FN[(int)s.fil], s.runout ? "true" : "false", s.runout_open ? "true" : "false", s.fil_load ? "true" : "false", s.prompt, (unsigned)s.ask);
  static const char *PN[] = {"", "running", "done", "failed"};
  if (s.pid.st != PidRun::None) o += fmtf(",\"pid\":{\"state\":\"%s\",\"cycle\":%d,\"cycles\":%d,\"temp\":%d,\"p\":%.2f,\"i\":%.2f,\"d\":%.2f,\"why\":", PN[(int)s.pid.st], s.pid.cycle, s.pid.cycles, s.pid.temp, s.pid.p, s.pid.i, s.pid.d) + jstr(s.pid.why) + "}";
  if (s.job_id) o += fmtf(",\"job_id\":%u", (unsigned)s.job_id);
  o += fmtf(",\"sess\":%u", (unsigned)s.epoch);
  BedView v; { std::lock_guard<std::mutex> l(m_); v = bed_view_; }
  if (v.mode) o += fmtf(",\"bed\":{\"mode\":\"%s\",\"gen\":%d,\"rev\":%d,\"z\":%.2f,\"coarse\":%.2f}", v.mode == (int)Bed::ZCal ? "zcal" : "tram", (int)v.gen, (int)v.rev, v.z / 100.0, v.coarse / 100.0);
  if (s.link == Link::Std) o += ",\"std\":true";
  if (s.unsure) o += ",\"unsure\":true";
  if (s.panic_ask) o += ",\"panic_ask\":true";
  if (s.cut) o += ",\"cut\":true";
  if (s.settling) o += ",\"settling\":true";
  if (s.stopping) o += ",\"stopping\":true";
  if (s.halting) o += ",\"halting\":true";
  if (s.blind) o += fmtf(",\"blind\":%d", s.blind);
  if (s.unsure || s.panic_ask || s.cut) o += fmtf(",\"confirm\":%u", (unsigned)s.confirm);
  { std::lock_guard<std::mutex> l(m_); const std::string f = left_name(s.link); if (!f.empty() && !up_.active) o += ",\"left\":" + jstr(f); }      // ?：紀錄讀不到

  { float X, Y; area(X, Y); const Settings c = settings(); o += fmtf(",\"area\":[%.0f,%.0f],\"limits\":[%d,%d]", X, Y, c.nozzle_max, c.bed_max); }
  if (s.recover) o += ",\"recover\":true";
  if (s.plr) o += ",\"plr\":true";
  {
    std::lock_guard<std::mutex> l(m_);
    if (const Spool *sp = spool_in_use()) {
      o += fmtf(",\"spool\":{\"id\":%u,\"left\":%.1f,\"price\":%.2f,\"name\":", (unsigned)sp->id, sp->left, sp->price) + jstr(sp->name) + ",\"material\":" + jstr(sp->material) + ",\"color\":" + jstr(sp->color) + "}";
      if (j.active && j.meta && grams_of(*j.meta) - j.charged > sp->left) o += ",\"short\":true";      // 用量印完或換捲才扣
    }
    if (const double e = cfg_.hourly(); e > 0) o += fmtf(",\"elec\":%.4f", e);
    if (cfg_.hourly() > 0 || spool_in_use()) o += ",\"cur\":" + jstr(cfg_.cur);
    o += fmtf(",\"queue\":{\"n\":%u,\"rev\":%u", (unsigned)queue_.size(), (unsigned)queue_rev_);
    if (!queue_.empty()) { const Queued &q = queue_[0]; o += fmtf(",\"next\":{\"id\":%u,\"size\":%u,\"file\":", (unsigned)q.id, (unsigned)q.size) + jstr(q.sfn) + ",\"name\":" + jstr(q.name) + "}"; }
    o += "}";
    { std::string due; static const char *K[] = {"oil", "belt", "nozzle"}; for (int i = 0; i < 3; i++) if (cfg_.svc_h[i] && stats_.svc[i].secs >= cfg_.svc_h[i] * 3600.0) due += (due.empty() ? "\"" : ",\"") + std::string(K[i]) + "\""; if (!due.empty()) o += ",\"due\":[" + due + "]"; }
    if (off_hold_) { if (s.halted) o += off_told_ ? ",\"off_wait\":2" : ",\"off_wait\":1"; }      // 2：該斷電卻沒有
    else if (off_pending_ && s.job == Job::Idle) o += fmtf(",\"off_in\":%d", off_cool_ ? (int)std::max<int64_t>(0, (int64_t)(off_cool_ + off_wait_ms - plat.ms()) / 1000) : -1);
    if (wiz_.st != Wiz::None) {
      o += fmtf(",\"wiz\":{\"id\":%u,\"kind\":\"%s\",\"state\":\"%s\",\"unsure\":%s,\"vals\":[", (unsigned)wiz_.id, wiz_.kind ? "advance" : "shaper", wiz_.st == Wiz::Choose ? "choose" : wiz_.result ? "restore" : "print", wiz_.result == 1 ? "false" : "true");
      for (size_t i = 0; i < wiz_.vals.size(); i++) o += fmtf("%s%g", i ? "," : "", wiz_.vals[i]);
      o += "],\"old\":["; for (size_t i = 0; i < wiz_.old.size(); i++) o += fmtf("%s%g", i ? "," : "", wiz_.old[i]);
      o += "]}";
    }
  }
  if (!j.active && s.job == Job::Idle) { std::lock_guard<std::mutex> l(m_); if (!hist_.empty()) o += ",\"last\":" + hist_item(hist_[0]); }
  {
    std::lock_guard<std::mutex> l(m_);
    if (up_.active) o += fmtf(",\"upload\":{\"received\":%u,\"total\":%lld,\"name\":", (unsigned)up_.received, (long long)up_.expected) + jstr(label(up_.name)) + "}";
  }
  if (j.active && (!s.job_id || j.id == s.job_id)) {      // 剛換了一次列印：等兩邊一致再顯示，不能把舊的零件圖配上新的列印
    const int layer = job_layer(j, s);
    o += ",\"print\":{\"name\":" + jstr(j.name) + ",\"file\":" + jstr(j.sfn);
    o += fmtf(",\"pos\":%u,\"size\":%u,\"progress\":%.4f,\"elapsed\":%u,\"remaining_min\":%d,\"layer\":%d,\"layers\":%d,\"object\":%d,\"charged\":%.2f,\"paid\":%.4f,\"cancelled\":[",
      (unsigned)s.pos, (unsigned)s.size, s.size ? (double)s.pos / s.size : 0.0, (unsigned)((plat.ms() - j.started_ms) / 1000), job_remaining_min(j, s),
      layer + 1, j.meta ? (int)j.meta->layers.size() : 0, j.meta ? j.meta->obj_at(s.pos) : -1, j.charged, j.paid);
    bool first = true;
    for (int i = 0; i < 32; i++) if (j.cancelled >> i & 1) { o += (first ? "" : ",") + std::to_string(i); first = false; }
    o += fmtf("],\"has_meta\":%s}", j.meta ? "true" : "false");
  }
  o += ",\"net\":" + plat.net_json() + "}";
  return o;
}

std::string App::meta_json(const GcodeMeta &m, bool layers) const {
  float X, Y; area(X, Y);
  std::string o = fmtf("{\"bytes\":%u,\"est\":%u,\"grams\":%.2f,\"mm\":%.0f,\"max_z\":%.2f,\"layers\":%d,\"comments\":%s,\"too_many\":%s,\"fits\":%s,\"thumb\":%s,\"material\":",
    (unsigned)m.bytes, (unsigned)m.est_sec, m.filament_g, m.filament_mm, m.max_z, (int)m.layers.size(), m.from_comments ? "true" : "false", m.too_many ? "true" : "false",
    m.min_x >= -3 && m.min_y >= -3 && m.max_x <= X + 3 && m.max_y <= Y + 20 ? "true" : "false", m.thumb.empty() ? "false" : "true") + jstr(m.filament_type);
  o += ",\"objects\":[";
  for (size_t i = 0; i < m.objects.size(); i++) {
    o += (i ? ",{\"name\":" : "{\"name\":") + jstr(m.objects[i].name) + fmtf(",\"can\":%s,\"hull\":[", m.objects[i].cancellable ? "true" : "false");
    for (size_t k = 0; k < m.objects[i].hull.size(); k++) o += fmtf("%s[%.1f,%.1f]", k ? "," : "", m.objects[i].hull[k].x, m.objects[i].hull[k].y);
    o += "]}";
  }
  o += "]";
  if (layers) { o += ",\"z\":["; for (size_t i = 0; i < m.layers.size(); i++) o += fmtf("%s%.2f", i ? "," : "", m.layers[i].z); o += "]"; }
  return o + "}";
}

std::string App::job_meta_json() {
  const JobInfo j = job();
  if (!j.active || !j.meta) return "null";
  return fmtf("{\"job\":%u,", (unsigned)j.id) + meta_json(*j.meta, true).substr(1);
}

std::string App::temps_json() {
  std::lock_guard<std::mutex> l(m_);
  std::string o = "{\"step\":5,\"points\":[";
  for (size_t i = 0; i < temps_.size(); i++) o += fmtf("%s[%.1f,%.0f,%.1f,%.0f]", i ? "," : "", temps_[i].n / 10.0, temps_[i].ns / 10.0, temps_[i].b / 10.0, temps_[i].bs / 10.0);
  return o + "]}";
}

std::string App::files_json(bool refresh, OpResult &r) {
  bool have; { std::lock_guard<std::mutex> l(m_); have = files_ok_ && files_epoch_ == pr.state().epoch; }
  r = {true, ""};
  if (refresh || !have) refresh_files(r);
  std::lock_guard<std::mutex> l(m_);
  std::string o = fmtf("{\"fresh\":%s,\"note\":", r.ok ? "true" : "false") + jstr(r.msg) + ",\"files\":[";
  bool any = false;
  for (auto &f : files_) {
    if (no_print(f.sfn)) continue;                // 清單可能是之前讀的
    o += (any ? ",{\"file\":" : "{\"file\":") + jstr(f.sfn) + ",\"name\":" + jstr(f.name) + fmtf(",\"size\":%u,\"meta\":%s,\"est\":%u,\"objects\":%d}", (unsigned)f.size, f.has_meta ? "true" : "false", (unsigned)f.est, f.objects); any = true;
  }
  return o + "]}";
}

void App::load_records() {
  static const char *N[] = {"history.json", "stats.json", "spools.json", "queue.json", "custom.json"};
  std::lock_guard<std::mutex> io(io_m_);
  for (int i = 0; i < RECS; i++) {
    if (!unread((Rec)i)) continue;
    std::string t; const std::string p = dir(N[i]); int got = read_mark(p, t, 512 * 1024);
    std::unique_ptr<cJSON, void (*)(cJSON *)> o(got > 0 ? cJSON_Parse(t.c_str()) : nullptr, cJSON_Delete);
    Custom junk; std::string why;
    const bool good = !got || (i == HIST || i == QUEUE ? cJSON_IsArray(o.get()) : cJSON_IsObject(o.get()) && (i != SPOOLS || cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(o.get(), "list"))) && (i != CUSTOM || custom_parse(o.get(), junk, why)));
    if (!good) {
      if (++rec_tries_[i] < 6 || ::rename(p.c_str(), (p + ".bad").c_str())) continue;
      o.reset(); got = 0;
      notice(en() ? "A record could not be read" : "有一份紀錄讀不到", fmtf(en() ? "%s was set aside and starts empty. Printing is not affected" : "%s 已另外保留，這份紀錄從空白開始。列印不受影響", N[i]), false);
    }
    if (i == SPOOLS && !got && unread(STATS)) continue;      // 舊版的線材重量在 stats.json 裡
    std::lock_guard<std::mutex> l(m_);
    if (i == HIST) {                             // 讀不到的這段時間又印了幾次：接在前面
      for (const cJSON *e = o ? o->child : nullptr; e && hist_.size() < 50; e = e->next)
        hist_.push_back({js(e, "name"), (time_t)jn(e, "at", 0), (uint32_t)jn(e, "secs", 0), jb(e, "ok", false), js(e, "why"), (float)jn(e, "grams", 0), (int)jn(e, "cancelled", 0), js(e, "file"), (uint32_t)jn(e, "size", 0), (float)jn(e, "cost", -1)});
    } else if (i == STATS) {
      const cJSON *c = o.get(), *v = cJSON_GetObjectItemCaseSensitive(c, "svc");
      stats_.jobs += (uint32_t)jn(c, "jobs", 0); stats_.ok += (uint32_t)jn(c, "ok", 0); stats_.secs += jn(c, "secs", 0); stats_.grams += jn(c, "grams", 0); stats_.cost += std::max(0.0, jn(c, "cost", 0));
      old_spool_ = jn(c, "spool", -1);           // 0.4 以前只記一捲，重量放在這裡
      for (int k = 0; k < 3; k++) {
        const cJSON *e = cJSON_GetArrayItem(v, k), *x = cJSON_GetArrayItem(e, 0), *y = cJSON_GetArrayItem(e, 1);
        stats_.svc[k].secs += cJSON_IsNumber(x) ? x->valuedouble : jn(c, "svc_secs", 0); stats_.svc[k].at = (time_t)(cJSON_IsNumber(y) ? y->valuedouble : jn(c, "svc_at", 0));
      }
    } else if (i == SPOOLS) load_spools(o.get()); else if (i == QUEUE) load_queue(o.get()); else load_custom(o.get());
    unread_ &= ~(1 << i);
  }
}
std::string App::hist_item(const Hist &h) {
  return "{\"name\":" + jstr(h.name) + fmtf(",\"at\":%lld,\"secs\":%u,\"ok\":%s,\"grams\":%.2f,\"cancelled\":%d,\"size\":%u,\"file\":", (long long)h.at, (unsigned)h.secs, h.ok ? "true" : "false", h.grams, h.cancelled, (unsigned)h.size) + jstr(h.sfn) + ",\"why\":" + jstr(h.why) + (h.cost >= 0 ? fmtf(",\"cost\":%.2f}", h.cost) : "}");
}
std::string App::history_json() {
  std::lock_guard<std::mutex> l(m_);
  std::string o = "[";
  for (size_t i = 0; i < hist_.size(); i++) { o += (i ? "," : "") + hist_item(hist_[i]); }
  return o + "]";
}

std::string App::last_result() { std::lock_guard<std::mutex> l(m_); if (cfg_.lang == "en") return hist_.empty() ? "No prints yet" : hist_[0].ok ? "Finished" : reason_en(hist_[0].why); return hist_.empty() ? "還沒有紀錄" : hist_[0].ok ? "完成" : hist_[0].why.empty() ? "沒有印完" : hist_[0].why; }

// ---------------------------------------------------------------- 手機通知
std::string App::attention(const PState &s, bool &push) const {
  push = true; const bool E = en();
  if (!s.connected || (s.halted && off_hold_)) return "";      // 關插座之前的停機是自己要求的
  if (s.halted && s.off_done) return E ? "The printer halted because it was asked to power off, but the plug was not turned off. Turn the printer off and on again" : "印表機照關電源的要求停機了，但插座沒有關。請把印表機關機再開機";
  if (s.panic) return E ? "An emergency stop was sent, but the printer has not confirmed that it halted. Turn the printer off now" : PANIC;
  if (s.cut) return E ? "A stop command may have reached the printer only in part, so PrintFerry is not talking to it yet. Open PrintFerry to decide" : "停止的指令可能只送到一半，所以先不和印表機連線。請打開網頁處理";
  if (s.halted) return E ? "The printer has halted" + (s.error.empty() ? std::string() : ": " + s.error) + ". Turn it off and on again" : "印表機已停機" + (s.error.empty() ? std::string() : "：" + s.error) + "。請把印表機關機再開機";
  if (s.panel_wait) return E ? "The printer is waiting for someone (filament change or runout). Check its screen" : "印表機停下來等人處理（可能是換線或線材用完），請看印表機螢幕";
  if (s.fil != Fil::None && s.runout) return E ? "Out of filament. The print is paused until you load more" : "線材用完了，列印已暫停，等你換線";
  if (s.plr && s.job == Job::Idle && !s.recover) return E ? "A print was cut off by a power loss. Decide whether to resume it" : "斷電前的列印沒印完，等你決定要不要接著印";
  push = false;                                 // 自己按的換線，人就在旁邊
  if (s.fil == Fil::Heat || s.fil == Fil::Insert || s.fil == Fil::Ask) return E ? "Filament change is waiting for your next step" : "正在換線，等你完成下一步";
  return "";
}
void App::note_config(const Settings &s) {      // 需持有 m_，寫設定和換通知對象才會一致
  std::lock_guard<std::mutex> l(note_m_);
  const bool on = s.ntfy_on && !s.ntfy_topic.empty();
  if (on != note_to_.on || s.ntfy_server != note_to_.server || s.ntfy_topic != note_to_.topic) { notes_.clear(); note_gen_++; }
  note_to_ = {on, s.ntfy_server, s.ntfy_topic, s.name, s.photo_on ? s.snap : ""};
}
void App::notice(const std::string &title, const std::string &body, bool urgent, bool photo) {      // 只排進佇列，不等網路
  std::lock_guard<std::mutex> l(note_m_);
  if (!note_to_.on) return;
  if (notes_.size() >= 8) {                      // 滿了先丟最舊的一般通知
    auto i = std::find_if(notes_.begin(), notes_.end(), [](const Notice &n) { return !n.urgent; });
    notes_.erase(i == notes_.end() ? notes_.begin() : i);
  }
  notes_.push_back({title, body, urgent, 0, 0, photo});
}
Platform::Push App::send_notice(const NoteTo &to, const std::string &title, const std::string &body, bool urgent, std::string &err) {
  return plat.push(to.server, "{\"topic\":" + jstr(to.topic) + ",\"title\":" + jstr(to.name + (en() ? ": " : "：") + title) + ",\"message\":" + jstr(body) + fmtf(",\"priority\":%d}", urgent ? 4 : 3), err);
}
Platform::Push App::send_photo(const NoteTo &to, const std::string &title, const std::string &body, std::string &err) {
  const std::string u = to.server + "/" + to.topic + "?priority=3&filename=printer.jpg&title=" + url_encode(to.name + (en() ? ": " : "：") + title) + "&message=" + url_encode(body);
  return plat.photo(to.snap, u, err) ? Platform::Push::Ok : Platform::Push::Rejected;
}
void App::notify_tick() {
  off_tick();
  Notice n; NoteTo to; uint32_t gen;
  {
    std::lock_guard<std::mutex> l(note_m_);
    const uint64_t now = plat.ms(); auto best = notes_.end();      // 時間到的裡面，緊急的先送；某一則在等重試不會擋住其他的
    for (auto i = notes_.begin(); i != notes_.end(); ++i) if (i->next <= now && (best == notes_.end() || (i->urgent && !best->urgent))) best = i;
    if (best == notes_.end()) return;
    n = *best; notes_.erase(best); to = note_to_; gen = note_gen_;
  }
  std::string err;
  if (n.photo && !to.snap.empty()) { if (send_photo(to, n.title, n.body, err) == Platform::Push::Ok) return; n.photo = false; }      // 照片沒送成就只送文字
  if (send_notice(to, n.title, n.body, n.urgent, err) != Platform::Push::Retry || ++n.tries >= 20) return;
  n.next = plat.ms() + 30000;                    // 網路暫時不通：每 30 秒再試，約 10 分鐘後放棄
  std::lock_guard<std::mutex> l(note_m_);
  if (gen == note_gen_ && notes_.size() < 8) notes_.insert(notes_.begin(), n);
}
OpResult App::notify_test() {
  NoteTo to; { std::lock_guard<std::mutex> l(note_m_); to = note_to_; }
  std::string err;
  if (!to.on) return {false, "請先打開手機通知並儲存"};
  if (send_notice(to, en() ? "Test" : "測試通知", en() ? "If you can read this, notifications work" : "收到這則就表示設定好了", false, err) != Platform::Push::Ok) return {false, "通知沒有送出：" + err};
  if (!to.snap.empty() && send_photo(to, en() ? "Test photo" : "測試照片", en() ? "Photos work too" : "照片也設定好了", err) != Platform::Push::Ok) return {false, "文字通知已送出，但照片沒有成功：" + err};
  return {true, "已送出測試通知，請看手機"};
}

} // namespace xlb
