# -*- coding: utf-8 -*-
"""本机地址枚举 + 内网设备探查。

不引入第三方依赖（Win7 上装包麻烦），全部用标准库：
  - 枚举本机地址：解析 ipconfig / ip addr 的输出
  - 探查设备：多线程 TCP 连接探测（手机开的是 5555 端口的 adbd）
"""

from __future__ import annotations

import re
import socket
import subprocess
import sys
import threading

PHONE_ADB_PORT = 5555


# ---------------------------------------------------------------- 本机地址
_IPV4 = re.compile(r"\b(\d{1,3}(?:\.\d{1,3}){3})\b")


def _run(cmd):
    try:
        out = subprocess.check_output(
            cmd, shell=isinstance(cmd, str),
            stderr=subprocess.DEVNULL,
            timeout=4,
        )
        if isinstance(out, bytes):
            out = out.decode("utf-8", "ignore")
        return out
    except Exception:
        return ""


def list_local_ips():
    """返回本机所有 IPv4 地址（去重、排除回环和 169.254 自动地址）。"""
    found = []

    if sys.platform.startswith("win"):
        text = _run("ipconfig")
    else:
        text = _run(["ip", "addr"]) or _run(["ifconfig"])

    for m in _IPV4.finditer(text):
        ip = m.group(1)
        if ip.startswith("127."):
            continue
        if ip.startswith("169.254."):
            continue
        if ip.endswith(".255") or ip.endswith(".0"):
            continue                      # 广播地址 / 网络地址
        if ip not in found:
            found.append(ip)

    # 解析不出来时退回「连外网时内核选的路由地址」
    if not found:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect(("8.8.8.8", 80))
            found.append(s.getsockname()[0])
        except Exception:
            pass
        finally:
            s.close()

    # 常见优先级：局域网 192.168 / 10. / 172.16-31 排前面，Tailscale 100.x 排后面
    def rank(ip):
        if ip.startswith("192.168."):
            return 0
        if ip.startswith("10."):
            return 1
        if ip.startswith("172."):
            return 2
        if ip.startswith("172.17.") or ip.startswith("172.18.") \
           or ip.startswith("172.19."):
            return 8                          # docker 网桥
        if ip.startswith("100."):
            return 9                          # tailscale
        return 5

    found.sort(key=rank)
    return found


# ---------------------------------------------------------------- 内网探查
def probe_host(ip, port=PHONE_ADB_PORT, timeout=0.35):
    """连得上返回耗时（毫秒），连不上返回 None。"""
    import time
    t0 = time.time()
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect((ip, port))
        return int((time.time() - t0) * 1000)
    except Exception:
        return None
    finally:
        try:
            s.close()
        except Exception:
            pass


def scan_subnet(local_ip, port=PHONE_ADB_PORT, timeout=0.35, workers=64, on_found=None):
    """扫描 local_ip 所在 /24 网段里开着 port 的主机。

    为什么扫 5555：手机上跑的是 adbd，端口默认 5555。
    这样能直接找到「那台手机」，而不是列出一堆路由器打印机。
    """
    prefix = local_ip.rsplit(".", 1)[0]
    hosts = ["%s.%d" % (prefix, i) for i in range(1, 255)]
    hosts = [h for h in hosts if h != local_ip]

    results = []
    lock = threading.Lock()
    idx = {"i": 0}

    def worker():
        while True:
            with lock:
                if idx["i"] >= len(hosts):
                    return
                host = hosts[idx["i"]]
                idx["i"] += 1
            ms = probe_host(host, port=port, timeout=timeout)
            if ms is not None:
                with lock:
                    results.append((host, ms))
                if on_found is not None:
                    on_found(host, ms)

    threads = [threading.Thread(target=worker) for _ in range(workers)]
    for t in threads:
        t.daemon = True
        t.start()
    for t in threads:
        t.join()

    results.sort(key=lambda x: x[1])
    return results


def scan_subnet_async(local_ip, done_cb, port=PHONE_ADB_PORT, on_found=None):
    """异步版本，供界面调用（不阻塞 UI）。"""

    def run():
        try:
            res = scan_subnet(local_ip, port=port, on_found=on_found)
        except Exception as exc:
            res = []
            print("扫描失败:", exc)
        done_cb(res)

    t = threading.Thread(target=run)
    t.daemon = True
    t.start()
    return t
