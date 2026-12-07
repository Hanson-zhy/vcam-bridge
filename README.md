# VCam Bridge

> **让电脑的画面成为手机摄像头的输入。**
>
> 微信扫一扫能扫出电脑屏幕上的二维码——不注入微信、不 Hook 微信。

| | |
|---|---|
| 设备 | 一加 Ace 5 竞速版 / PLF110，Android 17（SDK 37），MT6989，KernelSU |
| 状态 | ✅ **已验证：微信扫一扫可扫出注入的电脑画面** |
| 规模 | 885 行 C++ / 约 144 KB 动态库 / **4 个内联钩子**（回调层为主 + 流层兜底） |

详细调研与完整研究过程见 **[技术调研报告.md](技术调研报告.md)**。

---

## 关于这个项目

**这是一个学校比赛项目。** 最初的目标是让手机扫一扫能够扫到电脑上的二维码，
过程中把相机服务这条链路摸了一遍，顺手把踩过的坑都记了下来。

也正因为是比赛项目，**更新节奏取决于能力和时间**：

- 会在允许的范围内持续维护，修 bug、补文档、跟新机型的适配都会做
- 但不承诺固定周期，也不保证长期支持某些特定的 ROM 或内核版本
- 有想法、遇到问题、或者想让它支持你的机型，**欢迎提 [Issue](https://github.com/Hanson-zhy/vcam-bridge/issues)**——
  提得越具体（机型、Android 版本、日志）越容易定位

代码和文档都在仓库里，**踩坑记录比结论更完整**，
如果你也在做类似的事，那些「为什么这条路走不通」的部分可能比最终方案更有用。

### 代码是 AI 写的

**本项目的代码与文档全部由 AI 编写**（DeepSeek Harness 上的编码智能体）。
人类参与的是：

| 人的部分 | 具体做了什么 |
|---|---|
| 方向决策 | 定目标、选路线、否掉不可行的方案（比如「不 hook 微信」这条底线） |
| 真机测试 | 在手机上实际验证、截图、扫码、记录现象 |
| 纠错 | 指出 AI 判断错误的地方——这份文档里「判断 A/B/C/D（错误）」就是被纠正的过程 |
| 约束把关 | 合规边界、设备风险、演示口径 |

**AI 的部分**：读源码/反汇编、设计方案、写全部代码、写文档、跑构建、做验证脚本。

之所以单独写明，是因为这直接影响到你怎么读这个仓库：

- **结论经过真机验证，但代码风格是 AI 的**——有些地方可能不够「人类习惯」
- **踩过的坑都记下来了**，包括 AI 判断错的那些，因为那些恰恰是最容易重复踩的
- 如果你要拿去改，**先看 [技术调研报告.md](技术调研报告.md) 里的「判断 B/C/D 错误」那几节**，
  它们解释了为什么现在这么写，而不是按第一直觉写


---

## 原理

```
PC 侧                                   手机侧
┌────────────────────┐          ┌─────────────────────────────────┐
│ test_frames.py     │          │ vcam_recv.js（独立 Node 进程）   │
│ 生成 I420 帧        │ 裸 TCP   │   收帧 → 原子写入                 │
│ 裸 TCP 推流        │ ───────► │   /data/misc/cameraserver/       │
│ （电脑主动连手机）  │          │     vcam_frame.i420              │
└────────────────────┘          │          ↓ mmap                  │
                                │ libvcam.so（注入 cameraserver）   │
                                │   三个流输出钩子 → paint()        │
                                │          ↓                       │
                                │ 微信 ScanView.onPreviewFrame      │
                                │   → QBar 解码 → 扫码成功          │
                                └─────────────────────────────────┘
```

微信扫码时同时存在两路流：

| 流 | 格式 | 用途 | 我们 |
|---|---|---|---|
| 常驻预览 | `0x1000`（MTK UFBC 私有） | 上屏显示 | **原样放行** |
| 抓帧分析 | `0x23`（YUV_420_888） | 交给 `onPreviewFrame` 解码 | **替换成电脑画面** |

预览画面仍是真实世界，**被接管的是解码流**。这也意味着：
用纸挡住手机摄像头，微信照样能扫出电脑上的二维码。

---

## 当前实现范围

**能写**：`0x23`（YUV_420_888）、`0x11`（NV21）、`YV12`

**不能写**：`0x1000`（MTK UFBC，硬件级封闭，已实测八条路径全部失败，见报告 §五）

---

## 快速开始

### 1. PC 侧起帧源

```bash
pip install --target=./.dsh-temp/pylibs segno opencv-python-headless
PYTHONPATH=./.dsh-temp/pylibs python3 pc/test_frames.py --port 8040 --qr pc/qr/user_qr.png
```

端点：

| 端点 | 说明 |
|---|---|
| `/frame.yuv` | 单帧，16 字节头 + I420 |
| `/stream.yuv` | 单连接持续流（推荐，实测本地 26 fps） |
| `/status` | 状态与帧率 |

帧格式（小端）：

```
[0:4]   "VCAM"
[4:8]   width   u32
[8:12]  height  u32
[12:16] format  u32 = 1 (I420)
[16:]   Y(w*h) + U(w/2*h/2) + V(w/2*h/2)，紧排
```

### 2. 部署注入库

```bash
D=<手机IP>:5555
adb -s $D push libvcam.so /data/local/tmp/libvcam.so
adb -s $D shell su -c 'umount /system/lib64/libvcam.so 2>/dev/null; \
  chcon u:object_r:system_file:s0 /data/local/tmp/libvcam.so; \
  mount --bind /data/local/tmp/libvcam.so /system/lib64/libvcam.so'
adb -s $D shell su -c 'setprop ctl.stop cameraserver; setprop ctl.start cameraserver'
```

> 需要用 GitHub Actions 构建产物：仓库 `Hanson-zhy/vcam-bridge` 的
> `vcam-module` artifact。见 §构建。

### 3. 注入到 cameraserver

```bash
P=$(adb -s $D shell pidof cameraserver)
adb -s $D shell su -c "/data/adb/modules/vcam_bridge/bin/vcam_inject $P /system/lib64/libvcam.so"
```

cameraserver 重启后注入会失效，生产中依赖看门狗（模块 `service.sh` 或
`module/bin/watchdog.sh`，用 `setsid` 启动才能脱离 adb shell 存活）。

### 4. 手机侧起收帧服务

```bash
# 不需要在手机上配置电脑地址：电脑会主动连手机的 8400 端口
adb -s $D shell su -c '/data/adb/modules/vcam_bridge/bin/vcam_ctl.sh start'
adb -s $D shell su -c '/data/local/tmp/startfeed2.sh'
```

### 5. 验证

打开系统相机 → 应看到 PC 画面（等比缩放、带黑边）。
打开微信扫一扫 → 应能扫出 PC 上的二维码。

```bash
adb -s $D logcat -s VCamNative:V
```

正常日志：

```
已安装 target=... × 3
0x1000 放行（UFBC 私有格式，不做任何处理）
发现流: 2340x1080 fmt=0x23
共享帧已贴入第 1 帧：源 480x360 → 目标 2340x1080（等比 1440x1080，黑边 左右450）
```

---

## 运行期开关

| 属性 | 默认 | 说明 |
|---|---|---|
| `persist.vcam.enable` | 1 | 总开关，0 时只挂钩不修改 |
| `persist.vcam.verbose` | 0 | 详细日志 |
| ~~`persist.vcam.pc`~~ | — | **已不需要**（方向反转） |

```bash
adb shell su -c 'setprop persist.vcam.enable 0'   # 临时关闭画面替换
```

---

## 目录

```
vcam/
├── native/
│   ├── vcam.cpp                注入库（885 行，回调层为主 + 流层兜底）
│   └── CMakeLists.txt
├── inject/
│   └── vcam_inject.c           ptrace 注入器
├── module/                     KernelSU 模块
│   ├── bin/vcam_recv.js        手机侧收帧服务（监听 8400）
│   ├── bin/watchdog.sh         cameraserver 重启后自动重新注入
│   └── service.sh
├── pc/
│   ├── server.py               PC 端推流服务
│   ├── test_frames.py          测试帧源（二维码 + 时钟 + 心跳条）
│   └── qr/                     二维码素材
├── backup/                     关键版本存档
├── docs/                       验证记录
├── 技术调研报告.md              完整调研 + 研究过程 + 被推翻的判断及原理
└── AGENTS.md → ../AGENTS.md     工作区实战手册
```

---

## 构建

GitHub Actions 交叉编译（`.github/workflows/`）：

```bash
git push origin main          # 触发构建
# 产物：vcam-module artifact（含 libvcam.so + 模块文件）
```

也可本地构建（需 Android NDK）：

```bash
export ANDROID_NDK_HOME=<ndk 路径>
cd native && cmake -B build -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 && cmake --build build
```

---

## 版本存档

| 标签 | 说明 |
|---|---|
| `clean-verified-2026-12-06` | 682 行的流层版本（历史，微信扫码已验证） |
| `wechat-scan-works-2026-12-06` | 含全部实验代码的研究版（1665 行） |

回退：

```bash
git checkout clean-verified-2026-12-06
git checkout backup/research-version
```

---

## 已知限制

| 限制 | 说明 |
|---|---|
| 上屏流无法替换 | `0x1000` 硬件级封闭；屏幕上显示什么取决于 App 的流组合（详见调研报告 §3.1） |
| 帧率受网络影响 | Tailscale DERP 中继约 600 KB/s；局域网直连无此问题 |
| 前置摄像头方向 | 前置通常需 270° 旋转 + 镜像，当前未处理 |
| SELinux 需按规则放行 | 六条规则见调研报告 §6.4；Enforcing 下可用（`ksud sepolicy apply` 热加载验证） |
| cameraserver 重启后需重新注入 | 由看门狗兜底 |

---

## 合规边界

- 不修改微信任何文件、不注入微信进程、不 Hook 微信
- 只修改 `cameraservice` 这一个系统组件的行为
- 反汇编/反编译只用于**理解行为**，不复制任何厂商或第三方代码
- 仓库内不含任何厂商二进制
