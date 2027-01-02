// 在電腦上跑真正的 App/Api 與網頁，接模擬印表機。用法：xlb-sim <資料夾> <埠> [每毫秒位元組]
#include "../core/api.h"
#include "sim_marlin.h"
#include "sim_platform.h"
#include <arpa/inet.h>
#include <cstring>
#include <fstream>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <csignal>
using namespace xlb;
struct SockReq : Req {
  int fd; std::map<std::string, std::string> h; std::string rest; size_t off = 0;
  std::string header(const char *n) override { auto i = h.find(lower(n)); return i == h.end() ? "" : i->second; }
  int read(char *b, size_t n) override { if (off < rest.size()) { n = std::min(n, rest.size() - off); memcpy(b, rest.data() + off, n); off += n; return n; } return recv(fd, b, n, 0); }
};
static std::function<void(const std::string &)> s_poke;      // /sim/… 模擬真機事件
static void serve(int fd, Api &api) {
  for (;;) {
    std::string b; char t[4096]; size_t e;
    while ((e = b.find("\r\n\r\n")) == std::string::npos) { const ssize_t n = recv(fd, t, sizeof t, 0); if (n <= 0 || b.size() > 65536) { close(fd); return; } b.append(t, n); }
    SockReq r; r.fd = fd; std::stringstream s(b.substr(0, e)); std::string l, u; std::getline(s, l); { std::stringstream f(l); f >> r.method >> u; }
    while (std::getline(s, l)) { const size_t c = l.find(':'); if (c != std::string::npos) r.h[lower(l.substr(0, c))] = trim(l.substr(c + 1)); }
    r.rest = b.substr(e + 4); const size_t q = u.find('?'); r.path = u.substr(0, q); r.query = q == std::string::npos ? "" : u.substr(q + 1); r.length = atoll(r.header("content-length").c_str()); r.ip = "127.0.0.1";
    if (lower(r.header("expect")) == "100-continue") send(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25, 0);
    Reply x; std::string enc;
    if (r.path.compare(0, 5, "/api/") == 0) x = api.handle(r);
    else if (r.path.compare(0, 5, "/sim/") == 0) { s_poke(r.path.substr(5)); x.body = "{}"; }
    else { std::ifstream f("web/index.html"); (void)f; std::stringstream c; const std::string n = r.path == "/" ? "index.html" : r.path.substr(1); std::ifstream i("web/" + n, std::ios::binary); if (n.find("..") != std::string::npos || !i) { x.status = 404; } else { c << i.rdbuf(); x.body = c.str(); x.type = n.find(".js") != std::string::npos ? "text/javascript" : n.find(".css") != std::string::npos ? "text/css" : "text/html; charset=utf-8"; } }
    std::string o = "HTTP/1.1 " + std::to_string(x.status) + " X\r\nContent-Type: " + x.type + "\r\nContent-Length: " + std::to_string(x.body.size()) + "\r\nCache-Control: no-store\r\n" + (x.cookie.empty() ? "" : "Set-Cookie: " + x.cookie + "\r\n") + (x.close ? "Connection: close\r\n" : "") + "\r\n" + x.body;
    for (size_t p = 0; p < o.size();) { const ssize_t n = send(fd, o.data() + p, o.size() - p, 0); if (n <= 0) break; p += n; }
    if (x.close) { close(fd); return; }
  }
}
int main(int c, char **v) {
  signal(SIGPIPE, SIG_IGN);
  const std::string root = c > 1 ? v[1] : "/tmp/xlb/sim"; const int port = c > 2 ? atoi(v[2]) : 8765; const double rate = c > 3 ? atof(v[3]) : 2;
  for (auto d : {root, root + "/sd", root + "/fs", root + "/fs/meta"}) mkdir(d.c_str(), 0755);
  SimPlatform plat(root + "/fs"); SimMarlin mar(root + "/sd", rate); SimSd sd(mar, root + "/sd");
  std::atomic<bool> deaf{false};                 // 收不到緊急停止
  Printer pr([&](const char *d, size_t n) { if (!deaf || std::string(d, n).find("M112") == std::string::npos) mar.input(d, n); return true; }, [&] { return plat.ms(); }); mar.out = [&](const std::string &s) { pr.rx(s.data(), s.size()); };
  App app(plat, sd, pr); Api api(app); app.begin(); pr.connected();
  s_poke = [&](const std::string &e) { if (e == "runout") mar.runout(); else if (e == "deaf") deaf = true; else if (e == "cut") { pr.disconnected(); pr.hold_tx(); pr.connected(); } else if (e == "relink") { pr.disconnected(); deaf = false; mar.m27c = true; pr.connected(); } else if (e == "plr") { mar.set_plr(true); pr.disconnected(); pr.connected(); } else if (e == "old") { mar.old_fw = true; pr.disconnected(); pr.connected(); } else if (e == "power") { pr.disconnected(); mar.reset_board(); pr.connected(); } else if (e == "held") { mar.m27c = false; pr.disconnected(); pr.connected(); } else if (e == "fast") mar.rate_ = 40; else if (e == "cool") mar.heat_timeout = 1000; };
  std::thread([&] { for (;;) { mar.step(10); usleep(10000); } }).detach(); std::thread([&] { for (;;) { pr.step(); pr.wait_activity(50); } }).detach(); std::thread([&] { for (;;) { app.tick(); usleep(500000); } }).detach(); std::thread([&] { for (;;) { app.notify_tick(); sleep(1); } }).detach();
  const int s = socket(AF_INET, SOCK_STREAM, 0), one = 1; setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one); sockaddr_in a = {}; a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(s, (sockaddr *)&a, sizeof a) || listen(s, 16)) { perror("bind"); return 1; }
  printf("http://127.0.0.1:%d\n", port); fflush(stdout);
  for (;;) { const int f = accept(s, nullptr, nullptr); if (f >= 0) std::thread(serve, f, std::ref(api)).detach(); }
}
