#!/bin/bash
# 用印表機韌體真正的緊急解析器、逐行驗證（xlb_frame.h）和 M524 檢查，試遍每一種「一行只送到一半，線接回來後又從另一行的中間開始」：都不能有任何動作。
cd "$(dirname "$0")/.."; O=${OUT:-/tmp/xlb}/ep; S=${1:-../Marlin-2.1.3-PANDORE-zh_TW/Marlin/src}
[ -f "$S/feature/e_parser.cpp" ] || { echo "WARNING 找不到印表機韌體原始碼，略過 M7991 測試"; exit 0; }
mkdir -p $O/feature $O/inc; cp "$S"/feature/{e_parser.cpp,e_parser.h,xlb_frame.h} $O/feature/
F=$(sed -n '/^bool XLBLink::stop_matches/,/^}/p' "$S/feature/xlb_link.cpp"); [ -n "$F" ] || { echo "FAIL 取不到 stop_matches"; exit 1; }
cat > $O/inc/MarlinConfig.h <<'C'
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#define EMERGENCY_PARSER 1
#define XLB_LINK 1
#define HOST_PROMPT_SUPPORT 1
#define HAS_MEDIA 1
#define _CAT2(a, b) a##b
#define _IS_1 0,
#define _SECOND(a, b, ...) b
#define _E3(x) _SECOND(x 1, 0, 0)
#define _E2(x) _E3(_CAT2(_IS_, x))
#define ENABLED(x) _E2(x)
#define DISABLED(x) !ENABLED(x)
#define ALL(a, b) (ENABLED(a) && ENABLED(b))
#define TERN0(o, a) 0
#define TERN_(o, a) a
#define CRITICAL_SECTION_START() if (nest) nest()
#define CRITICAL_SECTION_END() do {} while (0)
extern void (*nest)();
#define FORCE_INLINE inline
#define NUMERIC(c) ((c) >= '0' && (c) <= '9')
#define WITHIN(c, a, b) ((c) >= (a) && (c) <= (b))
// mid：讀完編號、收到換行、正要拿編號去比對的那一刻
extern void (*mid)(); inline bool eol(unsigned char c) { if (c != '\n' && c != '\r') return false; if (auto f = mid) { mid = nullptr; f(); } return true; }
#define ISEOL(c) eol(c)
using millis_t = uint32_t; extern uint32_t now_ms; inline millis_t millis() { return now_ms; }
struct Waits { int ended = 0; void end_waiting() { ended++; } }; extern Waits marlin;
C
echo '#include "MarlinConfig.h"' > $O/inc/MarlinConfigPre.h
cat > $O/feature/xlb_link.h <<'C'
#pragma once
struct XLBLink { static uint32_t job; static volatile uint32_t pid_run; static uint32_t job_id() { return job; } static bool stop_matches(); }; extern XLBLink xlb_link;
C
echo '#pragma once
struct HostUI { static uint16_t prompt_id; static int answers; static void handle_response(uint8_t) { answers++; } }; extern HostUI hostui;' > $O/feature/host_actions.h
{ cat <<'C'
#include <cstdio>
#include <string>
#include <vector>
#include "inc/MarlinConfig.h"
#include "feature/e_parser.h"
#include "feature/xlb_link.h"
#include "feature/host_actions.h"
#include "feature/xlb_frame.h"
uint32_t now_ms = 5000; void (*nest)(); void (*mid)();
Waits marlin; XLBLink xlb_link; uint32_t XLBLink::job; volatile uint32_t XLBLink::pid_run; HostUI hostui; uint16_t HostUI::prompt_id; int HostUI::answers;
struct { bool jobActive() { return true; } } card;
struct P { char *command_ptr; char *j; bool seenval(char c) { j = strchr(command_ptr + 1, c); return j && NUMERIC(j[1]); } uint32_t value_ulong() { return strtoul(j + 1, nullptr, 10); } } parser;
C
echo "$F"
cat <<'C'
// 送進這些字之後，有沒有停機、停掉列印、結束等待或回答問題。每一個新的 s 都是另一個序列埠；gap：第 gap 個字之前停了 wait 毫秒
static bool acts(const std::string &s, size_t gap = 0, uint32_t wait = 0) {
  static int n = 0; static EmergencyParser::State st; static XLBFrame q; std::string line; bool act = false;
  if (n++) { now_ms += 100000; EmergencyParser::update(st, '\n'); } st = EmergencyParser::EP_RESET; q = XLBFrame();      // 一分鐘沒有聲音就回到一般的樣子
  emergency_parser.sd_abort_by_M524 = emergency_parser.killed_by_M112 = emergency_parser.quickstop_by_M410 = false; marlin.ended = hostui.answers = 0;
  for (size_t i = 0; i < s.size(); i++) {
    const char c = s[i]; if (wait && i == gap) now_ms += wait;
    EmergencyParser::update(st, c);
    if (q.expired(now_ms)) line = "?";
    const auto f = q.feed(c);      // 和 queue.cpp 相同的順序
    if (c == 0x18 || f == XLBFrame::BAD) line.clear();
    else if (c != '\n') line += c;
    else {
      if (f == XLBFrame::GOOD) line.erase(line.rfind('*'));
      const int code = line[0] == 'M' ? atol(line.c_str() + 1) : 0;
      if (f == XLBFrame::GOOD && (code == 108 || code == 112 || code == 410 || code == 524 || code == 876 || code == 7991)) {}
      else if (code == 524) { parser.command_ptr = &line[0]; act |= XLBLink::stop_matches(); }
      else if (code == 108 || code == 112 || code == 410 || code == 876) act = true;
      line.clear();
    }
  }
  return act || emergency_parser.sd_abort_by_M524 || emergency_parser.killed_by_M112 || emergency_parser.quickstop_by_M410 || marlin.ended || hostui.answers;
}
static std::string F(const std::string &t) { uint16_t crc = 0xFFFF; for (unsigned char c : t) { crc ^= c << 8; for (int k = 0; k < 8; k++) crc = crc & 0x8000 ? crc << 1 ^ 0x1021 : crc << 1; } char b[8]; snprintf(b, sizeof b, "*%04x\n", crc); return "\x18" + t + b; }
int main() {
  int n = 0, bad = 0; auto check = [&](const std::string &s, bool want, size_t gap = 0, uint32_t wait = 0) { n++; if (acts(s, gap, wait) != want) { if (++bad < 9) { printf("FAIL %d %u ", want, wait); for (char c : s) printf(c < 32 ? "<%02x>" : "%c", c); puts(""); } } };
  const uint32_t old = 3100253498u; XLBLink::job = old; XLBLink::pid_run = 71234; hostui.prompt_id = 812;
  const std::string J = F("M7991 J" + std::to_string(old)), R = F("M7991 R71234"), P = F("M7991 P812 S1"), K = F("M112");
  for (auto &x : {J, R, P, K}) check(x, true); check("\x18\nM112" + K.substr(5), true);
  for (auto x : {"M524\n", "M524 \n", "M108\n", "M876 S1\n", "M112\n", "M410\n"}) check(x, true);      // 別的主機不用驗證碼
  for (auto x : {"M524\n", "M108\n", "M876 S1\n", "M112\n", "M410\n", "M7991 J3100253498\n"}) check(F("M105") + x, false);      // 這一個序列埠要
  check(F("M105") + "M112\n", true, F("M105").size(), 61000);      // 一分鐘沒有聲音，換別的主機用
  for (auto x : {"M7991", "M7991 J", "M7991 J0", "M7991 R0", "M7991 P0 S1", "M7991 P812", "M7991 P812 S", "M7991 S1", "M524 T5", "M524M7999 T5"}) check(F(x), false);
  for (size_t i = 1; i < K.size(); i++) check(K, i < 2, i, 600);      // 一行中間停了一下：線鬆過
  XLBLink::job = old + 1; XLBLink::pid_run = 71235; hostui.prompt_id = 813;      // 已經換了一個
  std::vector<std::string> all = {J, R, P, K, F("M7993 R786895322 M105"), F("M7997 R786895108 J3100253498 M486 P12")};
  for (const char *e : {"108", "112", "410", "524", "876", "329", "321"}) all.push_back(F(std::string("M7999 T786895") + e));
  for (auto &x : all) for (auto &q : all) for (size_t k = 0; k < x.size(); k++) for (size_t i = 1; i < q.size(); i++) {
    const std::string s = x.substr(0, k) + q.substr(i);
    // 剛好只差換行、又剛好只收到下一行的換行，就是完整的一行：有編號的不會動到別的，沒有編號的緊急停止靠「中間停了一下」分辨
    check(s, q == K && i == 1 && k <= 1, k, 700);
  }
  // 兩個序列埠同時在說話：一邊的編號不能被另一邊拿去用
  using E = EmergencyParser; static E::State x, y;
  { auto put = [](E::State &s, const std::string &t) { for (char c : t) E::update(s, c); };
    auto two = [&](const std::string &a, const std::string &b, bool want) { for (size_t k = 1; k < a.size(); k++) { now_ms += 100000; put(x, "\n"); put(y, "\n"); x = y = E::EP_RESET; E::sd_abort_by_M524 = false; marlin.ended = hostui.answers = 0; put(x, a.substr(0, k)); put(y, b); put(x, a.substr(k)); n++; if ((E::sd_abort_by_M524 || marlin.ended || hostui.answers) != want && ++bad < 9) printf("FAIL two ports %d %zu\n", want, k); } };
    XLBLink::job = 200; XLBLink::pid_run = 300; hostui.prompt_id = 40;
    two(F("M7991 J199"), "\x18M7991 J200", false); two(F("M7991 J200"), "\x18M7991 J199", true); two(F("M7991 R299"), "\x18M7991 R300", false); two(F("M7991 R300"), "\x18M7991 R299", true); two(F("M7991 P39 S1"), "\x18M7991 P40 S1", false); two(F("M7991 P40 S1"), "\x18M7991 P39 S1", true); }
  // 收到一邊的換行、正在處理的時候，另一邊插進來
  { struct { std::string in, by; int want; } c[] = {{F("M7991 J200"), "\x18M7991 J1", 1}, {F("M7991 R300"), "\x18M7991 R1", 2}, {F("M7991 P40 S1"), "\x18M7991 P1 S", 4}, {F("M7991 J199"), "\x18M7991 J200", 0}, {F("M7991 R299"), "\x18M7991 R300", 0}, {F("M7991 P39 S1"), "\x18M7991 P40 S", 0}};
    static std::string by; for (auto &t : c) for (bool swap : {false, true}) { static E::State *in, *out; in = swap ? &y : &x; out = swap ? &x : &y; now_ms += 100000; E::update(x, '\n'); E::update(y, '\n'); x = y = E::EP_RESET; E::sd_abort_by_M524 = false; marlin.ended = hostui.answers = 0; by = t.by; bool hit = false; static bool *h; h = &hit;
      for (size_t i = 0; i < t.in.size(); i++) { if (i == t.in.size() - 1) mid = [] { *h = true; for (char c : by) E::update(*out, c); }; E::update(*in, t.in[i]); } mid = nullptr; n++;
      const int got = E::sd_abort_by_M524 | !!marlin.ended << 1 | !!hostui.answers << 2; if (!hit || got != t.want) { bad++; printf("FAIL nested %s hit %d got %d want %d\n", t.in.c_str() + 1, hit, got, t.want); } } }
  printf("%d checks, %d failed\n", n, bad); return bad != 0;
}
C
} > $O/t.cpp
clang++ -std=c++17 -w -I$O -o $O/t $O/t.cpp $O/feature/e_parser.cpp && $O/t
