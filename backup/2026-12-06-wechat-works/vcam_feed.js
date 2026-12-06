#!/data/adb/ksu/bin/node
/**
 * VCam Bridge —— 手机侧帧拉取器（模块内置，root 运行）
 *
 * 职责：
 *   1. 从 PC 的 /frame.yuv 拉原始 I420（PC 端 server.py 已实现该端点）
 *   2. 原子写入 /data/misc/cameraserver/vcam_frame.i420
 *      —— 选这个目录是因为它属主就是 cameraserver（上下文 oplus_algo_data_file），
 *         libvcam 在 cameraserver 进程里读自己的数据目录天然被 SELinux 允许，
 *         不需要额外 sepolicy，也不需要重启。
 *   3. 顺带在 :8001 起一个本机 HTTP 端点，方便调试（curl 就能看到当前帧）
 *
 * 为什么要独立进程而不是塞进 libvcam：
 *   网络代码一旦有 bug 会连带崩掉 cameraserver，所有 App 的相机全黑。
 *   独立进程崩了最多画面不变。
 *
 * 用法：
 *   node vcam_feed.js --pc 192.168.1.10:8000 --port 8001 --fps 25
 *   或读系统属性 persist.vcam.pc
 */

'use strict'

const fs = require('node:fs')
const http = require('node:http')
const { execFileSync } = require('node:child_process')

// ---------------------------------------------------------------- 配置

function arg(name, def) {
  const i = process.argv.indexOf(`--${name}`)
  return i >= 0 && process.argv[i + 1] ? process.argv[i + 1] : def
}

function prop(key, def) {
  try {
    const v = execFileSync('getprop', [key], { encoding: 'utf8', timeout: 1000 }).trim()
    return v === '' ? def : v
  } catch {
    return def
  }
}

const OUT = '/data/misc/cameraserver/vcam_frame.i420'
const TMP = `${OUT}.tmp`
const PC = arg('pc', prop('persist.vcam.pc', '127.0.0.1:8000'))
const PORT = Number(arg('port', '8001'))
const FPS = Math.max(1, Math.min(60, Number(arg('fps', '25'))))
const INTERVAL = Math.floor(1000 / FPS)

// ---------------------------------------------------------------- 状态

let latest = null          // 最近一帧完整数据（含 16 字节头）
let seq = 0                // 成功拉取的帧数
let failures = 0           // 连续失败次数
let lastError = ''
let lastOkAt = 0

function log(...a) {
  const t = new Date().toISOString().slice(11, 19)
  console.log(`${t} ${a.join(' ')}`)
}

// ---------------------------------------------------------------- 拉帧

const net = require('node:net')

/**
 * 单连接持续收帧。
 *
 * 为什么不用 fetch：每次 HTTP 请求都要新建 TCP，走 DERP 中继时握手约 1.5 秒，
 * 实测只有 0.47fps。改成一条长连接后，带宽成为唯一瓶颈（本地 26fps）。
 *
 * 协议：服务端不停写 [16 字节头][I420 数据]，客户端按头里的 w/h 算长度切帧。
 */
function streamLoop() {
  const [host, portStr] = PC.split(':')
  const port = Number(portStr || '8000')
  let stopped = false

  const connect = () => {
    if (stopped) return
    const sock = net.connect({ host, port }, () => {
      sock.write(`GET /stream.yuv HTTP/1.1\r\nHost: ${host}:${port}\r\nConnection: keep-alive\r\n\r\n`)
      log(`已连接 ${host}:${port}/stream.yuv`)
      failures = 0
    })
    let buf = Buffer.alloc(0)
    let headerPassed = false

    sock.on('data', (chunk) => {
      buf = buf.length === 0 ? chunk : Buffer.concat([buf, chunk])

      if (!headerPassed) {
        // 跳过 HTTP 响应头
        const idx = buf.indexOf('\r\n\r\n')
        if (idx < 0) return
        buf = buf.subarray(idx + 4)
        headerPassed = true
      }

      for (;;) {
        if (buf.length < 16) return
        if (buf.toString('ascii', 0, 4) !== 'VCAM') {
          // 流错位：丢掉一个字节重新找
          buf = buf.subarray(1)
          continue
        }
        const w = buf.readUInt32LE(4)
        const h = buf.readUInt32LE(8)
        const fmt = buf.readUInt32LE(12)
        if (fmt !== 1 || w < 16 || h < 16 || w > 4096 || h > 4096) {
          buf = buf.subarray(1)
          continue
        }
        const need = 16 + w * h + (w >> 1) * (h >> 1) * 2
        if (buf.length < need) return

        const frame = buf.subarray(0, need)
        buf = buf.subarray(need)
        try {
          fs.writeFileSync(TMP, frame)
          fs.renameSync(TMP, OUT)
          latest = frame
          lastOkAt = Date.now()
          seq += 1
          if (seq === 1 || seq % 100 === 0) {
            log(`已收 ${seq} 帧  ${w}x${h}  ${(need / 1024).toFixed(0)}KB`)
          }
        } catch (e) {
          lastError = e.message
        }
      }
    })

    sock.on('error', (e) => {
      failures += 1
      lastError = e.message
      if (failures === 1 || failures % 10 === 0) {
        log(`连接失败 x${failures}: ${e.message}（PC=${PC}）`)
      }
    })

    sock.on('close', () => {
      if (stopped) return
      failures += 1
      setTimeout(connect, 1000)
    })
  }

  connect()
  return () => { stopped = true }
}

async function pullOnce_removed() {
  const url = `http://${PC}/frame.yuv`
  const res = await fetch(url, { signal: AbortSignal.timeout(3000) })
  if (!res.ok) throw new Error(`HTTP ${res.status}`)
  const buf = Buffer.from(await res.arrayBuffer())
  if (buf.length < 16) throw new Error(`太短 ${buf.length}`)
  if (buf.toString('ascii', 0, 4) !== 'VCAM') throw new Error('magic 不对')
  const w = buf.readUInt32LE(4)
  const h = buf.readUInt32LE(8)
  const fmt = buf.readUInt32LE(12)
  const expect = 16 + w * h + (w >> 1) * (h >> 1) * 2
  if (buf.length < expect) throw new Error(`长度不足 ${buf.length} < ${expect}`)
  if (fmt !== 1) throw new Error(`格式未知 ${fmt}`)

  // 原子替换：写临时文件再 rename，读方永远看到完整帧
  fs.writeFileSync(TMP, buf)
  fs.renameSync(TMP, OUT)

  latest = buf
  lastOkAt = Date.now()
  seq += 1
  if (failures > 0) {
    log(`恢复连接（此前连续失败 ${failures} 次）`)
    failures = 0
  }
  if (seq === 1 || seq % 250 === 0) {
    log(`已拉取 ${seq} 帧  ${w}x${h}  ${(buf.length / 1024).toFixed(0)}KB`)
  }
}

async function loop() {
  for (;;) {
    const t0 = Date.now()
    try {
      await pullOnce()
    } catch (e) {
      failures += 1
      lastError = e.message
      // 失败不刷屏：每 25 次报一次
      if (failures === 1 || failures % 25 === 0) {
        log(`拉取失败 x${failures}: ${e.message}（PC=${PC}）`)
      }
    }
    const spent = Date.now() - t0
    await new Promise((r) => setTimeout(r, Math.max(0, INTERVAL - spent)))
  }
}

// ---------------------------------------------------------------- 调试端点

function serve() {
  const server = http.createServer((req, res) => {
    if (req.url === '/status') {
      const body = JSON.stringify({
        pc: PC, fps: FPS, seq, failures, lastError,
        lastOkAt,
        hasFrame: latest !== null,
        bytes: latest ? latest.length : 0,
      }, null, 2)
      res.writeHead(200, { 'content-type': 'application/json' })
      res.end(body)
      return
    }
    if (req.url === '/frame.yuv') {
      if (latest === null) {
        res.writeHead(503)
        res.end('no frame yet')
        return
      }
      res.writeHead(200, { 'content-type': 'application/octet-stream', 'content-length': latest.length })
      res.end(latest)
      return
    }
    res.writeHead(404)
    res.end('GET /frame.yuv | /status')
  })
  server.on('error', (e) => log(`HTTP 端点启动失败: ${e.message}`))
  server.listen(PORT, '127.0.0.1', () => log(`调试端点 http://127.0.0.1:${PORT}/frame.yuv`))
}

// ---------------------------------------------------------------- 启动

log(`启动：PC=${PC} 目标=${OUT}（单连接流模式）`)
serve()
streamLoop()
process.on('SIGTERM', () => process.exit(0))
process.on('SIGINT', () => process.exit(0))
