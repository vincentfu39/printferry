#!/bin/bash
# 直接從印表機韌體取出「收到一行就先處理」的那一段來測：帶編號的 M108 只屬於某一次 PID 校正，不能打斷別的加熱或等待。
cd "$(dirname "$0")/.."; O=${OUT:-/tmp/xlb}; Q=${1:-../Marlin-2.1.3-PANDORE-zh_TW/Marlin/src/gcode/queue.cpp}
[ -f "$Q" ] || { echo "WARNING 找不到印表機韌體原始碼，略過 M108 測試"; exit 0; }
S=$(sed -n '/Process critical commands early/,/^        }$/p' "$Q"); [ -n "$S" ] || { echo "FAIL 取不到 queue.cpp 的內容"; exit 1; }
{ cat <<'C'
#include <cstdio>
#include <cstring>
#define TERN0(o, a) (a)
#define FPSTR(x) 0
struct { bool w; void end_waiting() { w = false; } void kill(int, void *, bool) {} } marlin;
struct { void quick_stop() {} } planner;
static bool ends(const char *command) { marlin.w = true;
C
echo "$S"
cat <<'C'
  return !marlin.w; }
int main() {
  const struct { const char *c; bool end; } t[] = {{"M108", true}, {"M108 ", true}, {"M108 R123", false}, {"M108R123", false}, {"M108 R0", false}, {"M105", false}, {"M118 R", false}};
  int bad = 0; for (auto &x : t) if (ends(x.c) != x.end) { bad++; printf("FAIL %s\n", x.c); }
  printf("%d checks, %d failed\n", (int)(sizeof t / sizeof *t), bad); return bad != 0;
}
C
} > $O/m108.cpp
clang++ -std=c++17 -o $O/m108 $O/m108.cpp && $O/m108
