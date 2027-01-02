// PrintFerry：切片軟體 → WiFi → ESP32 → USB 或 UART → 印表機自己的 SD 卡
#include <atomic>
#include <exception>
#include <unistd.h>
#include "api.h"
#include "app.h"
#include "plat.h"
#include "usb_link.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

using namespace xlb;
static constexpr int CORE1 = portNUM_PROCESSORS > 1 ? 1 : 0;      // C3、C6、S2 只有一個核心
static EspPlatform s_plat;
static LinkSd s_sd;
static Printer *s_pr; static App *s_app;

static std::atomic<uint32_t> s_beat_pr{0}, s_beat_app{0};

static void printer_task(void *) { for (;;) { s_pr->step(); s_beat_pr++; s_pr->wait_activity(50); } }
// 記憶體一時不夠：這一輪不做，下一輪再試，不要整塊板子重開。做完才算有進展，更新後一直失敗才會退回舊版
static void app_task(void *) { for (;;) { try { s_app->tick(); s_beat_app++; } catch (const std::exception &e) { ESP_LOGW("app", "%s", e.what()); } vTaskDelay(pdMS_TO_TICKS(500)); } }
static void ha_task(void *) { for (;;) { try { ha_tick(*s_app, s_plat.ha_dirty.exchange(false)); } catch (const std::exception &e) { s_plat.ha_dirty = true; ESP_LOGW("ha", "%s", e.what()); } vTaskDelay(pdMS_TO_TICKS(1000)); } }

static void notify_task(void *) { for (;;) { try { s_app->notify_tick(); } catch (const std::exception &e) { ESP_LOGW("push", "%s", e.what()); } vTaskDelay(pdMS_TO_TICKS(1000)); } }

extern "C" void app_main() {
  const bool erased = nvs_flash_init() != ESP_OK; if (erased) { nvs_flash_erase(); ESP_ERROR_CHECK(nvs_flash_init()); }
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  cut_begin(erased);
  const bool fs = fs_mount();
  bool ok = fs;                 // 所有必要功能都正常，才會確認這個版本可用
  if (!ok) ESP_LOGE("main", "內部儲存空間無法使用，設定不會保存");

  s_pr = new Printer(link_send, [] { return s_plat.ms(); });
  s_app = new App(s_plat, s_sd, *s_pr);
  s_app->begin();
  // 剛更新的版本要先通過自我檢查。檢查完之前不收檔案，退回舊版時就不會有傳到一半的 SD 卡。要在網頁和各工作啟動之前就擋好
  esp_ota_img_states_t st; std::string why;
  bool checking = esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
  if (checking && !s_app->maint_begin(why)) ok = false;
  ok = link_start(*s_pr, s_app->settings().baud) && ok;
  ok = xTaskCreatePinnedToCore(printer_task, "printer", 8192, nullptr, 8, nullptr, CORE1) == pdPASS && ok;
  ok = xTaskCreatePinnedToCore(app_task, "app", 10240, nullptr, 4, nullptr, CORE1) == pdPASS && ok;
  net_start(*s_app);
  ok = httpd_begin(*new Api(*s_app)) && ok;
  ok = xTaskCreatePinnedToCore(ha_task, "ha", 8192, nullptr, 3, nullptr, CORE1) == pdPASS && ok;
  if (xTaskCreatePinnedToCore(notify_task, "notify", 10240, nullptr, 2, nullptr, CORE1) != pdPASS) ESP_LOGE("main", "手機通知無法啟動");      // 不影響其他功能

  gpio_config_t g = {}; g.pin_bit_mask = 1ULL << (gpio_num_t)CONFIG_FERRY_RESET_PIN; g.mode = GPIO_MODE_INPUT; g.pull_up_en = GPIO_PULLUP_ENABLE;
  gpio_config(&g);
  int held = 0, up = 0; uint32_t a = 0, b = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(100));
    net_tick();
    if (s_plat.link_dirty) { s_plat.link_busy = true; s_plat.link_dirty = false; link_baud(s_app->settings().baud); s_plat.link_busy = false; }
    // 檔案系統、USB、網頁與各工作都建立成功，而且 30 秒後兩個主要工作都還在進展，才確認新版可用。
    // SD 卡或印表機反應慢時一輪可能要十幾秒，所以給到 150 秒；真的卡住才退回舊版。印表機沒開機不列入條件。
    if (checking && ++up >= 300) {
      if (up == 300) { a = s_beat_pr; b = s_beat_app; }
      // 確認沒寫成功就下一輪再試，期間仍不收檔案；一直不成功最後會退回舊版
      if (ok && s_beat_pr - a >= 3 && s_beat_app - b >= 3 && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) { checking = false; s_app->maint_end(); }
      else if (!ok || up >= 1500) { ESP_LOGE("main", "新版韌體自我檢查沒過，退回舊版"); esp_ota_mark_app_invalid_rollback_and_reboot(); }
    }
    held = gpio_get_level((gpio_num_t)CONFIG_FERRY_RESET_PIN) ? 0 : held + 1;
    if (held >= 80 && (checking || s_app->maint_begin(why, true))) {      // 按住 BOOT 8 秒：清除設定（不影響印表機與列印）。正在傳檔就等它結束
      ESP_LOGW("main", "清除設定");
      if (!s_app->flush_now()) ESP_LOGE("main", "有些列印紀錄沒有存成功");
      if (fs) ::unlink("/fs/settings.json"); else fs_format();      // 儲存空間壞了打不開：使用者要求清除，才重新格式化
      esp_restart();
    }
  }
}
