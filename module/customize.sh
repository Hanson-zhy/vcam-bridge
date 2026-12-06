#!/system/bin/sh
# VCam Bridge 模块安装脚本（Magisk / KernelSU 通用）
#
# 本模块不做任何「替换系统文件」的动作：
#   · 不替换 /system/bin/cameraserver（会因 SELinux 标签丢失导致 init 域转换失败）
#   · 不覆盖 /system/etc/init/*.rc（init 解析早于模块挂载，改了也不生效）
# 改为：把一个 ptrace 注入器随模块安装，由 service.sh 在开机后注入 cameraserver。

SKIPUNZIP=1

ui_print "- 安装 VCam Bridge"
ui_print "- 系统: $(getprop ro.build.version.release) (SDK $(getprop ro.build.version.sdk))"

unzip -o "$ZIPFILE" 'system/*' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'bin/*' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'module.prop' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'post-fs-data.sh' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'sepolicy.rule' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'service.sh' -d "$MODPATH" >&2

[ -f "$MODPATH/system/lib64/libvcam.so" ] || abort "! libvcam.so 缺失，安装包不完整"
[ -f "$MODPATH/bin/vcam_inject" ] || abort "! vcam_inject 缺失，安装包不完整"

chmod 0755 "$MODPATH/bin/vcam_inject"
chmod 0644 "$MODPATH/system/lib64/libvcam.so"
# HAL 进程只能加载 /vendor 下的库，额外放一份
[ -f "$MODPATH/system/vendor/lib64/libvcam_hal.so" ] && \
    chmod 0644 "$MODPATH/system/vendor/lib64/libvcam_hal.so"
chmod 0755 "$MODPATH/service.sh" "$MODPATH/post-fs-data.sh"

# 手动控制脚本（bin/vcam_ctl.sh）。CI 打包时如果没把它放进 zip，
# 这里只提示，不中断安装 —— 其余功能不依赖它。
if [ -f "$MODPATH/bin/vcam_ctl.sh" ]; then
    chmod 0755 "$MODPATH/bin/vcam_ctl.sh"
else
    ui_print "! bin/vcam_ctl.sh 未随包提供（CI 打包漏拷？），手动启停不可用"
fi
[ -f "$MODPATH/bin/vcam_feed.js" ] && chmod 0755 "$MODPATH/bin/vcam_feed.js"

set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/bin/vcam_inject" 0 0 0755
set_perm "$MODPATH/system/lib64/libvcam.so" 0 0 0644
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/post-fs-data.sh" 0 0 0755
# set_perm_recursive 会把上面 chmod 过的 bin/* 重置成 0644，所以这两个要放它后面
[ -f "$MODPATH/bin/vcam_ctl.sh" ] && set_perm "$MODPATH/bin/vcam_ctl.sh" 0 0 0755
[ -f "$MODPATH/bin/vcam_feed.js" ] && set_perm "$MODPATH/bin/vcam_feed.js" 0 0 0755

ui_print "- 安装完成，重启生效"
ui_print "- 开机后查看注入日志："
ui_print "    su -c 'cat /data/adb/vcam_bridge.log'"
ui_print "- 手动启停 / 查看状态："
ui_print "    su -c '$MODPATH/bin/vcam_ctl.sh status'"
