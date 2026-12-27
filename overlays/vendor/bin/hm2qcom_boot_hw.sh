#!/bin/sh
# Override read-only ohos.boot.hardware in /dev/__parameters__/u:object_r:ohos_boot_param:s0
# AFTER fs stage has finished mounting fstab.<hardware>, so apps/frameworks see e.g. SM8850
# while early-boot init still loads init.pad3pro.cfg & fstab.pad3pro cleanly.
NEW_HW="$1"
[ -z "$NEW_HW" ] && exit 0
F="/dev/__parameters__/u:object_r:ohos_boot_param:s0"
[ -f "$F" ] || exit 0
LINE=$(/bin/strings -t d "$F" | /bin/awk '/ohos\.boot\.hardware=/{print $0; exit}')
[ -z "$LINE" ] && exit 0
OFF=$(echo "$LINE" | /bin/awk '{print $1}')
CUR="${LINE#*ohos.boot.hardware=}"
NEW_LEN=${#NEW_HW}
CUR_LEN=${#CUR}
[ "$NEW_LEN" -le 0 ] || [ "$NEW_LEN" -gt "$CUR_LEN" ] && exit 1
OCT_LEN=$(/bin/printf '%03o' "$NEW_LEN")
/bin/printf "\\${OCT_LEN}\\000" | /bin/dd of="$F" bs=1 seek=$((OFF - 2)) conv=notrunc 2>/dev/null
/bin/printf "%s\000" "$NEW_HW" | /bin/dd of="$F" bs=1 seek=$((OFF + 19)) conv=notrunc 2>/dev/null
