#!/system/bin/sh
# 开机早期执行：确保开关文件存在（首次安装默认开启）。
# 想临时关掉替换，删掉这个文件即可，无需重装模块。

# 用持久属性控制「是否真的替换画面」，默认开启。
# 想临时关闭：setprop persist.vcam.enable 0
if [ "$(getprop persist.vcam.enable)" = "" ]; then
    setprop persist.vcam.enable 1
fi
