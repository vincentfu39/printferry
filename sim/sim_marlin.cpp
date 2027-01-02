#include "sim_marlin.h"
#include "../core/util.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
using namespace xlb;

std::string SimMarlin::sfn_of(const std::string &name) {
  auto it = sfn_map_.find(name); if (it != sfn_map_.end()) return it->second;
  { const size_t d = name.rfind('.'); bool same = d != std::string::npos && d && d <= 8 && name.size() - d <= 4; for (size_t i = 0; same && i < name.size(); i++) if (i != d && !isupper((unsigned char)name[i]) && !isdigit((unsigned char)name[i])) same = false; if (same) return sfn_map_[name] = name; }      // 本來就是 8.3 格式
  std::string s; for (unsigned char c : name.substr(0, name.rfind('.'))) if (isalnum(c) || c == '-' || c == '_') s += toupper(c);
  if (s.empty()) s = "_";
  std::string base = s.substr(0, 6), r; int n = 1;
  do r = base + "~" + std::to_string(n++) + ".GCO"; while (std::any_of(sfn_map_.begin(), sfn_map_.end(), [&](auto &x) { return x.second == r; }));
  return sfn_map_[name] = r;
}
std::string SimMarlin::temps() { std::string s = fmtf(" T:%.2f /%.2f B:%.2f /%.2f @:0 B@:0", n_, ns_, b_, bs_); if (bad_temp) s[3] = '?'; return s; }
void SimMarlin::reset_board() { std::lock_guard<std::mutex> l(m_); killed = sdprinting = open_ = pend_abort_ = false; parked_ = 0; ran_out_ = home_ok_ = false; runout_en_ = true; cal_ = Cal(); set_ = eeprom_; q_.clear(); mounted_ = true; owner_ = 1; boot_ += 7; job_ = 0; prompt_ = 0; wrap_ = 0; homed_ = trusted_ = recover_ = false; last_step_ = 0; temp_iv_ = sd_iv_ = 0; ns_ = bs_ = 0; canceled = 0; buf_.clear(); saving_ = std_paused_ = false; last_n_ = 0; ep_ = 0; stall_ = 0; framed_ = false; say("start"); }
void SimMarlin::abort_print() { if (parked_ == 20 || !(job_active() || std_paused_)) return; if (recover_) { end_recovery(); ok(); ns_ = bs_ = 0; q_.clear(); return; } const bool o = parked_ && own_ok_; if (o) ok(); parked_ = 0; resume_ = false; std_paused_ = sdprinting = open_ = false; ns_ = bs_ = 0; q_.clear(); }

// 和 Marlin 2.1.3 原本的 e_parser 相同：認得之後一直記著，換行才執行；\x18 沒有作用
void SimMarlin::parse(char c) {
  enum { Reset, N, M, M1, M10, M108, M11, M112, M5, M52, M524, Ignore };
  auto to = [&](char a, int x, char b = 0, int y = 0) { ep_ = c == a ? x : b && c == b ? y : Ignore; };
  switch (ep_) {
    case Reset: if (c != ' ' && c != '\n' && c != '\r') to('N', N, 'M', M); break;
    case N: if (!isdigit((unsigned char)c) && c != '-' && c != ' ') to('M', M); break;
    case M: if (c != ' ') to('1', M1, '5', M5); break;
    case M1: to('0', M10, '1', M11); break;
    case M10: to('8', M108); break;
    case M11: to('2', M112); break;
    case M5: to('2', M52); break;
    case M52: to('4', M524); break;
    default: if (c == '\n' || c == '\r') { const int e = ep_; ep_ = Reset; act(e == M108 ? 108 : e == M112 ? 112 : e == M524 ? 524 : 0); }
  }
}
void SimMarlin::act(int code) {
  if (on_act) return on_act(code);      // 只看會不會有動作
  if (code == 112) { killed = true; sdprinting = open_ = false; ns_ = bs_ = 0; say("Error:Printer halted. kill() called!"); say("//action:poweroff"); }
  else if (code == 524) { if (parked_ && parked_ < 20) pend_abort_ = true; else if (slow_abort) stall_ = t_ + slow_abort; else abort_print(); }      // 停著等人的時候只記下來，流程走完才停
  else if (code == 108) { busy_until_ = 0; if (parked_ == 20) parked_ = 21; else answer(-1); }
}
void SimMarlin::input(const char *d, size_t n) {
  std::lock_guard<std::mutex> l(m_);
  for (size_t i = 0; i < n; i++) {
    const bool stock = old_fw && ep; if (stock) { parse(d[i]); if (killed) { buf_.clear(); return; } }
    if (d[i] == 0x18 && !old_fw) { buf_.clear(); framed_ = !v2; continue; }                // 丟掉沒收完的半行
    if (d[i] != '\n') { buf_ += d[i]; continue; }
    if (old_fw && !buf_.empty() && !serial_line(buf_)) { buf_.clear(); continue; }
    if (buf_.empty()) continue;
    const bool framed = framed_ && !old_fw;
    if (framed) {
      const size_t s = buf_.rfind('*'); uint16_t crc = 0xFFFF; for (size_t k = 0; k < buf_.size() && k < s; k++) { crc ^= (uint16_t)((uint8_t)buf_[k] << 8); for (int b = 0; b < 8; b++) crc = crc & 0x8000 ? crc << 1 ^ 0x1021 : crc << 1; }
      if (s == std::string::npos || buf_.substr(s) != fmtf("*%04x", crc)) { buf_.clear(); continue; }
      buf_.erase(s);
    }
    if (stock) { q_.push_back(buf_); buf_.clear(); continue; }
    if (buf_ == "M112" || (old_fw && starts_with(buf_, "M112")) || (v2 && starts_with(buf_, "M112") && (buf_[4] == '*' || buf_[4] == ' '))) { killed = true; sdprinting = open_ = false; ns_ = bs_ = 0; say("Error:Printer halted. kill() called!"); say("//action:poweroff"); }
    if (killed) { buf_.clear(); return; }
    if (buf_ == "M524" && old_fw && parked_ && parked_ < 20) pend_abort_ = true;      // 一般的 Marlin 停著等人的時候只記下來，有人按了確認、流程走完才停
    else if (buf_ == "M524" || (starts_with(buf_, "M524 J") && job_ && buf_.find_first_not_of("0123456789 ", 6) == std::string::npos && strtoul(buf_.c_str() + 6, nullptr, 10) == job_)) abort_print();      // 排隊的那一份之後還會再執行一次
    if (starts_with(buf_, "M7991") && !v2) {              // 三種都要完整的編號
      unsigned a, b; int e = 0; const char *p = buf_.c_str() + 5; while (*p == ' ') p++;
      if (sscanf(p, "J%u%n", &a, &e) == 1 && !p[e]) { if (job_ && a == job_) abort_print(); }
      else if (sscanf(p, "R%u%n", &a, &e) == 1 && !p[e]) { if (parked_ == 20 && wrap_ && a == wrap_) parked_ = 21; }
      else if (sscanf(p, "P%u S%1u%n", &a, &b, &e) == 2 && !p[e]) { if ((int)a == prompt_) answer(b); }
    }
    if (starts_with(buf_, "M108 R")) { if (parked_ == 20 && wrap_ && strtoul(buf_.c_str() + 6, nullptr, 10) == wrap_) parked_ = 21; }
    if (buf_ == "M108") { busy_until_ = 0; if (parked_ == 20) { parked_ = 21; } else answer(-1); }
    if (starts_with(buf_, "M876 S")) { const size_t p = buf_.find(" P"); if (p == std::string::npos || atoi(buf_.c_str() + p + 2) == prompt_) answer(buf_[6] - '0'); }
    if (framed) { const int c = atoi(buf_.c_str() + 1); if (buf_[0] == 'M' && (c == 108 || c == 112 || c == 410 || c == 524 || c == 876 || c == 7991)) { buf_.clear(); continue; } }      // 收到時就處理了
    q_.push_back(buf_); buf_.clear();
  }
}

// Marlin 收字元時就會刪掉的東西（process_stream_char），在算檢查碼和找 M29 之前
static std::string stream(const std::string &s, bool paren) {
  std::string o; bool esc = false, par = false, quo = false;
  for (char c : s) {
    if (par) { par = c != ')'; continue; }
    if (esc) esc = false;
    else if (c == '\\') { esc = true; if (!quo) continue; }
    else if (quo) quo = c != '"';
    else if (c == '"') quo = true;
    else if (c == ';') break;
    else if (paren && c == '(') { par = true; continue; }
    if (c == 8) { if (!o.empty()) o.pop_back(); } else if (o.size() < 95) o += c;
  }
  return o;
}
// 檔案裡的 M486，照強化韌體的順序：名稱不看，T 清掉全部，再看 S、C、P、U；同一個字母以最後一個為準
void SimMarlin::object(const char *a) {
  while (*a == ' ' || *a == '\t' || isdigit((unsigned char)*a)) a++;
  if (*a == 'A') return;
  bool has[128] = {}, set[128] = {}; int val[128] = {};
  for (; *a; a++) if (*a >= 'A' && *a <= 'Z') { const char *q = a + 1; while (*q == ' ') q++; const bool num = isdigit((unsigned char)*q) || ((*q == '-' || *q == '+') && isdigit((unsigned char)q[1])); has[(int)*a] = true; set[(int)*a] = num; val[(int)*a] = num ? atoi(q) : -1; }
  auto in = [](int v) { return v >= 0 && v < 32; };
  if (has['T']) { active_ = -1; canceled = 0; }
  if (set['S']) active_ = in(val['S']) ? val['S'] : -1;
  if (has['C'] && in(active_)) canceled |= 1u << active_;
  if (has['P'] && in(val['P'])) canceled |= 1u << val['P'];
  if (has['U'] && in(val['U'])) canceled &= ~(1u << val['U']);
}

bool SimMarlin::serial_line(std::string &l) {
  if (old_fw) { l = stream(l, paren); if (l.empty()) return false; }
  auto again = [&](const char *w) { say(fmtf("Error:%s, Last Line: %u", w, (unsigned)last_n_)); say(fmtf("Resend: %u", (unsigned)last_n_ + 1)); say("ok"); return false; };
  const size_t m29p = l.find("M29"); const bool m29 = m29p != std::string::npos && !isdigit((unsigned char)l[m29p + 3]);      // 整行裡第一個 M29，和 Marlin 一樣
  if (l[0] == 'N' && l.size() > 1 && (isdigit((unsigned char)l[1]) || l[1] == '+')) {
    if (noise && ++noise_n_ % noise == 0) garble = 1;            // 每收到幾行就壞一行，不受電腦快慢影響
    if (garble > 0) { garble--; l[l.size() / 2] ^= 1; }
    const size_t st = l.rfind('*'), sp = l.find(' '); if (st == std::string::npos || sp == std::string::npos) return again("No Checksum with line number");
    const char *np = l.c_str(); if (l.find("M110") != std::string::npos) if (const char *q = strchr(np + 4, 'N')) np = q;
    const uint32_t n = strtoul(np + 1, nullptr, 10); uint8_t cs = 0; for (size_t i = 0; i < st; i++) cs ^= (uint8_t)l[i];
    if ((n == last_n_ || n + 1 == last_n_) && l.find("M110") == std::string::npos) return false;      // 重複的行：真正的 Marlin 一聲不吭
    if (n != last_n_ + 1 && l.find("M110") == std::string::npos) return again("Line Number is not Last Line Number+1");
    if (cs != atoi(l.c_str() + st + 1)) return again("checksum mismatch");
    last_n_ = n; l = l.substr(sp + 1, st - sp - 1);
  }
  else if (saving_ && !m29) return again("No Checksum with line number");
  auto fin = [&] { if (lose_ok > 0) lose_ok--; else say("ok"); return false; };
  if (starts_with(l, "M110")) return fin();
  if (starts_with(l, "M28 ")) { if (!mounted_ || job_active()) { say("open failed, File: " + l.substr(4) + "."); return fin(); } saving_ = true; save_name_ = l.substr(l[4] == '/' ? 5 : 4); save_data_.clear(); std::ofstream(dir_ + "/" + save_name_); sfn_map_[save_name_] = save_name_; say("echo:Now fresh file: " + save_name_); say("Writing to file: " + save_name_); return fin(); }
  if (saving_) {
    if (m29) { saving_ = false; if (cut_size > 0 && save_data_.size() > 10) { cut_size--; save_data_.resize(save_data_.size() - 7); } std::ofstream(dir_ + "/" + save_name_, std::ios::binary) << save_data_; say("Done saving file."); }
    else save_data_ += l + "\r\n";
    return fin();
  }
  return !(starts_with(l, "M29") && !isdigit((unsigned char)l[3])) || fin();
}

bool SimMarlin::load(const std::string &name) {
  std::ifstream i(dir_ + "/" + name, std::ios::binary); if (!mounted_ || name.empty() || !i) return false;
  std::stringstream s; s << i.rdbuf(); data_ = s.str(); file_ = name; sfn_ = sfn_of(name); pos_ = 0; acc_ = 0; open_ = true; done_ = false; curline_.clear(); active_ = -1; return true;
}
void SimMarlin::start() { if (pos_ == 0) { canceled = 0; starts++; new_job(); extruded.clear(); } sdprinting = true; say("//action:resume"); }
char SimMarlin::step_ch() const {
  switch (parked_) { case 1: return 'k'; case 2: return heat_asked_ ? 'h' : 'p'; case 3: case 13: case 17: return 'w'; case 4: case 16: return 'r'; case 10: case 18: return 'u'; case 11: return 'i'; case 12: return 'h'; case 14: return 'l'; case 15: return 'a'; }
  return 0;
}
void SimMarlin::pause_line() {
  const char c = step_ch(); if (old_fw) return;
  if (!c) { if (!lose_end.exchange(false)) say("XLB pause step=-"); return; }
  seed(t_);
  const bool chg = parked_ >= 10;
  say(fmtf("XLB pause step=%c chg=%d id=%d out=%d run=%d act=%d job=%u mask=%u%s", c, chg, prompt_, ran_out_, chg && by_run_, !chg || job_change_ ? 2 : 0, (unsigned)job_, (unsigned)canceled, v2 ? "" : " v=3"));
}

static bool has_tail(const std::string &s, const char *t) { const size_t n = strlen(t); return s.size() >= n && !s.compare(s.size() - n, n, t); }

// 校正中執行到其他指令：先結束校正、恢復調平
void SimMarlin::check_command(const std::string &c) {
  if (!cal_.on) return;
  const int code = atoi(c.c_str() + 1);
  if (c[0] == 'M' && ((code >= 7992 && code <= 7999) || code == 27 || code == 31 || (code >= 104 && code <= 107) || code == 114 || code == 115 || code == 117 || code == 140 || code == 155 || code == 220 || code == 221 || code == 503 || code == 876)) return;
  cal_end();
}
void SimMarlin::calibrate(const std::string &a) {
  const uint32_t id = wrap_; wrap_ = 0;
  auto num = [&](char k, double d) { const size_t p = a.find(k); return p == std::string::npos ? d : atof(a.c_str() + p + 1); };
  auto no = [&](const char *w) { say(fmtf("XLB refused r=%u ", (unsigned)id) + w); say("ok"); };
  auto run = [&] { say(fmtf("XLB run r=%u", (unsigned)id)); wrap_ = id; };
  auto rep = [&] { say(fmtf("XLB cal gen=%d z=%.3f low=%.3f off=%.3f", cal_.gen, set_["Z"] - cal_.ref, cal_low() - cal_.ref, cal_.off)); };
  if (a[0] == 'B') {
    if (cal_.on) return no("cal");
    run(); if (!cal_.gen) cal_.gen = (job_ ^ job_ >> 16) & 0x7FFF; const int g = cal_.gen + 1; cal_ = Cal(); cal_.gen = g; cal_.on = true; cal_.tram = a == "B1"; cal_.was = set_["lev"]; cal_.off = set_["z"]; cal_.steppers = set_["timeout"]; cal_.used = t_;
    homes++; homed_ = trusted_ = true; set_["lev"] = 0; set_["timeout"] = 0; cal_.ref = bed_at + gap + set_["z"];
    if (probe_fail) { cal_end(); wrap_ = 0; return no("probe"); }
    cal_go(62.5, 62.5, cal_top()); rep(); busy_until_ = t_ + 3000; home_ok_ = true; return;
  }
  auto near = [](double x, double y) { return std::fabs(x - y) < 1e-4; };
  if (!cal_.on || (int)num('C', 0) != cal_.gen) return no("nocal");
  if (!trusted_ || set_["lev"] || !near(set_["z"], cal_.off) || !near(set_["X"], cal_.x) || !near(set_["Y"], cal_.y) || !near(set_["Z"], cal_.z)) { cal_end(); return no("moved"); }
  cal_.used = t_;
  const std::string b = a.substr(a.find(' ') + 1);
  if (b == "S") {
    const double z = cal_.off + set_["Z"] - cal_.ref; if (cal_.tram || z < -10 || z > .5) return no("range");
    run(); homes++; const auto keep = set_; set_["z"] = z;
    if (g29_fail) { set_ = keep; set_["Z"] = 10; cal_end(); wrap_ = 0; return no("level"); }
    if (store_fail) { set_ = keep; set_["Z"] = 10; cal_end(); wrap_ = 0; return no("store"); }
    set_["mesh_z"] = z; set_["lev"] = 1; cal_.was = 1; set_["Z"] = 5; cal_end(); eeprom_ = set_; say(fmtf("XLB cal new=%.3f", z)); busy_until_ = t_ + 3000; home_ok_ = true; return;
  }
  if (b == "E") { run(); cal_go(cal_.x, cal_.y, std::max(cal_.z, cal_.ref + 10)); cal_end(); return ok(); }
  if (b == "Q") { run(); cal_end(); return ok(); }
  if (b[0] == 'Z') {
    const double d = num('Z', 0), z = cal_.z + d;
    if (z < cal_.ref - (cal_.tram ? 0 : 3) - .002 || z > cal_.ref + 20) return no("range");
    if (d < -.205 && z < cal_low() - .002) return no("low");
    run(); cal_go(cal_.x, cal_.y, z); rep(); return ok();
  }
  if (b[0] == 'X') { run(); cal_go(num('X', 0), num('Y', 0), std::max(cal_.ref + 2, cal_low())); rep(); return ok(); }
  no("empty");
}

void SimMarlin::tune(const std::string &c) {
  auto num = [&](char k, const char *to) { const size_t p = c.find(k, 1); if (p != std::string::npos) set_[to] = atof(c.c_str() + p + 1); };
  switch (atoi(c.c_str() + 1)) {
    case 900: num('K', "k"); num('L', "L"); break;
    case 201: num('X', "ax"); num('Y', "ay"); break;
    case 204: num('P', "ap"); num('T', "at"); break;
    case 593: { const bool x = c.find('X') != std::string::npos, y = c.find('Y') != std::string::npos; if (x || !y) { num('F', "fx"); num('D', "dx"); } if (y || !x) { num('F', "fy"); num('D', "dy"); } }
  }
}
void SimMarlin::exec(const std::string &c) {
  if (!wrap_ && !starts_with(c, "M7999") && !has_tail(c, " M105") && !has_tail(c, " M27")) trace_.push_back(c);
  const int code = atoi(c.c_str() + 1); const char L = c[0];
  auto num = [&](char k, double d) { const size_t p = c.find(k, 1); return p == std::string::npos ? d : atof(c.c_str() + p + 1); };
  const char *why = busy_reason();
  const size_t R = c.find(" R"); uint32_t id = 0; std::string rest;          // 主機指令：R<編號> 之後的部分
  if (L == 'M' && code >= 7992 && code <= 7998 && R == 5) { char *e; id = strtoul(c.c_str() + 7, &e, 10); while (*e == ' ') e++; rest = e; }
  auto no = [&](const char *w) { say(fmtf("XLB refused r=%u ", (unsigned)id) + w); say("ok"); };
  auto run = [&] { say(fmtf("XLB run r=%u", (unsigned)id)); wrap_ = id; };
  if (old_fw && (c[0] == 0x18 || (L == 'M' && code >= 7992 && code <= 7999))) { say("echo:Unknown command: \"" + c + "\""); say("ok"); return; }
  if (L == 'M') switch (code) {
    case 7999: seed((uint32_t)strtoul(c.c_str() + 7, nullptr, 10)); say(fmtf("XLB t=%u v=%d st=%s job=%u mask=%u homed=%d sd=%d mnt=%d plr=%d lev=%d cal=%d z=%.3f", (unsigned)strtoul(c.c_str() + 7, nullptr, 10), v2 ? 2 : 3, recover_ ? "recover" : sdprinting ? done_ ? "tail" : "print" : "idle", (unsigned)job_, (unsigned)canceled, trusted_, owner_, mounted_, plr_data_ && !job_active(), (int)set_["lev"], cal_.on ? cal_.gen : 0, set_["Z"])); break;
    case 7992: if (no_off) { say("echo:Unknown command: \"" + c + "\""); say("ok"); return; } if (panel_race) { panel_race = false; for (auto &x : sfn_map_) if (load(x.first)) { start(); break; } why = busy_reason(); } if (!why && serial_job) why = "job"; if (why) return no(why); if (n_ >= 50 || ns_ > 0 || bs_ > 0) return no("hot");
      run(); ok(); if (!no_kill) { killed = true; open_ = false; say("Error:Printer halted. kill() called!"); } return;
    case 7993: run(); check_command(rest); return exec(rest);
    case 7998: if (why) return no(why); run(); return exec(rest);
    case 7997: { char *e; const uint32_t j = rest[0] == 'J' ? strtoul(rest.c_str() + 1, &e, 10) : 0; if (!job_active() || recover_ || !j || j != job_) return no("job"); while (*e == ' ') e++; rest = e; run(); return exec(rest); }
    case 7994: if ((why = busy_reason(true))) return no(why); wrap_ = id; calibrate(rest); return;
    case 7995: { if (why) return no(why); const size_t p = rest.find('/'); std::string n; for (auto &x : sfn_map_) if (p != std::string::npos && lower(x.second) == lower(rest.substr(p + 1))) n = x.first;
      if (!mounted_) return no("nocard"); if (!load(n)) return no("open"); if (data_.size() != strtoul(rest.c_str() + 1, nullptr, 10)) { open_ = false; return no("size"); } run(); start(); break; }
    case 7996: { if (why) return no(why); if (rest.find('E') != std::string::npos) { if (n_ < 170) return no("cold"); run(); break; } if (!trusted_) return no("home"); run();
      const double d = num('Z', 0); double &z = set_["Z"]; z = d > 0 ? std::min(z + d, 161.0) : std::min(z, std::max(z + d, 0.0)); min_z_ = std::min(min_z_, z); break; }
    case 20: if (!mounted_) { say("echo:No media"); break; }
      say("Begin file list");
      if (DIR *p = opendir(dir_.c_str())) { while (dirent *e = readdir(p)) { const std::string n = e->d_name; const std::string lo = lower(n); if (n[0] == '.' || lo.find(".g") == std::string::npos) continue; struct stat st; stat((dir_ + "/" + n).c_str(), &st); std::string ascii; for (unsigned char ch : n) ascii += ch < 0x80 ? (char)ch : '\xb1'; say(sfn_of(n) + " " + std::to_string(st.st_size) + " " + ascii); } closedir(p); }
      say("End file list"); break;
    case 21: { const bool H = c.find('H') != std::string::npos; if (job_active()) { say("Error:SD busy: job active"); break; } if (owner_ == 2 && !H) { say("Error:SD busy: in use by USB host"); break; } if (H && refuse_m21h > 0) { refuse_m21h--; say("echo:No SD card"); break; } if (H && mounted_) break; mounted_ = true; owner_ = 1; say("echo:SD card ok"); break; }
    case 22: if (job_active()) { m22_while_open++; say("Error:SD busy: job active"); break; } if (plr_data_) { say("Error:SD busy: recovery pending"); break; } if (!mounted_) break; open_ = false; mounted_ = false; owner_ = c.find('H') != std::string::npos ? 2 : 0; say("echo:SD card released"); break;
    case 23: { std::string n = trim(c.substr(3)); if (!n.empty() && n[0] == '/') n.erase(0, 1); std::string real; for (auto &x : sfn_map_) if (lower(x.second) == lower(n)) real = x.first;
      open_ = false; if (load(real)) { say(fmtf("File opened: %s Size: %zu", n.c_str(), data_.size())); say("File selected"); } else say("open failed, File: " + n + "."); break; }
    case 24: std_paused_ = false; if (open_) start(); break;
    case 25: if (old_fw && !std_park) { if (sdprinting) { sdprinting = false; std_paused_ = true; } break; }
      if (sdprinting) { park(); own_ok_ = true; return; } break;
    case 211: say("echo:; Software endstops:"); say("echo:  M211 S1 ; ON"); say(fmtf("echo:  Min:  X%.2f Y%.2f Z0.00", origin, origin)); say(fmtf("  Max:  X%.2f Y%.2f Z250.00", origin + 235, origin + 222)); break;
    case 501: { const double z = set_["Z"]; set_ = eeprom_; set_["Z"] = z; say("echo:Hardcoded Default Settings Loaded"); break; }
    case 27: if (m27c && c.find('C') != std::string::npos) { if (open_) say("XLB file=/" + folder + sfn_); say("Current file: " + (open_ ? sfn_ + " " + file_ : "(no file)")); break; }
      if (!no_sd_auto && c.find('S') != std::string::npos) { sd_iv_ = num('S', 0) * 1000; break; }
      say(old_fw ? !(sdprinting || parked_ || (std_paused_ && !quiet_pause)) ? "Not SD printing" : fmtf("SD printing byte %u/%zu", pos_, data_.size()) : open_ ? fmtf("SD printing byte %u/%zu", pos_, data_.size()) : "Not SD printing"); break;
    case 30: { if (job_active()) { say("Error:busy"); break; } open_ = false; std::string f = trim(c.substr(3)); if (!f.empty() && f[0] == '/') f.erase(0, 1); bool ok = false; for (auto &x : sfn_map_) if (x.second == f) ok = !unlink((dir_ + "/" + x.first).c_str()); say(ok ? "File deleted:" + f : "Deletion failed, File: " + f + "."); break; }
    case 7991: break;                              // 收到時就處理了
    case 524: {                                    // 排隊的那一份。0.5.0 沒看到 J 就會停；現在後面還有別的字就不算
      const size_t p = c.find('J', 4); if (p != std::string::npos ? strtoul(c.c_str() + p + 1, nullptr, 10) == job_ : v2 || c == "M524") abort_print(); break; }
    case 600: if (open_ && sdprinting) { change(true, true); return; } break;
    case 701: if (ns_ < 170) ns_ = 170; job_change_ = false; own_ok_ = true; park_t_ = t_; parked_ = std::fabs(n_ - ns_) > 5 ? 17 : 14; return;
    case 702: if (ns_ < 170) ns_ = 170; job_change_ = false; own_ok_ = true; park_t_ = t_; parked_ = 18; return;
    case 303: parked_ = 20; park_t_ = t_; pid_c_ = 0; pid_n_ = num('C', 5); say("PID Autotune start"); return;
    case 420: if (no_tune) { say("echo:Unknown command: \"" + c + "\""); break; } if (c.find('S') != std::string::npos) set_["lev"] = num('S', 0);
      if (c.find('V') != std::string::npos) { if (!set_.count("mesh_z")) { say("echo:Invalid mesh."); break; } say("Bilinear Leveling Grid:"); say("       0      1      2      3"); for (int y = 0; y < 4; y++) { std::string row = fmtf(" %d", y); for (int x = 0; x < 4; x++) row += fmtf(" %+.3f", .04 * x - .03 * y + .012 * x * y); say(row); } say(""); }
      say(std::string("echo:Bed Leveling ") + (set_["lev"] ? "ON" : "OFF")); say("echo:Fade Height 10.00"); break;
    case 500: if (store_fail) { say("Error:Settings not stored"); break; } eeprom_ = set_; say("echo:Settings Stored (612 bytes; crc 1234)"); break;
    case 84: if (c.find('S') != std::string::npos) set_["timeout"] = num('S', 0); else trusted_ = false; break;
    case 851: if (c.find('Z') == std::string::npos) say(fmtf("  M851 X12.00 Y-30.00 Z%.2f ; (mm)", set_["z"])); else set_["z"] = num('Z', 0); break;
    case 900: if (no_tune) { say("echo:Unknown command: \"M900\""); break; } if (c.find('S') != std::string::npos) { slot_ = num('S', 0); break; } if (c == "M900") say(slot_ ? fmtf("Advance S1 K%.3f(S0 K%.3f)", set_["L"], set_["k"]) : fmtf("Advance S0 K%.3f(S1 K%.3f)", set_["k"], set_["L"])); else tune(c); break;
    case 593: if (no_tune) { say("echo:Unknown command: \"M593\""); break; } if (c == "M593") { say(fmtf("  M593 X F%.2f D%.2f", set_["fx"], set_["dx"])); say(fmtf("  M593 Y F%.2f D%.2f", set_["fy"], set_["dy"])); break; } tune(c); break;
    case 201: if (c == "M201") say(fmtf("  M201 X%.2f Y%.2f Z100.00 E5000.00", set_["ax"], set_["ay"])); else tune(c); break;
    case 204: if (c == "M204") say(fmtf("  M204 P%.2f R3000.00 T%.2f", set_["ap"], set_["at"])); else tune(c); break;
    case 412: if (c.find('S') == std::string::npos) say(std::string("echo:Filament runout ") + (runout_en_ ? "ON" : "OFF") + " ; Host handling OFF"); else runout_en_ = num('S', 0); break;
    case 413: if (c.find('S') == std::string::npos) say(fmtf("  M413 S%d ; %s", (int)set_["plr"], set_["plr"] ? "ON" : "OFF")); else set_["plr"] = num('S', 0); break;
    case 1000: if (!plr_data_) break; if (c.find('S') != std::string::npos) { say("echo:Power-loss recovery: M1000 to resume, M1000 C to cancel."); break; } if (plr_changed && c.find('C') == std::string::npos) { say("Error:Recovery file missing or changed"); break; } plr_data_ = false; if (c.find('C') == std::string::npos) { plr_lev_ = set_["lev"]; set_["lev"] = 0; last_plr_ = t_; set_["plr_resumed"] = 1; recover_ = true; new_job(); park_t_ = t_; say(fmtf("XLB plr=resume job=%u%s", (unsigned)job_, v2 ? "" : " v=3")); return; } else say(fmtf("XLB plr=cancel job=%u%s", (unsigned)job_, v2 ? "" : " v=3")); break;
    case 104: case 109: ns_ = num('S', 0); break;
    case 140: case 190: bs_ = num('S', 0); break;
    case 108: break;
    case 105: say("ok" + temps()); if (!wrap_) return; break;
    case 115: say("FIRMWARE_NAME:Marlin 2.1.3 (Dec 27 2026 07:14:00) SOURCE_CODE_URL:github.com/MarlinFirmware/Marlin PROTOCOL_VERSION:1.0"); say(no_sd_auto ? "Cap:AUTOREPORT_SD_STATUS:0" : "Cap:AUTOREPORT_SD_STATUS:1"); say(fmtf("Cap:EMERGENCY_PARSER:%d", (int)ep)); if (no_area) break; say(old_fw ? "area:{full:{min:{x:0.0000,y:0.0000,z:0.0000},max:{x:235.0000,y:222.0000,z:250.0000}},work:{min:{x:0.0000,y:0.0000,z:0.0000},max:{x:220.0000,y:210.0000,z:250.0000}}}" : "area:{full:{min:{x:0.0000,y:0.0000,z:0.0000},max:{x:125.0000,y:125.0000,z:165.0000}}}"); break;
    case 155: temp_iv_ = num('S', 0) * 1000; break;
    case 220: if (c.find('S') == std::string::npos) say(fmtf("FR:%d%%", feed_)); else feed_ = num('S', 100); break;
    case 221: if (c.find('S') == std::string::npos) say(fmtf("echo:E0 Flow: %d%%", flow_)); else flow_ = num('S', 100); break;
    case 486: { const int p = num('P', -1), u = num('U', -1); if (p >= 0 && p < 32) canceled |= 1u << p; if (u >= 0 && u < 32) canceled &= ~(1u << u); break; }
  }
  else if (L == 'G' && code == 28) { busy_until_ = t_ + home_ms; homes++; homed_ = trusted_ = true; set_["Z"] = 5; home_ok_ = true; return; }
  else if (L == 'G' && code == 30) { if (!homed_) { say("echo:Home XYZ First"); ok(); return; } set_["lev"] = 0; set_["Z"] = bed_at + gap + 5; say(fmtf("Bed X:62.50 Y:62.50 Z:%.3f", bed_at + gap + set_["z"])); }
  else if (L == 'G' && code == 29) { if (g29_fail) { set_["lev"] = 0; say("Error:Probing Failed"); } else { set_["lev"] = 1; set_["mesh_z"] = set_["z"]; set_["Z"] = 5; eeprom_ = set_; } }
  else if (L == 'G' && code == 1 && c.find('Z') != std::string::npos) set_["Z"] = num('Z', 0);
  ok();
}

void SimMarlin::step(unsigned ms) {
  std::lock_guard<std::mutex> l(m_);
  t_ += ms;
  if (killed) return;
  auto app = [&](double &v, double t, double k) { const double tgt = t > 0 ? t : 24; v += (tgt - v) * std::min(1.0, k * ms / 1000.0); };
  app(n_, ns_, 0.12 * std::max(1.0, rate_ / 20)); app(b_, bs_, 0.05 * std::max(1.0, rate_ / 20));
  if (recover_ && t_ - park_t_ > recover_ms) { end_recovery(); for (auto &x : sfn_map_) if (load(x.first)) { pos_ = 1; canceled = 0; starts++; extruded.clear(); sdprinting = true; break; } ok(); }
  if (recover_ && t_ - last_plr_ > 2000) { last_plr_ = t_; say(fmtf("XLB plr=resume job=%u%s", (unsigned)job_, v2 ? "" : " v=3")); }
  if (cal_.on && (!trusted_ || t_ - cal_.used > cal_timeout)) cal_end();
  if (stray_ok && !old_fw && t_ - last_ok_ > 700) { last_ok_ = t_; say("ok"); }
  if (parked_ == 15 && ran_out_ != asked_out_) { asked_out_ = ran_out_; next_prompt(); pause_line(); }
  { const char c = step_ch(); if (c != last_step_) { last_step_ = c; pause_line(); } else if (c && t_ - last_busy_ > 2000) pause_line(); }
  if (stall_) { if (t_ >= stall_) { stall_ = 0; slow_abort = 0; abort_print(); } }
  else if (parked_ >= 10) {
    const bool waiting = parked_ == 11 || parked_ == 12 || parked_ == 13 || parked_ == 15;
    if (parked_ < 20 && t_ - last_busy_ > 2000) { last_busy_ = t_; say(waiting ? "echo:busy: paused for user" : "echo:busy: processing"); }
    const unsigned d = t_ - park_t_;
    if (parked_ == 10 && d > 1500) { heat_asked_ = false; ask_insert(); }
    else if (parked_ == 11 && !heat_asked_ && d > heat_timeout) { heat_asked_ = true; next_prompt(); parked_ = 12; say("echo:Send M108 to heat nozzle"); say("//action:prompt_end"); say("//action:prompt_begin Heater Timeout"); say("//action:prompt_button Reheat"); say("//action:prompt_show"); }
    else if (parked_ == 13 && d > 3000) { reheat_seen = true; ask_insert(); }
    else if (parked_ == 14 && d > 1500) { purges++; next_prompt(); parked_ = 15; asked_out_ = ran_out_; say("//action:prompt_end"); say("//action:prompt_begin Paused"); say("//action:prompt_button PurgeMore"); say(ran_out_ ? "//action:prompt_button DisableRunout" : "//action:prompt_button Continue"); say("//action:prompt_show"); }
    else if (parked_ == 16 && d > 1000) { say("//action:prompt_end"); if (job_change_) { say("//action:resumed"); sdprinting = true; } parked_ = 0; if (own_ok_) ok(); }
    else if (parked_ == 17 && d > 2000) ask_insert();
    else if (parked_ == 18 && d > 2000) { parked_ = 0; ok(); }
    else if (parked_ == 20 && d > 2500) {
      park_t_ = t_; pid_c_++;
      if (pid_fail && pid_c_ == 2) { say("PID Autotune failed! timeout"); parked_ = 21; }
      else if (pid_c_ <= 2) { if (out && !mute) out(fmtf(" bias: %d d: 100 min: 208.10 max: 212.40", 120 + pid_c_)); say(temps()); }     // 真機前兩輪沒有換行
      else if (pid_c_ <= pid_n_) { say(" bias: 118 d: 118 min: 208.40 max: 211.90 Ku: 85.88 Tu: 30.10"); say(" Classic PID "); say(" Kp: 51.53 Ki: 3.42 Kd: 193.88"); }
      else { say("PID Autotune finished! Put the last Kp, Ki and Kd constants from below into Configuration.h"); say("#define DEFAULT_KP 51.53"); parked_ = 21; }
    }
    else if (parked_ == 21) { if (pid_end_partial.exchange(false) && out && !mute) out(" bias: 120 d: 100 min: 208.10 max: 212.40\n"); parked_ = 0; q_.clear(); ns_ = 0; ok(); }
  }
  else if (parked_) {
    if (t_ - last_busy_ > 2000) { last_busy_ = t_; say(parked_ == 1 ? "echo:busy: processing" : "echo:busy: paused for user"); }
    if (parked_ == 1 && t_ - park_t_ > 1500) { parked_ = 2; next_prompt(); park_t_ = t_; heat_asked_ = false; say("echo:Send M108 to resume"); say("//action:prompt_begin Nozzle Parked"); say("//action:prompt_show"); }
    if (parked_ == 2 && !heat_asked_ && t_ - park_t_ > heat_timeout) { heat_asked_ = true; next_prompt(); say("echo:Send M108 to heat nozzle"); }
    if (resume_) { resume_ = false; if (t_ - park_t_ > heat_timeout) { parked_ = 3; park_t_ = t_; reheat_seen = true; } else parked_ = 4; }
    if (parked_ == 3 && t_ - park_t_ > 8000) parked_ = 4;
    if (parked_ == 4) { parked_ = 0; sdprinting = true; say("//action:resumed"); if (own_ok_) ok(); }
  }
  else if (recover_) { if (t_ - last_busy_ > 1000) { last_busy_ = t_; say("echo:busy: processing"); } }
  else if (t_ < busy_until_) { if (!no_busy && t_ - last_busy_ > 1000) { last_busy_ = t_; say("echo:busy: processing"); } }
  else if (home_ok_) { home_ok_ = false; ok(); }
  else while (!q_.empty() && t_ >= busy_until_) { const std::string c = q_.front(); q_.erase(q_.begin()); if (!c.empty()) { check_command(c); exec(c); if (recover_ || parked_) break; } }
  if (pend_abort_ && !parked_) { pend_abort_ = false; abort_print(); }
  if (sdprinting && !stall_) {
    acc_ += rate_ * ms;
    while (acc_ >= 1 && pos_ < data_.size()) {
      const char ch = data_[pos_++]; acc_ -= 1;
      if (ch != '\n' && ch != '\r') { curline_ += ch; continue; }
      curline_.resize(std::min({curline_.size(), curline_.find(';'), (size_t)95})); curline_.erase(0, curline_.find_first_not_of(' '));
      if (curline_[0] == 'N') { size_t p = 1 + (curline_[1] == '+' || curline_[1] == '-'); while (isdigit((unsigned char)curline_[p])) p++; while (curline_[p] == ' ') p++; curline_.erase(0, p); }
      if (curline_[0] == 'M') { const char *q = curline_.c_str() + 1; while (*q == ' ') q++; int v = 0; const char *d = q; while (isdigit((unsigned char)*q) && v < 99999) v = v * 10 + *q++ - '0'; if (q != d && v == 486) object(q); }
      if (curline_ == "M600") { curline_.clear(); change(false, true); break; }                 // 寫在檔案裡的換線
      if (starts_with(curline_.c_str(), "M593") || starts_with(curline_.c_str(), "M900") || starts_with(curline_.c_str(), "M201") || starts_with(curline_.c_str(), "M204")) tune(curline_);
      else if (starts_with(curline_.c_str(), "M104") || starts_with(curline_.c_str(), "M109")) ns_ = atof(curline_.c_str() + 6);
      else if (starts_with(curline_.c_str(), "M140") || starts_with(curline_.c_str(), "M190")) bs_ = atof(curline_.c_str() + 6);
      else if (starts_with(curline_.c_str(), "G1 X") && curline_.find('E') != std::string::npos && !(active_ >= 0 && active_ < 32 && (canceled >> active_ & 1))) extruded[active_]++;
      curline_.clear();
    }
    if (pos_ >= data_.size() && !done_) { done_ = true; say("Done printing file"); busy_until_ = 0; }
    else if (done_) { sdprinting = open_ = false; ns_ = bs_ = 0; }
  }
  if (temp_iv_ && t_ - last_temp_ >= temp_iv_) { last_temp_ = t_; say(temps()); }
  if (sd_iv_ && t_ - last_sd_ >= sd_iv_) { last_sd_ = t_; say((old_fw ? sdprinting || parked_ || (std_paused_ && !quiet_pause) : open_) ? fmtf("SD printing byte %u/%zu", pos_, data_.size()) : "Not SD printing"); }
}
