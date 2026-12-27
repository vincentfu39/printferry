#!/bin/bash
# 在電腦上執行所有核心測試：tests/run.sh <含多個零件的.gcode> [其他.gcode…]
cd "$(dirname "$0")/.."; export OUT=${OUT:-/tmp/xlb}; O=$OUT; mkdir -p "$O"; rm -f $O/{core,m108,app1,app2,app3,app4,app5,app6}.log
clang -c -O1 sim/cJSON.c -o $O/cJSON.o || exit 1
clang++ -std=c++17 -O1 -g -Wall -Wextra -fsanitize=address,undefined tests/test_core.cpp core/{util,gcode_scan,multipart}.cpp -o $O/tcore & A=$!
clang++ -std=c++17 -O1 -g -Wall -fsanitize=thread -Isim tests/test_app.cpp core/*.cpp sim/sim_marlin.cpp $O/cJSON.o -o $O/tapp & B=$!
wait $A && wait $B || { echo 編譯失敗; exit 1; }
F=0; P=()
$O/tcore "$@" > $O/core.log 2>&1 & P+=($!)
$O/tapp "$1" 1 > $O/app1.log 2>&1 & P+=($!)
$O/tapp "$1" 2 > $O/app2.log 2>&1 & P+=($!)
$O/tapp "$1" 3 > $O/app3.log 2>&1 & P+=($!)
$O/tapp "$1" 4 > $O/app4.log 2>&1 & P+=($!)
$O/tapp "$1" 5 > $O/app5.log 2>&1 & P+=($!)
$O/tapp "$1" 6 > $O/app6.log 2>&1 & P+=($!)
tests/marlin_m108.sh > $O/m108.log 2>&1 & P+=($!)
for p in "${P[@]}"; do wait $p || F=1; done
for l in core m108 app1 app2 app3 app4 app5 app6; do echo "[$l]"; grep -E 'FAIL|WARNING|ERROR|SUMMARY|checks' $O/$l.log; done
[ $F = 0 ] && echo 全部通過 || { echo 有失敗; exit 1; }
