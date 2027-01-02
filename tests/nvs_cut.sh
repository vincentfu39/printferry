#!/bin/bash
# 從 main/plat.cpp 取出真正的「可能送到一半」記號，配上會失敗的 NVS：只有明明白白記著「沒有」、或全新的板子，才可以直接連線。
cd "$(dirname "$0")/.."; O=${OUT:-/tmp/xlb}
S=$(sed -n '/^static bool s_cut/,/^void fs_format/p' main/plat.cpp | sed '$d'); [ -n "$S" ] || { echo "FAIL 取不到 plat.cpp 的內容"; exit 1; }
{ cat <<'C'
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#define ESP_LOGW(...)
enum esp_err_t { ESP_OK, ESP_FAIL, ESP_ERR_NVS_NOT_FOUND }; enum { NVS_READONLY, NVS_READWRITE }; using nvs_handle_t = int;
enum { ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY }; struct esp_partition_t {}; static esp_partition_t part;
static std::map<std::string, int> nvs; static bool bad_open, bad_get, bad_set, bad_commit, old_fs;
static esp_err_t nvs_open(const char *, int rw, nvs_handle_t *) { return bad_open ? ESP_FAIL : rw == NVS_READONLY && nvs.empty() ? ESP_ERR_NVS_NOT_FOUND : ESP_OK; }
static esp_err_t nvs_get_u8(nvs_handle_t, const char *k, uint8_t *v) { if (bad_get) return ESP_FAIL; if (!nvs.count(k)) return ESP_ERR_NVS_NOT_FOUND; *v = nvs[k]; return ESP_OK; }
static esp_err_t nvs_set_u8(nvs_handle_t, const char *k, uint8_t v) { if (bad_set) return ESP_FAIL; nvs[k] = v; return ESP_OK; }
static esp_err_t nvs_commit(nvs_handle_t) { return bad_commit ? ESP_FAIL : ESP_OK; } static void nvs_close(nvs_handle_t) {}
static const esp_partition_t *esp_partition_find_first(int, int, const char *) { return &part; }
static esp_err_t esp_partition_read(const esp_partition_t *, size_t, char *b, size_t n) { memset(b, -1, n); if (old_fs) memcpy(b + 8, "littlefs", 8); return ESP_OK; }
struct EspPlatform { bool cut(); bool cut(bool on); };
C
echo "$S"
cat <<'C'
int main() {
  int n = 0, bad = 0; auto check = [&](bool ok, const char *w) { n++; if (!ok) { bad++; printf("FAIL %s\n", w); } }; EspPlatform p;
  auto boot = [&](std::map<std::string, int> m, bool erased, bool fs) { nvs = m; old_fs = fs; cut_begin(erased); return p.cut(); };
  check(!boot({}, false, false) && nvs["cut"] == 0, "全新的板子"); check(!boot({}, true, false), "全新的板子，NVS 是別的韌體留下的");
  check(!boot({{"fs", 1}, {"cut", 0}}, false, true), "記著沒有"); check(boot({{"fs", 1}, {"cut", 1}}, false, true), "記著有");
  check(boot({}, true, true) && nvs["cut"] == 1, "NVS 被清掉"); check(boot({{"fs", 1}}, false, true) && nvs["cut"] == 1, "記號不見了"); check(boot({{"fs", 1}}, false, false), "記號不見了，檔案系統也壞了");
  bad_open = true; check(boot({{"fs", 1}, {"cut", 0}}, false, true) && !p.cut(true), "打不開"); bad_open = false;
  bad_get = true; check(boot({{"fs", 1}, {"cut", 0}}, false, true), "讀不到"); bad_get = false;
  bad_set = true; check(!p.cut(true), "寫不進去"); bad_set = false; bad_commit = true; check(!p.cut(true), "沒有存成"); bad_commit = false; check(p.cut(true) && nvs["cut"] == 1, "存好了");
  printf("%d checks, %d failed\n", n, bad); return bad != 0;
}
C
} > $O/nvs.cpp
clang++ -std=c++17 -w -o $O/nvs $O/nvs.cpp && $O/nvs
