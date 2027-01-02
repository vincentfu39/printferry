#include "printer.h"
#include "util.h"
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace xlb {

static constexpr uint32_t REPLY_TIMEOUT = 10000;
using Lock = std::unique_lock<std::mutex>;
// 「Current file: 」後面整段剛好是 (no file) 才是沒有開著檔案；檔名裡也可能有這幾個字
static bool no_file(const CmdResult &r) { for (auto &l : r.lines) { const size_t p = l.find("Current file:"); if (p != std::string::npos && trim(l.substr(p + 13)) == "(no file)") return true; } return false; }

bool CmdResult::has(const char *sub) const {
  for (auto &l : lines) if (l.find(sub) != std::string::npos) return true;
  return false;
}
std::string CmdResult::why() const {
  switch (status) {
    case CmdStatus::Ok: return "完成";
    case CmdStatus::Offline: return "印表機沒有連線";
    case CmdStatus::NotSent: return "印表機正在忙，指令沒有送出";
    case CmdStatus::Parked: return "暫停中印表機不接受這個指令，請先繼續列印";
    case CmdStatus::Pending: return "已送出，印表機忙完會執行";
    case CmdStatus::Error: return refused == "unsupported" ? "這台印表機的韌體沒有這個功能" : "印表機回報錯誤";
    case CmdStatus::NoReply: return "印表機沒有回應";
    case CmdStatus::OldFirmware: return "印表機韌體太舊，請先更新「USB 寫入 SD 卡」版韌體";
    case CmdStatus::Refused:
      if (refused == "blind") return "有一段時間沒聽到印表機，不確定還是不是同一次列印，沒有執行。請看印表機螢幕";
      if (refused == "job") return "印表機正在列印或列印已經換了一個，沒有執行";
      if (refused == "plr" || refused == "recovering") return "請先處理斷電前沒印完的列印";
      if (refused == "queue") return "印表機正在執行螢幕上的操作，請稍後再試";
      if (refused == "home") return "位置不確定，請先歸零";
      if (refused == "cold") return "噴頭還不夠熱";
      if (refused == "hot") return "印表機還在加熱，或噴頭還沒降到 50°C 以下，沒有關電源";
      if (refused == "open") return "印表機打不開這個檔案";
      if (refused == "size") return "SD 卡上的檔案大小和清單不同，請重新讀取檔案清單";
      if (refused == "nocard") return "印表機沒有讀到 SD 卡";
      if (refused == "cal") return "正在校正床面，請先完成或結束";
      if (refused == "probe") return "感測器量不到床面中央，請檢查接近開關";
      if (refused == "low") return "已經靠近床面，請改用較小的移動";
      if (refused == "range") return "超出校正範圍";
      if (refused == "moved" || refused == "nocal") return "校正已經中斷（有人操作過印表機，或位置不再可靠），請重新開始";
      if (refused == "level") return "重新調平沒有完成，沒有存檔，仍使用原本的高度";
      if (refused == "store") return "印表機存檔失敗，仍使用原本的高度";
      if (refused == "flash") return "印表機存不了設定，關機後設定可能會遺失。請先不要列印，重新校正一次";
      return "印表機沒有執行，請看最新的狀態";
  }
  return "";
}

void Printer::log(char dir, const std::string &t) {
  log_.push_back({++seq_, dir, t.size() > 200 ? t.substr(0, 200) : t});
  if (log_.size() > 300) log_.pop_front();
}

std::vector<Printer::LogLine> Printer::log_since(uint32_t seq, size_t max) const {
  Lock l(m_);
  auto it = log_.end(); size_t n = 0;
  while (n < max && it != log_.begin() && std::prev(it)->seq > seq) { --it; n++; }
  return std::vector<LogLine>(it, log_.end());      // 只複製要的那幾行
}

PState Printer::state() const {
  Lock l(m_); PState r = s_;
  if (s_.link == Link::Std && s_.ready && s_.job != Job::Unknown) r.blind = (stale() || blind_) && !(s_.job == Job::Idle && cur_ && cur_->kind == Kind::Idle) ? 2 : s_.job == Job::Paused && wait_blind_ && waiting() ? 1 : 0;
  // 按過停止，但它停在同一個位置：正在加熱或做完手上的動作
  r.settling = s_.link == Link::Std && ((cut_ && ms_() - cut_sent_ > CUT_SEND) || (recheck_ && ms_() - recheck_at_ > CUT_SEND));      // 平常一下子就好，不用說
  r.halting = s_.link == Link::Std && slow_stop();
  return r;
}

void Printer::clear_pause() {
  s_.step = 0; s_.prompt = 0; s_.ask = 0; ask_key_.clear(); s_.parked = s_.resuming = false; s_.fil = Fil::None;
  s_.runout = s_.runout_open = s_.fil_load = false; answered_ = -1;
}

void Printer::connected() { Lock l(m_); relink(); }
void Printer::relink() {
  const uint32_t ep = s_.epoch + 1;
  drop_all(CmdStatus::Offline);
  const bool panic = s_.panic && !s_.halted;     // 緊急停止還沒確認就斷線：警告留著、也不能操作，但不知道現在在印什麼，所以不自動再送
  s_ = PState(); s_.connected = true; s_.epoch = ep; s_.panic = s_.panic_ask = panic_hold_ = panic; if (panic) new_confirm(); s_.runouts = runouts_; ask_key_.clear(); dirty_ = true;
  buf_.clear(); quiet_ = 0; panic_m29_ = false; last_hello_ = last_temp_ = last_sd_ = last_status_ = 0;
  if (cut_) cut_wait_ = true;
  odd_ = gap_ = gap_run_ = doubt_ = auto_ = false; ver_odd_ = 0; see(); stop_job_ = 0;
  done_seen_ = stop_requested_ = idle_seen_ = greeted_ = our_pause_ = need_m29_ = saving_ = std_wait_ = has_bed_ = false; hold_ = 0; cancel_at_ = 0; chk_.reset(); pausing_ = NoPause; answered_ = -1; unsync(); gen_++;
  cv_.notify_all();
}

void Printer::disconnected() {
  Lock l(m_);
  drop_all(CmdStatus::Offline);
  saving_ = s_.unsure = s_.cut = s_.stopping = false; if (cut_) cut_wait_ = true; hold_ = 0; s_.temp_at = 0;
  s_.connected = s_.ready = s_.has_temp = s_.plr = s_.homed = s_.recover = false; s_.cal = 0; s_.job = Job::Unknown; s_.media = -1; s_.sd = 0; s_.job_id = 0;
  clear_pause(); s_.pid = PidRun(); unsync(); gen_++;
  cv_.notify_all();
}

void Printer::drop_all(CmdStatus st) {
  if (cur_) { finish(st); unsync(); }
  for (auto &c : q_) { c->st = Cmd::Done; c->res.status = st; }
  q_.clear();
  cv_.notify_all();
}

void Printer::finish(CmdStatus st) {
  if (!cur_) return;
  if (cur_->name == "M303") {
    if (pid_cancel_ && st == CmdStatus::Ok) moved_on();
    pid_cancel_ = 0;
    if (s_.pid.st == PidRun::Running) { s_.pid.st = PidRun::Failed; s_.pid.why = st == CmdStatus::Ok ? "已取消" : "印表機沒有回應"; }
    unsync();                                  // Marlin 結束校正時會清掉收到的資料，ok 數量不固定
  }
  if (st == CmdStatus::Ok && cur_->res.status == CmdStatus::Error) st = CmdStatus::Error;
  if (st == CmdStatus::Ok && s_.link == Link::Std) std_done(*cur_);
  if (st == CmdStatus::Ok && s_.link == Link::Ok && cur_->name == "M7992") s_.off_done = true;
  else if (cur_->name == "M25" && st != CmdStatus::NoReply && !cur_->retry) pausing_ = NoPause;      // 沒有回答的話可能已經暫停了，繼續留意
  if (cut_) { asked_at_ = ms_(); unsync(); }      // 手上的指令做完，才輪到後面的查詢
  cur_->st = Cmd::Done; cur_->res.status = st;
  cur_.reset();
  s_.busy.clear();
  cv_.notify_all();
}

bool Printer::assume_idle(uint32_t confirm) {
  Lock l(m_);
  if (!s_.connected || s_.panic || !s_.unsure || !confirm || confirm != s_.confirm) return false;
  idle_seen_ = true; end_job(false, end_why()); return true;
}

void Printer::std_done(const Cmd &c) {
  if (c.text == "M110 N0") { numbered_ = true; line_n_ = 0; return; }
  // 印表機說沒在列印。只有它說檔案關了才算結束：暫停中的列印不能當成閒置，否則歸零會撞到工件
  if (c.internal && c.text == "M27 C" && (s_.job == Job::Printing || s_.job == Job::Paused) && !done_seen_) {
    if (no_file(c.res)) { idle_seen_ = true; end_job(false, end_why()); return; }
    const bool open = c.res.has("Current file:");
    if (open) { open_tries_ = 0; s_.unsure = false; }
    else if (++open_tries_ < 3) { open_at_ = ms_(); push_internal("M27 C"); return; }      // 檔名那一行可能漏掉了
    if (s_.job == Job::Printing) { panel_ = open ? 'f' : '?'; push_internal("M27"); }      // 剛開始列印時，較早的「沒在列印」可能晚到，所以再問一次
    else if (!open) look();      // 不會說檔名的版本：是停掉了還是暫停中看不出來，停止的指令也可能沒送到。要人看過才知道
    return;
  }
  if (c.text == "M27 C" && s_.job == Job::Unknown) {
    if (no_file(c.res)) { idle_seen_ = true; end_job(false, ""); } else look();
    return;
  }
  if (c.name == "G28" && c.text == "G28") s_.homed = true;
  else if (c.name == "M84" || c.name == "M18") s_.homed = false;
  else if (c.name == "M486" && c.text.size() > 6) {
    const int i = atoi(c.text.c_str() + 6);
    if (i >= 0 && i < 32) { if (c.text[5] == 'P') s_.mask |= 1u << i; else if (c.text[5] == 'U') s_.mask &= ~(1u << i); }
  }
  else if (c.name == "M23") { open_size_ = 0; for (auto &l : c.res.lines) { const size_t p = l.find("Size: "); if (p != std::string::npos) open_size_ = strtoul(l.c_str() + p + 6, nullptr, 10); } }
  // 檔案一開始通常在加熱，這段時間問不到進度；自己開始的就直接當作列印中，才能馬上停止
  else if (c.name == "M24" && s_.job == Job::Idle && c.kind == Kind::Idle && open_size_) { std_start(0, open_size_, JobEvent::Started); open_size_ = 0; }
  else if (c.name == "M24" && s_.job == Job::Paused) { s_.job = Job::Printing; our_pause_ = s_.resuming = s_.unsure = false; moved_on(); }
  // 收到 ok 的當下就記成暫停。等到下一行才記，中間的「Not SD printing」會被當成印完了
  else if (c.name == "M25" && pausing_ && s_.job == Job::Printing && c.job == s_.job_id) {
    if (done_seen_) { pausing_ = NoPause; our_pause_ = false; push_internal("M27"); }      // 送到之前就印完了，暫停沒有作用
    else std_paused();
  }
  else if (c.name == "M25" && s_.resuming && s_.job == Job::Paused) { s_.job = Job::Printing; our_pause_ = false; s_.resuming = false; moved_on(); }     // 停車等待的那種暫停：繼續之後 M25 才回 ok
}

void Printer::std_paused() { s_.job = Job::Paused; gap_run_ = false; pause_at_ = ms_(); pause_seen_ = false; pausing_ = NoPause; panel_ = 0; drop_pause(CmdStatus::Ok); }
// 還沒送出的暫停不用送了：已經暫停，或要求的人不等了。留著的話，有人在印表機上按繼續之後又會被它暫停
// only：只收回這一個。等的這段時間列印可能換了，不能收回下一個列印的
void Printer::drop_pause(CmdStatus st, const CmdP &only) {
  bool any = false;
  for (auto it = q_.begin(); it != q_.end();) if (only ? *it == only : (*it)->name == "M25" && (*it)->job == s_.job_id) { (*it)->st = Cmd::Done; (*it)->res.status = st; it = q_.erase(it); any = true; } else ++it;
  if (any) cv_.notify_all();
}
void Printer::std_start(uint32_t pos, uint32_t size, JobEvent::Type t) {
  if (!++local_job_) ++local_job_;
  odd_ = gap_ = gap_run_ = doubt_ = s_.stopping = false; see(); if (cut_) cut_wait_ = true;
  chk_.reset(); cancel_at_ = 0; s_.unsure = false; s_.job_id = local_job_; s_.mask = 0; our_pause_ = false; pausing_ = NoPause; panel_ = 0; s_.job = Job::Printing; s_.pos = pos; s_.size = size; done_seen_ = stop_requested_ = false; stop_job_ = 0; open_tries_ = 0; open_at_ = 0; ev_.push_back({t, false, "", s_.job_id, 0, 0, s_.epoch});
}

// 一般 Marlin 的緊急解析器不看檢查碼：線斷在「N6 M」，接回來時剛好剩下另一行最後的「112」，就會停機。
// 它看到「N+6」就不理這一行，佇列則把 +6 當成 6。只有真的要它馬上處理的（urgent）才寫成「N6」
static std::string numbered(uint32_t n, const std::string &t, bool urgent) {
  std::string b = fmtf(urgent ? "N%u " : "N+%u ", (unsigned)n) + t; uint8_t cs = 0; for (unsigned char c : b) cs ^= c;
  return b + fmtf("*%u", cs);
}
std::string Printer::number(const std::string &t, bool urgent) { return numbered(++line_n_, t, urgent); }
// 強化版：每一行都有 CRC，兩段殘缺的字接在一起不會被當成指令，見韌體 xlb_frame.h。舊的印表機會當成後面多了幾個字
std::string Printer::framed(const std::string &t) {
  std::string o;
  for (size_t p = 0, e; p < t.size(); p = e + 1) {
    e = t.find('\n', p); if (e == std::string::npos) e = t.size();
    uint16_t crc = 0xFFFF; for (size_t i = p; i < e; i++) { crc ^= (uint16_t)((uint8_t)t[i] << 8); for (int k = 0; k < 8; k++) crc = crc & 0x8000 ? crc << 1 ^ 0x1021 : crc << 1; }
    o += t.substr(p, e - p) + fmtf("*%04x\n", crc);
  }
  return o;
}

// 還不知道版本（剛接上，或那幾個字被雜訊弄壞）就兩種都送：都帶著編號，看不懂的那一種不會有作用
std::string Printer::either(const std::string &v3, const std::string &v2) const { return s_.ver >= 3 ? v3 : s_.ver ? v2 : "\x18" + framed(v3) + "\x18" + v2; }

Printer::CmdP Printer::make(const std::string &line, Kind k, uint32_t job) {
  auto c = std::make_shared<Cmd>(); c->text = line; c->kind = k; c->job = job;
  c->name = line.substr(0, line.find(' '));
  return c;
}
// 實際送出的內容。M7994–M7996 本身就會檢查狀態，其他的包進對應的指令裡
std::string Printer::wire(const Cmd &c) {
  const std::string r = fmtf(" R%u ", (unsigned)c.id);
  if (c.kind == Kind::Status) return fmtf("M7999 T%u", (unsigned)c.id);
  if (c.kind == Kind::Job) return "M7997" + r + fmtf("J%u ", (unsigned)c.job) + c.text;
  if (c.kind == Kind::Any) return "M7993" + r + c.text;
  if (c.name == "M7992" || c.name == "M7994" || c.name == "M7995" || c.name == "M7996") return c.name + r + (c.text.size() > 6 ? c.text.substr(6) : "");
  return "M7998" + r + c.text;
}

void Printer::push_internal(const char *t) {
  for (auto &c : q_) if (c->text == t) return;
  if (cur_ && cur_->text == t && cur_->st == Cmd::Queued) return;     // 已送出的那個可能是在狀態改變之前問的
  auto c = make(t, !strcmp(t, "M7999") ? Kind::Status : Kind::Any); c->internal = true;
  q_.push_back(c);
}

CmdResult Printer::wait_done(Lock &l, const CmdP &c, uint32_t wait_ms) {
  CmdResult r;
  const uint64_t end = ms_() + wait_ms;
  while (c->st != Cmd::Done) {
    const uint64_t now = ms_();
    const bool parked = s_.parked && c->st == Cmd::Queued;
    if (now >= end || parked) {
      if (c->st == Cmd::Queued) {
        for (auto it = q_.begin(); it != q_.end(); ++it) if (*it == c) { q_.erase(it); break; }
        r.status = parked ? CmdStatus::Parked : CmdStatus::NotSent;
        return r;
      }
      r = c->res; r.status = CmdStatus::Pending; if (c->kind == Kind::Idle && (c->name == "M7995" || c->name == "M24")) late_ = c;
      return r;
    }
    cv_.wait_for(l, std::chrono::milliseconds(std::min<uint64_t>(end - now, 200)));
  }
  return c->res;
}

Printer::Late Printer::late_start() const {
  Lock l(m_);
  if (late_ && late_->st != Cmd::Done) return Late::Waiting;
  const CmdStatus st = late_ ? late_->res.status : CmdStatus::NoReply;
  if (st == CmdStatus::Ok) return Late::Started;
  if (st != CmdStatus::NoReply && st != CmdStatus::Offline) return Late::Not;
  return s_.ready && s_.link != Link::Unknown && !resync_ && s_.job == Job::Idle ? Late::Not : Late::Waiting;      // 斷線或沒回答：等它再說一次自己是閒置
}

static bool guarded_ok(const PState &s, CmdResult &r) {
  if (s.link != Link::Unknown) return true;
  r.status = !s.connected || !s.ready ? CmdStatus::Offline : CmdStatus::NotSent;
  return false;
}
CmdResult Printer::submit(const CmdP &c, uint32_t wait_ms) {
  Lock l(m_); held_wait(l, c->kind);
  CmdResult r;
  if (!s_.connected || !s_.ready || s_.halted || s_.panic || (cut_ && (cut_wait_ || s_.cut)) || (c->kind != Kind::Any && !guarded_ok(s_, r))) return r;
  if (c->epoch && c->epoch != s_.epoch) return r;
  if (s_.parked) { r.status = CmdStatus::Parked; return r; }
  if (blocked(c->kind)) { r.status = CmdStatus::NotSent; return r; }
  if (c->kind == Kind::Job && !c->job) { r.status = CmdStatus::NotSent; return r; }
  if (s_.link == Link::Std && c->kind == Kind::Idle) c->limit = ms_() + wait_ms;      // 一般 Marlin 歸零、調平時不一定會說自己在忙
  q_.push_back(c);
  cv_.notify_all();
  return wait_done(l, c, wait_ms);
}
CmdResult Printer::cmd(const std::string &line, uint32_t wait_ms) { return submit(make(line), wait_ms); }
CmdResult Printer::idle_cmd(const std::string &line, uint32_t wait_ms, uint32_t epoch) { auto c = make(line, Kind::Idle); c->epoch = epoch; return submit(c, wait_ms); }      // epoch：只給這一次連線，中間斷過線就不送
CmdResult Printer::list_find(const std::string &sfn, uint32_t wait_ms) { auto c = make("M20", Kind::Idle); c->only = lower(sfn) + " "; return submit(c, wait_ms); }
CmdResult Printer::job_cmd(uint32_t job, const std::string &line, uint32_t wait_ms) { return submit(make(line, Kind::Job, job), wait_ms); }

bool Printer::refresh(uint32_t wait_ms) {
  Lock l(m_);
  if (!s_.ready || s_.parked || s_.halted || s_.panic || saving_ || hold_) return false;
  const uint32_t ep = s_.epoch;
  if (s_.link == Link::Std) {                    // 只有 M27 可以問
    auto c = make("M27"); c->internal = true; q_.push_front(c); cv_.notify_all(); const uint64_t end = ms_() + wait_ms;
    if (!wait_done(l, c, wait_ms).ok()) return false;
    while (s_.job == Job::Unknown && !s_.unsure && s_.epoch == ep && s_.connected && ms_() < end) cv_.wait_for(l, std::chrono::milliseconds(50));      // 正在確認有沒有開著的檔案
    return s_.epoch == ep && s_.job != Job::Unknown;
  }
  auto c = make("M7999", Kind::Status); c->internal = true; q_.push_front(c);
  cv_.notify_all();
  return wait_done(l, c, wait_ms).ok() && s_.epoch == ep;
}

// 剛接上或上次沒送成功時，印表機可能還留著半行。\x18 讓新韌體丟掉它，指令才不會黏在後面。
// 只看有沒有真的送成功，不看印表機說了什麼：它可能在我們送出任何東西之前就先開口。
bool Printer::transmit(const std::string &t, bool urgent, Mark mark, const std::function<bool()> &still) {
  std::string s, tail; uint32_t ep; bool framing;
  if (mark != Mark::No) {
    bool save; { Lock l(m_); save = s_.link != Link::Ok && !cut_saved_; if (save) cut_saved_ = true; }      // 強化版韌體看得懂 \x18，會丟掉半行，不用記
    if (save) {      // 寫入要一點時間，這段時間印表機可能重開或換了列印，所以寫完才確認要不要送
      const bool ok = !on_cut || on_cut(true);
      Lock l(m_); s_.no_mark = !ok; if (!ok) { cut_saved_ = false; log('!', "這塊板子的儲存空間寫不進去"); if (mark == Mark::Need) return false; }
    }
  }
  {
    Lock l(m_);
    if (!s_.connected || (still && !still()) || (!urgent && rx_only())) return false;
    ep = s_.epoch;
    if (mark != Mark::No && s_.link != Link::Ok) { cut_ = true; cut_wait_ = s_.cut = false; cut_seen_ = cut_sent_ = asked_at_ = ms_(); cut_pos_ = 0; if (t.find("M108") == std::string::npos) cut_stop_ = true;
      cut_id_ = 0; if (mark == Mark::Need) { if (!++token_) ++token_; cut_id_ = token_; cut_n_ = 1; tail = probe_line(); }
      for (auto it = q_.begin(); it != q_.end();) if (held((*it)->kind)) { (*it)->st = Cmd::Done; (*it)->res.status = CmdStatus::NotSent; it = q_.erase(it); } else ++it;
      cv_.notify_all(); }
    // 送出去了不代表印表機收完整了（UART 的線可能剛好斷了）：強化版每次都先叫它丟掉半行
    if (s_.link != Link::Std) s = urgent && s_.link == Link::Unknown ? "\x18\n" : "\x18"; else if (dirty_ || urgent || mark != Mark::No) s = "\n";      // 一般 Marlin：前一行可能只到一半，它會不理到下一個換行為止，所以停止之類的指令一定先換行
    framing = (s_.link == Link::Unknown || (s_.link == Link::Ok && (s_.ver >= 3 || !s_.ver || starts_with(t, "M112")))) && t[0] != 0x18;      // 緊急停止一律帶著 CRC：每一版都看得懂，版本弄錯了也有效
    // 只有緊急停止才用 Mark::Try。不能看內容有沒有 M112：螢幕訊息和檔名裡也可能有這幾個字
    // 可能換成了強化版而沒聽到它重開：它聽過帶 CRC 的查詢之後，只認帶 CRC 的。兩種都送，是哪一種都會停
    if (s_.link == Link::Std && mark == Mark::Try) tail = "\x18\n" + framed("M112") + tail;
    dirty_ = true;                                 // 送完才算數
  }
  s += (framing ? framed(t) : t) + tail;
  const bool ok = send_(s.data(), s.size());
  Lock l(m_);
  if (ok && s_.epoch == ep) dirty_ = false;
  return ok;
}
// 停止的後半段沒送到的話，這裡的換行會讓它生效，所以只能在剛送出的那一下子送：不可能這麼快就換了一個列印或另一個等人的畫面
void Printer::probe() {
  std::lock_guard<std::mutex> x(tx_m_); std::string t;
  { Lock l(m_); if (!s_.connected || s_.halted || !probing() || ms_() - cut_sent_ < 200u * cut_n_) return; cut_n_++; t = probe_line(); }
  send_(t.data(), t.size());
}
bool Printer::send_now(const char *t, const char *shown, uint32_t gen, uint32_t ask, uint32_t job) {
  std::lock_guard<std::mutex> x(tx_m_);
  auto still = [&] { return !s_.panic && !(gen && gen != gen_) && !(ask && ask != s_.ask) && !lost() && !(job && (s_.job_id != job || s_.job != Job::Paused || !waiting() || stale() || blind_ || wait_blind_)); };
  { Lock l(m_); if (!s_.connected || !still()) return false; log('>', shown); }
  return transmit(t, true, Mark::Need, still);
}

bool Printer::stop_print(uint32_t job) {
  std::string t = "M524"; uint32_t ep, g, id;
  std::lock_guard<std::mutex> x(tx_m_);         // 查詢不能插在「記下停止」和「送出」中間
  {
    Lock l(m_);
    if (!s_.ready || s_.panic || (s_.job != Job::Printing && s_.job != Job::Paused && !s_.recover)) return false;
    if (stale() || (s_.link == Link::Std && (lost() || blind_))) return false;      // 不知道現在印的是哪一個
    if (job && (job != s_.job_id || odd_ || (doubt_ && s_.link == Link::Std && s_.job == Job::Printing))) return false;      // 可能已經換了一次列印：問清楚再說
    const bool held = s_.link == Link::Std && (std_wait_ || (cur_ && cur_->name == "M25" && s_.job == Job::Paused));
    // 正停著等人按確認時也只送停止，不先送 M108 代按：後半段要是沒送到，印表機就會自己開始加熱、擠料或接著印
    if (s_.link != Link::Std && !s_.job_id) return false;                // 還不知道是哪一次列印；印表機每 2 秒會說一次
    // 有緊急解析器的版本看得懂帶行號的；沒有的只認得原本的樣子
    else if (s_.ep == 1 && numbered_) t = number("M524", true);
    // 指令本身帶著列印編號：就算晚到，也停不到下一個列印
    // 只送到一半的 M524 接上後面的字，還是會被當成「停止目前的列印」；M7991 沒有完整的編號就什麼都不做
    if (s_.link != Link::Std) t = either(fmtf("M7991 J%u", (unsigned)s_.job_id), fmtf("M524 J%u", (unsigned)s_.job_id));
    drop_all(CmdStatus::NotSent);
    stop_job_ = id = s_.job_id; open_tries_ = 0; open_at_ = 0; ep = s_.epoch;
    stop_requested_ = true; stop_at_ = ms_(); quiet_ = stop_at_ + 500; clear_pause(); unsync(); g = ++gen_;
    s_.stopping = held; doubt_ = true; gap_run_ = gap_;      // 之前中斷過、後來又看到它往前印的，和這次停止無關
    log('>', s_.ver >= 3 ? "M7991" : "M524");
  }
  // M524 由 Marlin 的緊急解析器立即處理，暫停或加熱中也有效
  if (transmit(t + "\n", true, Mark::Need, [&] { return s_.epoch == ep && gen_ == g && s_.job_id == id && (s_.link != Link::Std || ((s_.job == Job::Printing || s_.job == Job::Paused) && !stale() && !blind_)); })) return true;
  Lock l(m_); if (s_.epoch == ep && s_.job_id == id) { stop_requested_ = s_.stopping = doubt_ = false; stop_job_ = 0; quiet_ = 0; }      // 沒送出去：還是原來的列印
  return false;
}

// M25 會停在 M125 裡直到使用者確認才回 ok，所以看狀態、不等 ok
CmdStatus Printer::pause_print(uint32_t wait_ms, uint32_t job) {
  Lock l(m_); const uint32_t was = s_.job_id; held_wait(l, Kind::Job); if (!job) job = was;      // 等的時候換了一次列印，不能暫停到新的
  if (!s_.ready || s_.panic || s_.job != Job::Printing) return CmdStatus::Offline;
  CmdResult g; if (!guarded_ok(s_, g)) return g.status;
  if (!s_.job_id || (job && job != s_.job_id) || blocked(Kind::Job)) return CmdStatus::NotSent;
  // 網頁和 Home Assistant 可能同時要求：同一次列印只送一個，大家等同一個結果
  CmdP c; if (cur_ && cur_->name == "M25" && cur_->job == s_.job_id) c = cur_; else for (auto &x : q_) if (x->name == "M25" && x->job == s_.job_id) c = x;
  const bool mine = !c;
  if (mine) {
    c = make("M25", Kind::Job, s_.job_id); q_.push_front(c);
    // 上一個已經送出但沒有回答：印表機可能早就暫停了，這件事不能因為又按一次就忘記
    c->retry = s_.link == Link::Std && pausing_ == PauseSent;
    our_pause_ = true; if (!c->retry) { std_wait_ = false; pausing_ = s_.link == Link::Std ? PauseQueued : NoPause; }
  }
  cv_.notify_all();
  const uint64_t end = ms_() + wait_ms;
  for (;;) {
    // 標準模式：回了 ok，或停車後說在等人，才算真的暫停（有些版本會說 //action:paused，那邊會直接改狀態）
    if (s_.link == Link::Std && s_.job == Job::Printing && c->st != Cmd::Done && c->run && std_wait_ && !done_seen_) std_paused();      // 回 ok 的那種在收到時就記好了
    if (s_.link == Link::Std && s_.job == Job::Printing && c->st == Cmd::Done && c->res.ok()) return CmdStatus::Offline;      // 已經印完或已經繼續
    if (s_.link == Link::Std && s_.job == Job::Printing && c->job == s_.job_id && c->st == Cmd::Done && !c->res.ok() && !(c->retry && c->res.status == CmdStatus::NotSent)) our_pause_ = false;
    if (s_.job == Job::Paused) { drop_pause(CmdStatus::Ok); return CmdStatus::Ok; }
    if (s_.job != Job::Printing) return CmdStatus::Offline;
    if (c->st == Cmd::Done && c->res.status != CmdStatus::Ok) return c->res.status;
    if (ms_() >= end) {
      if (c->st != Cmd::Queued) return CmdStatus::Pending;
      if (!mine) return CmdStatus::Pending;
      if (!c->retry && c->job == s_.job_id) { our_pause_ = false; pausing_ = NoPause; }
      drop_pause(CmdStatus::NotSent, c);          // 一起等的人也要知道沒有送出
      return CmdStatus::NotSent;
    }
    cv_.wait_for(l, std::chrono::milliseconds(100));
  }
}

// 只在印表機說「正在等你按繼續」時回答，並帶上問題編號；印表機已經換到別的問題就不會生效
CmdStatus Printer::resume_print(uint32_t wait_ms, uint32_t job) {
  Lock l(m_);
  if (!job) job = s_.job_id;
  const uint64_t end = ms_() + wait_ms;
  while (s_.link != Link::Std && s_.ready && s_.job == Job::Paused && s_.fil == Fil::None && !s_.resuming && s_.step != 'p' && s_.step != 'h') {
    if (ms_() >= end) return CmdStatus::NotSent;
    cv_.wait_for(l, std::chrono::milliseconds(100));
  }
  if (s_.job_id != job || s_.panic) return CmdStatus::Offline;                      // 等待期間列印已經換了一個
  if (!s_.ready || s_.job != Job::Paused) return s_.job == Job::Printing ? CmdStatus::Ok : CmdStatus::Offline;
  if (s_.link == Link::Std) {
    if (stale() || lost()) return CmdStatus::NotSent;
    if (s_.stopping || stop_requested_) return CmdStatus::Refused;      // 停止送出去了，還不知道有沒有收到
    if ((cur_ && cur_->name == "M25") || (our_pause_ && std_wait_)) {      // 這台的暫停會停車並等人確認；有緊急解析器才能代按
      if (s_.ep == 0 || blind_ || wait_blind_) return CmdStatus::Parked;      // 分不出現在等的是不是原來那個畫面
      const std::string t = (s_.ep == 1 && numbered_ ? number("M108", true) : "M108") + "\n";
      s_.resuming = true; unsync(); const uint32_t g = gen_;      // M108 自己也會回一個 ok，之後要重新對齊
      l.unlock(); const bool sent = send_now(t.c_str(), "M108", g, 0, job); l.lock();
      if (!sent) { if (gen_ == g) s_.resuming = false; return CmdStatus::NoReply; }
    }
    else {
      if (!our_pause_ && s_.panel_wait) return CmdStatus::Parked;
      if (held(Kind::Job)) return CmdStatus::NotSent;
      auto c = make("M24", Kind::Job, s_.job_id); q_.push_back(c); cv_.notify_all();
      const CmdResult r = wait_done(l, c, wait_ms);
      if (!r.ok()) return r.refused == "blind" ? CmdStatus::NotSent : r.status;
    }
    while (s_.job == Job::Paused && ms_() < end) cv_.wait_for(l, std::chrono::milliseconds(100));
    return s_.job == Job::Printing ? CmdStatus::Ok : s_.job == Job::Paused ? CmdStatus::Pending : CmdStatus::Offline;
  }
  if (s_.fil != Fil::None || !s_.prompt) return CmdStatus::NotSent;
  if (s_.resuming) return CmdStatus::Pending;
  const std::string a = either(fmtf("M7991 P%d S1", s_.prompt), fmtf("M876 S1 P%d", s_.prompt));
  const uint32_t g = gen_;
  answered_ = s_.prompt; answered_at_ = ms_(); s_.resuming = true; unsync();
  const uint32_t p = s_.ask;
  l.unlock();
  const bool sent = send_now((a + "\n").c_str(), a.c_str(), g, p);
  l.lock();
  if (!sent) { if (gen_ == g) { s_.resuming = false; answered_ = -1; } return CmdStatus::NoReply; }
  while (s_.job == Job::Paused && s_.fil == Fil::None && ms_() < end) cv_.wait_for(l, std::chrono::milliseconds(100));
  return s_.job == Job::Printing ? CmdStatus::Ok : s_.job == Job::Paused ? CmdStatus::Pending : CmdStatus::Offline;
}

// prompt、ask 是使用者按下按鈕時畫面上那一題；印表機已經換了一題（例如線材剛好用完）就不送
CmdStatus Printer::filament_answer(Fil expect, bool more, int prompt, uint32_t ask) {
  Lock l(m_);
  if (!s_.ready || s_.panic) return CmdStatus::Offline;
  if (s_.fil != expect || (expect != Fil::Heat && expect != Fil::Insert && expect != Fil::Ask) || answered_ == s_.prompt || !prompt || prompt != s_.prompt || !ask || ask != s_.ask) return CmdStatus::NotSent;
  const int n = expect == Fil::Ask && more ? 0 : 1; const std::string a = either(fmtf("M7991 P%d S%d", s_.prompt, n), fmtf("M876 S%d P%d", n, s_.prompt));
  const uint32_t g = gen_; const int p = s_.prompt;
  answered_ = p; answered_more_ = expect == Fil::Ask && more; answered_at_ = ms_(); unsync();
  s_.fil = expect == Fil::Heat ? Fil::Heating : expect == Fil::Insert || answered_more_ ? Fil::Feed : Fil::Resume;     // 畫面立刻換到下一步
  l.unlock();
  if (send_now((a + "\n").c_str(), a.c_str(), g, ask)) return CmdStatus::Ok;
  l.lock(); if (gen_ == g && s_.ask == ask && answered_ == p) { answered_ = -1; s_.fil = expect; }
  return CmdStatus::NoReply;
}

CmdResult Printer::start_idle(const std::string &line) { return start_long(make(line, Kind::Idle)); }
CmdResult Printer::start_job(uint32_t job, const std::string &line) { return start_long(make(line, Kind::Job, job)); }
CmdResult Printer::start_any(const std::string &line) { return start_long(make(line)); }

CmdResult Printer::start_long(const CmdP &c) {
  Lock l(m_); held_wait(l, c->kind);
  CmdResult g;
  if (!s_.connected || !s_.ready || s_.halted || s_.panic || !guarded_ok(s_, g)) return g;
  if (s_.parked) { g.status = CmdStatus::Parked; return g; }
  if (blocked(c->kind)) { g.status = CmdStatus::NotSent; return g; }
  q_.push_back(c);
  cv_.notify_all();
  const uint64_t end = ms_() + 8000;
  while (c->st != Cmd::Done && !c->run && ms_() < end && !(c->st == Cmd::Queued && s_.parked)) cv_.wait_for(l, std::chrono::milliseconds(100));
  if (c->st == Cmd::Queued) {
    for (auto it = q_.begin(); it != q_.end(); ++it) if (*it == c) { q_.erase(it); break; }
    g.status = s_.parked ? CmdStatus::Parked : CmdStatus::NotSent;
    return g;
  }
  if (c->st == Cmd::Done) return c->res;
  g.status = c->run ? CmdStatus::Ok : CmdStatus::Pending;       // 印表機說開始了才算成功
  return g;
}

void Printer::pid_begin(int temp, int cycles) { Lock l(m_); pid_cancel_ = 0; s_.pid = PidRun(); if (!temp) return; s_.pid.st = PidRun::Running; s_.pid.temp = temp; s_.pid.cycles = cycles; }
bool Printer::pid_abort() {
  std::string t; CmdP c;
  std::lock_guard<std::mutex> x(tx_m_);
  // 一般 Marlin 的 M108 會回答任何一個正在等人的畫面：已經在印東西、或有一段時間沒聽到它，就不能送
  auto still = [&] { return s_.pid.st == PidRun::Running && !s_.panic && cur_ && cur_ == c && c->st == Cmd::Sent && (s_.link != Link::Std || (s_.job == Job::Idle && (!lost() || pid_more_) && !pid_blind_ && ms_() - s_.last_rx <= 4500)); };      // 校正中每 2 秒會說一次溫度
  {
    Lock l(m_); c = cur_;
    if (!c || c->name != "M303" || !still()) return false;
    t = s_.link == Link::Std ? "M108" : either(fmtf("M7991 R%u", (unsigned)c->id), fmtf("M108 R%u", (unsigned)c->id));      // 強化版只取消這一次校正；晚到也不會打斷之後的加熱，所以可以重送
    log('>', t);
  }
  const uint64_t at = ms_();
  if (!transmit(t + "\n", true, Mark::Need, still)) return false;      // 沒送出去就不自動重送，要人再按一次
  Lock l(m_); if (cur_ == c) { if (!pid_cancel_) pid_cancel_ = at; pid_sent_ = at; pid_more_ = false; }
  return true;
}

bool Printer::panic_clear(uint32_t confirm) { Lock l(m_); if (!s_.connected || !s_.panic || !panic_hold_ || !confirm || confirm != s_.confirm) return false; s_.panic = s_.panic_ask = panic_hold_ = false; if (s_.unsure || s_.cut) new_confirm(); return true; }

void Printer::hold_tx() { Lock l(m_); cut_ = cut_wait_ = cut_saved_ = true; }
bool Printer::cut_clear(uint32_t confirm) {
  Lock l(m_); if (!s_.connected || !s_.cut || s_.panic || !confirm || confirm != s_.confirm) return false;
  if (cur_) finish(CmdStatus::NoReply);
  uncut(); unsync(); dirty_ = true; last_hello_ = 0; cv_.notify_all(); return true;
}

bool Printer::emergency() {
  std::string t = "M112\n";
  std::lock_guard<std::mutex> x(tx_m_);
  {
    Lock l(m_); if (!s_.connected) return false;
    // 存檔中的 Marlin 不理沒有編號的 M112：先關檔。關好之前送到的也會被丟掉，所以 step() 會一直重送到看見停機
    if (s_.link == Link::Std && (saving_ || hold_ || need_m29_)) panic_m29_ = true;
    if (panic_m29_) t = "M112\nM29\nM112\n";
    s_.panic = !s_.halted; s_.panic_ask = panic_hold_ = false; panic_at_ = panic_from_ = ms_(); panic_job_ = s_.job_id; panic_known_ = s_.job == Job::Printing || s_.job == Job::Paused; panic_end_ = done_seen_ = false; if (s_.unsure) new_confirm(); saving_ = need_m29_ = false; hold_ = 0;      // 傳檔到此為止，不會再開始列印
    drop_all(CmdStatus::Offline); unsync(); gen_++; log('>', "M112");
  }
  return transmit(t, true, Mark::Try);
}

void Printer::end_job(bool ok, const std::string &why) {
  if (s_.job == Job::Printing || s_.job == Job::Paused) ev_.push_back({JobEvent::Ended, ok, why, s_.job_id, s_.pos, s_.size, s_.epoch});
  s_.job = Job::Idle; blind_ = recheck_ = false; blind_asked_ = 0; s_.unsure = false; s_.pos = s_.size = 0; clear_pause(); run_open_ = false; s_.busy.clear(); s_.panel_wait = s_.stopping = our_pause_ = std_wait_ = false; pausing_ = NoPause; panel_ = 0; odd_ = gap_ = gap_run_ = doubt_ = false;
  if (s_.link == Link::Std) { s_.job_id = 0; s_.mask = 0; }
  done_seen_ = stop_requested_ = false; stop_job_ = 0; open_tries_ = 0;
}

static bool val(const std::string &l, const char *key, uint32_t &v) {       // 找「 key=數字」
  const std::string k = std::string(" ") + key + "=";
  const size_t p = l.find(k);
  if (p == std::string::npos || !isdigit((unsigned char)l[p + k.size()])) return false;
  v = strtoul(l.c_str() + p + k.size(), nullptr, 10);
  return true;
}

// XLB pause step=i chg=1 id=12 out=0 run=0 act=2 job=… mask=…
void Printer::on_pause(const std::string &l) {
  s_.ready = true;
  const size_t p = l.find("step="); const char st = p == std::string::npos || p + 5 >= l.size() ? 0 : l[p + 5];
  if (!st || !strchr("-kupihwlar", st) || (p + 6 < l.size() && l[p + 6] != ' ')) { log('!', "看不懂的暫停狀態：" + l); return; }     // 寧可不動作，也不要猜
  last_pause_ = ms_();
  if (st == '-') { clear_pause(); run_open_ = false; push_internal("M7999"); return; }      // 結束了；列印有沒有繼續由狀態回報決定
  uint32_t chg = 0, id = 0, out = 0, run = 0, act = 0, job = 0, mask = 0;
  if (!val(l, "chg", chg) || !val(l, "id", id) || !val(l, "act", act) || !val(l, "job", job) || !val(l, "mask", mask)) return;
  val(l, "out", out); val(l, "run", run); { uint32_t v = 0; val(l, "v", v); saw(v); }
  if (stop_requested_) { if (ms_() - stop_at_ < 20000) return; stop_requested_ = false; }      // 停止沒有送到：回到實際狀態
  if (act >= 2 && s_.job_id != job && (s_.job == Job::Printing || s_.job == Job::Paused)) end_job(done_seen_, done_seen_ ? "" : "在印表機上停止");
  s_.link = Link::Ok; s_.step = st; s_.parked = true; s_.job_id = job; s_.mask = mask;
  if ((int)id != s_.prompt) { s_.prompt = id; answered_ = -1; }
  // 編號、步驟或列印換了就是新的一題。插線材時感測器會跳動，問題沒變，所以只有詢問出料時才看它
  const std::string key = fmtf("%u %c %u %u %u", (unsigned)id, st, (unsigned)chg, (unsigned)job, (unsigned)(st == 'a' && out));
  if (key != ask_key_) { ask_key_ = key; if (!++ask_) ++ask_; s_.ask = ask_; }
  if (!run) run_open_ = false;
  else if (!run_open_ || run_job_ != job) { run_open_ = true; run_job_ = job; s_.runouts = ++runouts_; }
  const bool waiting = st == 'p' || st == 'h' || st == 'i' || st == 'a';
  // 回答了但印表機兩輪都還在問同一題：沒收到，讓使用者再按一次
  if (waiting && answered_ == s_.prompt && ms_() - answered_at_ > 5000) { answered_ = -1; s_.resuming = false; }
  if (!waiting && !chg && st != 'k') s_.resuming = true;
  if (act >= 2 && (s_.job == Job::Printing || s_.job == Job::Unknown || s_.job == Job::Idle)) {
    if (s_.job != Job::Printing) { ev_.push_back({JobEvent::Found, false, "", s_.job_id, 0, 0, s_.epoch}); done_seen_ = false; }
    s_.job = Job::Paused;
  }
  s_.fil_load = chg && !act;
  s_.runout = run; s_.runout_open = out;
  const bool done = answered_ == s_.prompt;                              // 已回答，還沒換到下一步
  s_.fil = !chg ? Fil::None : st == 'h' ? (done ? Fil::Heating : Fil::Heat) : st == 'w' ? Fil::Heating : st == 'i' ? (done ? Fil::Feed : Fil::Insert)
    : st == 'l' ? Fil::Feed : st == 'a' ? (done ? answered_more_ ? Fil::Feed : Fil::Resume : Fil::Ask) : st == 'r' ? Fil::Resume : Fil::Unload;
}

// XLB t=5 v=3 st=print job=… mask=… homed=1 sd=1 mnt=1 plr=0 lev=1 z=5.000
void Printer::on_status(const std::string &l) {
  uint32_t t = 0, v;
  if (val(l, "t", t) && cut_ && cut_id_ && t == cut_id_) { uncut(); unsync(); }
  if (!t || !cur_ || cur_->kind != Kind::Status || cur_->id != t) return;              // 過期的回報不算
  // 版本看不懂、太舊，或和之前知道的不同：可能是雜訊。弄錯的話印表機會聽不懂，連停止都沒有用，所以再問一次才算
  if (!val(l, "v", v)) v = 0;
  if ((v < 2 || (s_.ver && s_.ver != v)) && ver_odd_ != v + 1) { ver_odd_ = v + 1; finish(CmdStatus::NoReply); unsync(); return; }
  if (!v) { finish(CmdStatus::NoReply); unsync(); return; }
  ver_odd_ = 0;
  if (cur_->mark == mark_) resync_ = false;
  s_.ver = v;
  if (v < 2) { s_.link = Link::Std; s_.ready = true; finish(CmdStatus::Ok); return; }
  s_.link = Link::Ok; s_.ready = true; last_status_ = ms_(); s_.status_seq++;
  finish(CmdStatus::Ok);
  const uint32_t before = s_.job_id;
  const bool same = val(l, "job", v) && v == before;
  if (val(l, "mask", v)) s_.mask = v;
  s_.homed = val(l, "homed", v) && v; s_.leveling = val(l, "lev", v) && v; s_.plr = val(l, "plr", v) && v;
  if (val(l, "sd", v)) s_.sd = v;
  s_.cal = val(l, "cal", v) ? v : 0;
  if (val(l, "mnt", v)) s_.media = v;
  const size_t z = l.find(" z="); if (z != std::string::npos) s_.z = atof(l.c_str() + z + 3);
  const size_t p = l.find(" st="); const std::string st = p == std::string::npos ? "" : l.substr(p + 4, l.find(' ', p + 4) - p - 4);
  s_.recover = st == "recover";
  uint32_t job = before; val(l, "job", job);
  if (st == "idle") { idle_seen_ = true; end_job(done_seen_, done_seen_ ? "" : stop_requested_ ? "手動停止" : "在印表機上停止"); s_.job_id = job; return; }
  if (s_.recover) { s_.job_id = job; return; }
  if (stop_requested_ && same && ms_() - stop_at_ < 20000) return;                                   // 停止已送出，等它變成閒置
  if (job && job == fin_job_ && s_.job != Job::Printing) { s_.job_id = job; s_.job = Job::Printing; done_seen_ = true; return; }      // 已經記成印完了，只是還在收尾
  const bool active = s_.job == Job::Printing || s_.job == Job::Paused;
  if (active && !same) end_job(done_seen_, done_seen_ ? "" : "在印表機上停止");      // 沒看到結束就換了一次列印
  s_.job_id = job; if (st != "pause") run_open_ = false;
  const Job j = st == "pause" ? Job::Paused : Job::Printing;
  if (!active || !same) { done_seen_ = stop_requested_ = false; s_.error.clear(); ev_.push_back({idle_seen_ ? JobEvent::Started : JobEvent::Found, false, "", s_.job_id, 0, 0, s_.epoch}); }
  s_.job = j;
}

void Printer::rx(const char *d, size_t n) {
  Lock l(m_);
  if (!s_.connected) return;                     // 斷線前後的殘留資料，不能算成新的狀態
  if (s_.link == Link::Std && s_.last_rx) {
    if (stale()) { blind_ = wait_blind_ = true; blind_asked_ = 0; }
    if (cur_ && cur_->name == "M303" && ms_() - s_.last_rx > 4500) { pid_blind_ = true; cur_->deadline = ms_() + 120000; }
  }
  s_.last_rx = ms_();
  for (size_t i = 0; i < n; i++) {
    const char c = d[i];
    if (c == '\n' || c == '\r') { if (!buf_.empty()) { handle_line(buf_); buf_.clear(); } }
    else if (buf_.size() < 512) buf_ += c;
  }
  cv_.notify_all();
}

void Printer::parse_temp(const char *s) {
  // " T:25.00 /0.00 B:24.00 /0.00 @:0 B@:0"
  float a, b;
  const char *t = strstr(s, "T:"), *bd = strstr(s, "B:");
  last_temp_ = ms_();
  // 線路雜訊會弄壞數字：每一項都看得懂、合理才算收到新的溫度，否則舊的數字會被當成現在的
  auto get = [&](const char *p) { int e = 0; return sscanf(p + 2, "%f /%f%n", &a, &b, &e) == 2 && (!p[2 + e] || p[2 + e] == ' ') && std::isfinite(a) && std::isfinite(b) && a > -60 && a < 600 && b >= 0 && b < 600; };
  if (!t || !get(t)) return;
  const float n = a, ns = b;
  if (bd ? !get(bd) : has_bed_) return;
  if (bd) { has_bed_ = true; s_.bed = a; s_.bed_set = b; }
  s_.nozzle = n; s_.nozzle_set = ns; s_.has_temp = true; s_.temp_at = last_temp_;
}

void Printer::handle_line(const std::string &raw) {
  const std::string l = trim(raw);
  if (l.empty()) return;
  const char *s = l.c_str();
  const uint64_t now = ms_();

  const bool is_ok = !strncmp(s, "ok", 2) && (l.size() == 2 || s[2] == ' ');
  const bool temp = strstr(s, "T:") && strstr(s, " /") && strstr(s, "@:");
  // 前幾輪的 bias 後面沒有換行，可能和溫度回報黏在同一行，所以要先看
  if (s_.pid.st == PidRun::Running) {
    if (strstr(s, " bias:") || !strncmp(s, "bias:", 5)) { s_.pid.cycle++; pid_blind_ = false; pid_more_ = true; }
    const char *kp = strstr(s, "Kp:"), *ki = strstr(s, "Ki:"), *kd = strstr(s, "Kd:");
    if (kp && ki && kd) { s_.pid.p = atof(kp + 3); s_.pid.i = atof(ki + 3); s_.pid.d = atof(kd + 3); }
    if (strstr(s, "PID Autotune finished!")) s_.pid.st = PidRun::Done;
    else if (const char *f = strstr(s, "PID Autotune failed!")) {
      s_.pid.st = PidRun::Failed;
      s_.pid.why = strstr(f, "timeout") ? "加熱太慢，超過時間" : strstr(f, "too high") ? "溫度衝得太高" : "印表機不接受這個設定";
    }
    if (cur_ && cur_->name == "M303" && !pid_blind_) cur_->deadline = now + 30000;      // 校正中不會回報忙碌，只有溫度
  }
  if (temp) {
    parse_temp(s);
    if (!is_ok) { auto_ = true; return; }             // 自動回報不進紀錄
  }
  if (saving_) {                    // 正在經序列埠寫檔：只看這幾種回答
    if (is_ok || !strncmp(s, "Resend:", 7) || !strncmp(s, "Error:", 6)) save_rx_ = now;
    if (is_ok) save_ok_++;
    else if (!strncmp(s, "Resend:", 7)) save_resend_ = atoll(s + 7);
    else if (!strncmp(s, "Writing to file", 15)) save_open_ = true;
    else if (!strncmp(s, "Done saving file", 16)) save_closed_ = true;
    else if (strstr(s, "open failed") || strstr(s, "error writing")) save_bad_ = true;
    else if (strstr(s, "checksum mismatch")) save_cs_++;
    if (is_ok || !strncmp(s, "Resend:", 7) || strstr(s, "busy: ") || (!strncmp(s, "Error:", 6) && strstr(s, "Last Line"))) return;
  }
  // 帶行號的指令沒有完整送到：印表機沒有執行，重新對齊之後再送一次
  if (!saving_ && s_.link == Link::Std && !strncmp(s, "Resend:", 7)) {
    if (cur_ && cur_->kind == Kind::Status) { finish(CmdStatus::NoReply); last_hello_ = now; }
    else if (cur_ && cur_->st == Cmd::Sent) {
      auto c = cur_;
      if (++c->again > 3) finish(CmdStatus::NoReply);
      else { if (c->name == "M25" && pausing_ && !c->retry) pausing_ = PauseQueued; cur_.reset(); c->res = CmdResult(); c->run = false; c->st = Cmd::Queued; if (c->text != "M110 N0") q_.push_front(c); }
    }
    unsync(); return;
  }
  if (is_ok) {
    // 新韌體用編號確認，ok 可能是別人的指令造成的，不採用。舊韌體只有 ok 可以看
    if (temp && cur_ && cur_->run) cur_->res.lines.push_back(l);            // M105 的內容就在 ok 這一行
    if (!cur_ || s_.link != Link::Std || (cur_->kind == Kind::Status && !cur_->run)) return;      // 對齊用的查詢要先看到自己的編號
    s_.ready = true; if (cur_->kind == Kind::Status) { if (cur_->mark == mark_) resync_ = false; last_status_ = now; }
    if (cur_ && !cur_->internal) log('<', temp ? l : "ok");
    if (temp && cur_) cur_->res.lines.push_back(l);
    const bool ours = cur_->kind == Kind::Idle && cur_->run;
    finish(CmdStatus::Ok); if (ours && s_.job == Job::Idle) blind_ = false;      // 安靜的那段時間都在做我們的這個指令
    return;
  }

  if (!strncmp(s, "XLB ", 4)) {
    if (!strncmp(s, "XLB pause ", 10)) { on_pause(l); if (cur_) cur_->deadline = now + REPLY_TIMEOUT; return; }
    if (!strncmp(s, "XLB t=", 6)) { on_status(l); return; }
    if (!strncmp(s, "XLB plr=", 8)) {                    // 立刻更新：恢復期間印表機不會回答排隊的查詢，但要能停止
      uint32_t j = 0; val(l, "job", j);
      s_.recover = !strncmp(s + 8, "resume", 6);
      { uint32_t v = 0; val(l, "v", v); saw(v); }
      if (s_.recover) { s_.ready = true; s_.plr = false; s_.link = Link::Ok; s_.job_id = j; }      // 會重複說，剛接上的板子也能停止
      if (cur_) cur_->deadline = now + REPLY_TIMEOUT;
      push_internal("M7999");
      return;
    }
    if (!cur_) return;
    uint32_t r = 0;
    if (val(l, "r", r)) {
      if (r != cur_->id || cur_->kind == Kind::Status) return;             // 逾時或重開之前的指令
      cur_->deadline = now + REPLY_TIMEOUT;
      if (!strncmp(s, "XLB run ", 8)) cur_->run = true;
      else if (!strncmp(s, "XLB done ", 9)) { if (!cur_->internal) log('<', "ok"); finish(CmdStatus::Ok); }
      else if (!strncmp(s, "XLB refused ", 12)) {
        const size_t w = l.find(' ', 12); cur_->res.refused = w == std::string::npos ? "" : l.substr(w + 1);
        if (!cur_->internal) log('<', "印表機拒絕：" + cur_->res.refused);
        finish(CmdStatus::Refused); push_internal("M7999");
      }
    }
    else if (cur_->run) cur_->res.lines.push_back(l);
    return;
  }

  unsigned a, b;
  if (sscanf(s, "SD printing byte %u/%u", &a, &b) == 2) {
    last_sd_ = now; panel_ = 0;
    if (cur_ && cur_->text == "M27") cur_->res.lines.push_back(l);
    if ((s_.job == Job::Printing || s_.job == Job::Paused) && s_.size) {
      const bool other = b != s_.size, back = a < s_.pos;
      if (other || back) { panic_end_ = true; cut_n_ = 3; }      // 可能換了一次列印：緊急停止不再自動重送
      if (s_.link != Link::Std) { if (other) { push_internal("M7999"); return; } }
      else if (other || (back && (gap_ || blind_ || ours())) || (gap_run_ && ours())) {
        if (!odd_) { odd_ = true; push_internal("M27"); return; }
        const bool fin = done_seen_; end_job(fin, fin ? "" : end_why()); if (a < b) std_start(a, b, JobEvent::Started);
        return;
      }
      odd_ = gap_ = false; if (s_.job == Job::Printing) doubt_ = false;
      if (cut_stop_) { cut_still_ = a == cut_pos_; cut_pos_ = a; }
      fresh();
    }
    if (s_.job == Job::Printing || s_.job == Job::Paused) {
      // 標準模式沒有「繼續了」的回報：暫停一陣子後位置又往前走，就是有人在印表機上按了繼續
      if (s_.link == Link::Std && s_.job == Job::Paused && !pause_seen_) { pause_seen_ = true; pause_pos_ = a; }      // 之前知道的位置比真的停下來的地方早，不能拿來比
      else if (s_.link == Link::Std && s_.job == Job::Paused) { if (now - pause_at_ > 4000 && a > pause_pos_) { s_.job = Job::Printing; our_pause_ = s_.resuming = std_wait_ = false; moved_on(); } else pause_pos_ = a; }
      if (pausing_ == PauseSent && a > s_.pos && !(cur_ && cur_->name == "M25")) pausing_ = NoPause;      // 還在往前印：沒有暫停成功
      s_.pos = a; s_.size = b; s_.unsure = false; open_tries_ = 0; blind_ = recheck_ = false; if (s_.job == Job::Printing && pausing_ == NoPause) wait_blind_ = false;
    }
    else if (s_.link == Link::Std) {                    // 舊韌體只能靠這個看進度
      // 剛取消就看到位置：可能是關檔之前的最後一次回報。再問一次，還在印才是新的列印；問清楚之前也不能當成閒置
      if (a && cancel_at_ && now - cancel_at_ < 5000 && s_.job == Job::Idle) { s_.job = Job::Unknown; idle_seen_ = false; chk_ = make("M27"); chk_->internal = true; q_.push_back(chk_); }
      else if (a && chk_ && chk_->st != Cmd::Done && cur_ != chk_) {}      // 還沒問：都可能是關檔之前留下來的
      else if (a && a < b && !stop_requested_) { std_start(a, b, idle_seen_ || chk_ ? JobEvent::Started : JobEvent::Found); }
      else if (!a && s_.job == Job::Unknown) ask_open();      // 檔案開著但還沒開始，或停在最前面
    }
    else if (a) { s_.pos = a; s_.size = b; push_internal("M7999"); }      // 從螢幕開始列印了？以狀態回報為準
    return;
  }
  if (!strncmp(s, "Not SD printing", 15)) {
    cut_still_ = false;
    // 停止確認得很快，問進度卻拖了很久（那次的回答掉了）：這段時間也可能開始印又暫停了
    if (s_.link == Link::Std && recheck_ && now - recheck_at_ > 1000) blind_ = true;
    // 之前沒在列印，中間有一段沒聽到：可能有人開始印又暫停了，有些版本暫停時也這樣說。確定沒有開著的檔案才算閒置
    if (s_.link == Link::Std && s_.job == Job::Idle && blind_) { s_.job = Job::Unknown; idle_seen_ = false; }
    if (s_.job != Job::Printing) recheck_ = false;
    last_sd_ = now; gap_ = true; if (s_.job == Job::Printing) gap_run_ = true;
    fresh();
    if (chk_ && (cur_ == chk_ || chk_->st == Cmd::Done)) chk_.reset();
    if (s_.link == Link::Std && !done_seen_ && !stop_requested_ && s_.job == Job::Printing && pausing_ == PauseSent) { if (!(cur_ && cur_->name == "M25")) std_paused(); }      // 有些版本暫停時也這樣說，不能當成結束
    else if (s_.link == Link::Std && !done_seen_ && s_.job == Job::Paused) ask_closed(stop_requested_ ? 400 : 4000);      // 可能有人在印表機上停掉了，或停止的指令沒送到
    else if (s_.link == Link::Std && (!idle_seen_ || s_.unsure) && s_.job == Job::Unknown) ask_open();      // 剛接上：有些版本暫停時也這樣說，先問有沒有開著的檔案
    else if (s_.link == Link::Std && s_.job == Job::Printing && !done_seen_) {
      if (panel_) { const bool odd = panel_ == '?'; std_paused(); s_.unsure = false; if (odd) look(); }      // 太舊的版本不會說檔名：先保留這次列印，要人看過才知道
      else ask_closed(0);
    }      // 可能是在印表機上按了暫停：問清楚之前還算列印中
    else if (s_.link == Link::Std) { idle_seen_ = true; end_job(done_seen_, done_seen_ ? "" : end_why()); }
    else if (s_.job != Job::Idle && !s_.parked) push_internal("M7999");   // 收尾時換線也會這樣回報，不能直接當成結束
    if (cur_ && cur_->text == "M27") cur_->res.lines.push_back(l);
    return;
  }
  if (strstr(s, "busy: ")) {
    s_.ready = true; busy_at_ = now; if (strstr(s, "paused for user")) pid_blind_ = true;      // 校正不會等人：已經是別的事
    std_wait_ = strstr(s, "paused for user") || (std_wait_ && strstr(s, "input"));
    s_.panel_wait = s_.link == Link::Std && strstr(s, "paused for user") && !our_pause_;
    s_.busy = strstr(s, "paused for user") ? "等待你在印表機上確認" : strstr(s, "input") ? "等待輸入" : "處理中";
    if (cur_) cur_->deadline = now + REPLY_TIMEOUT;
    return;
  }

  // 印表機還停在寫檔狀態（上次傳到一半，這塊板子重開了）：先請它關檔
  if (!saving_ && s_.link != Link::Ok && strstr(s, "hecksum with line number")) { need_m29_ = true; if (s_.panic && !panic_hold_) panic_m29_ = true; return; }
  if (!saving_ && s_.link != Link::Ok && !strncmp(s, "Error:", 6) && strstr(s, "Last Line")) return;      // 接著會說要重送
  const bool hello = strstr(s, "Unknown command: ") && strstr(s, "M7999 T");
  if (!hello) log('<', l);
  // 開始執行之後的內容才是這個指令的回應
  if (cur_) { if ((cur_->run || s_.link == Link::Std) && cur_->res.lines.size() < 600 && (cur_->only.empty() || strstr(s, "file list") || strstr(s, "o media") || starts_with(lower(l), cur_->only.c_str()))) cur_->res.lines.push_back(l); cur_->deadline = now + REPLY_TIMEOUT; }

  if (s_.link == Link::Std && strstr(s, "Send M108")) std_wait_ = true;
  if (hello) {                      // 一般的 Marlin 不認得這個查詢，但會原樣說出編號，正好用來對齊
    // 停止之後的查詢：前面的都收完整了。同一個查詢送過幾次，後面還會有幾個 ok，所以要用新的編號重新對齊
    if (cut_ && cut_id_ && strtoul(strstr(s, "M7999 T") + 7, nullptr, 10) == cut_id_) { uncut(); unsync(); }
    if (cur_ && cur_->kind == Kind::Status && strtoul(strstr(s, "M7999 T") + 7, nullptr, 10) == cur_->id) { s_.link = Link::Std; s_.ready = true; cur_->run = true; }
    return;
  }
  // 強化版韌體包在裡面執行的指令也會這樣說，接著仍然回「完成」
  if ((s_.link == Link::Std || (s_.link == Link::Ok && cur_ && cur_->run && !starts_with(cur_->name, "M799"))) && strstr(s, "Unknown command: ") && cur_ && cur_->st == Cmd::Sent && strstr(s, cur_->name.c_str())) { cur_->res.status = CmdStatus::Error; cur_->res.refused = "unsupported"; }
  if (s_.link == Link::Ok && cur_ && cur_->st == Cmd::Sent && starts_with(cur_->name, "M799") && strstr(s, "Unknown command: ") && strstr(s, cur_->name.c_str())) { finish(CmdStatus::OldFirmware); return; }
  if (!strcmp(s, "start")) {
    end_job(false, "印表機重新啟動");
    s_.pid = PidRun(); s_.plr = s_.homed = s_.recover = false; s_.sd = 0; s_.cal = 0; s_.job_id = 0; s_.link = Link::Unknown; s_.ver = 0; auto_ = false; ver_odd_ = 0; see(); s_.epoch++; gen_++; unsync(); greeted_ = false;
    uncut(); fin_job_ = 0;                       // 重開之後，收到一半的指令也不見了
    s_.halted = s_.panic = s_.panic_ask = panic_hold_ = s_.off_done = false; s_.ready = false; panic_m29_ = false; s_.error.clear(); s_.message.clear(); s_.media = -1;
    idle_seen_ = false; s_.job = Job::Unknown; saving_ = need_m29_ = s_.unsure = false; hold_ = 0;      // 重開之後不在存檔狀態，之前在等的也作廢
    drop_all(CmdStatus::NoReply);
    last_hello_ = now;                 // 給它一點時間開機
  }
  else if (!strncmp(s, "Error:", 6)) {
    s_.error = trim(l.substr(6));
    if (cur_ && (cur_->run || s_.link == Link::Std)) cur_->res.status = CmdStatus::Error;
    if (strstr(s, "halted") || strstr(s, "kill()")) {
      halt();
    }
  }
  else if (!strncmp(s, "//action:", 9)) {
    const char *x = s + 9;
    if (!strcmp(x, "cancel")) panic_end_ = true;
    if (!strncmp(x, "notification ", 13)) s_.message = x + 13;
    else if (s_.link == Link::Std && !strncmp(x, "pause", 5) && s_.job == Job::Printing) std_paused();
    else if (s_.link == Link::Std && !strncmp(x, "resume", 6) && s_.job == Job::Paused) { s_.job = Job::Printing; our_pause_ = s_.resuming = s_.panel_wait = std_wait_ = s_.unsure = false; moved_on(); }
    else if (s_.link == Link::Std && !strcmp(x, "cancel")) { end_job(false, end_why()); cancel_at_ = now; fresh(); }
    else if (!strcmp(x, "poweroff")) halt();
  }
  else if (!strncmp(s, "Done printing file", 18)) { done_seen_ = true; cut_n_ = 3;      // 停止之後的查詢到此為止，就算下一行又看起來正常
    push_internal(s_.link == Link::Std ? "M27" : "M7999"); }
  else if (strstr(s, "SD card ok")) { s_.media = 1; s_.cards++; }
  else if (strstr(s, "SD card released") || strstr(s, "No SD card") || strstr(s, "No media") || strstr(s, "SD card gone")) s_.media = 0;
  else if (!strncmp(s, "FIRMWARE_NAME:", 14)) {
    std::string v = l.substr(14); const size_t p = v.find(" (");
    s_.firmware = p == std::string::npos ? v.substr(0, 60) : v.substr(0, p);
  }
  else if (!strcmp(s, "Cap:AUTOREPORT_TEMP:1") || !strcmp(s, "Cap:AUTOREPORT_SD_STATUS:1")) auto_ = true;
  else if (!strncmp(s, "Cap:EMERGENCY_PARSER:", 21)) s_.ep = s[21] == '1';
  else if (!strncmp(s, "area:", 5)) {                     // area:{full:{min:{x:0,y:0,z:0},max:{x:220,y:220,z:250}},…}
    float x, y; const size_t w = l.rfind("max:{"), o = l.rfind("min:{");
    if (o != std::string::npos && sscanf(s + o, "min:{x:%f,y:%f", &x, &y) == 2) { s_.zero_origin = x > -1 && x < 1 && y > -1 && y < 1; s_.other_origin = !s_.zero_origin; }
    x = y = 0; const char *m = w == std::string::npos ? nullptr : s + w;      // 最後一組是床面，前面的 full 是行程，可能超出床面
    if (m && sscanf(m, "max:{x:%f,y:%f", &x, &y) == 2 && x > 30 && y > 30 && x < 2000 && y < 2000) { s_.area_x = x; s_.area_y = y; }
  }
  else if (const char *f = strstr(s, "FR:")) s_.feed = atoi(f + 3);
  else if (const char *f = strstr(s, "Flow: ")) s_.flow = atoi(f + 6);
}

// ---------------------------------------------------------------- 標準模式傳檔
bool Printer::save_begin(const std::string &sfn, std::string &why) {
  {
    Lock l(m_); held_wait(l, Kind::Idle);
    if (!s_.connected || !s_.ready || s_.halted || s_.link != Link::Std || s_.job != Job::Idle || saving_ || hold_ || s_.panic || cut_) { why = "印表機還沒準備好"; return false; }
    const uint32_t ep = s_.epoch;
    const uint32_t me = hold_ = ++hold_n_ ? hold_n_ : ++hold_n_;      // 從現在起不再送別的指令。手上那個的回答還是它的，等它做完才開始算
    for (const uint64_t end = ms_() + 12000; cur_ && ms_() < end && s_.epoch == ep;) cv_.wait_for(l, std::chrono::milliseconds(50));
    if (hold_ == me) hold_ = 0;
    if (cur_ || s_.epoch != ep || !s_.connected || s_.job != Job::Idle || s_.panic || blind_ || recheck_ || stale()) { why = "印表機正在忙，請稍後再試"; return false; }
    save_cs_ = 0; saving_ = true; save_open_ = save_closed_ = save_bad_ = false; save_n_ = UINT32_MAX; save_q_.clear(); save_ack_ = save_sent_ = save_errs_ = save_bads_ = 0; save_bad_n_ = 0; save_ok_ = 0; save_resend_ = save_last_r_ = -1; save_win_ = 110;
  }
  const bool sent = save_send("M110 N0", true) && save_send("M28 " + sfn, true);
  Lock l(m_);
  if (sent && save_open_ && !save_bad_ && saving_) return true;
  why = save_bad_ || (sent && !save_open_) ? "印表機沒辦法在 SD 卡建立檔案；請確認卡片已插好、沒有防寫" : "印表機沒有回應傳檔要求";
  const bool open = save_open_; if (!open) { saving_ = false; unsync(); }
  l.unlock(); if (open) save_end();
  return false;
}
bool Printer::save_line(const std::string &text) { return save_send(text, false); }
bool Printer::save_end() {
  const bool ok = save_send("M29", true);
  Lock l(m_); const bool r = ok && save_closed_ && !save_bad_;
  if (saving_ && !save_closed_) need_m29_ = true;      // 沒聽到關檔：再送一次，不能讓印表機把之後的指令寫進檔案
  saving_ = false; unsync(); cv_.notify_all();
  return r;
}
// 不等回覆就先送下幾行，但送出未回的總量不超過印表機的接收緩衝（一般是 128）。
// 每一行都有編號和檢查碼，順序不對或內容壞掉印表機都不會收；它說要從哪一行重送，才是它真正收到哪裡的依據。
bool Printer::save_send(const std::string &text, bool drain) {
  static constexpr size_t KEEP = 64;               // 送過的行先留著：漏掉的回答可能很晚才發現
  uint32_t ep;
  {
    Lock l(m_); if (!saving_) return false; ep = s_.epoch; const uint32_t n = ++save_n_;
    save_q_.push_back({n, numbered(n, text, text[0] != 'M') + "\n"});
  }
  int probes = 0; const uint64_t began = ms_(); uint64_t at = began;             // at：上一次有進展的時間
  for (;;) {
    std::string t;
    {
      Lock l(m_);
      if (!saving_ || s_.epoch != ep || save_bad_) return false;
      if (save_closed_ && (!drain || save_sent_ < save_q_.size())) return false;      // 還沒送關檔就關好了：接下來的內容會變成真的指令
      if (save_resend_ >= 0) {                     // 等它把手上的講完再重來，否則會把舊的回答算到新的行
        const uint64_t from = ms_();
        while (saving_ && s_.epoch == ep && ms_() - save_rx_ < 120 && ms_() - from < 3000) cv_.wait_for(l, std::chrono::milliseconds(20));
        if (!saving_ || s_.epoch != ep || save_bad_) return false;
        const int64_t r = save_n_ ? save_resend_ : 0; save_resend_ = -1; save_ok_ = 0;      // 第一行是重設編號，之前的編號不算
        // 檔案已經開了，印表機卻說連第一行都沒收過：它重開過，只是沒聽到。卡片也可能換過，不能從頭重送，也不能去刪檔案
        // 還沒聽到「檔案開好了」的時候，剛送出就說沒收到可能只是雜訊；隔了一陣子才說，就分不出來
        if (r <= 1 && save_n_ && (save_open_ || ms_() - began > 1300)) { log('!', "印表機在傳檔途中重新啟動"); relink(); return false; }
        const uint32_t first = save_q_.front().n;
        if (r < (int64_t)first || r > (int64_t)save_n_ + 1) return false;       // 要更早的行：已經沒有了
        const size_t k = (size_t)(r - first);
        save_errs_ = r == save_last_r_ ? save_errs_ + 1 : 1;
        save_last_r_ = r; if (save_errs_ > 8) return false;                       // 同一行一直送不過去
        if (k < save_sent_) { if (save_n_ - save_bad_n_ > 1000) save_bads_ = 0; save_bad_n_ = save_n_; save_bads_++; }
        if (save_bads_ >= 3 && save_win_) { save_win_ /= 2; if (save_win_ < 48) save_win_ = 0; save_bads_ = 0; }      // 緩衝可能比較小：少送一點，最後變成一次一行
        save_ack_ = save_sent_ = k; probes = 0; at = ms_();
      }
      if (save_ok_) { save_ack_ = std::min<size_t>(save_sent_, save_ack_ + save_ok_); save_ok_ = 0; probes = 0; at = ms_(); }
      while (save_ack_ > KEEP) { save_q_.pop_front(); save_ack_--; save_sent_--; }
      if (save_sent_ == save_q_.size() && (!drain || save_ack_ == save_sent_)) return true;
      size_t fly = 0; for (size_t i = save_ack_; i < save_sent_; i++) fly += save_q_[i].text.size();
      if (save_sent_ < save_q_.size() && (!fly || fly + save_q_[save_sent_].text.size() <= save_win_)) t = save_q_[save_sent_++].text;
      else if (ms_() - at < 1500) { cv_.wait_for(l, std::chrono::milliseconds(50)); continue; }
      else {
        // 有回答漏掉了。重送同一行沒有用：收過的行印表機一聲不吭。送一個編號一定不對的，它就會說出收到哪一行
        if (++probes > 10) return false;
        at = ms_(); t = numbered(save_n_ + 1000, "M105", false) + "\n";
      }
    }
    std::lock_guard<std::mutex> x(tx_m_);
    { Lock l(m_); if (!saving_ || (save_closed_ && !(drain && save_sent_ == save_q_.size())) || s_.epoch != ep || s_.panic || s_.halted) return false; }      // 剛剛關檔或停機了：這一行會變成真的指令，不能再送
    if (!transmit(t, false)) return false;
  }
}

void Printer::wait_activity(uint32_t ms) {
  Lock l(m_);
  if (!ev_.empty()) return;
  // 這裡的條件要和 step() 會送東西的條件一致，否則停機時會一直空轉，把處理器佔滿
  if (s_.connected && !s_.halted && !tx_bad_ && !cur_ && !s_.parked && !rx_only() && (!saving_ && !hold_ && (!s_.panic || panic_hold_) && ms_() >= quiet_ && ((!q_.empty() && settled()) || (s_.ready && resync_)))) return;
  cv_.wait_for(l, std::chrono::milliseconds(ms));
}

void Printer::step() {
  std::deque<JobEvent> ev;
  CmdP out; std::string t; bool again = false, m29 = false, burst = false; uint32_t ep;
  {
    Lock l(m_);
    ev.swap(ev_);
    const uint64_t now = ms_(); ep = s_.epoch;
    // 重新接上之後看到它閒置、沒在加熱，就不用再警告
    if (s_.panic && panic_hold_ && s_.ready && !resync_ && s_.job == Job::Idle && s_.has_temp && !s_.nozzle_set && !s_.bed_set && !s_.parked && !s_.recover && !s_.cal) s_.panic = s_.panic_ask = panic_hold_ = false;
    if (s_.connected && !s_.halted && s_.panic && !panic_hold_) {
      // 線斷了但這邊看不出來（UART），印表機可能早就重開、在印別的東西：不能一直重送，否則線一接好就會停掉它
      // 收得到不代表送得到（只有一條線斷了）。原來的列印結束或換了一個，也不再送
      if (!panic_known_ && s_.job_id) { panic_known_ = true; panic_job_ = s_.job_id; }      // 按的時候還沒看到，其實剛開始印
      if (panic_over()) {
        if (done_seen_ && s_.job_id) { fin_job_ = s_.job_id; end_job(true, ""); }      // 聽到印完了：重新對狀態之前先記下
        log('!', "緊急停止沒有得到確認，不再自動重送"); relink(); }
      else if (now - panic_at_ > 400) { panic_at_ = now; t = panic_m29_ ? "M29\nM112\n" : "M112\n"; m29 = burst = true; }
    }
    else if (s_.connected && !s_.halted && need_m29_ && !rx_only()) {
      need_m29_ = false; if (cur_) finish(CmdStatus::NoReply); unsync(); last_hello_ = now; t = "\x18M29\n"; m29 = true;
    }
    else if (s_.connected && !s_.halted && !(saving_ && !cur_)) {
      if (cur_ && now > std::max(cur_->deadline, cur_->limit)) {
        if (!cur_->internal) log('!', "沒有回應：" + cur_->text);
        finish(CmdStatus::NoReply); unsync();
      }
      // 取消後 15 秒還沒看到「完成」：不管還有沒有溫度回報，都重新對一次狀態
      if (cur_ && cur_->name == "M303" && pid_cancel_ && now - pid_cancel_ > 15000) { if (s_.pid.st == PidRun::Running) { s_.pid.st = PidRun::Failed; s_.pid.why = "不確定有沒有取消成功，請看噴頭溫度有沒有下降；還在加熱就關掉電源"; } finish(CmdStatus::NoReply); }
      if (cur_ && cur_->name == "M303" && pid_cancel_ && now - pid_sent_ > 2000 && s_.link != Link::Std) again = true;      // 一般 Marlin 的 M108 沒有編號，可能回答到別的畫面：要人再按才送
      if (s_.ready && !saving_ && now - last_poll_ > 2000) {
        last_poll_ = now;
        if (now - last_temp_ > 6000) push_internal("M105");
        if (now - last_sd_ > 6000) push_internal("M27");
        if (now - last_status_ > 5000 && s_.link != Link::Std) push_internal("M7999");
        // 完全沒有聲音：視為失去回應，重新打招呼
        // 一般 Marlin 歸零、調平時可能一句話都不說，等到要求的人不等了為止。它沒有列印編號：記得之前是什麼狀態，
        // 又聽到的時候（rx）才知道那是很久以前的事，要重新確認才能用
        const bool moving = s_.link == Link::Std && cur_ && cur_->st == Cmd::Sent && (cur_->name == "G28" || cur_->name == "G29") && now <= cur_->limit;
        if (now - s_.last_rx > 40000 && !moving) { drop_all(CmdStatus::NoReply); s_.ready = false; if (s_.link != Link::Std) { s_.link = Link::Unknown; s_.ver = 0; } unsync(); last_hello_ = 0; greeted_ = false; }
      }
      // 暫停中印表機每 2 秒會說一次；10 秒沒聲音就是已經結束，只是沒收到。重新問一次狀態
      if (s_.parked && now - last_pause_ > 10000) { clear_pause(); unsync(); }
      if (s_.link == Link::Std && stop_requested_ && now - stop_at_ > 20000) stop_requested_ = false;      // 停止沒有生效：回到實際狀態
      if (s_.resuming && !s_.parked) s_.resuming = false;
      if (!cur_ && !s_.parked && !saving_ && !hold_ && now >= quiet_ && !rx_only()) {
        // 還沒對齊：先送帶編號的查詢，等編號回來才開始配對後面的 ok
        if (resync_ && (s_.ready || !last_hello_ || now - last_hello_ > 2000)) { last_hello_ = now; cur_ = make("M7999", Kind::Status); cur_->internal = true; }
        else if (!resync_ && s_.ready && !greeted_) {
          greeted_ = true;
          for (const char *t : {"M115", "M155 S2", "M27 S2", "M27", "M105", "M220", "M221"}) push_internal(t);
        }
        if (!cur_ && !resync_ && s_.link == Link::Std && !numbered_ && !q_.empty()) { cur_ = make("M110 N0"); cur_->internal = true; }      // 先把行號歸零
        if (!cur_ && !resync_ && !q_.empty()) { cur_ = q_.front(); q_.pop_front(); }
        // 一般的 Marlin 不會幫忙把關：送出前這裡自己確認一次還是閒置，或還是同一次列印
        // 剛才有一段時間沒聽到它：先問一次進度，分得出來才送
        if (cur_ && guarded(*cur_)) {
          if (blind_asked_ > 1 || s_.unsure) { blind_asked_ = 0; cur_->res.refused = "blind"; finish(CmdStatus::Refused); }
          else { q_.push_front(cur_); cur_ = make(blind_asked_++ ? "M27 C" : "M27"); cur_->internal = true; }
        }
        if (cur_ && s_.link == Link::Std && ((cur_->kind == Kind::Idle && s_.job != Job::Idle) || (cur_->kind == Kind::Job && (s_.job == Job::Idle || s_.job == Job::Unknown || cur_->job != s_.job_id)))) {
          cur_->res.refused = "job"; finish(CmdStatus::Refused);
        }
        if (cur_) {
          if (cur_->name == "M25" && cur_->kind == Kind::Job && s_.link == Link::Std) { pausing_ = PauseSent; if (!cur_->retry) wait_blind_ = false; }      // 新的一次暫停，和之前聽不到的那段時間無關
          if (cur_->name == "M303") pid_blind_ = false;
          cur_->st = Cmd::Sent; cur_->deadline = now + REPLY_TIMEOUT;
          if (!++token_) ++token_;
          cur_->id = token_; cur_->mark = mark_;
          if (!cur_->internal) log('>', cur_->text);
          if (s_.link == Link::Std && cur_->kind != Kind::Status) cur_->run = true;
          out = cur_;
          t = (s_.link != Link::Std || cur_->kind == Kind::Status ? wire(*cur_) : cur_->text == "M110 N0" ? numbered(0, cur_->text, false) : number(cur_->text)) + "\n";
          if (s_.link == Link::Std && cur_->kind == Kind::Status) t = "\x18" + framed(wire(*cur_));      // 一般 Marlin 的緊急解析器看到 \x18 就不理這一行。一律帶 CRC：印表機可能換成了強化版，只是沒聽到它重開
        }
      }
    }
  }
  if (out) {
    std::lock_guard<std::mutex> x(tx_m_);
    bool still; { Lock l(m_); still = cur_ == out; }       // 送出前又停止或斷線了：這個指令已經作廢
    if (still) { Mark k = Mark::No; for (const char *n : {"M108", "M112", "M410", "M524", "M876"}) if (out->name == n) k = Mark::Need; const bool sent = transmit(t, false, k, [&] { return cur_ == out && !guarded(*out); }); Lock l(m_); tx_bad_ = !sent; if (!sent && cur_ == out) { finish(CmdStatus::NoReply); unsync(); } }
  }
  probe();
  if (m29) {
    std::lock_guard<std::mutex> x(tx_m_);      // 印表機剛好重開或換了一台：這是給上一次的
    transmit(t, true, burst ? Mark::Try : Mark::No, [&] { return s_.epoch == ep && !s_.halted && (burst ? s_.panic && !panic_hold_ && !panic_over() : !(s_.panic && panic_hold_) && !rx_only()); });
  }
  {
    // 印表機回答了，或還在等它回答：不用問人。真的沒回答才請使用者決定
    { Lock l(m_); const uint64_t n = ms_(); const bool c = s_.connected && !s_.halted && cut_ && (cut_wait_ ? !cur_ : !cur_ && n - asked_at_ > 8000 && n - busy_at_ > 6000 && !slow_stop()); if (c) cut_wait_ = true; if (c && !s_.cut) { new_confirm(); log('!', "指令可能只送到一半，先不送任何東西"); } s_.cut = c; }
    bool clear; { std::lock_guard<std::mutex> x(tx_m_); { Lock l(m_); clear = !cut_ && cut_saved_; if (clear) cut_saved_ = false; } if (clear && on_cut) on_cut(false); }
  }
  if (again) pid_abort();                        // 取消沒送到就再送，直到印表機說結束或逾時
  if (on_job) for (auto &e : ev) on_job(e);
}

} // namespace xlb
