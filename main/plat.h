#pragma once
#include <atomic>
#include "platform.h"
namespace xlb {
class App;
bool link_same();                // 目前的連線用的就是設定的鮑率（usb_link.cpp、uart_link.cpp）
struct EspPlatform : Platform {
  uint64_t ms() override; time_t now() override; size_t room() override;
  void random(uint8_t *d, size_t n) override;
  void pbkdf2(const std::string &pw, const uint8_t *salt, size_t sn, uint32_t iter, uint8_t out[32]) override;
  std::string data_dir() override { return "/fs"; }
  std::string net_json() override; std::string scan_json() override; std::string sys_json() override;
  bool in_setup_ap() override;
  void settings_changed(bool network) override;
  bool link_settled() override { return !link_dirty && !link_busy && link_same(); }
  bool cut() override; bool cut(bool on) override;
  void restart() override;
  Push push(const std::string &url, const std::string &json, std::string &err) override;
  bool photo(const std::string &camera, const std::string &url, std::string &err) override;
  bool reach(const std::string &url, std::string &err) override;
  Push fetch(const std::string &url, std::string &err) override;
  bool ota_begin(std::string &err) override;
  bool ota_write(const char *d, size_t n, std::string &err) override;
  bool ota_end(bool commit, std::string &err) override;
  std::atomic<bool> net_dirty{false}, ha_dirty{false}, link_dirty{false}, link_busy{false};
};
void cut_begin(bool erased);     // 要在 fs_mount 之前
bool fs_mount(); void fs_format();
// net.cpp
void net_start(App &app);
void net_tick();                 // 斷線重試、備援熱點
bool net_online();
std::string net_ip();
// httpd.cpp
class Api;
bool httpd_begin(Api &api);
// ha.cpp
void ha_tick(App &app, bool settings_changed);
}
