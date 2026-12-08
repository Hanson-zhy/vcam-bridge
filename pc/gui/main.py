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
        # 必须在 QApplication 之前设置：让 Qt 按逻辑坐标布局，
        # 屏幕缩放（125%/150%）下界面不会变小，同时我们自己负责把
        # 取景区坐标乘回物理像素再交给 mss —— 否则截到的区域会错位。
        try:
            from qtcompat import Qt
            QApplication.setAttribute(Qt.AA_EnableHighDpiScaling, True)
            QApplication.setAttribute(Qt.AA_UseHighDpiPixmaps, True)
        except Exception:
            pass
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


def _install_crash_log():
    """把未捕获异常写进临时目录的日志，并弹窗提示。

    打包成无控制台的 EXE 之后，否则崩溃时什么都看不到。
    """
    import traceback

    def hook(exc_type, exc_val, exc_tb):
        text = "".join(traceback.format_exception(exc_type, exc_val, exc_tb))
        try:
            import tempfile
            path = os.path.join(tempfile.gettempdir(), "vcam_console_error.log")
            with open(path, "w", encoding="utf-8") as f:
                f.write(text)
        except Exception:
            path = "(无法写入日志)"
        try:
            from qtcompat import QMessageBox
            QMessageBox.critical(None, "VCam 控制台出错",
                                 "程序遇到错误：\n\n%s\n\n详情见：\n%s"
                                 % (exc_val, path))
        except Exception:
            pass

    sys.excepthook = hook


def main():
    _install_crash_log()
    ap = argparse.ArgumentParser(description="VCam 控制台")
    ap.add_argument("--strip", action="store_true", help="直接以竖向长条模式启动")
    ap.add_argument("--phone", default="", help="手机 IP（电脑会主动连过去）")
    ap.add_argument("--fps", type=int, default=15)
    ap.add_argument("--autostart", action="store_true", help="启动后立刻开始推流")
    args = ap.parse_args()

    gui = App(sys.argv[:1])
    if args.phone:
        gui.ctrl.phone_host = args.phone
        gui.panel.ip_box.setEditText(args.phone)
    if args.fps != 15:
        gui.ctrl.fps = float(args.fps)
        gui.panel.fps_box.setValue(args.fps)

    autostart = None
    if args.autostart and args.phone:
        autostart = {"phone_host": args.phone, "fps": args.fps,
                     "max_w": 1280, "max_h": 720, "monitor": 0}

    print("Qt 绑定：%s" % BINDING)
    code = gui.run(start_strip=args.strip, autostart=autostart)
    gui.ctrl.stop()
    return code


if __name__ == "__main__":
    sys.exit(main())
