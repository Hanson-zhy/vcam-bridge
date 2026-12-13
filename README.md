# VCam Bridge

> **让电脑的画面成为手机摄像头的输入。**
>
> 微信扫一扫能扫出电脑屏幕上的二维码——不注入微信、不 Hook 微信。

**设备**：一加 Ace 5 竞速版 / PLF110，Android 17（SDK 37），MT6989，KernelSU

**状态**：✅ **已验证：微信扫一扫可扫出注入的电脑画面**

**规模**：885 行 C++ / 约 144 KB 动态库 / **4 个内联钩子**（回调层为主 + 流层兜底）

详细调研与完整研究过程见 **[技术调研报告.md](技术调研报告.md)**。

---

## 关于这个项目

**这是一个学校比赛项目。** 最初的目标是让手机扫一扫能够扫到电脑上的二维码，
过程中把相机服务这条链路摸了一遍，顺手把踩过的坑都记了下来。

也正因为是比赛项目，**更新节奏取决于能力和时间**：

- 会在时间允许的范围内持续维护，修 bug、补文档、跟新机型的适配都会做
- 但不承诺固定周期，也不保证长期支持某些特定的 ROM 或内核版本
- 有想法、遇到问题、或者想让它支持你的机型，欢迎提 **[Issue](https://github.com/Hanson-zhy/vcam-bridge/issues)**——
  提得越具体（机型、Android 版本、日志）越容易定位（当然直接提 **[PR](https://github.com/Hanson-zhy/vcam-bridge/pulls)** 也行）

代码和文档都在仓库里，**踩坑记录比结论更完整**，
如果你也在做类似的事，那些「为什么这条路走不通」的部分可能比最终方案更有用。

### 代码是 AI 写的

**本项目的代码与文档全部由 AI 编写**（DeepSeek Harness）。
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
- 如果你要拿去改，先看 **[技术调研报告.md](技术调研报告.md)** 里的「判断 B/C/D 错误」那几节，
  它们解释了为什么现在这么写，而不是按第一直觉写


---

## 原理

```mermaid
flowchart LR
    subgraph PC["电脑侧"]
        direction TB
        A["框住要推的屏幕区域"] --> B["抓屏 + 补黑边 + 转 I420"]
        B --> C["裸 TCP 主动连手机 8400"]
    end

    subgraph PH["手机侧"]
        direction TB
        D["vcam_recv.js 收帧"] --> E["原子写入<br/>vcam_frame.i420"]
        E --> F["libvcam.so（注入 cameraserver）<br/>4 个钩子 → paint()"]
        F --> G["memcpy 进相机缓冲区"]
        G --> H["微信 ScanView.onPreviewFrame"]
        H --> I["QBar 解码 → 扫码成功"]
    end

    C -->|"VCAM 头 + I420 裸像素"| D
```

一句话：**电脑把画面推给手机，手机在系统相机服务里把它换成相机的一帧**。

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

**不能写**：`0x1000`（硬件级封闭，已实测八条路径全部失败，见报告 §五）

> **平台说明**：`0x1000` 是**厂商私有格式编号**，不是 Android 标准值
> （标准里 `0x22` 是 IMPLEMENTATION_DEFINED、`0x23` 是 YCbCr_420_888）。
> 本项目的私有格式判定来自 **MTK（联发科）平台**的实测——MTK 这块叫 UFBC 压缩缓冲区，
> 只有 ISP 能写、显示控制器能读。
> 换到高通、海思等平台，私有格式编号和缓冲行为都可能不同，需要按新机型重新确认，
> 不能直接套用。`0x23` / `0x11` / YV12 这几个标准格式的写帧逻辑是通用的。

**传输侧**：电脑端只发「画面有变化」的帧，画面静止时每 3 秒保活一帧
（3 秒是对着手机端 5 秒陈旧阈值算出来的）。对着一个不动的二维码，带宽占用接近 0。
细节见 [docs/课件-电脑端算法说明.md](docs/课件-电脑端算法说明.md)。

---

## 直接使用（现成版本）

不用编译，下载 Release 里的三个文件就能跑：

| 文件 | 用途 |
|---|---|
| `vcam-module.zip` | 手机端模块 |
| `VCamConsole-<架构>-setup.exe` | 电脑端控制台（安装版，推荐） |
| `VCamConsole-<架构>-onedir.zip` | 电脑端控制台（免安装，解压即用） |

`<架构>` 取 `x86_64`（64 位系统）或 `x86`（32 位系统）。

### 准备

| | 要求 |
|---|---|
| 手机 | Android，**需要 root**（KernelSU 或 Magisk）。已在 Android 17 / MTK 平台验证 |
| 电脑 | Windows 7 / 10 / 11，64 位（32 位另有版本） |
| 网络 | 手机与电脑能互通即可。同一局域网最快；跨网络可用 Tailscale 组网 |
| 依赖 | 电脑端**不需要**装 Python 或任何运行库 |

### 1. 装手机模块

把 `vcam-module.zip` 传到手机，在 KernelSU 管理器里「从本地安装」，然后**重启手机**。

安全策略会随模块在开机时自动加载，不需要手动执行任何命令。

### 2. 打开电脑控制台

双击 `VCamConsole-<架构>-setup.exe` 安装，或解压 `-onedir.zip` 后直接运行里面的 exe。

界面上「未启动」表示当前没有推流。

### 3. 填手机 IP

在控制台「手机地址」里填**手机的 IP**（不是电脑自己的），端口固定 `8400`。

| 场景 | 怎么看手机 IP |
|---|---|
| 同一局域网 | 手机「设置 → WLAN → 当前网络 → IP 地址」 |
| Tailscale 组网 | Tailscale 应用里显示的 `100.x.x.x` |

### 4. 框选并启动推流

1. 点「显示取景框」，屏幕上出现一个蓝色边框
2. 拖动它框住要推给手机的那块屏幕区域
3. 点「启动推流」

成功后左侧出现绿点，写着「已连接手机，正在推送」；
底部显示「已连接」和已发送帧数；按钮变成红色的「停止推流」。

### 5. 验证

打开手机相机 → 应看到电脑画面；打开微信扫一扫 → 应能扫出电脑上的二维码。

**怎么确认真的生效**：在电脑上**当场生成一个随机内容的二维码**（用草料二维码之类的在线工具），
手机扫出来必须和电脑上**一字不差**。那个字符串真实世界里不存在，所以扫出来只可能来自电脑。

### 6. 定量验证：探针 App（可选）

肉眼看预览不一定可靠（部分机型预览流拿不到替换后的帧）。要数字证据就装探针 App：
**VcamTest** 不显示画面，只读 `ImageReader` 收到的 YUV 帧，打印帧号、分辨率、亮度均值和 5 点采样指纹。

```bash
adb install -r android/test-app/prebuilt/vcam-test-app-release.apk
```

判断标准：**推流前**指纹每帧都在跳；**推流后**指纹几乎不变（固定为你框选区域那 5 个点的灰度）；
**停止推流**约 5 秒后重新开始跳。

字段含义、三种状态的对比表和排查步骤见 [android/test-app/README.md](android/test-app/README.md)。

### 停止与卸载

| 目的 | 操作 |
|---|---|
| 暂停推流 | 控制台点「停止推流」 |
| 手机恢复真实相机 | 停止推流后等约 5 秒，自动恢复 |
| 临时禁用 | `adb shell su -c "setprop persist.vcam.enable 0"` |
| 彻底卸载 | KernelSU 管理器里禁用模块 → 重启 |

> 完整的图文操作手册见 [docs/项目说明与使用手册.md](docs/项目说明与使用手册.md)，
> 含十步实拍截图和常见问题排查。

---

## 运行期开关

| 属性 | 默认 | 说明 |
|---|---|---|
| `persist.vcam.enable` | 1 | 总开关，0 时只挂钩不修改 |
| `persist.vcam.verbose` | 0 | 详细日志 |
| ~~`persist.vcam.pc`~~ | — | **已不需要**（方向反转） |

```bash
adb shell su -c "setprop persist.vcam.enable 0"   # 临时关闭画面替换
adb shell su -c "setprop persist.vcam.enable 1"   # 重新打开
```

---

## 目录

```
vcam/
├── native/                     注入库（C++）
│   ├── vcam.cpp                注入库本体（1258 行）：四条钩子、写帧、旋转、剥人脸元数据
│   ├── inject/vcam_inject.c    ptrace 注入器（308 行）
│   ├── launcher.c              模块开机时的调用入口
│   ├── third_party/            And64InlineHook
│   └── CMakeLists.txt
├── module/                     KernelSU 模块（刷进手机的那部分）
│   ├── bin/vcam_recv.js        手机侧收帧服务，监听 8400（129 行）
│   ├── bin/vcam_ctl.sh         控制脚本：启停、看状态、手动注入、恢复
│   ├── service.sh              开机启动 + 看门狗（cameraserver 重启后自动重注）
│   ├── sepolicy.rule           六条 SELinux 规则，开机自动加载
│   └── customize.sh / module.prop
├── pc/                         电脑端（Python）
│   ├── gui/                    Qt5 控制台，这是实际在用的客户端
│   │   ├── requirements.txt    依赖清单（PySide2 / numpy / mss / Pillow）
│   │   ├── main.py             程序入口
│   │   ├── stream_server.py    抓屏 → 裁取景区 → 补黑边 → 转 I420 → 画叠加信息
│   │   ├── push_client.py      TCP 推流：帧哈希、3 秒保活、断线重连
│   │   ├── ui_panel.py         主界面
│   │   ├── ui_frame.py         取景框（可拖拽，且不参与截屏）
│   │   ├── wincap.py           让自身窗口不出现在推流画面里
│   │   ├── build_exe.py        打 EXE（--onefile / --onedir）
│   │   └── installer.nsi       打安装包（NSIS）
│   ├── server.py               旧版 HTTP 拉流（保留可回退）
│   ├── test_frames.py          测试帧源：二维码 + 时钟 + 心跳条
│   └── animate_demo.py         动态演示源：平移 + 计时
├── android/test-app/           探针 App（只测量帧、不显示画面）+ prebuilt/ 现成 APK
│                               ※ LSPosed 模块是早期废弃路线，已从发布包里剔除
├── tools/                      调研期探针：dump 相机 API 与符号表
├── backup/                     关键节点快照，出问题可对照
├── docs/                       文档：调研、架构、踩坑记录、课件材料、问答整理
├── .github/workflows/          CI：模块构建 + EXE 构建
├── VERSION                     版本号，CI 用它当 Release tag
├── RELEASE_NOTES.md            发版说明，CI 用它当 Release 正文
├── 技术调研报告.md              完整调研过程 + 被推翻的判断及原理
└── README.md
```

---

## 构建与分发

### 版本号怎么定

仓库根目录的 `VERSION` 决定 Release 的 tag 和名字：

```
VERSION = 0.1.0    →    tag 0.1.0，标题「0.1.0 · 测试版」
```

按语义化版本：**第一位是主版本**，`0` 表示尚未稳定的测试版、`1` 表示正式版；
**第二位加功能时递增**，**第三位修 bug 时递增**。

`VERSION` 不变时，多次构建都写进同一个 Release（附件覆盖更新），
不会每提交一次就多一个版本。

### 什么会触发构建

只有**程序本身**变化才会构建，改文档不会产出 Release：

| 工作流 | 触发路径 |
|---|---|
| 模块（`build.yml`） | `native/` `module/` `android/` `tools/` `VERSION` |
| EXE（`build-exe.yml`） | `pc/` `VERSION` |

### 三种分发形态

| 形态 | 文件 | 特点 |
|---|---|---|
| **免安装** | `VCamConsole-<arch>-onedir.zip` | 解压即用、不写注册表、**启动最快**（推荐） |
| **安装版** | `VCamConsole-<arch>-setup.exe` | 双击安装，自动建桌面/开始菜单快捷方式，带卸载 |
| **单文件** | `VCamConsole-<arch>.exe` | 一个文件好拷贝，但**启动慢 3–5 倍** |

`<arch>` 取 `x86_64`（64 位）或 `x86`（32 位）。

**为什么单文件版慢**：整个运行时压在 exe 里，每次双击都要先把约 56 MB
解压到临时目录再运行。另外两种是文件夹形式，直接加载，省掉这一步。

### 本地构建

模块（需要 Android NDK）：

```bash
export ANDROID_NDK_HOME=<ndk 路径>
cd native && cmake -B build \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 \
  && cmake --build build
```

EXE（只能在 Windows 上打，PyInstaller 不能交叉编译）：

```bash
cd pc/gui
python build_exe.py            # 单文件
python build_exe.py --onedir   # 文件夹版，启动快
```

安装包（可选，需要 NSIS）：

```bash
cd pc/gui
makensis /DARCH=x86_64 /DVERSION=$(cat ../../VERSION) installer.nsi
```

---

## 自行编译与手动部署

### 环境

| | 要求 |
|---|---|
| 手机端 | Android NDK（r26 及以上），CMake 3.22+ |
| 电脑端 | Python 3.8+（Win7 最高只到 3.8） |
| 打包 | PyInstaller（打 EXE）、NSIS（打安装包） |

### 编译注入库

```bash
# libvcam.so —— 注入进 cameraserver 的库
cmake -B native/build -S native \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-33
cmake --build native/build -j

# vcam_inject —— ptrace 注入器
$CC --target=aarch64-linux-android33 native/inject/vcam_inject.c -o vcam_inject -static
```

> 也可以直接让 CI 编：推一个 tag 或在 Actions 里手动触发，产物在 Release / artifacts 里。
> 版本号规则、触发条件见下一节。

### 手动部署（不走模块自启时）

模块正常工作时不需要这一步。手工调试时按顺序执行：

```bash
adb push libvcam.so /data/local/tmp/libvcam.so

adb shell su -c "umount /system/lib64/libvcam.so 2>/dev/null; true"
adb shell su -c "chcon u:object_r:system_file:s0 /data/local/tmp/libvcam.so"
adb shell su -c "mount --bind /data/local/tmp/libvcam.so /system/lib64/libvcam.so"

adb shell su -c "setprop ctl.stop cameraserver"
adb shell su -c "setprop ctl.start cameraserver"

# pidof 要在手机上求值，所以外层用单引号
adb shell 'su -c "/data/adb/modules/vcam_bridge/bin/vcam_inject $(pidof cameraserver) /system/lib64/libvcam.so"'
```

> `vcam_inject` 和 `libvcam.so` 都由 CI 构建，仓库里没有二进制。
> cameraserver 重启后注入会失效，模块的 `service.sh` 里有看门狗兜底。

### 手机侧收帧服务

```bash
adb shell su -c "/data/adb/modules/vcam_bridge/bin/vcam_ctl.sh restart"
adb shell su -c "/data/adb/modules/vcam_bridge/bin/vcam_ctl.sh status"
```

### 看注入日志

```bash
adb logcat -s VCamNative:V
```

正常输出：

```
已安装 target=... × 3
0x1000 放行（UFBC 私有格式，不做任何处理）
发现流: 2340x1080 fmt=0x23
共享帧已贴入第 1 帧：源 480x360 → 目标 2340x1080（等比 1440x1080，黑边 左右450）
```

### 不用 GUI 的最小验证

没有图形环境、或想单独测链路时，用测试帧源代替屏幕抓取：

```bash
pip install segno opencv-python-headless
python3 pc/test_frames.py --port 8000 --qr pc/qr/user_qr.png
```

它在本机 `:8000` 上生成带二维码和时间码的 I420 帧：

| 端点 | 说明 |
|---|---|
| `/frame.yuv` | 单帧，16 字节头 + I420 |
| `/stream.yuv` | 单连接持续流 |
| `/status` | 状态与帧率 |

帧格式（小端）：

```
[0:4]   "VCAM"
[4:8]   width   u32
[8:12]  height  u32
[12:16] format  u32 = 1 (I420)
[16:]   Y(w*h) + U(w/2*h/2) + V(w/2*h/2)，紧排
```

> 这条是**拉流**模式（手机来取），当前产品方向是**推流**（电脑连手机的 8400），
> 保留它只为在不装 GUI 的情况下验证「共享帧 → 注入库 → 相机缓冲区」这一段。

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
| 帧率受网络影响 | 实测走 Tailscale DERP 中继约 780 KB/s，720p 一帧 1.35 MB → 0.56 fps；降到 640×480 约 1.1 fps。已加「画面没变就不重发」，静止画面几乎不占带宽 |
| 前置摄像头方向 | 前置通常需 270° 旋转 + 镜像，当前未处理 |
| SELinux 规则 | 六条规则见调研报告 §6.4，由 `sepolicy.rule` 在**开机时自动加载**，不需要手动执行命令；Enforcing 下可正常工作 |
| cameraserver 重启后需重新注入 | 由看门狗兜底 |

---

## 合规边界

- 不修改微信任何文件、不注入微信进程、不 Hook 微信
- 只修改 `cameraservice` 这一个系统组件的行为
- 反汇编/反编译只用于**理解行为**，不复制任何厂商或第三方代码
- 仓库内不含任何厂商二进制
