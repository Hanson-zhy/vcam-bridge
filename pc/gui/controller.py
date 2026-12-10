# -*- coding: utf-8 -*-
"""串起推送客户端与界面的控制器。两个窗口共用同一个实例。

方向约定：**电脑主动连手机**。
电脑 IP 常变，手机地址相对固定，所以让电脑当客户端——
换网络时只需在界面上改一个手机 IP。

配置里：
    ctrl.phone_host  = 手机 IP（界面上的那个输入框）
    ctrl.phone_port  = 手机端固定端口（8400，暂不开放修改）
"""

from __future__ import annotations

import socket

from qtcompat import QObject, QTimer, Signal

from push_client import PhonePusher, PHONE_PORT
from stream_server import ScreenSource


def local_ip():
    """取本机在局域网里的地址（排查网络时用）。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    except Exception:
        try:
            return socket.gethostbyname(socket.gethostname())
        except Exception:
            return "127.0.0.1"
    finally:
        s.close()


class Controller(QObject):
    stateChanged = Signal()

    def __init__(self, parent=None):
        QObject.__init__(self, parent)
        self.pusher = None
        self.source = None

        # 目标手机
        self.phone_host = ""
        self.phone_port = PHONE_PORT

        # 推流参数
        self.fps = 15.0
        self.max_w = 1280
        self.max_h = 720
        self.monitor = 0
        self.region = None
        self.overlay = {"clock": False, "text": "", "heartbeat": False}
        self.region_locked = True
        # 0 = 不自动停止。
        # 以前默认 60 秒，但「对着一个二维码」本来就是静止画面：
        # 加了帧哈希之后静止判定变准了，60 秒一到就自动停推，
        # 手机端随即判定共享帧陈旧、放行真实相机，扫码就扫不出来了。
        # 保活帧本身很便宜，没有停的必要。
        self.idle_timeout = 0
        self.last_error = ""

        self._timer = QTimer(self)
        self._timer.setInterval(500)
        self._timer.timeout.connect(self.stateChanged.emit)
        self._timer.start()

    # ---------------------------------------------------------------- 查询
    @property
    def running(self):
        return self.pusher is not None and self.pusher.running

    def status(self):
        if self.pusher is None:
            return {
                "running": False, "connected": False,
                "target": "%s:%d" % (self.phone_host or "—", self.phone_port),
                "port": self.phone_port, "size": [0, 0],
                "frames": 0, "clients": 0, "uptime_sec": 0,
                "idle_sec": 0.0, "idle_timeout": self.idle_timeout,
                "auto_stopped": False, "last_frame_age_sec": None,
                "errors": [], "region": None,
                "overlay": dict(self.overlay),
            }
        return self.pusher.status()

    def phone_hint(self):
        """给界面显示的「手机地址」。"""
        return "%s:%d" % (self.phone_host or "<手机IP>", self.phone_port)

    def health(self):
        """(颜色语义, 一句话状态)。两个窗口都用它决定显示。"""
        if not self.running:
            if self.pusher is not None and getattr(self.pusher, "auto_stopped", False):
                return "warn", "画面长时间无变化，已自动停止"
            return "idle", "未启动"

        if self.pusher.connected:
            return "ok", "已连接手机，正在推送"

        err = self.pusher.last_error or "连接中"
        return "warn", "等待手机：%s" % err

    # ---------------------------------------------------------------- 配置
    def set_region(self, region):
        self.region = region
        if self.source is not None:
            self.source.set_region(region)
        self.stateChanged.emit()

    def set_overlay(self, **kw):
        for k, v in kw.items():
            if k in self.overlay:
                self.overlay[k] = v
        if self.source is not None:
            self.source.overlay.clock = bool(self.overlay["clock"])
            self.source.overlay.text = self.overlay["text"] or ""
            self.source.overlay.heartbeat = bool(self.overlay["heartbeat"])
        self.stateChanged.emit()

    # ---------------------------------------------------------------- 启停
    def start(self, phone_host=None, port=None, fps=None,
              max_w=None, max_h=None, monitor=None, region="keep",
              idle_timeout=None):
        if self.running:
            return True

        if phone_host is not None:
            self.phone_host = str(phone_host).strip()
        if port is not None:
            self.phone_port = int(port)
        if fps is not None:
            self.fps = float(fps)
        if max_w is not None:
            self.max_w = int(max_w)
        if max_h is not None:
            self.max_h = int(max_h)
        if monitor is not None:
            self.monitor = int(monitor)
        if region != "keep":
            self.region = region
        if idle_timeout is not None:
            self.idle_timeout = int(idle_timeout)

        if not self.phone_host:
            self.last_error = "请先填手机的 IP 地址"
            self.stateChanged.emit()
            return False

        # 取景框就是「要推给手机的那块区域」。没开取景框就没有内容可推，
        # 直接推整屏容易让人误解成「相机坏了」。要求先开框。
        if self.region is None:
            self.last_error = "请先点「显示取景框」，框住要推给手机的区域"
            self.stateChanged.emit()
            return False

        # 画面来源
        src = ScreenSource(max_w=self.max_w, max_h=self.max_h,
                           monitor=self.monitor, region=self.region)
        src.overlay.clock = bool(self.overlay["clock"])
        src.overlay.text = self.overlay["text"] or ""
        src.overlay.heartbeat = bool(self.overlay["heartbeat"])
        self.source = src

        pusher = PhonePusher(host=self.phone_host, port=self.phone_port,
                             source=src, fps=self.fps,
                             idle_timeout=self.idle_timeout)
        try:
            pusher.start()
        except Exception as exc:
            self.last_error = str(exc)
            self.pusher = None
            self.stateChanged.emit()
            return False

        self.pusher = pusher
        self.last_error = ""
        self.stateChanged.emit()
        return True

    def stop(self):
        if self.pusher is not None:
            self.pusher.stop()
        if self.source is not None:
            try:
                self.source.close()
            except Exception:
                pass
            self.source = None
        self.stateChanged.emit()

    def toggle(self, **kwargs):
        if self.running:
            self.stop()
            return False
        return self.start(**kwargs)
