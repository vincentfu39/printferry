// 和印表機的連線。USB 主機（ESP32-S2／S3／P4）或 UART（任何 ESP32），編譯時選一種。
#pragma once
#include "platform.h"
#include "printer.h"
#include "sdkconfig.h"

namespace xlb {
#if CONFIG_FERRY_USB
struct UsbSd : SdPort {                          // 強化版韌體：把印表機的卡片當隨身碟
  bool mount(std::string &err) override;
  bool unmount() override;
  std::string path() override { return "/sd"; }
  bool short_name(const std::string &name, std::string &out) override;
  uint64_t free_bytes() override;
};
using LinkSd = UsbSd;
#else
struct NoSd : SdPort {                           // UART 只能逐行傳檔
  bool usable() const override { return false; }
  bool mount(std::string &err) override { err = "這塊板子用 UART 連接，不能直接存取卡片"; return false; }
  bool unmount() override { return true; }
  std::string path() override { return "/sd"; }
  bool short_name(const std::string &, std::string &) override { return false; }
  uint64_t free_bytes() override { return 0; }
};
using LinkSd = NoSd;
#endif
bool link_send(const char *d, size_t n);
bool link_start(Printer &pr, int baud);
void link_baud(int baud);
}
