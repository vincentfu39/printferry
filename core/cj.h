// 讀 JSON 欄位的小工具：型別不對就用預設值
#pragma once
#include <cmath>
#include <string>
#include "cJSON.h"

namespace xlb {
inline std::string js(const cJSON *o, const char *k, const std::string &d = "") {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsString(v) ? v->valuestring : d;
}
inline double jn(const cJSON *o, const char *k, double d) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsNumber(v) && std::isfinite(v->valuedouble) ? v->valuedouble : d;
}
inline bool jb(const cJSON *o, const char *k, bool d) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsBool(v) ? cJSON_IsTrue(v) : d;
}
} // namespace xlb
