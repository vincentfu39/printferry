#!/bin/bash
# 在電腦上執行所有核心測試：tests/run.sh <含多個零件的.gcode> [其他.gcode…]
cd "$(dirname "$0")/.."; export OUT=${OUT:-/tmp/xlb}; O=$OUT; mkdir -p "$O"; rm -f $O/{core,en,m108,app1,app2,app3,app4,app5,app6,app7,app8,app9,app10,app11,app12,app13,app13s,app14,app14s,app15,app16,app17,app18,app19,app20,app21,app22,app23,app24,app25,app26,mstop,nvs,serial}.log
clang -c -O1 sim/cJSON.c -o $O/cJSON.o || exit 1
clang++ -std=c++17 -O1 -g -Wall -Wextra -fsanitize=address,undefined tests/test_core.cpp core/{util,gcode_scan,multipart}.cpp -o $O/tcore & A=$!
clang++ -std=c++17 -O1 -g -Wall -fsanitize=thread -Isim tests/test_app.cpp core/*.cpp sim/sim_marlin.cpp $O/cJSON.o -o $O/tapp & B=$!
clang++ -std=c++17 -O1 -g -Wall -Wextra tests/test_serial.cpp core/printer.cpp core/util.cpp -o $O/tserial & C=$!
wait $A && wait $B && wait $C || { echo 編譯失敗; exit 1; }
F=0; P=()
$O/tcore "$@" > $O/core.log 2>&1 & P+=($!)
$O/tapp "$1" 1 > $O/app1.log 2>&1 & P+=($!)
$O/tapp "$1" 2 > $O/app2.log 2>&1 & P+=($!)
$O/tapp "$1" 3 > $O/app3.log 2>&1 & P+=($!)
$O/tapp "$1" 4 > $O/app4.log 2>&1 & P+=($!)
$O/tapp "$1" 5 > $O/app5.log 2>&1 & P+=($!)
$O/tapp "$1" 6 > $O/app6.log 2>&1 & P+=($!)
$O/tapp "$1" 7 > $O/app7.log 2>&1 & P+=($!)
$O/tapp "$1" 8 > $O/app8.log 2>&1 & P+=($!)
$O/tapp "$1" 9 > $O/app9.log 2>&1 & P+=($!)
$O/tapp "$1" 10 > $O/app10.log 2>&1 & P+=($!)
$O/tapp "$1" 11 > $O/app11.log 2>&1 & P+=($!)
$O/tapp "$1" 12 > $O/app12.log 2>&1 & P+=($!)
$O/tapp "$1" 13 > $O/app13.log 2>&1 & P+=($!)
$O/tapp "$1" 13s > $O/app13s.log 2>&1 & P+=($!)
$O/tapp "$1" 14 > $O/app14.log 2>&1 & P+=($!)
$O/tapp "$1" 14s > $O/app14s.log 2>&1 & P+=($!)
$O/tapp "$1" 15 > $O/app15.log 2>&1 & P+=($!)
$O/tapp "$1" 16 > $O/app16.log 2>&1 & P+=($!)
$O/tapp "$1" 17 > $O/app17.log 2>&1 & P+=($!)
$O/tapp "$1" 18 > $O/app18.log 2>&1 & P+=($!)
$O/tapp "$1" 19 > $O/app19.log 2>&1 & P+=($!)
$O/tapp "$1" 20 > $O/app20.log 2>&1 & P+=($!)
$O/tapp "$1" 21 > $O/app21.log 2>&1 & P+=($!)
$O/tapp "$1" 22 > $O/app22.log 2>&1 & P+=($!)
$O/tapp "$1" 23 > $O/app23.log 2>&1 & P+=($!)
$O/tapp "$1" 24 > $O/app24.log 2>&1 & P+=($!)
$O/tapp "$1" 25 > $O/app25.log 2>&1 & P+=($!)
$O/tapp "$1" 26 > $O/app26.log 2>&1 & P+=($!)
$O/tserial > $O/serial.log 2>&1 & P+=($!)
node tests/en.mjs > $O/en.log 2>&1 & P+=($!)
tests/marlin_m108.sh > $O/m108.log 2>&1 & P+=($!)
tests/marlin_stop.sh > $O/mstop.log 2>&1 & P+=($!)
tests/nvs_cut.sh > $O/nvs.log 2>&1 & P+=($!)
for p in "${P[@]}"; do wait $p || F=1; done
for l in core en m108 app1 app2 app3 app4 app5 app6 app7 app8 app9 app10 app11 app12 app13 app13s app14 app14s app15 app16 app17 app18 app19 app20 app21 app22 app23 app24 app25 app26 mstop nvs serial; do echo "[$l]"; grep -E 'FAIL|WARNING|ERROR|SUMMARY|checks' $O/$l.log; done
[ $F = 0 ] && echo 全部通過 || { echo 有失敗; exit 1; }
