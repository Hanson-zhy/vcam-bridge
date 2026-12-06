# -*- coding: utf-8 -*-
"""串起推流服务与界面的控制器。两个窗口共用同一个实例。"""

from __future__ import annotations

import socket
import threading

from qtcompat import QObject, QTimer, Signal

from stream_server import FrameServer


def local_ip():
    """取本机在局域网里的地址（手机要填这个）。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        # 不真的发包，只让内核选一条到外网的路由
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
    """状态变化的唯一来源。界面只读它的属性、连它的信号。"""

    stateChanged = Signal()

    def __init__(self, parent=None):
        QObject.__init__(self, parent)
        self.server = None
        self.port = 8040
        self.fps = 15.0
        self.max_w = 1280
        self.max_h = 720
        self.monitor = 1
        self.last_error = ""

        # 框选区域 (x, y, w, h)；None = 整屏
        self.region = None
        # 叠层配置：默认全部关闭，只显示「框选画面 + 黑边」
        self.overlay = {"clock": False, "text": "", "heartbeat": False}
        self.region_locked = True

        # 500ms 刷新一次，够用且不占 CPU
        self._timer = QTimer(self)
        self._timer.setInterval(500)
        self._timer.timeout.connect(self.stateChanged.emit)
        self._timer.start()

    # ---- 查询
    @property
    def running(self):
        return self.server is not None and self.server.running

    def status(self):
        if not self.running:
            return {
                "running": False, "port": self.port, "size": [0, 0],
                "frames": 0, "clients": 0, "uptime_sec": 0,
                "last_frame_age_sec": None, "fps_target": self.fps,
                "errors": [],
            }
        return self.server.status()

    def phone_hint(self):
        return "http://{}:{}".format(local_ip(), self.port)

    def health(self):
        """返回 (颜色语义, 一句话状态)。三个窗口都用这个判断显示。"""
        if not self.running:
            return "idle", "未启动"
        st = self.status()
        if st.get("clients", 0) > 0:
            return "ok", "手机已连接，正在推流"
        age = st.get("last_frame_age_sec")
        if age is not None and age > 3:
            return "warn", "已启动，但画面已停更 {:.1f}s".format(age)
        return "ok", "已启动，等待手机连接"

    # ---- 控制
    def set_region(self, region):
        """设置框选区域。运行中会立即生效，不用重启推流。"""
        self.region = region
        if self.running:
            self.server.source.set_region(region)
        self.stateChanged.emit()

    def set_overlay(self, **kw):
        """改叠层配置。运行中立即生效，配置项本身也记住供下次启动使用。"""
        for k, v in kw.items():
            if k in self.overlay:
                self.overlay[k] = v
        if self.running:
            ov = self.server.source.overlay
            ov.clock = bool(self.overlay["clock"])
            ov.text = self.overlay["text"] or ""
            ov.heartbeat = bool(self.overlay["heartbeat"])
        self.stateChanged.emit()

    def start(self, port=None, fps=None, max_w=None, max_h=None, monitor=None,
              region="keep"):
        if self.running:
            return True
        if port is not None:
            self.port = int(port)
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

        srv = FrameServer(port=self.port, fps=self.fps,
                          max_w=self.max_w, max_h=self.max_h,
                          monitor=self.monitor, region=self.region)
        # 把当前叠层配置带进去
        srv.source.overlay.clock = bool(self.overlay["clock"])
        srv.source.overlay.text = self.overlay["text"] or ""
        srv.source.overlay.heartbeat = bool(self.overlay["heartbeat"])
        try:
            srv.start()
        except OSError as exc:
            # 端口被占是最常见的原因，明确报出来
            self.last_error = str(exc)
            self.server = None
            self.stateChanged.emit()
            return False

        self.server = srv
        self.last_error = ""
        self.stateChanged.emit()
        return True

    def stop(self):
        if self.server is not None:
            self.server.stop()
            self.server = None
        self.stateChanged.emit()

    def toggle(self, **kwargs):
        if self.running:
            self.stop()
            return False
        return self.start(**kwargs)
