#pragma once
#include <atomic>
#include "platform.h"
namespace xlb {
class App;
struct EspPlatform : Platform {
  uint64_t ms() override; time_t now() override;
  void random(uint8_t *d, size_t n) override;
  void pbkdf2(const std::string &pw, const uint8_t *salt, size_t sn, uint32_t iter, uint8_t out[32]) override;
  std::string data_dir() override { return "/fs"; }
  std::string net_json() override; std::string scan_json() override; std::string sys_json() override;
  bool in_setup_ap() override;
  void settings_changed(bool network) override;
  void restart() override;
  Push push(const std::string &url, const std::string &json, std::string &err) override;
  bool ota_begin(std::string &err) override;
  bool ota_write(const char *d, size_t n, std::string &err) override;
  bool ota_end(bool commit, std::string &err) override;
  std::atomic<bool> net_dirty{false}, ha_dirty{false}, link_dirty{false};
};
bool fs_mount();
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
