#!/bin/bash
# 介面測試：每組開一個模擬器，列印、校正、標準模式、校正精靈、自訂、英文介面同時跑。用法：tests/ui.sh <含多個零件的.gcode> [只跑哪幾組]
cd "$(dirname "$0")/.."; O=${OUT:-/tmp/xlb}; mkdir -p "$O"; G=$1
for f in web/app.js web/en.js; do node --check $f || exit 1; done
[ -f $O/cJSON.o ] || clang -c -O1 sim/cJSON.c -o $O/cJSON.o || exit 1
clang++ -std=c++17 -O1 -Isim sim/main.cpp core/*.cpp sim/sim_marlin.cpp $O/cJSON.o -o $O/ui-sim || exit 1
one() { local d=$O/ui-$1 u=http://127.0.0.1:$2; rm -rf "$d"; mkdir -p "$d"
  $O/ui-sim "$d" $2 1 > "$d/sim.log" 2>&1 & local s=$!; for i in {1..60}; do curl -sf $u/api/hello >/dev/null && break; sleep .25; done
  curl -sf -H 'X-XLB: 1' -d "{\"ssid\":\"x\",\"password\":\"password1\",\"lang\":\"$([ $1 = en ] && echo en || echo zh)\"}"  $u/api/setup >/dev/null && curl -sf -c "$d/ck" -H 'X-XLB: 1' -d '{"password":"password1"}' $u/api/login >/dev/null && { [ $1 != std ] || { curl -sf $u/sim/old >/dev/null; sleep 3; head -c 900000 "$G" | sed '$d' > "$d/small.gcode"; }; } && curl -sf -b "$d/ck" -H 'X-XLB: 1' --data-binary @"$([ $1 = std ] && echo "$d/small.gcode" || echo "$G")" "$u/api/upload?name=keycaps.gcode&print=1" >/dev/null || { echo FAIL 模擬器沒有準備好 > "$d/out.log"; kill $s; return 1; }
  sleep 1; node tests/ui.mjs $u/ password1 "$d/shots" $1 > "$d/out.log" 2>&1; local r=$?; kill $s; return $r; }
P=(); n=8771; L=${2:-job calib std wiz stock custom en}; for i in $L; do one $i $n & P+=($!); n=$((n+1)); done; F=0; for p in ${P[@]}; do wait $p || F=1; done
for i in $L; do echo "[$i]"; cat $O/ui-$i/out.log; done; [ $F = 0 ] && echo 介面全部通過 || { echo 介面有失敗; exit 1; }
