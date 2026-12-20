#!/usr/bin/env bash
# 只读设备自检脚本（绝不执行任何写入、重启或解锁命令）
set -euo pipefail

ADB="${ADB:-adb}"
if [ ! -x "$ADB" ]; then
  echo "ERROR: Windows adb.exe not found at $ADB" >&2
  exit 1
fi

"$ADB" devices -l </dev/null
echo "---"
"$ADB" shell "
  echo model=\$(getprop ro.product.model)
  echo product=\$(getprop ro.product.name)
  echo build=\$(getprop ro.build.display.id)
  echo soc=\$(getprop ro.soc.model) platform=\$(getprop ro.board.platform)
  echo locked=\$(getprop ro.boot.flash.locked) vbstate=\$(getprop ro.boot.verifiedbootstate) slot=\$(getprop ro.boot.slot_suffix)
  echo kernel=\$(uname -r)
  echo display=\$(wm size)
  head -n 1 /proc/meminfo
" </dev/null
