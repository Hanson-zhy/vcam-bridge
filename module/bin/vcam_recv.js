#!/data/adb/ksu/bin/node
/*
 * VCam 收帧服务（手机端，作为服务端）
 *
 * 方向：电脑主动连过来，往这里推帧。
 * 为什么反着来：电脑的 IP 经常变（换网络、DHCP 重分配），
 * 而手机地址相对固定；让「地址不稳定的一方」当客户端，
 * 只需要在电脑上改一个 IP，不用每次都去手机上改配置。
 *
 * 协议（与 pc 端一致，只是方向相反）：
 *   [16 字节头 "VCAM"|w|h|fmt=1] + Y 平面 + U 平面 + V 平面
 *
 * 落盘：写临时文件再 rename()，保证读取方（cameraserver 里的注入库）
 * 永远读到完整帧，不会读到半帧。
 */

const net = require('node:net');
const fs = require('node:fs');
const dgram = require('node:dgram');

const PORT = Number(process.env.VCAM_PORT || 8400);
const DISCOVERY_PORT = Number(process.env.VCAM_DISCOVERY_PORT || 8401);
const DISCOVERY_MAGIC = 'VCAM_DISCOVER_V1';
const OUT = '/data/misc/cameraserver/vcam_frame.i420';
const TMP = '/data/misc/cameraserver/vcam_frame.i420.tmp';
const LOG = '/data/adb/vcam_recv.log';

let frames = 0;
let lastLog = 0;
let lastError = '';

function log(msg) {
  const line = new Date().toISOString().substring(11, 19) + ' ' + msg + '\n';
  try {
    fs.appendFileSync(LOG, line);
  } catch (e) { /* 日志失败不影响主流程 */ }
}

function parseFrom(buf) {
  for (;;) {
    if (buf.length < 16) return buf;
    if (buf.toString('ascii', 0, 4) !== 'VCAM') {
      // 流错位：丢一个字节重新找魔数
      buf = buf.subarray(1);
      continue;
    }
    const w = buf.readUInt32LE(4);
    const h = buf.readUInt32LE(8);
    const fmt = buf.readUInt32LE(12);
    if (fmt !== 1 || w < 16 || h < 16 || w > 4096 || h > 4096) {
      buf = buf.subarray(1);
      continue;
    }
    const need = 16 + w * h + (w >> 1) * (h >> 1) * 2;
    if (buf.length < need) return buf;

    const frame = buf.subarray(0, need);
    buf = buf.subarray(need);

    try {
      fs.writeFileSync(TMP, frame);
      fs.renameSync(TMP, OUT);
      frames += 1;
      const now = Date.now();
      if (now - lastLog > 5000) {
        lastLog = now;
        log(`已收 ${frames} 帧  ${w}x${h}  ${(need / 1024).toFixed(0)}KB`);
      }
    } catch (e) {
      lastError = e.message;
      log('写入失败: ' + e.message);
    }
  }
}

/*
 * 【安全说明】
 *
 * 当前监听 0.0.0.0:8400，即 IPv4 全接口。IPv4 地址都是内网
 * （热点 10.178.x / Tailscale 100.x / 蜂窝 CGNAT 10.86.x），公网碰不到。
 *
 * 刻意不绑 IPv6：Node 的 server.listen(PORT) 不写地址时会同时绑 ::，
 * 那会让手机那三个公网 IPv6 地址（2409:... / 240e:...）立刻可被
 * 全球扫描。**切勿把 listen 改成省略地址的形式。**
 *
 * 暂未做认证：当前是内网自用 + 短期演示，威胁面只有「同一热点内的人」。
 * 将来拓展到远程/公网时必须加认证，位置就是下面的『认证钩子』。
 * 具体后果不是设备被控，而是「画面投毒」——别人往相机里推一张
 * 自己的收款码，用户扫码就扫到攻击者的码。
 */

const server = net.createServer((sock) => {
  const peer = `${sock.remoteAddress}:${sock.remotePort}`;
  log(`电脑已连接 ${peer}`);
  let buf = Buffer.alloc(0);

  sock.on('data', (chunk) => {
    // ---------------- 认证钩子（将来加密码放这里） ----------------
    // 第一帧前先校验一个 token，不匹配就 sock.destroy() 并记日志。
    // 推荐放在帧头里（第 16 字节之后加 8 字节），这样不用新协议。
    // --------------------------------------------------------------
    buf = buf.length === 0 ? chunk : Buffer.concat([buf, chunk]);
    try {
      buf = parseFrom(buf);
    } catch (e) {
      lastError = e.message;
      log('解析异常: ' + e.message);
    }
  });

  sock.on('error', (e) => {
    lastError = e.message;
    log(`连接错误 ${peer}: ${e.message}`);
  });

  sock.on('close', () => {
    log(`电脑断开 ${peer}（本轮共收 ${frames} 帧）`);
    buf = null;
  });
});

server.on('error', (e) => {
  log('监听失败: ' + e.message);
  process.exit(1);
});

server.listen(PORT, '0.0.0.0', () => {
  log(`收帧服务已启动，监听 0.0.0.0:${PORT}，写入 ${OUT}`);
});

/*
 * UDP 发现应答（给 PC 端控制台用）
 *
 * PC 向广播地址的 8401 端口发送 "VCAM_DISCOVER_V1"，这里原样回一个
 * "VCAM_HERE_V1 <PORT>"，PC 直接拿到手机 IP，不用再扫 254 个地址。
 * 只认精确的探测串，其他包一律不回（不做出站放大）。
 * 同样只绑 IPv4，避免经公网 IPv6 暴露。
 */
const discovery = dgram.createSocket({ type: 'udp4', reuseAddr: true });
discovery.on('message', (msg, rinfo) => {
  if (msg.length !== DISCOVERY_MAGIC.length) return;
  if (msg.toString('ascii') !== DISCOVERY_MAGIC) return;
  const reply = Buffer.from('VCAM_HERE_V1 ' + PORT);
  discovery.send(reply, rinfo.port, rinfo.address, () => {});
});
discovery.on('error', (e) => {
  log('发现服务异常: ' + e.message);
});
discovery.bind(DISCOVERY_PORT, '0.0.0.0', () => {
  log('发现服务已启动，监听 UDP 0.0.0.0:' + DISCOVERY_PORT);
});

process.on('SIGTERM', () => {
  try { discovery.close(); } catch (e) {}
  server.close(); process.exit(0);
});
process.on('SIGINT', () => {
  try { discovery.close(); } catch (e) {}
  server.close(); process.exit(0);
});
