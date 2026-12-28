// 校正精靈用的測試件：依床面大小和溫度產生 G-code。純 C++，可在電腦上測試。
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace xlb {

struct TestPrint {
  enum Kind { Shaper, Advance } kind = Shaper;
  float bed_x = 220, bed_y = 220;
  int nozzle = 210, bed = 55, fan = 100;     // fan：第二層起的風扇 %
  bool bowden = false;                       // 遠端擠出：回抽要長一點
  bool mesh = false;                         // 歸零後打開已經量好的調平資料
  bool accel = false;                        // 讀得到原本的加速度、印完能還原，才可以改
  char k_letter = 'K';                       // 目前使用中的那組線性擠出是 K 還是 L
  std::vector<float> vals;                   // 每一段（塔）或每一條線用的值
  std::vector<std::string> restore;          // 印完後還原的指令
};

static constexpr int SHAPER_N = 12, ADVANCE_N = 13;
// lo、hi 之間取值：頻率用等比（每段相差的比例相同），線性擠出用等差
std::vector<float> test_values(TestPrint::Kind k, float lo, float hi);
// 不能印時回傳 false 並說明原因
bool test_print(const TestPrint &t, const std::function<bool(const std::string &)> &line, std::string &why);

} // namespace xlb
