# -*- coding: utf-8 -*-
"""在 Windows 上把控制台打包成单文件 EXE。

用法（Windows）：
    pip install pyinstaller PySide2==5.15.2.1 numpy mss Pillow
    python build_exe.py

产物：dist/VCamConsole.exe
"""

import argparse
import os
import platform
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_NAME = "VCamConsole"


def default_arch():
    """按当前解释器的位数给出架构后缀。"""
    return "x86_64" if platform.architecture()[0] == "64bit" else "x86"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--name", default=None,
                    help="输出文件名（不含 .exe），默认 VCamConsole-<架构>")
    a = ap.parse_args()
    NAME = a.name or "%s-%s" % (DEFAULT_NAME, default_arch())
    print("platform:", platform.architecture()[0], "-> name:", NAME)

    args = [
        sys.executable, "-m", "PyInstaller",
        "--noconfirm", "--clean", "--onefile", "--windowed",
        "--name", NAME,
        "--paths", HERE,
        # mss / PIL 之类的隐藏导入
        "--hidden-import", "mss",
        "--hidden-import", "numpy",
        # 叠加信息（时钟/心跳条/文字）依赖 Pillow；漏了它会静默不画
        "--hidden-import", "PIL",
        "--hidden-import", "PIL.Image",
        "--hidden-import", "PIL.ImageDraw",
        "--hidden-import", "PIL.ImageFont",
        "--hidden-import", "PySide2.QtCore",
        "--hidden-import", "PySide2.QtGui",
        "--hidden-import", "PySide2.QtWidgets",
        os.path.join(HERE, "main.py"),
    ]
    print("running:", " ".join(args))
    raise SystemExit(subprocess.call(args, cwd=HERE))


if __name__ == "__main__":
    main()
