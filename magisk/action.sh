#!/system/bin/sh
# Magisk "action" button: show status
MODDIR=${0%/*}
sh $MODDIR/script/ctl.sh status
