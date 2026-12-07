# VCam Bridge 模块

系统级虚拟摄像头：在 **cameraserver** 进程里替换相机帧，让任何走标准 Camera2 /
Camera3 的 App（系统相机、微信扫一扫、扫码类 App……）看到的是**电脑画面**。
全程不 Hook 微信等 App 进程，App 侧零痕迹、无需 Xposed。

- 注入库 `libvcam.so`：hook `AidlCamera3Device` 的回调层（`processCaptureResult`，为主）
  与流层（`queueBuffer`，兜底）。回调层能拿到就替换，拿不到自动降级到流层。
- 帧来源：`bin/vcam_recv.js` 监听固定端口 **8400**，接收 PC 主动推来的 I420 帧，
  原子写入 `FRAME=/data/misc/cameraserver/vcam_frame.i420`
  （16 字节头：`VCAM` + w + h + fmt=1，之后紧排 Y/U/V）。
  选这个目录是因为它属主就是 cameraserver，注入库读自己的数据目录天然被 SELinux 允许。
- 收帧服务是**独立进程**：网络代码崩了最多画面停住，不会连带 cameraserver 把
  所有人相机搞黑。

> 这个目录只负责「开机怎么把上面这些跑起来」。库和注入器的源码在 `../native/`，
> PC 端在 `../pc/`。

---

## 目录结构

```
/data/adb/modules/vcam_bridge/
├── service.sh              开机 late_start 阶段以 root 执行：起收帧服务 + 起看门狗
├── post-fs-data.sh         开机早期：persist.vcam.enable 缺省时补 1
├── module.prop             模块元数据
├── sepolicy.rule           SELinux 规则（**改了必须重启才生效**）
├── customize.sh            安装脚本
└── bin/
    ├── vcam_inject         ptrace 注入器（CI 构建产物）
    ├── vcam_recv.js        收帧服务（node，监听 8400）
    └── vcam_ctl.sh         手动控制：start / stop / status / restart
```

模块装好后 `/system/lib64/libvcam.so` 由 KernelSU/Magisk 挂载进来，
`/data/adb/modules/vcam_bridge/disable` 存在即「模块被禁用」（此时 service.sh
不会执行、库也不会挂载）。

---

## 快速开始

1. **装模块**（KernelSU/Magisk 里从 zip 安装）→ **重启**
   （`sepolicy.rule` 只在开机时合并，第一次装必须重启）。

2. **在 PC 上起推流服务**（`../pc/server.py`，默认端口 8000）：

   ```bash
   python3 server.py --port 8000 --mode stream --fps 15
   ```

3. **告诉手机 PC 在哪**（手机与 PC 要在同一网络 / Tailscale 互通）：

   ```bash
   # 不需要在手机上配置电脑地址！
   # 方向是「电脑主动连手机」，PC 上填手机的 IP 即可
   ```

4. **起链路并看状态**：

   ```bash
   su -c '/data/adb/modules/vcam_bridge/bin/vcam_ctl.sh start'
   su -c '/data/adb/modules/vcam_bridge/bin/vcam_ctl.sh status'
   ```

5. 打开相机 → 应该看到 PC 画面（等比缩放、居中、四周黑边，**不拉伸**，
   因为二维码被拉伸会明显降低识别率）。

> `status` 的结论行是给「一眼判断」用的：`[健康]` 表示注入在位、看门狗在跑、
> 收帧服务在跑、共享帧在 10 秒内更新过；`[异常]` 会直接列出哪一环断了。

---

## 手动启停：`vcam_ctl.sh`

全部子命令都需要 root（读 `/proc/<cameraserver>/maps`、ptrace、停后台进程）。

```bash
CTL=/data/adb/modules/vcam_bridge/bin/vcam_ctl.sh

su -c "$CTL start"     # 启动看门狗 + 收帧服务（等同开机流程，不用重启）
su -c "$CTL stop"      # 停掉看门狗 + 收帧服务
su -c "$CTL status"    # cameraserver pid、是否已注入、看门狗 pid、收帧服务 pid、监听端口、共享帧时间戳
su -c "$CTL restart"   # 先 stop 再 start
```

`status` 的输出长这样（示例）：

```
VCam Bridge 状态
  模块目录    : /data/adb/modules/vcam_bridge
  模块状态    : 已启用
  ── 注入链路 ──
  cameraserver: pid 1421（运行中）
  注入状态    : 已注入（/proc/1421/maps 里 libvcam 命中 6 项）
  看门狗      : pid 9412（运行中，每 3s 轮询）
  收帧服务    : pid 9418（运行中，监听 8400）
  PC 地址     : 100.82.1.5:8000
  共享帧      : 存在，1820448 字节（约 1777 KB），2 秒前更新
  监听地址    : 0.0.0.0:8400（等电脑推过来）
  ── 开关属性 ──
  persist.vcam.enable    = 1
  persist.vcam.verbose   = 0
  （电脑地址不再需要在手机上配置）
  persist.vcam.rot.1 = 270
  persist.vcam.mir.1 = 1
  ── 最近日志（/data/adb/vcam_bridge.log）──
    2026-12-07 02:31:05 cameraserver pid=1421（上次 无），准备注入
    2026-12-07 02:31:06 注入成功 pid=1421（rc=0，耗时 1s，maps 中已出现 libvcam）
    ...
  结论        : [健康] 注入在位、看门狗在跑、收帧服务在跑、帧在更新
```

几个容易踩的点：

- **`stop` 之后相机不会立刻回到真实画面。** `libvcam` 已经进了 cameraserver 的
  地址空间，没法卸载；共享帧不再更新，画面会停在最后一帧。
  想让相机立刻回到真实画面：`su -c 'setprop persist.vcam.enable 0'`（立即生效，
  不用重启，看门狗和收帧服务可以继续跑）。
- **`stop` 只 kill 看门狗 shell 本身，不打进程组**：它可能正卡在 `vcam_inject`
  的 ptrace 里，整组信号会让 cameraserver 停在 stopped 状态（表现为相机全黑）。
- **模块被禁用时 `start` 会拒绝执行**并告诉你先 `rm -f .../disable` 再重启：
  禁用状态下 `/system/lib64/libvcam.so` 根本没挂载，注入必然失败。

---

## 需要设置哪些属性

| 属性 | 默认 | 说明 |
|---|---|---|
| ~~`persist.vcam.pc`~~ | — | **已不需要**。方向反转后由电脑主动连手机，PC 地址不再写进手机。 |
| `persist.vcam.enable` | `1` | 总开关。`0` 时 hook 仍在，但**不改帧** → 相机恢复真实画面。改完立即生效。 |
| `persist.vcam.rot.<id>` | 无（=0） | 按摄像头 ID 单独指定**顺时针旋转**角度：`0` / `90` / `180` / `270`。例如 `persist.vcam.rot.1 = 270`。 |
| `persist.vcam.mir.<id>` | 无（=0） | 按摄像头 ID 单独指定**水平镜像**：`0` / `1`。例如 `persist.vcam.mir.1 = 1`。 |
| `persist.vcam.verbose` | `0` | `1` 时在 logcat 里打印每次调用的细节（排查用，会刷屏）。 |

`<id>` 是相机 ID（`0`/`1`/`2`/`3`…，本机 `1` 是前置）。**未配置的摄像头
（包括所有后置）一律 0°、不镜像**，不会被影响。`rot`/`mir` 是每帧现读的，
改完下一帧就生效，不需要重启。

典型设置（前置竖拍正立）：

```bash
su -c 'setprop persist.vcam.rot.1 270'
su -c 'setprop persist.vcam.mir.1 1'
```

清掉某项、回到默认：

```bash
su -c 'resetprop --delete persist.vcam.rot.1'
```

---

## 日志

| 文件 | 内容 |
|---|---|
| `/data/adb/vcam_bridge.log` | service.sh / 看门狗 / 注入器输出。**超过 256 KB 自动截断为最近 128 KB**（每轮巡检时检查），不会无限增长。 |
| `/data/adb/vcam_recv.log` | 收帧服务输出（电脑连接、收帧数、断开记录）。 |

```bash
su -c 'tail -n 50 /data/adb/vcam_bridge.log'
su -c 'tail -n 50 /data/adb/vcam_recv.log'

# 注入库在 cameraserver 里的实时日志（画面替换是否真的发生）
logcat -s VCamNative:V

# 收帧服务的连接与收帧统计
curl -s http://127.0.0.1:8001/status
```

正常启动的日志大概是：

```
=== vcam_bridge service.sh 启动（uid=0，目录 /data/adb/modules/vcam_bridge）===
开关：enable=1 pc=100.82.1.5:8000
收帧服务已启动 pid=9418（监听 0.0.0.0:8400，日志 /data/adb/vcam_recv.log）
看门狗已拉起 pid=9412（setsid 独立会话）
=== service.sh 收工（收帧服务与看门狗已在独立会话里继续跑）===
看门狗启动 pid=9412（独立会话，轮询 3s，日志上限 262144B）
cameraserver pid=1421（上次 无），准备注入
  inj| libvcam 已加载 ...
注入成功 pid=1421（rc=0，耗时 1s，maps 中已出现 libvcam）
```

> 日志里出现「日志超过 262144 字节，已截断为最近 131072 字节」是正常现象，
> 说明自截断生效了。

---

## 守护逻辑（为什么不会再「重启后不注入」）

旧版是 `while true; do ...; done &` + 失败 3 次就 `break`，两个坑：

1. init 环境下这种「只靠 `&` 后台化」的循环会随 service.sh 退出被一起回收，
   于是 cameraserver 重启一次以后就再也没人注入；
2. 手机开机时 cameraserver 常常比 service.sh 起得慢，注入失败 3 次看门狗就
   永久退出了，只能手动救。

新版：

- 看门狗由 **`setsid`** 拉起，处在独立会话里，不随 service.sh 退出；
  没有 `setsid` 时退化到 `nohup` 并在日志里警告。看门狗 pid 写在
  `/data/adb/vcam_bridge.watchdog.pid`（收帧服务同理 `.recv.pid`），
  `vcam_ctl.sh` 靠它精确启停，并且会校验 `/proc/<pid>/cmdline`，
  防 pid 复用认错进程。
- **每 3 秒**：取 `pidof cameraserver`，pid 变了、或
  `grep -q libvcam /proc/<pid>/maps` 不成立，就重新注入。判据是 maps 里
  有没有 `libvcam`（事实），不是去匹配注入器的输出文字。
- **连续失败退避**：3 → 5 → 10 → 20 → 30 → 60 秒，之后一直 60 秒重试，
  **永不放弃**（旧版失败 3 次就 `break`，那才是「开机后不再注入」的元凶之一）。
  退避期间若发现 cameraserver 换了 pid，会立刻结束等待、马上重注；但连续失败
  已达 3 次时不提前重试 —— 那时候最可能的原因就是我们的注入把它弄崩了，
  提前重试会变成「注入 → 崩 → 注入」的循环。
- 顺带巡检收帧服务（约每 30 秒）：node 挂了会重新拉起
  `persist.vcam.pc` 时才管。
- 日志超 256 KB 自动截断（见上）。

---

## 常见问题

| 现象 | 先查什么 |
|---|---|
| `status` 说「未注入」，看门狗在跑 | `tail -n 50 /data/adb/vcam_bridge.log` 看注入器报错；确认 `sepolicy.rule` 已随**重启**生效；确认注入器/库是匹配当前 ROM 的 CI 产物。 |
| 注入了但相机是绿的 / 停住 | 共享帧没更新：看 `/data/adb/vcam_recv.log` 有没有「电脑已连接」。注意 libvcam 读不到帧时会画纯绿。同时确认 PC 端填了正确的手机 IP、且能连上 8400。 |
| 画面方向不对 | 配 `persist.vcam.rot.<id>` / `persist.vcam.mir.<id>`（见上），改完下一帧生效。 |
| 相机 App 里画面卡住、`start`/`stop` 都没反应 | `vcam_ctl.sh restart`；仍不行就重启 cameraserver：`su -c 'setprop ctl.restart cameraserver'`，看门狗会自动重注。 |
| 模块「已禁用」但还要用 | 删掉 `/data/adb/modules/vcam_bridge/disable` 后重启（禁用时库没挂载，注入必然失败）。 |
| 拉了流但微信扫不出码 | 确认没有被拉伸（等比+黑边）、二维码别太小；`persist.vcam.verbose 1` 看替换是否每帧都发生。 |

---

## 彻底卸载

```bash
CTL=/data/adb/modules/vcam_bridge/bin/vcam_ctl.sh

# 1) 先停进程，避免模块目录被删后还在跑
su -c "$CTL stop"

# 2) 清掉我们加的持久属性（resetprop 由 KernelSU/Magisk 提供）
su -c 'resetprop --delete persist.vcam.pc'
su -c 'resetprop --delete persist.vcam.enable'
su -c 'resetprop --delete persist.vcam.verbose'
su -c 'resetprop --delete persist.vcam.rot.1'     # 你有配过哪些就清哪些
su -c 'resetprop --delete persist.vcam.mir.1'

# 3) 删模块目录与运行期文件
su -c 'rm -rf /data/adb/modules/vcam_bridge'
su -c 'rm -f /data/adb/vcam_bridge.log /data/adb/vcam_recv.log \
              /data/adb/vcam_bridge.watchdog.pid /data/adb/vcam_bridge.feed.pid \
              /data/misc/cameraserver/vcam_frame.i420'

# 4) 重启
su -c reboot
```

说明：

- `libvcam` 无法从 cameraserver 里卸载，**必须重启**才能真正回到原始相机；
  重启后模块目录已删，`service.sh` 不会再跑，也没有东西挂载 `libvcam.so`。
- 如果 `resetprop` 不存在（老 Magisk 精简版），至少执行
  `su -c 'setprop persist.vcam.enable 1'`：残留属性本身无害
  （没有模块时没人读它们），但留着会让人误以为还生效。
- 只是想**暂停**而不是卸载：`su -c 'setprop persist.vcam.enable 0'`（立即回到
  真实画面，随时 `setprop persist.vcam.enable 1` 恢复）。

---

## 打包注意（维护者）

模块的 `bin/` 下有三个脚本，打包时必须都进 zip：

```yaml
cp module/bin/vcam_recv.js  "$M/bin/vcam_recv.js"    # 收帧服务（当前使用）
cp module/bin/vcam_ctl.sh   "$M/bin/vcam_ctl.sh"     # 手动控制
cp module/bin/vcam_feed.js  "$M/bin/vcam_feed.js"    # 旧版拉流（保留以便回退）
```

`customize.sh` 已经 `unzip 'bin/*'` 并 `chmod 0755`，所以只要文件进了 zip 就
能正常安装；没进 zip 时安装脚本只提示、不中断。

> 曾经的疏漏：`vcam_ctl.sh` 加进来时忘了同步 CI，导致装到手机上只有两个脚本。
> 改动 `bin/` 之后务必回头检查 `.github/workflows/build.yml` 的打包步骤。
