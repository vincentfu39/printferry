// PrintFerry 主要邏輯：設定、檔案、列印工作、傳檔流程。
#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "gcode_scan.h"
#include "platform.h"
#include "printer.h"

struct cJSON;

namespace xlb {

struct Settings {
  std::string name = "3D 印表機", ssid, wifi_pass;
  int bed_x = 0, bed_y = 0, nozzle_max = 250, bed_max = 110;    // 床面 0 = 用印表機回報的大小
  int baud = 115200;                         // 只有經 CH340 這類轉接晶片或 UART 時才有差
  std::string pw_salt, pw_hash; int pw_iter = 0;
  std::string api_key;
  bool mqtt_on = false; std::string mqtt_host, mqtt_user, mqtt_pass; int mqtt_port = 1883;
  std::string camera;
  bool ntfy_on = false; std::string ntfy_server = "https://ntfy.sh", ntfy_topic;      // 手機通知
  bool configured() const { return !pw_hash.empty(); }
};

struct FileEntry { std::string sfn, name; uint32_t size = 0; bool has_meta = false; uint32_t est = 0; int objects = 0; };

struct JobInfo {
  bool active = false;
  std::string sfn, name;
  uint32_t size = 0;
  time_t started = 0;
  uint64_t started_ms = 0;
  uint32_t id = 0;                   // 印表機給的列印編號；同一個檔案再印一次也會不同
  uint32_t cancelled = 0;            // 已停止的零件：印表機的紀錄，加上還沒送出的變更
  uint32_t pend_on = 0, pend_off = 0;   // 暫停中的變更，繼續後才送。只留在記憶體：重新連線就作廢，以印表機的紀錄為準
  std::shared_ptr<GcodeMeta> meta;
  bool exact = false;                // sfn 是印表機確認過的完整路徑，才能拿來再印一次
};

struct OpResult { bool ok = false; std::string msg; };

class App {
public:
  App(Platform &p, SdPort &sd, Printer &pr);
  bool flush_now() { return flush_records(true); }      // 重開之前呼叫；回傳 false：還有紀錄沒寫成功
  void begin();                              // 載入設定與歷史
  void tick();                               // 每秒一次

  // 設定
  Settings settings() const;
  bool save_settings(const Settings &s, bool network);
  bool set_password(Settings &s, const std::string &pw);
  bool check_password(const std::string &pw) const;
  std::string random_hex(size_t bytes);

  // 列印
  // job = 使用者看到的列印編號，已經換了一個就不執行；0 = 目前這一次
  OpResult pause(uint32_t job = 0), resume(uint32_t job = 0), stop(uint32_t job = 0), emergency();
  OpResult start_file(const std::string &sfn, uint32_t size = 0);     // size：紀錄裡的大小，不同就不印
  OpResult delete_file(const std::string &sfn);
  OpResult object(int idx, bool cancel, uint32_t job);
  OpResult console(const std::string &line, uint32_t job = 0);
  OpResult control(const std::string &op, const cJSON *body);
  bool idle_ready(std::string &why) const;
  std::string tune_json(OpResult &r);        // 向印表機讀取可調參數

  // 傳檔：begin → write… → finish 或 abort。整段期間獨占印表機。
  OpResult upload_begin(const std::string &name, int64_t expected, int64_t need = -1);      // need：實際會占用的空間，沒給就等於 expected
  bool upload_write(const char *d, size_t n);
  OpResult upload_finish(bool print, std::string *sfn = nullptr);
  void upload_abort();
  std::string upload_why() const { return up_.scan && !up_.scan->bad.empty() ? up_.scan->bad : up_.err.empty() ? "寫入 SD 卡失敗，已取消" : up_.err; }      // 只給正在傳檔的那個執行緒用

  // JSON
  std::string state_json();
  std::string meta_json(const GcodeMeta &m, bool with_layers) const;
  std::string job_meta_json();
  std::string temps_json();
  std::string files_json(bool refresh, OpResult &r);
  std::string history_json();
  std::string stats_json();
  std::string last_result();                 // 例如「完成」或停止的原因
  // 現在需要人處理的事，沒有就是空字串。push：值得傳到手機
  std::string attention(const PState &s, bool &push) const;
  void notify_tick();                        // 專用工作每秒呼叫一次，會等網路
  OpResult notify_test();
  std::shared_ptr<GcodeMeta> meta_for(const std::string &sfn, uint32_t size);
  JobInfo job() const;
  int job_layer(const JobInfo &j, const PState &s) const;
  int job_remaining_min(const JobInfo &j, const PState &s) const;
  bool uploading() const { return up_.active; }
  // 更新或重開板子前先鎖住傳檔與校正，直到重開為止
  bool maint_begin(std::string &why, bool force = false);      // force：床面校正交給印表機自己收尾
  void maint_end() { maint_ = false; }

  Platform &plat;
  Printer &pr;

private:
  struct Upload {
    std::atomic<bool> active{false};
    std::string name, tmp, err;
    int fd = -1;
    std::string buf;
    std::unique_ptr<GcodeScanner> scan;
    std::atomic<uint32_t> received{0}; int64_t expected = 0;      // name、expected 給畫面看，要持有 m_
    uint64_t t0 = 0;
    bool mounted = false, released = false, swap_ok = false;    // released：已要求印表機放開 SD 卡
    bool serial = false; std::string sfn;      // 標準模式：經序列埠寫檔，sfn 是卡片上的短檔名
    bool made = false;                          // 卡片上有我們的暫存檔，收尾時要刪掉
  } up_;

  // 紙片校正與四角調平由印表機韌體負責（M7994）：高度限制、調平補償的開關、逾時、失敗還原都在印表機上，
  // 這塊板子中途斷線或重開也不影響。這裡只記住是哪一次校正。
  struct Bed { enum { None, ZCal, Tram } mode = None; uint32_t gen = 0, epoch = 0; uint64_t last = 0; };
  OpResult filament(const std::string &op, const cJSON *b, const PState &s, bool active, uint32_t job);
  OpResult bed_op(const std::string &op, const cJSON *b);
  OpResult tune_set(const cJSON *b);
  OpResult save_settings_on_printer();
  OpResult sd_test();
  void notice(const std::string &title, const std::string &body, bool urgent);
  bool flow_wait(std::string &why);
  bool enter(std::string &why);              // 等到輪到自己，並再確認一次印表機閒置；成功時持有 flow_
  void area(float &x, float &y) const;       // 床面大小：設定 → 印表機回報 → 220
  OpResult std_upload(const std::string &name, int64_t need), std_finish(bool print, std::string *sfn);
  void bed_clear();
  void bed_publish();                        // 把目前的校正狀態一次交給畫面
  struct BedView { int mode = 0; uint32_t gen = 0, rev = 0; int z = 0, coarse = 0; } bed_view_;     // 由 m_ 保護
  bool bed_read(const CmdResult &r);
  bool give_back_sd();                       // 把 SD 卡還給印表機，並確認它真的載入了
  bool upload_drop() noexcept;               // 回傳 false：暫存檔沒刪掉
  // 任何一種失敗都走這裡：刪暫存檔、還卡、解鎖
  bool swap_recover();
  uint32_t object_view(const JobInfo &j) const;
  std::string dir(const char *f) const { return plat.data_dir() + "/" + f; }
  bool flush_upload(bool all);
  bool sync_objects();
  OpResult start_on_printer(const std::string &sfn, uint32_t size);
  void on_job(const JobEvent &e);
  void find_job();
  void load_settings(); void load_history();
  // 紀錄先改記憶體，由 tick 寫進內部儲存：寫入可能很慢，不能卡住和印表機的對話或停止按鈕
  bool hist_dirty_ = false, stats_dirty_ = false, job_dirty_ = false; uint64_t flush_at_ = 0;   // 由 m_ 保護
  std::mutex io_m_;                          // 一次只有一個人寫紀錄。順序是 io_m_ → m_
  bool flush_records(bool now = false);      // now：不等重試時間
  void save_job() { if (job_.active && job_.id && !job_.sfn.empty()) job_dirty_ = true; }        // 需持有 m_
  void forget_file(const std::string &sfn);  // 檔案換過或刪掉了：紀錄裡的舊列印不能再印一次
  std::string meta_path(const std::string &sfn, uint32_t size) const;
  bool save_meta(const std::string &sfn, uint32_t size, const std::string &name, const GcodeMeta &m);
  std::shared_ptr<GcodeMeta> load_meta(const std::string &path, std::string *name) const;
  void prune_meta();
  bool refresh_files(OpResult &r);

  SdPort &sd_;
  mutable std::mutex m_;                     // 保護 cfg_/job_/files_/hist_/temps_/find_*
  std::mutex obj_m_;                         // 一次只有一個人送零件狀態
  std::mutex flow_;                          // 傳檔、開始、刪除、列檔、校正只能一個進行。順序一定是 flow_ → bed_m_ → m_
  Settings cfg_;
  JobInfo job_;
  std::string next_sfn_; uint32_t next_size_ = 0; std::string next_name_;
  std::vector<FileEntry> files_; bool files_ok_ = false;
  struct Hist { std::string name; time_t at; uint32_t secs; bool ok; std::string why; float grams; int cancelled; std::string sfn; uint32_t size; };
  std::vector<Hist> hist_;
  static std::string hist_item(const Hist &h);
  // 累計使用量；svc：上次保養之後
  struct Stats { uint32_t jobs = 0, ok = 0; double secs = 0, grams = 0, svc_secs = 0; time_t svc_at = 0; } stats_;
  static std::string stats_str(const Stats &s);

  struct Temp { uint16_t n, ns, b, bs; };
  std::vector<Temp> temps_; uint64_t last_temp_ = 0;
  bool find_pending_ = false, find_restored_ = false; int find_tries_ = 0;
  uint64_t sd_try_ = 0, left_next_ = 0; std::atomic<bool> maint_{false};
  std::mutex bed_m_; Bed bed_; std::atomic<int> bed_mode_{0}; std::atomic<int> bed_z_{0}, bed_coarse_{0}, bed_rev_{0};   // 單位 0.01 mm
  // 通知只送給發生當下的那一組設定；換了主題、伺服器或關掉，排隊中的就作廢
  struct Notice { std::string title, body; bool urgent; int tries; uint64_t next; };
  struct NoteTo { bool on = false; std::string server, topic, name; } note_to_; uint32_t note_gen_ = 0;
  std::mutex note_m_; std::vector<Notice> notes_;      // 最內層的鎖，拿著它時不再拿別的
  void note_config(const Settings &s);
  Platform::Push send_notice(const NoteTo &to, const std::string &title, const std::string &body, bool urgent, std::string &err);
  std::string att_;                          // 正在提醒的那件事，只有 tick 使用
  uint64_t bed_next_ = 0;                    // 只有 tick 使用
};

bool write_file_atomic(const std::string &path, const std::string &data);
bool read_file(const std::string &path, std::string &out, size_t max = 512 * 1024);

} // namespace xlb
