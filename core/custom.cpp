// 自訂按鈕、自訂材料、床面高低圖。前兩個存在這塊板子的 custom.json。
#include "app.h"
#include "cj.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace xlb {

static constexpr size_t MAX_MACROS = 12, MAX_LINES = 12, MAX_MATS = 12;

static std::string clip(const std::string &s, size_t max) {      // 去掉控制字元，並且不切斷中文字
  std::string o; for (unsigned char c : s) if (c >= 0x20 && c != 0x7F) o += (char)c;
  o = trim(o);
  if (o.size() > max) { while (max && ((unsigned char)o[max] & 0xC0) == 0x80) max--; o.resize(max); }
  return trim(o);
}

// ---------------------------------------------------------------- 可以送哪些指令（指令視窗和自訂按鈕共用）
bool gcode_tidy(std::string &l, std::string &why) {
  if (l.find('\n') != std::string::npos || l.find('\r') != std::string::npos) { why = "一次只能送一行"; return false; }
  const size_t c = l.find(';'); if (c != std::string::npos) l.resize(c);
  l = trim(l);
  if (l.empty()) { why = "請輸入 G-code"; return false; }
  if (l[0] >= 'a' && l[0] <= 'z') l[0] -= 32;
  if (l.size() > 200) { why = "指令太長"; return false; }
  for (unsigned char ch : l) if (ch < 0x20 || ch == 0x7F) { why = "指令含有無法使用的字元"; return false; }
  if (!strchr("GMT", l[0]) || l.size() < 2 || !isdigit((unsigned char)l[1])) { why = "指令要以 G、M 或 T 加數字開頭"; return false; }
  // 統一成「M104 S200」：指令和參數之間一定有空格，後面的檢查才不會漏掉「M221S0」這種寫法
  size_t d = 1; while (d < l.size() && l[d] == '0' && d + 1 < l.size() && isdigit((unsigned char)l[d + 1])) l.erase(d, 1);
  while (d < l.size() && isdigit((unsigned char)l[d])) d++;
  if (d > 5) { why = "沒有這個指令"; return false; }
  if (d + 1 < l.size() && l[d] == '.' && isdigit((unsigned char)l[d + 1])) for (d++; d < l.size() && isdigit((unsigned char)l[d]);) d++;
  if (d < l.size()) l = l.substr(0, d) + " " + trim(l.substr(d));
  // Marlin 不認得小寫的參數：「G28 x y」會變成全部歸零，連 Z 也一起。要顯示的文字才保持原樣
  const int code = atoi(l.c_str() + 1); if (l[0] != 'M' || (code != 117 && code != 118)) for (char &ch : l) if (ch >= 'a' && ch <= 'z') ch -= 32;
  if (l[0] == 'M' && code == 117) { for (char &ch : l) ch = ch == '\\' ? '/' : ch == '(' ? '[' : ch == ')' ? ']' : ch; plain_words(l); }      // 一般 Marlin 會刪掉這些字元，檢查碼就對不上
  if (l.size() > 65) { why = "指令太長"; return false; }      // 整理完才算長度：存起來的內容，下次讀回來也要通過
  return true;
}
static bool in(int code, std::initializer_list<int> v) { return std::find(v.begin(), v.end(), code) != v.end(); }
const char *gcode_reserved(const std::string &l) {
  const int code = atoi(l.c_str() + 1);
  // G26 會自己加熱；G53 後面還能再接一個指令
  if (l[0] != 'M') return l[0] == 'G' && (code == 26 || code == 53) ? "這個指令不能從這裡使用" : nullptr;
  if (code == 145 || (code >= 810 && code <= 819)) return "這個指令不能從這裡使用";      // 改預設溫度、執行印表機裡存的指令
  if (code == 851 && l != "M851") return "Z 偏移請用「校正」頁的紙片校正，會一起重新調平";
  if (code == 486) return "請在床面圖上點選零件";
  if (in(code, {0, 1, 16, 20, 21, 22, 23, 24, 25, 26, 28, 29, 30, 32, 33, 108, 112, 125, 155, 110, 118, 303, 410, 524, 600, 701, 702, 876, 928, 997, 999, 1000, 1001, 7992, 7993, 7994, 7995, 7996, 7997, 7998, 7999})) return "這個指令由系統管理，請使用畫面上的按鈕";
  return nullptr;
}
// 「M104 S200」這種只有一個參數的：前面的部分和 key 一樣，後面整個是一個數字
static bool one(const std::string &l, char key, double &v) {
  const size_t p = l.find(' '); if (p == std::string::npos) return false;
  const size_t q = l.find_first_not_of(' ', p); if (q == std::string::npos || l[q] != key || q + 1 >= l.size()) return false;
  size_t dot = 0, num = 0; for (size_t i = q + 1; i < l.size(); i++) { if (l[i] == '.' && !dot++) continue; if (!isdigit((unsigned char)l[i])) return false; num++; }
  if (!num) return false;
  v = atof(l.c_str() + q + 1); return true;
}
// 每一行自己就要是安全的：板子可能剛好在這一行之後斷線，後面用來改回來的就送不到了。G4 會讓噴頭停在零件上，所以列印中不能用
bool gcode_live(const std::string &l) {
  const int code = atoi(l.c_str() + 1); const bool bare = l.find(' ') == std::string::npos; double v;
  if (l[0] != 'M') return false;
  if (in(code, {31, 105, 106, 107, 115, 117, 119, 503})) return true;
  if (code == 114) return bare;
  if (code == 104 || code == 140) return one(l, 'S', v);
  if (code == 220) return bare || (one(l, 'S', v) && v >= 10 && v <= 300);
  if (code == 221) return bare || (one(l, 'S', v) && v >= 50 && v <= 150);
  return code == 900 && (bare || (one(l, 'K', v) && v <= 2));
}
// 加熱指令只收「S 或 R 加一個數字」：別的寫法（預設組合、兩個目標）印表機的解讀不一定和這裡一樣
static bool heats(const std::string &l) { return l[0] == 'M' && in(atoi(l.c_str() + 1), {104, 109, 140, 141, 190, 191}); }
bool gcode_heat_ok(const std::string &l, const Settings &lim, bool live, std::string &why) {
  if (!heats(l)) return true;
  const int code = atoi(l.c_str() + 1); const bool noz = code < 140; double v = 0;
  if (code == 141 || code == 191 || !(one(l, 'S', v) || ((code == 109 || code == 190) && one(l, 'R', v)))) { why = "加熱指令只能寫成 " + l.substr(0, l.find(' ')) + " S 加溫度"; return false; }
  if (v > (noz ? lim.nozzle_max : lim.bed_max)) { why = fmtf(noz ? "噴頭最高 %d°C（可以在「設定」改）" : "熱床最高 %d°C（可以在「設定」改）", noz ? lim.nozzle_max : lim.bed_max); return false; }
  if (live && noz && v < 170) { why = "列印中噴頭不能低於 170°C"; return false; }
  return true;
}

// ---------------------------------------------------------------- 存取
std::string App::custom_str(const Custom &c) {
  std::string o = "\"macros\":[";
  for (size_t i = 0; i < c.macros.size(); i++) {
    std::string t; for (auto &l : c.macros[i].lines) t += (t.empty() ? "" : "\n") + l;
    o += (i ? ",{\"name\":" : "{\"name\":") + jstr(c.macros[i].name) + ",\"text\":" + jstr(t) + "}";
  }
  o += "],\"mats\":[";
  for (size_t i = 0; i < c.mats.size(); i++) o += (i ? ",{\"name\":" : "{\"name\":") + jstr(c.mats[i].name) + fmtf(",\"nozzle\":%d,\"bed\":%d,\"fan\":%d}", c.mats[i].nozzle, c.mats[i].bed, c.mats[i].fan);
  return o + "]";
}
std::string App::custom_json() {
  std::lock_guard<std::mutex> l(m_);
  return fmtf("{\"rev\":%u,\"ready\":%s,", (unsigned)custom_rev_, unread(CUSTOM) ? "false" : "true") + custom_str(custom_) + "}";
}
// 溫度只檢查合不合理；上限以後可能改低，所以真正加熱時才照當時的上限檢查
bool App::custom_parse(const cJSON *o, Custom &c, std::string &why) {
  Settings lim; lim.nozzle_max = 320; lim.bed_max = 150;
  const cJSON *M = cJSON_GetObjectItemCaseSensitive(o, "macros"), *T = cJSON_GetObjectItemCaseSensitive(o, "mats");
  why = "資料格式不正確"; if (!cJSON_IsArray(M) || !cJSON_IsArray(T)) return false;
  if (cJSON_GetArraySize(M) > (int)MAX_MACROS) { why = "自訂按鈕最多 12 個"; return false; }
  if (cJSON_GetArraySize(T) > (int)MAX_MATS) { why = "材料最多 12 種"; return false; }
  for (const cJSON *e = M->child; e; e = e->next) {
    Macro m; m.name = clip(js(e, "name"), 40); if (m.name.empty()) { why = "請填按鈕的名稱"; return false; }
    const std::string t = js(e, "text");
    for (size_t p = 0; p <= t.size();) {
      size_t q = t.find('\n', p); if (q == std::string::npos) q = t.size();
      std::string l = trim(t.substr(p, q - p)); p = q + 1;
      if (l.empty() || l[0] == ';') continue;
      if (!gcode_tidy(l, why)) { why = "「" + m.name + "」有一行不能用：" + why; return false; }
      if (const char *w = gcode_reserved(l)) { why = "「" + m.name + "」不能放 " + l.substr(0, l.find(' ')) + "：" + w; return false; }
      Settings wide; wide.nozzle_max = 320; wide.bed_max = 150; std::string bad;
      if (!gcode_heat_ok(l, wide, false, bad)) { why = "「" + m.name + "」有一行不能用：" + bad; return false; }
      m.lines.push_back(l);
    }
    if (m.lines.empty()) { why = "「" + m.name + "」還沒有指令"; return false; }
    if (m.lines.size() > MAX_LINES) { why = "「" + m.name + "」最多 12 行指令"; return false; }
    c.macros.push_back(std::move(m));
  }
  for (const cJSON *e = T->child; e; e = e->next) {
    Mat m; m.name = clip(js(e, "name"), 16); const double n = jn(e, "nozzle", -1), b = jn(e, "bed", -1), f = jn(e, "fan", -1);
    if (m.name.empty()) { why = "請填材料的名稱"; return false; }
    for (auto &x : c.mats) if (x.name == m.name) { why = "材料的名稱重複了：" + m.name; return false; }
    if (!(n >= 150 && n <= lim.nozzle_max)) { why = fmtf("噴頭溫度要在 150 到 %d°C", lim.nozzle_max); return false; }
    if (!(b >= 0 && b <= lim.bed_max)) { why = fmtf("熱床溫度要在 0 到 %d°C", lim.bed_max); return false; }
    if (!(f >= 0 && f <= 100)) { why = "風扇範圍是 0–100%"; return false; }
    m.nozzle = (int)n; m.bed = (int)b; m.fan = (int)f; c.mats.push_back(m);
  }
  return true;
}
void App::load_custom(const cJSON *o) {          // 需持有 m_。內容已經檢查過
  std::string why; Custom c; if (o && custom_parse(o, c, why)) custom_ = c;
  custom_rev_++;
}
OpResult App::custom_save(const cJSON *b) {      // 整份一起存。rev：畫面上看到的那一版，別的分頁先改過就不蓋掉
  std::string why; Custom c;
  if (!custom_parse(b, c, why)) return {false, why};
  std::lock_guard<std::mutex> io(io_m_); std::string t;
  {
    std::lock_guard<std::mutex> l(m_);
    if (unread(CUSTOM)) return {false, "板子一時讀不到之前的紀錄，請稍後再試"};
    if (jn(b, "rev", -1) != (double)custom_rev_) return {false, "別的分頁剛改過，請重新打開這一頁再改"};
  }
  if (!write_file_atomic(dir("custom.json"), "{" + custom_str(c) + "}")) return {false, "設定存不進去"};
  std::lock_guard<std::mutex> l(m_); custom_ = c; custom_rev_++;
  return {true, "已儲存"};
}

// ---------------------------------------------------------------- 執行自訂按鈕
// 一行做完才送下一行；中間有一行沒成功就停下來，後面的不送
OpResult App::macro_run(const cJSON *b, uint32_t job) {
  Macro m;
  {
    std::lock_guard<std::mutex> l(m_); const double i = jn(b, "i", -1);
    if (jn(b, "rev", -1) != (double)custom_rev_ || i < 0 || i >= custom_.macros.size() || i != std::floor(i)) return {false, "這個按鈕已經改過，請看最新的畫面"};
    m = custom_.macros[(size_t)i];
  }
  const PState s = pr.state();
  if (up_.active) return {false, "正在傳檔，請稍後"};
  if (s.fil != Fil::None || s.pid.st == PidRun::Running || bed_mode_) return {false, "請先完成正在進行的換線或校正"};
  const bool live = s.job == Job::Printing || s.job == Job::Paused;
  std::unique_lock<std::mutex> turn; std::string why;
  if (live) { for (auto &l : m.lines) if (!gcode_live(l)) return {false, "列印中不能用這個按鈕，因為裡面有 " + l.substr(0, l.find(' '))}; }
  else { if (!enter(why)) return {false, why}; turn = std::unique_lock<std::mutex>(flow_, std::adopt_lock); why.clear(); }
  // 先檢查溫度：全部都可以才開始，不會做到一半才停
  const Settings lim = settings(); bool hot = false;
  for (auto &l : m.lines) { if (!gcode_heat_ok(l, lim, live, why)) return {false, why}; hot |= heats(l); }
  // 剛開始列印時進度還是 0，狀態不會馬上換，所以直接看這一次的回答
  // 只要回答裡有任何一行說正在印，就不算閒置（自動回報可能和回答混在一起）
  auto calm = [&] { const CmdResult q = pr.cmd("M27", 15000); return q.ok() && q.has("Not SD printing") && !q.has("SD printing byte") && !q.has("SD printing paused") && pr.state().job == Job::Idle; };
  bool rel = false, rate = false; const uint64_t t0 = plat.ms(); size_t n = 0; CmdResult r; r.status = CmdStatus::Ok;
  for (; n < m.lines.size(); n++) {
    const std::string &l = m.lines[n]; const int code = atoi(l.c_str() + 1);
    if (plat.ms() - t0 > 600000) { why = "已經超過 10 分鐘"; break; }
    // 一般的 Marlin 不會自己拒絕：有人剛從螢幕開始列印的話，要重新問過才知道
    if (!live && s.link == Link::Std && !calm()) { why = "沒辦法確認印表機是閒置的"; break; }
    if ((l[0] == 'G' && code == 91) || (l[0] == 'M' && code == 83)) rel = true;
    r = live ? pr.job_cmd(job, l, 15000) : pr.idle_cmd(l, 240000);
    if (!r.ok()) { why = r.why(); break; }
    if (std::any_of(r.lines.begin(), r.lines.end(), [](const std::string &x) { return (!x.compare(0, 5, "Home ") || !x.compare(0, 10, "echo:Home ")) && x.size() > 6 && !x.compare(x.size() - 6, 6, " First"); })) { why = "請先歸零"; break; }      // Marlin 只說「Home XYZ First」，還是回答 ok
    if (l[0] == 'G' && code == 90) rel = false;
    rate |= l[0] == 'M' && (code == 220 || code == 221);
  }
  // 相對座標不能留著，之後的移動會跑錯地方。G90 也會把擠出改回絕對
  if (rel && ((s.link == Link::Std && !calm()) || !pr.idle_cmd("G90", 15000).ok())) why += std::string(why.empty() ? "" : "。") + "印表機可能還在相對座標。等它閒置後，請先在指令視窗送出 G90";
  if (rate) { pr.cmd("M220"); pr.cmd("M221"); }
  if (!live) pr.refresh();
  if (n < m.lines.size()) return {false, "「" + m.name + "」" + fmtf("做到第 %u 行停下來，後面的沒有送：", (unsigned)n + 1) + why + (hot && !live ? "。請確認加熱有沒有關掉" : "")};
  return why.empty() ? OpResult{true, "「" + m.name + "」做完了"} : OpResult{false, why};
}

// ---------------------------------------------------------------- 床面高低圖
// Marlin 的格式：先一行欄位編號「0 1 2」，再每行一個列編號和各點高度。第 0 列是床面前側
bool parse_mesh(const std::vector<std::string> &lines, std::vector<std::vector<float>> &rows) {
  size_t cols = 0; bool end = false; rows.clear();
  for (auto &raw : lines) {
    std::vector<std::string> w; std::string l = raw; if (l.compare(0, 5, "echo:") == 0) l.erase(0, 5);
    for (size_t p = 0; (p = l.find_first_not_of(" \t", p)) != std::string::npos;) { const size_t q = std::min(l.size(), l.find_first_of(" \t", p)); w.push_back(l.substr(p, q - p)); p = q; }
    bool head = w.size() >= 2 && w.size() <= 256; for (size_t i = 0; head && i < w.size(); i++) head = w[i] == std::to_string(i);
    if (!cols) { if (head && w.size() <= 16) cols = w.size(); continue; }      // 找欄位編號那一行
    if (head) break;                              // 下一張表（內插之後的）
    // 表格結束之後又出現像資料的行：中間壞了一段
    // 標題和開關狀態的字數可能剛好和一列一樣，所以列編號壞掉的那種，後面要有數字才算
    const bool note = !l.compare(0, 11, "Fade Height") || !l.compare(0, 12, "Bed Leveling");
    const bool cell = std::any_of(w.begin() + !w.empty(), w.end(), [](const std::string &x) { return x[0] == '=' || strcspn(x.c_str(), "0123456789") < x.size(); });
    const bool data = !note && ((w.size() == cols + 1 && cell) || (w.size() > 1 && isdigit((unsigned char)w[0][0])));
    if (end) { if (data) return false; continue; }
    if (!data && !rows.empty()) { end = true; continue; }
    if (w.empty() || !isdigit((unsigned char)w[0][0])) { if (rows.empty() && !data) continue; return false; }
    if (w.size() != cols + 1 || w[0] != std::to_string(rows.size())) return false;      // 缺了一段就不顯示，免得看起來像完整的
    std::vector<float> v;
    for (size_t i = 1; i <= cols; i++) { char *e; const float x = strtof(w[i].c_str(), &e); if (*e || e == w[i].c_str() || !std::isfinite(x) || std::fabs(x) > 50) { if (w[i][0] != '=') return false; v.push_back(NAN); } else v.push_back(x); }
    rows.push_back(v); if (rows.size() > 16) return false;
  }
  return cols && rows.size() >= 2;
}
std::string App::mesh_json(OpResult &res) {
  res = {false, "印表機正在忙，現在讀不到調平資料"};
  std::string why; if (bed_mode_ || pr.state().cal) return "";
  if (!enter(why)) { res.msg = why; return ""; }
  std::lock_guard<std::mutex> g(flow_, std::adopt_lock);
  if (bed_mode_ || pr.state().cal) return "";
  const CmdResult r = pr.idle_cmd("M420 V", 8000);      // 沒有帶 S：只讀取，不改變開關
  if (!r.ok()) { res.msg = r.refused == "unsupported" ? "這台印表機的韌體沒有調平功能" : r.why(); return ""; }
  if (r.has("nvalid mesh") || r.has("nvalid Mesh")) { res.msg = "還沒有調平資料，請先做一次自動調平"; return ""; }
  std::vector<std::vector<float>> z;
  if (!parse_mesh(r.lines, z)) { res.msg = "看不懂這台印表機的調平資料"; return ""; }
  std::string o = std::string("{\"on\":") + (r.has("eveling ON") || r.has("eveling On") ? "true" : "false") + ",\"z\":[";
  for (size_t y = 0; y < z.size(); y++) { o += y ? ",[" : "["; for (size_t x = 0; x < z[y].size(); x++) o += (x ? "," : "") + (std::isnan(z[y][x]) ? std::string("null") : fmtf("%.3f", z[y][x])); o += "]"; }
  res = {true, ""}; return o + "]}";
}

} // namespace xlb
