// 共用小工具：純 C++，可在電腦上測試。
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace xlb {

bool starts_with(const char *s, const char *prefix);
inline bool starts_with(const std::string &s, const char *prefix) { return starts_with(s.c_str(), prefix); }
std::string trim(const std::string &s);
std::string lower(const std::string &s);

std::string json_escape(const std::string &s);          // 不含外層引號；無效 UTF-8 會換成 '?'
inline std::string jstr(const std::string &s) { return "\"" + json_escape(s) + "\""; }
std::string fmtf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

std::string url_encode(const std::string &s);
std::string url_decode(const std::string &s, bool plus_is_space = true);
std::string query_param(const std::string &query, const char *key);   // 已解碼

// 轉成 SD 卡可用的檔名。只接受 .gcode/.gco/.g；不合格回傳空字串。
std::string safe_gcode_name(const std::string &raw);

std::string hex(const uint8_t *d, size_t n);
bool unhex(const std::string &s, uint8_t *out, size_t n);
bool const_eq(const std::string &a, const std::string &b);

// 串流 base64 解碼
struct Base64 {
  uint32_t acc = 0; int bits = 0; bool bad = false;
  void feed(const char *s, size_t n, std::vector<uint8_t> &out);
};

} // namespace xlb
