#!/system/bin/sh
# uperf-open installer (Magisk calls this with MODPATH set)
SKIPUNZIP=0
USER_DIR=/sdcard/Android/yc/uperf-open

ui_print ""
ui_print "* Uperf Open v0.2.1  (GPL-3.0)"
ui_print "* 开源用户态性能控制器 — SD870 / moto edge s pro"
ui_print ""

platform="$(getprop ro.board.platform)"
ui_print "- ro.board.platform=$platform  ro.product.device=$(getprop ro.product.device)"
if [ "$platform" != "kona" ]; then
    abort "! 本模块只适配骁龙870/865 (kona)，当前平台 [$platform] 不支持，安装中止。"
fi
if [ "$ARCH" != "arm64" ]; then
    abort "! 需要 arm64 设备 (当前 $ARCH)"
fi

# refuse to coexist with the original (closed-source) uperf module
if [ -d /data/adb/modules/uperf ] && [ ! -f /data/adb/modules/uperf/disable ] && [ ! -f /data/adb/modules/uperf/remove ]; then
    ui_print "!"
    ui_print "! 检测到原版 uperf 模块 (/data/adb/modules/uperf) 处于启用状态。"
    ui_print "! 两个调度会互相覆盖频率设置，请先在 Magisk 里『禁用』或『移除』uperf，"
    ui_print "! 重启后再刷入本模块。"
    abort "! 安装中止：请先禁用原版 uperf"
fi
for m in fas-rs yumi CuprumTurbo-Scheduler MW_CpuTurboScheduler G_CTS scene_swap_controller; do
    if [ -d /data/adb/modules/$m ] && [ ! -f /data/adb/modules/$m/disable ]; then
        ui_print "! 注意: 检测到 $m 模块，同时运行可能互相干扰，建议禁用。"
    fi
done

ui_print "- 用户目录: $USER_DIR"
mkdir -p $USER_DIR
if [ -f $USER_DIR/uperf-open.json ]; then
    mv -f $USER_DIR/uperf-open.json $USER_DIR/uperf-open.json.bak
    ui_print "- 旧配置已备份为 uperf-open.json.bak"
fi
cp -f $MODPATH/config/uperf-open.json $USER_DIR/uperf-open.json
[ -f $USER_DIR/perapp_powermode.txt ] || cp -f $MODPATH/config/perapp_powermode.txt $USER_DIR/perapp_powermode.txt
[ -f $USER_DIR/cur_powermode.txt ] || echo "auto" > $USER_DIR/cur_powermode.txt

set_perm_recursive $MODPATH 0 0 0755 0644
set_perm_recursive $MODPATH/bin 0 0 0755 0755 u:object_r:system_file:s0
set_perm_recursive $MODPATH/script 0 0 0755 0755
set_perm $MODPATH/system/vendor/etc/perf/perfboostsconfig.xml 0 0 0644 u:object_r:vendor_configs_file:s0

ui_print "- 解析配置并预览各模式频率表 (floor-ceil, MHz):"
$MODPATH/bin/uperf-open --check -c $MODPATH/config/uperf-open.json 2>&1 | grep -E "^(balance|config OK)" | while read l; do ui_print "  $l"; done

ui_print ""
ui_print "- 安装完成，重启后生效。"
ui_print "- 切换模式: sh /data/powercfg.sh balance  或 Scene / 编辑 cur_powermode.txt"
ui_print "- 日志: $USER_DIR/log.txt"
