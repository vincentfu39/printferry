// 模擬 PANDORE + Marlin 2.1.3（只模擬我們會用到的指令），供電腦測試。
#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "../core/platform.h"
#include "../core/util.h"
#include <algorithm>

class SimMarlin {
public:
  SimMarlin(std::string dir, double bytes_per_ms) : rate_(bytes_per_ms), dir_(std::move(dir)) {}
  std::function<void(const std::string &)> out;     // 輸出一段文字
  void input(const char *d, size_t n);
  void other(const char *d, size_t n) { bool f; { std::lock_guard<std::mutex> l(m_); f = framed_; framed_ = false; } input(d, n); std::lock_guard<std::mutex> l(m_); framed_ = f; }      // 另一台主機，用自己的序列埠
  void step(unsigned ms);
  bool released() { std::lock_guard<std::mutex> l(m_); return !mounted_; }
  std::string sfn_of(const std::string &name);
  // 測試用
  std::map<int, long> extruded;                    // 每個零件實際擠出的行數
  std::atomic<uint32_t> canceled{0}; std::atomic<double> rate_;
  std::atomic<bool> mute{false};
  std::atomic<bool> killed{false}; bool sdprinting = false, open_ = false;
  int m22_while_open = 0, starts = 0;
  void reset_board();
  void panel_pause() { std::lock_guard<std::mutex> l(m_); park(); }
  void runout() { std::lock_guard<std::mutex> l(m_); if (!sdprinting || !runout_en_) return; ran_out_ = true; say("//action:prompt_begin FilamentRunout T0"); say("//action:prompt_show"); say("//action:paused filament_runout 0"); change(false, true); }
  void filament_in() { std::lock_guard<std::mutex> l(m_); ran_out_ = false; }
  void panel_ok() { std::lock_guard<std::mutex> l(m_); answer(1); }          // 在印表機螢幕上按確認
  void set_plr(bool v) { std::lock_guard<std::mutex> l(m_); plr_data_ = v; }
  std::string folder;                              // 例如 "SUB/"：假裝目前的檔案在資料夾裡
  std::atomic<bool> no_sd_auto{false}, no_busy{false}; std::atomic<unsigned> home_ms{3000};      // 沒有編進自動回報進度（M27 S 就只是回答一次）、不會說自己在忙、歸零要多久
  std::atomic<unsigned> slow_abort{0};             // 一般 Marlin：正在加熱，這麼久之後才輪到停止。這段時間不處理指令，也不往前印
  std::atomic<bool> v2{false};                                 // 0.5.0 的強化版韌體：沒有 M7991
  std::atomic<bool> old_fw{false};                             // 沒有 M7995–M7999 的舊韌體
  std::atomic<bool> std_park{false}, ep{true}, quiet_pause{false};     // 一般 Marlin：暫停會不會停車等人、有沒有緊急解析器、暫停時 M27 說沒在列印
  std::atomic<bool> paren{false};                  // 編譯時打開了 PAREN_COMMENTS
  std::atomic<int> noise{0}, garble{0}, lose_ok{0}, cut_size{0};    // 接下來幾行收到時壞掉、回答沒送到、存檔少寫
  std::atomic<bool> no_area{false}, m27c{true}; double origin = 0;      // M115 不說床面大小、認不認得 M27 C、座標原點
  std::atomic<bool> bad_temp{false}, no_kill{false}, no_off{false}, panel_race{false}, serial_job{false};      // 溫度回報的數字壞掉、沒有真的停機、韌體沒有 M7992、另一台主機正在經序列埠列印、停機指令輪到之前剛好有人從螢幕開始列印
  std::atomic<bool> no_tune{false};                // 沒有編進共振補償與線性擠出
  bool saving() { std::lock_guard<std::mutex> l(m_); return saving_; }
  std::atomic<int> refuse_m21h{0};                 // 接下來幾次還卡會失敗
  double bed_at = 0.30, gap = 1.20;                // 床面的實際 Z；感測器觸發時噴頭離床面多高（正確偏移 = -gap）
  std::atomic<bool> g29_fail{false}, probe_fail{false};
  bool is_open() { std::lock_guard<std::mutex> l(m_); return open_; }
  bool panel_start(const std::string &name) { std::lock_guard<std::mutex> l(m_); if (killed || job_active() || owner_ == 2) return false; cal_end(); return load(name) && (start(), true); }      // 螢幕開始列印會送 M23，校正因此先結束
  void panel_move(double dz) { std::lock_guard<std::mutex> l(m_); cal_end(); set_["Z"] += dz; }          // 螢幕上的「移動軸」不經過 G-code，韌體在移動前就結束校正
  void panel_cmd(const std::string &s) { std::lock_guard<std::mutex> l(m_); if (killed) return; check_command(s); wrap_ = 0; exec(s); }
  void panel_release() { std::lock_guard<std::mutex> l(m_); if (job_active()) return; mounted_ = open_ = false; owner_ = 0; }
  void panel_mount() { std::lock_guard<std::mutex> l(m_); mounted_ = true; owner_ = 1; }
  bool usb_owned() { std::lock_guard<std::mutex> l(m_); return owner_ == 2; }
  bool recovering() { std::lock_guard<std::mutex> l(m_); return recover_; }
  bool cal() { std::lock_guard<std::mutex> l(m_); return cal_.on; }
  int prompt() { std::lock_guard<std::mutex> l(m_); return prompt_; }
  void set_prompt(int v) { std::lock_guard<std::mutex> l(m_); prompt_ = v; }
  std::atomic<bool> stray_ok{true}, lose_end{false};     // 螢幕操作會借用序列埠多回 ok；換線結束的那一行沒收到
  std::atomic<unsigned> cal_timeout{900000}, recover_ms{3000};
  uint32_t job_id() { std::lock_guard<std::mutex> l(m_); return job_; }
  std::vector<std::string> trace() { std::lock_guard<std::mutex> l(m_); return trace_; }
  void clear_trace() { std::lock_guard<std::mutex> l(m_); trace_.clear(); }
  double min_z() { std::lock_guard<std::mutex> l(m_); return min_z_; }
  bool homed() { std::lock_guard<std::mutex> l(m_); return trusted_; }
  double get(const char *k) { std::lock_guard<std::mutex> l(m_); return set_[k]; }
  double saved(const char *k) { std::lock_guard<std::mutex> l(m_); return eeprom_[k]; }
  bool home_ok_ = false;                           // 歸零做完才回 ok，和真機一樣
  void run_out_quietly() { std::lock_guard<std::mutex> l(m_); ran_out_ = true; }       // 選單開著的時候線材才用完
  std::atomic<int> disabled_by_answer{0}, purges{0}, homes{0}; std::atomic<bool> pid_fail{false}, store_fail{false}, plr_changed{false}, pid_end_partial{false};
  std::atomic<bool> reheat_seen{false}; std::atomic<unsigned> heat_timeout{45000};
  long ext(int i) { std::lock_guard<std::mutex> l(m_); return extruded[i]; }
  bool printing() { std::lock_guard<std::mutex> l(m_); return sdprinting; }
  double target() { std::lock_guard<std::mutex> l(m_); return ns_; }
  uint32_t pos() { std::lock_guard<std::mutex> l(m_); return pos_; }
private:
  void say(const std::string &s) { if (out && !mute) out(s + "\n"); }
  void exec(const std::string &c);
  void tune(const std::string &c);                 // M593、M900、M201、M204 的設定，序列埠和檔案裡的都走這裡
  void ok() { if (wrap_) { say(xlb::fmtf("XLB done r=%u", (unsigned)wrap_)); wrap_ = 0; } say("ok"); }
  void next_prompt() { prompt_ = prompt_ % 0x3FFF + 1; }       // 跳過 0
  void seed(uint32_t e) { if (!job_) job_ = (e * 2654435761u ^ boot_ * 40503u) | 1; if (!prompt_) prompt_ = job_ & 0x3FFF; }
  void new_job() { seed(t_); if (!++job_) ++job_; }
  // 床面校正，和韌體 xlb_link.cpp 相同
  struct Cal { bool on = false, tram = false; int gen = 0; double was = 1, ref = 0, off = 0, x = 0, y = 0, z = 0, steppers = 120; unsigned used = 0; } cal_;
  double cal_low() { return cal_.ref + std::max(1.0, .5 - cal_.off); }
  double cal_top() { return cal_.ref + std::max(5.0, 2 - cal_.off); }
  void cal_end() { if (!cal_.on) return; cal_.on = false; set_["timeout"] = cal_.steppers; set_["lev"] = cal_.was; }
  void cal_go(double x, double y, double z) { set_["X"] = cal_.x = x; set_["Y"] = cal_.y = y; set_["Z"] = cal_.z = z; min_z_ = std::min(min_z_, z); }
  void check_command(const std::string &c);
  void calibrate(const std::string &a);
  double plr_lev_ = 1; unsigned last_plr_ = 0;
  void end_recovery() { recover_ = false; set_["lev"] = plr_lev_; say(xlb::fmtf("XLB plr=end job=%u%s", (unsigned)job_, v2 ? "" : " v=3")); }
  bool job_active() const { return sdprinting || recover_ || (parked_ && parked_ < 10) || (parked_ >= 10 && parked_ < 20 && job_change_); }
  const char *busy_reason(bool in_cal = false) const { return recover_ ? "recovering" : job_active() ? "job" : plr_data_ ? "plr" : cal_.on && !in_cal ? "cal" : nullptr; }
  bool load(const std::string &name);
  void start();
  void pause_line();
  char step_ch() const;
  uint32_t boot_ = 0x51, job_ = 0, wrap_ = 0; unsigned last_ok_ = 0; int prompt_ = 0, owner_ = 1, slot_ = 0; bool homed_ = false, trusted_ = false, recover_ = false, asked_out_ = false, by_run_ = false; char last_step_ = 0; double min_z_ = 99;
  std::vector<std::string> trace_;
  void abort_print();
  // M25/M125：停車後卡在這裡等 M108，期間不處理序列指令
  void park() { if (!sdprinting) return; sdprinting = false; parked_ = 1; park_t_ = t_; own_ok_ = false; job_change_ = by_run_ = false; say("//action:paused"); }
  // 換線流程，訊息與 Marlin pause.cpp 相同。10 退料 11 等裝線 12 等加熱 13 加熱中 14 擠料 15 等選擇 20 PID
  void change(bool own_ok, bool job) { if (job) { sdprinting = false; say("//action:paused"); } job_change_ = job; by_run_ = ran_out_; own_ok_ = own_ok; parked_ = 10; park_t_ = t_; }
  void ask_insert() { parked_ = 11; next_prompt(); park_t_ = t_; say("echo:Insert filament and send M108"); say("//action:prompt_end"); say("//action:prompt_begin Nozzle Parked"); say("//action:prompt_button Continue"); say("//action:prompt_show"); }
  void answer(int s) { if (parked_ == 2) resume_ = true; else if (parked_ == 11) { parked_ = 14; park_t_ = t_; } else if (parked_ == 12) { parked_ = 13; park_t_ = t_; } else if (parked_ == 15 && s >= 0) { if (s && ran_out_) { runout_en_ = false; ran_out_ = false; disabled_by_answer++; } parked_ = s ? 16 : 14; park_t_ = t_; } }
  bool job_change_ = false, ran_out_ = false, runout_en_ = true, plr_data_ = false, heat_asked_ = false; int pid_c_ = 0, pid_n_ = 0;
  std::map<std::string, double> set_{{"z", 0}, {"k", 0.05}, {"fx", 40}, {"dx", .15}, {"fy", 40}, {"dy", .15}, {"plr", 0}, {"lev", 1}, {"Z", 0}, {"L", 0}, {"timeout", 120}, {"X", 0}, {"Y", 0}, {"ax", 1000}, {"ay", 1000}, {"ap", 1000}, {"at", 1000}}, eeprom_ = set_;
  bool framed_ = false;      // 收過 \x18：之後每一行都要有正確的 CRC（強化版第 3 版）
public: std::function<void(int)> on_act; private:
  unsigned stall_ = 0; int ep_ = 0; void parse(char c);      // 一般 Marlin 的緊急解析器：一個字一個字看，不管行號和檢查碼
  void act(int code);
  bool pend_abort_ = false; int parked_ = 0; unsigned park_t_ = 0; bool own_ok_ = false, resume_ = false;   // 1 移動中 2 等確認 3 回溫中
  std::string temps();
  std::mutex m_;
  std::string dir_, buf_, file_, sfn_, data_, curline_;
  double acc_ = 0;
  bool saving_ = false, std_paused_ = false; uint32_t last_n_ = 0; int noise_n_ = 0; std::string save_name_, save_data_;
  void object(const char *a);
  bool serial_line(std::string &l);              // 一般 Marlin 的行號、檢查碼與寫檔；回傳 false：這行已經處理完
  std::vector<std::string> q_;
  bool mounted_ = true, done_ = false;
  int active_ = -1;
  uint32_t pos_ = 0;
  unsigned t_ = 0, last_temp_ = 0, last_sd_ = 0, temp_iv_ = 0, sd_iv_ = 0, busy_until_ = 0, last_busy_ = 0;
  double n_ = 25, ns_ = 0, b_ = 24, bs_ = 0;
  int feed_ = 100, flow_ = 100;
  std::map<std::string, std::string> sfn_map_;
};

struct SimSd : xlb::SdPort {
  std::atomic<int> fail_unmounts{0}; std::atomic<bool> overlap{false};    // overlap：兩邊同時持有卡片，絕對不能發生
  SimMarlin &mar; std::string dir; bool mounted = false; int fail_mounts = 0; uint64_t space = 8ull << 30;
  SimSd(SimMarlin &m, std::string d) : mar(m), dir(std::move(d)) {}
  bool mount(std::string &err) override { if (fail_mounts > 0) { fail_mounts--; err = "模擬失敗"; return false; } if (!mar.usb_owned()) { err = "卡片使用中"; return false; } mounted = true; return true; }
  bool unmount() override { if (!mounted) return true; if (!mar.released()) overlap = true; if (fail_unmounts > 0) { fail_unmounts--; return false; } mounted = false; return true; }
  std::string path() override { return dir; }
  std::function<bool(int)> name_hook; int names = 0;      // 第幾次查短檔名時要失敗
  bool short_name(const std::string &n, std::string &o) override { if (name_hook && !name_hook(++names)) return false; o = mar.sfn_of(n); return true; }
  uint64_t free_bytes() override { return space; }
};
