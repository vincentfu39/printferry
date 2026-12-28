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
  bool unsure = false;         // 標準模式：剛接上，印表機說沒在列印，但檔案還開著，可能是暫停中的列印。要人看過印表機才知道
  bool zero_origin = false, other_origin = false;      // 印表機回報床面的原點在左前角，或不在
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

struct JobEvent { enum Type { Started, Found, Ended } type; bool completed = false; std::string reason; uint32_t id = 0, pos = 0, size = 0; };      // pos、size：結束那一刻印到哪裡

class Printer {
public:
  using Sender = std::function<bool(const char *, size_t)>;
  using Clock = std::function<uint64_t()>;
  Printer(Sender send, Clock ms) : send_(std::move(send)), ms_(std::move(ms)) {}

  std::function<void(const JobEvent &)> on_job;      // 由 run 執行緒呼叫
  std::function<void(const std::string &)> on_connect_info;

  // USB 端呼叫
  void connected();
  void disconnected();
  void rx(const char *d, size_t n);

  // 任何執行緒：送出並等待。wait_ms 內沒送出就取消，不會留到之後才執行。
  void seed(uint32_t r) { std::lock_guard<std::mutex> l(m_); token_ = ask_ = local_job_ = r; s_.epoch = r >> 8; }            // 隨機起點：重開後不會和上次的編號相同
  CmdResult cmd(const std::string &line, uint32_t wait_ms = 8000);                      // 任何狀態都可以：只用來查詢
  CmdResult idle_cmd(const std::string &line, uint32_t wait_ms = 8000);                 // 印表機確認閒置才會執行
  CmdResult job_cmd(uint32_t job, const std::string &line, uint32_t wait_ms = 8000);     // 印表機確認還是同一次列印才會執行
  // 上一次等不到回答（Pending）的開始要求，後來怎麼了
  enum class Late { Waiting, Started, Not }; Late late_start() const;
  bool refresh(uint32_t wait_ms = 8000);     // 向印表機要一次最新狀態
  // job = 使用者看到的那一次列印；已經換了一個就不會執行。0 = 目前這一次
  bool stop_print(uint32_t job = 0);  // M524 J…，由緊急解析器立即處理
  CmdStatus pause_print(uint32_t wait_ms, uint32_t job = 0);
  CmdStatus resume_print(uint32_t wait_ms, uint32_t job = 0);
  // 換線：回答印表機目前的問題。Ask 時 more=true 再擠一點、false 繼續；其他步驟等於按確認
  CmdStatus filament_answer(Fil expect, bool more, int prompt, uint32_t ask);
  // 印表機說開始執行就回來，不等完成（換線、PID、斷電續印）
  CmdResult start_idle(const std::string &line), start_job(uint32_t job, const std::string &line), start_any(const std::string &line);
  void pid_begin(int temp, int cycles);
  bool pid_abort();
  bool emergency();                   // M112
  bool assume_idle();                 // 使用者看過印表機，確認沒有暫停中的列印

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
  struct Cmd { std::string text, name; Kind kind = Kind::Any; uint32_t job = 0; enum { Queued, Sent, Done } st = Queued; CmdResult res; uint64_t deadline = 0; bool internal = false; uint32_t id = 0, mark = 0; bool run = false; int again = 0; std::string only; bool retry = false; };      // retry：前一次暫停還不知道結果就又按了一次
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
  bool send_now(const char *t, const char *shown, uint32_t gen = 0, uint32_t ask = 0);
  bool transmit(const std::string &t, bool urgent);    // 需持有 tx_m_，不可持有 m_
  bool settled() const { return !resync_; }
  bool tx_bad_ = false;                            // 上一次送不出去：下一次先等一下再試
  bool save_send(const std::string &text, bool drain);     // drain：等到全部都確認收到
  void std_done(const Cmd &c);        // 標準模式：指令成功後，自己記下印表機不會回報的狀態
  void std_paused();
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
  std::string number(const std::string &t);      // 需持有 m_
  uint64_t last_temp_ = 0, last_sd_ = 0, last_hello_ = 0, last_poll_ = 0, last_status_ = 0, last_pause_ = 0, answered_at_ = 0, stop_at_ = 0, pid_cancel_ = 0, pid_sent_ = 0;
  int answered_ = -1; bool answered_more_ = false;
  uint32_t ask_ = 0; std::string ask_key_;
  uint32_t runouts_ = 0, run_job_ = 0; bool run_open_ = false;      // 斷線重接還是同一次，看到真的結束才算下一次
  bool done_seen_ = false, stop_requested_ = false, idle_seen_ = false, greeted_ = false;
  // 標準模式
  uint32_t local_job_ = 0, open_size_ = 0, pause_pos_ = 0; uint64_t pause_at_ = 0, unsure_at_ = 0; bool our_pause_ = false, need_m29_ = false, std_wait_ = false; enum { NoPause, PauseQueued, PauseSent } pausing_ = NoPause;     // pausing_：已要求暫停，還不知道成功沒有；送出之前的回報和它無關。std_wait_：印表機停車等人確認，要用 M108
  struct SaveLine { uint32_t n; std::string text; }; std::deque<SaveLine> save_q_;      // 前 save_ack_ 行已確認，前 save_sent_ 行已送出
  size_t save_ack_ = 0, save_sent_ = 0, save_win_ = 110; int save_errs_ = 0, save_bads_ = 0; uint32_t save_ok_ = 0, save_bad_n_ = 0; int64_t save_last_r_ = -1; uint64_t save_rx_ = 0;
  uint32_t hold_ = 0, hold_n_ = 0, save_cs_ = 0;      // hold_：準備傳檔，等手上的指令做完，不再送新的；存的是誰在等，印表機重開就作廢
  bool has_bed_ = false;                     // 這台會回報熱床溫度
  bool saving_ = false, save_open_ = false, save_closed_ = false, save_bad_ = false; int64_t save_resend_ = -1; uint32_t save_n_ = 0;
};

} // namespace xlb
