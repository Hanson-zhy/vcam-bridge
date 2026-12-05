#!/system/bin/sh
# VCam Bridge 模块安装脚本（Magisk / KernelSU 通用）
# 关键动作：在设备上备份原始 cameraserver，再把垫片放到位。

SKIPUNZIP=1

ui_print "- 安装 VCam Bridge"
ui_print "- 系统: $(getprop ro.build.version.release) (SDK $(getprop ro.build.version.sdk))"

# 只解压需要的内容
unzip -o "$ZIPFILE" 'system/*' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'module.prop' -d "$MODPATH" >&2
unzip -o "$ZIPFILE" 'post-fs-data.sh' -d "$MODPATH" >&2

[ -f "$MODPATH/system/lib64/libvcam.so" ] || abort "! libvcam.so 缺失，安装包不完整"

ui_print "- 备份原始 cameraserver"
cp -af /system/bin/cameraserver "$MODPATH/system/bin/cameraserver.bin" \
    || abort "! 备份 /system/bin/cameraserver 失败"
ui_print "  已备份 $(ls -l "$MODPATH/system/bin/cameraserver.bin" | awk '{print $5}') 字节"

chmod 0755 "$MODPATH/system/bin/cameraserver"
chmod 0755 "$MODPATH/system/bin/cameraserver.bin"
chmod 0644 "$MODPATH/system/lib64/libvcam.so"
chmod 0755 "$MODPATH/post-fs-data.sh"

set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/system/bin/cameraserver" 0 0 0755
set_perm "$MODPATH/system/bin/cameraserver.bin" 0 0 0755
set_perm "$MODPATH/system/lib64/libvcam.so" 0 0 0644

ui_print "- 安装完成，重启生效"
ui_print "- 重启后相机画面应变为固定灰度（灰度值 64）"
ui_print "- 关闭替换：删除 /data/adb/vcam.enable 即可（无需卸载模块）"
