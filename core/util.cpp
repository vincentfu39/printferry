#include "util.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cctype>

namespace xlb {

bool starts_with(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }

std::string trim(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (unsigned char)s[a] <= ' ') a++;
  while (b > a && (unsigned char)s[b - 1] <= ' ') b--;
  return s.substr(a, b - a);
}

std::string lower(const std::string &s) {
  std::string r = s;
  for (auto &c : r) if (c >= 'A' && c <= 'Z') c += 32;
  return r;
}

// 傳回合法 UTF-8 字元的長度，不合法則為 0
static int utf8_len(const unsigned char *p, size_t left) {
  const unsigned char c = p[0];
  int n = c < 0x80 ? 1 : (c >= 0xC2 && c < 0xE0) ? 2 : (c >= 0xE0 && c < 0xF0) ? 3 : (c >= 0xF0 && c < 0xF5) ? 4 : 0;
  if (!n || (size_t)n > left) return 0;
  for (int i = 1; i < n; i++) if ((p[i] & 0xC0) != 0x80) return 0;
  if (c == 0xE0 && p[1] < 0xA0) return 0;
  if (c == 0xED && p[1] >= 0xA0) return 0;
  if (c == 0xF0 && p[1] < 0x90) return 0;
  if (c == 0xF4 && p[1] >= 0x90) return 0;
  return n;
}

std::string json_escape(const std::string &s) {
  std::string o; o.reserve(s.size() + 8);
  const unsigned char *p = (const unsigned char *)s.data();
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = p[i];
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; i++; }
    else if (c == '\n') { o += "\\n"; i++; }
    else if (c < 0x20 || c == 0x7F) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; i++; }
    else {
      const int n = utf8_len(p + i, s.size() - i);
      if (!n) { o += '?'; i++; } else { o.append(s, i, n); i += n; }
    }
  }
  return o;
}

std::string fmtf(const char *fmt, ...) {
  char b[512];
  va_list a; va_start(a, fmt);
  const int n = vsnprintf(b, sizeof b, fmt, a);
  va_end(a);
  if (n < 0) return "";
  if (n < (int)sizeof b) return std::string(b, n);
  std::string s(n + 1, 0);
  va_start(a, fmt); vsnprintf(&s[0], s.size(), fmt, a); va_end(a);
  s.resize(n);
  return s;
}

static int hexv(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c |= 32;
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

std::string url_encode(const std::string &s) {
  std::string o;
  for (unsigned char c : s) if (isalnum(c) || strchr("-_.~", c)) o += (char)c; else o += fmtf("%%%02X", c);
  return o;
}
std::string url_decode(const std::string &s, bool plus) {
  std::string o; o.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '%' && i + 2 < s.size() && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) {
      o += (char)(hexv(s[i + 1]) * 16 + hexv(s[i + 2])); i += 2;
    }
    else o += (plus && s[i] == '+') ? ' ' : s[i];
  }
  return o;
}

std::string query_param(const std::string &q, const char *key) {
  const size_t kl = strlen(key);
  size_t p = 0;
  while (p < q.size()) {
    size_t e = q.find('&', p); if (e == std::string::npos) e = q.size();
    if (e - p > kl && q.compare(p, kl, key) == 0 && q[p + kl] == '=') return url_decode(q.substr(p + kl + 1, e - p - kl - 1));
    p = e + 1;
  }
  return "";
}

std::string safe_gcode_name(const std::string &raw) {
  std::string s = raw;
  const size_t slash = s.find_last_of("/\\");
  if (slash != std::string::npos) s = s.substr(slash + 1);
  s = trim(s);
  const size_t dot = s.rfind('.');
  if (dot == std::string::npos) return "";
  const std::string ext = lower(s.substr(dot));
  if (ext != ".gcode" && ext != ".gco" && ext != ".g") return "";
  std::string stem = s.substr(0, dot), out;
  // Marlin 的長檔名緩衝區有限，連副檔名最多用 60 個 UTF-16 單位
  const size_t maxu = 60 - ext.size();
  size_t units = 0;
  const unsigned char *p = (const unsigned char *)stem.data();
  for (size_t i = 0; i < stem.size();) {
    int n = utf8_len(p + i, stem.size() - i);
    const bool bad = !n || p[i] < 0x20 || p[i] == 0x7F || (n == 1 && strchr("\"*:<>?|;", p[i]));
    if (!n) n = 1;
    const size_t u = n == 4 ? 2 : 1;
    if (units + u > maxu) break;
    if (bad) out += '_'; else out.append(stem, i, n);
    units += u; i += n;
  }
  // 開頭是點的檔案 Marlin 會隱藏
  while (!out.empty() && (out[0] == '.' || out[0] == ' ')) out.erase(0, 1);
  while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
  if (out.empty()) out = "print";
  // Windows/Marlin 特殊名稱
  if (lower(out) == "xlbup") out += "_";
  return out + (ext == ".g" ? ".gcode" : ext);
}

std::string hex(const uint8_t *d, size_t n) {
  static const char *H = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; i++) { s += H[d[i] >> 4]; s += H[d[i] & 15]; }
  return s;
}

bool unhex(const std::string &s, uint8_t *out, size_t n) {
  if (s.size() != n * 2) return false;
  for (size_t i = 0; i < n; i++) {
    const int a = hexv(s[2 * i]), b = hexv(s[2 * i + 1]);
    if (a < 0 || b < 0) return false;
    out[i] = a * 16 + b;
  }
  return true;
}

bool const_eq(const std::string &a, const std::string &b) {
  if (a.size() != b.size()) return false;
  unsigned char d = 0;
  for (size_t i = 0; i < a.size(); i++) d |= a[i] ^ b[i];
  return d == 0;
}

void Base64::feed(const char *s, size_t n, std::vector<uint8_t> &out) {
  for (size_t i = 0; i < n; i++) {
    const char c = s[i];
    int v;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '+') v = 62;
    else if (c == '/') v = 63;
    else { if (c != '=' && c != ' ' && c != '\r') bad = true; continue; }
    acc = acc << 6 | v; bits += 6;
    if (bits >= 8) { bits -= 8; out.push_back(acc >> bits & 0xFF); }
  }
}

} // namespace xlb
