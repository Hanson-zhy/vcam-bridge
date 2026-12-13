# VcamTest · 配套探针 App

> 定位：VCam 的配套测试工具，单独安装、单独运行。它测量的是相机客户端真实收到的帧。

一个**不显示画面、只测量帧**的验证 App：它是判断「cameraservice 层的帧替换到底有没有生效」的量化工具。

为什么需要它：部分机型上相机预览流拿不到替换后的帧（预览流走 0x1000，拍不到），
肉眼看预览并不总是可信；而探针 App 直接读 `ImageReader` 收到的 YUV 帧，测的是**真实到达相机客户端的数据**。

| 项 | 值 |
|---|---|
| 包名 | `com.vcam.test` |
| 版本 | 1.0（versionCode 1） |
| 采集 | camera id `0`，`YUV_420_888`，优先 1280×720，不支持则取最接近的尺寸 |
| SDK | compileSdk 35 / targetSdk 35 / minSdk 34 |
| 日志 TAG | `VcamProbe` |

## 安装

`apk/` 里放了两个已构建好的安装包，直接装就行（不必先自己编译）：

| 文件 | 体积 | 实际构成 | 什么时候用 |
|---|---|---|---|
| `apk/vcam-test-app-release.apk` | 28 KB | 单 `classes.dex`（21.7 KB / 13 个类，已剥掉行号与局部变量调试信息）；`debuggable=false` | 日常验证，装完就用 |
| `apk/vcam-test-app-debug.apk` | 40 KB | `debuggable=true`；类被拆成两个 dex（`classes.dex` 24.1 KB / 11 个类 + `classes2.dex` 1.0 KB，只放 `R`、`R$string`），dex 保留完整调试信息 | 要连 `logcat` 看 `VcamProbe`、打断点或抓栈时 |

两个包**跑的是同一份代码**，逐项核对过：

- 包名与版本一致：`com.vcam.test` v1.0（versionCode 1）
- `dexdump` 逐类对比：两边都是同一组 13 个类，字符串表一致（`指纹稳定`、`亮度均值`、`引导结果` 等关键串都在）
- 权限一致：`CAMERA`、`INTERNET` + 前台服务/伴随设备那一组
- 同一个签名证书：`CN=VcamBridge`，SHA-256 `2074e8085ede9290ed1a1294c0c0e70f11631a2a729b4b209d85503167cab5e0`
- 因此两者**可以互相覆盖安装**（同签名 + 同 versionCode），不需要先卸载

实质差别只有两点：`android:debuggable`（debug 包 manifest 里多这一项）和 dex 里是否带调试信息；
体积差 12 KB 全部来自这两处，不是功能差异。

```bash
adb install -r apk/vcam-test-app-release.apk
# 或
adb install -r apk/vcam-test-app-debug.apk
```

两个包用的都是**演示用自签名密钥**（`keystore/vcam.jks`，密码明文写在 `app/build.gradle` 里），
只为让 APK 能装上，没有任何安全性，不要用于正式发布。

装完想确认手机上当前装的是哪个版本：

```bash
# 带 DEBUGGABLE 标志的是 debug 包，没有的是 release
adb shell dumpsys package com.vcam.test | grep -i -E "flags|DEBUGGABLE"
```

最直接的差别是 `run-as` 只对 debug 包有效——release 包执行会报
`package not debuggable`：

```bash
adb shell run-as com.vcam.test ls        # 只有 debug 包能跑通
```

也可以不用这两个 APK，改用 CI 产物或自己编译：

- CI：workflow **Build APK** 的 `apk` job，产物 artifact 名 `vcam-apk`
- 本地：`./gradlew assembleRelease`（产物 `app/build/outputs/apk/release/app-release.apk`）
  - 需要 JDK 17 + Android SDK 35
  - 想换签名就把 keystore 路径通过环境变量 `VCAM_KEYSTORE` 指过去

## 用法

1. 打开 **VcamTest**，首次会申请相机权限，允许。
2. 顶部先打印一行「引导结果」——`VcamBootstrapper` 尝试走官方 VirtualCamera API，
   **结果只记录、不阻塞**（大多数机型没有空闲 virtual 相机槽位，这行只是留证）。
3. 之后每 **15 帧**刷新一次测量值：

```
帧 #150  1280x720  fmt=35  rowStride=1280
亮度均值=87
指纹=[92, 88, 91, 85, 90]
相机 0 · YUV_420_888
指纹稳定=PC画面 / 波动=真实场景
```

| 字段 | 含义 |
|---|---|
| `帧 #N` | 累计收到的帧数（只在 N % 15 == 0 时刷新） |
| `1280x720` | 实际分辨率（取不到 720p 时是相机支持的最接近尺寸） |
| `fmt=35` | `ImageFormat.YUV_420_888` |
| `rowStride` | Y 平面行跨度（不是每行有效像素数，仅作参考） |
| `亮度均值` | 整帧 Y 通道均值，隔 8 像素取样 |
| `指纹` | 左上、右上、中心、左下、右下（各 1/4、3/4 处）5 个点的 Y 值 |

日志与文件：

```bash
adb logcat -s VcamProbe                      # 实时测量输出
adb shell run-as com.vcam.test cat files/bootstrap.txt   # 虚拟相机引导结果
```

## 怎么测

**判据是「指纹稳不稳」，不是「画面像不像」。**

| 状态 | 现象 | 结论 |
|---|---|---|
| 未推流 | 指纹每帧都在跳，晃一下手机就变；亮度均值随场景变 | 真实相机 —— 正常 |
| 已推流、替换生效 | 指纹**几乎不变**，且固定等于你框选区域那 5 个点的灰度；停止推流约 5 秒后又开始跳 | ✅ 帧替换生效 |
| 已推流、指纹仍在跳 | 帧没被替换 | 检查 `persist.vcam.enable`、模块是否注入 |

完整一轮（三段对比）：

```bash
# 0) 先确认注入在位（需要 root）
adb shell "su -c 'grep -c libvcam /proc/$(pidof cameraserver)/maps'"   # 正常应为 6

# 1) 基线：推流未启动，抓一段日志，指纹应每帧不同
adb logcat -c && adb logcat -s VcamProbe

# 2) 电脑控制台点「启动推流」，再看日志：指纹应稳定
# 3) 电脑控制台点「停止推流」，等 5 秒：指纹应重新开始跳
```

更严谨的做法：让电脑端推**动态演示源** `pc/animate_demo.py`（方块平移 + 底部计时器）。
这样「指纹稳定」才真能证明内容来自电脑，而不是相机正好对着白墙/静态画面。

> 只看 5 点指纹有个盲区：如果 PC 推的图那 5 个位置恰好灰度相同，指纹也会「稳定」。
> 判断不确定时，对着动态演示源再看一次亮度均值是否会随时钟变化。

## 相关

- 主文档：[../../README.md](../../README.md)
- PC 端测试源：`pc/test_frames.py`（二维码 + 时钟）、`pc/animate_demo.py`（动态）
