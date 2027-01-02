// 核心程式需要的平台功能。ESP32 與電腦模擬器各實作一份。
#pragma once
#include <cstdint>
#include <ctime>
#include <string>

namespace xlb {

struct SdPort {                                  // 透過 USB 掛載印表機的 SD 卡
  virtual ~SdPort() = default;
  virtual bool usable() const { return true; }   // false：這塊板子接不到卡片（UART）
  virtual bool mount(std::string &err) = 0;
  virtual bool unmount() = 0;                    // false：沒有完全放開，不能還給印表機
  virtual std::string path() = 0;                // 例如 "/sd"
  virtual bool short_name(const std::string &name, std::string &out) = 0;
  virtual uint64_t free_bytes() = 0;
};

struct Platform {
  virtual ~Platform() = default;
  virtual uint64_t ms() = 0;
  virtual time_t now() = 0;                      // 還沒對時則為 0
  virtual void random(uint8_t *d, size_t n) = 0;
  virtual void pbkdf2(const std::string &pw, const uint8_t *salt, size_t sn, uint32_t iter, uint8_t out[32]) = 0;
  virtual std::string data_dir() = 0;            // 例如 "/fs"
  virtual std::string net_json() = 0;            // {"mode":"ap|sta","ssid":..,"ip":..,"rssi":..}
  virtual std::string scan_json() = 0;           // [{"ssid":..,"rssi":..,"lock":true}]
  virtual std::string sys_json() = 0;            // {"version":..,"heap":..,"uptime":..}
  virtual size_t room() { return SIZE_MAX; }     // 現在最多能一次要到多大的記憶體
  virtual bool in_setup_ap() = 0;
  virtual void settings_changed(bool network) = 0;
  virtual bool link_settled() { return true; }   // false：新的鮑率還沒套用，現在傳檔會斷在中間
  // 送停止之類的指令之前先記下，印表機回答了才清掉；斷電也不能忘。寫不進去也要馬上回來，不能擋住緊急停止
  virtual bool cut() { return false; }           // 開機時的記號。讀不到、不見了也要算有
  virtual bool cut(bool) { return true; }        // true：確定存好了
  virtual void restart() = 0;                    // 稍後重開
  // 把通知送到手機（ntfy 格式的 JSON）。會等網路，只能在背景工作呼叫
  enum class Push { Ok, Retry, Rejected };
  virtual Push push(const std::string &url, const std::string &json, std::string &err) = 0;
  // 從攝影機抓一張照片，直接轉送到 url（ntfy 的附件）。沒送成就回傳失敗，由呼叫的人改送純文字
  virtual bool photo(const std::string &camera, const std::string &url, std::string &err) = 0;
  // 開一次網址，用來關智慧插座。Home Assistant 的 webhook 用 POST，其他用 GET
  virtual bool reach(const std::string &url, std::string &err) = 0;      // 只確認連得到，不送要求
  virtual Push fetch(const std::string &url, std::string &err) = 0;
  virtual bool ota_begin(std::string &err) = 0;
  virtual bool ota_write(const char *d, size_t n, std::string &err) = 0;
  virtual bool ota_end(bool commit, std::string &err) = 0;
};

} // namespace xlb
