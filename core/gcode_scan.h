// 邊傳檔邊分析 G-code：零件輪廓、圖層、縮圖、預估時間。檔案內容一個位元組都不改。
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include "util.h"

namespace xlb {

struct Pt { float x, y; };

struct ObjInfo {
  std::string name;
  std::vector<Pt> hull;       // 凸包，逆時針
  bool cancellable = true;    // Marlin 只支援 0–31
};

struct LayerInfo { uint32_t offset; float z; uint16_t rem_min; };   // rem_min 0xFFFF = 未知
struct Seg { uint32_t offset; int8_t obj; };                        // 從 offset 開始印哪個零件

struct Args;
struct GcodeMeta {
  uint32_t bytes = 0;
  std::vector<ObjInfo> objects;
  std::vector<LayerInfo> layers;
  std::vector<Seg> segs;
  std::vector<uint8_t> thumb;       // PNG
  uint32_t est_sec = 0;
  float filament_g = 0, filament_mm = 0;
  std::string filament_type;
  float min_x = 1e9f, min_y = 1e9f, max_x = -1e9f, max_y = -1e9f, max_z = 0;
  bool markers_native = false;      // 檔案原本就有 M486
  bool from_comments = false;       // 只有註解標示零件：看得到，但印表機不能單獨停止
  bool has_motion = false;
  bool too_many = false;            // 有零件的編號超過印表機能停止的 0–31

  int layer_at(uint32_t pos) const;       // -1 = 還沒開始第一層
  int obj_at(uint32_t pos) const;         // -1 = 不在任何零件上
  int remaining_min_at(uint32_t pos) const; // -1 = 未知
};

class GcodeScanner {
public:
  using Sink = std::function<bool(const char *, size_t)>;
  explicit GcodeScanner(Sink sink);
  bool write(const char *data, size_t len);     // sink 失敗時回傳 false
  bool finish();
  GcodeMeta &meta() { return m_; }
  // 經序列埠寫檔時用：不送註解，一行一行交出去，位置以印表機卡片裡的檔案為準
  std::function<bool(const std::string &)> lines;
  void budget(size_t room);                     // 記憶體少的板子：零件圖的資料放不下就不要，傳檔照常
  std::string bad;                              // 不能經序列埠傳的原因

private:
  static constexpr size_t LINE_MAX_ = 512;
  static constexpr int OBJ_MAX = 64, DIRS = 16;
  size_t thumb_max_ = 96 * 1024, layer_max_ = 6000, seg_max_ = 40000; bool seg_over_ = false, layer_over_ = false;

  struct Support { float d[DIRS]; Pt p[DIRS]; bool any = false; };

  bool out(size_t n);
  bool line(char *s, size_t n, bool nl);
  void comment(const char *s, size_t n);
  bool gcode(const char *s);
  bool record(char *s, size_t n);                     // 印表機會執行的那一行
  bool object_cmd(const char *a, bool numbered);      // M486
  void motion(const Args &a, int g);
  void extend(float x, float y);
  void set_obj(int idx);
  void flush_marker();
  int intern(const std::string &key);

  Sink sink_;
  GcodeMeta m_;
  std::string buf_;
  bool raw_line_ = false, ok_ = true, odd_ = false;      // odd_：有看不懂的零件標記，不知道印表機現在算在哪個零件上，不讓人單獨停止
  std::vector<Support> sup_;
  std::map<std::string, int> ids_;
  int cur_ = -1, pending_ = 0;
  bool has_pending_ = false, in_wipe_ = false;
  bool abs_xyz_ = true, abs_e_ = true;
  float x_ = 0, y_ = 0, z_ = 0, e_ = 0;
  float ex_ = 0, ey_ = 0; int eobj_ = -2;        // 上一段擠出的終點和零件；接著畫就不用再算一次起點
  uint16_t last_rem_ = 0xFFFF;
  std::vector<uint8_t> tcur_; Base64 b64_; bool in_thumb_ = false; uint32_t tarea_ = 0, tbest_ = 0;
};

std::string pretty_object_name(const std::string &raw);
// 整理成可以經序列埠傳的一行。回傳 0 不用送、1 可以送、-1 不能送（why 說明）
int serial_line(const char *s, std::string &out, std::string &why);
void plain_words(std::string &l);      // 一般 Marlin 在整行裡找 M29（關檔）和 M110（重設行號），不管是不是給人看的文字：不在開頭的改成小寫
uint32_t parse_duration(const char *s);   // "1d 2h 3m 4s"

} // namespace xlb
