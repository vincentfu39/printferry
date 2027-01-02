// Home Assistant：MQTT 自動發現，HA 裡會自動出現感測器與按鈕。
#include "app.h"
#include "plat.h"
#include "util.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "mqtt_client.h"
#include <cstring>

namespace xlb {
static esp_mqtt_client_handle_t s_c; static std::atomic<bool> s_up{false}, s_announce{false};
static char s_id[20]; static std::string s_base; static QueueHandle_t s_cmd; static App *s_app;
static std::atomic<uint32_t> s_gen{0};            // 每次斷線或換設定就加一，舊指令作廢
struct HaCmd { char c; uint32_t gen, epoch, job; uint64_t at; };

static void on_mqtt(void *, esp_event_base_t, int32_t id, void *data) {
  auto *e = (esp_mqtt_event_handle_t)data;
  if (id == MQTT_EVENT_CONNECTED) { s_up = true; s_announce = true; }
  else if (id == MQTT_EVENT_DISCONNECTED) { s_up = false; s_gen++; }
  else if (id == MQTT_EVENT_DATA && e->topic_len && !e->retain) {        // 不理會保留的舊指令
    const std::string t(e->topic, e->topic_len), d(e->data, e->data_len);
    if (t == s_base + "/cmd") {
      char c = d == "pause" ? 'p' : d == "resume" ? 'r' : d == "stop" ? 's' : 0;
      // 停止不排隊；三個都綁定收到指令當下的這一次列印，一路帶到印表機
      if (c == 's') { const OpResult r = s_app->stop(s_app->pr.state().job_id); ESP_LOGI("ha", "%s", r.msg.c_str()); }
      else if (c) { const PState p = s_app->pr.state(); const HaCmd q = {c, s_gen, p.epoch, p.job_id, s_app->plat.ms()}; if (p.job_id) xQueueSend(s_cmd, &q, 0); }
    }
    else if (t == "homeassistant/status" && d == "online") s_announce = true;
  }
}

static void pub(const std::string &t, const std::string &v, bool retain) { esp_mqtt_client_enqueue(s_c, t.c_str(), v.data(), v.size(), 0, retain, true); }

static void announce(const Settings &s) {
  const std::string dev = ",\"availability_topic\":\"" + s_base + "/online\",\"device\":{\"identifiers\":[\"" + s_id + "\"],\"name\":" + jstr(s.name) + ",\"manufacturer\":\"PrintFerry\",\"model\":\"PrintFerry\",\"configuration_url\":\"http://" + net_ip() + "/\"}}";
  auto ent = [&](const char *kind, const char *key, const char *name, const std::string &extra) {
    pub(std::string("homeassistant/") + kind + "/" + s_id + "/" + key + "/config", std::string("{\"name\":\"") + name + "\",\"unique_id\":\"" + s_id + "_" + key + "\"" + extra + dev, true);
  };
  auto sens = [&](const char *key, const char *name, const char *unit, const char *cls, const char *icon) {
    std::string x = ",\"state_topic\":\"" + s_base + "/state\",\"value_template\":\"{{ value_json." + key + " }}\"";
    if (*unit) x += std::string(",\"unit_of_measurement\":\"") + unit + "\"";
    if (*cls) x += std::string(",\"device_class\":\"") + cls + "\"";
    if (*unit) x += ",\"state_class\":\"measurement\"";
    if (*icon) x += std::string(",\"icon\":\"") + icon + "\"";
    ent("sensor", key, name, x);
  };
  const bool E = s.lang == "en";
  sens("status", E ? "Status" : "狀態", "", "", "mdi:printer-3d"); sens("file", E ? "File" : "檔案", "", "", "mdi:file-document-outline");
  sens("progress", E ? "Progress" : "進度", "%", "", "mdi:progress-check"); sens("remaining", E ? "Time left" : "剩餘時間", "min", "duration", "");
  sens("nozzle", E ? "Nozzle temperature" : "噴頭溫度", "°C", "temperature", ""); sens("bed", E ? "Bed temperature" : "熱床溫度", "°C", "temperature", "");
  sens("layer", E ? "Layer" : "圖層", "", "", "mdi:layers"); sens("cancelled", E ? "Cancelled parts" : "已停止的零件", "", "", "mdi:cube-off-outline");
  sens("last", E ? "Last result" : "上次結果", "", "", "mdi:history"); sens("todo", E ? "To do" : "需要處理的事", "", "", "mdi:account-alert");
  ent("binary_sensor", "printing", E ? "Printing" : "正在列印", ",\"state_topic\":\"" + s_base + "/state\",\"value_template\":\"{{ 'ON' if value_json.printing else 'OFF' }}\",\"device_class\":\"running\"");
  ent("binary_sensor", "attention", E ? "Needs attention" : "需要你處理", ",\"state_topic\":\"" + s_base + "/state\",\"value_template\":\"{{ 'ON' if value_json.attention else 'OFF' }}\",\"device_class\":\"problem\"");
  auto btn = [&](const char *key, const char *name, const char *icon) { ent("button", key, name, ",\"command_topic\":\"" + s_base + "/cmd\",\"payload_press\":\"" + key + "\",\"icon\":\"" + icon + "\""); };
  btn("pause", E ? "Pause" : "暫停", "mdi:pause"); btn("resume", E ? "Resume" : "繼續", "mdi:play"); btn("stop", E ? "Stop print" : "停止列印", "mdi:stop");
  pub(s_base + "/online", "online", true);
  esp_mqtt_client_subscribe(s_c, (s_base + "/cmd").c_str(), 1);
  esp_mqtt_client_subscribe(s_c, "homeassistant/status", 1);
}

static std::string state(App &a) {
  const PState s = a.pr.state(); const JobInfo j = a.job();
  const bool E = a.en(); auto L = [&](const char *zh, const char *en) { return E ? en : zh; };
  const char *st = !s.connected ? L("未連線", "Offline") : s.halted && a.off_waiting() ? L("等插座斷電", "Waiting for power off") : s.halted || s.panic ? L("緊急停止", "Emergency stop") : !s.ready ? L("連線中", "Connecting") : a.uploading() ? L("傳檔中", "Uploading") : s.fil != Fil::None && s.job == Job::Paused ? (s.runout ? L("線材用完", "Out of filament") : L("換線中", "Changing filament")) : s.job == Job::Printing ? L("列印中", "Printing") : s.job == Job::Paused ? L("已暫停", "Paused") : L("待機", "Idle");
  const int layer = j.active ? a.job_layer(j, s) + 1 : 0, rem = j.active ? a.job_remaining_min(j, s) : -1;
  bool push; const std::string todo = a.attention(s, push);
  return "{\"last\":" + jstr(a.last_result()) + ",\"todo\":" + jstr(todo.empty() ? L("沒有", "None") : todo) + ",\"attention\":" + (todo.empty() ? "false" : "true") + ",\"status\":" + jstr(st) + ",\"file\":" + jstr(j.name.substr(0, 200)) + fmtf(",\"progress\":%.1f,\"remaining\":%s,\"nozzle\":%.1f,\"bed\":%.1f,\"layer\":\"%d/%d\",\"cancelled\":%d,\"printing\":%s}",
    s.size && j.active ? 100.0 * s.pos / s.size : 0.0, rem < 0 ? "0" : std::to_string(rem).c_str(), s.nozzle, s.bed, layer, j.meta ? (int)j.meta->layers.size() : 0,
    __builtin_popcount(j.cancelled), s.job == Job::Printing ? "true" : "false");
}

// 在專用工作中每秒呼叫一次
void ha_tick(App &app, bool changed) {
  static int n = 0; static bool first = true; static std::string last;
  if (first) {
    uint8_t m[6]; esp_read_mac(m, ESP_MAC_WIFI_STA); snprintf(s_id, sizeof s_id, "ferry_%02x%02x%02x", m[3], m[4], m[5]);
    s_base = std::string("printferry/") + s_id; s_cmd = xQueueCreate(4, sizeof(HaCmd)); s_app = &app;
  }
  if (changed || first) {
    first = false; s_gen++;
    if (!s_cmd) return;
    if (s_c) { s_up = false; esp_mqtt_client_stop(s_c); esp_mqtt_client_destroy(s_c); s_c = nullptr; }
    static Settings s; s = app.settings();
    if (s.mqtt_on && !s.mqtt_host.empty()) {
      static std::string lwt; lwt = s_base + "/online";
      esp_mqtt_client_config_t c = {};
      c.broker.address.hostname = s.mqtt_host.c_str(); c.broker.address.port = s.mqtt_port; c.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;
      if (!s.mqtt_user.empty()) { c.credentials.username = s.mqtt_user.c_str(); c.credentials.authentication.password = s.mqtt_pass.c_str(); }
      c.credentials.client_id = s_id;
      c.session.last_will.topic = lwt.c_str(); c.session.last_will.msg = "offline"; c.session.last_will.qos = 1; c.session.last_will.retain = 1; c.session.keepalive = 30;
      c.buffer.size = 2048; c.outbox.limit = 32768;
      s_c = esp_mqtt_client_init(&c);
      if (s_c) { esp_mqtt_client_register_event(s_c, MQTT_EVENT_ANY, on_mqtt, nullptr); esp_mqtt_client_start(s_c); }
    }
  }
  if (!s_c) return;
  HaCmd q;
  while (xQueueReceive(s_cmd, &q, 0) == pdTRUE) {
    const PState p = app.pr.state();
    if (!s_up || q.gen != s_gen || q.epoch != p.epoch || q.job != p.job_id || app.plat.ms() - q.at > 5000) { ESP_LOGW("ha", "指令過期，不執行"); continue; }
    const OpResult r = q.c == 'p' ? app.pause(q.job) : app.resume(q.job); ESP_LOGI("ha", "%s", r.msg.c_str());
  }
  if (!s_up) return;
  if (s_announce.exchange(false)) { announce(app.settings()); last.clear(); }
  if (++n % 2) return;
  const std::string now = state(app);
  if (now != last || n % 60 == 0) { last = now; pub(s_base + "/state", now, false); }
}
}
