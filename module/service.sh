#!/system/bin/sh
# VCam Bridge —— 开机注入脚本（由 KernelSU/Magisk 在 late_start 阶段以 root 执行）
#
# 目标：把 libvcam.so 注入到 cameraserver 进程。
# 不依赖 rc / 不替换系统二进制（那两条路已实测被 SELinux 与 init 时序堵死）。

MODDIR=${0%/*}
SO=/system/lib64/libvcam.so
INJ=$MODDIR/bin/vcam_inject
LOG=/data/adb/vcam_bridge.log

log() { echo "$(date '+%m-%d %H:%M:%S') $*" >> "$LOG"; }

log "=== vcam_bridge service.sh 启动 ==="

# ---------------------------------------------------------------- 帧拉流器
#
# 独立进程拉 PC 画面 → 原子写入 /data/misc/cameraserver/vcam_frame.i420
# → libvcam（在 cameraserver 里）mmap 读取。
#
# 为什么不塞进 libvcam：网络代码崩了会连带 cameraserver，所有 App 相机全黑。
# 独立进程崩了最多画面不变。
FEED=$MODDIR/bin/vcam_feed.js
NODE=/data/adb/ksu/bin/node
PC=$(getprop persist.vcam.pc)
if [ -f "$FEED" ] && [ -x "$NODE" ] && [ -n "$PC" ]; then
    pkill -f vcam_feed.js 2>/dev/null
    nohup "$NODE" "$FEED" --pc "$PC" --fps 8 >> /data/adb/vcam_feed.log 2>&1 &
    log "帧拉流器已启动（PC=$PC）"
else
    [ -n "$PC" ] || log "未设置 persist.vcam.pc，跳过帧拉流器"
fi

[ -f "$SO" ] || { log "缺少 $SO，退出"; exit 1; }
[ -x "$INJ" ] || { log "缺少注入器 $INJ，退出"; exit 1; }
chmod 0755 "$INJ" 2>/dev/null

# 看门狗：注入成功后若进程重启（pid 变化）则重新注入
LAST_PID=""
FAILS=0
MAX_FAILS=3
while true; do
    PID=$(pidof cameraserver 2>/dev/null | tr -d '\r' | awk '{print $1}')
    if [ -n "$PID" ] && [ "$PID" != "$LAST_PID" ]; then
        log "发现 cameraserver pid=$PID，开始注入"
        OUT=$("$INJ" "$PID" "$SO" 2>&1)
        log "$OUT"
        case "$OUT" in
            *"注入完成"*) LAST_PID="$PID"; FAILS=0; log "注入成功 pid=$PID" ;;
            *)
                FAILS=$((FAILS + 1))
                log "注入失败（第 $FAILS 次），5 秒后重试"
                if [ "$FAILS" -ge "$MAX_FAILS" ]; then
                    log "连续失败 $MAX_FAILS 次，停止注入以免反复拖垮 cameraserver"
                    log "排查后用 setprop ctl.restart vcam_inject 重新开始"
                    break
                fi
                ;;
        esac
    fi
    sleep 5
done &
