# -*- coding: utf-8 -*-
"""竖向长条（无边框、置顶、可拖动）。

状态显示按用户要求做成**一个图标**，鼠标悬停弹出状态小面板，移开自动收起。
"""

from __future__ import annotations

from wincap import exclude_from_capture
from qtcompat import (
    QWidget, QLabel, QPushButton, QVBoxLayout, QHBoxLayout, QFrame, QTimer,
    QPainter, QColor, QPixmap, QPoint, Signal, QFont,
    FLAG_FRAMELESS, FLAG_STAY_ON_TOP, FLAG_TOOL,
    LEFT_BUTTON, CURSOR_SIZE_ALL, CURSOR_POINTING, ALIGN_CENTER,
)
import theme


class StatusIcon(QWidget):
    """圆形状态图标。颜色表示健康度，中间叠一个符号。"""

    COLORS = {"idle": theme.IDLE, "ok": theme.OK, "warn": theme.WARN, "err": theme.ERR}
    SYMBOLS = {"idle": "·", "ok": "▶", "warn": "!", "err": "×"}

    hoverEnter = Signal()
    hoverLeave = Signal()

    def showEvent(self, ev):
        QWidget.showEvent(self, ev)
        exclude_from_capture(self)

    def __init__(self, parent=None):
        QWidget.__init__(self, parent)
        self.setFixedSize(32, 32)
        self.state = "idle"
        self.setCursor(CURSOR_POINTING)
        self.setToolTip("")

    def set_state(self, key):
        if key != self.state:
            self.state = key
            self.update()

    def paintEvent(self, _ev):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing, True)
        color = QColor(self.COLORS.get(self.state, theme.IDLE))
        # 外圈淡色光晕
        halo = QColor(color)
        halo.setAlpha(60)
        p.setBrush(halo)
        p.setPen(color)
        p.drawEllipse(1, 1, 30, 30)
        p.setBrush(color)
        p.setPen(color)
        p.drawEllipse(6, 6, 20, 20)
        # 符号
        p.setPen(QColor("#0e1014"))
        f = QFont()
        f.setBold(True)
        f.setPointSize(10)
        p.setFont(f)
        p.drawText(self.rect(), ALIGN_CENTER, self.SYMBOLS.get(self.state, "·"))

    def enterEvent(self, ev):
        self.hoverEnter.emit()
        QWidget.enterEvent(self, ev)

    def leaveEvent(self, ev):
        self.hoverLeave.emit()
        QWidget.leaveEvent(self, ev)


class StatusPopup(QWidget):
    """悬停显出的状态面板。无边框、置顶、不抢焦点。"""

    def __init__(self, ctrl, parent=None):
        QWidget.__init__(self, parent)
        self.ctrl = ctrl
        self.setWindowFlags(FLAG_FRAMELESS | FLAG_STAY_ON_TOP | FLAG_TOOL)
        self.setStyleSheet(theme.PANEL_QSS)
        self.setAttribute(_wa("WA_ShowWithoutActivating"), True)

        lay = QVBoxLayout(self)
        lay.setContentsMargins(12, 10, 12, 10)
        lay.setSpacing(6)

        self.title = QLabel("未启动")
        self.title.setObjectName("title")
        lay.addWidget(self.title)

        self.body = QLabel("—")
        self.body.setObjectName("dim")
        self.body.setWordWrap(True)
        lay.addWidget(self.body)

        self.hint = QLabel("")
        self.hint.setObjectName("dim")
        self.hint.setWordWrap(True)
        lay.addWidget(self.hint)

        self.setFixedWidth(260)
        self._hide_timer = QTimer(self)
        self._hide_timer.setSingleShot(True)
        self._hide_timer.setInterval(220)   # 给鼠标留出移到面板上的时间
        self._hide_timer.timeout.connect(self._maybe_hide)

        self.ctrl.stateChanged.connect(self.refresh_without_show)

    def refresh_without_show(self):
        if self.isVisible():
            self.refresh()

    def refresh(self):
        key, text = self.ctrl.health()
        self.title.setText(text)
        st = self.ctrl.status()
        if self.ctrl.running:
            size = st.get("size") or [0, 0]
            self.body.setText(
                "{w}×{h}    {clients} 个客户端\n"
                "已发送 {frames} 帧    {up:.0f} 秒".format(
                    w=size[0], h=size[1], clients=st.get("clients", 0),
                    frames=st.get("frames", 0), up=st.get("uptime_sec", 0)))
            self.hint.setText("目标 " + self.ctrl.phone_hint())
        else:
            self.body.setText("推流未启动")
            self.hint.setText("")
        self.adjustSize()

    def show_beside(self, widget):
        self.refresh()
        g = widget.mapToGlobal(QPoint(widget.width() + 10, -6))
        self.move(g)
        self.show()
        self._hide_timer.stop()

    def schedule_hide(self):
        self._hide_timer.start()

    def cancel_hide(self):
        self._hide_timer.stop()

    def _maybe_hide(self):
        # 鼠标真的离开了两者才收
        from qtcompat import QCursor
        pos = QCursor.pos()
        if self.geometry().contains(pos):
            return
        if self.parent() is not None and self.parent().geometry().contains(pos):
            return
        self.hide()

    def enterEvent(self, ev):
        self.cancel_hide()
        QWidget.enterEvent(self, ev)

    def leaveEvent(self, ev):
        self.schedule_hide()
        QWidget.leaveEvent(self, ev)


class StripWindow(QWidget):
    """竖长条主窗口。"""

    switchToPanel = Signal()

    def __init__(self, ctrl, parent=None):
        QWidget.__init__(self, parent)
        self.ctrl = ctrl
        self.setWindowFlags(FLAG_FRAMELESS | FLAG_STAY_ON_TOP | FLAG_TOOL)
        self.setStyleSheet(theme.PANEL_QSS)
        self.setAttribute(_wa("WA_TranslucentBackground"), True)
        self.setFixedWidth(56)
        self._drag_offset = None

        outer = QVBoxLayout(self)
        outer.setContentsMargins(6, 6, 6, 6)
        outer.setSpacing(0)

        self.card = QFrame()
        self.card.setStyleSheet(
            "QFrame{background:%s;border:1px solid %s;border-radius:10px;}"
            % (theme.BG, theme.BORDER))
        outer.addWidget(self.card)

        lay = QVBoxLayout(self.card)
        lay.setContentsMargins(4, 8, 4, 8)
        lay.setSpacing(10)

        # 拖动柄
        self.handle = QLabel("⋮")
        self.handle.setAlignment(ALIGN_CENTER)
        self.handle.setFixedHeight(22)
        self.handle.setStyleSheet("color:%s;font-size:16px;" % theme.FG_DIM)
        self.handle.setCursor(CURSOR_SIZE_ALL)
        self.handle.setToolTip("拖动")
        lay.addWidget(self.handle)

        lay.addStretch(1)

        # 状态图标
        self.icon = StatusIcon()
        lay.addWidget(self.icon, 0)
        # 让图标水平居中
        wrap = QHBoxLayout()
        wrap.setContentsMargins(0, 0, 0, 0)
        wrap.addStretch(1)
        wrap.addWidget(self.icon)
        wrap.addStretch(1)
        lay.removeWidget(self.icon)
        lay.addLayout(wrap)

        lay.addStretch(1)

        # 启动/停止
        self.toggle = QPushButton("▶")
        self.toggle.setFixedSize(38, 30)
        self.toggle.setCursor(CURSOR_POINTING)
        self.toggle.clicked.connect(self._on_toggle)
        trow = QHBoxLayout()
        trow.setContentsMargins(0, 0, 0, 0)
        trow.addStretch(1)
        trow.addWidget(self.toggle)
        trow.addStretch(1)
        lay.addLayout(trow)

        # 展开成矩形窗口
        self.expand = QPushButton("▣")
        self.expand.setFixedSize(38, 26)
        self.expand.setCursor(CURSOR_POINTING)
        self.expand.setToolTip("切换为窗口模式")
        self.expand.clicked.connect(self.switchToPanel.emit)
        erow = QHBoxLayout()
        erow.setContentsMargins(0, 0, 0, 0)
        erow.addStretch(1)
        erow.addWidget(self.expand)
        erow.addStretch(1)
        lay.addLayout(erow)

        # 状态浮层
        self.popup = StatusPopup(ctrl)
        self.icon.hoverEnter.connect(lambda: self.popup.show_beside(self))
        self.icon.hoverLeave.connect(self.popup.schedule_hide)

        ctrl.stateChanged.connect(self.refresh)
        self.refresh()

    def _on_toggle(self):
        if self.ctrl.running:
            self.ctrl.stop()
        else:
            # 手机地址与取景框都在矩形控制台里配置，这里沿用
            ok = self.ctrl.start(phone_host=self.ctrl.phone_host or None)
            if not ok and self.ctrl.last_error:
                # 长条空间小，把失败原因写进悬停浮层并直接弹出
                self.hint.setText(self.ctrl.last_error)
                self.popup.show_beside(self)
                self.popup.schedule_hide()

    def refresh(self):
        key, text = self.ctrl.health()
        self.icon.set_state(key)
        self.icon.setToolTip(text)
        if self.ctrl.running:
            self.toggle.setText("■")
            self.toggle.setObjectName("danger")
        else:
            self.toggle.setText("▶")
            self.toggle.setObjectName("primary")
        self.toggle.style().unpolish(self.toggle)
        self.toggle.style().polish(self.toggle)

    # ---- 拖动
    def mousePressEvent(self, ev):
        if ev.button() == LEFT_BUTTON:
            self._drag_offset = ev.globalPos() - self.frameGeometry().topLeft()
            ev.accept()

    def mouseMoveEvent(self, ev):
        if self._drag_offset is not None and (ev.buttons() & LEFT_BUTTON):
            self.move(ev.globalPos() - self._drag_offset)
            ev.accept()

    def mouseReleaseEvent(self, ev):
        self._drag_offset = None
        ev.accept()


def _wa(name):
    """取 Qt.WidgetAttribute 的枚举值（兼容两种绑定）。"""
    from qtcompat import Qt
    scope = getattr(Qt, "WidgetAttribute", None)
    if scope is not None and hasattr(scope, name):
        return getattr(scope, name)
    return getattr(Qt, name)
