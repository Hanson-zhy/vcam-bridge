#!/system/bin/sh
# =====================================================================
# VCam Bridge —— 手动控制脚本
#
#   vcam_ctl.sh start     启动看门狗 + 拉流器（等同开机流程，不用重启）
#   vcam_ctl.sh stop      停掉看门狗 + 拉流器
#   vcam_ctl.sh status    一眼看清链路是否健康
#   vcam_ctl.sh restart   先 stop 再 start
#
# 需要 root：
#   su -c '/data/adb/modules/vcam_bridge/bin/vcam_ctl.sh status'
# 理由：读 /proc/<cameraserver>/maps 判注入、ptrace 注入、停 /data/adb 下的
# 进程，全都只有 root 能做。
#
# 本脚本与 service.sh 各自独立（都单独拷到手机上就能跑，不互相 source），
# 下面这一组路径常量两边重复了一份，改动时请同步。
# =====================================================================

# ---------------------------------------------------------------- 路径与常量

case "$0" in
    */*) BINDIR=${0%/*} ;;
    *)   BINDIR=$(pwd) ;;
esac
MODDIR=${BINDIR%/*}
SELF=$BINDIR/$(basename "$0")

SERVICE=$MODDIR/service.sh
RECV=$MODDIR/bin/vcam_recv.js
INJ=$MODDIR/bin/vcam_inject
SO=/system/lib64/libvcam.so

LOG=/data/adb/vcam_bridge.log
RECV_LOG=/data/adb/vcam_recv.log
PID_WATCHDOG=/data/adb/vcam_bridge.watchdog.pid
PID_RECV=/data/adb/vcam_bridge.feed.pid
FRAME=/data/misc/cameraserver/vcam_frame.i420

CHECK_SECS=3
RECV_PORT=8400
FRAME_STALE_SECS=10     # 共享帧超过这个秒数没更新，就当拉流链断了

# ---------------------------------------------------------------- 小工具

say()  { printf '%s\n' "$*"; }
err()  { printf '  ! %s\n' "$*" >&2; }

require_root() {
    [ "$(id -u)" = "0" ] && return 0
    say "需要 root：su -c '$SELF $1'"
    say "（读 /proc/<cameraserver>/maps、注入、停后台进程都只有 root 能做）"
    return 1
}

cameraserver_pid() {
    pidof cameraserver 2>/dev/null | tr -d '\r' | awk '{print $1}'
}

pid_alive() {
    [ -n "$1" ] && kill -0 "$1" 2>/dev/null
}

pid_matches() {
    pid_alive "$1" || return 1
    tr '\0' ' ' < "/proc/$1/cmdline" 2>/dev/null | grep -q "$2"
}

read_pid() {
    [ -s "$1" ] || return 1
    _p=$(tr -d ' \r\n' < "$1" 2>/dev/null)
    [ -n "$_p" ] || return 1
    printf '%s' "$_p"
}

watchdog_live() {
    _w=$(read_pid "$PID_WATCHDOG") || return 1
    pid_matches "$_w" "watchdog" || return 1
    printf '%s' "$_w"
}

feed_live() {
    _f=$(read_pid "$PID_RECV") || return 1
    pid_matches "$_f" "vcam_recv.js" || return 1
    printf '%s' "$_f"
}

is_injected() {
    [ -n "$1" ] || return 1
    [ -r "/proc/$1/maps" ] || return 1
    grep -q libvcam "/proc/$1/maps" 2>/dev/null
}

inject_count() {
    [ -n "$1" ] || { echo 0; return; }
    _n=$(grep -c libvcam "/proc/$1/maps" 2>/dev/null)
    [ -n "$_n" ] || _n=0
    printf '%s' "$_n"
}

module_disabled() {
    for _f in "$MODDIR/disable" "$MODDIR/remove"; do
        if [ -f "$_f" ]; then
            printf '%s' "$_f"
            return 0
        fi
    done
    return 1
}

file_size() {
    wc -c < "$1" 2>/dev/null | tr -d ' \r\n'
}

file_mtime() {
    _t=$(stat -c %Y "$1" 2>/dev/null)
    [ -n "$_t" ] || _t=$(date -r "$1" +%s 2>/dev/null)
    [ -n "$_t" ] && printf '%s' "$_t"
}

# 秒数 → 人话
ago() {
    _s=$1
    [ "$_s" -lt 0 ] && _s=0
    if [ "$_s" -lt 60 ]; then
        printf '%s 秒前' "$_s"
    elif [ "$_s" -lt 3600 ]; then
        printf '%s 分 %s 秒前' "$((_s / 60))" "$((_s % 60))"
    else
        printf '%s 小时 %s 分前' "$((_s / 3600))" "$((_s % 3600 / 60))"
    fi
}

# ---------------------------------------------------------------- start

start_all() {
    say "启动 VCam Bridge"
    say "  模块目录    : $MODDIR"
    _rc=0

    _dis=$(module_disabled)
    if [ -n "$_dis" ]; then
        err "模块处于禁用状态（存在 $_dis）"
        say "    service.sh 开机不会执行，libvcam.so 也不会挂载到 $SO。"
        say "    先解禁：rm -f '$_dis'  然后重启（或者解禁后本来就能用 start）"
        return 1
    fi

    if [ ! -f "$SERVICE" ]; then
        err "找不到 $SERVICE"
        return 1
    fi

    if [ ! -f "$SO" ]; then
        err "缺少 $SO —— 模块没挂载，注入一定失败"
        say "    确认 KernelSU/Magisk 里本模块是「已启用」，然后重启。"
        return 1
    fi

    # 一律走 service.sh：它内部对「已在跑的看门狗/拉流器」是幂等的，
    # 所以这里既能在全新启动时把两个都拉起来，也能在看门狗还活着、
    # 拉流器已挂掉时只补拉后者。
    sh "$SERVICE"
    _rc=$?
    if [ "$_rc" != "0" ]; then
        err "service.sh 返回 $_rc，最近日志："
        tail -n 5 "$LOG" 2>/dev/null | while IFS= read -r _l; do
            printf '      %s\n' "$_l"
        done
    fi

    sleep 1

    _w=$(watchdog_live 2>/dev/null)
    _f=$(feed_live 2>/dev/null)
    _p=$(cameraserver_pid)

    say "  ── 结果 ──"
    if [ -n "$_p" ]; then
        if is_injected "$_p"; then
            say "  · cameraserver pid=$_p 已注入"
        else
            say "  · cameraserver pid=$_p 暂未注入（看门狗会在 ${CHECK_SECS}s 内重试）"
        fi
    else
        say "  · cameraserver 未运行，等它起来后看门狗会自动注入"
    fi

    if [ -n "$_w" ]; then
        say "  · 看门狗 pid=$_w"
    else
        err "看门狗没起来，看 $LOG"
        _rc=1
    fi

    if [ -n "$_f" ]; then
        say "  · 拉流器 pid=$_f（PC=$(getprop persist.vcam.pc)）"
    else
        _pc=$(getprop persist.vcam.pc)
        if [ -z "$_pc" ]; then
            say "  · 拉流器未启动（persist.vcam.pc 为空，属正常；相机显示旧帧/绿色兜底）"
        else
            err "拉流器没起来（PC=$_pc），看 $RECV_LOG"
            _rc=1
        fi
    fi

    say
    say "  详情用：$SELF status"
    return ${_rc:-0}
}

# ---------------------------------------------------------------- stop

stop_all() {
    say "停止 VCam Bridge"
    _rc=0

    # ---- 看门狗 ----
    #
    # 只 kill shell 这一个进程，绝不对进程组下手：它可能正卡在 vcam_inject
    # 的 ptrace 里，把整组信号打过去会让 cameraserver 停在 stopped 状态，
    # 那才是真的「相机全黑」。KILL 之后注入器会变成孤儿继续跑完自己退出。
    _w=$(watchdog_live 2>/dev/null)
    if [ -n "$_w" ]; then
        say "  · 看门狗 pid=$_w：发送 TERM"
        kill -TERM "$_w" 2>/dev/null
        _i=0
        while [ "$_i" -lt 24 ]; do
            kill -0 "$_w" 2>/dev/null || break
            sleep 0.5
            _i=$((_i + 1))
        done
        if kill -0 "$_w" 2>/dev/null; then
            say "  · 12 秒没退出（可能正卡在注入），强制 KILL"
            kill -KILL "$_w" 2>/dev/null
            sleep 0.3
        else
            say "  · 看门狗已退出"
        fi
    else
        say "  · 看门狗：未运行"
    fi
    rm -f "$PID_WATCHDOG"

    # ---- 拉流器 ----
    _f=$(feed_live 2>/dev/null)
    if [ -n "$_f" ]; then
        say "  · 拉流器 pid=$_f：发送 TERM"
        kill -TERM "$_f" 2>/dev/null
        _i=0
        while [ "$_i" -lt 15 ]; do
            kill -0 "$_f" 2>/dev/null || break
            sleep 0.3
            _i=$((_i + 1))
        done
        if kill -0 "$_f" 2>/dev/null; then
            kill -KILL "$_f" 2>/dev/null
            say "  · 拉流器没响应 TERM，已 KILL"
        else
            say "  · 拉流器已退出"
        fi
    else
        say "  · 拉流器：未运行"
    fi
    rm -f "$PID_RECV"

    # ---- 兜底：pidfile 丢了但进程还在（比如手工 nohup 起的） ----
    #
    # 只认「node <本模块的 vcam_recv.js> ...」这一种形态：pgrep -f 是按整条
    # 命令行匹配的，如果直接 kill 掉所有命中 "vcam_recv.js" 的进程，就会连
    # 用户正在 `vim vcam_recv.js`、或者命令行里恰好带了这串字的 shell 一起
    # 收掉（本机测试时真的把自己的 shell 杀了）。
    if command -v pgrep >/dev/null 2>&1; then
        for _p in $(pgrep -f 'vcam_recv\.js' 2>/dev/null); do
            [ "$_p" = "$$" ] && continue
            _a1=$(tr '\0' '\n' < "/proc/$_p/cmdline" 2>/dev/null | sed -n 1p)
            _a2=$(tr '\0' '\n' < "/proc/$_p/cmdline" 2>/dev/null | sed -n 2p)
            case "${_a1##*/}" in
                node|nodejs) ;;
                *) continue ;;
            esac
            case "$_a2" in
                *vcam_recv.js) ;;
                *) continue ;;
            esac
            say "  · 还有拉流器残留：pid $_p，一并收掉"
            kill -TERM "$_p" 2>/dev/null
        done
    fi

    say
    say "  已停。注意两点："
    say "    1) libvcam 已经注入 cameraserver 的地址空间，没法卸载；"
    say "       共享帧不再更新后，相机画面会停在最后一帧。"
    say "    2) 想让相机回到真实画面，不用重启："
    say "         setprop persist.vcam.enable 0"
    say "       想恢复注入：$SELF start"
    return $_rc
}

# ---------------------------------------------------------------- status

status_all() {
    say "VCam Bridge 状态"
    say "  模块目录    : $MODDIR"

    _dis=$(module_disabled)
    if [ -n "$_dis" ]; then
        say "  模块状态    : 已禁用（存在 $_dis）"
    else
        say "  模块状态    : 已启用"
    fi

    PROBLEMS=""

    say "  ── 注入链路 ──"

    PID=$(cameraserver_pid)
    if [ -n "$PID" ]; then
        say "  cameraserver: pid $PID（运行中）"
        _n=$(inject_count "$PID")
        if [ "$_n" -gt 0 ]; then
            say "  注入状态    : 已注入（/proc/$PID/maps 里 libvcam 命中 $_n 项）"
            INJECTED=1
        else
            say "  注入状态    : 未注入（maps 里没有 libvcam）"
            INJECTED=0
            PROBLEMS="$PROBLEMS未注入; "
        fi
    else
        say "  cameraserver: 未运行"
        INJECTED=0
        PROBLEMS="$PROBLEMScameraserver 未运行; "
    fi

    W=$(watchdog_live 2>/dev/null)
    if [ -n "$W" ]; then
        say "  看门狗      : pid $W（运行中，每 ${CHECK_SECS}s 轮询）"
    else
        _stale=$(read_pid "$PID_WATCHDOG" 2>/dev/null)
        if [ -n "$_stale" ]; then
            say "  看门狗      : 未运行（pidfile 残留 $_stale，进程已不存在）"
        else
            say "  看门狗      : 未运行"
        fi
        PROBLEMS="$PROBLEMS看门狗未运行; "
    fi

    F=$(feed_live 2>/dev/null)
    PC=$(getprop persist.vcam.pc)
    if [ -n "$F" ]; then
        say "  拉流器      : pid $F（运行中）"
    else
        say "  拉流器      : 未运行"
    fi

    if [ -n "$PC" ]; then
        say "  PC 地址     : $PC"
    else
        say "  PC 地址     : 未设置（persist.vcam.pc 为空）"
    fi

    if [ -n "$PC" ] && [ -z "$F" ]; then
        PROBLEMS="$PROBLEMS拉流器未运行（已配 PC）; "
    fi

    FRESH=0
    FRAME_SMALL=0
    if [ -f "$FRAME" ]; then
        _sz=$(file_size "$FRAME")
        _mt=$(file_mtime "$FRAME")
        _age=-1
        if [ -n "$_mt" ]; then
            _age=$(( $(date +%s) - _mt ))
        fi
        if [ -n "$_sz" ]; then
            _line="  共享帧      : 存在，$_sz 字节（约 $((_sz / 1024)) KB）"
            # 注入库要求至少 64 字节（16 字节头 + 数据），更小的文件会被直接忽略
            if [ "$_sz" -lt 64 ]; then
                FRAME_SMALL=1
                _line="$_line，但不足 64 字节，libvcam 会忽略它"
            fi
        else
            _line="  共享帧      : 存在（读不到大小）"
        fi
        if [ "$_age" -ge 0 ]; then
            _line="$_line，$(ago "$_age")更新"
        fi
        say "$_line"
        if [ "$_age" -ge 0 ] && [ "$_age" -le "$FRAME_STALE_SECS" ] && [ "$FRAME_SMALL" = "0" ]; then
            FRESH=1
        fi
    else
        say "  共享帧      : 不存在（$FRAME）"
    fi

    say "  帧端点      : http://127.0.0.1:$RECV_PORT/frame.yuv（拉流器在跑时可用）"

    if [ -n "$PC" ] && [ -n "$F" ] && [ "$FRESH" != "1" ]; then
        if [ "$FRAME_SMALL" = "1" ]; then
            PROBLEMS="$PROBLEMS共享帧不足 64 字节（libvcam 会忽略，说明还没收到完整帧）; "
        elif [ ! -f "$FRAME" ]; then
            PROBLEMS="$PROBLEMS共享帧文件不存在（拉流器还没收到过帧）; "
        else
            PROBLEMS="$PROBLEMS共享帧 ${FRAME_STALE_SECS}s 内没更新（PC 没推流/网络不通）; "
        fi
    fi

    say "  ── 开关属性 ──"
    for _k in persist.vcam.enable persist.vcam.verbose persist.vcam.pc; do
        printf '  %-22s = %s\n' "$_k" "$(getprop "$_k")"
    done
    _orient=$(getprop 2>/dev/null | grep -E '^\[persist\.vcam\.(rot|mir)\.' \
        | sed 's/^\[\([^]]*\)\]: \[\(.*\)\]$/\1 = \2/')
    if [ -n "$_orient" ]; then
        printf '%s\n' "$_orient" | sed 's/^/  /'
    else
        say "  （未配置 rot/mir，所有摄像头 0°、不镜像）"
    fi

    say "  ── 最近日志（$LOG）──"
    if [ -s "$LOG" ]; then
        tail -n 5 "$LOG" | while IFS= read -r _l; do
            printf '    %s\n' "$_l"
        done
    else
        say "    （空；与 service.sh 一样，日志在第一次写入时创建）"
    fi

    say
    if [ -z "$PROBLEMS" ]; then
        if [ -z "$PC" ]; then
            say "  结论        : [健康] 注入在位、看门狗在跑；未配 persist.vcam.pc，"
            say "                              所以没有拉流器，画面停留在旧帧/绿色兜底"
        else
            say "  结论        : [健康] 注入在位、看门狗在跑、拉流器在跑、帧在更新"
        fi
        return 0
    else
        say "  结论        : [异常] $PROBLEMS"
        say "  下一步      : $SELF restart；仍不行就 tail -n 50 $LOG 和 $RECV_LOG"
        return 1
    fi
}

# ---------------------------------------------------------------- 入口

usage() {
    say "VCam Bridge 手动控制"
    say ""
    say "  $SELF start     启动看门狗 + 拉流器"
    say "  $SELF stop      停掉看门狗 + 拉流器"
    say "  $SELF status    显示注入/看门狗/拉流器/PC 地址/共享帧状态"
    say "  $SELF restart   先 stop 再 start"
    say ""
    say "需要 root：su -c '$SELF status'"
}

CMD=$1

case "$CMD" in
    start)
        require_root start || exit 1
        start_all
        exit $?
        ;;
    stop)
        require_root stop || exit 1
        stop_all
        exit $?
        ;;
    status)
        require_root status || exit 1
        status_all
        exit $?
        ;;
    restart)
        require_root restart || exit 1
        stop_all
        start_all
        exit $?
        ;;
    ""|-h|--help|help)
        usage
        exit 0
        ;;
    *)
        err "未知子命令：$CMD"
        say ""
        usage
        exit 2
        ;;
esac
