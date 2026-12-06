# -*- coding: utf-8 -*-
"""VCam 控制台入口。

两套窗口共用一个 Controller：
  - 矩形控制台（普通系统窗口）：完整参数
  - 竖向长条（无边框置顶可拖动）：状态图标 + 悬停浮层

运行：
    python main.py            # 从矩形控制台启动
    python main.py --strip    # 直接以长条模式启动
    python main.py --port 8040
"""

from __future__ import annotations

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from qtcompat import QApplication, QTimer, BINDING

import theme
from controller import Controller
from ui_panel import PanelWindow
from ui_strip import StripWindow


class App(object):
    """管理两套窗口的显示与切换。"""

    def __init__(self, argv):
        self.app = QApplication(argv)
        self.app.setApplicationName("VCam 控制台")
        self.app.setStyleSheet(theme.PANEL_QSS)

        self.ctrl = Controller()
        self.panel = PanelWindow(self.ctrl)
        self.strip = StripWindow(self.ctrl)

        self.panel.switchToStrip.connect(self.show_strip)
        self.strip.switchToPanel.connect(self.show_panel)

        # 关掉任一窗口就整体退出（避免只剩一个孤零零的长条）
        self.panel.destroyed.connect(self._quit)
        self.strip.destroyed.connect(self._quit)

    def _quit(self, *_):
        QTimer.singleShot(0, self.app.quit)

    def show_panel(self):
        self.strip.popup.hide()
        self.strip.hide()
        self.panel.show()
        self.panel.raise_()
        self.panel.activateWindow()

    def show_strip(self):
        self.panel.hide()
        self.strip.show()
        self.strip.raise_()
        # 贴到屏幕右侧，避免挡住中间内容
        screen = self.app.primaryScreen().availableGeometry()
        self.strip.move(screen.right() - self.strip.width() - 24,
                        screen.top() + 140)

    def run(self, start_strip=False, autostart=None):
        if start_strip:
            self.show_strip()
        else:
            self.show_panel()
        if autostart:
            self.ctrl.start(**autostart)
        return self.app.exec_()


def main():
    ap = argparse.ArgumentParser(description="VCam 控制台")
    ap.add_argument("--strip", action="store_true", help="直接以竖向长条模式启动")
    ap.add_argument("--port", type=int, default=8040)
    ap.add_argument("--fps", type=int, default=15)
    ap.add_argument("--autostart", action="store_true", help="启动后立刻开始推流")
    args = ap.parse_args()

    autostart = None
    if args.autostart:
        autostart = {"port": args.port, "fps": args.fps,
                     "max_w": 1280, "max_h": 720, "monitor": 0}

    gui = App(sys.argv[:1])
    if args.port != 8040:
        gui.ctrl.port = args.port
    if args.fps != 15:
        gui.ctrl.fps = float(args.fps)

    print("Qt 绑定：%s" % BINDING)
    code = gui.run(start_strip=args.strip, autostart=autostart)
    gui.ctrl.stop()
    return code


if __name__ == "__main__":
    sys.exit(main())
