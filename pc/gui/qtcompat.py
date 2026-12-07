# -*- coding: utf-8 -*-
"""
Qt 绑定兼容层。

为什么需要：Windows 7 最高只能装 Python 3.8，而 Qt6（PySide6/PyQt6）
最低要求 Windows 10 1809。要同时支持 Win7–11，只能用 Qt5：

    PySide2 5.15.x   （LGPL，推荐）
    PyQt5   5.15.x   （GPL/商业）

这两个绑定的 API 几乎一致，差异只在枚举访问的写法（PySide2 是作用域内
枚举，PyQt5 允许裸枚举）。这里统一收敛，上层代码只 import 本模块。
"""

BINDING = None

try:
    from PySide2.QtCore import Qt, QTimer, QPoint, QSize, QRect, Signal, QObject
    from PySide2.QtGui import QColor, QIcon, QPainter, QPixmap, QCursor, QFont, QRegion
    from PySide2.QtWidgets import (
        QApplication, QWidget, QLabel, QPushButton, QVBoxLayout, QHBoxLayout,
        QGridLayout, QCheckBox, QSpinBox, QComboBox, QLineEdit, QToolTip,
        QFrame, QSizePolicy, QSpacerItem, QMessageBox, QGraphicsDropShadowEffect,
    )
    BINDING = "PySide2"
except ImportError:
    try:
        from PyQt5.QtCore import Qt, QTimer, QPoint, QSize, QRect, pyqtSignal as Signal, QObject
        from PyQt5.QtGui import QColor, QIcon, QPainter, QPixmap, QCursor, QFont, QRegion
        from PyQt5.QtWidgets import (
            QApplication, QWidget, QLabel, QPushButton, QVBoxLayout, QHBoxLayout,
            QGridLayout, QCheckBox, QSpinBox, QComboBox, QLineEdit, QToolTip,
            QFrame, QSizePolicy, QSpacerItem, QMessageBox, QGraphicsDropShadowEffect,
        )
        BINDING = "PyQt5"
    except ImportError:
        raise SystemExit(
            "未找到 Qt5 绑定。Windows 7 请用 Python 3.8 并安装：\n"
            "    pip install PySide2==5.15.2.1\n"
            "Windows 10/11 也可以装 PyQt5：\n"
            "    pip install PyQt5==5.15.11"
        )


# ---------------------------------------------------------------- 枚举兼容
def _enum(scope_obj, name, fallback_name=None):
    """取枚举值，兼容 PySide2 的 Qt.Foo.Bar 与 PyQt5 的 Qt.Bar。"""
    if hasattr(scope_obj, name):
        return getattr(scope_obj, name)
    if fallback_name and hasattr(scope_obj, fallback_name):
        return getattr(scope_obj, fallback_name)
    raise AttributeError(name)


# 窗口标志
FLAG_FRAMELESS = _enum(Qt, "FramelessWindowHint", "FramelessWindowHint")
FLAG_STAY_ON_TOP = _enum(Qt, "WindowStaysOnTopHint", "WindowStaysOnTopHint")
FLAG_TOOL = _enum(Qt, "Tool", "Tool")

ALIGN_CENTER = _enum(Qt, "AlignCenter", "AlignCenter")
ALIGN_LEFT = _enum(Qt, "AlignLeft", "AlignLeft")
ALIGN_VCENTER = _enum(Qt, "AlignVCenter", "AlignVCenter")

LEFT_BUTTON = _enum(Qt, "LeftButton", "LeftButton")

CURSOR_SIZE_ALL = _enum(Qt, "SizeAllCursor", "SizeAllCursor")
CURSOR_ARROW = _enum(Qt, "ArrowCursor", "ArrowCursor")
CURSOR_POINTING = _enum(Qt, "PointingHandCursor", "PointingHandCursor")
