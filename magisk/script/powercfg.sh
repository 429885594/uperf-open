#!/system/bin/sh
# uperf-open powercfg for Scene (com.omarea.vtools) — same interface as uperf:
#   sh /data/powercfg.sh <powersave|balance|performance|fast|auto|pedestal>
USER_DIR=/sdcard/Android/yc/uperf-open
case "$1" in
    powersave|balance|performance|fast|auto) mode="$1" ;;
    pedestal) mode=performance ;;
    init|"") exit 0 ;;
    *) echo "unknown mode: $1"; exit 1 ;;
esac
mkdir -p $USER_DIR
echo "$mode" > $USER_DIR/cur_powermode.txt
