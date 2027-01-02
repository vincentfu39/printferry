// 與 Marlin 對話：一次一個指令、等待 ok、解析狀態。純 C++，不依賴 ESP-IDF。
#pragma once
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "util.h"

namespace xlb {

enum class Job { Unknown, Idle, Printing, Paused };

// 暫停與換線進度，由印表機韌體的「XLB pause step=…」明確回報，不用猜的
enum class Fil { None, Unload, Heat, Heating, Insert, Feed, Ask, Resume };
// Std：一般的 Marlin，沒有 M7993–M7999。列印編號、閒置檢查由這裡代管，檔案經序列埠寫進印表機的卡片
enum class Link { Unknown, Ok, Std };
struct PidRun { enum { None, Running, Done, Failed } st = None; int cycle = 0, cycles = 5, temp = 0; float p = 0, i = 0, d = 0; std::string why; };

struct PState {
  bool connected = false;      // USB 已接上
  bool ready = false;          // Marlin 有回應
  uint32_t ver = 0;            // 強化版韌體的版本，0 = 還不知道。3 開始有 M7991
  uint32_t epoch = 0;          // 每次重新連線或印表機重開就加一
  bool halted = false;         // 急停或嚴重錯誤，要重開印表機
  bool off_done = false;       // 印表機說關電源之前的停機（M7992）做完了，接下來的停機是自己要求的
  std::string error;           // 最近的錯誤
  std::string message;         // 印表機訊息
  std::string firmware;
  float nozzle = 0, nozzle_set = 0, bed = 0, bed_set = 0;
  uint64_t temp_at = 0;        // 上一次收到溫度的時間
  bool has_temp = false;
  int feed = 100, flow = 100;
  int media = -1;              // -1 未知，0 沒有／已放開，1 已載入
  Job job = Job::Unknown;
  Link link = Link::Unknown;
  // 以下由 M7999 或 XLB pause 回報，是印表機自己的紀錄
  uint32_t job_id = 0;         // 每次新列印、每次開機都不同；0 = 還不知道
  uint32_t mask = 0;           // 已停止的零件
  bool recover = false;        // 正在做斷電續印的加熱與歸零
  bool homed = false, leveling = false;
  int sd = 0;                  // SD 卡歸誰：0 未載入，1 印表機，2 USB（這塊板子）
  float z = 0;
  uint32_t cal = 0;            // 印表機正在做床面校正的編號，0 = 沒有
  uint32_t status_seq = 0;     // 收到幾次 M7999 狀態
  char step = 0;               // 印表機停在哪一步，見韌體 xlb_link.h；0 = 沒有
  int prompt = 0;              // 目前問題的編號，回答時要帶著
  uint32_t ask = 0;            // 畫面上這一題的流水號。印表機的編號會重複使用，這個不會
  bool parked = false;         // 印表機卡在暫停或換線流程裡，不處理一般指令
  bool resuming = false;       // 已要求繼續，等待回溫與回到原位
  Fil fil = Fil::None;
  bool runout = false;         // 這次換線是線材用完引起的
  uint32_t runouts = 0;        // 第幾次線材用完；通知靠它分辨是不是新的一次
  bool runout_open = false;    // 感測器目前偵測不到線材
  bool fil_load = false;       // 閒置時的進料（完成後不會繼續列印）
  PidRun pid;
  float area_x = 0, area_y = 0;   // 印表機在 M115 回報的床面大小，0 = 沒有回報
  int ep = -1;                 // 有沒有緊急解析器（EMERGENCY_PARSER）：-1 未知。沒有的話，停止要排隊
  bool panel_wait = false;     // 標準模式：印表機在等人，而且不是我們按的暫停
  bool plr = false;            // 有一份斷電前沒印完的列印可以接續
  uint32_t pos = 0, size = 0;
  bool panic = false;          // 送過緊急停止，還沒看到印表機說停機了
  bool panic_ask = false;      // 而且中間斷過線：不會自動再送，要使用者看過印表機
  uint32_t cards = 0;          // 印表機載入過幾次卡片
  uint32_t confirm = 0;        // unsure、cut 或 panic_ask 的編號，每次要人看都不同：看的是這一次，就不能拿去確認下一次
  bool cut = false;            // 標準模式：停止之類的指令可能只送到一半，現在一個字都不能送，要使用者同意才接上
  bool no_mark = false;        // 標準模式：記不下「可能送到一半」，所以上一個停止之類的指令沒有送出
  bool stopping = false;       // 標準模式：停著等人的時候按過停止，還不知道有沒有收到。這時不能代按「繼續」
  bool unsure = false;         // 標準模式：剛接上，印表機說沒在列印，但檔案還開著，可能是暫停中的列印。要人看過印表機才知道
  bool zero_origin = false, other_origin = false;      // 印表機回報床面的原點在左前角，或不在
  int blind = 0;               // 標準模式：有一段時間沒聽到印表機，不確定還是不是同一次列印。2：停止和繼續都不能送；1：只有「繼續」要到印表機上按
  bool settling = false;       // 標準模式：停止之類的指令送出去了，還沒確定收完整
  bool halting = false;        // 標準模式：按過停止，印表機還在做手上的動作（例如加熱），做完才會停
  std::string busy;            // 印表機忙碌的原因
  uint64_t last_rx = 0;
};

enum class CmdStatus { Ok, Offline, NotSent, Parked, Pending, Error, NoReply, Refused, OldFirmware };
struct CmdResult {
  CmdStatus status = CmdStatus::Offline;
  std::vector<std::string> lines;
  std::string refused;         // 印表機拒絕執行的原因
  bool ok() const { return status == CmdStatus::Ok; }
  bool has(const char *sub) const;
  std::string why() const;     // 給使用者看的說明
};

struct JobEvent { enum Type { Started, Found, Ended } type; bool completed = false; std::string reason; uint32_t id = 0, pos = 0, size = 0, epoch = 0; };      // pos、size：結束那一刻印到哪裡

class Printer {
public:
  using Sender = std::function<bool(const char *, size_t)>;
  using Clock = std::function<uint64_t()>;
  Printer(Sender send, Clock ms) : send_(std::move(send)), ms_(std::move(ms)) {}

  std::function<void(const JobEvent &)> on_job;      // 由 run 執行緒呼叫
  std::function<void(const std::string &)> on_connect_info;
  std::function<bool(bool)> on_cut;                 // 把「可能送到一半」記在斷電也不會忘的地方；false：沒有記成

  // USB 端呼叫
  void connected();
  void disconnected();
  void rx(const char *d, size_t n);

  // 任何執行緒：送出並等待。wait_ms 內沒送出就取消，不會留到之後才執行。
  void seed(uint32_t r) { std::lock_guard<std::mutex> l(m_); token_ = ask_ = local_job_ = confirm_ = r; s_.epoch = r >> 8; }            // 隨機起點：重開後不會和上次的編號相同
  CmdResult cmd(const std::string &line, uint32_t wait_ms = 8000);                      // 任何狀態都可以：只用來查詢
  bool panic_clear(uint32_t confirm);
  void hold_tx();                     // 上次重開之前可能送到一半：先只聽不說
  bool cut_clear(uint32_t confirm);   // 使用者同意接上
  CmdResult idle_cmd(const std::string &line, uint32_t wait_ms = 8000, uint32_t epoch = 0);                 // 印表機確認閒置才會執行
  CmdResult job_cmd(uint32_t job, const std::string &line, uint32_t wait_ms = 8000);     // 印表機確認還是同一次列印才會執行
  // 上一次等不到回答（Pending）的開始要求，後來怎麼了
  enum class Late { Waiting, Started, Not }; Late late_start() const;
  bool refresh(uint32_t wait_ms = 8000);     // 向印表機要一次最新狀態
  // job = 使用者看到的那一次列印；已經換了一個就不會執行。0 = 目前這一次
  bool std_held() const { std::lock_guard<std::mutex> l(m_); return s_.link == Link::Std && (std_wait_ || (cur_ && cur_->name == "M25" && s_.job == Job::Paused)); }      // 標準模式停著等人按確認：這時停止要等人按了才會生效
  bool stop_print(uint32_t job = 0);  // 由緊急解析器立即處理
  CmdStatus pause_print(uint32_t wait_ms, uint32_t job = 0);
  CmdStatus resume_print(uint32_t wait_ms, uint32_t job = 0);
  // 換線：回答印表機目前的問題。Ask 時 more=true 再擠一點、false 繼續；其他步驟等於按確認
  CmdStatus filament_answer(Fil expect, bool more, int prompt, uint32_t ask);
  // 印表機說開始執行就回來，不等完成（換線、PID、斷電續印）
  CmdResult start_idle(const std::string &line), start_job(uint32_t job, const std::string &line), start_any(const std::string &line);
  void pid_begin(int temp, int cycles);
  bool pid_abort();
  bool emergency();                   // M112。之後什麼都不送，直到看見停機、重開或重新連線
  bool assume_idle(uint32_t confirm);                 // 使用者看過印表機，確認沒有暫停中的列印

  PState state() const;
  struct LogLine { uint32_t seq; char dir; std::string text; };
  std::vector<LogLine> log_since(uint32_t seq, size_t max) const;

  // 標準模式傳檔（M28／M29）：每一行都有編號與檢查碼。中間不送別的指令
  // save_line 回來時可能還沒確認；最後 save_end 成功才代表每一行都收到了
  bool save_begin(const std::string &sfn, std::string &why);
  bool save_line(const std::string &text);
  bool save_end();                    // 關檔；false：印表機沒有確認
  uint32_t save_noise() const { std::lock_guard<std::mutex> l(m_); return save_cs_; }      // 這次傳檔有幾行收到時壞掉

  void step();                        // run 執行緒重複呼叫（約 50 ms 一次）
  void wait_activity(uint32_t ms);
  CmdResult list_find(const std::string &sfn, uint32_t wait_ms);      // M20，只留下這個檔案的那一行；檔案再多也不會漏掉結尾

private:
  enum class Kind { Any, Idle, Job, Status };
  // 每個指令送出時配一個編號，印表機回覆時帶著同一個編號；做完了沒有只看編號，不看 ok
  struct Cmd { std::string text, name; Kind kind = Kind::Any; uint32_t job = 0; enum { Queued, Sent, Done } st = Queued; CmdResult res; uint64_t deadline = 0, limit = 0; bool internal = false; uint32_t epoch = 0; uint32_t id = 0, mark = 0; bool run = false; int again = 0; std::string only; bool retry = false; };      // retry：前一次暫停還不知道結果就又按了一次
       // only：清單只留這個檔案和頭尾
  using CmdP = std::shared_ptr<Cmd>;
  void handle_line(const std::string &l);
  void log(char dir, const std::string &t);
  void finish(CmdStatus s);
  static CmdP make(const std::string &line, Kind k = Kind::Any, uint32_t job = 0);
  static std::string wire(const Cmd &c);
  CmdResult submit(const CmdP &c, uint32_t wait_ms);
  CmdResult start_long(const CmdP &c);
  void clear_pause();
  void on_pause(const std::string &l);
  void on_status(const std::string &l);
  // 立即指令；呼叫前不可持有 m_。ask 不是 0 時，輪到送出那一刻再確認一次，已經換了就不送
  bool send_now(const char *t, const char *shown, uint32_t gen = 0, uint32_t ask = 0, uint32_t job = 0);
  // 需持有 tx_m_，不可持有 m_。still：送出前最後再確認一次（持有 m_ 時呼叫）。mark：這是停止之類的指令，要先記下
  enum class Mark { No, Need, Try };   // Need：記不下就不送。Try：緊急停止，記不下也要送
  void probe();                       // 不可持有 tx_m_、m_
  std::string probe_line() const { const std::string q = fmtf("M7999 T%u", (unsigned)cut_id_); return "\x18" + framed(q); }
  static std::string framed(const std::string &t);
  bool transmit(const std::string &t, bool urgent, Mark mark = Mark::No, const std::function<bool()> &still = nullptr);
  bool settled() const { return !resync_; }
  bool tx_bad_ = false;                            // 上一次送不出去：下一次先等一下再試
  bool save_send(const std::string &text, bool drain);     // drain：等到全部都確認收到
  void std_done(const Cmd &c);        // 標準模式：指令成功後，自己記下印表機不會回報的狀態
  void std_paused();
  // 一般 Marlin 的緊急解析器認得 M108、M112、M524 之後，會一直記著，等到換行才執行；行號、檢查碼、\x18 都取消不了。
  // 送到一半斷線的話，之後送出的第一個換行就會執行它，那時可能已經在印別的東西，或停在另一個等人的畫面。所以送之前先記下，
  // 對齊用的查詢和它一起送出去，0.4 秒內再送兩次（PROBE），之後不管聽到什麼都不再自己送。印表機原樣說出查詢的編號，
  // 就是那之前的換行都收到了，多晚回答都算。一直沒有回答，就只聽不送，直到印表機重開或使用者同意
  bool rx_only() const { return cut_; }
  // 會動到印表機的指令，這段時間一律不收，也不留到之後才做
  bool held(Kind k) const { return cut_ && s_.link == Link::Std && (k == Kind::Idle || k == Kind::Job); }
  bool blocked(Kind k) const { return held(k) || (recheck_ && s_.link == Link::Std && (k == Kind::Idle || k == Kind::Job)); }
  // 平常一下子就確認好了：等一下再收。等的時候什麼都可能變，所以回來之後才檢查其他條件
  void held_wait(std::unique_lock<std::mutex> &l, Kind k) { const uint64_t end = ms_() + 1500; const uint32_t ep = s_.epoch; while (blocked(k) && !s_.cut && s_.epoch == ep && ms_() < end) cv_.wait_for(l, std::chrono::milliseconds(50)); }
  bool probing() const { return cut_ && !cut_wait_ && cut_id_ && cut_n_ < 3 && ms_() - cut_sent_ <= CUT_SEND && !odd_ && !done_seen_ && !s_.panic; }
  // 中間有一段沒聽到它在做什麼：可能已經停掉、又印了別的，連大小和位置都一樣也分不出來
  bool lost() const { return cut_ && (cut_wait_ || ms_() - cut_seen_ > CUT_GAP); }
  void fresh() { if (!cut_) return; if (lost()) cut_wait_ = true; else cut_seen_ = ms_(); }
  void moved_on() { if (s_.stopping) doubt_ = true; s_.stopping = false; fresh(); }
  void uncut() {
    // 拖了一陣子才弄清楚：這段時間裡可能已經換了一次列印。先問過進度，才能再歸零、停止
    // 一下子就確認好的，問一次就夠；過了查詢的期限，當成有一段時間沒聽到，閒置還要確定沒有開著的檔案
    if (cut_ && s_.link == Link::Std) { recheck_ = true; recheck_at_ = ms_(); if (s_.cut || ms_() - cut_sent_ > CUT_SEND) blind_ = true; blind_asked_ = 0; push_internal("M27"); }
    cut_ = cut_wait_ = cut_stop_ = s_.cut = false; cut_id_ = 0;
  }
  // 一般 Marlin 的停止和繼續沒有編號，會作用在「現在這一個」：太久沒聽到印表機，就不知道現在是哪一個
  bool stale() const { return s_.link == Link::Std && ms_() - s_.last_rx > (auto_ ? 4500 : 10000); }
  // 聽不到的那段時間裡可能換了一次列印。blind_：看到同一個檔案的位置就解除。wait_blind_：位置分不出現在等人的是哪一個畫面，要等它又印下去
  // pid_blind_：看到校正又走了一輪才解除
  std::string either(const std::string &v3, const std::string &v2) const;      // 強化版的立即指令：照韌體版本選寫法
  uint32_t ver_odd_ = 0;                     // 版本和之前知道的不同：可能是雜訊，連續兩次才算
  bool blind_ = false, cut_stop_ = false, pause_seen_ = false, wait_blind_ = false, pid_blind_ = false; uint64_t cut_sent_ = 0; uint32_t cut_id_ = 0; int cut_n_ = 0; uint32_t cut_pos_ = 0;      // cut_pos_：送出停止之後第一次聽到的位置
       // cut_id_、cut_n_：跟著送出的查詢是幾號、送了幾次
  int blind_asked_ = 0; void saw(uint32_t v) { s_.ver = !s_.ver ? v : (v ? v : 2) == s_.ver ? s_.ver : 0; }      // 暫停、續印那幾行說的版本（第 2 版不會說）。和之前知道的不同：可能換過韌體，當成不知道
  bool cut_still_ = false; bool slow_stop() const { return cut_ && cut_stop_ && cut_still_ && s_.job == Job::Printing && ms_() - cut_seen_ < 4500 && ms_() - cut_sent_ < 600000; }
  bool guarded(const Cmd &c) const { return s_.link == Link::Std && (blind_ || recheck_ || stale()) && (c.kind == Kind::Idle || c.kind == Kind::Job); }
  void see() { blind_asked_ = 0; recheck_ = blind_ = wait_blind_ = pid_blind_ = false; }
  bool waiting() const { return std_wait_ || (cur_ && cur_->name == "M25"); }
  bool panic_over() const { return panic_end_ || done_seen_ || ms_() - panic_from_ > PANIC_MAX || (panic_known_ && s_.job_id != panic_job_); }
  static constexpr uint32_t PANIC_MAX = 2000, CUT_SEND = 600, CUT_GAP = 2500;      // 自動重送緊急停止只有 2 秒。CUT_SEND：查詢最晚只能在停止之後這麼久送
  bool pid_more_ = false;   // 送出取消之後又看到校正走了一輪：確定還在校正
  uint64_t recheck_at_ = 0; bool recheck_ = false;    // 剛確認停止收完整了，還不知道現在印的是哪一個：聽到新的進度之前，不動印表機
  bool auto_ = false; uint64_t asked_at_ = 0, busy_at_ = 0;      // asked_at_：從這時開始等它回答。auto_：印表機每 2 秒會自己回報
  bool cut_ = false, cut_wait_ = false, cut_saved_ = false, panic_end_ = false; uint64_t cut_seen_ = 0;      // cut_seen_：送出之後，上一次聽到它在做什麼。印表機每 2 秒說一次
  // 標準模式沒有列印編號：大小不同，或中斷過之後位置倒退，就是換了一次列印。數字可能被雜訊弄壞，所以連續兩次才算
  bool odd_ = false, gap_ = false, gap_run_ = false, doubt_ = false; uint32_t fin_job_ = 0;      // fin_job_：已經記成印完的那一次。doubt_：停止送出去了，還沒看到同一個列印往前走
  bool ours() const { return stop_job_ && stop_job_ == s_.job_id; }
  void relink();                      // 需持有 m_。當作剛接上：之前知道的都不算，重新問。只查詢，不會動到正在印的東西
  void look() { if (!s_.unsure) { s_.unsure = true; new_confirm(); } }
  void new_confirm() { if (!++confirm_) ++confirm_; s_.confirm = confirm_; }
  void halt() { end_job(false, "印表機緊急停止"); s_.halted = true; s_.panic = s_.panic_ask = panic_hold_ = false; uncut(); drop_all(CmdStatus::Error); }
  void drop_pause(CmdStatus st, const CmdP &only = nullptr);
  void std_start(uint32_t pos, uint32_t size, JobEvent::Type t);
  CmdResult wait_done(std::unique_lock<std::mutex> &l, const CmdP &c, uint32_t wait_ms);
  void push_internal(const char *t);
  void drop_all(CmdStatus s);
  void end_job(bool ok, const std::string &why);
  void parse_temp(const char *s);

  Sender send_; Clock ms_;
  std::mutex tx_m_;                          // 一次只有一個人送資料；順序一定是 tx_m_ → m_
  mutable std::mutex m_;
  std::condition_variable cv_;
  PState s_;
  std::string buf_;
  std::deque<CmdP> q_;
  CmdP cur_, late_;
  std::deque<LogLine> log_;
  uint32_t seq_ = 0;
  std::deque<JobEvent> ev_;
  // 立即指令、逾時和重新連線之後，先用一個 M7999 確認印表機已經處理完前面的東西，再送下一個指令。
  bool resync_ = true; uint32_t token_ = 0, gen_ = 0, mark_ = 0;
  // 印表機的接收端可能還留著半行：剛接上，或上一次沒送成功。下一次送出要先叫它丟掉
  bool dirty_ = true;
  void unsync() { resync_ = true; mark_++; numbered_ = false; }     // 比這更早送出的 M7999 不能算數
  // 標準模式的指令也帶行號和檢查碼：這塊板子剛好在送到一半時重開，印表機會丟掉那個半行，不會把「S210」當成「S2」
  bool numbered_ = false; uint32_t line_n_ = 0;
  void ask_open() { if (!s_.unsure || ms_() - unsure_at_ > 4000) { unsure_at_ = ms_(); push_internal("M27 C"); } }      // 檔案關掉了就會自己變成閒置
  std::string number(const std::string &t, bool urgent = false);      // 需持有 m_
  uint64_t last_temp_ = 0, last_sd_ = 0, last_hello_ = 0, last_poll_ = 0, last_status_ = 0, last_pause_ = 0, answered_at_ = 0, stop_at_ = 0, pid_cancel_ = 0, pid_sent_ = 0;
  int answered_ = -1; bool answered_more_ = false;
  uint32_t ask_ = 0; std::string ask_key_;
  uint32_t runouts_ = 0, run_job_ = 0; bool run_open_ = false;      // 斷線重接還是同一次，看到真的結束才算下一次
  bool done_seen_ = false, stop_requested_ = false, idle_seen_ = false, greeted_ = false;
  // 標準模式
  uint32_t local_job_ = 0, open_size_ = 0, pause_pos_ = 0; uint64_t pause_at_ = 0, unsure_at_ = 0; bool our_pause_ = false, need_m29_ = false, std_wait_ = false, panic_hold_ = false; char panel_ = 0; int open_tries_ = 0; uint64_t open_at_ = 0;      // 印表機說沒在列印，但檔案還開著：f 有說檔名、? 問了幾次都沒說。再問一次還是沒在列印才算
  uint32_t stop_job_ = 0, confirm_ = 0; uint64_t cancel_at_ = 0; CmdP chk_;      // chk_：取消之後又看到位置，正在用這個 M27 確認是不是新的列印。stop_job_：要求停止的是哪一次列印。cancel_at_：剛說取消了，之後那一個位置回報可能是舊的
  void ask_closed(uint32_t gap) { if (ms_() - open_at_ < gap || (cur_ && cur_->internal && cur_->text == "M27 C")) return; open_at_ = ms_(); push_internal("M27 C"); }
  const char *end_why() const { return stop_requested_ || (stop_job_ && stop_job_ == s_.job_id) ? "手動停止" : "在印表機上停止"; }
  enum { NoPause, PauseQueued, PauseSent } pausing_ = NoPause;     // pausing_：已要求暫停，還不知道成功沒有；送出之前的回報和它無關。std_wait_：印表機停車等人確認，要用 M108
  struct SaveLine { uint32_t n; std::string text; }; std::deque<SaveLine> save_q_;      // 前 save_ack_ 行已確認，前 save_sent_ 行已送出
  size_t save_ack_ = 0, save_sent_ = 0, save_win_ = 110; int save_errs_ = 0, save_bads_ = 0; uint32_t save_ok_ = 0, save_bad_n_ = 0; int64_t save_last_r_ = -1; uint64_t save_rx_ = 0;
  uint64_t quiet_ = 0, panic_at_ = 0, panic_from_ = 0; uint32_t panic_job_ = 0; bool panic_known_ = false;      // 按緊急停止的時候在印哪一個、知不知道
  bool panic_m29_ = false;      // quiet_：剛送出停止，這之前不送查詢，免得和佇列一起被清掉。panic_m29_：緊急停止時正在存檔，要先關檔
  uint32_t hold_ = 0, hold_n_ = 0, save_cs_ = 0;      // hold_：準備傳檔，等手上的指令做完，不再送新的；存的是誰在等，印表機重開就作廢
  bool has_bed_ = false;                     // 這台會回報熱床溫度
  bool saving_ = false, save_open_ = false, save_closed_ = false, save_bad_ = false; int64_t save_resend_ = -1; uint32_t save_n_ = 0;
};

} // namespace xlb
