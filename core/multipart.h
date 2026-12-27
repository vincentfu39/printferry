// 串流解析 multipart/form-data（OrcaSlicer 上傳用）。
#pragma once
#include <functional>
#include <map>
#include <string>

namespace xlb {
class Multipart {
public:
  std::function<bool(const std::string &field, const std::string &filename)> on_file_begin;
  std::function<bool(const char *, size_t)> on_file_data;
  std::function<bool()> on_file_end;
  std::map<std::string, std::string> fields;

  explicit Multipart(const std::string &content_type);
  bool valid() const { return !delim_.empty(); }
  bool feed(const char *d, size_t n);    // false = 格式錯誤或 callback 失敗
  bool done() const { return st_ == END; }

private:
  enum { PREAMBLE, HEADERS, BODY, AFTER, END, FAILED } st_ = PREAMBLE;
  bool emit(const char *d, size_t n);
  bool begin_part(const std::string &hdr);
  std::string delim_, buf_, name_;
  bool is_file_ = false;
};
std::string header_param(const std::string &h, const char *key);
}
