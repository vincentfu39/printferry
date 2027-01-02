// PrintFerry 主要邏輯：設定、檔案、列印工作、傳檔流程。
#pragma once
#include <atomic>
#include <map>
#include <set>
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
  uint32_t rev = 0;                          // 每次儲存就加一，舊分頁不會蓋掉新的設定
  std::string name = "3D 印表機", ssid, wifi_pass;
  int bed_x = 0, bed_y = 0, nozzle_max = 250, bed_max = 110;    // 床面 0 = 用印表機回報的大小
  int baud = 115200;                         // 只有經 CH340 這類轉接晶片或 UART 時才有差
  std::string pw_salt, pw_hash; int pw_iter = 0;
  std::string api_key;
  bool mqtt_on = false; std::string mqtt_host, mqtt_user, mqtt_pass; int mqtt_port = 1883;
  std::string camera;
  bool ntfy_on = false; std::string ntfy_server = "https://ntfy.sh", ntfy_topic;      // 手機通知
  bool off_on = false; std::string off_url;  // 印完、降溫後開這個網址，把智慧插座關掉
  bool first_on = true;                      // 第一層印完也通知
  bool photo_on = false; std::string snap;   // 通知附上照片；snap 是攝影機的單張照片網址
  int svc_h[3] = {100, 200, 500};            // 保養間隔（小時）：上油、皮帶、噴嘴。0 = 不提醒
  int watts = 0; double kwh = 0; std::string cur = "$";      // 算電費用：平均瓦數、每度電的價錢、錢的符號
  bool done_on = true, fail_on = true, svc_on = true;      // 印完、沒印完、該保養時要不要通知。印表機停機或等人處理一定通知
  std::string host = "printferry";           // 網址名稱：http://<host>.local
  std::string lang = "zh";                   // 通知與 Home Assistant 用的語言：zh 或 en
  bool configured() const { return !pw_hash.empty(); }
  double hourly() const { return watts / 1000.0 * kwh; }      // 每小時的電費
};

struct FileEntry { std::string sfn, name; uint32_t size = 0; bool has_meta = false; uint32_t est = 0; int objects = 0; };

struct JobInfo {
  bool active = false; uint32_t epoch = 0;      // epoch：哪一次連線看到的
  std::string sfn, name;
  uint32_t size = 0;
  time_t started = 0;
  uint64_t started_ms = 0;
  uint32_t id = 0;                   // 印表機給的列印編號；同一個檔案再印一次也會不同
  uint32_t cancelled = 0;            // 已停止的零件：印表機的紀錄，加上還沒送出的變更
  uint32_t pend_on = 0, pend_off = 0;   // 暫停中的變更，繼續後才送。只留在記憶體：重新連線就作廢，以印表機的紀錄為準
  std::shared_ptr<GcodeMeta> meta;
  float charged = 0, paid = 0;       // 換捲之前已經算在別捲上的克數，和那些線材的錢
  int first = 0;                     // 第一層：0 還沒看過 1 正在印 2 印過了，或不用通知
  bool exact = false;                // sfn 是印表機確認過的完整路徑，才能拿來再印一次
};

struct OpResult { bool ok = false; std::string msg; bool pending = false; };      // pending：已經送出，印表機還沒回答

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
  std::mutex cfg_io;                         // 改設定的人從讀到寫都要拿著，順序在所有的鎖之前

  // 列印
  // job = 使用者看到的列印編號，已經換了一個就不執行；0 = 目前這一次
  OpResult pause(uint32_t job = 0), resume(uint32_t job = 0), stop(uint32_t job = 0), emergency();
  OpResult start_file(const std::string &sfn, uint32_t size = 0, uint32_t queued = 0);     // size：紀錄裡的大小，不同就不印。queued：佇列裡的編號
  OpResult delete_file(const std::string &sfn, double size = -1);
  OpResult object(int idx, bool cancel, uint32_t job);
  OpResult console(const std::string &line, uint32_t job = 0);
  OpResult control(const std::string &op, const cJSON *body);
  bool idle_ready(std::string &why) const;   // 可以開始新的動作
  std::string tune_json(OpResult &r);        // 向印表機讀取可調參數
  std::string mesh_json(OpResult &r);        // 床面調平量到的高低

  // 傳檔：begin → write… → finish 或 abort。整段期間獨占印表機。
  OpResult upload_begin(const std::string &name, int64_t expected, int64_t need = -1, bool own = false);      // need：實際會占用的空間，沒給就等於 expected
  bool upload_write(const char *d, size_t n);
  OpResult upload_finish(bool print, std::string *sfn = nullptr, uint32_t *size = nullptr);      // size：卡片裡的大小；標準模式不送註解，會比原檔小
  void upload_abort();
  std::string upload_why() const { return up_.scan && !up_.scan->bad.empty() ? up_.scan->bad : up_.err.empty() ? "寫入 SD 卡失敗，已取消" : up_.err; }      // 只給正在傳檔的那個執行緒用

  // JSON
  std::string state_json();
  std::string meta_json(const GcodeMeta &m, bool with_layers) const;
  std::string job_meta_json();
  std::string temps_json();
  std::string files_json(bool refresh, OpResult &r);
  std::string history_json();
  std::string stats_json(), spools_json(), queue_json(), custom_json();
  std::string last_result();                 // 例如「完成」或停止的原因
  // 現在需要人處理的事，沒有就是空字串。push：值得傳到手機
  std::string attention(const PState &s, bool &push) const;
  bool turn_begin(std::string &why) { return flow_wait(why); }      // 佔住流程，和傳檔、校正錯開
  void turn_end() { flow_.unlock(); }
  bool off_waiting() const { return off_hold_; }
  void notify_tick();                        // 專用工作每秒呼叫一次，會等網路
  OpResult notify_test();
  uint32_t off_wait_ms = 300000;             // 降溫後再等多久才關插座
  std::atomic<uint32_t> rec_retry_ms{5000};              // 紀錄讀不到時，隔多久再讀一次
  uint32_t off_gone_ms = 20000;              // 要求關閉之後，等多久還沒斷電就要人處理
  std::string reason(const std::string &why) const;      // 照設定的語言說明沒印完的原因
  bool en() const { std::lock_guard<std::mutex> l(m_); return cfg_.lang == "en"; }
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
  std::atomic<uint32_t> estop_{0};              // 按過幾次緊急停止
  struct Upload {
    uint32_t estop = 0;                         // 開始傳檔時的次數；不一樣就不能開始列印
    std::atomic<bool> active{false};
    std::string name, tmp, err;
    int fd = -1;
    std::string buf;
    std::unique_ptr<GcodeScanner> scan;
    std::atomic<uint32_t> received{0}; int64_t expected = 0;      // name、expected 給畫面看，要持有 m_
    uint64_t t0 = 0;
    bool mounted = false, released = false, swap_ok = false;    // released：已要求印表機放開 SD 卡
    bool serial = false, unsaved = false; std::string sfn;      // 標準模式：經序列埠寫檔，sfn 是卡片上的短檔名
    bool closed = false;                        // 標準模式：親耳聽到檔案關好了，才能自動刪
    uint32_t epoch = 0, cards = 0;              // 標準模式：開始寫檔時的連線和卡片；換了就不能自動刪檔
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
  // 校正精靈：印一個每段參數不同的測試件，讓人選最好的一段。測試會改到印表機的參數，所以先把還原的指令存進板子，
  // 停止、斷線、重開之後都會還原；還原完成前不會開始別的列印
  struct Wiz { int kind = -1; enum { None, Print, Choose } st = None; bool dirty = false; int result = 0; uint32_t job = 0; uint64_t at = 0; uint32_t id = 0; std::vector<float> vals, old; std::vector<std::string> cmds; } wiz_;      // 由 m_ 保護。result：0 還不知道 1 印完 2 沒印完
  std::atomic<bool> wiz_own_{false}; uint64_t wiz_next_ = 0; std::atomic<bool> wiz_unsaved_{false};      // wiz_unsaved_：結束校正的紀錄還沒寫成功，tick 會再試
  void wiz_drop();                           // 結束校正，清掉紀錄
  void wiz_settle(bool now = false);                         // 參數已還原，而且知道有沒有印完：讓人選，或直接結束
  OpResult wiz_start(const cJSON *b), wiz_pick(const cJSON *b);
  std::mutex wiz_io_;                        // 一次只有一個人寫 wizard.json；flow_ → wiz_io_ → m_
  bool wiz_restore(), wiz_store(), wiz_write(const Wiz &w);           // 需持有 flow_
  void wiz_load();
  void off_tick();
  // 關插座。先請印表機放開卡片，這樣從它的螢幕也不能開始列印；再確認溫度和加熱，最後才送出。斷電前或使用者解除之前，都不能開始別的動作
  Platform::Push power_off(bool manual, std::string &err);
  bool idle_raw(std::string &why) const, cold(std::string &why);
  OpResult off_release();                    // 結束等待。停機了要重開印表機才能用。需持有 flow_
  std::atomic<bool> off_hold_{false}; uint32_t off_hold_epoch_ = 0; uint64_t off_at_ = 0; std::atomic<bool> off_told_{false}; bool off_sent_ = false;      // off_sent_：這次真的要送出了
  bool off_pending_ = false; uint64_t off_cool_ = 0; uint32_t off_epoch_ = 0;      // 由 m_ 保護
  void notice(const std::string &title, const std::string &body, bool urgent, bool photo = false);
  bool flow_wait(std::string &why);
  bool enter(std::string &why);              // 等到輪到自己，並再確認一次印表機閒置；成功時持有 flow_
  bool area(float &x, float &y) const;       // 床面大小：設定 → 印表機回報 → 220
  enum class Gone { Yes, Absent, No, Unknown };      // Absent：清單裡沒有。卡片讀取失敗時清單也可能少東西，不能當成確定刪掉了
  Gone sd_listed(const std::string &sfn, uint32_t &size), sd_gone(const std::string &sfn, uint32_t epoch = 0); bool clean_left(bool test, bool *sure = nullptr, uint32_t epoch = 0); std::string left_name(Link link) const; void left_read(); std::string left_[2];      // 需持有 flow_
  // 沒傳完、又沒有確定刪掉的檔案：不顯示也不能印，直到確定刪掉或同名檔案重新傳完。left_bad_：紀錄讀不到，不知道是哪一個，先都不能印。由 m_ 保護
  std::vector<std::string> suspects_; std::string suspect_seen_; bool left_bad_ = false;
  std::vector<std::string> retired_; bool retire(const std::string &sfn);      // 重新傳完、已經沒問題，但紀錄還沒改成功的檔名；tick 會再試
  OpResult clean_now(const std::string &want); bool suspect(const std::string &sfn, bool add); bool no_print(const std::string &sfn) const;
  OpResult std_upload(const std::string &name, int64_t need), std_finish(bool print, std::string *sfn, uint32_t *size);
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
  OpResult start_on_printer(const std::string &sfn, uint32_t size, uint32_t queued = 0);
  void on_job(const JobEvent &e);
  void find_job();
  void load_settings();
  // 開機時讀不到的紀錄先不改寫，免得用空的蓋掉原本的；tick 會再讀。一直讀不到或內容壞了，就把原檔改名成 .bad 留著
  enum Rec { HIST, STATS, SPOOLS, QUEUE, CUSTOM, RECS }; std::atomic<uint8_t> unread_{0}; int rec_tries_[RECS] = {}; uint64_t rec_next_ = 0; double old_spool_ = -1;      // old_spool_：0.4 記的那一捲剩幾克
  bool unread(Rec r) const { return unread_ >> r & 1; }
  void load_records();
  // 紀錄先改記憶體，由 tick 寫進內部儲存：寫入可能很慢，不能卡住和印表機的對話或停止按鈕
  bool hist_dirty_ = false, stats_dirty_ = false, job_dirty_ = false, spool_dirty_ = false, queue_dirty_ = false; uint64_t flush_at_ = 0;   // 由 m_ 保護
  std::mutex io_m_;                          // 一次只有一個人寫紀錄。順序是 io_m_ → m_
  bool flush_records(bool now = false);      // now：不等重試時間
  void save_job() { if (job_.active && job_.id && !job_.sfn.empty()) job_dirty_ = true; }        // 需持有 m_
  bool card_name(const std::string &name, std::string &sfn), drop_metas(const std::string &sfn);      // drop_metas：這個短檔名的每一種大小都作廢
  bool block_meta(uint32_t size, const std::string &name), store_blocks();      // 存進板子，重開之後也有效。回傳 false：沒存成功
  void unblock_meta(const std::string &name);
  static bool test_file(const std::string &sfn);      // 校正精靈做的測試件
  std::shared_ptr<GcodeMeta> find_meta(const std::string &sfn, uint32_t size, std::string *name) const;
  std::set<std::pair<uint32_t, std::string>> no_meta_;       // 由 m_ 保護：不能確定內容的檔案大小和檔名
  bool forget_file(const std::string &sfn);  // 回傳 false：還有紀錄讀不到，裡面可能有它。 檔案換過或刪掉了：紀錄裡的舊列印不能再印一次
  bool forget_saved(const std::string &sfn);  // 並確定已經存進板子：重開之後舊紀錄才不會配上新檔案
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
  std::vector<FileEntry> files_; bool files_ok_ = false; uint32_t files_epoch_ = 0;
  struct Hist { std::string name; time_t at; uint32_t secs; bool ok; std::string why; float grams; int cancelled; std::string sfn; uint32_t size = 0; float cost = -1; };      // cost：-1 = 沒有設定價錢
  std::vector<Hist> hist_;
  static std::string hist_item(const Hist &h);
  // 累計使用量；svc：每一項上次保養之後印了多久
  struct Svc { double secs = 0; time_t at = 0; };
  struct Stats { uint32_t jobs = 0, ok = 0; double secs = 0, grams = 0, cost = 0; Svc svc[3]; } stats_;
  // 線材：每一捲的剩餘重量，用量算在使用中的那一捲（use_，0 = 沒有）。佇列：排好的檔案，每次都要人確認床面才開始。都由 m_ 保護
  struct Spool { uint32_t id = 0; std::string name, material, color; double left = 0, price = 0; };      // price：每公斤的價錢
  std::vector<Spool> spools_; uint32_t use_ = 0;
  struct Queued { uint32_t id; std::string sfn, name; uint32_t size; };      // sfn 空白：檔案換過或刪掉了，要重新加入
  std::vector<Queued> queue_; uint32_t queue_rev_ = 0;
  uint32_t queue_wait_ = 0;      // queue_wait_：已要求開始、印表機還沒回答的那一個，知道結果才移除
  void queue_drop(uint32_t id); void queue_settle(); void queue_taken();                        // 印表機開始印的就是等回答的那一個：移除
  uint32_t new_id();                         // 隨機編號，重開也不會重複，舊分頁才不會動到別的項目
  // 這次列印已經結清的用量。和線材的餘額存在同一個檔案，才不會只寫成功一半
  struct Paid { uint32_t id = 0, size = 0; std::string sfn; double charged = 0, paid = 0; } paid_;
  bool adopt_paid(const PState &s);          // 重新連上同一次列印：接著上次結清的地方。回傳 false：結清的是別次列印
  bool job_old_ = false;                     // job.json 裡的列印確定已經結束，只是還沒刪掉
  bool job_known_ = false;                   // 重開之前有列印還沒結束
  bool can_settle(const PState &s) const;    // 知道目前用了多少，才能換捲
  Spool *spool_in_use();
  void charge(double used);                  // 把用到 used 克為止、還沒算的部分，算在使用中的那一捲
  void charge_so_far();                      // 換捲或改重量之前先結清
  void wear(uint32_t secs, bool en);         // 累計保養時間，到了就通知
  std::string spools_str() const, queue_str() const;
  void load_spools(const cJSON *o), load_queue(const cJSON *o);
  bool stock_op(const std::string &op, const cJSON *b, OpResult &r);      // 線材、佇列、保養。回傳 false：不是這裡的操作
  OpResult queue_start(uint32_t id, const std::string &file, uint32_t size);
  // 自訂按鈕與材料，由 m_ 保護。custom_rev_：每次儲存就換一個，舊分頁不會按到改過的按鈕
  struct Macro { std::string name; std::vector<std::string> lines; };
  struct Mat { std::string name; int nozzle = 0, bed = 0, fan = 0; };
  struct Custom { std::vector<Macro> macros; std::vector<Mat> mats; } custom_; uint32_t custom_rev_ = 0;
  static std::string custom_str(const Custom &c);
  static bool custom_parse(const cJSON *o, Custom &c, std::string &why);
  void load_custom(const cJSON *o);
  OpResult custom_save(const cJSON *b), macro_run(const cJSON *b, uint32_t job);
  static float grams_of(const GcodeMeta &m);
  static bool same_material(const std::string &a, const std::string &b);
  void first_layer(const PState &s);
  static std::string stats_str(const Stats &s);

  struct Temp { uint16_t n, ns, b, bs; };
  std::vector<Temp> temps_; uint64_t last_temp_ = 0;
  bool find_pending_ = false, find_restored_ = false; int find_tries_ = 0;
  uint64_t sd_try_ = 0, test_next_ = 0, retire_next_ = 0; std::atomic<bool> maint_{false};
  std::mutex bed_m_; Bed bed_; std::atomic<int> bed_mode_{0}; std::atomic<int> bed_z_{0}, bed_coarse_{0}, bed_rev_{0};   // 單位 0.01 mm
  // 通知只送給發生當下的那一組設定；換了主題、伺服器或關掉，排隊中的就作廢
  struct Notice { std::string title, body; bool urgent; int tries; uint64_t next; bool photo; };
  struct NoteTo { bool on = false; std::string server, topic, name, snap; } note_to_; uint32_t note_gen_ = 0;
  std::mutex note_m_; std::vector<Notice> notes_;      // 最內層的鎖，拿著它時不再拿別的
  void note_config(const Settings &s);
  Platform::Push send_notice(const NoteTo &to, const std::string &title, const std::string &body, bool urgent, std::string &err);
  Platform::Push send_photo(const NoteTo &to, const std::string &title, const std::string &body, std::string &err);
  std::string att_;                          // 正在提醒的那件事，只有 tick 使用
  uint64_t bed_next_ = 0;                    // 只有 tick 使用
};

bool valid_sfn(const std::string &s);
bool valid_host(const std::string &s);      // 網址名稱：小寫英文、數字和 -，最多 32 個字
bool gcode_tidy(std::string &l, std::string &why);       // 去掉註解和空白；false：不是一行可以送的指令
const char *gcode_reserved(const std::string &l);        // 由系統管理、不能自己送的指令，回傳原因；可以送就是 nullptr
bool gcode_live(const std::string &l);                   // 列印中也能送，不會影響動作與進度
bool gcode_heat_ok(const std::string &l, const Settings &lim, bool live, std::string &why);      // 不是加熱指令，或溫度沒有超過上限
bool parse_mesh(const std::vector<std::string> &lines, std::vector<std::vector<float>> &rows);
extern const char *UNSAVED;                 // 接在訊息後面：紀錄還沒寫進板子
bool write_file_atomic(const std::string &path, const std::string &data);
bool read_file(const std::string &path, std::string &out, size_t max = 512 * 1024);

} // namespace xlb
