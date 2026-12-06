# -*- coding: utf-8 -*-
"""在 Windows 上把控制台打包成单文件 EXE。

用法（Windows）：
    pip install pyinstaller PySide2==5.15.2.1 numpy mss
    python build_exe.py

产物：dist/VCamConsole.exe
"""

import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
NAME = "VCamConsole"


def main():
    args = [
        sys.executable, "-m", "PyInstaller",
        "--noconfirm", "--clean", "--onefile", "--windowed",
        "--name", NAME,
        "--paths", HERE,
        # mss / PIL 之类的隐藏导入
        "--hidden-import", "mss",
        "--hidden-import", "numpy",
        "--hidden-import", "PySide2.QtCore",
        "--hidden-import", "PySide2.QtGui",
        "--hidden-import", "PySide2.QtWidgets",
        os.path.join(HERE, "main.py"),
    ]
    print("running:", " ".join(args))
    raise SystemExit(subprocess.call(args, cwd=HERE))


if __name__ == "__main__":
    main()
