#include <algorithm>
#include <cstring>
#include "api.h"
#include "plat.h"
#include "esp_http_server.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

extern const uint8_t web_start[] asm("_binary_index_html_gz_start");
extern const uint8_t web_end[] asm("_binary_index_html_gz_end");

namespace xlb {
#if CONFIG_SPIRAM
static constexpr int WORKERS = 4;
#else
static constexpr int WORKERS = 2;              // 記憶體少的板子
#endif
static Api *s_api; static QueueHandle_t s_q;

struct EspReq : Req {
  httpd_req_t *r; int64_t got = 0;
  explicit EspReq(httpd_req_t *q) : r(q) {
    method = q->method == HTTP_GET ? "GET" : q->method == HTTP_POST ? "POST" : "OTHER";
    const std::string u = q->uri; const size_t p = u.find('?');
    path = u.substr(0, p); query = p == std::string::npos ? "" : u.substr(p + 1);
    length = q->content_len;
    sockaddr_in6 a; socklen_t l = sizeof a; char b[48] = "";
    if (!getpeername(httpd_req_to_sockfd(q), (sockaddr *)&a, &l)) {
      if (a.sin6_family == AF_INET) inet_ntop(AF_INET, &((sockaddr_in *)&a)->sin_addr, b, sizeof b); else inet_ntop(AF_INET6, &a.sin6_addr, b, sizeof b);
    }
    ip = b;
  }
  std::string header(const char *n) override {
    const size_t l = httpd_req_get_hdr_value_len(r, n);
    if (!l || l > 1024) return "";
    std::string s(l + 1, 0);
    if (httpd_req_get_hdr_value_str(r, n, &s[0], l + 1) != ESP_OK) return "";
    s.resize(l); return s;
  }
  int read(char *b, size_t n) override {
    for (int tries = 0; tries < 6; tries++) {               // 每次最多等 5 秒，共 30 秒沒資料才放棄
      const int k = httpd_req_recv(r, b, n);
      if (k == HTTPD_SOCK_ERR_TIMEOUT) continue;
      if (k > 0) got += k;
      return k;
    }
    return -1;
  }
};

static const char *status_text(int s) {
  switch (s) {
    case 200: return "200 OK"; case 201: return "201 Created"; case 400: return "400 Bad Request"; case 401: return "401 Unauthorized";
    case 403: return "403 Forbidden"; case 404: return "404 Not Found"; case 405: return "405 Method Not Allowed"; case 409: return "409 Conflict";
    case 429: return "429 Too Many Requests"; case 503: return "503 Service Unavailable"; case 507: return "507 Insufficient Storage";
  }
  return "500 Internal Server Error";
}
static void security(httpd_req_t *r) {
  httpd_resp_set_hdr(r, "X-Content-Type-Options", "nosniff");
  httpd_resp_set_hdr(r, "Referrer-Policy", "no-referrer");
}

static void serve(httpd_req_t *r) {
  EspReq q(r);
  Reply x;
  try { x = s_api->handle(q); }
  catch (const std::exception &e) { ESP_LOGE("http", "%s: %s", r->uri, e.what()); x.status = 500; x.body = "{\"ok\":false,\"msg\":\"記憶體不足，請再試一次\"}"; x.close = true; }
  // 有未讀完的內容：先收掉，讓對方看得到錯誤訊息，而不是只看到連線中斷
  if (Api::is_urgent(q.path) && q.length > 0) x.close = true;      // 緊急操作不等對方送完內容
  else if (q.got < q.length && q.got >= 0) {
    const int64_t cap = x.status == 409 || x.status == 507 ? 64 << 20 : 64 << 10, t0 = esp_timer_get_time();
    char *b = (char *)malloc(4096);
    while (b && q.got < q.length && q.got < cap && esp_timer_get_time() - t0 < 60000000) if (q.read(b, 4096) <= 0) break;
    free(b);
    x.close = q.got < q.length;
  }
  httpd_resp_set_status(r, status_text(x.status));
  httpd_resp_set_type(r, x.type.c_str());
  httpd_resp_set_hdr(r, "Cache-Control", x.type == "image/png" ? "private, max-age=3600" : "no-store");
  security(r);
  if (!x.cookie.empty()) httpd_resp_set_hdr(r, "Set-Cookie", x.cookie.c_str());
  if (x.close) httpd_resp_set_hdr(r, "Connection", "close");
  httpd_resp_send(r, x.body.data(), x.body.size());
  if (x.close) httpd_sess_trigger_close(r->handle, httpd_req_to_sockfd(r));
}

static void worker(void *) {
  for (;;) {
    httpd_req_t *r;
    if (xQueueReceive(s_q, &r, portMAX_DELAY) != pdTRUE) continue;
    serve(r);
    httpd_req_async_handler_complete(r);
  }
}

static esp_err_t api_handler(httpd_req_t *r) {
  const std::string u = r->uri;
  if (!Api::is_slow(r->method == HTTP_POST ? "POST" : "GET", u.substr(0, u.find('?')))) { serve(r); return ESP_OK; }
  httpd_req_t *a = nullptr;
  if (httpd_req_async_handler_begin(r, &a) != ESP_OK) return ESP_FAIL;
  if (xQueueSend(s_q, &a, 0) != pdTRUE) {
    httpd_resp_set_status(a, status_text(503)); httpd_resp_sendstr(a, "{\"ok\":false,\"msg\":\"系統忙碌，請稍後再試\"}");
    httpd_sess_trigger_close(a->handle, httpd_req_to_sockfd(a));
    httpd_req_async_handler_complete(a);
  }
  return ESP_OK;
}

static esp_err_t page(httpd_req_t *r) {
  // 手機偵測熱點用的網址會落到這裡，導回首頁就會自動跳出設定畫面
  if (strcmp(r->uri, "/") && strncmp(r->uri, "/?", 2) && strcmp(r->uri, "/index.html")) {
    httpd_resp_set_status(r, "302 Found"); httpd_resp_set_hdr(r, "Location", net_online() ? "/" : "http://192.168.4.1/");
    return httpd_resp_sendstr(r, "");
  }
  static char tag[24]; if (!tag[0]) { char h[17]; esp_app_get_elf_sha256(h, sizeof h); snprintf(tag, sizeof tag, "\"%s\"", h); }      // 韌體沒換就不用重傳整個網頁
  char had[24] = "";
  httpd_resp_set_hdr(r, "ETag", tag);
  if (httpd_req_get_hdr_value_str(r, "If-None-Match", had, sizeof had) == ESP_OK && !strcmp(had, tag)) { httpd_resp_set_status(r, "304 Not Modified"); httpd_resp_set_hdr(r, "Cache-Control", "no-cache"); return httpd_resp_send(r, nullptr, 0); }
  httpd_resp_set_type(r, "text/html; charset=utf-8");
  httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
  httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
  httpd_resp_set_hdr(r, "Content-Security-Policy", "default-src 'self'; style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline'; img-src * data: blob:; font-src data:; frame-ancestors 'self' http: https:");
  security(r);
  return httpd_resp_send(r, (const char *)web_start, web_end - web_start);
}

bool httpd_begin(Api &api) {
  s_api = &api;
  s_q = xQueueCreate(6, sizeof(httpd_req_t *));
  bool ok = s_q;
  for (int i = 0; i < WORKERS && ok; i++) ok = xTaskCreatePinnedToCore(worker, "http_work", 12288, nullptr, 5, nullptr, portNUM_PROCESSORS > 1 ? 1 : 0) == pdPASS;
  if (!ok) return false;
  httpd_config_t c = HTTPD_DEFAULT_CONFIG();
  c.stack_size = 10240; c.max_open_sockets = 11; c.lru_purge_enable = true; c.uri_match_fn = httpd_uri_match_wildcard;
  c.recv_wait_timeout = 5; c.send_wait_timeout = 10; c.core_id = portNUM_PROCESSORS > 1 ? 1 : 0; c.max_uri_handlers = 4;
  httpd_handle_t h = nullptr;
  if (httpd_start(&h, &c) != ESP_OK) return false;
  const httpd_uri_t g = {"/api/*", HTTP_GET, api_handler, nullptr}, p = {"/api/*", HTTP_POST, api_handler, nullptr}, w = {"/*", HTTP_GET, page, nullptr};
  return httpd_register_uri_handler(h, &g) == ESP_OK && httpd_register_uri_handler(h, &p) == ESP_OK && httpd_register_uri_handler(h, &w) == ESP_OK;
}
}
