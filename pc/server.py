#!/usr/bin/env python3
"""
VCam Bridge —— PC 端画面服务。

手机端（cameraserver 层的帧替换模块）通过局域网 IP 拉取电脑画面。

端点
----
GET /frame.jpg          返回当前帧（最新一张 JPEG）。扫码场景用这个即可。
GET /stream.mjpeg       MJPEG 推流（multipart/x-mixed-replace）。可选。
GET /status             服务状态：分辨率、帧率、模式、推送目标。
GET /capture?region=x,y,w,h  截取屏幕指定区域（region 缺省为全屏）。
GET /                    索引页，带一个预览窗口，方便现场调试。

用法
----
    python3 server.py --port 8000 --mode static
    python3 server.py --port 8000 --mode stream --fps 15
    python3 server.py --port 8000 --mode static --region 0,0,1920,1080

依赖
----
    pip install mss pillow numpy
（mss 跨平台；仅 Windows/Linux/macOS 均可）
"""

from __future__ import annotations

import argparse
import io
import json
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

try:
    import mss
    import numpy as np
    from PIL import Image
except ImportError as exc:  # pragma: no cover
    raise SystemExit(
        "缺少依赖，请先安装：pip install mss pillow numpy\n(%s)" % exc
    )


# --------------------------------------------------------------------------
# 画面采集
# --------------------------------------------------------------------------
class ScreenCapture:
    """线程安全的屏幕采集器。"""

    def __init__(self, region: tuple[int, int, int, int] | None = None, quality: int = 85,
                 source: str = "screen", source_path: str | None = None):
        self.region = region
        self.quality = quality
        self.source = source          # "screen" | "image"
        self.source_path = source_path
        self._lock = threading.Lock()
        self._sct = None
        self._static_img = None
        self._latest: bytes | None = None
        self._size = (0, 0)
        self._last_ms = 0.0
        self._stop = threading.Event()
        if self.source == "image":
            self._static_img = Image.open(source_path).convert("RGB")
        else:
            self._sct = mss.MSS() if hasattr(mss, "MSS") else mss.mss()

    # -- 单次抓取 --------------------------------------------------------
    def grab(self) -> bytes:
        """截取一帧并编码成 JPEG 字节。"""
        if self.source == "image":
            img = self._static_img
        else:
            monitor = (
                {"left": self.region[0], "top": self.region[1],
                 "width": self.region[2], "height": self.region[3]}
                if self.region
                else self._sct.monitors[1]
            )
            shot = self._sct.grab(monitor)
            # mss 返回 BGRA
            arr = np.frombuffer(shot.rgb, dtype=np.uint8).reshape(shot.height, shot.width, 3)
            img = Image.fromarray(arr)

        buf = io.BytesIO()
        img.save(buf, format="JPEG", quality=self.quality)
        data = buf.getvalue()

        with self._lock:
            self._latest = data
            self._size = img.size
            self._last_ms = time.time() * 1000
        return data

    # -- 持续抓取 --------------------------------------------------------
    def loop(self, fps: float):
        """后台线程：按 fps 持续更新最新帧。"""
        interval = 1.0 / max(fps, 0.5)
        while not self._stop.is_set():
            try:
                self.grab()
            except Exception as exc:  # 采集失败不应让服务挂掉
                print("[capture] 失败:", exc)
            self._stop.wait(interval)

    def latest(self) -> bytes | None:
        with self._lock:
            return self._latest

    def latest_i420(self) -> bytes | None:
        """
        返回原始 I420（YUV420P）+ 16 字节头，供手机端原生代码直接 memcpy。

        头（小端）：
            [0:4]   magic "VCAM"
            [4:8]   width  (uint32)
            [8:12]  height (uint32)
            [12:16] format (uint32) = 1 表示 I420
        """
        img = self._current_image()
        if img is None:
            return None

        # 缩到 1280x720（不足则原样），降低带宽与手机端转换成本
        w0, h0 = img.size
        target_w, target_h = 1280, 720
        if w0 > target_w or h0 > target_h:
            scale = min(target_w / w0, target_h / h0)
            img = img.resize((max(2, int(w0 * scale) // 2 * 2),
                              max(2, int(h0 * scale) // 2 * 2)), Image.BILINEAR)

        w, h = img.size
        rgb = np.asarray(img, dtype=np.float32)

        r, g, b = rgb[:, :, 0], rgb[:, :, 1], rgb[:, :, 2]
        # BT.601 全范围
        y = (0.299 * r + 0.587 * g + 0.114 * b).clip(0, 255).astype(np.uint8)
        u = (-0.169 * r - 0.331 * g + 0.5 * b + 128.0).clip(0, 255).astype(np.uint8)
        v = (0.5 * r - 0.419 * g - 0.081 * b + 128.0).clip(0, 255).astype(np.uint8)

        # 420 下采样
        u = u.reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3)).astype(np.uint8) if h % 2 == 0 and w % 2 == 0 else u[: h // 2 * 2, : w // 2 * 2]
        v = v.reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3)).astype(np.uint8) if h % 2 == 0 and w % 2 == 0 else v[: h // 2 * 2, : w // 2 * 2]

        header = b"VCAM" + w.to_bytes(4, "little") + h.to_bytes(4, "little") + (1).to_bytes(4, "little")
        return header + y.tobytes() + u.tobytes() + v.tobytes()

    def _current_image(self) -> Image.Image | None:
        """取当前帧的 PIL Image（供 YUV 转换用）。"""
        if self.source == "image":
            return self._static_img
        with self._lock:
            data = self._latest
        if data is None:
            try:
                data = self.grab()
            except Exception:
                return None
        try:
            return Image.open(io.BytesIO(data)).convert("RGB")
        except Exception:
            return None

    def status(self) -> dict:
        with self._lock:
            age = (time.time() * 1000 - self._last_ms) / 1000 if self._last_ms else None
            return {
                "size": {"width": self._size[0], "height": self._size[1]},
                "frame_age_sec": round(age, 3) if age is not None else None,
                "bytes": len(self._latest) if self._latest else 0,
                "region": list(self.region) if self.region else "fullscreen",
            }

    def close(self):
        self._stop.set()
        try:
            if self._sct is not None:
                self._sct.close()
        except Exception:
            pass


# --------------------------------------------------------------------------
# HTTP 服务
# --------------------------------------------------------------------------
INDEX_HTML = """<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<title>VCam Bridge — 电脑画面服务</title>
<style>
 body{margin:0;background:#111;color:#eee;font:14px/1.6 system-ui,sans-serif}
 header{padding:12px 18px;background:#1c1c1c;display:flex;gap:18px;align-items:center;flex-wrap:wrap}
 b{font-size:16px} span{opacity:.75;font-size:12px}
 main{padding:14px} img{max-width:100%;border:1px solid #333;border-radius:6px}
 code{background:#222;padding:2px 6px;border-radius:4px}
</style></head><body>
<header><b>VCam Bridge</b>
<span>服务地址：<code id="addr"></code></span>
<span>分辨率：<span id="size">-</span></span>
<span>帧大小：<span id="bytes">-</span></span></header>
<main><img id="img" alt="preview"><p>
端点：<code>/frame.jpg</code>（静态帧，手机端拉这个）·
<code>/stream.mjpeg</code>（MJPEG 流）·
<code>/status</code>
</p></main>
<script>
const addr = location.origin;
document.getElementById('addr').textContent = addr;
async function tick(){
  try{
    const r = await fetch('/status',{cache:'no-store'});
    const s = await r.json();
    document.getElementById('size').textContent = s.size.width+'x'+s.size.height;
    document.getElementById('bytes').textContent = s.bytes+' B';
  }catch(e){}
}
setInterval(tick, 1000);
document.getElementById('img').src = '/frame.jpg?t='+Date.now();
</script></body></html>
"""


class Handler(BaseHTTPRequestHandler):
    capture: ScreenCapture
    mode: str = "static"
    server_version = "VCamBridge/1.0"

    def log_message(self, fmt, *args):
        print("[http] %s - %s" % (self.address_string(), fmt % args))

    # -- 工具 ------------------------------------------------------------
    def _send(self, code: int, body: bytes, ctype: str, extra: dict | None = None):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    # -- 路由 ------------------------------------------------------------
    def do_GET(self):  # noqa: N802
        parsed = urlparse(self.path)
        path = parsed.path.rstrip("/") or "/"
        query = parse_qs(parsed.query)

        if path == "/":
            self._send(200, INDEX_HTML.encode("utf-8"), "text/html; charset=utf-8")
            return

        if path == "/status":
            payload = {
                "ok": True,
                "mode": self.mode,
                "capture": self.capture.status(),
                "peers": [],
            }
            self._send(200, json.dumps(payload, ensure_ascii=False).encode("utf-8"),
                       "application/json; charset=utf-8")
            return

        if path == "/frame.jpg":
            data = self.capture.latest()
            if data is None:
                try:
                    data = self.capture.grab()
                except Exception as exc:
                    self._send(500, str(exc).encode(), "text/plain; charset=utf-8")
                    return
            self._send(200, data, "image/jpeg")
            return

        if path == "/frame.yuv":
            # 原始 I420（YUV420P）+ 16 字节头。
            # 手机端是原生 C++，没有 JPEG 解码器，直接收裸 YUV 最省事。
            # 头格式（小端）：magic 'VCAM' | width u32 | height u32 | format u32(=1 表示 I420)
            try:
                data = self.capture.latest_i420()
            except Exception as exc:
                self._send(500, str(exc).encode(), "text/plain; charset=utf-8")
                return
            if data is None:
                self._send(503, b"no frame yet", "text/plain; charset=utf-8")
                return
            self._send(200, data, "application/octet-stream")
            return

        if path == "/capture":
            # 允许请求时临时改变采集区域（调试用）
            region = query.get("region", [None])[0]
            if region:
                try:
                    x, y, w, h = (int(v) for v in region.split(","))
                    self.capture.region = (x, y, w, h)
                except Exception:
                    pass
            data = self.capture.grab()
            self._send(200, data, "image/jpeg")
            return

        if path == "/stream.mjpeg":
            boundary = "vcamframe"
            self.send_response(200)
            self.send_header("Content-Type",
                             f"multipart/x-mixed-replace; boundary={boundary}")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()
            try:
                while True:
                    data = self.capture.latest() or self.capture.grab()
                    self.wfile.write(f"--{boundary}\r\n".encode())
                    self.wfile.write(b"Content-Type: image/jpeg\r\n")
                    self.wfile.write(f"Content-Length: {len(data)}\r\n\r\n".encode())
                    self.wfile.write(data)
                    self.wfile.write(b"\r\n")
                    time.sleep(1.0 / 15)
            except (BrokenPipeError, ConnectionResetError, OSError):
                return
            return

        self._send(404, b"not found", "text/plain; charset=utf-8")


# --------------------------------------------------------------------------
def local_ip() -> str:
    """取本机在局域网中的 IP（连到外网地址再查路由表，最准）。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    except Exception:
        return "127.0.0.1"
    finally:
        s.close()


def main():
    ap = argparse.ArgumentParser(description="VCam Bridge PC 端画面服务")
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--mode", choices=["static", "stream"], default="static",
                    help="static=手机端拉 /frame.jpg；stream=手机端拉 /stream.mjpeg")
    ap.add_argument("--fps", type=float, default=10.0, help="采集帧率")
    ap.add_argument("--region", default=None,
                    help="采集区域 x,y,w,h（缺省全屏）。例如 0,0,1920,1080")
    ap.add_argument("--quality", type=int, default=85, help="JPEG 质量")
    ap.add_argument("--image", default=None,
                    help="改为推送这张静态图片（无显示器/无头环境调试用）。"
                         "例：--image qr.png")
    args = ap.parse_args()

    region = None
    if args.region:
        x, y, w, h = (int(v) for v in args.region.split(","))
        region = (x, y, w, h)

    capture = ScreenCapture(
        region=region,
        quality=args.quality,
        source="image" if args.image else "screen",
        source_path=args.image,
    )
    capture.grab()  # 先抓一帧，保证 /frame.jpg 立刻可用

    t = threading.Thread(target=capture.loop, args=(args.fps,), daemon=True)
    t.start()

    Handler.capture = capture
    Handler.mode = args.mode

    httpd = ThreadingHTTPServer((args.host, args.port), Handler)
    ip = local_ip()
    print("=" * 62)
    print(" VCam Bridge —— 电脑画面服务已启动")
    print("=" * 62)
    print(f" 本机局域网 IP : {ip}")
    print(f" 手机端填这个  : http://{ip}:{args.port}")
    print(f" 模式          : {args.mode}")
    print(f" 采集区域      : {region or '全屏'}")
    print("-" * 62)
    print(f" 调试预览      : http://{ip}:{args.port}/")
    print(f" 静态帧        : http://{ip}:{args.port}/frame.jpg")
    print(f" MJPEG 流      : http://{ip}:{args.port}/stream.mjpeg")
    print("=" * 62)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\n正在关闭...")
    finally:
        capture.close()
        httpd.server_close()


if __name__ == "__main__":
    main()
