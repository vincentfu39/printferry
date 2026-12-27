#!/bin/bash
# 編譯：./build.sh <n16r8|s3|s2|esp32|c3>，成品放在 release/。需要 ESP-IDF 5.5（先 source export.sh）
set -e; cd "$(dirname "$0")"
D=sdkconfig.defaults
case "$1" in
  n16r8) T=esp32s3; D="$D;sdkconfig.n16r8" ;;
  s3) T=esp32s3 ;; s2) T=esp32s2 ;; esp32) T=esp32 ;; c3) T=esp32c3 ;;
  *) echo "用法：./build.sh n16r8|s3|s2|esp32|c3"; exit 1 ;;
esac
B=build-$1; O=release/printferry-$1; mkdir -p release
idf.py -B $B -D SDKCONFIG=$B/sdkconfig -D IDF_TARGET=$T -D "SDKCONFIG_DEFAULTS=$D" build
( cd $B && python -m esptool --chip $T merge_bin -o ../$O-full.bin @flash_args )
cp $B/printferry.bin $O-update.bin
ls -l $O-*.bin
