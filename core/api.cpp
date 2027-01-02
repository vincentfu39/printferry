#include "api.h"
#include "cj.h"
#include "multipart.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>

namespace xlb {

static const char *COOKIE = "xlb_session";
static constexpr uint64_t SESSION_MS = 30ull * 86400 * 1000;

static Reply err(int st, const std::string &m) { Reply r; r.status = st; r.body = "{\"ok\":false,\"msg\":" + jstr(m) + "}"; return r; }
static Reply ok(const std::string &m = "") { Reply r; r.body = "{\"ok\":true,\"msg\":" + jstr(m) + "}"; return r; }
static Reply json(std::string b) { Reply r; r.body = std::move(b); return r; }
static Reply from(const OpResult &o) {
  Reply r = o.ok ? ok(o.msg) : err(409, o.msg);
  if (o.msg.find(UNSAVED) != std::string::npos) r.body.insert(r.body.size() - 1, ",\"unsaved\":true");
  return r;
}

using J = std::unique_ptr<cJSON, void (*)(cJSON *)>;
static J read_json(Req &r) {
  std::string b;
  if (r.length <= 0 || r.length > 24576) return J(nullptr, cJSON_Delete);
  char t[512];
  while ((int64_t)b.size() < r.length) { const int n = r.read(t, std::min<size_t>(sizeof t, r.length - b.size())); if (n <= 0) return J(nullptr, cJSON_Delete); b.append(t, n); }
  J j(cJSON_Parse(b.c_str()), cJSON_Delete);
  return j && cJSON_IsObject(j.get()) ? std::move(j) : J(nullptr, cJSON_Delete);
}
static bool gets(const cJSON *o, const char *k, std::string &out) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  if (!cJSON_IsString(v)) return false;
  out = v->valuestring; return true;
}

bool Api::is_urgent(const std::string &p) { return p == "/api/stop" || p == "/api/estop"; }

bool Api::is_slow(const std::string &m, const std::string &p) {
  if (is_urgent(p)) return false;
  if (m == "POST") return true;
  return p == "/api/tune" || p == "/api/mesh" || p == "/api/files" || p == "/api/wifi/scan" || p == "/api/meta" || p == "/api/thumb";
}

std::string Api::new_session() {
  const std::string t = app_.random_hex(24);
  std::lock_guard<std::mutex> l(m_);
  if (sess_.size() >= 8) sess_.erase(std::min_element(sess_.begin(), sess_.end(), [](const Session &a, const Session &b) { return a.last < b.last; }));
  sess_.push_back({t, app_.plat.ms()});
  return t;
}

static std::string cookie_token(Req &r) {
  const std::string c = r.header("Cookie"), k = std::string(COOKIE) + "=";
  size_t p = 0;
  while (p < c.size()) {
    size_t e = c.find(';', p); if (e == std::string::npos) e = c.size();
    const std::string x = trim(c.substr(p, e - p));
    if (x.compare(0, k.size(), k) == 0) return x.substr(k.size());
    p = e + 1;
  }
  return "";
}

bool Api::session_ok(Req &r) {
  const std::string t = cookie_token(r);
  if (t.empty()) return false;
  const uint64_t now = app_.plat.ms();
  std::lock_guard<std::mutex> l(m_);
  for (auto &s : sess_) if (now - s.last < SESSION_MS && const_eq(s.token, t)) { s.last = now; return true; }
  return false;
}
bool Api::key_ok(Req &r) {
  const Settings s = app_.settings();
  const std::string k = r.header("X-Api-Key");
  return !s.api_key.empty() && const_eq(k, s.api_key);
}
bool Api::throttled(const std::string &ip) {
  std::lock_guard<std::mutex> l(m_);
  for (auto &f : fails_) if (f.ip == ip) return f.n >= 5 && app_.plat.ms() < f.until;
  return false;
}
void Api::note_fail(const std::string &ip, bool good) {
  std::lock_guard<std::mutex> l(m_);
  auto it = std::find_if(fails_.begin(), fails_.end(), [&](const Fail &f) { return f.ip == ip; });
  if (good) { if (it != fails_.end()) fails_.erase(it); return; }
  if (it == fails_.end()) { if (fails_.size() >= 16) fails_.erase(fails_.begin()); fails_.push_back({ip, 0, 0}); it = fails_.end() - 1; }
  it->n++; it->until = app_.plat.ms() + 60000;
}

Reply Api::login(Req &r) {
  if (throttled(r.ip)) return err(429, "試太多次了，請一分鐘後再試");
  J j = read_json(r); std::string pw;
  if (!j || !gets(j.get(), "password", pw)) return err(400, "請輸入密碼");
  const bool good = app_.check_password(pw);
  note_fail(r.ip, good);
  if (!good) return err(401, "密碼不正確");
  Reply x = ok("已登入");
  x.cookie = std::string(COOKIE) + "=" + new_session() + "; Path=/; HttpOnly; SameSite=Strict; Max-Age=2592000";
  return x;
}

static std::string clean(const std::string &s, size_t max) { std::string o; for (unsigned char c : s) if (c >= 0x20 && c != 0x7F) o += c; return o.substr(0, max); }

Reply Api::setup(Req &r) {
  J j = read_json(r);
  std::lock_guard<std::mutex> io(app_.cfg_io); Settings s = app_.settings();
  if (s.configured()) return err(409, "已經設定過了，請重新整理網頁");      // 兩個人同時送出：只有先到的有效
  if (!j) return err(400, "資料格式不正確");
  std::string pw;
  gets(j.get(), "ssid", s.ssid); gets(j.get(), "wifi_pass", s.wifi_pass); gets(j.get(), "password", pw); gets(j.get(), "name", s.name); { std::string v; if (gets(j.get(), "lang", v) && v == "en") { s.lang = v; if (s.name == "3D 印表機") s.name = "3D printer"; } }
  s.name = clean(s.name, 48); if (s.name.empty()) s.name = "3D 印表機";
  if (s.ssid.empty() || s.ssid.size() > 32) return err(400, "請選擇 WiFi");
  if (!s.wifi_pass.empty() && (s.wifi_pass.size() < 8 || s.wifi_pass.size() > 63)) return err(400, "WiFi 密碼要 8 到 63 個字元");
  if (!app_.set_password(s, pw)) return err(400, "管理密碼要 8 到 64 個字元");
  if (s.api_key.empty()) s.api_key = app_.random_hex(16);
  if (!app_.save_settings(s, true)) return err(500, "設定存不進去");
  Reply x = json("{\"ok\":true,\"msg\":\"設定完成\",\"api_key\":" + jstr(s.api_key) + "}");
  if (!app_.flush_now()) x = json("{\"ok\":true,\"unsaved\":true,\"msg\":\"設定完成。有些列印紀錄沒有存成功\",\"api_key\":" + jstr(s.api_key) + "}");
  app_.plat.restart();
  return x;
}

Reply Api::settings_get() {
  const Settings s = app_.settings();
  return json("{\"name\":" + jstr(s.name) + fmtf(",\"rev\":%u", (unsigned)s.rev) + fmtf(",\"bed_x\":%d,\"bed_y\":%d,\"nozzle_max\":%d,\"bed_max\":%d,\"baud\":%d", s.bed_x, s.bed_y, s.nozzle_max, s.bed_max, s.baud) + ",\"ssid\":" + jstr(s.ssid) + ",\"api_key\":" + jstr(s.api_key) + ",\"mqtt_on\":" + (s.mqtt_on ? "true" : "false") +
    ",\"mqtt_host\":" + jstr(s.mqtt_host) + ",\"mqtt_port\":" + std::to_string(s.mqtt_port) + ",\"mqtt_user\":" + jstr(s.mqtt_user) + ",\"mqtt_has_pass\":" + (s.mqtt_pass.empty() ? "false" : "true") +
    ",\"camera\":" + jstr(s.camera) + ",\"ntfy_on\":" + (s.ntfy_on ? "true" : "false") + ",\"ntfy_server\":" + jstr(s.ntfy_server) + ",\"ntfy_topic\":" + jstr(s.ntfy_topic) +
    ",\"first_on\":" + (s.first_on ? "true" : "false") + ",\"photo_on\":" + (s.photo_on ? "true" : "false") + ",\"snap\":" + jstr(s.snap) + fmtf(",\"svc_oil\":%d,\"svc_belt\":%d,\"svc_nozzle\":%d,\"watts\":%d,\"kwh\":%.4g", s.svc_h[0], s.svc_h[1], s.svc_h[2], s.watts, s.kwh) + ",\"cur\":" + jstr(s.cur) +
    ",\"done_on\":" + (s.done_on ? "true" : "false") + ",\"fail_on\":" + (s.fail_on ? "true" : "false") + ",\"svc_on\":" + (s.svc_on ? "true" : "false") + ",\"host\":" + jstr(s.host) +
    ",\"off_on\":" + (s.off_on ? "true" : "false") + ",\"off_url\":" + jstr(s.off_url) + ",\"lang\":" + jstr(s.lang) + ",\"net\":" + app_.plat.net_json() + ",\"sys\":" + app_.plat.sys_json() + "}");
}

Reply Api::settings_post(Req &r) {
  J j = read_json(r);
  if (!j) return err(400, "資料格式不正確");
  std::lock_guard<std::mutex> io(app_.cfg_io);      // 兩個人同時存：排隊，後面的從前面存好的開始改
  Settings s = app_.settings(); std::string v; bool net = false;
  if (cJSON_GetObjectItemCaseSensitive(j.get(), "rev") && jn(j.get(), "rev", -1) != (double)s.rev) return err(409, "別的分頁剛改過設定，請重新打開這一頁再改");
  if (gets(j.get(), "name", v)) { v = clean(v, 48); if (v.empty()) return err(400, "請填名稱"); s.name = v; }
  if (gets(j.get(), "camera", v)) {
    v = clean(v, 200);
    if (!v.empty() && v.compare(0, 7, "http://") && v.compare(0, 8, "https://")) return err(400, "攝影機網址要以 http:// 或 https:// 開頭");
    s.camera = v;
  }
  const struct { const char *k; int *to, lo, hi; bool zero; const char *msg; } nums[] = {
    {"bed_x", &s.bed_x, 50, 1000, true, "床面寬度要在 50 到 1000 mm，或填 0 自動"}, {"bed_y", &s.bed_y, 50, 1000, true, "床面深度要在 50 到 1000 mm，或填 0 自動"},
    {"nozzle_max", &s.nozzle_max, 180, 320, false, "噴頭上限要在 180 到 320°C"}, {"bed_max", &s.bed_max, 40, 150, true, "熱床上限要在 40 到 150°C，沒有熱床填 0"}, {"baud", &s.baud, 9600, 2000000, false, "鮑率不正確"},
    {"svc_oil", &s.svc_h[0], 1, 10000, true, "保養間隔要在 1 到 10000 小時，或填 0 不提醒"}, {"svc_belt", &s.svc_h[1], 1, 10000, true, "保養間隔要在 1 到 10000 小時，或填 0 不提醒"}, {"svc_nozzle", &s.svc_h[2], 1, 10000, true, "保養間隔要在 1 到 10000 小時，或填 0 不提醒"},
    {"watts", &s.watts, 1, 5000, true, "耗電量要在 1 到 5000 W，或填 0 不計算"}};
  for (auto &n : nums) if (const cJSON *p = cJSON_GetObjectItemCaseSensitive(j.get(), n.k)) {
    if (!cJSON_IsNumber(p) || p->valuedouble != p->valueint || !((n.zero && !p->valueint) || (p->valueint >= n.lo && p->valueint <= n.hi))) return err(400, n.msg);
    *n.to = p->valueint;
  }
  if (const cJSON *p = cJSON_GetObjectItemCaseSensitive(j.get(), "kwh")) { if (!cJSON_IsNumber(p) || !(p->valuedouble >= 0 && p->valuedouble <= 100000)) return err(400, "電價不正確"); s.kwh = p->valuedouble; }
  if (gets(j.get(), "cur", v)) { v = clean(v, 64); if (v.size() > 12) return err(400, "錢的符號太長"); s.cur = v; }
  if (gets(j.get(), "snap", v)) {
    v = clean(v, 200);
    if (!v.empty() && v.compare(0, 7, "http://") && v.compare(0, 8, "https://")) return err(400, "攝影機網址要以 http:// 或 https:// 開頭");
    s.snap = v;
  }
  if (const cJSON *p = cJSON_GetObjectItemCaseSensitive(j.get(), "first_on")) s.first_on = cJSON_IsTrue(p);
  if (const cJSON *p = cJSON_GetObjectItemCaseSensitive(j.get(), "photo_on")) s.photo_on = cJSON_IsTrue(p);
  s.done_on = jb(j.get(), "done_on", s.done_on); s.fail_on = jb(j.get(), "fail_on", s.fail_on); s.svc_on = jb(j.get(), "svc_on", s.svc_on);
  if (gets(j.get(), "host", v)) { v = lower(trim(v)); if (!valid_host(v)) return err(400, "網址名稱只能用英文字母、數字和 -，最多 32 個字"); s.host = v; }
  if (s.photo_on && s.snap.empty()) return err(400, "請先填拍照用的網址");
  const std::string mq = s.mqtt_host + '\n' + s.mqtt_user;
  if (gets(j.get(), "mqtt_host", v)) s.mqtt_host = clean(v, 64);
  if (gets(j.get(), "mqtt_user", v)) s.mqtt_user = clean(v, 64);
  if (mq != s.mqtt_host + '\n' + s.mqtt_user) s.mqtt_pass.clear();      // 舊的密碼不能送到另一台伺服器
  if (gets(j.get(), "mqtt_pass", v) && !v.empty()) s.mqtt_pass = clean(v, 128);
  if (const cJSON *p = cJSON_GetObjectItemCaseSensitive(j.get(), "mqtt_port")) { if (!cJSON_IsNumber(p) || p->valueint < 1 || p->valueint > 65535) return err(400, "MQTT 連接埠不正確"); s.mqtt_port = p->valueint; }
  if (const cJSON *p = cJSON_GetObjectItemCaseSensitive(j.get(), "mqtt_on")) s.mqtt_on = cJSON_IsTrue(p);
  if (s.mqtt_on && s.mqtt_host.empty()) return err(400, "請填 Home Assistant 的位址");
  if (gets(j.get(), "ntfy_server", v)) {
    v = clean(v, 120); while (!v.empty() && v.back() == '/') v.pop_back();
    if (v.compare(0, 7, "http://") && v.compare(0, 8, "https://")) return err(400, "通知伺服器要以 http:// 或 https:// 開頭");
    s.ntfy_server = v;
  }
  if (gets(j.get(), "ntfy_topic", v)) {
    if (v.size() > 64 || std::any_of(v.begin(), v.end(), [](unsigned char c) { return !isalnum(c) && c != '-' && c != '_'; })) return err(400, "通知主題只能用英文字母、數字、- 和 _，最多 64 個字");
    s.ntfy_topic = v;
  }
  if (const cJSON *p = cJSON_GetObjectItemCaseSensitive(j.get(), "ntfy_on")) s.ntfy_on = cJSON_IsTrue(p);
  if (s.ntfy_on && s.ntfy_topic.empty()) s.ntfy_topic = "ferry-" + app_.random_hex(8);      // 知道主題的人就看得到通知，所以用猜不到的
  if (gets(j.get(), "off_url", v)) {
    v = clean(v, 200);
    if (!v.empty() && v.compare(0, 7, "http://") && v.compare(0, 8, "https://")) return err(400, "插座的網址要以 http:// 或 https:// 開頭");
    s.off_url = v;
  }
  if (const cJSON *p = cJSON_GetObjectItemCaseSensitive(j.get(), "off_on")) s.off_on = cJSON_IsTrue(p);
  if (s.off_on && s.off_url.empty()) return err(400, "請先填插座的網址");
  if (gets(j.get(), "lang", v)) { if (v != "zh" && v != "en") return err(400, "資料格式不正確"); s.lang = v; }
  std::string cur;
  const bool sensitive = cJSON_GetObjectItemCaseSensitive(j.get(), "new_password") || cJSON_GetObjectItemCaseSensitive(j.get(), "ssid");
  if (sensitive) {
    if (throttled(r.ip)) return err(429, "試太多次了，請一分鐘後再試");
    const bool good = gets(j.get(), "password", cur) && app_.check_password(cur);
    note_fail(r.ip, good);
    if (!good) return err(403, "目前的管理密碼不正確");
  }
  bool pw_changed = false;
  if (gets(j.get(), "new_password", v)) { if (!app_.set_password(s, v)) return err(400, "新密碼要 8 到 64 個字元"); pw_changed = true; }
  if (gets(j.get(), "ssid", v)) {
    if (v.empty() || v.size() > 32) return err(400, "請選擇 WiFi");
    std::string wp; gets(j.get(), "wifi_pass", wp);
    if (!wp.empty() && (wp.size() < 8 || wp.size() > 63)) return err(400, "WiFi 密碼要 8 到 63 個字元");
    s.ssid = v; s.wifi_pass = wp; net = true;
  }
  if (const cJSON *p = cJSON_GetObjectItemCaseSensitive(j.get(), "new_api_key")) if (cJSON_IsTrue(p)) s.api_key = app_.random_hex(16);
  if (app_.uploading() && s.baud != app_.settings().baud) return err(409, "正在傳檔，稍後再換鮑率");
  if (net && app_.uploading()) return err(409, "正在傳檔，稍後再換 WiFi");
  struct Turn { App &a; bool on = false; ~Turn() { if (on) a.turn_end(); } } turn{app_};      // 換鮑率時不能剛好開始傳檔
  if (s.baud != app_.settings().baud) { std::string why; if (!(turn.on = app_.turn_begin(why))) return err(409, why); }
  if (!app_.save_settings(s, net)) return err(500, "設定存不進去");
  if (pw_changed) {                       // 其他裝置全部登出，只留目前這一個
    const std::string t = cookie_token(r);
    std::lock_guard<std::mutex> l(m_);
    sess_.erase(std::remove_if(sess_.begin(), sess_.end(), [&](const Session &x) { return x.token != t; }), sess_.end());
  }
  Reply x = ok(net ? "已儲存，正在切換 WiFi" : "已儲存"); x.body.insert(x.body.size() - 1, fmtf(",\"rev\":%u", (unsigned)app_.settings().rev)); return x;
}

static constexpr size_t RX = 8192;

// 不管怎麼離開（斷線、錯誤、記憶體不足），都會把 SD 卡還給印表機
struct UpGuard { App &a; bool on; ~UpGuard() { if (on) a.upload_abort(); } };

Reply Api::upload_raw(Req &r) {
  if (r.length <= 0) return err(400, "檔案是空的");
  Reply e;
  std::unique_ptr<char[]> t(new char[RX]);         // 先拿到記憶體，再占用印表機
  const OpResult b = app_.upload_begin(query_param(r.query, "name"), r.length);
  if (!b.ok) { e = err(409, b.msg); e.close = true; return e; }
  UpGuard up{app_, true};
  int64_t left = r.length;
  while (left > 0) {
    const int n = r.read(t.get(), std::min<int64_t>(RX, left));
    if (n <= 0) { e = err(400, "傳輸中斷，已取消"); e.close = true; return e; }
    if (!app_.upload_write(t.get(), n)) { e = err(507, app_.upload_why()); e.close = true; return e; }
    left -= n;
  }
  std::string sfn; uint32_t size = 0; const bool print = query_param(r.query, "print") == "1";
  up.on = false;                                   // 之後由 upload_finish 自己收尾；中間不可以有會失敗的動作
  const OpResult f = app_.upload_finish(print, &sfn, &size);
  if (!f.ok) return err(409, f.msg);
  return json("{\"ok\":true,\"msg\":" + jstr(f.msg) + ",\"file\":" + jstr(sfn) + fmtf(",\"size\":%u}", (unsigned)size));
}

Reply Api::upload_octo(Req &r) {
  Multipart mp(r.header("Content-Type"));
  Reply e;
  if (!mp.valid() || r.length <= 0) { e = err(400, "上傳格式不正確"); e.close = true; return e; }
  bool begun = false, got = false; std::string why, name;
  std::unique_ptr<char[]> t(new char[RX]);
  UpGuard up{app_, false};
  mp.on_file_begin = [&](const std::string &field, const std::string &fn) {
    if (field != "file" || begun) return true;
    const OpResult b = app_.upload_begin(fn, r.length);
    if (!b.ok) { why = b.msg; return false; }
    begun = up.on = true; name = b.msg; return true;     // 先開啟保護，再配置記憶體
  };
  mp.on_file_data = [&](const char *d, size_t n) {
    if (!begun || got) return true;
    if (!app_.upload_write(d, n)) { why = app_.upload_why(); return false; }
    return true;
  };
  mp.on_file_end = [&]() { if (begun) got = true; return true; };
  int64_t left = r.length; bool good = true;
  while (left > 0) {
    const int n = r.read(t.get(), std::min<int64_t>(RX, left));
    if (n <= 0) { why = "傳輸中斷，已取消"; good = false; break; }
    if (!mp.feed(t.get(), n)) { good = false; break; }
    left -= n;
  }
  if (!good || !mp.done() || !got) {
    e = err(409, why.empty() ? "上傳內容不完整" : why); e.close = true; return e;
  }
  const auto pf = mp.fields.find("print"); const bool print = pf != mp.fields.end() && pf->second == "true";
  up.on = false;
  const OpResult f = app_.upload_finish(print);
  if (!f.ok) return err(409, f.msg);
  Reply x = json("{\"done\":true,\"message\":" + jstr(f.msg) + ",\"files\":{\"local\":{\"name\":" + jstr(name) + ",\"path\":" + jstr(name) + ",\"origin\":\"local\"}}}");
  x.status = 201;
  return x;
}

Reply Api::ota(Req &r) {
  std::string why, e;
  const PState s = app_.pr.state();
  Reply x;
  auto fail = [&](int st, const std::string &m) { x = err(st, m); x.close = true; return x; };
  if (s.job == Job::Printing || s.job == Job::Paused) return fail(409, "列印中不能更新");
  if (r.length < 100 * 1024 || r.length > 6 * 1024 * 1024) return fail(400, "這不是 PrintFerry 的更新檔");
  std::unique_ptr<char[]> t(new char[4096]);
  if (!app_.maint_begin(why)) return fail(409, why);
  struct M { App &a; bool on = true; ~M() { if (on) a.maint_end(); } } maint{app_};      // 成功的話一直鎖到重開
  if (!app_.plat.ota_begin(e)) return fail(409, e);
  int64_t left = r.length;
  while (left > 0) {
    int n = 0;                                    // 收滿一塊再寫：第一塊要含完整檔頭才能驗證
    const int want = (int)std::min<int64_t>(4096, left);
    while (n < want) { const int k = r.read(t.get() + n, want - n); if (k <= 0) { n = -1; break; } n += k; }
    if (n <= 0 || !app_.plat.ota_write(t.get(), n, e)) { std::string z; app_.plat.ota_end(false, z); return fail(400, n <= 0 ? "傳輸中斷，沒有更新" : e); }
    left -= n;
  }
  if (!app_.plat.ota_end(true, e)) return fail(400, e);
  maint.on = false;
  const bool saved = app_.flush_now(); app_.plat.restart();        // 新版已經就緒，一定要重開
  return ok(std::string("更新完成，正在重新啟動") + (saved ? "" : "。有些列印紀錄沒有存成功"));
}

// OrcaSlicer 與其他工具會讀的 OctoPrint 格式
Reply Api::octo(Req &r) {
  if (r.path == "/api/version") return json("{\"api\":\"0.1\",\"server\":\"1.9.0\",\"text\":\"OctoPrint (PrintFerry)\"}");
  const PState s = app_.pr.state(); const JobInfo j = app_.job();
  const bool bad = s.halted || s.panic, up = s.ready && !bad, pr = !bad && s.job == Job::Printing, pa = !bad && s.job == Job::Paused;
  std::string why; const char *text = !s.connected ? "Offline" : bad ? "Error" : pr ? "Printing" : pa ? "Paused" : "Operational";
  if (r.path == "/api/printer")
    return json(fmtf("{\"temperature\":{\"tool0\":{\"actual\":%.1f,\"target\":%.0f},\"bed\":{\"actual\":%.1f,\"target\":%.0f}},\"state\":{\"text\":\"%s\",\"flags\":{\"operational\":%s,\"printing\":%s,\"paused\":%s,\"ready\":%s,\"error\":%s}}}",
      s.nozzle, s.nozzle_set, s.bed, s.bed_set, text, up ? "true" : "false", pr ? "true" : "false", pa ? "true" : "false", up && !pr && !pa && app_.idle_ready(why) ? "true" : "false", bad ? "true" : "false"));
  const int rem = j.active ? app_.job_remaining_min(j, s) : -1;
  return json("{\"job\":{\"file\":{\"name\":" + (j.active ? jstr(j.name) : std::string("null")) + fmtf(",\"size\":%u}},\"progress\":{\"completion\":%.2f,\"printTime\":%u,\"printTimeLeft\":%s},\"state\":\"%s\",\"printferry\":{\"state\":\"%s\",\"job\":%u,\"mode\":\"%s\",\"layer\":%d,\"layers\":%d}}",
    (unsigned)s.size, s.size ? 100.0 * s.pos / s.size : 0.0, j.active ? (unsigned)((app_.plat.ms() - j.started_ms) / 1000) : 0u, rem < 0 ? "null" : std::to_string(rem * 60).c_str(), text,
    s.job == Job::Idle ? "idle" : pr ? "printing" : pa ? "paused" : "unknown", j.active ? (unsigned)j.id : 0u, s.link == Link::Std ? "standard" : "enhanced", j.active ? app_.job_layer(j, s) + 1 : 0, j.active && j.meta ? (int)j.meta->layers.size() : 0));      // printferry：給縮時攝影用
}

Reply Api::handle(Req &r) {
  const std::string &p = r.path; const bool post = r.method == "POST";
  if (!post && r.method != "GET") return err(405, "不支援的方法");
  const bool conf = app_.settings().configured();

  if (p == "/api/hello") {
    const Settings s = app_.settings();
    return json("{\"configured\":" + std::string(conf ? "true" : "false") + ",\"login\":" + (conf && session_ok(r) ? "true" : "false") + ",\"name\":" + jstr(s.name) + "}");
  }
  if (!conf) {
    if (p == "/api/setup" || p == "/api/wifi/scan") {
      if (!app_.plat.in_setup_ap()) return err(403, "請連到設定用的 WiFi 熱點");
      if (post && r.header("X-XLB") != "1") return err(403, "請從網頁操作");
      return p == "/api/setup" && post ? setup(r) : json(app_.plat.scan_json());
    }
    return err(403, "請先完成第一次設定");
  }

  const bool octo_get = !post && (p == "/api/version" || p == "/api/printer" || p == "/api/job");
  const bool octo_up = post && (p == "/api/files/local" || p == "/api/files/sdcard");
  if (octo_get || octo_up) {
    Reply e;
    if (!key_ok(r) && !(session_ok(r) && (!post || r.header("X-XLB") == "1"))) { e = err(403, "API 金鑰不正確"); e.close = post; return e; }
    return octo_up ? upload_octo(r) : octo(r);
  }

  if (post && r.header("X-XLB") != "1") { Reply e = err(403, "請從網頁操作"); e.close = true; return e; }
  if (p == "/api/setup") return err(403, "已經設定過了；忘記密碼請按住板子上的 BOOT 鍵 8 秒重設");
  if (p == "/api/login" && post) return login(r);
  if (!session_ok(r)) { Reply e = err(401, "請先登入"); e.close = post; return e; }

  if (post) {
    if (p == "/api/logout") {
      const std::string t = cookie_token(r);
      { std::lock_guard<std::mutex> l(m_); sess_.erase(std::remove_if(sess_.begin(), sess_.end(), [&](const Session &x) { return x.token == t; }), sess_.end()); }
      Reply x = ok("已登出"); x.cookie = std::string(COOKIE) + "=; Path=/; Max-Age=0"; return x;
    }
    if (p == "/api/stop") return from(app_.stop(strtoul(query_param(r.query, "job").c_str(), nullptr, 10)));
    if (p == "/api/estop") return from(app_.emergency());
    if (p == "/api/upload") return upload_raw(r);
    if (p == "/api/cmd") {
      J j = read_json(r); std::string op;
      if (!j || !gets(j.get(), "op", op)) return err(400, "資料格式不正確");
      return from(app_.control(op, j.get()));
    }
    if (p == "/api/settings") return settings_post(r);
    if (p == "/api/notify/test") return from(app_.notify_test());
    if (p == "/api/ota") return ota(r);
    if (p == "/api/restart") { std::string why; if (!app_.maint_begin(why)) return err(409, why); if (!app_.flush_now() && query_param(r.query, "force") != "1") { app_.maint_end(); Reply x = json("{\"ok\":false,\"unsaved\":true,\"msg\":\"有紀錄還沒存進板子，現在重開會遺失\"}"); x.status = 409; return x; } app_.plat.restart(); return ok("正在重新啟動"); }
    return err(404, "沒有這個功能");
  }
  if (p == "/api/state") return json(app_.state_json());
  if (p == "/api/job/meta") return json(app_.job_meta_json());
  if (p == "/api/temps") return json(app_.temps_json());
  if (p == "/api/history") return json(app_.history_json());
  if (p == "/api/stats") return json(app_.stats_json());
  if (p == "/api/spools") return json(app_.spools_json());
  if (p == "/api/queue") return json(app_.queue_json());
  if (p == "/api/custom") return json(app_.custom_json());
  if (p == "/api/settings") return settings_get();
  if (p == "/api/tune") { OpResult o; const std::string t = app_.tune_json(o); return o.ok ? json(t) : err(409, o.msg); }
  if (p == "/api/mesh") { OpResult o; const std::string t = app_.mesh_json(o); return o.ok ? json(t) : err(409, o.msg); }
  if (p == "/api/wifi/scan") return json(app_.plat.scan_json());
  if (p == "/api/files") { OpResult o; return json(app_.files_json(query_param(r.query, "refresh") == "1", o)); }
  if (p == "/api/log") {
    const uint32_t since = strtoul(query_param(r.query, "since").c_str(), nullptr, 10);
    std::string o = "["; bool first = true;
    for (auto &l : app_.pr.log_since(since, 120)) { o += (first ? "" : ",") + fmtf("{\"n\":%u,\"d\":\"%c\",\"t\":", (unsigned)l.seq, l.dir) + jstr(l.text) + "}"; first = false; }
    return json(o + "]");
  }
  if (p == "/api/meta" || p == "/api/thumb") {
    const auto m = app_.meta_for(query_param(r.query, "file"), strtoul(query_param(r.query, "size").c_str(), nullptr, 10));
    if (!m) return err(404, "沒有這個檔案的資料");
    if (p == "/api/meta") return json(app_.meta_json(*m, false));
    if (m->thumb.empty()) return err(404, "沒有縮圖");
    Reply x; x.type = "image/png"; x.body.assign((const char *)m->thumb.data(), m->thumb.size()); return x;
  }
  return err(404, "沒有這個功能");
}

} // namespace xlb
