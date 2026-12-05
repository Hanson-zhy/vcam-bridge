# VCam Bridge

> 让**电脑的画面**成为**手机摄像头看到的画面**。
> 微信扫一扫里看到的不是真实摄像头，而是电脑屏幕上的二维码。

## 目标与约束

| 要求 | 做法 |
|---|---|
| 不 Hook 微信进程 | Hook 点选在 `cameraservice`（系统相机服务），微信进程里没有任何注入代码 |
| 微信检测不到 | 只替换帧的**像素内容**，格式/尺寸/时间戳/metadata 全部保持原样 |
| 纯局域网 | PC 起 HTTP 服务，手机端按 IP 拉帧，不依赖公网 |
| 不套开源项目 | PC 端与手机端代码全部自写 |

## 原理

```
PC 端 (Python)                         手机
┌──────────────────┐            ┌──────────────────────────────┐
│ 截屏 → JPEG      │  HTTP      │ cameraserver                 │
│ :8000/frame.jpg  │ ─────────► │  ↓ processCaptureResult      │
└──────────────────┘            │  ↓ 换掉 buffer 里的像素      │
                                │  ↓                           │
                                │ 微信扫一扫 ◄── 标准 Camera2   │
                                └──────────────────────────────┘
```

微信的扫码引擎 `libQBar.so` 是纯 OpenCV 解码器（`QBarDecode::ScanImage712(unsigned char*, int, int)`），
**完全不引用相机 API**。取帧在 Java 层走标准 Camera2，因此必经 `libcameraservice.so`。
在那里换帧，微信拿到的就是一张"合法的相机帧"。

## 目录

```
vcam/
├── pc/
│   └── server.py                  PC 端画面服务（已验证）
├── android/
│   ├── lsposed-module/            手机端 hook 模块（验证用）
│   │   └── src/main/java/com/vcam/hook/VcamHook.java
│   └── test-app/                  Camera2 预览测试 App
│       └── .github/workflows/build.yml   CI 编译 APK
├── 技术调研报告.md                 完整调研与方案对比
└── AGENTS.md → ../AGENTS.md        工作区实战手册
```

## PC 端

```bash
pip install mss pillow numpy        # 或 pip install --target=./pylibs mss pillow numpy
python3 pc/server.py --port 8000 --mode static
```

启动后终端会打印手机要填的地址：

```
本机局域网 IP : 192.168.1.23
手机端填这个  : http://192.168.1.23:8000
```

| 端点 | 用途 |
|---|---|
| `GET /frame.jpg` | 最新一帧 JPEG（**扫码场景用这个就够**） |
| `GET /stream.mjpeg` | MJPEG 推流（可选，动态画面时用） |
| `GET /status` | 状态：分辨率、帧龄、字节数 |
| `GET /capture?region=x,y,w,h` | 临时改变采集区域（调试） |
| `GET /` | 浏览器预览页 |

参数：`--mode static|stream`、`--fps`、`--region x,y,w,h`、`--image <png>`（无头环境调试）。

## 手机端

### 验证路线（快，先跑通链路）

1. 用 `test-app` 打开相机预览，确认能正常显示真实画面
2. LSPosed 模块作用域选 **`cameraserver`**（不是微信）
3. PC 端开着，手机端 hook 从 `http://<PC_IP>:8000/frame.jpg` 拉帧
4. 测试 App 预览里应出现电脑画面

### 成品路线

Hook 点（`libcameraservice.so`）：

```
0x3a3a40  android::AidlCamera3Device::AidlCameraDeviceCallbacks::processCaptureResult
0x3b8b40  android::AidlCamera3OfflineSession::AidlCameraDeviceCallbacks::processCaptureResult
```

正式版走 Magisk 模块替换 `libcameraservice.so`（或 KernelSU + 自写注入器），
不依赖 LSPosed，系统级生效，微信侧完全无痕。

## 已验证 / 未验证

| 项 | 状态 |
|---|---|
| PC 端服务启动、`/frame.jpg` 返回正确图像 | ✅ 端到端（像素差 0.11） |
| DeepSeek 网页版 token 提取与插件登录 | ✅ 见 `../AGENTS.md` |
| `libcameraservice.so` 帧出口符号定位 | ✅ 实机 `readelf` 确认 |
| 官方 `injectCamera` 注入路线 | ❌ 本机不成立（4 个相机位全被真实相机占用） |
| 手机端 hook 替换帧 | ⏳ 待做 |

## 风险

- 替换 `libcameraservice.so` 若失败会导致**相机服务起不来（相机全挂）**
  → 只替换不删原件，备份 + 开机脚本失败自动回滚，**先在备用机测试**
- YUV 格式转换错误 → 绿屏/花屏 → 先只做一种格式，验证通过再加
- 帧率不足 → 微信扫码卡顿 → 静态图优先；流模式限帧 10–15fps
- 厂商可能校验相机服务完整性 → 备用方案：电脑显示大二维码 + 手机正常扫
