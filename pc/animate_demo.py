# -*- coding: utf-8 -*-
"""
动态画面演示源。

用途：验证「动态内容」也能正常经过整条链路——
一个彩色方块从左上角移动到二维码上，二维码始终居中。

协议与正式代码完全一致（16 字节头 + I420），手机端不需要任何改动。

    python animate_demo.py --port 8040 --qr pc/qr/proof_qr.png
"""

from __future__ import annotations

import argparse
import math
import struct
import threading
import time
from http.server import BaseHTTPRequestHandler
from socketserver import ThreadingMixIn
from http.server import HTTPServer

import cv2
import numpy as np

W, H = 640, 480
FMT_I420 = 1


# ---------------------------------------------------------------- 画面生成
class AnimatedSource(object):
    """两种模式：

    move  方块从左上角移向二维码中心（验证画面动态更新）
    pan   二维码本身从屏幕边缘缓慢平移进来（验证扫码引擎对运动的容忍度）
    """

    def __init__(self, qr_path, w=W, h=H, mode="move", edge="right", speed=0.18,
                 pause=1.0, exit_speed=None):
        self.w, self.h = w, h
        self.t0 = time.time()
        self.frames = 0
        self.mode = mode
        self.edge = edge          # pan 模式：从哪条边进来
        self.speed = speed        # 进入阶段：每秒移动画面宽度的比例
        self.exit_speed = exit_speed if exit_speed else speed * 2.5
        self.pause = pause        # 停在中心的秒数

        qr = cv2.imread(qr_path, cv2.IMREAD_GRAYSCALE)
        if qr is None:
            raise SystemExit("读不到二维码图片：%s" % qr_path)
        # 等比缩放到画面高度的 62%
        side = int(h * 0.62)
        self.qr = cv2.resize(qr, (side, side), interpolation=cv2.INTER_NEAREST)
        self.qr_x = (w - side) // 2
        self.qr_y = (h - side) // 2

    def _pan_offset(self, t):
        """pan 模式：返回二维码当前的 (dx, dy) 偏移（像素）。

        轨迹：从屏幕外缓慢移入 → 停在中心 → 停 1 秒 → 原路移出 → 循环。
        """
        qs = self.qr.shape[0]
        span = qs + self.w          # 完全从一侧外到另一侧外的总行程
        pause = self.pause

        move_time = span / (self.w * self.speed)          # 进入耗时
        exit_time = span / (self.w * self.exit_speed)     # 退出耗时（更快）
        cycle = move_time + exit_time + pause             # 进 + 停 + 出
        p = t % cycle

        if p < move_time:
            # 进入：从边缘外侧移动到中心
            k = p / move_time
            k = 0.5 - 0.5 * math.cos(k * math.pi)    # 缓入缓出
            dist = (1.0 - k) * (self.w // 2 + qs // 2)
        elif p < move_time + pause:
            dist = 0.0                                # 停在中心
        else:
            k = (p - move_time - pause) / exit_time
            k = 0.5 - 0.5 * math.cos(k * math.pi)
            dist = k * (self.w // 2 + qs // 2)        # 移出

        if self.edge == "right":
            return (int(dist), 0)
        if self.edge == "left":
            return (int(-dist), 0)
        if self.edge == "bottom":
            return (0, int(dist))
        return (0, int(-dist))                        # top

    def render(self):
        """返回一帧 RGB。"""
        t = time.time() - self.t0

        # 深色背景
        img = np.full((self.h, self.w, 3), 26, dtype=np.uint8)

        if self.mode == "pan":
            return self._render_pan(img, t)

        # 二维码
        qs = self.qr.shape[0]
        img[self.qr_y:self.qr_y + qs, self.qr_x:self.qr_x + qs] = \
            cv2.cvtColor(self.qr, cv2.COLOR_GRAY2BGR)

        # 移动的方块：走一条「左上 → 二维码中心」的直线，来回往返
        period = 2.4
        p = (t % period) / period
        p = p * 2 if p < 0.5 else (1 - p) * 2      # 0→1→0
        p = 0.5 - 0.5 * math.cos(p * math.pi)      # 缓入缓出

        start = (40, 40)
        end = (self.qr_x + qs // 2, self.qr_y + qs // 2)
        cx = int(start[0] + (end[0] - start[0]) * p)
        cy = int(start[1] + (end[1] - start[1]) * p)

        size = 54
        x0, y0 = cx - size // 2, cy - size // 2
        x1, y1 = x0 + size, y0 + size
        cv2.rectangle(img, (x0, y0), (x1, y1), (243, 157, 61), -1)
        # 方块中心的小白点，便于肉眼判断移动方向
        cv2.circle(img, (cx, cy), 6, (255, 255, 255), -1)

        # 轨迹线
        cv2.line(img, start, (cx, cy), (80, 90, 110), 1)

        # 左上角进度文字（BGR）
        cv2.putText(img, "%.2fs" % t, (12, self.h - 14),
                    cv2.FONT_HERSHEY_SIMPLEX, 0.6, (200, 210, 225), 1, cv2.LINE_AA)

        self.frames += 1
        return img

    def _render_pan(self, img, t):
        """二维码整体平移，可能有一部分在画面外（要裁掉）。"""
        qs = self.qr.shape[0]
        dx, dy = self._pan_offset(t)

        cx = self.w // 2 + dx
        cy = self.h // 2 + dy
        x0 = cx - qs // 2
        y0 = cy - qs // 2

        # 目标区域与画面求交，超出部分裁掉
        sx0, sy0 = max(0, x0), max(0, y0)
        sx1, sy1 = min(self.w, x0 + qs), min(self.h, y0 + qs)
        if sx1 > sx0 and sy1 > sy0:
            img[sy0:sy1, sx0:sx1] = cv2.cvtColor(
                self.qr[sy0 - y0:sy1 - y0, sx0 - x0:sx1 - x0],
                cv2.COLOR_GRAY2BGR)

        cv2.putText(img, "%.1fs" % t, (12, self.h - 14),
                    cv2.FONT_HERSHEY_SIMPLEX, 0.6, (200, 210, 225), 1, cv2.LINE_AA)
        self.frames += 1
        return img

    def i420(self):
        rgb = self.render()
        h, w = rgb.shape[0], rgb.shape[1]

        b = rgb[:, :, 0].astype(np.float32)
        g = rgb[:, :, 1].astype(np.float32)
        r = rgb[:, :, 2].astype(np.float32)
        y = 16.0 + 0.256788 * r + 0.504129 * g + 0.097906 * b
        y = np.clip(y, 0, 255).astype(np.uint8)

        r2 = r.reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3))
        g2 = g.reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3))
        b2 = b.reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3))
        u = 128.0 - 0.148223 * r2 - 0.290993 * g2 + 0.439216 * b2
        v = 128.0 + 0.439216 * r2 - 0.367788 * g2 - 0.071427 * b2
        u = np.clip(u, 0, 255).astype(np.uint8)
        v = np.clip(v, 0, 255).astype(np.uint8)

        header = b"VCAM" + struct.pack("<III", w, h, FMT_I420)
        return header + y.tobytes() + u.tobytes() + v.tobytes()


# ---------------------------------------------------------------- HTTP
class _Srv(ThreadingMixIn, HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def make_handler(src, fps, state):
    class H(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *a):
            pass

        def do_GET(self):
            path = self.path.split("?")[0].rstrip("/") or "/"
            if path == "/status":
                import json
                body = json.dumps({"running": True, "size": [src.w, src.h],
                                   "frames": src.frames, "fps": fps}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            if path == "/frame.yuv":
                p = src.i420()
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(p)))
                self.end_headers()
                self.wfile.write(p)
                return
            if path == "/stream.yuv":
                state["clients"] += 1
                try:
                    self.send_response(200)
                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Connection", "keep-alive")
                    self.end_headers()
                    interval = 1.0 / max(1.0, fps)
                    nxt = time.time()
                    while state["running"]:
                        self.wfile.write(src.i420())
                        self.wfile.flush()
                        nxt += interval
                        d = nxt - time.time()
                        if d > 0:
                            time.sleep(d)
                        else:
                            nxt = time.time()
                except (BrokenPipeError, ConnectionResetError):
                    pass
                finally:
                    state["clients"] -= 1
                return
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()

    return H


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8040)
    ap.add_argument("--fps", type=float, default=20)
    ap.add_argument("--qr", default="pc/qr/proof_qr.png")
    ap.add_argument("--mode", choices=["move", "pan"], default="move")
    ap.add_argument("--edge", choices=["left", "right", "top", "bottom"], default="right")
    ap.add_argument("--speed", type=float, default=0.18,
                    help="pan 模式进入阶段每秒移动画面宽度的比例")
    ap.add_argument("--pause", type=float, default=1.0,
                    help="pan 模式在画面中心停留的秒数")
    ap.add_argument("--exit-speed", type=float, default=None,
                    help="退出阶段的移动速度（默认是进入的 2.5 倍）")
    args = ap.parse_args()

    src = AnimatedSource(args.qr, mode=args.mode, edge=args.edge,
                         speed=args.speed, pause=args.pause, exit_speed=args.exit_speed)
    state = {"running": True, "clients": 0}
    srv = _Srv(("0.0.0.0", args.port), make_handler(src, args.fps, state))
    threading.Thread(target=srv.serve_forever, daemon=True).start()

    print("动态演示源已启动 http://0.0.0.0:%d  %dx%d  %.0f fps  mode=%s"
          % (args.port, src.w, src.h, args.fps, args.mode))
    if args.mode == "pan":
        print("  二维码从 %s 边缘缓慢平移进来，停 1 秒后原路移出" % args.edge)
    else:
        print("  方块从左上角移向二维码中心，往返循环")
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        state["running"] = False
        srv.shutdown()
        print("\n已停止")


if __name__ == "__main__":
    main()
