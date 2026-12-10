# -*- coding: utf-8 -*-
"""PC 侧推送客户端。

方向：**电脑主动连手机**，把帧推进去。

为什么反转：电脑 IP 经常变（换网络、DHCP 重分配），手机地址相对固定。
让地址不稳定的一方当客户端，只需在电脑上改一个 IP，
不用每次去手机上改配置。

协议与原来一致，只是方向相反：
    "VCAM" | w(u32 LE) | h(u32 LE) | fmt(u32 LE = 1) | Y | U | V

Python 3.8 兼容（Windows 7 上限）。
"""

from __future__ import annotations

import socket
import threading
import time

# 手机端固定监听端口（手机侧 vcam_recv.js 的默认值）
PHONE_PORT = 8400

# 重连退避（秒）：1,2,4,8,8,8...
RECONNECT_STEPS = [1.0, 2.0, 4.0, 8.0]


class PhonePusher(object):
    """把 ScreenSource 产出的帧推到手机。"""

    def __init__(self, host, port=PHONE_PORT, source=None, fps=15.0,
                 idle_timeout=0):
        self.host = host
        self.port = int(port)
        self.source = source
        self.fps = float(fps)
        self.idle_timeout = int(idle_timeout)

        self._sock = None
        self._thread = None
        self._stop = threading.Event()
        self._lock = threading.Lock()

        self.running = False
        self.connected = False
        self.frames_sent = 0
        self.bytes_sent = 0
        self.started_at = 0.0
        self.errors = []
        self.last_error = ""

        # 空闲检测：画面长时间不变就自动停
        self.idle_sec = 0.0
        self.auto_stopped = False
        self._last_sig = None
        self._last_change_ts = 0.0
        self._slow_warned = False
        self._send_timeout = 3.0
        self.last_send_sec = 0.0
        self.frames_skipped = 0      # 内容没变而跳过的帧数
        self.last_change_ts = 0.0

    # ---------------------------------------------------------------- 生命周期
    def start(self):
        if self.running:
            return
        self.running = True
        self.auto_stopped = False
        self.started_at = time.time()
        self.errors = []
        self.last_error = ""
        self.idle_sec = 0.0
        self._last_sig = None
        self._last_change_ts = time.time()
        self._stop.clear()
        self._thread = threading.Thread(target=self._loop)
        self._thread.daemon = True
        self._thread.start()

    def stop(self):
        self.running = False
        self._stop.set()
        with self._lock:
            if self._sock is not None:
                try:
                    self._sock.close()
                except Exception:
                    pass
                self._sock = None
        self.connected = False
        self._thread = None

    # ---------------------------------------------------------------- 状态
    def status(self):
        now = time.time()
        src = self.source
        return {
            "running": self.running,
            "connected": self.connected,
            "target": "%s:%d" % (self.host, self.port),
            "port": self.port,
            "size": [getattr(src, "out_w", 0), getattr(src, "out_h", 0)],
            "fps_target": self.fps,
            "send_sec": round(getattr(self, "last_send_sec", 0.0), 2),
            "frames_skipped": getattr(self, "frames_skipped", 0),
            "send_timeout": round(getattr(self, "_send_timeout", 0.0), 1),
            "frames": self.frames_sent,
            "bytes": self.bytes_sent,
            "clients": 1 if self.connected else 0,
            "uptime_sec": round(now - self.started_at, 1) if self.running else 0,
            "idle_sec": round(self.idle_sec, 1),
            "idle_timeout": self.idle_timeout,
            "auto_stopped": self.auto_stopped,
            "last_frame_age_sec": 0.0 if self.connected else None,
            "errors": self.errors[-5:],
            "region": list(src.region) if getattr(src, "region", None) else None,
            "overlay": {
                "clock": getattr(src.overlay, "clock", False),
                "text": getattr(src.overlay, "text", ""),
                "heartbeat": getattr(src.overlay, "heartbeat", False),
            },
        }

    # ---------------------------------------------------------------- 主循环
    def _loop(self):
        step = 0
        while self.running and not self._stop.is_set():
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.settimeout(5.0)
            try:
                sock.connect((self.host, self.port))
            except Exception as exc:
                self.last_error = str(exc)
                if step == 0 or step % 5 == 0:
                    self.errors.append("连接失败: %s" % exc)
                wait = RECONNECT_STEPS[min(step, len(RECONNECT_STEPS) - 1)]
                step += 1
                try:
                    sock.close()
                except Exception:
                    pass
                # 分片等待，保证 stop() 能及时生效
                self._stop.wait(wait)
                continue

            with self._lock:
                self._sock = sock
            self.connected = True
            step = 0
            self.errors.append("已连接 %s:%d" % (self.host, self.port))
            # 发送超时按帧大小自适应：一帧 1.35 MB(720p) 在 Tailscale
            # DERP 中继上要 1.5 秒以上，固定 3 秒超时会频繁误杀。
            # 这里按「保守 150 KB/s」估：1.35 MB → 9 秒，再乘 3 倍余量。
            frame_bytes = max(1, self.source.out_w * self.source.out_h * 3 // 2)
            sock.settimeout(max(10.0, frame_bytes / (150 * 1024) * 3))
            self._send_timeout = sock.gettimeout()

            try:
                self._push_loop(sock)
            except Exception as exc:
                self.last_error = str(exc)
                self.errors.append("推送中断: %s" % exc)
            finally:
                self.connected = False
                with self._lock:
                    if self._sock is sock:
                        self._sock = None
                try:
                    sock.close()
                except Exception:
                    pass
                self._stop.wait(1.0)

    # 画面没变时最多隔这么久也要发一帧。
    # 手机端判定共享帧陈旧的阈值是 5 秒（persist.vcam.stale），取 3 秒留余量。
    #
    # 注意代价：720p 一帧 1.35 MB，每 3 秒一帧就是 450 KB/s，
    # 几乎吃掉整条中继链路。所以演示时建议把输出尺寸降到 640×480
    # （一帧 0.45 MB → 150 KB/s），既够扫码又不占满带宽。
    KEEPALIVE_SEC = 3.0

    def _push_loop(self, sock):
        interval = 1.0 / max(1.0, self.fps)
        next_at = time.time()
        last_sig = None
        last_sent_at = 0.0

        # 预热：mss 第一次抓屏要初始化 GDI、PIL 首次转换也要建表。
        # 不预热的话「点了启动之后要好一会儿才出第一帧」，原因就在这里。
        try:
            _warm = self.source.capture()[0]
            self.source.encode(_warm)
            self.warmup_done = True
        except Exception:
            self.warmup_done = False

        while self.running and not self._stop.is_set():
            # 先只抓屏 + 算签名（很便宜），确认变了才做整帧转换（约 40ms）
            rgb, sig = self.source.capture()

            now = time.time()
            if sig == last_sig and (now - last_sent_at) < self.KEEPALIVE_SEC:
                # 画面没变、离上一帧还不到保活时间 —— 这一帧完全不用发。
                # 静止画面（比如对着一个二维码）带宽占用会降到接近 0。
                self.frames_skipped += 1
                self._check_idle(sig)
                if self.auto_stopped:
                    return
                self._stop.wait(min(0.2, interval))
                continue

            if sig != last_sig:
                self.last_change_ts = now

            payload = self.source.encode(rgb)
            if payload is None:
                time.sleep(interval)
                continue

            t_send = time.time()
            sock.sendall(payload)
            self.frames_sent += 1
            self.bytes_sent += len(payload)
            last_sig = sig
            last_sent_at = time.time()
            # 记录发送耗时，用来算实际可达帧率
            self.last_send_sec = time.time() - t_send
            if self.last_send_sec > 1.0 and not self._slow_warned:
                self._slow_warned = True
                need = int(len(payload) / max(0.001, self.last_send_sec) / 1024)
                self.errors.append(
                    "网络较慢（单帧 %.1f 秒，约 %d KB/s）。"
                    "建议把输出尺寸降到 640 × 480 或 960 × 540"
                    % (self.last_send_sec, need))

            self._check_idle(sig)
            if self.auto_stopped:
                return

            next_at += interval
            sleep_for = next_at - time.time()
            if sleep_for > 0:
                self._stop.wait(sleep_for)
            else:
                next_at = time.time()

    def _check_idle(self, sig=None):
        """画面长时间无变化就自动停，避免一直占着手机相机。

        sig 由调用方传入（复用主循环已经算好的那一份）。以前这里自己又抓一次屏，
        而主循环在「内容没变跳过发送」时每跳一次都要检查空闲，等于每帧抓两次屏，
        比不优化还慢。
        """
        if self.idle_timeout <= 0:
            return
        if sig is None:
            try:
                raw = self.source._grab_raw()
                small = raw[::max(1, raw.shape[0] // 24), ::max(1, raw.shape[1] // 24)]
                sig = int(small.astype("int64").sum())
            except Exception:
                return

        now = time.time()
        if self._last_sig is None or sig != self._last_sig:
            self._last_sig = sig
            self._last_change_ts = now
            self.idle_sec = 0.0
            return

        self.idle_sec = now - self._last_change_ts
        if self.idle_sec >= self.idle_timeout:
            self.auto_stopped = True
            self.errors.append("画面 %d 秒无变化，已自动停止推送"
                               % int(self.idle_sec))
            self.stop()
