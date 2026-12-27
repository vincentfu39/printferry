#include "app.h"
#include "cJSON.h"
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

static std::string js(const cJSON *o, const char *k, const std::string &d = "") {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsString(v) ? v->valuestring : d;
}
static double jn(const cJSON *o, const char *k, double d) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsNumber(v) && std::isfinite(v->valuedouble) ? v->valuedouble : d;
}
static bool jb(const cJSON *o, const char *k, bool d) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsBool(v) ? cJSON_IsTrue(v) : d;
}

App::App(Platform &p, SdPort &sd, Printer &printer) : plat(p), pr(printer), sd_(sd) {
  pr.on_job = [this](const JobEvent &e) { on_job(e); };
  uint32_t r = 0; plat.random((uint8_t *)&r, sizeof r); pr.seed(r);
  plat.random((uint8_t *)&r, sizeof r); bed_rev_ = (int)(r & 0x3FFFFFFF);       // 重開後不會和舊分頁的編號相同
}

void App::begin() { load_settings(); load_history(); }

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
  cJSON_Delete(o);
  std::lock_guard<std::mutex> l(m_); cfg_ = s; note_config(s);
}
Settings App::settings() const { std::lock_guard<std::mutex> l(m_); return cfg_; }
bool App::save_settings(const Settings &s, bool network) {
  std::string j = "{\"name\":" + jstr(s.name) + ",\"ssid\":" + jstr(s.ssid) + ",\"wifi_pass\":" + jstr(s.wifi_pass) +
    ",\"pw_salt\":" + jstr(s.pw_salt) + ",\"pw_hash\":" + jstr(s.pw_hash) + ",\"pw_iter\":" + std::to_string(s.pw_iter) +
    fmtf(",\"bed_x\":%d,\"bed_y\":%d,\"nozzle_max\":%d,\"bed_max\":%d,\"baud\":%d", s.bed_x, s.bed_y, s.nozzle_max, s.bed_max, s.baud) +
    ",\"api_key\":" + jstr(s.api_key) + ",\"mqtt_on\":" + (s.mqtt_on ? "true" : "false") + ",\"mqtt_host\":" + jstr(s.mqtt_host) +
    ",\"mqtt_port\":" + std::to_string(s.mqtt_port) + ",\"mqtt_user\":" + jstr(s.mqtt_user) + ",\"mqtt_pass\":" + jstr(s.mqtt_pass) +
    ",\"camera\":" + jstr(s.camera) + ",\"ntfy_on\":" + (s.ntfy_on ? "true" : "false") + ",\"ntfy_server\":" + jstr(s.ntfy_server) + ",\"ntfy_topic\":" + jstr(s.ntfy_topic) + "}";
  if (!write_file_atomic(dir("settings.json"), j)) return false;
  { std::lock_guard<std::mutex> l(m_); cfg_ = s; note_config(s); }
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
static constexpr uint32_t META_MAGIC = 0x324D4C58;   // "XLM2"

bool App::save_meta(const std::string &sfn, uint32_t size, const std::string &name, const GcodeMeta &m) {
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
}

std::shared_ptr<GcodeMeta> App::load_meta(const std::string &path, std::string *name) const {
  std::string b;
  if (!read_file(path, b, 1024 * 1024)) return nullptr;
  Rd r{b};
  if (r.get<uint32_t>() != META_MAGIC) return nullptr;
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
  return r.ok ? m : nullptr;
}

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
  return load_meta(meta_path(sfn, size), nullptr);
}

// ---------------------------------------------------------------- 傳檔
// 背景檢查只會佔用一下子，稍等就好；真的在傳檔就直接拒絕
bool App::flow_wait(std::string &why) {
  why = "印表機正在處理另一個動作，請稍後再試";
  if (maint_) { why = "PrintFerry 正在更新或重新啟動"; return false; }
  for (const uint64_t t = plat.ms(); !flow_.try_lock(); usleep(20000)) if (up_.active || plat.ms() - t > 4000) return false;
  if (maint_) { flow_.unlock(); why = "PrintFerry 正在更新或重新啟動"; return false; }
  return true;
}
bool App::enter(std::string &why) {
  if (!idle_ready(why) || !flow_wait(why)) return false;
  struct G { std::mutex &m; bool on = true; ~G() { if (on) m.unlock(); } } g{flow_};      // 記憶體不足而中途離開也要解鎖
  if (!idle_ready(why)) return false;           // 等待期間可能有人開始校正或列印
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
  const PState s = pr.state();
  if (!s.connected) why = "印表機沒有連線，請檢查 USB 線和電源";
  else if (s.halted) why = "印表機已緊急停止，請先關機再開機";
  else if (!s.ready) why = "印表機還沒有回應";
  else if (s.job == Job::Printing || s.job == Job::Paused) why = "正在列印，等列印結束後再試";
  else if (s.fil != Fil::None || s.parked) why = "正在換線，完成後再試";
  else if (s.recover) why = "正在從斷電的地方恢復列印";
  else if (s.plr) why = "請先處理斷電前沒印完的列印";
  else if (s.link == Link::Unknown || s.job != Job::Idle) why = "正在確認印表機狀態，請稍後再試";
  else if (s.pid.st == PidRun::Running) why = "正在校正 PID，完成後再試";
  else if (bed_mode_) why = "正在校正床面，請先完成或結束";
  else if (s.cal) why = "正在結束上次的床面校正，請稍後再試";
  else return true;
  return false;
}

struct Defer { std::function<void()> f; bool on = true; ~Defer() { if (on) f(); } };

OpResult App::upload_begin(const std::string &raw, int64_t expected, int64_t need) {
  if (need < 0) need = expected;
  const std::string name = safe_gcode_name(raw);
  if (name.empty()) return {false, "只接受 .gcode、.gco 或 .g 檔案"};
  std::string why;
  if (!enter(why)) return {false, why};
  Defer drop{[this] { upload_drop(); }};         // 從這裡開始，任何離開方式（包含記憶體不足）都會還卡並解鎖
  up_.serial = false; up_.sfn.clear(); up_.fd = -1; up_.mounted = up_.released = up_.swap_ok = up_.made = false; up_.err.clear(); up_.t0 = plat.ms();
  up_.buf.clear(); up_.buf.reserve(WR_CHUNK + 4096);
  up_.scan.reset(new GcodeScanner([this](const char *d, size_t n) { up_.buf.append(d, n); return flush_upload(false); }));
  up_.tmp = sd_.path() + "/" + TMP_NAME;
  { std::lock_guard<std::mutex> l(m_); up_.name = name; up_.expected = expected; up_.received = 0; up_.active = true; }
  OpResult res{true, name};                      // 先準備好，成功之後就不再配置記憶體

  // 以印表機剛剛回報的狀態為準；M7998 再由印表機自己把關一次，螢幕上搶先開始列印也不會動到 SD 卡
  if (!pr.refresh() || !idle_ready(why)) return {false, why.empty() ? "印表機沒有回應" : why};
  if (pr.state().link == Link::Std) { const OpResult r = std_upload(name, need); if (!r.ok) return r; drop.on = false; return res; }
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
    else if (::unlink(old.c_str())) return false;             // 新檔已經就位，備份用不到了
  }
  else if (errno != ENOENT) return false;
  return !::unlink(rec.c_str()) || errno == ENOENT;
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
static bool has_unsupported(const CmdResult &r) { return r.refused == "unsupported"; }

// 先在板子裡記下正在寫哪個檔案：中途斷電或斷線，下次連上就把那個不完整的檔案刪掉
OpResult App::std_upload(const std::string &name, int64_t) {
  up_.sfn = std_sfn(name);
  if (!write_file_atomic(dir("partial.txt"), up_.sfn)) return {false, "板子的內部儲存寫不進去，沒有開始傳檔"};
  std::string why;
  // 舊的零件圖先作廢，檔案換掉之後才不會停錯零件
  { std::vector<uint32_t> sz; { std::lock_guard<std::mutex> l(m_); for (auto &f : files_) if (f.sfn == up_.sfn) sz.push_back(f.size); }
    for (uint32_t s : sz) if (::unlink(meta_path(up_.sfn, s).c_str()) && errno != ENOENT) { ::unlink(dir("partial.txt").c_str()); return {false, "板子的內部儲存寫不進去，沒有開始傳檔"}; } }
  forget_file(up_.sfn); flush_records(true);
  pr.idle_cmd("M21", 15000);
  std::string().swap(up_.buf);                    // 逐行送，不需要大緩衝
  up_.serial = true;
  if (!pr.save_begin(up_.sfn, why)) { ::unlink(dir("partial.txt").c_str()); up_.serial = false; return {false, why}; }
  up_.made = true;
  up_.scan->lines = [this](const std::string &l) { if (pr.save_line(l)) return true; up_.err = "傳到一半印表機沒有回應，或一直收到錯誤的資料"; return false; };
  return {true, ""};
}
OpResult App::std_finish(bool print, std::string *sfn_out) {      // upload_finish 已經備好收尾
  if (!up_.scan->finish()) return {false, !up_.scan->bad.empty() ? up_.scan->bad : up_.err.empty() ? "寫入 SD 卡失敗" : up_.err};
  auto meta = std::make_shared<GcodeMeta>(std::move(up_.scan->meta()));
  if (!meta->has_motion) return {false, "這個檔案裡沒有列印內容，請確認是切片後的 G-code"};
  if (!pr.save_end()) return {false, "印表機沒有確認存檔，已取消"};
  up_.serial = false;                            // 檔案已經關好；之後失敗只要刪檔
  const std::string sfn = up_.sfn, name = up_.name; const uint32_t size = meta->bytes;
  // 打開檔案，讓印表機自己說大小；和送出去的一個位元組都不能差
  const CmdResult r = pr.idle_cmd("M23 " + sfn, 15000);
  uint32_t got = 0; bool open = false;
  for (auto &l : r.lines) { const size_t p = l.find("Size: "); if (l.find("File opened") != std::string::npos && p != std::string::npos) { open = true; got = strtoul(l.c_str() + p + 6, nullptr, 10); } }
  if (!open || got != size) return {false, open ? fmtf("印表機收到的大小不對（%u，應該是 %u），已取消", (unsigned)got, (unsigned)size) : "傳完之後印表機打不開檔案，已取消"};
  const bool kept = save_meta(sfn, size, name, *meta);
  if (!kept) ::unlink(meta_path(sfn, size).c_str());
  up_.made = false; ::unlink(dir("partial.txt").c_str());
  { std::lock_guard<std::mutex> l(m_);
    files_.erase(std::remove_if(files_.begin(), files_.end(), [&](const FileEntry &f) { return f.sfn == sfn; }), files_.end());
    files_.push_back({sfn, name, size, kept, meta->est_sec, (int)meta->objects.size()}); files_ok_ = false; }
  if (sfn_out) *sfn_out = sfn;
  OpResult res{true, "已傳到印表機 SD 卡"};
  if (print) { res = start_on_printer(sfn, size); if (!res.ok) res.msg = "檔案已傳完，但沒有開始列印：" + res.msg; }
  if (res.ok && !kept) res.msg += "（零件資料沒存成功，這次看不到零件圖）";
  return res;
}

void App::area(float &x, float &y) const {
  const Settings c = settings(); const PState s = pr.state();
  x = c.bed_x ? c.bed_x : s.area_x > 0 ? s.area_x : 220; y = c.bed_y ? c.bed_y : s.area_y > 0 ? s.area_y : 220;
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
    if (up_.serial) pr.save_end();
    if (up_.made && !up_.sfn.empty()) {           // 標準模式：刪掉不完整的檔案。現在刪不掉，tick 之後會再試
      const CmdResult r = pr.idle_cmd("M30 " + up_.sfn, 10000);
      if (r.ok() && r.has("File deleted")) ::unlink(dir("partial.txt").c_str()); else clean = false;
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

OpResult App::upload_finish(bool print, std::string *sfn_out) {
  if (!up_.active) return {false, "沒有進行中的傳檔"};
  Defer drop{[this] { upload_drop(); }};
  if (up_.received == 0) return {false, "檔案是空的"};
  if (up_.serial) return std_finish(print, sfn_out);
  if (!up_.scan->finish() || !flush_upload(true)) return {false, up_.err.empty() ? "寫入 SD 卡失敗" : up_.err};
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
  auto drop_meta = [&](const std::string &s) { return !::unlink(meta_path(s, size).c_str()) || errno == ENOENT; };
  static const char *NO_META = "板子的內部儲存寫不進去，沒有更換檔案；請重新啟動PrintFerry 再試";
  if (replace && sd_.short_name(name, sfn) && !drop_meta(sfn)) return bad(NO_META);
  if (replace) {                                  // 先把舊檔改名留著，新檔就位後才刪
    // 上次的備份還沒收拾好就不能再用同一個備份檔名，否則會弄丟其中一份
    if (!up_.swap_ok) return bad("SD 卡上有一份沒收拾完的備份 XLBOLD.BAK，沒有取代同名檔案；請換個檔名，或用電腦確認後刪除它");
    if (!write_plain(rec, up_.name)) { ::unlink(rec.c_str()); return bad("無法取代同名的舊檔案，舊檔案還在"); }
    if (::rename(final.c_str(), old.c_str())) { ::unlink(rec.c_str()); return bad("無法取代同名的舊檔案，舊檔案還在"); }
  }
  if (::rename(up_.tmp.c_str(), final.c_str())) {
    if (replace && !::rename(old.c_str(), final.c_str())) ::unlink(rec.c_str());
    return bad("無法改成正式檔名");
  }
  up_.made = false;
  sfn.clear();
  const bool named = sd_.short_name(name, sfn);
  if (named && !drop_meta(sfn)) {                 // 短檔名和取代前不同，而且那個名字留有刪不掉的舊圖
    if (!::unlink(final.c_str()) && replace && !::rename(old.c_str(), final.c_str())) ::unlink(rec.c_str());
    return {false, NO_META};
  }
  if (replace && !::unlink(old.c_str())) ::unlink(rec.c_str());
  if (!named) return {false, "檔案已寫入，但讀不到短檔名；請從印表機螢幕選檔"};
  forget_file(sfn); flush_records(true);
  const bool kept = save_meta(sfn, size, name, *meta);
  up_.mounted = false;
  const bool back = give_back_sd();
  up_.released = !back;
  { std::lock_guard<std::mutex> l(m_);
    files_.erase(std::remove_if(files_.begin(), files_.end(), [&](const FileEntry &f) { return f.sfn == sfn; }), files_.end());
    files_.push_back({sfn, name, size, kept, meta->est_sec, (int)meta->objects.size()}); files_ok_ = false; }
  if (sfn_out) *sfn_out = sfn;
  if (!back) return {false, "檔案已寫入，但印表機沒有重新載入 SD 卡；請在印表機螢幕按「載入儲存卡」"};
  OpResult res{true, "已傳到印表機 SD 卡"};
  if (print) {
    res = start_on_printer(sfn, size);
    if (!res.ok) res.msg = "檔案已傳完，但沒有開始列印：" + res.msg;
  }
  if (res.ok && !kept) res.msg += "（零件資料沒存成功，這次看不到零件圖）";
  return res;
}

static bool valid_sfn(const std::string &s) {
  if (s.empty() || s.size() > 64) return false;          // 加上編號後要放得進印表機一行 95 個字元
  for (unsigned char c : s) if (c <= ' ' || c == 0x7F || strchr("\"*:<>?|;\\", c)) return false;
  const std::string l = lower(s);
  const size_t p = l.rfind('.');
  return p != std::string::npos && (l.compare(p, std::string::npos, ".gco") == 0 || l.compare(p, std::string::npos, ".g") == 0 || l.compare(p, std::string::npos, ".gcode") == 0);
}

// 需持有 flow_。印表機會自己確認閒置、檔案存在、大小相同，才一次完成選檔與開始
OpResult App::start_on_printer(const std::string &sfn, uint32_t size) {
  { std::lock_guard<std::mutex> l(m_); next_sfn_ = sfn; next_size_ = size; next_name_ = sfn; for (auto &f : files_) if (f.sfn == sfn) next_name_ = f.name; }
  if (pr.state().link == Link::Std) {
    if (!pr.refresh() || pr.state().job != Job::Idle) return {false, "印表機不是閒置狀態，沒有開始列印"};
    const CmdResult o = pr.idle_cmd("M23 /" + sfn, 15000);
    if (!o.ok()) return {false, o.why()};
    bool same = false; for (auto &l : o.lines) { const size_t p = l.find("Size: "); if (l.find("File opened") != std::string::npos && p != std::string::npos) same = strtoul(l.c_str() + p + 6, nullptr, 10) == size; }
    if (!same) return {false, o.has("File opened") ? "SD 卡上的檔案大小和清單不同，請重新讀取檔案清單" : "印表機打不開這個檔案"};
    const CmdResult g = pr.idle_cmd("M24", 15000);
    if (!g.ok() && g.status != CmdStatus::Pending) return {false, g.why()};
    return {true, "開始列印"};
  }
  const CmdResult r = pr.idle_cmd(fmtf("M7995 S%u /", (unsigned)size) + sfn, 15000);
  if (r.status == CmdStatus::Pending) return {true, "已要求開始列印"};
  if (!r.ok()) return {false, r.why()};
  pr.refresh();
  return {true, "開始列印"};
}

OpResult App::start_file(const std::string &sfn, uint32_t want) {
  if (!valid_sfn(sfn)) return {false, "檔名不正確或資料夾太深"};
  std::string why;
  if (!enter(why)) return {false, why};
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  uint32_t size = 0;
  { std::lock_guard<std::mutex> l(m_); for (auto &f : files_) if (f.sfn == sfn) size = f.size; }
  // 從紀錄再印一次：印表機會自己確認檔案還在、大小也相同
  if (want) { if (size && size != want) return {false, "SD 卡裡的這個檔案已經換過了，請到「檔案」頁選擇"}; size = want; }
  if (!size) return {false, "清單裡沒有這個檔案，請先重新讀取"};
  return start_on_printer(sfn, size);
}

OpResult App::delete_file(const std::string &sfn) {
  if (!valid_sfn(sfn)) return {false, "檔名不正確"};
  std::string why;
  if (!enter(why)) return {false, why};
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  const CmdResult r = pr.idle_cmd("M30 /" + sfn, 10000);
  if (!r.ok()) return {false, r.why()};
  if (!r.has("File deleted")) return {false, "印表機沒有刪除這個檔案"};
  forget_file(sfn); flush_records(true);
  std::lock_guard<std::mutex> l(m_);
  for (auto it = files_.begin(); it != files_.end(); ++it) if (it->sfn == sfn) { ::unlink(meta_path(sfn, it->size).c_str()); files_.erase(it); break; }
  return {true, "已刪除"};
}

bool App::refresh_files(OpResult &res) {
  std::string why;
  if (!enter(why)) { res = {false, why}; return false; }
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  CmdResult r = pr.idle_cmd("M20 L", 20000);
  if (r.ok() && r.has("No media")) { if (pr.state().sd == 2) give_back_sd(); else pr.idle_cmd("M21", 15000); r = pr.idle_cmd("M20 L", 20000); }
  if (!r.ok()) { res = {false, r.why()}; return false; }
  if (r.has("No media")) { res = {false, "印表機沒有讀到 SD 卡"}; return false; }
  std::vector<FileEntry> v; bool in = false;
  for (auto &ln : r.lines) {
    if (ln.find("Begin file list") != std::string::npos) { in = true; continue; }
    if (ln.find("End file list") != std::string::npos) break;
    if (!in) continue;
    const size_t a = ln.find(' '); if (a == std::string::npos) continue;
    char *e; const unsigned long sz = strtoul(ln.c_str() + a + 1, &e, 10);
    FileEntry f; f.sfn = ln.substr(0, a); f.size = sz; f.name = trim(e);
    if (f.name.empty()) f.name = f.sfn;
    if (!valid_sfn(f.sfn)) continue;
    std::string nm;
    if (auto m = load_meta(meta_path(f.sfn, f.size), &nm)) { f.has_meta = true; f.est = m->est_sec; f.objects = m->objects.size(); if (!nm.empty()) f.name = nm; }
    v.push_back(std::move(f));
    if (v.size() >= 300) break;
  }
  std::lock_guard<std::mutex> l(m_);
  files_.swap(v); files_ok_ = true;
  res = {true, ""};
  return true;
}

// ---------------------------------------------------------------- 列印工作
void App::on_job(const JobEvent &e) {
  if (e.type == JobEvent::Ended) {
    std::lock_guard<std::mutex> l(m_);
    if (job_.active) {
      Hist h;
      h.name = job_.name; h.at = plat.now(); h.secs = (uint32_t)((plat.ms() - job_.started_ms) / 1000);
      h.ok = e.completed; h.why = e.reason; h.grams = job_.meta ? job_.meta->filament_g : 0;
      h.cancelled = __builtin_popcount(job_.cancelled); if (job_.exact) { h.sfn = job_.sfn; h.size = job_.size; }
      stats_.jobs++; stats_.ok += h.ok; stats_.secs += h.secs; stats_.svc_secs += h.secs; if (h.ok) stats_.grams += h.grams;
      const std::string n = h.name.empty() ? "這次列印" : h.name.substr(0, h.name.rfind('.'));
      if (h.ok) notice("印完了", n + "，花了 " + (h.secs >= 3600 ? fmtf("%u 小時 ", (unsigned)(h.secs / 3600)) : "") + fmtf("%u 分", (unsigned)(h.secs / 60 % 60)), false);
      else if (h.why != "手動停止" && h.why != "印表機緊急停止") notice("沒有印完", n + "：" + h.why, true);     // 自己按的停止不用通知；緊急停止另外會通知
      hist_.insert(hist_.begin(), h); if (hist_.size() > 50) hist_.pop_back();
      hist_dirty_ = stats_dirty_ = true;
    }
    job_ = JobInfo(); find_pending_ = false; job_dirty_ = true;
    return;
  }
  std::lock_guard<std::mutex> l(m_);
  job_ = JobInfo(); job_.active = true; job_.id = e.id;
  job_.started = plat.now(); job_.started_ms = plat.ms();
  if (e.type == JobEvent::Started) job_dirty_ = true;       // 新的列印，舊的取消紀錄作廢
  find_pending_ = true; find_restored_ = e.type == JobEvent::Found; find_tries_ = 0;
}

// 在 tick 執行緒：問印表機正在印哪個檔案，並載入零件資料。
// job.json 只有在列印編號完全相同時才採用；同一個檔案重印一次就是不同的編號。
void App::find_job() {
  uint32_t id; { std::lock_guard<std::mutex> l(m_); id = job_.id; }
  const PState ps = pr.state();
  if (!ps.job_id || ps.job_id != id) return;
  std::string sfn, lng, t; uint32_t size = ps.size; time_t started = 0; bool mine = false, exact = false;
  if (read_file(dir("job.json"), t)) if (cJSON *o = cJSON_Parse(t.c_str())) {
    if (jn(o, "id", 0) == (double)id) { mine = true; sfn = js(o, "sfn"); size = (uint32_t)jn(o, "size", 0); started = (time_t)jn(o, "started", 0); exact = jb(o, "exact", false); }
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
  if (!mine && pr.state().link == Link::Std) { std::string base = sfn; for (auto &c : base) c = toupper((unsigned char)c); if (base.size() > 6 && load_meta(meta_path(base, size), &nm)) { exact = true; key = base; } }
  std::shared_ptr<GcodeMeta> m; if (exact) m = load_meta(meta_path(key, size), &nm);      // 不確定是哪個檔案就不顯示零件，免得停錯
  std::lock_guard<std::mutex> l(m_);
  if (!job_.active || job_.id != id) return;
  job_.sfn = key; job_.size = size; job_.meta = m; job_.exact = exact;
  job_.name = !nm.empty() ? nm : !asked.empty() ? asked : !lng.empty() ? lng : sfn;
  if (started) {
    job_.started = started;
    const time_t n = plat.now();
    if (n > started && n - started < 7 * 86400) job_.started_ms = plat.ms() - (uint64_t)(n - started) * 1000;   // 無號數相減後仍可正確計時
  }
  find_pending_ = false;
  save_job();
}

std::string App::stats_str(const Stats &s) {
  return fmtf("{\"jobs\":%u,\"ok\":%u,\"secs\":%.0f,\"grams\":%.1f,\"svc_secs\":%.0f,\"svc_at\":%lld}", (unsigned)s.jobs, (unsigned)s.ok, s.secs, s.grams, s.svc_secs, (long long)s.svc_at);
}
bool App::flush_records(bool now) {
  std::lock_guard<std::mutex> io(io_m_);
  std::string h, s, j; bool wh, ws, wj, gone = false;
  {
    std::lock_guard<std::mutex> l(m_);
    if (!(hist_dirty_ || stats_dirty_ || job_dirty_)) return true;
    if (!now && plat.ms() < flush_at_) return false;
    wh = hist_dirty_; ws = stats_dirty_; wj = job_dirty_; hist_dirty_ = stats_dirty_ = job_dirty_ = false;
    if (wh) { h = "["; for (size_t i = 0; i < hist_.size(); i++) h += (i ? "," : "") + hist_item(hist_[i]); h += "]"; }
    if (ws) s = stats_str(stats_);
    if (wj) {
      if (!job_.active) gone = true;
      else if (!job_.sfn.empty()) j = fmtf("{\"id\":%u,\"sfn\":\"%s\",\"size\":%u,\"started\":%lld,\"exact\":%s}", (unsigned)job_.id, json_escape(job_.sfn).c_str(), (unsigned)job_.size, (long long)job_.started, job_.exact ? "true" : "false");
      else gone = !find_restored_;             // 重新連上、還沒查到檔案時，舊紀錄等一下要用
    }
  }
  if (wh) wh = !write_file_atomic(dir("history.json"), h);
  if (ws) ws = !write_file_atomic(dir("stats.json"), s);
  if (wj) wj = gone ? ::unlink(dir("job.json").c_str()) && errno != ENOENT : !j.empty() && !write_file_atomic(dir("job.json"), j);
  if (wh || ws || wj) { std::lock_guard<std::mutex> l(m_); hist_dirty_ |= wh; stats_dirty_ |= ws; job_dirty_ |= wj; flush_at_ = plat.ms() + 5000; return false; }      // 沒寫成功，等一下再試
  return true;
}
void App::forget_file(const std::string &sfn) {
  std::lock_guard<std::mutex> l(m_);
  for (auto &h : hist_) if (lower(h.sfn) == lower(sfn)) { h.sfn.clear(); h.size = 0; hist_dirty_ = true; }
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
  flush_records();
  const PState s = pr.state();
  const uint64_t now = plat.ms();
  if (s.has_temp && now - last_temp_ >= 5000) {
    last_temp_ = now;
    std::lock_guard<std::mutex> l(m_);
    auto q = [](float v) { return (uint16_t)std::max(0.f, std::min(6000.f, v * 10)); };
    temps_.push_back({q(s.nozzle), q(s.nozzle_set), q(s.bed), q(s.bed_set)});
    if (temps_.size() > 360) temps_.erase(temps_.begin());
  }
  {
    // 只在確定印表機狀態時判斷：斷線又接回來還是同一件事，不重複通知；處理完再發生就是新的一次
    if (s.connected && (s.halted || (s.ready && s.link != Link::Unknown))) {
      bool push = false; const std::string a = attention(s, push), key = !push ? "" : s.runout ? a + fmtf("#%u", (unsigned)s.runouts) : a;
      if (key != att_ && !key.empty()) notice("印表機需要你處理", a, true);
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
  // 標準模式：上次傳到一半的檔案，閒置時刪掉，免得有人從印表機螢幕選到它
  if (s.link == Link::Std && !up_.active && now >= left_next_ && idle_ready(why) && flow_.try_lock()) {
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock); std::string f;
    left_next_ = now + 15000;
    if (!up_.active && read_file(dir("partial.txt"), f, 64) && valid_sfn(f)) { const CmdResult r = pr.idle_cmd("M30 " + f, 10000); if (r.ok()) ::unlink(dir("partial.txt").c_str()); }
  }
  // 上次傳檔若中途斷電，SD 卡可能還在我們手上：閒置時還回去
  if (s.sd == 2 && !up_.active && now >= sd_try_ && idle_ready(why) && flow_.try_lock()) {
    std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
    if (!up_.active) { give_back_sd(); sd_try_ = plat.ms() + 15000; }
  }
  bool find, diff;
  { std::lock_guard<std::mutex> l(m_);
    if (job_.active) job_.cancelled = object_view(job_);
    find = find_pending_ && job_.active; diff = job_.active && !find_pending_ && (job_.pend_on || job_.pend_off); }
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
  if (s.job != Job::Printing) return {false, "目前沒有在列印"};
  if (job && job != s.job_id) return CHANGED;
  return from(pr.pause_print(20000, s.job_id), "已暫停");
}
OpResult App::resume(uint32_t job) {
  const PState s = pr.state();
  if (s.job != Job::Paused) return {false, "目前沒有暫停的列印"};
  if (job && job != s.job_id) return CHANGED;
  if (s.fil != Fil::None) return {false, "正在換線，請在網頁或印表機螢幕上依步驟完成"};
  const CmdStatus st = pr.resume_print(12000, s.job_id);
  if (s.link == Link::Std && st == CmdStatus::Parked) return {false, "印表機在等你確認，請在印表機螢幕上繼續"};
  if (st == CmdStatus::Pending) return {true, "正在重新加熱，完成後會自動繼續"};
  return from(st, "繼續列印");
}
OpResult App::stop(uint32_t job) {
  if (job && pr.state().job_id != job) return CHANGED;
  if (!pr.stop_print(job)) {
    const PState s = pr.state();
    return {false, s.connected && !s.job_id && s.job == Job::Unknown ? "正在確認印表機狀態，請幾秒後再按一次；很急的話請按緊急停止或關掉電源" : "目前沒有在列印"};
  }
  return {true, "正在停止列印"};
}
OpResult App::emergency() {
  if (!pr.emergency()) return {false, "印表機沒有連線，請直接關掉電源"};
  return {true, "已送出緊急停止；要再使用請把印表機關機再開機"};
}

OpResult App::object(int idx, bool cancel, uint32_t job) {
  const PState s = pr.state();
  if (s.job != Job::Printing && s.job != Job::Paused) return {false, "目前沒有在列印"};
  const JobInfo j = this->job();
  if (!job || j.id != job) return CHANGED;
  if (!j.meta || idx < 0 || idx >= (int)j.meta->objects.size()) return {false, "找不到這個零件"};
  if (idx > 31 || !j.meta->objects[idx].cancellable) return {false, j.meta->from_comments ? "這個檔案沒有零件標記；請在 OrcaSlicer 的「其他」打開「物件排除」再切片" : "印表機最多只能單獨停止前 32 個零件"};
  const uint32_t bit = 1u << idx;
  const std::string n = fmtf("第 %d 個零件「", idx + 1) + j.meta->objects[idx].name + "」";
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
  std::string l = raw;
  if (l.find('\n') != std::string::npos || l.find('\r') != std::string::npos) return {false, "一次只能送一行"};
  const size_t c = l.find(';'); if (c != std::string::npos) l.resize(c);
  l = trim(l);
  if (l.empty()) return {false, "請輸入 G-code"};
  if (l.size() > 65) return {false, "指令太長"};
  if (l[0] >= 'a' && l[0] <= 'z') l[0] -= 32;
  for (unsigned char ch : l) if (ch < 0x20 || ch == 0x7F) return {false, "指令含有無法使用的字元"};
  if (!strchr("GMT", l[0]) || l.size() < 2 || !isdigit((unsigned char)l[1])) return {false, "指令要以 G、M 或 T 加數字開頭"};
  const int code = atoi(l.c_str() + 1);
  auto in = [&](std::initializer_list<int> v) { return std::find(v.begin(), v.end(), code) != v.end(); };
  if (l[0] == 'M') {
    if (code == 112) return emergency();
    if (code == 524 || code == 108) return code == 524 ? stop(job) : OpResult{false, "請使用畫面上的按鈕"};
    if (code == 851 && l != "M851") return {false, "Z 偏移請用「校正」頁的紙片校正，會一起重新調平"};
    if (code == 486) return {false, "請在床面圖上點選零件"};
    if (in({0, 1, 20, 21, 22, 23, 24, 25, 26, 28, 29, 30, 32, 33, 125, 155, 110, 118, 303, 410, 600, 701, 702, 876, 928, 997, 999, 1000, 1001, 7993, 7994, 7995, 7996, 7997, 7998, 7999})) return {false, "這個指令由系統管理，請使用畫面上的按鈕"};
  }
  const PState s = pr.state();
  if (up_.active) return {false, "正在傳檔，請稍後"};
  if (s.fil != Fil::None || s.pid.st == PidRun::Running || bed_mode_) return {false, "請先完成正在進行的換線或校正"};
  CmdResult r;
  if (s.job == Job::Printing || s.job == Job::Paused) {
    // 列印中只開放確定不會影響動作與進度的指令
    if (!(l[0] == 'M' ? in({31, 104, 105, 106, 107, 114, 115, 117, 119, 140, 220, 221, 503, 900}) : l[0] == 'G' && code == 4)) return {false, "列印中不能送這個指令"};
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
  if (op == "serviced") {
    { std::lock_guard<std::mutex> l(m_); stats_.svc_secs = 0; stats_.svc_at = plat.now(); stats_dirty_ = true; }
    return {true, flush_now() ? "已記下這次保養" : "已記下這次保養，但還沒存進板子，會自動再試；暫時不要拔電"};
  }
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
  if (op == "start") return start_file(js(b, "file"), (uint32_t)std::max(0.0, std::min(4294967295.0, jn(b, "size", 0))));
  if (op == "delete") return delete_file(js(b, "file"));
  if (up_.active) return {false, "正在傳檔，請稍後"};
  const PState s = pr.state();
  const bool active = s.job == Job::Printing || s.job == Job::Paused;
  if (starts_with(op, "fil_")) return filament(op, b, s, active, job);
  if (op == "pid_cancel") {
    if (pr.pid_abort()) return {true, "正在取消 PID 校正"};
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
  std::string why;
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
  if (!enter(why)) return {false, why};
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  if (op == "tune") return tune_set(b);
  if (op == "pid") {
    const int t = (int)jn(b, "temp", 210);
    if (t < 150 || t > 240) return {false, "校正溫度範圍是 150–240°C"};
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
      const OpResult sv = save_settings_on_printer(); return sv.ok ? OpResult{true, "調平完成，已存到印表機"} : sv;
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
      if (a[0] == 'E') { const CmdResult r = pr.idle_cmd("M83"); if (!r.ok()) return from(r, ""); const CmdResult x = pr.idle_cmd(fmtf("G1 E%.2f F180", d), 30000); return from(x, "已移動"); }
      CmdResult r = pr.idle_cmd("G91"); if (!r.ok()) { pr.idle_cmd("G90"); return from(r, ""); }
      const CmdResult x = pr.idle_cmd(fmtf("G1 %s%.2f F%d", a.c_str(), d, a[0] == 'Z' ? 300 : 3000), 30000);
      r = pr.idle_cmd("G90", 15000); if (!r.ok()) return {false, "移動之後印表機沒有回到絕對座標；請先按「歸零」再操作"};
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
  const OpResult b = upload_begin("SD 卡測試.gcode", TOTAL * 2, TOTAL);      // 進度算寫和讀兩趟，空間只要一份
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
  std::string o = fmtf("{\"connected\":%s,\"ready\":%s,\"halted\":%s,\"media\":%d,\"job\":\"%s\"", s.connected ? "true" : "false", s.ready ? "true" : "false", s.halted ? "true" : "false", s.media, JN[(int)s.job]);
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
  { float X, Y; area(X, Y); const Settings c = settings(); o += fmtf(",\"area\":[%.0f,%.0f],\"limits\":[%d,%d]", X, Y, c.nozzle_max, c.bed_max); }
  if (s.recover) o += ",\"recover\":true";
  if (s.plr) o += ",\"plr\":true";
  if (!j.active && s.job == Job::Idle) { std::lock_guard<std::mutex> l(m_); if (!hist_.empty()) o += ",\"last\":" + hist_item(hist_[0]); }
  {
    std::lock_guard<std::mutex> l(m_);
    if (up_.active) o += fmtf(",\"upload\":{\"received\":%u,\"total\":%lld,\"name\":", (unsigned)up_.received, (long long)up_.expected) + jstr(up_.name) + "}";
  }
  if (j.active && (!s.job_id || j.id == s.job_id)) {      // 剛換了一次列印：等兩邊一致再顯示，不能把舊的零件圖配上新的列印
    const int layer = job_layer(j, s);
    o += ",\"print\":{\"name\":" + jstr(j.name.empty() ? "讀取檔名中" : j.name) + ",\"file\":" + jstr(j.sfn);
    o += fmtf(",\"pos\":%u,\"size\":%u,\"progress\":%.4f,\"elapsed\":%u,\"remaining_min\":%d,\"layer\":%d,\"layers\":%d,\"object\":%d,\"cancelled\":[",
      (unsigned)s.pos, (unsigned)s.size, s.size ? (double)s.pos / s.size : 0.0, (unsigned)((plat.ms() - j.started_ms) / 1000), job_remaining_min(j, s),
      layer + 1, j.meta ? (int)j.meta->layers.size() : 0, j.meta ? j.meta->obj_at(s.pos) : -1);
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
  bool have; { std::lock_guard<std::mutex> l(m_); have = files_ok_; }
  r = {true, ""};
  if (refresh || !have) refresh_files(r);
  std::lock_guard<std::mutex> l(m_);
  std::string o = fmtf("{\"fresh\":%s,\"note\":", r.ok ? "true" : "false") + jstr(r.msg) + ",\"files\":[";
  for (size_t i = 0; i < files_.size(); i++) {
    auto &f = files_[i];
    o += (i ? ",{\"file\":" : "{\"file\":") + jstr(f.sfn) + ",\"name\":" + jstr(f.name) + fmtf(",\"size\":%u,\"meta\":%s,\"est\":%u,\"objects\":%d}", (unsigned)f.size, f.has_meta ? "true" : "false", (unsigned)f.est, f.objects);
  }
  return o + "]}";
}

void App::load_history() {
  std::string t; cJSON *a = nullptr;
  if (read_file(dir("history.json"), t)) a = cJSON_Parse(t.c_str());
  std::lock_guard<std::mutex> l(m_);
  for (cJSON *o = a ? a->child : nullptr; o; o = o->next)
    hist_.push_back({js(o, "name"), (time_t)jn(o, "at", 0), (uint32_t)jn(o, "secs", 0), jb(o, "ok", false), js(o, "why"), (float)jn(o, "grams", 0), (int)jn(o, "cancelled", 0), js(o, "file"), (uint32_t)jn(o, "size", 0)});
  cJSON_Delete(a);
  if (!read_file(dir("stats.json"), t)) return;
  if (cJSON *o = cJSON_Parse(t.c_str())) {
    stats_.jobs = (uint32_t)jn(o, "jobs", 0); stats_.ok = (uint32_t)jn(o, "ok", 0); stats_.secs = jn(o, "secs", 0); stats_.grams = jn(o, "grams", 0);
    stats_.svc_secs = jn(o, "svc_secs", 0); stats_.svc_at = (time_t)jn(o, "svc_at", 0);
    cJSON_Delete(o);
  }
}
std::string App::hist_item(const Hist &h) {
  return "{\"name\":" + jstr(h.name) + fmtf(",\"at\":%lld,\"secs\":%u,\"ok\":%s,\"grams\":%.2f,\"cancelled\":%d,\"size\":%u,\"file\":", (long long)h.at, (unsigned)h.secs, h.ok ? "true" : "false", h.grams, h.cancelled, (unsigned)h.size) + jstr(h.sfn) + ",\"why\":" + jstr(h.why) + "}";
}
std::string App::stats_json() { std::lock_guard<std::mutex> l(m_); return stats_str(stats_); }
std::string App::history_json() {
  std::lock_guard<std::mutex> l(m_);
  std::string o = "[";
  for (size_t i = 0; i < hist_.size(); i++) { o += (i ? "," : "") + hist_item(hist_[i]); }
  return o + "]";
}

std::string App::last_result() { std::lock_guard<std::mutex> l(m_); return hist_.empty() ? "還沒有紀錄" : hist_[0].ok ? "完成" : hist_[0].why.empty() ? "沒有印完" : hist_[0].why; }

// ---------------------------------------------------------------- 手機通知
std::string App::attention(const PState &s, bool &push) const {
  push = true;
  if (!s.connected) return "";
  if (s.halted) return "印表機已停機" + (s.error.empty() ? std::string() : "：" + s.error) + "。請把印表機關機再開機";
  if (s.panel_wait) return "印表機停下來等人處理（可能是換線或線材用完），請看印表機螢幕";
  if (s.fil != Fil::None && s.runout) return "線材用完了，列印已暫停，等你換線";
  if (s.plr && s.job == Job::Idle && !s.recover) return "斷電前的列印沒印完，等你決定要不要接著印";
  push = false;                                 // 自己按的換線，人就在旁邊
  if (s.fil == Fil::Heat || s.fil == Fil::Insert || s.fil == Fil::Ask) return "正在換線，等你完成下一步";
  return "";
}
void App::note_config(const Settings &s) {      // 需持有 m_，寫設定和換通知對象才會一致
  std::lock_guard<std::mutex> l(note_m_);
  const bool on = s.ntfy_on && !s.ntfy_topic.empty();
  if (on != note_to_.on || s.ntfy_server != note_to_.server || s.ntfy_topic != note_to_.topic) { notes_.clear(); note_gen_++; }
  note_to_ = {on, s.ntfy_server, s.ntfy_topic, s.name};
}
void App::notice(const std::string &title, const std::string &body, bool urgent) {      // 只排進佇列，不等網路
  std::lock_guard<std::mutex> l(note_m_);
  if (!note_to_.on) return;
  if (notes_.size() >= 8) {                      // 滿了先丟最舊的一般通知
    auto i = std::find_if(notes_.begin(), notes_.end(), [](const Notice &n) { return !n.urgent; });
    notes_.erase(i == notes_.end() ? notes_.begin() : i);
  }
  notes_.push_back({title, body, urgent, 0, 0});
}
Platform::Push App::send_notice(const NoteTo &to, const std::string &title, const std::string &body, bool urgent, std::string &err) {
  return plat.push(to.server, "{\"topic\":" + jstr(to.topic) + ",\"title\":" + jstr(to.name + "：" + title) + ",\"message\":" + jstr(body) + fmtf(",\"priority\":%d}", urgent ? 4 : 3), err);
}
void App::notify_tick() {
  Notice n; NoteTo to; uint32_t gen;
  {
    std::lock_guard<std::mutex> l(note_m_);
    const uint64_t now = plat.ms(); auto best = notes_.end();      // 時間到的裡面，緊急的先送；某一則在等重試不會擋住其他的
    for (auto i = notes_.begin(); i != notes_.end(); ++i) if (i->next <= now && (best == notes_.end() || (i->urgent && !best->urgent))) best = i;
    if (best == notes_.end()) return;
    n = *best; notes_.erase(best); to = note_to_; gen = note_gen_;
  }
  std::string err;
  if (send_notice(to, n.title, n.body, n.urgent, err) != Platform::Push::Retry || ++n.tries >= 20) return;
  n.next = plat.ms() + 30000;                    // 網路暫時不通：每 30 秒再試，約 10 分鐘後放棄
  std::lock_guard<std::mutex> l(note_m_);
  if (gen == note_gen_ && notes_.size() < 8) notes_.insert(notes_.begin(), n);
}
OpResult App::notify_test() {
  NoteTo to; { std::lock_guard<std::mutex> l(note_m_); to = note_to_; }
  std::string err;
  if (!to.on) return {false, "請先打開手機通知並儲存"};
  if (send_notice(to, "測試通知", "收到這則就表示設定好了", false, err) != Platform::Push::Ok) return {false, "通知沒有送出：" + err};
  return {true, "已送出測試通知，請看手機"};
}

} // namespace xlb
