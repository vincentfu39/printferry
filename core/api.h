// HTTP API：與實際的網頁伺服器無關，ESP32 和模擬器共用。
#pragma once
#include <mutex>
#include <string>
#include <vector>
#include "app.h"

namespace xlb {

struct Req {
  virtual ~Req() = default;
  std::string method, path, query, ip;
  int64_t length = 0;
  virtual std::string header(const char *name) = 0;
  virtual int read(char *b, size_t n) = 0;       // >0 位元組數；0 結束；<0 斷線
};
struct Reply {
  int status = 200;
  std::string type = "application/json; charset=utf-8", body, cookie, location;
  bool close = false;                            // 未讀完的內容就不要重用連線
};

class Api {
public:
  explicit Api(App &a) : app_(a) {}
  Reply handle(Req &r);
  static bool is_urgent(const std::string &path);   // 停止與急停：不排隊，直接處理
  static bool is_slow(const std::string &method, const std::string &path);   // 需要丟給背景工作的請求

private:
  struct Session { std::string token; uint64_t last; };
  bool session_ok(Req &r);
  bool key_ok(Req &r);
  Reply login(Req &r), setup(Req &r), upload_raw(Req &r), upload_octo(Req &r), settings_get(), settings_post(Req &r), ota(Req &r), octo(Req &r);
  std::string new_session();
  bool throttled(const std::string &ip);
  void note_fail(const std::string &ip, bool ok);

  App &app_;
  std::mutex m_;
  std::vector<Session> sess_;
  struct Fail { std::string ip; int n; uint64_t until; };
  std::vector<Fail> fails_;
};

} // namespace xlb
