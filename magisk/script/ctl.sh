#!/system/bin/sh
# usage: sh /data/adb/modules/uperf_open/script/ctl.sh start|stop|restart|status|restore|check
MODDIR="${0%/script/*}"
. $MODDIR/script/common.sh
case "$1" in
    start)
        if daemon_pid >/dev/null; then echo "already running"; exit 0; fi
        nohup sh $MODDIR/script/run.sh >/dev/null 2>&1 &
        sleep 1; daemon_pid >/dev/null && echo "started" || echo "failed, see $INITLOG" ;;
    stop)
        p="$(daemon_pid)"; [ -n "$p" ] && kill -TERM $p && echo "stopped (values restored)" || echo "not running" ;;
    restart) sh $0 stop; sleep 1; sh $0 start ;;
    status)
        p="$(daemon_pid)"
        echo "daemon: ${p:-not running}  mode file: $(cat $USER_DIR/cur_powermode.txt 2>/dev/null)"
        for c in 0 4 7; do
            d=/sys/devices/system/cpu/cpufreq/policy$c
            echo "policy$c: cur=$(cat $d/scaling_cur_freq) min=$(cat $d/scaling_min_freq) max=$(cat $d/scaling_max_freq)"
        done
        tail -n 5 $USER_DIR/log.txt 2>/dev/null ;;
    restore) $BIN --restore --state-dir $STATE_DIR ;;
    check) $BIN --check -c $USER_DIR/uperf-open.json ;;
    *) echo "usage: $0 start|stop|restart|status|restore|check" ;;
esac
