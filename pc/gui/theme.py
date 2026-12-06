# -*- coding: utf-8 -*-
"""配色与样式。深色，和 Strip 模式贴合。"""

BG        = "#1c1f26"
BG_SOFT   = "#242833"
BG_HOVER  = "#2f3542"
BORDER    = "#343a46"
FG        = "#e6e9ef"
FG_DIM    = "#8b93a3"
ACCENT    = "#3d9df3"
OK        = "#3ddc84"
WARN      = "#ffb340"
ERR       = "#ff5f56"
IDLE      = "#5a6172"

PANEL_QSS = """
QWidget {{
    background: {bg};
    color: {fg};
    font-family: "Microsoft YaHei UI", "Microsoft YaHei", "PingFang SC", sans-serif;
    font-size: 12px;
}}
QLabel {{ background: transparent; }}
QLabel#title {{ font-size: 14px; font-weight: 600; }}
QLabel#dim {{ color: {dim}; }}
QLabel#value {{ font-weight: 600; }}
QPushButton {{
    background: {soft};
    border: 1px solid {border};
    border-radius: 6px;
    padding: 7px 14px;
    color: {fg};
}}
QPushButton:hover {{ background: {hover}; }}
QPushButton:disabled {{ color: {dim}; border-color: {border}; }}
QPushButton#primary {{
    background: {accent};
    border-color: {accent};
    color: #ffffff;
    font-weight: 600;
}}
QPushButton#primary:hover {{ background: #54abf7; }}
QPushButton#danger {{
    background: {err};
    border-color: {err};
    color: #ffffff;
    font-weight: 600;
}}
QSpinBox, QComboBox, QLineEdit {{
    background: {soft};
    border: 1px solid {border};
    border-radius: 5px;
    padding: 5px 8px;
    color: {fg};
    selection-background-color: {accent};
}}
QSpinBox::up-button, QSpinBox::down-button {{ width: 14px; }}
QFrame#sep {{ background: {border}; max-height: 1px; }}
QToolTip {{
    background: {bg};
    color: {fg};
    border: 1px solid {border};
    padding: 4px;
}}
""".format(bg=BG, soft=BG_SOFT, hover=BG_HOVER, border=BORDER, fg=FG,
           dim=FG_DIM, accent=ACCENT, err=ERR)
