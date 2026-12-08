# -*- coding: utf-8 -*-
"""让本程序自己的窗口不出现在屏幕截取结果里。

不做这件事的后果：取景框的蓝边框、标题条、以及「已发送 N 帧」那张状态卡片，
会连同桌面一起被 mss 截下来推给手机 —— 手机画面上直接能看见我们自己的 UI。

Windows 10 2004 及以上支持 WDA_EXCLUDEFROMCAPTURE（0x11）：
被标记的窗口对截屏 API 表现为「不存在」，但用户自己看是正常的。
更老的系统退回 WDA_MONITOR（0x01）：截屏里显示为黑色，用户视角仍正常。

非 Windows 平台直接跳过。
"""

from __future__ import annotations
import sys

WDA_NONE = 0x00
WDA_MONITOR = 0x01
WDA_EXCLUDEFROMCAPTURE = 0x11


def exclude_from_capture(widget):
    """把 Qt 窗口标记为「不参与截屏」。成功返回 True。"""
    if sys.platform != "win32":
        return False
    try:
        import ctypes
        hwnd = int(widget.winId())
        user32 = ctypes.windll.user32
        if user32.SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE):
            return True
        # 老系统退回黑屏遮挡
        return bool(user32.SetWindowDisplayAffinity(hwnd, WDA_MONITOR))
    except Exception:
        return False
