#!/system/bin/sh
# 开机早期执行：确保开关文件存在（首次安装默认开启）。
# 想临时关掉替换，删掉这个文件即可，无需重装模块。

if [ ! -f /data/adb/vcam.enable ]; then
    touch /data/adb/vcam.enable
    chmod 0644 /data/adb/vcam.enable
fi
