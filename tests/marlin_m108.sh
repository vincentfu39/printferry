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
[ $? = 0 ] || exit 1
# M486 A名稱：名稱前面有空格或 Tab 都一樣，裡面的 C、P、S 不能當成指令
S=$(sed -n "/const char \*arg = parser.command_ptr + 1;/,/if (\*arg == 'A') return;/p" "$(dirname "$Q")/feature/cancel/M486.cpp"); [ -n "$S" ] || { echo "FAIL 取不到 M486.cpp 的內容"; exit 1; }
{ echo '#include <cstdio>
#define NUMERIC(c) ((c) >= 48 && (c) <= 57)
struct { const char *command_ptr; } parser; static bool run; static void f() { run = false;'; echo "$S"; echo 'run = true; }
int main() { const struct { const char *c; bool run; } t[] = {{"M486 ACube", false}, {"M486ACube", false}, {"M486\tACube", false}, {"M486 \t AP0-cap", false}, {"M486 S1", true}, {"M486\tS1", true}, {"M486 T2", true}, {"M486 P0", true}};
  int bad = 0; for (auto &x : t) { parser.command_ptr = x.c; f(); if (run != x.run) { bad++; printf("FAIL %s\n", x.c); } }
  printf("%d checks, %d failed\n", (int)(sizeof t / sizeof *t), bad); return bad != 0; }'; } > $O/m486.cpp
clang++ -std=c++17 -o $O/m486 $O/m486.cpp && $O/m486
