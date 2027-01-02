#include <cstring>
#include <mutex>
#include "app.h"
#include "plat.h"
#include "util.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mdns.h"

namespace xlb {
static const char *TAG = "net";
static App *s_app; static esp_netif_t *s_sta, *s_ap;
static std::atomic<bool> s_online{false}, s_ap_on{false}, s_want{false}, s_scanning{false};
static std::atomic<int64_t> s_offline_since{0};
static char s_ip[16] = ""; static std::mutex s_m;
static std::string s_host; static bool s_mdns = false;      // 只有 net_start 和 net_tick 會動

bool net_online() { return s_online; }
std::string net_ip() { std::lock_guard<std::mutex> l(s_m); return s_ip; }

static void on_wifi(void *, esp_event_base_t b, int32_t id, void *data) {
  if (b == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    if (s_online.exchange(false)) s_offline_since = esp_timer_get_time();
  }
  else if (b == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    const auto *e = (ip_event_got_ip_t *)data;
    { std::lock_guard<std::mutex> l(s_m); esp_ip4addr_ntoa(&e->ip_info.ip, s_ip, sizeof s_ip); }
    s_online = true; ESP_LOGI(TAG, "已連上 WiFi：http://%s  或 http://%s.local", s_ip, s_app->settings().host.c_str());
  }
}

// 設定熱點期間，把所有網域都指到自己，手機會自動跳出設定頁
static void dns_task(void *) {
  const int s = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons(53); a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (s < 0 || bind(s, (sockaddr *)&a, sizeof a)) { ESP_LOGE(TAG, "DNS 啟動失敗"); vTaskDelete(nullptr); }
  static uint8_t q[320];
  for (;;) {
    sockaddr_in c; socklen_t cl = sizeof c;
    const int n = recvfrom(s, q, 256, 0, (sockaddr *)&c, &cl);
    if (n < 17 || !s_ap_on || (q[2] & 0xF8) || q[4] || q[5] != 1) continue;     // 只處理單一標準查詢
    int p = 12; while (p < n && q[p]) { if (q[p] > 63) { p = n; break; } p += q[p] + 1; }
    if (p + 5 > n) continue;
    const int qe = p + 5; const bool A = q[p + 1] == 0 && q[p + 2] == 1;
    q[2] = 0x84 | (q[2] & 1); q[3] = 0; q[6] = 0; q[7] = A; memset(q + 8, 0, 4);
    int len = qe;
    if (A) { esp_netif_ip_info_t ip; esp_netif_get_ip_info(s_ap, &ip); const uint8_t h[] = {0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4}; memcpy(q + len, h, 12); memcpy(q + len + 12, &ip.ip.addr, 4); len += 16; }
    sendto(s, q, len, 0, (sockaddr *)&c, cl);
  }
}

static void set_ap(bool on) {
  if (on == s_ap_on) return;
  const Settings s = s_app->settings();
  if (on) {
    uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t c = {};
    snprintf((char *)c.ap.ssid, sizeof c.ap.ssid, "PrintFerry-%02X%02X", mac[4], mac[5]);
    c.ap.ssid_len = strlen((char *)c.ap.ssid); c.ap.max_connection = 4; c.ap.channel = 1; c.ap.authmode = WIFI_AUTH_OPEN;
    esp_wifi_set_mode(WIFI_MODE_APSTA); esp_wifi_set_config(WIFI_IF_AP, &c);
    ESP_LOGW(TAG, "已開啟熱點 %s", c.ap.ssid);
  }
  else esp_wifi_set_mode(WIFI_MODE_STA);
  s_ap_on = on;
}

static void apply_sta() {
  const Settings s = s_app->settings();
  s_want = false; esp_wifi_disconnect();
  if (s.ssid.empty()) return;
  wifi_config_t c = {};
  memcpy(c.sta.ssid, s.ssid.data(), std::min<size_t>(32, s.ssid.size()));
  memcpy(c.sta.password, s.wifi_pass.data(), std::min<size_t>(63, s.wifi_pass.size()));
  c.sta.threshold.authmode = s.wifi_pass.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
  c.sta.pmf_cfg.capable = true; c.sta.scan_method = WIFI_ALL_CHANNEL_SCAN; c.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
  esp_wifi_set_config(WIFI_IF_STA, &c);
  s_offline_since = esp_timer_get_time(); s_want = true;
  esp_wifi_connect();
}

void net_start(App &app) {
  s_app = &app;
  ESP_ERROR_CHECK(esp_netif_init());
  s_sta = esp_netif_create_default_wifi_sta(); s_ap = esp_netif_create_default_wifi_ap();
  s_host = app.settings().host; esp_netif_set_hostname(s_sta, s_host.c_str());
  wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&wc));
  esp_wifi_set_storage(WIFI_STORAGE_RAM);
  esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, nullptr);
  esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, nullptr);
  esp_wifi_set_mode(WIFI_MODE_STA);
  ESP_ERROR_CHECK(esp_wifi_start());
  esp_wifi_set_ps(WIFI_PS_NONE);                // 傳檔速度優先
  xTaskCreate(dns_task, "dns", 3072, nullptr, 3, nullptr);
  if (!app.settings().configured()) set_ap(true);
  apply_sta();
  if (mdns_init() == ESP_OK) {
    mdns_hostname_set(s_host.c_str()); s_mdns = true; mdns_instance_name_set("PrintFerry");
    mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
    mdns_txt_item_t t[] = {{"path", "/"}, {"api", "0.1"}, {"version", "1.9.0"}};
    mdns_service_add(nullptr, "_octoprint", "_tcp", 80, t, 3);      // 讓 OrcaSlicer 搜尋得到
  }
  setenv("TZ", "CST-8", 1); tzset();
  esp_sntp_config_t sc = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
  esp_netif_sntp_init(&sc);
}

void net_tick() {
  auto &pl = static_cast<EspPlatform &>(s_app->plat);
  static int64_t last = 0;
  const int64_t now = esp_timer_get_time();
  if (pl.net_dirty.exchange(false) && s_app->settings().configured()) apply_sta();
  // 改網址名稱不用重新連線；分享器上看到的名稱下次連線時才會換
  if (const std::string h = s_app->settings().host; h != s_host) { s_host = h; esp_netif_set_hostname(s_sta, h.c_str()); if (s_mdns) mdns_hostname_set(h.c_str()); }
  if (!s_want || s_scanning) return;
  if (!s_online && now - last > 10000000) { last = now; esp_wifi_connect(); }
  // 連不上超過 3 分鐘就開熱點，讓使用者仍能登入修改；連上後自動關閉
  if (s_app->settings().configured()) {
    if (!s_online && now - s_offline_since > 180000000LL) set_ap(true);
    else if (s_online && s_ap_on) set_ap(false);
  }
}

bool EspPlatform::in_setup_ap() { return s_ap_on; }

std::string EspPlatform::net_json() {
  wifi_ap_record_t ap = {}; int rssi = 0; std::string ssid;
  if (s_online && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) { rssi = ap.rssi; ssid = (char *)ap.ssid; }
  return "{\"mode\":\"" + std::string(s_online ? "sta" : "ap") + "\",\"ssid\":" + jstr(ssid) + ",\"ip\":\"" + (s_online ? net_ip() : "192.168.4.1") + "\",\"rssi\":" + std::to_string(rssi) + "}";
}

std::string EspPlatform::scan_json() {
  if (s_scanning.exchange(true)) return "[]";
  if (!s_online) esp_wifi_disconnect();         // 連線嘗試中不能掃描
  wifi_scan_config_t c = {};
  std::string o = "[";
  if (esp_wifi_scan_start(&c, true) == ESP_OK) {
    uint16_t n = 24; auto *r = (wifi_ap_record_t *)calloc(n, sizeof(wifi_ap_record_t));
    if (r && esp_wifi_scan_get_ap_records(&n, r) == ESP_OK) {
      std::vector<std::string> seen;
      for (int i = 0; i < n; i++) {
        const std::string s = (char *)r[i].ssid;
        if (s.empty() || std::find(seen.begin(), seen.end(), s) != seen.end()) continue;
        o += (seen.empty() ? "" : ",") + ("{\"ssid\":" + jstr(s)) + fmtf(",\"rssi\":%d,\"lock\":%s}", r[i].rssi, r[i].authmode == WIFI_AUTH_OPEN ? "false" : "true");
        seen.push_back(s);
      }
    }
    free(r);
  }
  s_scanning = false;
  return o + "]";
}
}
