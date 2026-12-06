#!/system/bin/sh
# =====================================================================
# VCam Bridge —— 开机注入脚本（KernelSU / Magisk 在 late_start 以 root 执行）
#
# 做两件事：
#   1. 拉起「帧拉流器」（node）：从 PC 拉 I420 帧，原子写入
#      /data/misc/cameraserver/vcam_frame.i420，供 cameraserver 里的
#      libvcam.so mmap 读取；
#   2. 用 setsid 另起一个「看门狗」会话：每 3 秒看一次 cameraserver，
#      pid 变了、或者地址空间里没有 libvcam，就重新注入。
#
# 为什么看门狗必须 setsid（实测结论，不是风格偏好）：
#   init 环境下用 `while ...; done &` 后台化的循环，会随 service.sh 退出
#   被一起回收（同一会话/进程组被清理）。后果是「相机服务重启一次之后
#   就再也不注入了」。setsid 新建会话后能长期存活，与
#   /data/local/tmp/watchdog.sh 那版手工脚本验证过的写法一致。
#
# 本脚本有两种运行形态：
#   sh service.sh              正常入口：起拉流器 + 起看门狗，然后自己退出
#   sh service.sh --watchdog   看门狗本体（由上面的入口 setsid 拉起；
#                              调试时也可以前台手工跑，Ctrl-C 即退）
#
# 手动启停请用同目录的 bin/vcam_ctl.sh（start / stop / status / restart）。
# =====================================================================

# ---------------------------------------------------------------- 路径与常量
#
# 下面这些路径与 bin/vcam_ctl.sh 里重复了一份（两个脚本都能单独拷到手机上
# 跑，不互相 source）。改动时请两边同步。

case "$0" in
    */*) MODDIR=${0%/*} ;;
    *)   MODDIR=$(pwd) ;;
esac
SELF=$MODDIR/$(basename "$0")

SO=/system/lib64/libvcam.so
INJ=$MODDIR/bin/vcam_inject
FEED=$MODDIR/bin/vcam_feed.js

LOG=/data/adb/vcam_bridge.log
FEED_LOG=/data/adb/vcam_feed.log
PID_WATCHDOG=/data/adb/vcam_bridge.watchdog.pid
PID_FEED=/data/adb/vcam_bridge.feed.pid

LOG_MAX=262144          # 日志上限 256 KB
LOG_KEEP=131072         # 截断后保留最近 128 KB
CHECK_SECS=3            # 看门狗轮询间隔（秒）
FEED_FPS=8
FEED_PORT=8001

# ---------------------------------------------------------------- 日志

log() {
    printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$LOG"
}

# 日志上限：超过 256 KB 只留最近 128 KB。
# 不截断的话，看门狗的每轮输出 + 每次注入的打印会让这个文件无限增长，
# 时间一长会把 /data 吃满，最后链接路都起不来。
log_rotate() {
    [ -f "$LOG" ] || return 0
    _sz=$(wc -c < "$LOG" 2>/dev/null | tr -d ' \r\n')
    [ -n "$_sz" ] || return 0
    [ "$_sz" -gt "$LOG_MAX" ] || return 0
    if tail -c "$LOG_KEEP" "$LOG" > "$LOG.rotating" 2>/dev/null; then
        mv -f "$LOG.rotating" "$LOG"
        printf '%s [日志超过 %s 字节，已截断为最近 %s 字节]\n' \
            "$(date '+%Y-%m-%d %H:%M:%S')" "$LOG_MAX" "$LOG_KEEP" >> "$LOG"
    else
        rm -f "$LOG.rotating"
    fi
}

# ---------------------------------------------------------------- 小工具

# 当前 cameraserver 的 pid（取第一个；没有就输出空）
cameraserver_pid() {
    pidof cameraserver 2>/dev/null | tr -d '\r' | awk '{print $1}'
}

# 进程是否还活着（僵尸进程这里也会返回真，所以调用方还要看 cmdline）
pid_alive() {
    [ -n "$1" ] && kill -0 "$1" 2>/dev/null
}

# pid 活着 且 cmdline 里带指定关键字 —— 防 pid 复用认错进程
pid_matches() {
    pid_alive "$1" || return 1
    tr '\0' ' ' < "/proc/$1/cmdline" 2>/dev/null | grep -q "$2"
}

# 从 pidfile 读 pid（读不到返回非 0）
read_pid() {
    [ -s "$1" ] || return 1
    _p=$(tr -d ' \r\n' < "$1" 2>/dev/null)
    [ -n "$_p" ] || return 1
    printf '%s' "$_p"
}

# 看门狗/拉流器的「确认在跑」：pidfile + cmdline 双重校验
watchdog_live() {
    _w=$(read_pid "$PID_WATCHDOG") || return 1
    pid_matches "$_w" "watchdog" || return 1
    printf '%s' "$_w"
}

feed_live() {
    _f=$(read_pid "$PID_FEED") || return 1
    pid_matches "$_f" "vcam_feed.js" || return 1
    printf '%s' "$_f"
}

# 注入判据：cameraserver 的地址空间里有没有 libvcam。
# 这是「事实」，比解析注入器输出可靠。读 /proc/<pid>/maps 必须是 root
# —— 本脚本由 init 以 root 执行（或由 su -c 调用），所以直接读即可；
# main() 里会先确认 uid 是 0。
is_injected() {
    [ -n "$1" ] || return 1
    [ -r "/proc/$1/maps" ] || return 1
    grep -q libvcam "/proc/$1/maps" 2>/dev/null
}

# 模块是否处于禁用状态（KernelSU/Magisk 用 disable 文件停用模块；
# 标记删除的模块是 remove）。禁用时 service.sh 根本不会被 init 执行，
# 这里再挡一次是为了「手工 sh service.sh」时不要把 cameraserver 注成半残。
module_disabled() {
    for _f in "$MODDIR/disable" "$MODDIR/remove"; do
        if [ -f "$_f" ]; then
            printf '%s' "$_f"
            return 0
        fi
    done
    return 1
}

# node 位置：KernelSU 自带一份，Magisk 路径兜底，最后再找 PATH
find_node() {
    for _c in /data/adb/ksu/bin/node /data/adb/magisk/node /system/bin/node; do
        if [ -x "$_c" ]; then
            printf '%s' "$_c"
            return 0
        fi
    done
    command -v node 2>/dev/null
}

# 失败退避：3 → 5 → 10 → 20 → 30 → 60 秒，之后一直是 60 秒。
# 刻意不设「连续失败 N 次就放弃」：旧版失败 3 次就 break，结果手机刚开机
# 时 cameraserver 比我们起得慢一点，看门狗就永久退出了，只能手动救。
#
# 实际等待会向上取整到 CHECK_SECS 的整数倍（5 → 6 秒），因为等待是按 3 秒
# 一格睡的（这样期间还能瞄一眼 cameraserver 有没有换 pid）。
backoff() {
    case "$1" in
        1) echo 3 ;;
        2) echo 5 ;;
        3) echo 10 ;;
        4) echo 20 ;;
        5) echo 30 ;;
        *) echo 60 ;;
    esac
}

# ---------------------------------------------------------------- 拉流器

start_feed() {
    _f=$(feed_live 2>/dev/null)
    if [ -n "$_f" ]; then
        log "拉流器已在运行（pid=$_f），不重复启动"
        return 0
    fi

    # pidfile 里的进程还活着、只是 cmdline 认不出：不要再起第二个。
    # 否则 cmdline 判据一旦不成立，每轮巡检都会多拉一个 node，越积越多。
    _old=$(read_pid "$PID_FEED" 2>/dev/null)
    if [ -n "$_old" ] && pid_alive "$_old"; then
        log "pidfile 里的拉流器 $_old 还活着但认不出是 vcam_feed.js，先不动它（要强重启：vcam_ctl.sh stop）"
        return 0
    fi

    _pc=$(getprop persist.vcam.pc)
    if [ -z "$_pc" ]; then
        log "未设置 persist.vcam.pc，跳过拉流器（相机显示共享帧的旧内容/绿色兜底）"
        return 0
    fi

    _node=$(find_node)
    if [ -z "$_node" ]; then
        log "找不到 node（/data/adb/ksu/bin/node 等），跳过拉流器"
        return 0
    fi
    if [ ! -f "$FEED" ]; then
        log "缺少 $FEED，跳过拉流器"
        return 0
    fi

    rm -f "$PID_FEED"

    # pid 由子进程自己写：setsid 在个别实现里会 fork，$! 就成了中间进程；
    # `sh -c 'echo $$ ...; exec node ...'` 里 $$ 就是 exec 之后 node 的 pid。
    # 路径全部走环境变量传，避免在 -c 字符串里拼引号。
    _cmd='echo $$ > "$VCAM_PIDFILE"; exec "$VCAM_NODE" "$VCAM_FEED_JS" --pc "$VCAM_PC" --fps "$VCAM_FPS"'

    if command -v setsid >/dev/null 2>&1; then
        VCAM_NODE=$_node VCAM_FEED_JS=$FEED VCAM_PC=$_pc \
        VCAM_FPS=$FEED_FPS VCAM_PIDFILE=$PID_FEED \
            setsid sh -c "$_cmd" < /dev/null >> "$FEED_LOG" 2>&1 &
    else
        VCAM_NODE=$_node VCAM_FEED_JS=$FEED VCAM_PC=$_pc \
        VCAM_FPS=$FEED_FPS VCAM_PIDFILE=$PID_FEED \
            nohup sh -c "$_cmd" < /dev/null >> "$FEED_LOG" 2>&1 &
    fi

    _i=0
    while [ "$_i" -lt 30 ]; do
        [ -s "$PID_FEED" ] && break
        sleep 0.2
        _i=$((_i + 1))
    done

    _fp=$(read_pid "$PID_FEED" 2>/dev/null)
    if [ -n "$_fp" ] && pid_alive "$_fp"; then
        log "拉流器已启动 pid=$_fp（PC=$_pc，日志 $FEED_LOG）"
    else
        log "拉流器启动后没看到存活进程，请看 $FEED_LOG"
    fi
}

# ---------------------------------------------------------------- 看门狗

# 注入一次，成功后返回 0。
# 判据是注入之后再读一次 maps —— 注入器的打印只能参考，不算证据。
inject_once() {
    _pid=$1
    log "开始注入：cameraserver pid=$_pid"
    _t0=$(date +%s)
    OUT=$("$INJ" "$_pid" "$SO" 2>&1)
    RC=$?
    _dt=$(( $(date +%s) - _t0 ))

    # 注入器会打印若干行（版本、符号、结果），逐行加时间戳进日志
    if [ -n "$OUT" ]; then
        printf '%s\n' "$OUT" | while IFS= read -r _line; do
            log "  inj| $_line"
        done
    fi

    if is_injected "$_pid"; then
        log "注入成功 pid=$_pid（rc=$RC，耗时 ${_dt}s，maps 中已出现 libvcam）"
        return 0
    fi
    log "注入后 maps 里仍没有 libvcam（rc=$RC，耗时 ${_dt}s）"
    return 1
}

# 睡 $2 秒，每 3 秒瞄一眼 cameraserver pid：变了就立刻返回（提前重试）。
#
# 例外：$3（连续失败次数）已经 >= 3 时不提前返回。因为那时候最可能的
# 失败原因就是「我们的注入把 cameraserver 弄崩了」——它一崩 pid 就变，
# 提前重试等于把它顶进「注入→崩→注入」的循环里。宁可等满退避间隔。
wait_or_pid_change() {
    _want=$2
    _fails=${3:-0}
    _slept=0
    while [ "$_slept" -lt "$_want" ]; do
        sleep "$CHECK_SECS"
        _slept=$((_slept + CHECK_SECS))
        if [ -n "$1" ]; then
            _now=$(cameraserver_pid)
            if [ "$_now" != "$1" ]; then
                if [ "$_fails" -ge 3 ]; then
                    continue          # 深退避阶段：不提前重试，见上面注释
                fi
                if [ -n "$_now" ]; then
                    log "cameraserver pid 变化 $1 → $_now，提前结束等待"
                else
                    log "cameraserver 退出了（原来 pid=$1），提前结束等待"
                fi
                return 0
            fi
        fi
    done
    return 0
}

# 拉流器巡检：约每 30 秒一次。node 崩了不会有人管，这里补上。
feed_supervise() {
    _f=$(feed_live 2>/dev/null)
    [ -n "$_f" ] && return 0
    [ -n "$(getprop persist.vcam.pc)" ] || return 0
    log "拉流器不在了，重新拉起"
    start_feed
}

on_watchdog_term() {
    log "看门狗收到停止信号，退出（pid=$$）"
    rm -f "$PID_WATCHDOG"
    exit 0
}

watchdog_main() {
    echo $$ > "$PID_WATCHDOG"
    trap 'on_watchdog_term' TERM INT
    log_rotate
    log "看门狗启动 pid=$$（独立会话，轮询 ${CHECK_SECS}s，日志上限 ${LOG_MAX}B）"

    LAST_PID=""
    FAILS=0
    TICK=0
    NO_CS_LOGGED=0

    while :; do
        TICK=$((TICK + 1))
        log_rotate         # 每轮检查一次大小，超了就截断

        PID=$(cameraserver_pid)

        if [ -z "$PID" ]; then
            # 相机服务没起来（开机早期/被停掉）：等，不注入，也别刷屏
            if [ "$NO_CS_LOGGED" = "0" ]; then
                log "cameraserver 未运行，等它起来"
                NO_CS_LOGGED=1
            fi
            WAIT=$CHECK_SECS
            # 不清 LAST_PID（重启后消息里能说清「上次注入成功的是谁」），
            # 但也不动 FAILS：崩溃循环时保持递增的退避，别把它打得更勤。
        else
            NO_CS_LOGGED=0

            if [ "$PID" = "$LAST_PID" ] && is_injected "$PID"; then
                # 一切正常：pid 没变、库里还在，这一轮什么都不做
                WAIT=$CHECK_SECS
            else
                if [ "$PID" != "$LAST_PID" ]; then
                    if [ -n "$LAST_PID" ]; then
                        log "cameraserver pid=$PID（上次注入成功的是 $LAST_PID），准备注入"
                    else
                        log "cameraserver pid=$PID，准备注入（还没有成功注入过）"
                    fi
                else
                    log "cameraserver pid=$PID 的地址空间里没有 libvcam，重新注入"
                fi

                if inject_once "$PID"; then
                    LAST_PID=$PID
                    FAILS=0
                    WAIT=$CHECK_SECS
                else
                    FAILS=$((FAILS + 1))
                    WAIT=$(backoff "$FAILS")
                    log "注入失败（连续第 $FAILS 次），约 ${WAIT} 秒后重试；不会放弃"
                fi
            fi
        fi

        if [ $((TICK % 10)) -eq 0 ]; then
            feed_supervise
        fi

        wait_or_pid_change "$PID" "$WAIT" "$FAILS"
    done
}

# ---------------------------------------------------------------- 正常入口

main() {
    log "=== vcam_bridge service.sh 启动（uid=$(id -u)，目录 $MODDIR）==="

    _dis=$(module_disabled)
    if [ -n "$_dis" ]; then
        log "模块被禁用（存在 $_dis），不做注入"
        log "解禁：rm -f '$_dis' 然后重启"
        exit 0
    fi

    if [ ! -f "$SO" ]; then
        log "缺少 $SO（模块没挂载 / 安装不完整），无法注入"
        exit 1
    fi
    if [ ! -x "$INJ" ]; then
        log "缺少注入器 $INJ（CI 产物缺失？），无法注入"
        exit 1
    fi

    log "开关：enable=$(getprop persist.vcam.enable) pc=$(getprop persist.vcam.pc)"

    start_feed
    start_watchdog

    log "=== service.sh 收工（拉流器与看门狗已在独立会话里继续跑）==="
}

start_watchdog() {
    _w=$(watchdog_live 2>/dev/null)
    if [ -n "$_w" ]; then
        log "看门狗已在运行 pid=$_w，不重复启动"
        return 0
    fi

    # 同 start_feed：pidfile 里的进程还活着就别再起一个，避免 cmdline
    # 判据失灵时滚出一堆看门狗（它们会互相抢着注入）。
    _old=$(read_pid "$PID_WATCHDOG" 2>/dev/null)
    if [ -n "$_old" ] && pid_alive "$_old"; then
        log "pidfile 里的看门狗 $_old 还活着但认不出，先不动它（要强重启：vcam_ctl.sh stop）"
        return 0
    fi

    rm -f "$PID_WATCHDOG"

    if command -v setsid >/dev/null 2>&1; then
        setsid sh "$SELF" --watchdog < /dev/null >> "$LOG" 2>&1 &
    else
        log "警告：系统没有 setsid，退化为 nohup（存活率较低）"
        nohup sh "$SELF" --watchdog < /dev/null >> "$LOG" 2>&1 &
    fi

    _i=0
    while [ "$_i" -lt 30 ]; do
        [ -s "$PID_WATCHDOG" ] && break
        sleep 0.2
        _i=$((_i + 1))
    done

    _wp=$(read_pid "$PID_WATCHDOG" 2>/dev/null)
    if [ -n "$_wp" ] && pid_alive "$_wp"; then
        log "看门狗已拉起 pid=$_wp（setsid 独立会话）"
    else
        log "看门狗没起来，检查本脚本是否以 root 运行"
    fi
}

# ---------------------------------------------------------------- 入口分发

case "$1" in
    --watchdog)
        # uid 检查：读别的进程的 maps 以及 ptrace 都需要 root
        if [ "$(id -u)" != "0" ]; then
            echo "vcam: 看门狗需要 root" >&2
            exit 1
        fi
        watchdog_main
        exit 0
        ;;
esac

if [ "$(id -u)" != "0" ]; then
    echo "vcam: 需要 root 运行（su -c '$SELF'）" >&2
    exit 1
fi

main
exit 0
