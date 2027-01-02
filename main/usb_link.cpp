#include "usb_link.h"
#if CONFIG_FERRY_USB
#include <atomic>
#include <cstring>
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/cdc_acm_host.h"
#include "usb/vcp_ch34x.h"
#include "usb/vcp_cp210x.h"
#include "usb/vcp_ftdi.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

namespace xlb {
static const char *TAG = "usb";
static Printer *s_pr;
static cdc_acm_dev_hdl_t s_cdc;
static SemaphoreHandle_t s_cdc_mtx;
static std::atomic<bool> s_cdc_lost{false};
static std::atomic<int> s_cdc_dev{0};          // (裝置位址 << 8) | 介面編號 + 1；0 = 沒有
static std::atomic<uint32_t> s_vid{0};         // 廠商編號 << 16 | 產品編號
static std::atomic<int> s_baud{115200};
static std::atomic<int> s_msc_addr{0};
static std::atomic<uint32_t> s_msc_gen{0};     // 每次接上隨身碟就加一；重新接上後位址可能相同
static msc_host_device_handle_t s_msc;
static msc_host_vfs_handle_t s_vfs;
static uint32_t s_msc_used;                    // 目前掛載的是哪一次接上的
static uint32_t s_msc_bad;                     // 這一次接上的收尾失敗過，不能再碰，要等它重新接上

static void lib_task(void *) {
  for (;;) {
    uint32_t f = 0;
    usb_host_lib_handle_events(portMAX_DELAY, &f);
    if (f & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
  }
}

static bool on_rx(const uint8_t *d, size_t n, void *) { s_pr->rx((const char *)d, n); return true; }
static void on_event(const cdc_acm_host_dev_event_data_t *e, void *) {
  if (e->type == CDC_ACM_HOST_DEVICE_DISCONNECTED || e->type == CDC_ACM_HOST_ERROR) s_cdc_lost = true;   // 由管理工作關閉，避免在回呼中等鎖
}

// 從描述元找出 CDC 控制介面。不能用猜的，否則可能佔到隨身碟的介面。
static void on_new_dev(usb_device_handle_t dev) {
  usb_device_info_t info;
  const usb_config_desc_t *cfg = nullptr;
  if (usb_host_device_info(dev, &info) != ESP_OK || usb_host_get_active_config_descriptor(dev, &cfg) != ESP_OK || !cfg) return;
  const usb_device_desc_t *dd = nullptr;
  if (usb_host_get_device_descriptor(dev, &dd) != ESP_OK || !dd) return;
  s_vid = (uint32_t)dd->idVendor << 16 | dd->idProduct;
  if (dd->idVendor == 0x1A86 || dd->idVendor == 0x10C4 || dd->idVendor == 0x0403) { ESP_LOGI(TAG, "USB 轉序列晶片 %04x:%04x", dd->idVendor, dd->idProduct); s_cdc_dev = info.dev_addr << 8 | 1; return; }
  int off = 0;
  const usb_standard_desc_t *d = (const usb_standard_desc_t *)cfg;
  while ((d = usb_parse_next_descriptor_of_type(d, cfg->wTotalLength, USB_B_DESCRIPTOR_TYPE_INTERFACE, &off))) {
    const usb_intf_desc_t *i = (const usb_intf_desc_t *)d;
    ESP_LOGI(TAG, "裝置 %d 介面 %d 類別 0x%02x", info.dev_addr, i->bInterfaceNumber, i->bInterfaceClass);
    if (i->bInterfaceClass == USB_CLASS_COMM) { s_cdc_dev = info.dev_addr << 8 | (i->bInterfaceNumber + 1); return; }
  }
}

static void on_msc(const msc_host_event_t *e, void *) {
  if (e->event == msc_host_event_t::MSC_DEVICE_CONNECTED) { s_msc_gen++; s_msc_addr = e->device.address; }
  else if (e->event == msc_host_event_t::MSC_DEVICE_DISCONNECTED) s_msc_addr = 0;
}

// 轉接晶片與 Arduino 類主機板用 DTR／RTS 接重置腳：開啟連線時若拉動它，正在列印的印表機會重開。
// 所以預設一律不碰。只有確定是晶片自己的 USB、不接重置腳的，才拉 DTR 表示電腦已連上（不拉的話它不會送資料）：
// STM32（0483、1EAF）、LPC176x（1D50）、RP2040（2E8A）。
static bool bridge(uint32_t id) { const uint16_t v = id >> 16; return v == 0x1A86 || v == 0x10C4 || v == 0x0403; }
static bool native(uint32_t id) { const uint16_t v = id >> 16; return v == 0x0483 || v == 0x1EAF || v == 0x1D50 || v == 0x2E8A; }
static esp_err_t open_port(uint32_t id, cdc_acm_host_open_config_t &c, cdc_acm_dev_hdl_t *h) {
  if (!bridge(id)) return cdc_acm_host_open_v2(&c, h);
  const cdc_acm_host_device_config_t d = {.connection_timeout_ms = 500, .out_buffer_size = 512, .in_buffer_size = 512, .event_cb = on_event, .data_cb = on_rx, .user_arg = nullptr};
  switch (id >> 16) {
    case 0x1A86: return ch34x_vcp_open(CH34X_PID_AUTO, 0, &d, h);
    case 0x10C4: return cp210x_vcp_open(CP210X_PID_AUTO, 0, &d, h);
    default: return ftdi_vcp_open(FTDI_PID_AUTO, 0, &d, h);
  }
}
void link_baud(int baud) { s_baud = baud; }      // 換鮑率：由 manager_task 比對，不同就重新開啟連線

bool link_send(const char *d, size_t n) {
  xSemaphoreTake(s_cdc_mtx, portMAX_DELAY);
  const bool ok = s_cdc && !s_cdc_lost && cdc_acm_host_data_tx_blocking(s_cdc, (const uint8_t *)d, n, 1000) == ESP_OK;
  xSemaphoreGive(s_cdc_mtx);
  return ok;
}

static std::atomic<int> used{0};                 // 目前這個連線用的鮑率
bool link_same() { return used == s_baud; }      // 0：沒有連線，也不能開始傳檔
static void manager_task(void *) {
  for (;;) {
    if (s_cdc && s_baud != used) s_cdc_lost = true;
    if (s_cdc_lost) {
      xSemaphoreTake(s_cdc_mtx, portMAX_DELAY);
      if (s_cdc) cdc_acm_host_close(s_cdc);
      s_cdc = nullptr; s_cdc_lost = false; used = 0;
      xSemaphoreGive(s_cdc_mtx);
      s_pr->disconnected();
      ESP_LOGW(TAG, "印表機斷線");
    }
    const int dev = s_cdc_dev;
    if (!s_cdc && dev) {
      cdc_acm_host_open_config_t c = {};
      c.vid = CDC_HOST_ANY_VID; c.pid = CDC_HOST_ANY_PID; c.interface_idx = (dev & 0xFF) - 1; c.dev_addr = dev >> 8;
      c.connection_timeout_ms = 500; c.out_buffer_size = 512; c.in_buffer_size = 1024;
      c.event_cb = on_event; c.data_cb = on_rx;
      cdc_acm_dev_hdl_t h = nullptr;
      const uint32_t id = s_vid;
      const esp_err_t e = open_port(id, c, &h);
      if (e == ESP_OK) {
        const int rate = s_baud;
        cdc_acm_line_coding_t lc = {.dwDTERate = (uint32_t)rate, .bCharFormat = 0, .bParityType = 0, .bDataBits = 8};
        // 設定沒成功印表機可能不會送資料：關掉重來，不要假裝已連線
        if (cdc_acm_host_line_coding_set(h, &lc) != ESP_OK || (native(id) && cdc_acm_host_set_control_line_state(h, true, false) != ESP_OK)) {
          ESP_LOGW(TAG, "序列埠設定失敗，重試");
          cdc_acm_host_close(h); s_cdc_lost = false;
          vTaskDelay(pdMS_TO_TICKS(1000));
          continue;
        }
        xSemaphoreTake(s_cdc_mtx, portMAX_DELAY);
        s_cdc = h; used = rate;
        xSemaphoreGive(s_cdc_mtx);
        s_pr->connected();
        ESP_LOGI(TAG, "印表機已連線");
      }
      else {
        ESP_LOGW(TAG, "開啟序列埠失敗：%s", esp_err_to_name(e));
        // 等待期間可能已經換成新接上的裝置，只清掉剛才試的那一個
        int tried = dev; if (e == ESP_ERR_NOT_FOUND) s_cdc_dev.compare_exchange_strong(tried, 0);
        vTaskDelay(pdMS_TO_TICKS(1500));
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

bool link_start(Printer &pr, int baud) {
  s_baud = baud;
  s_pr = &pr;
  s_cdc_mtx = xSemaphoreCreateMutex();
  if (!s_cdc_mtx) return false;
  usb_host_config_t hc = {};
  hc.intr_flags = ESP_INTR_FLAG_LEVEL1;
  if (usb_host_install(&hc) != ESP_OK || xTaskCreatePinnedToCore(lib_task, "usb_lib", 4096, nullptr, 12, nullptr, 0) != pdPASS) return false;
  cdc_acm_host_driver_config_t cc = {.driver_task_stack_size = 5120, .driver_task_priority = 11, .xCoreID = 0, .new_dev_cb = on_new_dev};
  if (cdc_acm_host_install(&cc) != ESP_OK) return false;
  msc_host_driver_config_t mc = {};
  mc.create_backround_task = true; mc.task_priority = 11; mc.stack_size = 4096; mc.core_id = 0; mc.callback = on_msc;
  if (msc_host_install(&mc) != ESP_OK) return false;
  return xTaskCreatePinnedToCore(manager_task, "usb_mgr", 5120, nullptr, 6, nullptr, 0) == pdPASS;
}

// ------------------------------------------------------------ SD 卡
bool UsbSd::mount(std::string &err) {
  if (!unmount()) { err = "上次的卡片還沒完全放開，請重新插拔 USB 線"; return false; }
  const uint32_t gen = s_msc_gen; const int a = s_msc_addr;
  if (!a) { err = "印表機沒有提供 SD 卡（請確認已更新「USB 寫入 SD 卡」版韌體）"; return false; }
  esp_err_t e = msc_host_install_device(a, &s_msc);
  if (e != ESP_OK) { s_msc = nullptr; err = std::string("讀不到卡片 ") + esp_err_to_name(e); return false; }
  s_msc_used = gen;
  esp_vfs_fat_mount_config_t mc = {};
  mc.format_if_mount_failed = false;             // 絕對不可格式化使用者的卡
  mc.max_files = 3; mc.allocation_unit_size = 0;
  e = msc_host_vfs_register(s_msc, "/sd", &mc, &s_vfs);
  if (e != ESP_OK) {
    s_vfs = nullptr;
    if (e == ESP_ERR_NOT_FINISHED) s_msc_bad = s_msc_used;      // 掛到一半失敗，又沒收拾乾淨：隔離到重新接上為止
    unmount();
    err = std::string("卡片格式不支援，請使用 FAT32 ") + esp_err_to_name(e);
    return false;
  }
  return true;
}
// 元件在回報失敗之前就已經拆掉一部分，同一個控制代碼不能再用第二次。所以每個只試一次；
// 失敗就把這次接上的裝置隔離，也不讓印表機載入卡片，直到 USB 重新接上。
bool UsbSd::unmount() {
  if (s_vfs) {
    const esp_err_t e = msc_host_vfs_unregister(s_vfs); s_vfs = nullptr;
    if (e != ESP_OK) { ESP_LOGE(TAG, "卸載失敗：%s", esp_err_to_name(e)); s_msc_bad = s_msc_used; }
  }
  if (s_msc) {
    const esp_err_t e = msc_host_uninstall_device(s_msc); s_msc = nullptr;
    if (e != ESP_OK) { ESP_LOGE(TAG, "放開隨身碟失敗：%s", esp_err_to_name(e)); s_msc_bad = s_msc_used; }
  }
  if (s_msc_bad && (s_msc_bad != s_msc_gen || !s_msc_addr)) s_msc_bad = 0;       // 已拔掉或重新接上
  return !s_msc_bad;
}
extern "C" const char *msc_host_vfs_drive(msc_host_vfs_handle_t);
bool UsbSd::short_name(const std::string &name, std::string &out) {
  FILINFO *fi = (FILINFO *)calloc(1, sizeof(FILINFO));
  if (!fi) return false;
  const FRESULT r = s_vfs ? f_stat((std::string(msc_host_vfs_drive(s_vfs)) + "/" + name).c_str(), fi) : FR_NOT_READY;
  if (r == FR_OK) out = fi->altname[0] ? fi->altname : fi->fname;
  free(fi);
  return r == FR_OK && !out.empty();
}
uint64_t UsbSd::free_bytes() {
  uint64_t t = 0, f = 0;
  return esp_vfs_fat_info("/sd", &t, &f) == ESP_OK ? f : 0;
}
} // namespace xlb
#endif
