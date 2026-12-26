#!/system/bin/sh
# runs when the module is removed in Magisk: stop daemon (it restores sysfs), clean up
MODDIR=${0%/*}
. $MODDIR/script/common.sh
p="$(daemon_pid)"
if [ -n "$p" ]; then
    kill -TERM $p
    sleep 1
fi
[ -x $BIN ] && $BIN --restore --state-dir $STATE_DIR >/dev/null 2>&1
grep -q uperf-open /data/powercfg.sh 2>/dev/null && rm -f /data/powercfg.sh /data/powercfg-base.sh /data/powercfg.json
rm -rf $STATE_DIR
# user config/log in /sdcard/Android/yc/uperf-open are kept on purpose
