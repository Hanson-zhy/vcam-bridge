#!/usr/bin/env python3
"""
VCam Bridge —— 测试用帧源（不依赖真实屏幕）

作用：在没有 mss / 没有图形环境时，生成带二维码和实时时间码的 I420 帧，
用来端到端验证「手机端拉流 → 写共享文件 → libvcam 拷贝进相机缓冲区」这条链路。

协议与 pc/server.py 的 /frame.yuv 完全一致：
    GET /frame.yuv  → 16 字节头("VCAM"|w|h|1) + I420 平面

用法：
    PYTHONPATH=/root/DSH/.dsh-temp/pylibs python3 test_frames.py --port 8000
    # 手机端拉 http://<本机IP>:8000/frame.yuv
"""

from __future__ import annotations

import argparse
import io
import random
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import segno
from PIL import Image, ImageDraw, ImageFont

W, H = 640, 480   # 默认降到 640x480：DERP 中继只有 ~600KB/s，1.38MB 传不动
NONCE = f"VCAM-{random.randint(1000, 9999)}-{int(time.time()) % 100000}"


def make_qr_image() -> Image.Image:
    """生成二维码（内容带随机 nonce，防止评委认为是预置画面）。"""
    qr = segno.make(NONCE, error="m")
    buf = io.BytesIO()
    qr.save(buf, kind="png", scale=10, border=2, dark="black", light="white")
    buf.seek(0)
    return Image.open(buf).convert("RGB")


QR = make_qr_image()
QR_LABEL = ""          # 用 --qr 指定图片时，这里显示文件名，避免和随机 nonce 混淆


def load_qr(path: str | None) -> None:
    """用指定图片当二维码（比赛现场用真实二维码时更直观）。"""
    global QR, QR_LABEL
    if not path:
        return
    im = Image.open(path).convert("RGB")
    # 统一成正方形白底，避免原图带透明或非正方形
    side = max(im.size)
    canvas = Image.new("RGB", (side, side), (255, 255, 255))
    canvas.paste(im, ((side - im.width) // 2, (side - im.height) // 2))
    QR = canvas
    QR_LABEL = path.rsplit("/", 1)[-1]
    print(f"已加载指定二维码：{path}  {im.size}")


def render_frame() -> bytes:
    """画一帧：黑底 + 二维码 + 时间码 + 一个移动的方块（证明是实时的）。"""
    img = Image.new("RGB", (W, H), (12, 12, 16))
    d = ImageDraw.Draw(img)

    # 二维码居中偏左
    qs = min(H - 40, W * 6 // 10)   # 尽量大：二维码越大越好扫
    q = QR.resize((qs, qs), Image.NEAREST)
    img.paste(q, (20, (H - qs) // 2))

    # 右侧文字
    try:
        font = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 42)
        small = ImageFont.truetype("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 28)
    except Exception:
        font = ImageFont.load_default()
        small = font

    t = time.time()
    x0 = 20 + qs + 20
    d.text((x0, 120), "VCam Bridge", fill=(120, 255, 160), font=font)
    d.text((x0, 190), "test frame source", fill=(200, 200, 200), font=small)
    label = f"qr: {QR_LABEL}" if QR_LABEL else f"nonce: {NONCE}"
    d.text((x0, 250), label, fill=(255, 220, 120), font=small)
    d.text((x0, 300), time.strftime("%H:%M:%S"), fill=(255, 255, 255), font=font)
    d.text((x0, 370), f"t={t % 1000:.3f}", fill=(140, 160, 200), font=small)

    # 移动方块：每帧位置都在变，一眼看出是活的
    px = int((t * 90) % (W - 40))
    d.rectangle([px, H - 16, px + 22, H - 4], fill=(255, 90, 60))   # 心跳条：小，不挡二维码

    # RGB → I420
    ycbcr = img.convert("YCbCr")
    y, cb, cr = ycbcr.split()
    cb = cb.resize((W // 2, H // 2), Image.BILINEAR)
    cr = cr.resize((W // 2, H // 2), Image.BILINEAR)

    header = b"VCAM" + W.to_bytes(4, "little") + H.to_bytes(4, "little") + (1).to_bytes(4, "little")
    return header + y.tobytes() + cb.tobytes() + cr.tobytes()


CACHE = {"data": b"", "at": 0.0}
LOCK = threading.Lock()


def current() -> bytes:
    with LOCK:
        if time.time() - CACHE["at"] > 0.030:      # 最高约 30fps
            CACHE["data"] = render_frame()
            CACHE["at"] = time.time()
        return CACHE["data"]


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a):                      # 静音访问日志
        pass

    def do_GET(self):  # noqa: N802
        if self.path.startswith("/frame.yuv"):
            data = current()
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        if self.path.startswith("/stream.yuv"):
            # 单连接持续推流：省掉每帧一次 TCP 握手（DERP 中继下握手约 1.5s）
            # 每帧 = 16 字节头("VCAM"|w|h|1) + I420 数据
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            try:
                while True:
                    data = current()
                    self.wfile.write(data)
                    self.wfile.flush()
                    time.sleep(0.02)
            except (BrokenPipeError, ConnectionResetError, OSError):
                return
        if self.path.startswith("/status"):
            body = f'{{"nonce":"{NONCE}","size":"{W}x{H}","liveness":"moving box"}}\n'.encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(404)
        self.end_headers()


def main() -> None:
    global W, H
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--w", type=int, default=W)
    ap.add_argument("--h", type=int, default=H)
    ap.add_argument("--qr", type=str, default="", help="用指定图片作为二维码")
    ap.add_argument("--host", default="0.0.0.0")
    args = ap.parse_args()

    W, H = args.w // 2 * 2, args.h // 2 * 2      # I420 要求偶数
    load_qr(args.qr or None)
    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"测试帧源已启动 http://{args.host}:{args.port}/frame.yuv  {W}x{H}  nonce={NONCE}")
    print("按 Ctrl-C 停止")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\n已停止")


if __name__ == "__main__":
    main()
