# -*- coding: utf-8 -*-
"""
实时屏幕推流服务。

与手机端 vcam_feed.js 的协议（和 pc/test_frames.py 完全一致）：

    GET /frame.yuv     单帧：16 字节头 + I420
    GET /stream.yuv    单连接持续流：反复 [16 字节头 + I420]
    GET /status        JSON 状态

头的格式（小端）：
    [0:4]  "VCAM"
    [4:8]  width  u32
    [8:12] height u32
    [12:16] format u32 = 1 (I420)

为什么要 I420：手机端 libvcam 直接把它 memcpy 进相机缓冲区，
不做任何解码或格式转换，路径最短。

Python 3.8 兼容（Windows 7 上最高只能装 3.8）。
"""

from __future__ import annotations

import json
import socket
import struct
import zlib
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

import numpy as np

# PIL 用来做 RGB→YCbCr（它的 C 实现比自己拿 numpy 算快 4 倍以上）和画叠加信息。
# 打包时漏装 PIL 会让叠加信息不显示、转换路径降级，所以这里显式探测一次。
try:
    from PIL import Image
except ImportError:          # pragma: no cover
    Image = None
from socketserver import ThreadingMixIn

try:
    import mss
except ImportError:  # pragma: no cover
    mss = None

HEADER_MAGIC = b"VCAM"
FMT_I420 = 1


# ---------------------------------------------------------------- 抓屏
class Overlay(object):
    """叠在画面上的可选内容。默认全部关闭。

    用户明确要求：默认只显示框选画面 + 黑边，不要额外装饰。
    """

    def __init__(self):
        self.clock = False          # 右上角实时时钟
        self.text = ""              # 自定义文字
        self.text_pos = "tl"        # tl/tr/bl/br 四角
        self.heartbeat = False      # 底部进度条式心跳

    def any_enabled(self):
        return self.clock or bool(self.text) or self.heartbeat


class ScreenSource(object):
    """屏幕采集 → 裁剪区域 → 等比缩放居中 + 黑边 → I420。

    为什么要有黑边：手机相机流的宽高比和框选区域几乎不会一致。
    拉伸会让二维码变形、大幅降低解码成功率，所以一律等比缩放 + 补黑边。
    """

    def __init__(self, max_w=1280, max_h=720, monitor=1, region=None):
        self.max_w = max_w
        self.max_h = max_h
        self.monitor = monitor
        # region = (x, y, w, h)，相对于所选屏幕；None 表示整屏
        self.region = region
        self.overlay = Overlay()

        self._sct = None
        self._lock = threading.Lock()
        # 输出画布尺寸在抓第一帧前就已确定，先填上，
        # 否则界面在启动瞬间会显示 0×0
        self.out_w = max(2, max_w) & ~1
        self.out_h = max(2, max_h) & ~1
        self.frame_count = 0
        self.last_frame_ts = 0.0
        self._start_ts = time.time()
        self._font = None

    def _ensure(self):
        if self._sct is None:
            if mss is None:
                raise RuntimeError("缺少 mss：pip install mss")
            self._sct = mss.mss()

    def set_region(self, region):
        self.region = region

    # ---- 抓屏
    def _grab_raw(self):
        """返回待推流区域的 RGB ndarray。

        区域用**绝对屏幕坐标**，因此整块虚拟桌面（monitors[0]）作为抓取源，
        多显示器下也不会算错偏移。
        """
        if self.region is None:
            mon = self._sct.monitors[self.monitor]
            box = mon
        else:
            x, y, w, h = [int(v) for v in self.region]
            box = {"left": x, "top": y,
                   "width": max(2, w), "height": max(2, h)}

        shot = self._sct.grab(box)
        arr = np.asarray(shot, dtype=np.uint8)[:, :, :3]
        return arr[:, :, ::-1]   # BGR → RGB

    def _letterbox(self, rgb, canvas_w, canvas_h):
        """等比缩放 + 居中 + 黑边。返回 canvas_w x canvas_h 的 RGB。"""
        src_h, src_w = rgb.shape[0], rgb.shape[1]
        scale = min(canvas_w / float(src_w), canvas_h / float(src_h))
        out_w = max(2, int(src_w * scale)) & ~1
        out_h = max(2, int(src_h * scale)) & ~1

        rows = (np.arange(out_h) * src_h // out_h).astype(np.int32)
        cols = (np.arange(out_w) * src_w // out_w).astype(np.int32)
        scaled = rgb[rows][:, cols]

        canvas = np.zeros((canvas_h, canvas_w, 3), dtype=np.uint8)
        ox = (canvas_w - out_w) // 2
        oy = (canvas_h - out_h) // 2
        canvas[oy:oy + out_h, ox:ox + out_w] = scaled
        return canvas

    # ---- 叠层
    def _draw_overlays(self, canvas):
        ov = self.overlay
        if not ov.any_enabled():
            return canvas

        try:
            from PIL import Image, ImageDraw, ImageFont
        except ImportError:
            # 曾经这里是静默 return，结果「勾了时钟/心跳条却没有显示」
            # 排查了半天才发现是打包时漏装 Pillow。改成只报一次的显式警告。
            if not getattr(self, "_pil_warned", False):
                self._pil_warned = True
                import sys
                print("[warn] 未安装 Pillow，叠加信息（时钟/心跳条/文字）不会绘制。"
                      " 请 pip install Pillow 或使用已打包的 EXE。",
                      file=sys.stderr)
            return canvas

        ch, cw = canvas.shape[0], canvas.shape[1]
        img = Image.fromarray(canvas)
        draw = ImageDraw.Draw(img)

        if self._font is None:
            # Win7 也有的字体；找不到就退回默认位图字体
            for name in ("msyh.ttc", "msyh.ttf", "simhei.ttf", "arial.ttf"):
                try:
                    self._font = ImageFont.truetype(name, max(14, cw // 48))
                    break
                except Exception:
                    continue

        font = self._font
        margin = max(8, cw // 100)

        # 白字在白色网页背景上会看不见，所以统一加黑色描边。
        # 描边让文字在亮底、暗底、花底上都可读，不需要再猜背景色。
        stroke_w = max(2, cw // 500)
        stroke_c = (0, 0, 0)

        if ov.clock:
            stamp = time.strftime("%H:%M:%S")
            draw.text((cw - margin, margin), stamp, fill=(255, 255, 255),
                      font=font, anchor="ra",
                      stroke_width=stroke_w, stroke_fill=stroke_c)

        if ov.text:
            pos = ov.text_pos
            xy = {
                "tl": (margin, margin), "tr": (cw - margin, margin),
                "bl": (margin, ch - margin), "br": (cw - margin, ch - margin),
            }[pos]
            anchor = {"tl": "la", "tr": "ra", "bl": "ld", "br": "rd"}[pos]
            draw.text(xy, ov.text, fill=(255, 255, 255), font=font, anchor=anchor,
                      stroke_width=stroke_w, stroke_fill=stroke_c)

        if ov.heartbeat:
            # 一条来回扫动的短线，肉眼可判断链路是否还在更新
            period = 2.0
            t = (time.time() - self._start_ts) % period / period
            t = t if t < 0.5 else 1.0 - t
            bar_w = int(cw * 0.25)
            x0 = int((cw - bar_w) * t)
            y0 = ch - max(6, ch // 90)
            draw.rectangle([x0, y0, x0 + bar_w, y0 + max(3, ch // 120)],
                           fill=(61, 157, 243))

        return np.asarray(img)

    # ---- 对外
    def capture(self):
        """抓一帧原始取景区，并返回一个快速签名 (rgb, signature)。

        签名用来判断「画面到底有没有变」：隔 8 行 8 列取样后算 crc32，
        1280×720 上耗时不到 1 毫秒，比整帧转换（约 40 毫秒）便宜两个数量级。

        注意签名取自**叠加信息之前**的原始画面 —— 时钟、心跳条这类每帧都在变
        的东西不该把「静止画面」误判成「有变化」，否则优化就失效了。
        """
        self._ensure()
        with self._lock:
            rgb = self._grab_raw()
            sig = zlib.crc32(np.ascontiguousarray(rgb[::8, ::8]).tobytes())
            return rgb, sig

    def encode(self, rgb):
        """把 capture() 拿到的原始帧转成完整负载（16 字节头 + I420）。"""
        with self._lock:
            canvas_w = max(2, self.max_w) & ~1
            canvas_h = max(2, self.max_h) & ~1

            canvas = self._letterbox(rgb, canvas_w, canvas_h)
            canvas = self._draw_overlays(canvas)

            self.out_w, self.out_h = canvas_w, canvas_h

            # RGB → YCbCr 交给 PIL 的 C 实现。
            # 曾经这里是自己用 numpy 按浮点公式算的，实测 1280×720 要 196 ms/帧，
            # 光这一步就把帧率锁死在 5 fps 以内；PIL 只要约 45 ms，而且 PIL 本来
            # 就为叠加信息打包进来了，不新增依赖。
            img = Image.fromarray(canvas, "RGB").convert("YCbCr")
            arr = np.asarray(img, dtype=np.uint8)
            y = arr[:, :, 0]
            # 色度取偶数行列（等价于 2×2 下采样），够用且省时间
            u = arr[::2, ::2, 1]
            v = arr[::2, ::2, 2]

            header = HEADER_MAGIC + struct.pack("<III", canvas_w, canvas_h, FMT_I420)
            payload = header + y.tobytes() + u.tobytes() + v.tobytes()

            self.frame_count += 1
            self.last_frame_ts = time.time()
            return payload

    def grab_i420(self):
        """抓一帧并直接编码（保留原接口，内部走 capture + encode）。"""
        rgb, _sig = self.capture()
        return self.encode(rgb)

    def close(self):
        with self._lock:
            if self._sct is not None:
                try:
                    self._sct.close()
                except Exception:
                    pass
                self._sct = None


# ---------------------------------------------------------------- HTTP 服务
class _ThreadingHTTPServer(ThreadingMixIn, HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class FrameServer(object):
    """把 ScreenSource 通过 HTTP 暴露给手机。"""

    def __init__(self, port=8040, host="0.0.0.0", fps=15.0,
                 max_w=1280, max_h=720, monitor=1, region=None,
                 idle_timeout=60):
        self.port = port
        self.host = host
        self.fps = fps
        self.source = ScreenSource(max_w=max_w, max_h=max_h,
                                   monitor=monitor, region=region)
        # 画面长时间无变化就自动关推流，避免一直占着手机相机
        self.idle_timeout = int(idle_timeout)
        self.idle_sec = 0.0
        self.auto_stopped = False
        self._watcher = None
        self._watch_stop = threading.Event()
        self._last_sig = None
        self._last_change_ts = time.time()

        self._httpd = None
        self._thread = None
        self._running = False
        self._lock = threading.Lock()
        self.clients = 0
        self.started_at = 0.0
        self.errors = []

    # ---- 生命周期
    def start(self):
        if self._running:
            return
        handler = self._make_handler()
        self._httpd = _ThreadingHTTPServer((self.host, self.port), handler)
        self._httpd.frame_server = self
        self._thread = threading.Thread(target=self._httpd.serve_forever,
                                        kwargs={"poll_interval": 0.2})
        self._thread.daemon = True
        self._thread.start()
        self._running = True
        self.started_at = time.time()
        self.errors = []
        self.auto_stopped = False
        self._last_sig = None
        self._last_change_ts = time.time()
        self._watch_stop.clear()
        self._watcher = threading.Thread(target=self._watch_idle)
        self._watcher.daemon = True
        self._watcher.start()

    def stop(self):
        if not self._running:
            return
        self._watch_stop.set()
        try:
            self._httpd.shutdown()
            self._httpd.server_close()
        except Exception:
            pass
        self._httpd = None
        self._thread = None
        self._running = False
        self.source.close()

    # ---- 空闲看门狗
    def _frame_signature(self):
        """取一个廉价的画面指纹，用来判断屏幕内容有没有变化。

        做法：把画面缩到很小再算和，比逐像素比较便宜得多，
        而且对光标闪烁、轻微抗锯齿抖动不敏感。
        """
        self.source._ensure()          # _grab_raw 不负责惰性初始化，这里要显式建
        raw = self.source._grab_raw()
        small = raw[::max(1, raw.shape[0] // 24), ::max(1, raw.shape[1] // 24)]
        return int(small.astype(np.int64).sum())

    def _watch_idle(self):
        while not self._watch_stop.is_set():
            time.sleep(2.0)
            if not self._running:
                return
            try:
                sig = self._frame_signature()
            except Exception as exc:
                self.errors.append("watch: " + str(exc))
                continue

            now = time.time()
            if self._last_sig is None or sig != self._last_sig:
                self._last_sig = sig
                self._last_change_ts = now
                self.idle_sec = 0.0
            else:
                self.idle_sec = now - self._last_change_ts
                if self.idle_timeout > 0 and self.idle_sec >= self.idle_timeout:
                    self.auto_stopped = True
                    self.errors.append(
                        "画面 {} 秒无变化，已自动停止推流".format(int(self.idle_sec)))
                    self.stop()
                    return

    @property
    def running(self):
        return self._running

    # ---- 状态
    def status(self):
        now = time.time()
        src = self.source
        age = (now - src.last_frame_ts) if src.last_frame_ts else None
        return {
            "running": self._running,
            "port": self.port,
            "bind": self.host,
            "size": [src.out_w, src.out_h],
            "fps_target": self.fps,
            "frames": src.frame_count,
            "clients": self.clients,
            "uptime_sec": round(now - self.started_at, 1) if self._running else 0,
            "last_frame_age_sec": round(age, 2) if age is not None else None,
            "errors": self.errors[-5:],
            "idle_sec": round(self.idle_sec, 1),
            "idle_timeout": self.idle_timeout,
            "auto_stopped": self.auto_stopped,
            "region": list(self.source.region) if self.source.region else None,
            "overlay": {
                "clock": self.source.overlay.clock,
                "text": self.source.overlay.text,
                "heartbeat": self.source.overlay.heartbeat,
            },
        }

    # ---- 请求处理
    def _make_handler(self):
        server = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):   # 静默，避免刷控制台
                pass

            def _send_json(self, obj, code=200):
                body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
                self.send_response(code)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):  # noqa: N802
                path = self.path.split("?", 1)[0].rstrip("/") or "/"

                if path == "/status":
                    self._send_json(server.status())
                    return

                if path == "/frame.yuv":
                    try:
                        payload = server.source.grab_i420()
                    except Exception as exc:
                        server.errors.append(str(exc))
                        self._send_json({"error": str(exc)}, 500)
                        return
                    if payload is None:
                        self._send_json({"error": "no frame"}, 503)
                        return
                    self.send_response(200)
                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Content-Length", str(len(payload)))
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    self.wfile.write(payload)
                    return

                if path == "/stream.yuv":
                    self._stream()
                    return

                self._send_json({"error": "not found", "paths": ["/frame.yuv", "/stream.yuv", "/status"]}, 404)

            def _stream(self):
                """单连接持续推流：手机只保持一条 TCP，避免每帧重连的开销。"""
                with server._lock:
                    server.clients += 1
                try:
                    self.send_response(200)
                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("Connection", "keep-alive")
                    self.end_headers()

                    interval = 1.0 / max(1.0, server.fps)
                    next_at = time.time()
                    while server.running:
                        payload = server.source.grab_i420()
                        if payload is None:
                            time.sleep(interval)
                            continue
                        self.wfile.write(payload)
                        self.wfile.flush()

                        next_at += interval
                        sleep_for = next_at - time.time()
                        if sleep_for > 0:
                            time.sleep(sleep_for)
                        else:
                            next_at = time.time()
                except (BrokenPipeError, ConnectionResetError):
                    pass
                except Exception as exc:
                    server.errors.append(str(exc))
                finally:
                    with server._lock:
                        server.clients = max(0, server.clients - 1)

        return Handler
