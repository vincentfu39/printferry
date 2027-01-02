#pragma once
#include "../core/platform.h"
#include <CommonCrypto/CommonKeyDerivation.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include <functional>
#include <mutex>
#include <vector>
struct SimPlatform : xlb::Platform {
  std::string dir; bool ap = true; std::atomic<int> restarts{0};
  std::string otabuf;
  explicit SimPlatform(std::string d) : dir(std::move(d)) {}
  // hit：SD 測試寫滿 4 MB 之後、讀回來之前一定會問時間，那時改壞 4 個位元組；改好變成 2
  std::atomic<int> hit{0}; std::string hit_path; std::mutex hit_m;
  void spoil() { std::lock_guard<std::mutex> l(hit_m); if (hit != 1) return; const int fd = ::open(hit_path.c_str(), O_RDWR); if (fd < 0) return; const off_t at = 4 * 1024 * 1024 - 100; char z[4]; if (lseek(fd, 0, SEEK_END) >= 4 * 1024 * 1024 && pread(fd, z, 4, at) == 4) { for (char &c : z) c = ~c; if (pwrite(fd, z, 4, at) == 4) hit = 2; } ::close(fd); }
  uint64_t ms() override { if (hit == 1) spoil(); return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
  time_t now() override { return time(nullptr); }
  void random(uint8_t *d, size_t n) override { arc4random_buf(d, n); }
  void pbkdf2(const std::string &p, const uint8_t *s, size_t sn, uint32_t it, uint8_t o[32]) override { CCKeyDerivationPBKDF(kCCPBKDF2, p.data(), p.size(), s, sn, kCCPRFHmacAlgSHA256, it, o, 32); }
  std::string data_dir() override { return dir; }
  std::atomic<size_t> big{SIZE_MAX}; size_t room() override { return big; }
  std::string net_json() override { return "{\"mode\":\"sta\",\"ssid\":\"工作室\",\"ip\":\"127.0.0.1\",\"rssi\":-52}"; }
  std::string scan_json() override { return "[{\"ssid\":\"工作室\",\"rssi\":-48,\"lock\":true},{\"ssid\":\"Guest\",\"rssi\":-70,\"lock\":false}]"; }
  std::string sys_json() override { return "{\"version\":\"0.1.0-sim\",\"heap\":180000,\"psram\":7800000,\"uptime\":3600,\"fs_free\":4000000}"; }
  bool in_setup_ap() override { return ap; }
  void settings_changed(bool) override {}
  std::atomic<bool> half{false}, half_bad{false}; std::function<void(bool)> on_half; bool cut() override { return half; } bool cut(bool v) override { if (on_half) on_half(v); if (half_bad) return false; half = v; return true; }
  void restart() override { restarts++; }
  std::mutex pm; std::vector<std::string> pushed; std::atomic<int> push_result{0};      // 0 成功 1 暫時失敗 2 被拒絕
  Push push(const std::string &url, const std::string &json, std::string &err) override { if (push_result) { err = "模擬失敗"; return push_result == 1 ? Push::Retry : Push::Rejected; } std::lock_guard<std::mutex> l(pm); pushed.push_back(url + " " + json); return Push::Ok; }
  std::vector<std::string> photos; std::atomic<int> photo_result{0}; bool photo(const std::string &cam, const std::string &url, std::string &err) override { if (photo_result) { err = "連不到攝影機"; return false; } std::lock_guard<std::mutex> l(pm); photos.push_back(cam + " " + url); return true; }
  std::atomic<bool> offline{false}, settled{true}; bool link_settled() override { return settled; } bool reach(const std::string &, std::string &err) override { if (offline) err = "連不到智慧插座"; return !offline; }
  std::atomic<int> fetch_result{0}; std::function<void()> on_fetch; std::vector<std::string> fetched; Push fetch(const std::string &url, std::string &err) override { if (on_fetch) on_fetch(); if (fetch_result) { err = "模擬失敗"; return fetch_result == 1 ? Push::Retry : Push::Rejected; } std::lock_guard<std::mutex> l(pm); fetched.push_back(url); return Push::Ok; }
  bool ota_begin(std::string &) override { otabuf.clear(); return true; }
  bool ota_write(const char *d, size_t n, std::string &) override { otabuf.append(d, n); return true; }
  bool ota_end(bool c, std::string &e) override { if (c && (otabuf.empty() || (uint8_t)otabuf[0] != 0xE9)) { e = "這不是 PrintFerry 的更新檔"; return false; } return true; }
};
