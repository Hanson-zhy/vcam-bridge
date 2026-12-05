#!/system/bin/sh
# VCam Bridge 模块安装脚本（Magisk / KernelSU 通用）
#
# 关键设计：**不动 /system/bin/cameraserver**
#   KernelSU 的模块挂载不按原路径套用 file_contexts，
#   替换系统二进制会落成 system_file 标签，导致 init 无法完成
#   init→cameraserver 的域转换，相机服务直接起不来（已实测复现）。
#
# 改为：只覆盖 /system/etc/init/cameraserver.rc，给服务加一行 setenv LD_PRELOAD。
# 原二进制、原标签都不变。

SKIPUNZIP=1

ui_print "- 安装 VCam Bridge"
ui_print "- 系统: $(getprop ro.build.version.release) (SDK $(getprop ro.build.version.sdk))"

unzip -o "$ZIPFILE" 'system/*' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'module.prop' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'post-fs-data.sh' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'sepolicy.rule' -d "$MODPATH" >&2

[ -f "$MODPATH/system/lib64/libvcam.so" ] || abort "! libvcam.so 缺失，安装包不完整"

SRC_RC=/system/etc/init/cameraserver.rc
[ -f "$SRC_RC" ] || abort "! 找不到 $SRC_RC，本机型不适用"

ui_print "- 生成 rc 覆盖（保留原内容，仅插入 setenv）"
mkdir -p "$MODPATH/system/etc/init"
awk '{print} /^service cameraserver /{print "    setenv LD_PRELOAD /system/lib64/libvcam.so"}' \
    "$SRC_RC" > "$MODPATH/system/etc/init/cameraserver.rc"

if ! grep -q "LD_PRELOAD" "$MODPATH/system/etc/init/cameraserver.rc"; then
    abort "! 未能插入 setenv，rc 结构可能不同，请手动检查"
fi

chmod 0644 "$MODPATH/system/lib64/libvcam.so"
chmod 0644 "$MODPATH/system/etc/init/cameraserver.rc"
chmod 0755 "$MODPATH/post-fs-data.sh"

set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/system/lib64/libvcam.so" 0 0 0644
set_perm "$MODPATH/system/etc/init/cameraserver.rc" 0 0 0644

ui_print "- 安装完成，重启生效"
ui_print "- 第一步只验证注入，不改画面；重启后看:"
ui_print "    adb logcat -s VCamNative"
ui_print "  看到 'libvcam 已加载' 说明 LD_PRELOAD 生效"
ui_print "  之后再 setprop vcam.hook 1 打开实际替换"
