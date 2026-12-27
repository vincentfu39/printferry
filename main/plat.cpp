#include "plat.h"
#include "util.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/md.h"
#include "mbedtls/pkcs5.h"
#include <cstring>
#include <sys/stat.h>

namespace xlb {
static esp_ota_handle_t s_ota; static const esp_partition_t *s_part; static std::atomic<bool> s_ota_busy{false}; static bool s_first;

uint64_t EspPlatform::ms() { return esp_timer_get_time() / 1000; }
time_t EspPlatform::now() { const time_t t = time(nullptr); return t > 1700000000 ? t : 0; }
void EspPlatform::random(uint8_t *d, size_t n) { esp_fill_random(d, n); }
void EspPlatform::pbkdf2(const std::string &pw, const uint8_t *salt, size_t sn, uint32_t it, uint8_t out[32]) {
  if (mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, (const uint8_t *)pw.data(), pw.size(), salt, sn, it, 32, out) != 0) esp_fill_random(out, 32);  // 失敗時絕不可能比對成功
}
std::string EspPlatform::sys_json() {
  size_t total = 0, used = 0; esp_littlefs_info("storage", &total, &used);
  return fmtf("{\"version\":\"%s\",\"heap\":%u,\"psram\":%u,\"uptime\":%llu,\"fs_free\":%u,\"reset\":%d}", esp_app_get_description()->version,
    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned long long)(ms() / 1000), (unsigned)(total - used), (int)esp_reset_reason());
}
void EspPlatform::settings_changed(bool network) { if (network) net_dirty = true; ha_dirty = true; link_dirty = true; }
void EspPlatform::restart() {
  static esp_timer_handle_t t;
  if (t) return;
  const esp_timer_create_args_t a = {.callback = [](void *) { esp_restart(); }, .arg = nullptr, .dispatch_method = ESP_TIMER_TASK, .name = "restart", .skip_unhandled_events = true};
  esp_timer_create(&a, &t); esp_timer_start_once(t, 1500000);
}
Platform::Push EspPlatform::push(const std::string &url, const std::string &json, std::string &err) {
  if (!net_online()) { err = "沒有連上 WiFi"; return Push::Retry; }
  esp_http_client_config_t c = {};
  c.url = url.c_str(); c.method = HTTP_METHOD_POST; c.timeout_ms = 10000; c.disable_auto_redirect = true; c.crt_bundle_attach = esp_crt_bundle_attach;
  esp_http_client_handle_t h = esp_http_client_init(&c);
  if (!h) { err = "通知伺服器的網址不正確"; return Push::Rejected; }
  esp_http_client_set_header(h, "Content-Type", "application/json");
  esp_http_client_set_post_field(h, json.data(), json.size());
  const esp_err_t e = esp_http_client_perform(h); const int st = esp_http_client_get_status_code(h);
  esp_http_client_cleanup(h);
  if (e != ESP_OK) { err = "連不到通知伺服器"; ESP_LOGW("push", "%s", esp_err_to_name(e)); return Push::Retry; }
  if (st >= 200 && st < 300) return Push::Ok;
  err = fmtf("通知伺服器回應 %d", st);
  return st == 429 || st >= 500 ? Push::Retry : Push::Rejected;
}
bool EspPlatform::ota_begin(std::string &err) {
  if (s_ota_busy.exchange(true)) { err = "已經在更新了"; return false; }
  s_part = esp_ota_get_next_update_partition(nullptr); s_first = true;
  if (!s_part || esp_ota_begin(s_part, OTA_WITH_SEQUENTIAL_WRITES, &s_ota) != ESP_OK) { s_ota_busy = false; err = "無法開始更新"; return false; }
  return true;
}
bool EspPlatform::ota_write(const char *d, size_t n, std::string &err) {
  if (s_first) {
    // 只收自己的韌體：檔頭之後就是專案名稱
    const size_t off = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    if (n < off + sizeof(esp_app_desc_t)) { err = "更新檔太小"; return false; }
    esp_app_desc_t ad; memcpy(&ad, d + off, sizeof ad); ad.project_name[sizeof ad.project_name - 1] = 0;
    if ((uint8_t)d[0] != ESP_IMAGE_HEADER_MAGIC || ad.magic_word != ESP_APP_DESC_MAGIC_WORD || strcmp(ad.project_name, "printferry")) { err = "這不是PrintFerry 的更新檔"; return false; }
    s_first = false;
  }
  if (esp_ota_write(s_ota, d, n) != ESP_OK) { err = "寫入更新失敗"; return false; }
  return true;
}
bool EspPlatform::ota_end(bool commit, std::string &err) {
  bool ok = false;
  if (!commit) esp_ota_abort(s_ota);
  else if (esp_ota_end(s_ota) != ESP_OK) err = "更新檔不完整或已損壞";
  else if (esp_ota_set_boot_partition(s_part) != ESP_OK) err = "無法切換到新版本";
  else ok = true;
  s_ota_busy = false;
  return ok;
}
bool fs_mount() {
  esp_vfs_littlefs_conf_t c = {}; c.base_path = "/fs"; c.partition_label = "storage"; c.format_if_mount_failed = true;
  if (esp_vfs_littlefs_register(&c) != ESP_OK) return false;
  mkdir("/fs/meta", 0775);
  return true;
}
}
