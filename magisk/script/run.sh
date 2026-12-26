#!/system/bin/sh
# watchdog: runs the daemon, restores sysfs and backs off if it crashes
MODDIR="${0%/script/*}"
. $MODDIR/script/common.sh
mkdir -p $STATE_DIR $USER_DIR

HOME_PKG="$(home_package)"
TZOFF="$(date +%z 2>/dev/null)"
crashes=0
while true; do
    [ -f $MODDIR/disable ] && break
    if uperf_conflict; then
        echo "$(date) original uperf module is enabled -> uperf-open will not start" >> $INITLOG
        break
    fi
    mv -f $USER_DIR/log.txt $USER_DIR/log.txt.last 2>/dev/null
    echo "$(date) start (home=$HOME_PKG tz=$TZOFF)" >> $INITLOG
    $BIN -c $USER_DIR/uperf-open.json --fallback-config $MODDIR/config/uperf-open.json \
        -o $USER_DIR/log.txt --state-dir $STATE_DIR \
        ${HOME_PKG:+--home-package $HOME_PKG} ${TZOFF:+--utc-offset $TZOFF} 2>>$INITLOG &
    echo $! > $PIDFILE
    wait $!
    rc=$?
    rm -f $PIDFILE
    echo "$(date) daemon exited rc=$rc" >> $INITLOG
    [ $rc -eq 0 ] && break           # SIGTERM / normal stop: already restored
    $BIN --restore --state-dir $STATE_DIR >> $INITLOG 2>&1
    crashes=$((crashes + 1))
    if [ $crashes -ge 5 ]; then
        echo "$(date) crashed $crashes times, giving up (values restored)" >> $INITLOG
        break
    fi
    sleep $((crashes * 5))
done
