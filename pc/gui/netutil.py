# -*- coding: utf-8 -*-
"""本机地址枚举 + VCam 手机发现 + 内网设备探查。

不引入第三方依赖（Win7 上装包麻烦），全部用标准库：
  - 枚举本机地址：解析 ipconfig / ip addr 的输出
  - 发现手机：先向各网段广播地址 + 本机地址发 UDP 探测
    （手机端 VCam 收帧服务在 8401 端口应答），没有应答再退回 TCP 5555 扫描
  - 探查设备：非阻塞 TCP 连接探测（手机开的是 5555 端口的 adbd），
    所有地址同时发起，一个 timeout 内出结果
"""

from __future__ import annotations

import errno
import re
import select
import selectors
import socket
import subprocess
import sys
import threading
import time

PHONE_ADB_PORT = 5555
VCAM_PORT = 8400
VCAM_DISCOVERY_PORT = 8401
# 与手机端 vcam_recv.js 约定的 UDP 发现协议
VCAM_DISCOVERY_MAGIC = b"VCAM_DISCOVER_V1"
VCAM_DISCOVERY_REPLY = b"VCAM_HERE_V1"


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


# ---------------------------------------------------------------- 手机发现（UDP）
def _discovery_targets(extra_ips=()):
    """探测目标：255.255.255.255、本机/额外 IP 的 /24 广播地址，以及这些 IP 本身。"""
    if isinstance(extra_ips, str):
        extra_ips = [extra_ips]
    targets = {"255.255.255.255"}
    for ip in list_local_ips() + list(extra_ips):
        if not ip or ip.count(".") != 3:
            continue
        targets.add(ip)
        targets.add(ip.rsplit(".", 1)[0] + ".255")
    return targets


def discover_vcam(extra_ips=(), timeout=0.6, port=VCAM_DISCOVERY_PORT):
    """UDP 广播发现正在运行的 VCam 收帧服务。

    返回 [(ip, vcam_port, ms), ...]，按发现耗时排序。
    探测包在 0.25 秒后重发一次，降低丢包造成的漏发现。
    """
    targets = _discovery_targets(extra_ips)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.bind(("", 0))
        sock.setblocking(False)
        t0 = time.time()
        deadline = t0 + timeout
        resend_at = t0 + 0.25
        replies = {}

        def send_all():
            for host in targets:
                try:
                    sock.sendto(VCAM_DISCOVERY_MAGIC, (host, port))
                except OSError:
                    pass

        send_all()
        while True:
            now = time.time()
            if now >= deadline:
                break
            if resend_at is not None:
                wait = max(0.0, min(deadline, resend_at) - now)
            else:
                wait = deadline - now
            readable, _, _ = select.select([sock], [], [], wait)
            if readable:
                try:
                    data, addr = sock.recvfrom(512)
                except OSError:
                    data, addr = b"", None
                if addr is not None and data.startswith(VCAM_DISCOVERY_REPLY):
                    vport = VCAM_PORT
                    try:
                        parts = data.decode("ascii", "ignore").split()
                        if len(parts) >= 2:
                            vport = int(parts[1])
                    except ValueError:
                        pass
                    if addr[0] not in replies:
                        replies[addr[0]] = (addr[0], vport,
                                            int((time.time() - t0) * 1000))
                    # 第一台应答就返回（常见场景只有一台手机），不等满整个超时
                    break
            if resend_at is not None and time.time() >= resend_at:
                send_all()
                resend_at = None
    finally:
        sock.close()
    return sorted(replies.values(), key=lambda x: x[2])


def discover_vcam_async(extra_ips, done_cb, timeout=0.6):
    """异步发现，供界面调用。"""

    def run():
        try:
            res = discover_vcam(extra_ips, timeout=timeout)
        except Exception as exc:
            print("UDP 发现失败:", exc)
            res = []
        done_cb(res)

    t = threading.Thread(target=run)
    t.daemon = True
    t.start()
    return t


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


_PENDING_CONNECT_ERRNOS = {
    getattr(errno, "EINPROGRESS", -1),
    getattr(errno, "EWOULDBLOCK", -1),
    getattr(errno, "EALREADY", -1),
    10035,  # WSAEWOULDBLOCK
    10036,  # WSAEINPROGRESS
}


def scan_subnet(local_ip, port=PHONE_ADB_PORT, timeout=0.35, workers=64, on_found=None):
    """扫描 local_ip 所在 /24 网段里开着 port 的主机。

    非阻塞 connect + selectors，所有地址同时发起，一次 timeout 内出结果
    （旧版 64 个线程分波 timeout，最慢要 ceil(254/64)*timeout）。
    workers 参数仅为兼容旧调用保留。
    """
    prefix = local_ip.rsplit(".", 1)[0]
    hosts = ["%s.%d" % (prefix, i) for i in range(1, 255)]
    hosts = [h for h in hosts if h != local_ip]

    results = []
    sel = selectors.DefaultSelector()
    pending = {}
    start = time.time()
    deadline = start + timeout

    def found(host, ms):
        results.append((host, ms))
        if on_found is not None:
            on_found(host, ms)

    try:
        for host in hosts:
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.setblocking(False)
            try:
                rc = s.connect_ex((host, port))
            except OSError:
                s.close()
                continue
            if rc == 0:
                found(host, int((time.time() - start) * 1000))
                s.close()
                continue
            if rc in _PENDING_CONNECT_ERRNOS:
                try:
                    sel.register(s, selectors.EVENT_WRITE, host)
                    pending[s] = host
                except Exception:
                    s.close()
            else:
                s.close()

        while pending:
            remain = deadline - time.time()
            if remain <= 0:
                break
            events = sel.select(remain)
            if not events:
                break
            for key, _mask in events:
                s = key.fileobj
                host = key.data
                try:
                    err = s.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR)
                except OSError:
                    err = 1
                if err == 0:
                    found(host, int((time.time() - start) * 1000))
                pending.pop(s, None)
                try:
                    sel.unregister(s)
                except Exception:
                    pass
                s.close()
    finally:
        for s in list(pending):
            try:
                sel.unregister(s)
            except Exception:
                pass
            try:
                s.close()
            except Exception:
                pass
        try:
            sel.close()
        except Exception:
            pass

    results.sort(key=lambda x: x[1])
    return results


def candidate_scan_ips(extra_ips=()):
    """给「广播发现失败」后的 TCP 扫描准备候选网段。

    带上填入的地址和所有本机 IPv4（跳过 Tailscale 的 100.64.0.0/10，
    那里按 /24 扫描没有意义）。去重，保留顺序。
    """
    if isinstance(extra_ips, str):
        extra_ips = [extra_ips]
    out = []
    seen = set()
    for ip in list(extra_ips) + list_local_ips():
        if not ip or ip.count(".") != 3:
            continue
        parts = ip.split(".")
        if any(not p.isdigit() for p in parts):
            continue
        if parts[0] == "100" and 64 <= int(parts[1]) <= 127:
            continue
        key = ".".join(parts[:3])
        if key in seen:
            continue
        seen.add(key)
        out.append(ip)
    return out


def scan_subnets(bases, port=PHONE_ADB_PORT, timeout=0.35, on_found=None):
    """依次扫描多个 /24 网段，找到第一个有结果的网段就停。"""
    results = []
    seen = set()
    for ip in bases:
        if not ip or ip.count(".") != 3:
            continue
        key = ip.rsplit(".", 1)[0]
        if key in seen:
            continue
        seen.add(key)
        got = scan_subnet(ip, port=port, timeout=timeout, on_found=on_found)
        results.extend(got)
        if got:
            break
    results.sort(key=lambda x: x[1])
    return results


def scan_subnets_async(bases, done_cb, port=PHONE_ADB_PORT, on_found=None):
    def run():
        try:
            res = scan_subnets(bases, port=port, on_found=on_found)
        except Exception as exc:
            print("扫描失败:", exc)
            res = []
        done_cb(res)

    t = threading.Thread(target=run)
    t.daemon = True
    t.start()
    return t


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
