# -*- coding: utf-8 -*-
"""矩形控制台（普通系统窗口）。"""

from __future__ import annotations

from qtcompat import (
    QApplication,
    QWidget, QLabel, QPushButton, QVBoxLayout, QHBoxLayout, QGridLayout,
    QCheckBox, QSpinBox, QComboBox, QLineEdit, QFrame, QTimer, Signal,
    FLAG_STAY_ON_TOP, CURSOR_POINTING, ALIGN_LEFT,
)
from wincap import exclude_from_capture
import theme
import netutil
from ui_frame import RegionFrame


def _sep():
    f = QFrame()
    f.setObjectName("sep")
    f.setFixedHeight(1)
    return f


def _dim(text):
    lb = QLabel(text)
    lb.setObjectName("dim")
    return lb


class StateDot(QLabel):
    COLORS = {"idle": theme.IDLE, "ok": theme.OK, "warn": theme.WARN, "err": theme.ERR}

    def __init__(self, parent=None):
        QLabel.__init__(self, parent)
        self.setFixedSize(10, 10)
        self.set_color("idle")

    def set_color(self, key):
        self.setStyleSheet("background:%s;border-radius:5px;"
                           % self.COLORS.get(key, theme.IDLE))


class PanelWindow(QWidget):
    switchToStrip = Signal()

    def showEvent(self, ev):
        QWidget.showEvent(self, ev)
        # 主窗口自己也不能出现在推给手机的画面里
        exclude_from_capture(self)

    def __init__(self, ctrl, parent=None):
        QWidget.__init__(self, parent)
        self.ctrl = ctrl
        self.setWindowTitle("VCam 控制台")
        self.setStyleSheet(theme.PANEL_QSS)
        self.setMinimumWidth(460)
        self.resize(460, 0)

        self.frame = RegionFrame()
        self.frame.geometryChanged.connect(self._on_frame_geometry)
        self.frame.hide()

        root = QVBoxLayout(self)
        root.setContentsMargins(18, 16, 18, 16)
        root.setSpacing(11)

        # ---------------- 标题
        top = QHBoxLayout()
        title = QLabel("VCam 控制台")
        title.setObjectName("title")
        top.addWidget(title)
        top.addStretch(1)
        self.topmost = QCheckBox("置顶")
        self.topmost.toggled.connect(self._apply_topmost)
        top.addWidget(self.topmost)
        root.addLayout(top)

        # ---------------- 状态
        srow = QHBoxLayout()
        srow.setSpacing(8)
        self.dot = StateDot()
        srow.addWidget(self.dot)
        self.status_label = QLabel("未启动")
        self.status_label.setObjectName("value")
        srow.addWidget(self.status_label)
        srow.addStretch(1)
        root.addLayout(srow)

        root.addWidget(_sep())

        # ---------------- 取景区
        root.addWidget(self._section("取景区"))
        r1 = QHBoxLayout()
        r1.setSpacing(8)
        self.frame_btn = QPushButton("显示取景框")
        self.frame_btn.setCursor(CURSOR_POINTING)
        self.frame_btn.clicked.connect(self._toggle_frame)
        r1.addWidget(self.frame_btn, 1)

        self.lock_box = QCheckBox("锁定尺寸")
        self.lock_box.setChecked(True)       # 默认锁定，取消勾选即可自由拉伸
        self.lock_box.setToolTip("默认锁定，只能移动位置；\n取消勾选后可以拖动右下角调整大小")
        self.lock_box.toggled.connect(self._on_lock)
        r1.addWidget(self.lock_box)
        root.addLayout(r1)

        self.region_label = QLabel("整屏")
        self.region_label.setObjectName("dim")
        root.addWidget(self.region_label)

        root.addWidget(_sep())

        # ---------------- 输出
        root.addWidget(self._section("输出"))
        grid = QGridLayout()
        grid.setHorizontalSpacing(10)
        grid.setVerticalSpacing(8)

        grid.addWidget(_dim("帧率"), 0, 0)
        self.fps_box = QSpinBox()
        self.fps_box.setRange(1, 60)
        self.fps_box.setValue(int(ctrl.fps))
        self.fps_box.setSuffix(" fps")
        grid.addWidget(self.fps_box, 0, 1)

        grid.addWidget(_dim("输出尺寸"), 1, 0)
        self.size_box = QComboBox()
        for label, w, h in (
            ("1280 × 720", 1280, 720),
            ("960 × 540", 960, 540),
            ("640 × 480", 640, 480),
            ("1920 × 1080", 1920, 1080),
        ):
            self.size_box.addItem(label, (w, h))
        grid.addWidget(self.size_box, 1, 1)

        grid.addWidget(_dim("无变化超时"), 2, 0)
        self.idle_box = QSpinBox()
        self.idle_box.setRange(0, 3600)
        self.idle_box.setValue(60)
        self.idle_box.setSuffix(" 秒")
        self.idle_box.setToolTip("画面这么久没有变化就自动停止推流，\n让手机相机恢复正常。0 = 不超时")
        grid.addWidget(self.idle_box, 2, 1)

        # 「手机端恢复延迟」不再显示在界面上（它是手机侧属性，
        # 用户在 PC 上调不了）。保留控件供停止后的倒计时使用。
        self.stale_box = QSpinBox()
        self.stale_box.setRange(1, 60)
        self.stale_box.setValue(5)
        self.stale_box.setVisible(False)
        root.addLayout(grid)

        root.addWidget(_sep())

        # ---------------- 网络
        root.addWidget(self._section("手机地址"))
        nrow = QHBoxLayout()
        nrow.setSpacing(8)
        self.ip_box = QComboBox()
        self.ip_box.setEditable(True)          # 允许手动输入手机 IP
        self.ip_box.setToolTip("手机的 IP")
        # 这里要填的是**手机**地址，预填本机 IP 会把人误导（看到自己的地址
        # 以为是手机的）。默认留空，用占位文字说明该填什么。
        self.ip_box.addItem("")
        self.ip_box.setEditText("")
        self.ip_box.lineEdit().setPlaceholderText("手机的 IP，例如 100.82.249.55")
        nrow.addWidget(self.ip_box, 1)

        # 端口紧挨着 IP，固定 8400 且置灰——它不是一个可调参数，
        # 只是告诉用户「会连到哪个端口」，所以跟地址放在一起。
        self.port_box = QSpinBox()
        self.port_box.setRange(1, 65535)
        self.port_box.setValue(ctrl.phone_port)
        self.port_box.setFixedWidth(78)
        self.port_box.setEnabled(False)
        self.port_box.setToolTip("固定端口，不可修改")
        nrow.addWidget(self.port_box)

        self.refresh_ip_btn = QPushButton("刷新")
        self.refresh_ip_btn.setFixedWidth(56)
        self.refresh_ip_btn.setCursor(CURSOR_POINTING)
        self.refresh_ip_btn.clicked.connect(self._refresh_ips)
        nrow.addWidget(self.refresh_ip_btn)
        root.addLayout(nrow)

        srow2 = QHBoxLayout()
        srow2.setSpacing(8)
        self.scan_btn = QPushButton("扫描手机")
        self.scan_btn.setCursor(CURSOR_POINTING)
        self.scan_btn.setToolTip("UDP 广播发现 VCam 手机；没应答再扫 5555")
        self.scan_btn.clicked.connect(self._scan_phone)
        srow2.addWidget(self.scan_btn, 1)
        root.addLayout(srow2)

        self.scan_label = QLabel("")
        self.scan_label.setObjectName("dim")
        self.scan_label.setWordWrap(True)
        root.addWidget(self.scan_label)

        root.addWidget(_sep())

        # ---------------- 附加信息
        # 三个装饰项默认全部关闭。标题不再带括号说明，避免界面啰嗦。
        root.addWidget(self._section("附加信息"))
        orow = QHBoxLayout()
        orow.setSpacing(14)
        self.clock_box = QCheckBox("时钟")
        self.clock_box.setChecked(False)
        self.clock_box.toggled.connect(self._on_overlay)
        orow.addWidget(self.clock_box)

        self.beat_box = QCheckBox("心跳条")
        self.beat_box.setChecked(False)
        self.beat_box.toggled.connect(self._on_overlay)
        orow.addWidget(self.beat_box)
        orow.addStretch(1)
        root.addLayout(orow)

        trow = QHBoxLayout()
        trow.setSpacing(8)
        self.text_box = QLineEdit()
        self.text_box.setPlaceholderText("二维码旁边的自定义文字，留空则不显示")
        self.text_box.textChanged.connect(self._on_overlay)
        trow.addWidget(self.text_box, 1)
        root.addLayout(trow)

        root.addWidget(_sep())

        # ---------------- 运行数据
        self.info = QLabel("—")
        self.info.setObjectName("dim")
        self.info.setWordWrap(True)
        root.addWidget(self.info)

        # 原「手机端要填的地址」提示框已移除：方向反转后手机侧不需要
        # 配置任何地址，这块内容只会误导。保留 hidden 控件避免刷新逻辑报错。
        self.hint = QLabel("")
        self.hint.setVisible(False)

        # ---------------- 按钮
        btns = QHBoxLayout()
        btns.setSpacing(8)
        self.toggle_btn = QPushButton("启动推流")
        self.toggle_btn.setObjectName("primary")
        self.toggle_btn.setCursor(CURSOR_POINTING)
        self.toggle_btn.clicked.connect(self._on_toggle)
        btns.addWidget(self.toggle_btn, 2)

        self.strip_btn = QPushButton("切换长条")
        self.strip_btn.setCursor(CURSOR_POINTING)
        self.strip_btn.clicked.connect(self.switchToStrip.emit)
        # 长条界面暂时停用（先把控制台做稳）
        self.strip_btn.setEnabled(False)
        self.strip_btn.setToolTip("长条界面暂停使用")
        btns.addWidget(self.strip_btn, 1)
        root.addLayout(btns)

        # 停止推流后的「手机端恢复倒计时」
        self._restore_left = 0
        self._was_running = False
        self._restore_timer = QTimer(self)
        self._restore_timer.setInterval(1000)
        self._restore_timer.timeout.connect(self._tick_restore)

        ctrl.stateChanged.connect(self.refresh)
        self.refresh()

    # ---------------- 小工具
    def _section(self, text):
        lb = QLabel(text)
        lb.setObjectName("dim")
        return lb

    def _apply_topmost(self, on):
        self.setWindowFlag(FLAG_STAY_ON_TOP, bool(on))
        self.show()

    # ---------------- 取景框
    def _toggle_frame(self):
        if self.frame.isVisible():
            self.frame.hide()
            self.frame_btn.setText("显示取景框")
            self.ctrl.set_region(None)
            self.region_label.setText("整屏")
            # 取景框关掉 = 不再有取景区域 = 没有可推的内容
            # 自动停推流，让手机相机立刻回到原生状态
            if self.ctrl.running:
                self.ctrl.stop()
                self._start_restore_countdown()
        else:
            self.frame.show()
            self.frame.raise_()
            self.frame_btn.setText("隐藏取景框")
            self._on_frame_geometry(self.frame.region())

    def _on_lock(self, locked):
        self.frame.set_locked(locked)

    def _on_frame_geometry(self, rect):
        x, y, w, h = rect
        # mss 抓的是物理像素，而 Qt 在高缩放下给的是逻辑坐标。
        # 不换算的话，150% 缩放下 1 个逻辑像素 = 1.5 个物理像素，
        # 取景区和实际截到的区域就会错位（框大了截得少、框小了截得多）。
        ratio = 1.0
        try:
            scr = self.screen() or QApplication.primaryScreen()
            ratio = float(scr.devicePixelRatio() or 1.0)
        except Exception:
            pass
        if ratio != 1.0:
            x, y = int(round(x * ratio)), int(round(y * ratio))
            w, h = int(round(w * ratio)), int(round(h * ratio))
        self.ctrl.set_region((x, y, w, h))
        self.region_label.setText("取景区 %d, %d  ·  %d × %d" % (x, y, w, h))

    # ---------------- 网络
    def _refresh_ips(self):
        """把本机地址放进下拉供参考，但**不覆盖**已填的手机地址。"""
        cur = self.ip_box.currentText()
        self.ip_box.clear()
        self.ip_box.addItem("")
        for ip in netutil.list_local_ips():
            self.ip_box.addItem(ip)
        self.ip_box.setEditText(cur or "")

    def _scan_phone(self):
        base = self.ip_box.currentText().strip()
        if base.count(".") != 3:
            # 没填就用本机网段推一个
            ips = netutil.list_local_ips()
            base = ips[0] if ips else ""
            if base.count(".") != 3:
                self.scan_label.setText("无法确定网段，请手动填手机 IP")
                return
        self.scan_btn.setEnabled(False)
        self.scan_label.setText("正在发现手机 …")

        def scan_done(results):
            # 回调在子线程里，交回主线程更新界面
            QTimer.singleShot(0, lambda: self._scan_done(results))

        def discovered(found):
            if found:
                QTimer.singleShot(0, lambda: self._discovery_done(found))
            else:
                # 旧版手机模块没有 UDP 应答：退回端口扫描（本机所有网段都试）
                bases = netutil.candidate_scan_ips([base])
                QTimer.singleShot(0, lambda: self.scan_label.setText(
                    "广播未应答，正在扫描本机网段 …"))
                netutil.scan_subnets_async(bases, scan_done)

        netutil.discover_vcam_async([base], discovered)

    def _discovery_done(self, found):
        self.scan_btn.setEnabled(True)
        ip, vport, ms = found[0]
        self.ip_box.setEditText(ip)
        lines = ["发现 %d 台：" % len(found)]
        for hip, hport, hms in found[:6]:
            lines.append("  %s  (VCam %d, %d ms)" % (hip, hport, hms))
        self.scan_label.setText("\n".join(lines))

    def _scan_done(self, results):
        self.scan_btn.setEnabled(True)
        if not results:
            self.scan_label.setText("没找到开 5555 的设备")
            return
        self.ip_box.setEditText(results[0][0])
        lines = ["找到 %d 台：" % len(results)]
        for ip, ms in results[:6]:
            lines.append("  %s  (%d ms)" % (ip, ms))
        self.scan_label.setText("\n".join(lines))

    # ---------------- 叠加
    def _on_overlay(self):
        """附加信息控件已从界面移除（默认全关）。

        保留这个方法是因为 controller.set_overlay 仍然可用；
        将来若恢复界面控件，这里会自动生效。
        """
        clock = getattr(self, "clock_box", None)
        beat = getattr(self, "beat_box", None)
        text = getattr(self, "text_box", None)
        self.ctrl.set_overlay(
            clock=bool(clock and clock.isChecked()),
            heartbeat=bool(beat and beat.isChecked()),
            text=(text.text().strip() if text is not None else ""),
        )

    # ---------------- 启停
    def _on_toggle(self):
        if self.ctrl.running:
            self.ctrl.stop()
            self._start_restore_countdown()
            return
        w, h = self.size_box.currentData()
        host = self.ip_box.currentText().strip()
        # 记进下拉，下次直接选
        if host and self.ip_box.findText(host) < 0:
            self.ip_box.addItem(host)
        ok = self.ctrl.start(
            phone_host=host,
            port=self.port_box.value(),
            fps=self.fps_box.value(),
            max_w=w, max_h=h,
            monitor=0,
            idle_timeout=self.idle_box.value(),
        )
        if not ok and self.ctrl.last_error:
            self.info.setText("启动失败：" + self.ctrl.last_error)

    # ---------------- 手机端恢复倒计时
    def _start_restore_countdown(self):
        """推流已停：手机端要等 shared frame 文件过期才恢复真实画面。

        这个秒数由手机端属性 persist.vcam.stale 决定（默认 5 秒）。
        这里只是给个可视化的倒计时，让用户知道还要等多久。
        """
        self._restore_left = self.stale_box.value()
        if self._restore_left <= 0:
            return
        self._restore_timer.start()
        self._tick_restore()

    def _tick_restore(self):
        if self._restore_left <= 0:
            self._restore_timer.stop()
            return
        self.info.setText("推流已停止，手机端 %d 秒后恢复真实画面" % self._restore_left)
        self._restore_left -= 1
        if self._restore_left < 0:
            self._restore_timer.stop()
            self.info.setText("手机端已恢复真实相机")

    # ---------------- 刷新
    def refresh(self):
        # 检测「运行 → 停止」的跳变：无论是手动停还是超时自动停，
        # 都启动手机端恢复倒计时（自动停的情况用户没点按钮，更需要提示）
        now_running = self.ctrl.running
        if self._was_running and not now_running:
            if not self._restore_timer.isActive():
                QTimer.singleShot(0, self._start_restore_countdown)
        self._was_running = now_running

        key, text = self.ctrl.health()
        self.dot.set_color(key)
        self.status_label.setText(text)

        if self.ctrl.running:
            self.toggle_btn.setText("停止推流")
            self.toggle_btn.setObjectName("danger")
        else:
            self.toggle_btn.setText("启动推流")
            self.toggle_btn.setObjectName("primary")
        self.toggle_btn.style().unpolish(self.toggle_btn)
        self.toggle_btn.style().polish(self.toggle_btn)

        for w in (self.fps_box, self.size_box, self.idle_box):
            w.setEnabled(not self.ctrl.running)

        st = self.ctrl.status()
        if self.ctrl.running:
            size = st.get("size") or [0, 0]
            idle = st.get("idle_sec", 0)
            self.info.setText(
                "电脑 → 手机 {h} 已连接\n"
                "输出 {w}×{hh}    已发送 {frames} 帧    运行 {up:.0f} 秒".format(
                    h=self.ctrl.phone_hint(),
                    w=size[0], hh=size[1], frames=st.get("frames", 0),
                    up=st.get("uptime_sec", 0)))
        else:
            if st.get("auto_stopped"):
                self.info.setText("已自动停止：" +
                                  (self.ctrl.last_error or "画面长时间无变化"))
            else:
                self.info.setText("—")
            if self._restore_timer.isActive():
                pass      # 倒计时正在跑，保留它的文案
            elif not st.get("auto_stopped"):
                self.info.setText("未启动")

    def closeEvent(self, ev):
        self.frame.close()
        QWidget.closeEvent(self, ev)
