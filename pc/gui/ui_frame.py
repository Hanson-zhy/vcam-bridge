# -*- coding: utf-8 -*-
"""屏幕上的取景框。

用户要的不是「截屏软件那样拖拽框选」，而是：

  - 一个**固定默认尺寸**的可见框，摆在屏幕上
  - **顶部加宽**，供鼠标拖动位置
  - 一个「锁定尺寸」开关，**默认关闭 = 可以自由调整大小**
    （默认允许调整，是为了二维码变大时框不够用还能拉开）

实现要点：用 setMask 只让「顶部拖拽条 + 四角把手 + 边框」接收鼠标，
框内部是**点击穿透**的，不会挡住下面的内容。
"""

from __future__ import annotations

import time

from wincap import exclude_from_capture
from qtcompat import (
    QWidget, QPainter, QColor, QPoint, QRect, QRegion, QFont, Signal,
    FLAG_FRAMELESS, FLAG_STAY_ON_TOP, FLAG_TOOL, LEFT_BUTTON,
    CURSOR_SIZE_ALL, CURSOR_POINTING,
)
import theme

HEADER_H = 34      # 顶部拖拽条高度（加宽，好抓）
BORDER = 2
HANDLE = 18        # 右下角缩放把手
MIN_W, MIN_H = 160, 120

DEFAULT_W, DEFAULT_H = 560, 400


class RegionFrame(QWidget):
    """浮在屏幕上的取景框。geometryChanged 报告绝对屏幕坐标。"""

    geometryChanged = Signal(object)     # (x, y, w, h)
    closed = Signal()

    def __init__(self, parent=None):
        QWidget.__init__(self, parent)
        self.setWindowFlags(FLAG_FRAMELESS | FLAG_STAY_ON_TOP | FLAG_TOOL)
        self.setAttribute(_wa("WA_TranslucentBackground"), True)
        self.setWindowTitle("VCam 取景框")

        self.locked = True           # 默认锁定尺寸（用户可关掉自行拉伸）
        self._drag_mode = None       # "move" / "resize"
        self._press_pos = None
        self._start_geo = None
        self._last_emit = 0.0        # 拖动时上报节流用

        self.setGeometry(120, 120, DEFAULT_W, DEFAULT_H)
        self._apply_mask()
        self.setCursor(CURSOR_SIZE_ALL)

    # ---- 对外
    def set_locked(self, locked):
        self.locked = bool(locked)
        self.update()

    def region(self):
        """返回**真正要推流的内容区**，不含标题条和边框。

        为什么不是整个窗口：取景框自己的标题条（HEADER_H 高）和 2px 边框
        会被一起截进画面里，手机上就能看到「VCam 取景区 560×400 已锁定」那条灰栏。

        试过 SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) 让系统把本窗口
        从截屏里排除，但 mss 用的是桌面 DC 的 BitBlt，这条路不遵守那个标记，
        排除不生效。所以改成几何上内缩：把装饰部分挤到截取矩形之外。
        """
        g = self.geometry()
        x = g.x() + BORDER
        y = g.y() + HEADER_H + BORDER
        w = max(2, g.width() - 2 * BORDER)
        h = max(2, g.height() - HEADER_H - 2 * BORDER)
        return (x, y, w, h)

    def set_size(self, w, h):
        g = self.geometry()
        self.setGeometry(g.x(), g.y(), max(MIN_W, int(w)), max(MIN_H, int(h)))
        self._apply_mask()
        self.geometryChanged.emit(self.region())

    def showEvent(self, ev):
        super().showEvent(ev)
        # 自己的框不能出现在推给手机的画面里
        exclude_from_capture(self)

    # ---- 命中区域：只让框体外圈可点，内部穿透
    def _apply_mask(self):
        w, h = self.width(), self.height()
        # 顶部拖拽条
        top = QRect(0, 0, w, HEADER_H + BORDER)
        # 四条边
        left = QRect(0, 0, BORDER, h)
        right = QRect(w - BORDER, 0, BORDER, h)
        bottom = QRect(0, h - BORDER, w, BORDER)
        # 右下缩放把手
        corner = QRect(w - HANDLE - BORDER, h - HANDLE - BORDER, HANDLE + BORDER, HANDLE + BORDER)

        region = top.united(left).united(right).united(bottom)
        if not self.locked:
            region = region.united(corner)
        self.setMask(QRegion(region))

    # ---- 绘制
    def paintEvent(self, _ev):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing, False)
        w, h = self.width(), self.height()

        accent = QColor(theme.ACCENT)

        # 边框
        p.setPen(accent)
        p.setBrush(QColor(0, 0, 0, 0))
        p.drawRect(0, 0, w - 1, h - 1)

        # 顶部拖拽条
        header = QColor(theme.BG)
        header.setAlpha(235)
        p.fillRect(BORDER, BORDER, w - 2 * BORDER, HEADER_H, header)

        p.setPen(QColor(theme.FG))
        f = QFont()
        f.setPointSize(9)
        f.setBold(True)
        p.setFont(f)
        label = "VCam 取景区  %d×%d" % (w, h)
        if self.locked:
            label += "   🔒 已锁定"
        p.drawText(BORDER + 10, BORDER + HEADER_H - 11, label)

        # 右下角把手
        if not self.locked:
            p.setPen(accent)
            x0 = w - HANDLE - BORDER
            y0 = h - HANDLE - BORDER
            for i in range(3):
                off = i * 5
                p.drawLine(x0 + off + 4, y0 + HANDLE - 2,
                           x0 + HANDLE - 2, y0 + off + 4)

    # ---- 交互
    def mousePressEvent(self, ev):
        if ev.button() != LEFT_BUTTON:
            return
        self._press_pos = ev.globalPos()
        self._start_geo = self.geometry()

        pos = ev.pos()
        in_corner = (pos.x() >= self.width() - HANDLE - BORDER and
                     pos.y() >= self.height() - HANDLE - BORDER)
        if in_corner and not self.locked:
            self._drag_mode = "resize"
            self.setCursor(_cursor("SizeFDiagCursor"))
        else:
            self._drag_mode = "move"
            self.setCursor(CURSOR_SIZE_ALL)
        ev.accept()

    def mouseMoveEvent(self, ev):
        if self._drag_mode is None or self._start_geo is None:
            return
        delta = ev.globalPos() - self._press_pos
        g = self._start_geo

        if self._drag_mode == "move":
            self.setGeometry(g.x() + delta.x(), g.y() + delta.y(),
                             g.width(), g.height())
        else:
            nw = max(MIN_W, g.width() + delta.x())
            nh = max(MIN_H, g.height() + delta.y())
            self.setGeometry(g.x(), g.y(), nw, nh)
            self._apply_mask()

        # 拖动过程中也要让截屏区域跟着走，否则松手前推的还是旧区域。
        # 限频 100ms，避免每个鼠标事件都触发一次重新抓屏。
        now = time.time()
        if now - self._last_emit > 0.1:
            self._last_emit = now
            self.geometryChanged.emit(self.region())
        ev.accept()

    def mouseReleaseEvent(self, ev):
        self._drag_mode = None
        self.setCursor(CURSOR_SIZE_ALL)
        self.geometryChanged.emit(self.region())
        ev.accept()

    def closeEvent(self, ev):
        self.closed.emit()
        QWidget.closeEvent(self, ev)


def _wa(name):
    from qtcompat import Qt
    scope = getattr(Qt, "WidgetAttribute", None)
    if scope is not None and hasattr(scope, name):
        return getattr(scope, name)
    return getattr(Qt, name)


def _cursor(name):
    from qtcompat import Qt
    scope = getattr(Qt, "CursorShape", None)
    if scope is not None and hasattr(scope, name):
        return getattr(scope, name)
    return getattr(Qt, name)
