#include "multipart.h"
#include "util.h"
#include <cstring>

namespace xlb {

std::string header_param(const std::string &h, const char *key) {
  const std::string l = lower(h), k = std::string(key) + "=";
  size_t p = 0;
  while ((p = l.find(k, p)) != std::string::npos) {
    if (p == 0 || l[p - 1] == ';' || l[p - 1] == ' ' || l[p - 1] == '\t') break;
    p += k.size();
  }
  if (p == std::string::npos) return "";
  p += k.size();
  std::string v;
  if (p < h.size() && h[p] == '"') {
    for (p++; p < h.size() && h[p] != '"'; p++) {
      if (h[p] == '\\' && p + 1 < h.size() && (h[p + 1] == '"' || h[p + 1] == '\\')) p++;
      v += h[p];
    }
  }
  else while (p < h.size() && h[p] != ';' && h[p] != ' ' && h[p] != '\r') v += h[p++];
  return v;
}

Multipart::Multipart(const std::string &ct) {
  if (lower(ct).find("multipart/form-data") == std::string::npos) return;
  const std::string b = header_param(ct, "boundary");
  if (!b.empty() && b.size() <= 100) { delim_ = "\r\n--" + b; buf_ = "\r\n"; }
}

bool Multipart::emit(const char *d, size_t n) {
  if (!n) return true;
  if (is_file_) return on_file_data ? on_file_data(d, n) : true;
  std::string &f = fields[name_];
  if (f.size() + n > 1024 || fields.size() > 16) return false;
  f.append(d, n);
  return true;
}

bool Multipart::begin_part(const std::string &h) {
  name_.clear(); is_file_ = false;
  std::string fname; bool has_fname = false;
  size_t p = 0;
  while (p < h.size()) {
    size_t e = h.find("\r\n", p); if (e == std::string::npos) e = h.size();
    const std::string ln = h.substr(p, e - p);
    if (lower(ln).compare(0, 20, "content-disposition:") == 0) {
      name_ = header_param(ln, "name");
      has_fname = lower(ln).find("filename") != std::string::npos;
      fname = header_param(ln, "filename");
      const std::string star = header_param(ln, "filename*");
      const size_t q = star.find("''");
      if (q != std::string::npos) fname = url_decode(star.substr(q + 2), false);
    }
    p = e + 2;
  }
  if (name_.empty()) return false;
  is_file_ = has_fname;
  if (!is_file_) { fields[name_] = ""; return true; }
  return on_file_begin ? on_file_begin(name_, fname) : true;
}

bool Multipart::feed(const char *d, size_t n) {
  if (st_ == FAILED || !valid()) return false;
  if (st_ == END) return true;
  buf_.append(d, n);
  for (;;) {
    if (st_ == PREAMBLE || st_ == BODY) {
      const size_t p = buf_.find(delim_);
      const size_t keep = delim_.size() - 1;
      const size_t give = p != std::string::npos ? p : buf_.size() > keep ? buf_.size() - keep : 0;
      if (st_ == BODY && !emit(buf_.data(), give)) { st_ = FAILED; return false; }
      buf_.erase(0, give);
      if (p == std::string::npos) return true;
      buf_.erase(0, delim_.size());
      if (st_ == BODY && is_file_ && on_file_end && !on_file_end()) { st_ = FAILED; return false; }
      st_ = AFTER;
    }
    if (st_ == AFTER) {
      if (buf_.size() < 2) return true;
      if (buf_[0] == '-' && buf_[1] == '-') { st_ = END; buf_.clear(); return true; }
      if (buf_[0] != '\r' || buf_[1] != '\n') { st_ = FAILED; return false; }
      buf_.erase(0, 2); st_ = HEADERS;
    }
    if (st_ == HEADERS) {
      const size_t p = buf_.find("\r\n\r\n");
      if (p == std::string::npos) { if (buf_.size() > 4096) { st_ = FAILED; return false; } return true; }
      const std::string h = buf_.substr(0, p);
      buf_.erase(0, p + 4);
      if (!begin_part(h)) { st_ = FAILED; return false; }
      st_ = BODY;
    }
  }
}
}
