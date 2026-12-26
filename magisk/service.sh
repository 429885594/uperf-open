#!/system/bin/sh
# uperf-open: start after boot completed and /sdcard is unlocked
MODDIR=${0%/*}
. $MODDIR/script/common.sh

until [ "$(getprop sys.boot_completed)" = "1" ]; do sleep 2; done
# wait for the user to unlock (FUSE /sdcard becomes writable)
until [ -d /sdcard/Android ] && touch /sdcard/Android/.uperf_open_probe 2>/dev/null; do sleep 2; done
rm -f /sdcard/Android/.uperf_open_probe
mkdir -p $USER_DIR
[ -f $USER_DIR/uperf-open.json ] || cp -f $MODDIR/config/uperf-open.json $USER_DIR/uperf-open.json
[ -f $USER_DIR/perapp_powermode.txt ] || cp -f $MODDIR/config/perapp_powermode.txt $USER_DIR/perapp_powermode.txt
[ -f $USER_DIR/cur_powermode.txt ] || echo auto > $USER_DIR/cur_powermode.txt
: > $INITLOG

if uperf_conflict; then
    echo "$(date) 原版 uperf 模块仍处于启用状态，uperf-open 不启动。请在 Magisk 里禁用 uperf 后重启。" >> $INITLOG
    exit 0
fi

# Scene (com.omarea.vtools) powercfg interface
cp -f $MODDIR/script/powercfg.sh /data/powercfg.sh
cp -f $MODDIR/script/powercfg.sh /data/powercfg-base.sh
cp -f $MODDIR/script/powercfg.json /data/powercfg.json
chmod 755 /data/powercfg.sh /data/powercfg-base.sh

sleep 5   # let vendor perf/thermal services settle after unlock
nohup sh $MODDIR/script/run.sh >/dev/null 2>&1 &
