#!/system/bin/sh
# shared paths for uperf-open scripts
MODDIR="${MODDIR:-/data/adb/modules/uperf_open}"
BIN="$MODDIR/bin/uperf-open"
USER_DIR=/sdcard/Android/yc/uperf-open
STATE_DIR=/data/adb/uperf_open
PIDFILE=$STATE_DIR/uperf-open.pid
INITLOG=$USER_DIR/initsvc.log

uperf_conflict() {
    [ -d /data/adb/modules/uperf ] && [ ! -f /data/adb/modules/uperf/disable ] && [ ! -f /data/adb/modules/uperf/remove ]
}

daemon_pid() {
    [ -f $PIDFILE ] || return 1
    local p="$(cat $PIDFILE 2>/dev/null)"
    [ -n "$p" ] && [ -d /proc/$p ] && grep -q uperf-open /proc/$p/cmdline 2>/dev/null && echo "$p"
}

home_package() {
    cmd package resolve-activity --brief -a android.intent.action.MAIN -c android.intent.category.HOME 2>/dev/null \
        | tail -n 1 | cut -d/ -f1
}
