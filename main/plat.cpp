#include "plat.h"
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include "util.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_littlefs.h"
#include "nvs.h"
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
size_t EspPlatform::room() { return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT); }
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
// 照片可能比記憶體大：先接上攝影機、確認真的是圖片，再一段一段轉送。攝影機沒說大小時才整張放進記憶體
bool EspPlatform::photo(const std::string &cam, const std::string &url, std::string &err) {
  if (!net_online()) { err = "沒有連上 WiFi"; return false; }
  struct Http { esp_http_client_handle_t h = nullptr; ~Http() { if (h) esp_http_client_cleanup(h); } } in, out;
  struct Mem { char *p = nullptr; ~Mem() { heap_caps_free(p); } } buf;
  constexpr int CHUNK = 2048; const uint64_t end = ms() + 30000;
  esp_http_client_config_t c = {};
  c.url = cam.c_str(); c.timeout_ms = 8000; c.disable_auto_redirect = true; c.crt_bundle_attach = esp_crt_bundle_attach;
  if (cam.find('@') != std::string::npos) c.auth_type = HTTP_AUTH_TYPE_BASIC;
  err = "攝影機的網址不正確"; if (!(in.h = esp_http_client_init(&c))) return false;
  err = "連不到攝影機"; if (esp_http_client_open(in.h, 0) != ESP_OK) return false;
  int64_t len = esp_http_client_fetch_headers(in.h);
  if (const int st = esp_http_client_get_status_code(in.h); st != 200) { err = fmtf("攝影機回應 %d", st); return false; }
  const bool known = len > 0; const size_t most = known ? 0 : heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 2u << 20 ? 1u << 20 : 48u << 10;
  if (len > 4 << 20) { err = "照片太大"; return false; }
  buf.p = (char *)heap_caps_malloc_prefer(known ? CHUNK : most, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
  err = "記憶體不足"; if (!buf.p) return false;
  // 最後一段至少留 64 個位元組，結尾標記才不會被切成兩半；有些攝影機會在結尾後面補幾個 0
  auto part = [](int64_t left) { return (size_t)(left <= CHUNK ? left : std::min<int64_t>(CHUNK, left - 64)); };
  auto ended = [&](size_t n) { for (size_t i = n > 64 ? n - 64 : 0; i + 1 < n; i++) if (!memcmp(buf.p + i, "\xFF\xD9", 2)) return true; return false; };
  auto pull = [&](size_t want, size_t n = 0) { while (n < want && ms() < end) { const int k = esp_http_client_read(in.h, buf.p + n, (int)(want - n)); if (k <= 0) break; n += k; } return n; };
  size_t n = pull(4);                            // 先看開頭：影片串流沒有結尾，不能等它收完
  err = "攝影機給的不是單張照片，請填拍照（snapshot）的網址，不是影片的"; if (n < 4 || memcmp(buf.p, "\xFF\xD8\xFF", 3)) return false;
  n = pull(known ? part(len) : most, n); if (known && n < part(len)) { err = "照片沒有收完整"; return false; }
  if (!known) {                                  // 有些攝影機傳完就斷線，不說大小：看 JPEG 的結尾
    if (n == most) { err = "照片太大"; return false; }
    len = n;
  }
  if (len == (int64_t)n && !ended(n)) { err = "照片沒有收完整"; return false; }
  c = {}; c.url = url.c_str(); c.method = HTTP_METHOD_PUT; c.timeout_ms = 15000; c.disable_auto_redirect = true; c.crt_bundle_attach = esp_crt_bundle_attach; c.buffer_size_tx = 1536;      // 標題和內文放在網址裡，比較長
  err = "通知伺服器的網址不正確"; if (!(out.h = esp_http_client_init(&c))) return false;
  esp_http_client_set_header(out.h, "Content-Type", "image/jpeg");
  err = "連不到通知伺服器"; if (esp_http_client_open(out.h, (int)len) != ESP_OK) return false;
  for (int64_t left = len;;) {
    for (size_t o = 0; o < n;) { const int k = esp_http_client_write(out.h, buf.p + o, (int)(n - o)); if (k <= 0 || ms() > end) return false; o += k; }
    if (!(left -= n)) break;
    n = pull(part(left)); if (n < part(left) || (left == (int64_t)n && !ended(n))) { err = "照片沒有收完整"; return false; }      // 不送最後一段，伺服器就不會收下壞的照片
  }
  if (esp_http_client_fetch_headers(out.h) < 0) return false;
  const int st = esp_http_client_get_status_code(out.h); err = fmtf("通知伺服器回應 %d", st);
  return st >= 200 && st < 300;
}
bool EspPlatform::reach(const std::string &url, std::string &err) {
  err = "沒有連上 WiFi"; if (!net_online()) return false;
  err = "插座的網址不正確"; const size_t a = url.find("://"); if (a == std::string::npos) return false;
  std::string h = url.substr(a + 3, url.find_first_of("/?#", a + 3) - a - 3), port = url[4] == 's' ? "443" : "80";
  if (const size_t u = h.rfind('@'); u != std::string::npos) h.erase(0, u + 1);
  if (const size_t c = h.rfind(':'); c != std::string::npos && h.find(']', c) == std::string::npos) { port = h.substr(c + 1); h.erase(c); }
  if (h.size() > 2 && h[0] == '[') h = h.substr(1, h.size() - 2);
  err = "連不到智慧插座"; addrinfo hint = {}, *r = nullptr; hint.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(h.c_str(), port.c_str(), &hint, &r) || !r) return false;
  bool ok = false; const int s = socket(r->ai_family, SOCK_STREAM, 0);
  if (s >= 0) {
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    if (!connect(s, r->ai_addr, r->ai_addrlen)) ok = true;
    else if (errno == EINPROGRESS) { fd_set w; FD_ZERO(&w); FD_SET(s, &w); timeval t = {4, 0}; int e = 0; socklen_t n = sizeof e; ok = select(s + 1, nullptr, &w, nullptr, &t) == 1 && !getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &n) && !e; }
    close(s);
  }
  freeaddrinfo(r); return ok;
}
Platform::Push EspPlatform::fetch(const std::string &url, std::string &err) {
  if (!net_online()) { err = "沒有連上 WiFi"; return Push::Retry; }
  esp_http_client_config_t c = {};
  c.url = url.c_str(); c.method = url.find("/api/webhook/") != std::string::npos ? HTTP_METHOD_POST : HTTP_METHOD_GET; c.timeout_ms = 8000; c.disable_auto_redirect = true; c.crt_bundle_attach = esp_crt_bundle_attach;
  esp_http_client_handle_t h = esp_http_client_init(&c);
  if (!h) { err = "插座的網址不正確"; return Push::Rejected; }
  const esp_err_t e = esp_http_client_perform(h); const int st = esp_http_client_get_status_code(h);
  esp_http_client_cleanup(h);
  if (e != ESP_OK) { err = "連不到智慧插座"; ESP_LOGW("off", "%s", esp_err_to_name(e)); return Push::Retry; }
  if (st >= 200 && st < 300) return Push::Ok;
  err = fmtf("智慧插座回應 %d", st);
  return st >= 500 ? Push::Retry : Push::Rejected;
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
    if ((uint8_t)d[0] != ESP_IMAGE_HEADER_MAGIC || ad.magic_word != ESP_APP_DESC_MAGIC_WORD || strcmp(ad.project_name, "printferry")) { err = "這不是 PrintFerry 的更新檔"; return false; }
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
static bool s_cut = true;
bool EspPlatform::cut() { return s_cut; }
bool EspPlatform::cut(bool on) {
  nvs_handle_t h; if (nvs_open("ferry", NVS_READWRITE, &h) != ESP_OK) return false;
  const bool ok = nvs_set_u8(h, "cut", on) == ESP_OK && nvs_commit(h) == ESP_OK; nvs_close(h);
  if (!ok) ESP_LOGW("plat", "cut: nvs write failed");
  return ok;
}
// 自動格式化會把設定和紀錄全部清掉，所以只在確定是空白、從來沒用過的時候才做。
// 成功打開過（NVS 有記）或開頭有 littlefs 記號的，打不開時就留著：剛更新的話會退回舊版，舊版還讀得到
static uint8_t fs_used(bool mark) {
  nvs_handle_t h; uint8_t v = 0; if (nvs_open("ferry", mark ? NVS_READWRITE : NVS_READONLY, &h) != ESP_OK) return 0;
  nvs_get_u8(h, "fs", &v); if (mark && !v && nvs_set_u8(h, "fs", 1) == ESP_OK) nvs_commit(h);
  nvs_close(h); return v;
}
static bool fs_blank() {
  if (fs_used(false)) return false;
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "storage"); if (!p) return false;
  for (size_t off : {0, 4096}) { char b[64]; if (esp_partition_read(p, off, b, sizeof b) != ESP_OK || std::string(b, sizeof b).find("littlefs") != std::string::npos) return false; }
  return true;
}
// 只有明明白白記著「沒有」才算沒有。讀不到、記號不見了、NVS 被清掉，都當成可能送到一半；全新的板子除外
void cut_begin(bool erased) {
  nvs_handle_t h; uint8_t v = 1; esp_err_t e = erased ? ESP_ERR_NVS_NOT_FOUND : nvs_open("ferry", NVS_READONLY, &h);
  if (e == ESP_OK) { e = nvs_get_u8(h, "cut", &v); nvs_close(h); }
  if (e == ESP_ERR_NVS_NOT_FOUND) { s_cut = !fs_blank(); EspPlatform().cut(s_cut); }
  else s_cut = e != ESP_OK || v;
}
void fs_format() { esp_littlefs_format("storage"); }
bool fs_mount() {
  esp_vfs_littlefs_conf_t c = {}; c.base_path = "/fs"; c.partition_label = "storage"; c.format_if_mount_failed = fs_blank();
  if (esp_vfs_littlefs_register(&c) != ESP_OK) return false;
  fs_used(true); mkdir("/fs/meta", 0775);
  return true;
}
}
