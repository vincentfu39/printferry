#include "gcode_scan.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace xlb {

int GcodeMeta::layer_at(uint32_t pos) const {
  auto it = std::upper_bound(layers.begin(), layers.end(), pos, [](uint32_t p, const LayerInfo &l) { return p < l.offset; });
  return (int)(it - layers.begin()) - 1;
}
int GcodeMeta::obj_at(uint32_t pos) const {
  auto it = std::upper_bound(segs.begin(), segs.end(), pos, [](uint32_t p, const Seg &s) { return p < s.offset; });
  return it == segs.begin() ? -1 : (it - 1)->obj;
}
int GcodeMeta::remaining_min_at(uint32_t pos) const {
  const int l = layer_at(pos);
  if (layers.empty() && est_sec && bytes) return pos >= bytes ? 0 : (int)((est_sec * (double)(bytes - pos) / bytes + 59) / 60);      // 沒有每層的資料：照檔案進度算
  if (l < 0) return est_sec ? (int)((est_sec + 59) / 60) : (!layers.empty() && layers[0].rem_min != 0xFFFF ? layers[0].rem_min : -1);
  if (layers[l].rem_min == 0xFFFF) return -1;
  const bool last = l + 1 >= (int)layers.size();
  const uint32_t a = layers[l].offset, b = last ? bytes : layers[l + 1].offset;
  const float ra = layers[l].rem_min, rb = last ? 0 : layers[l + 1].rem_min;
  if (b <= a || pos >= b) return (int)rb;
  return (int)std::lround(ra + (rb - ra) * ((float)(pos - a) / (float)(b - a)));
}

std::string pretty_object_name(const std::string &raw) {
  std::string s = raw;
  size_t p = s.rfind("_id_"); if (p != std::string::npos && p) s = s.substr(0, p);
  p = s.rfind(" id:"); if (p != std::string::npos && p) s = s.substr(0, p);
  const std::string l = lower(s);
  for (const char *e : {".stl", ".step", ".stp", ".obj", ".3mf"}) {
    const size_t n = strlen(e);
    if (l.size() > n && l.compare(l.size() - n, n, e) == 0) { s.resize(s.size() - n); break; }
  }
  return trim(s);
}

// 行首的行號：N 加數字，後面不一定有空格（例如 N2G1X50）
static const char *skip_number(const char *s) {
  if (*s != 'N' || !(s[1] >= '0' && s[1] <= '9')) return s;
  for (s++; *s >= '0' && *s <= '9'; s++) {}
  while (*s == ' ') s++;
  return s;
}
// 指令編號。印表機只跳過空格，後面要馬上是數字（strtol 會連 Tab 和正負號都接受）；看不懂回傳 -1
static long code_num(const char *s, char **e) {
  const char *p = s + 1; while (*p == ' ') p++;
  if (!(*p >= '0' && *p <= '9')) { *e = const_cast<char *>(s + 1); return -1; }
  return strtol(p, e, 10);
}

void plain_words(std::string &l) {
  for (size_t p = 0; (p = l.find("M29", p + 1)) != std::string::npos;) if (!(l[p + 3] >= '0' && l[p + 3] <= '9')) l[p] = 'm';
  for (size_t p = 0; (p = l.find("M110", p + 1)) != std::string::npos;) l[p] = 'm';
}

int serial_line(const char *s, std::string &out, std::string &why) {
  while (*s == ' ') s++;
  s = skip_number(s);                            // 自己會重新編號
  if (*s == 'N') { why = "有一行的行號看不懂：" + std::string(s, strnlen(s, 30)); return -1; }
  out = s;
  char *e; const long code = *s ? code_num(s, &e) : -1;
  const bool m = *s == 'M' && code >= 0, show = m && (code == 117 || code == 118);
  // 沒修過的 Marlin 會把零件名稱裡的 C 當成「停止目前零件」。名稱已經記在這裡，不用送
  if (m && code == 486) { while (*e == ' ') e++; if (*e == 'A') return 0; }
  // 印表機收到之後會自己刪掉 \、( )（看它編譯時的設定），刪完可能拼出 M29 而提早關檔，接下來每一行都會真的執行。所以送出去的內容要是它不會再改的：
  // 只用來顯示的文字（M117、M118）換掉這些字元。其他指令（包括 M0、M1：文字裡的 P、S 會變成等待時間）不替它猜哪些是註解（「G28 (只有; X) X」刪錯就變成全部歸零），有這些字元就不收
  auto no = [&](const char *w) { why = w + out.substr(0, 30); return -1; };
  auto tail = [&] { while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back(); };      // 只刪空白：行尾的退格在印表機會刪掉前一個字
  tail();
  if (out[0] == '(' && out.find(')') == out.size() - 1 && out.find('\b') == std::string::npos) return 0;      // 整行都是註解
  if (!show) {
    size_t p = out.find(';'); if (p != std::string::npos) { out.resize(p); tail(); }
    p = out.find('*');                           // 原本的檢查碼。後面不是只有數字就不是檢查碼，不能切掉
    if (p != std::string::npos) { if (out.find_first_not_of("0123456789", p + 1) != std::string::npos) return no("有一行含有不能經序列埠傳的字元："); out.resize(p); }
  }
  if (show) {
    for (auto &c : out) if (c == '\t') c = ' ';
    if (out.find('\b') != std::string::npos) return no("有一行含有不能經序列埠傳的字元：");      // 退格可能刪到指令本身
    for (size_t i = 1; i < out.size(); i++) if (strchr("*()\\\";", out[i]) || (unsigned char)out[i] < ' ' || out[i] == 0x7F) out[i] = '_';
    if (out.size() > 72) { size_t n = 72; while (n && ((unsigned char)out[n] & 0xC0) == 0x80) n--; out.resize(n); }
    plain_words(out);                            // 截短之後才改：「M290」可能剛好截成「M29」
  }
  else {
    if (out[0] == '\t') return no("有一行指令前面有 Tab，印表機不會執行：");      // 去掉 Tab 就變成會執行
    for (unsigned char c : out) if ((c < ' ' && c != '\t') || c == 0x7F || strchr("\\()", c)) return no("有一行含有不能經序列埠傳的字元：");
    if (std::count(out.begin(), out.end(), '"') % 2) return no("有一行含有不能經序列埠傳的字元：");      // 分號在引號裡面：切掉會變成別的內容
    std::string t = out; plain_words(t); if (t != out) return no("有一行裡的 M29 或 M110 會打斷傳檔：");      // 不能改：可能是檔名或印表機名稱
  }
  tail();
  if (out.empty()) return 0;
  // 這些指令在傳檔途中就會被印表機立刻執行，或會打斷傳檔
  if (m) for (const long bad : {28L, 29L, 108L, 110L, 112L, 410L, 524L, 876L}) if (code == bad) { why = fmtf("檔案裡有 M%ld，經序列埠傳檔時不能使用", code); return -1; }
  if (out.find("M110") != std::string::npos) return no("有一行裡的 M29 或 M110 會打斷傳檔：");      // M1100 也會被當成重設行號
  if (out.size() > 72) { why = "有一行指令太長：" + out.substr(0, 30) + "…"; return -1; }
  return 1;
}

uint32_t parse_duration(const char *s) {
  uint32_t t = 0;
  while (*s) {
    while (*s && !(*s >= '0' && *s <= '9')) s++;
    if (!*s) break;
    char *e; const unsigned long v = strtoul(s, &e, 10);
    while (*e == ' ') e++;
    t += v * (*e == 'd' ? 86400 : *e == 'h' ? 3600 : *e == 'm' ? 60 : *e == 's' ? 1 : 0);
    s = *e ? e + 1 : e;
  }
  return t;
}

GcodeScanner::GcodeScanner(Sink sink) : sink_(std::move(sink)) { buf_.reserve(LINE_MAX_ + 1); }

void GcodeScanner::budget(size_t room) {
  // 三種資料加上存檔時的暫時複本，合起來不超過能用的一次最大記憶體
  seg_max_ = std::min(seg_max_, room / 64); layer_max_ = std::min(layer_max_, room / 96); thumb_max_ = std::min(thumb_max_, room / 6);
}

bool GcodeScanner::out(size_t n) {
  if (!ok_) return false;
  if (!lines) m_.bytes += n;              // 內容在 write() 一開始就整塊交出去了，這裡只算位置
  return ok_;
}

bool GcodeScanner::write(const char *d, size_t len) {
  if (!lines && ok_ && len) ok_ = sink_(d, len);
  size_t i = 0;
  const char *const end = d + len, *lf = nullptr, *cr = nullptr;      // 下一個 LF、CR；用過才再找，不然只有一種換行的檔案每行都要重找到底
  auto next = [&](const char *&p, char c) { if (!p || p < d + i) { p = (const char *)memchr(d + i, c, len - i); if (!p) p = end; } };
  while (i < len && ok_) {
    next(lf, '\n'); next(cr, '\r');               // 印表機把單獨的 CR 也當成換行；CRLF 只會多出一個空行
    const char *nl = std::min(lf, cr); if (nl == end) nl = nullptr;
    const size_t n = nl ? (size_t)(nl - (d + i)) : len - i;
    if (raw_line_) {                       // 超長的行（通常是設定註解）原樣轉送
      out(n + (nl ? 1 : 0));
      if (nl) raw_line_ = false;
    }
    else if (buf_.size() + n > LINE_MAX_) {
      size_t k = buf_.find_first_not_of(" \t"); char c = k == std::string::npos ? 0 : buf_[k];      // 只有註解可以這麼長；第一個字可能還在這次收到的這一塊裡
      for (size_t j = 0; !c && j < n; j++) if (d[i + j] != ' ' && d[i + j] != '\t') c = d[i + j];
      if (lines && c != ';') { bad = "有一行指令太長"; return ok_ = false; }
      const size_t all = buf_.size() + n;
      if (c && c != ';') { buf_.append(d + i, LINE_MAX_ - buf_.size()); record(&buf_[0], buf_.size()); if (buf_.find_first_of(";(\b\\") != buf_.find(';')) odd_ = true; }      // 後面可能是很長的註解，前面的指令照樣會執行
      out(all + (nl ? 1 : 0)); buf_.clear();
      raw_line_ = !nl;
    }
    else {
      buf_.append(d + i, n);
      if (nl) { line(&buf_[0], buf_.size(), true); buf_.clear(); }
    }
    i += n + (nl ? 1 : 0);
  }
  return ok_;
}

bool GcodeScanner::finish() {
  if (!buf_.empty()) { line(&buf_[0], buf_.size(), false); buf_.clear(); }
  if (!m_.layers.empty()) {
    uint16_t first = 0xFFFF;
    for (auto &l : m_.layers) if (l.rem_min != 0xFFFF) { first = l.rem_min; break; }
    for (auto &l : m_.layers) { if (l.rem_min != 0xFFFF) break; l.rem_min = first; }
  }
  m_.from_comments = !m_.markers_native && !m_.objects.empty();
  if (m_.objects.size() > 32) m_.too_many = true;
  for (size_t i = 0; i < m_.objects.size(); i++) {
    m_.objects[i].cancellable = i < 32 && m_.markers_native && !odd_;
    if (!sup_[i].any) continue;
    auto &h = m_.objects[i].hull;
    for (int k = 0; k < DIRS; k++) {
      const Pt p = sup_[i].p[k];
      if (h.empty() || std::fabs(h.back().x - p.x) + std::fabs(h.back().y - p.y) > 0.05f) h.push_back(p);
    }
    while (h.size() > 1 && std::fabs(h.back().x - h[0].x) + std::fabs(h.back().y - h[0].y) <= 0.05f) h.pop_back();
  }
  return ok_;
}

int GcodeScanner::intern(const std::string &key) {
  auto it = ids_.find(key);
  if (it != ids_.end()) return it->second;
  if ((int)m_.objects.size() >= OBJ_MAX) { m_.too_many = true; return -1; }
  const int i = m_.objects.size();
  ids_[key] = i;
  m_.objects.push_back({pretty_object_name(key), {}, true});
  sup_.emplace_back();
  return i;
}

void GcodeScanner::set_obj(int idx) {
  if (idx == cur_) return;
  cur_ = idx;
  if (seg_over_) return;
  if (m_.segs.size() < seg_max_) m_.segs.push_back({m_.bytes, (int8_t)idx});
  else { seg_over_ = true; std::vector<Seg>().swap(m_.segs); }      // 記不下：不顯示正在印哪一個，也不要顯示錯的
}

void GcodeScanner::flush_marker() {
  if (!has_pending_) return;
  has_pending_ = false;
  set_obj(pending_);
}

bool GcodeScanner::line(char *s, size_t n, bool nl) {
  // 解析用的副本要以 NUL 結尾；std::string 的緩衝區本來就有
  const char *p = s;
  while (*p == ' ') p++;
  const char *const cmd = p;
  while (*p == ' ' || *p == '\t') p++;
  if (*p == ';') comment(p, n - (p - s));
  else if (!record(s, n)) return false;
  if (lines) {
    if (*p == ';' || !ok_) return ok_;
    if (memchr(p, 0, n - (p - s))) { bad = "有一行含有不能經序列埠傳的字元：" + std::string(p, strnlen(p, 30)); return ok_ = false; }
    if (!*p) return ok_;
    std::string t; const int k = serial_line(cmd, t, bad);
    if (k > 0 && skip_number(cmd) - s + t.size() > 95) { bad = "有一行指令太長：" + t.substr(0, 30) + "…"; return ok_ = false; }      // 前面的行號和空格太多，印表機本來就讀不完整
    if (k > 0) { ok_ = lines(t); m_.bytes += t.size() + 2; }       // 印表機每行寫成 CRLF
    else if (k < 0) ok_ = false;
    return ok_;
  }
  return out(n + (nl ? 1 : 0));
}

static bool cmt(const char *s, const char *k, const char **v) {
  const size_t n = strlen(k);
  if (strncmp(s, k, n)) return false;
  s += n;
  while (*s == ' ') s++;
  if (*s != '=' && *s != ':') return false;
  s++;
  while (*s == ' ') s++;
  *v = s;
  return true;
}

void GcodeScanner::comment(const char *s, size_t n) {
  if (in_thumb_) {
    if (strstr(s, "thumbnail end")) {
      in_thumb_ = false;
      if (!b64_.bad && tcur_.size() > 8 && !memcmp(tcur_.data(), "\x89PNG", 4) && tarea_ > tbest_) { m_.thumb.swap(tcur_); tbest_ = tarea_; }
      tcur_.clear(); tcur_.shrink_to_fit();
    }
    else if (tcur_.size() + n <= thumb_max_) b64_.feed(s + 1, n - 1, tcur_);
    else b64_.bad = true;
    return;
  }
  const char *v;
  if (!strncmp(s, ";LAYER_CHANGE", 13)) {
    if (layer_over_) return;
    if (m_.layers.size() < layer_max_) m_.layers.push_back({m_.bytes, m_.layers.empty() ? 0 : m_.layers.back().z, last_rem_});
    else { layer_over_ = true; std::vector<LayerInfo>().swap(m_.layers); }      // 記不下：不顯示層數，也不要顯示錯的
    return;
  }
  if (!strncmp(s, ";Z:", 3)) { if (!m_.layers.empty()) m_.layers.back().z = strtof(s + 3, nullptr); return; }
  if (!strncmp(s, ";WIPE_START", 11)) { in_wipe_ = true; return; }
  if (!strncmp(s, ";WIPE_END", 9)) { in_wipe_ = false; return; }
  if (s[1] != ' ') return;
  s += 2;
  switch (*s) {
    case 'p':
      if (!m_.markers_native && !strncmp(s, "printing object ", 16)) {
        std::string k = trim(s + 16);
        pending_ = intern(k); has_pending_ = true;
      }
      break;
    case 's':
      if (!m_.markers_native && !strncmp(s, "stop printing object", 20)) { pending_ = -1; has_pending_ = true; }
      break;
    case 't':
      if (!strncmp(s, "thumbnail begin ", 16)) {
        unsigned w = 0, h = 0; sscanf(s + 16, "%ux%u", &w, &h);
        in_thumb_ = true; tarea_ = w * h; tcur_.clear(); b64_ = {};
      }
      break;
    case 'e':
      if (cmt(s, "estimated printing time (normal mode)", &v)) m_.est_sec = parse_duration(v);
      break;
    case 'f':
      if (cmt(s, "filament used [g]", &v)) m_.filament_g = strtof(v, nullptr);
      else if (cmt(s, "filament used [mm]", &v)) m_.filament_mm = strtof(v, nullptr);
      else if (cmt(s, "filament_type", &v)) { m_.filament_type = trim(v); const size_t p = m_.filament_type.find(';'); if (p != std::string::npos) m_.filament_type.resize(p); if (m_.filament_type.size() > 16) m_.filament_type.resize(16); }
      break;
  }
}

// 讀一個十進位數。ESP32 沒有倍精度硬體，strtof 很慢；7 位數以內用整數相除，結果和 strtof 完全一樣
static bool num(const char *s, const char **end, float *v) {
  static const float P[] = {1, 1e1f, 1e2f, 1e3f, 1e4f, 1e5f, 1e6f, 1e7f};
  const char *p = s; while (*p == ' ') p++;
  const bool neg = *p == '-'; if (*p == '-' || *p == '+') p++;
  uint32_t m = 0; int n = 0, frac = 0, any = 0;
  for (; *p >= '0' && *p <= '9'; p++, any = 1) if (m || *p != '0') { m = m * 10 + (*p - '0'); if (++n > 7) goto slow; }
  if (*p == '.') for (p++; *p >= '0' && *p <= '9'; p++, any = 1) { m = m * 10 + (*p - '0'); if (m && ++n > 7) goto slow; if (++frac > 7) goto slow; }
  if (!any) return false;
  *v = frac ? m / P[frac] : (float)m; if (neg) *v = -*v;
  *end = p; return true;
slow: char *e; *v = strtof(s, &e); *end = e; return e != s;
}
// 一次讀完整行的參數，不用每個字母都從頭找一遍。同一個字母以第一次出現的為準，遇到註解就停
struct Args {
  float v[26]; uint32_t seen = 0, have = 0;
  explicit Args(const char *s) {
    while (*s && *s != ';') {
      const char c = *s++; if (c < 'A' || c > 'Z') continue;
      const int i = c - 'A'; float x; const char *e;
      if (num(s, &e, &x)) { if (!(seen >> i & 1)) { v[i] = x; have |= 1u << i; } s = e; }
      seen |= 1u << i;
    }
  }
  bool operator()(char L, float *to) const { const int i = L - 'A'; if (!(have >> i & 1)) return false; *to = v[i]; return true; }
};

// 印表機執行的不一定是看到的字：它會去掉 \、( )、退格前一個字，而且一行只收 95 個字。有這些情況又和零件標記有關的就不收
bool GcodeScanner::record(char *s, size_t n) {
  static constexpr size_t MAX = 95;
  size_t end = 0; bool odd = false, name = false;      // name：確定只是零件名稱
  for (; end < n && s[end] != ';'; end++) { const char c = s[end]; odd |= c == '\\' || c == '(' || c == '\b' || !c; }
  auto args = [](const char *p) -> const char * {      // 是 M486 就回傳後面的內容
    while (*p == ' ') p++;
    if (*p == 'N') { for (p += p[1] == '+' || p[1] == '-' ? 2 : 1; *p >= '0' && *p <= '9'; p++) {} while (*p == ' ') p++; }
    char *e; return *p == 'M' && code_num(p, &e) == 486 ? e : nullptr; };
  auto label = [](const char *p) { while (*p == ' ') p++; return *p == 'A'; };
  while (end && (s[end - 1] == ' ' || s[end - 1] == '\t')) end--;
  if (odd || end > MAX) {
    const char *raw = args(s); bool hit = raw; name = raw && label(raw);
    for (int paren = 0; paren < 2; paren++) {
      std::string t; bool in = false;
      for (size_t i = 0; i < end && t.size() < MAX; i++) {
        char c = s[i];
        if (in) { in = c != ')'; continue; }
        if (c == '\\') { if (++i >= end) break; c = s[i]; }
        else if (c == '(' && paren) { in = true; continue; }
        if (c == '\b') { if (!t.empty()) t.pop_back(); } else t += c;
      }
      const char *a = args(t.c_str()); hit |= a != nullptr; name &= a && label(a);
    }
    if (hit && !name) { bad = "零件標記的寫法會讓印表機停錯零件：" + std::string(s, strnlen(s, 30)); return ok_ = false; }
  }
  const char *p = s; while (*p == ' ') p++;
  if (!*p || *p == '\t') return true;            // 前面有 Tab 的指令印表機不會執行
  if (end <= MAX || name) { if (!gcode(p)) ok_ = false; return ok_; }
  const char keep = s[MAX]; s[MAX] = 0; if (p < s + MAX && !gcode(p)) ok_ = false; s[MAX] = keep;
  return ok_;
}

// 只認得標準寫法：「M486 A名稱」、「M486 S編號」、「M486 T數量」。其他寫法各家韌體的解讀不同，猜錯就會停錯零件
bool GcodeScanner::object_cmd(const char *a, bool numbered) {
  if (!m_.markers_native) {
    m_.markers_native = true; has_pending_ = false;
    // 先前從註解登記的零件要改用檔案自己的編號
    m_.objects.clear(); sup_.clear(); ids_.clear(); m_.segs.clear(); cur_ = -1; eobj_ = -2;
  }
  std::string b(a); b.resize(std::min(b.find(';'), b.size()));
  while (!b.empty() && (b.back() == ' ' || b.back() == '\t')) b.pop_back();
  if (numbered) { const size_t p = b.rfind('*'); if (p != std::string::npos && p + 1 < b.size() && b.find_first_not_of("0123456789", p + 1) == std::string::npos) b.resize(p); }      // 檢查碼
  const char *p = b.c_str(); while (*p == ' ') p++;
  if (*p == 'A') { if (cur_ >= 0) m_.objects[cur_].name = pretty_object_name(trim(p + 1)); return true; }
  uint32_t seen = 0; bool set = false; long v = 0;
  for (;;) {
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) break;
    const char c = *p; const char *q = p + 1; while (*q == ' ') q++;
    char *e = nullptr; const bool num = (*q >= '0' && *q <= '9') || ((*q == '-' || *q == '+') && q[1] >= '0' && q[1] <= '9'); const long x = num ? strtol(q, &e, 10) : 0;
    if (!strchr("STCPU", c) || (c != 'C' && c != 'T' && !num) || (seen >> (c - 'A') & 1)) break;
    seen |= 1u << (c - 'A'); if (!num) e = const_cast<char *>(q);
    if (*e && *e != ' ' && *e != '\t' && !strchr("STCPU", *e)) break;
    if (c == 'S') { set = true; v = x; }
    if (c != 'S' && c != 'T') odd_ = true;       // 檔案自己停止零件：畫面上的狀態會不對
    p = e;
  }
  if (*p) {                                      // 後面還有看不懂的字：裡面的 C、P、S 會被印表機當成指令
    odd_ = true;
    if (strpbrk(p, "CPSTU")) { bad = "零件標記的寫法會讓印表機停錯零件：M486" + std::string(a, strnlen(a, 30)); return false; }
  }
  if (seen >> ('T' - 'A') & 1) set_obj(-1);      // T 會清掉目前的零件
  if (set) {
    if (v >= 32) m_.too_many = true;
    const int i = v >= 0 && v < OBJ_MAX ? (int)v : -1;
    while (i >= (int)m_.objects.size()) { m_.objects.push_back({"", {}, true}); sup_.emplace_back(); }
    set_obj(i);
  }
  return true;
}

bool GcodeScanner::gcode(const char *s) {
  const bool numbered = *s == 'N';
  if (*s == 'N' && (s[1] == '+' || s[1] == '-')) { for (s += 2; *s >= '0' && *s <= '9'; s++) {} while (*s == ' ') s++; }      // 印表機也接受有正負號的行號
  else s = skip_number(s);
  const char L = *s;
  char *e; const long code = L == 'G' || L == 'M' ? code_num(s, &e) : -1;
  if (code < 0) { if (strstr(s, "486")) odd_ = true; return true; }      // 例如「(註解) M486 S1」
  const char *a = e;
  float v;
  if (L == 'M') {
    if (code == 486) return object_cmd(a, numbered);
    else if (code == 82) abs_e_ = true;
    else if (code == 83) abs_e_ = false;
    else if (code == 73 && Args(a)('R', &v) && v >= 0 && v < 60000) {
      last_rem_ = (uint16_t)v;
    }
    return true;
  }
  switch (code) {
    case 0: case 1: case 2: case 3: {
      const Args g(a);
      // 換零件的時機：回抽（只有 E 為負）和擦拭完成後，第一個移動或擠出之前
      if (has_pending_ && !in_wipe_) {
        float ev = 0, t;
        const bool xyz = g('X', &t) || g('Y', &t) || g('Z', &t);
        const bool he = g('E', &ev);
        const float de = he ? (abs_e_ ? ev - e_ : ev) : 0;
        const bool wiping = xyz && he && de < 0;
        if ((xyz && !wiping) || (he && de > 0)) flush_marker();
      }
      motion(g, code);
      break;
    }
    case 28: x_ = y_ = z_ = 0; break;
    case 90: abs_xyz_ = abs_e_ = true; break;
    case 91: abs_xyz_ = abs_e_ = false; break;
    case 92: {
      const Args g(a);
      if (g('E', &v)) e_ = v;
      if (g('X', &v)) x_ = v;
      if (g('Y', &v)) y_ = v;
      if (g('Z', &v)) z_ = v;
      break;
    }
  }
  return true;
}

void GcodeScanner::extend(float x, float y) {
  m_.min_x = std::min(m_.min_x, x); m_.max_x = std::max(m_.max_x, x);
  m_.min_y = std::min(m_.min_y, y); m_.max_y = std::max(m_.max_y, y);
  if (cur_ < 0) return;
  static float cs[DIRS], sn[DIRS]; static bool init = false;
  if (!init) { for (int k = 0; k < DIRS; k++) { cs[k] = cosf((k + .5f) * 6.2831853f / DIRS); sn[k] = sinf((k + .5f) * 6.2831853f / DIRS); } init = true; }
  Support &q = sup_[cur_];
  for (int k = 0; k < DIRS; k++) {
    const float d = x * cs[k] + y * sn[k];
    if (!q.any || d > q.d[k]) { q.d[k] = d; q.p[k] = {x, y}; }
  }
  q.any = true;
}

void GcodeScanner::motion(const Args &a, int g) {
  float v, nx = x_, ny = y_, nz = z_, de = 0;
  const bool hx = a('X', &v); if (hx) nx = abs_xyz_ ? v : x_ + v;
  const bool hy = a('Y', &v); if (hy) ny = abs_xyz_ ? v : y_ + v;
  if (a('Z', &v)) nz = abs_xyz_ ? v : z_ + v;
  if (a('E', &v)) { if (abs_e_) { de = v - e_; e_ = v; } else { de = v; e_ += v; } }
  if (de > 0 && (hx || hy || g >= 2)) {
    m_.has_motion = true;
    if (g >= 2) {
      float i = 0, j = 0; const bool hi = a('I', &i), hj = a('J', &j);
      if (hi || hj) {
        const float cx = x_ + i, cy = y_ + j, r = hypotf(i, j);
        float a0 = atan2f(y_ - cy, x_ - cx), a1 = atan2f(ny - cy, nx - cx), sw = a1 - a0;
        if (g == 3) { if (sw <= 1e-5f) sw += 6.2831853f; } else if (sw >= -1e-5f) sw -= 6.2831853f;
        for (int k = 1; k < 8; k++) extend(cx + r * cosf(a0 + sw * k / 8), cy + r * sinf(a0 + sw * k / 8));
      }
    }
    if (eobj_ != cur_ || ex_ != x_ || ey_ != y_) extend(x_, y_);
    extend(nx, ny); ex_ = nx; ey_ = ny; eobj_ = cur_;
    m_.max_z = std::max(m_.max_z, nz);
  }
  x_ = nx; y_ = ny; z_ = nz;
}

} // namespace xlb
