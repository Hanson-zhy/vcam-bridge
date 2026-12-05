# ptrace 注入 cameraserver —— 完整实录

> 2026-12-05 实测。记录从「注入」到「钩子被调用」的全过程，
> 以及踩到的每一个坑。当前状态：注入成功、钩子安装成功、钩子被调用成功，
> 但 trampoline 与像素写入两处仍有 bug（见文末）。

## 一、为什么走 ptrace

三条声明式注入路径已全部实测排除：

| 路径 | 失败原因 |
|---|---|
| 替换 `/system/bin/cameraserver` | 模块挂载的文件拿不到 `cameraserver_exec` 标签，init 拒绝启动（无域转换），且挂载点只读无法 chcon |
| 覆盖 `cameraserver.rc` 加 `setenv LD_PRELOAD` | init 解析 rc 早于模块挂载，配置不生效 |
| `setprop wrap.cameraserver` | `ro.debuggable=0` 时该机制被禁用 |

ptrace 不碰系统文件、不依赖启动时序，是唯一可行路径。

## 二、注入器实现（native/inject/vcam_inject.c）

```
PTRACE_ATTACH → waitpid
→ GETREGSET 保存全部寄存器
→ 解析 /proc/<pid>/maps 拿 libdl.so 基址
→ dladdr(dlopen) 算出 dlopen 在 libdl 里的偏移，换算成目标地址
→ 在目标可执行段里找一条 BRK 指令作为「返回落点」
→ 把 .so 路径写进目标栈（sp-0x1000）
→ 布置调用：x0=路径, x1=RTLD_NOW, pc=dlopen, lr=BRK落点
→ SETREGSET → CONT → 等 SIGTRAP
→ 恢复寄存器 → DETACH
```

### 实测数据

```
libdl 基址=0x7c00905000  dlopen 偏移=0x4020  目标 dlopen=0x7c00909020
命中 BRK，编码 0xd42aa040
brk 落点 = 0x5c9282578c
停在 pc=..., 返回值 x0=0xdc286238149f40d3
dlopen 成功，句柄=0xdc286238149f40d3
注入完成，目标已恢复运行
```

## 三、踩坑记录

### 坑 1：`brk #0` 在 libc 里根本不存在

bionic 的断言用的是 `BRK #1`（`0xD4200020`），不是 `#0`（`0xD4200000`）。
必须按掩码匹配：`(w & 0xFFE0001F) == 0xD4200000`。

### 坑 2：`mmap(PROT_RWX, MAP_ANONYMOUS)` 返回 EACCES

Android 10+ 的 execmem 限制，禁止匿名可写可执行映射。
→ trampoline 改放到本库 `.text` 段内的静态池（文件映射）。

### 坑 3：池与执行代码共用一页 → 当场 SIGSEGV

写入前把页 mprotect 成「可写不可执行」，如果这页同时装着正在执行的代码，
当前指令立刻段错误，表现为 cameraserver 反复崩溃重启。
→ 池必须 `aligned(4096)` 独占一整页。

### 坑 4：`mprotect(RW)` 后 `mprotect(RX)` 被拒绝（EACCES）

**这是最耗时的一个坑。** 表现为 `mprotect(RX) 失败 errno=13`，
但 `dmesg` 里**没有任何 AVC 记录**（审计限流），极易误判成内核限制。

真相是 SELinux 的 `execmod`：让「被修改过的」文件映射重新可执行。
需要两条，因为两个库标签不同：

```
allow cameraserver system_file file execmod;       # libvcam.so
allow cameraserver system_lib_file file execmod;   # libcameraservice.so
allow cameraserver cameraserver process execmem;
```

### 坑 5：`ksud sepolicy apply` 解析成功但不生效

`check` 通过、`apply` 返回 0、还打印了 `NormalPerm(...)`，
但规则没有进内核。**必须写进模块的 `sepolicy.rule`，开机时由 KernelSU 应用。**

### 坑 6：`self` 关键字不生效

`allow cameraserver self process execmem;` 解析通过，实测无效。
必须写显式域：`allow cameraserver cameraserver process execmem;`

### 坑 7：`GraphicBuffer::from()` 崩溃

```
#00 libui GraphicBuffer::from(ANativeWindowBuffer*)+48
```
崩溃地址落在 libui 的 `.eh_frame` 只读段，说明它内部往传入对象写的缓存字段
布局与预期不符。
→ 改为自己构造：`GraphicBuffer(handle, WRAP_HANDLE, w, h, fmt, usage, layerCount, stride)`

### 坑 8：静态缓冲区装不下 GraphicBuffer

静态数组落在库的 rw 段末尾，默认构造写到偏移 +0xC0 之外时越界，报 `SEGV_MAPERR`。
→ 改用 `mmap` 分配 8KB。

## 四、闭环成功（2026-12-05 17:42）

```
帧 #225 1280x720 fmt=35 亮度均值=64 指纹=[64, 64, 64, 64, 64]
帧 #240 1280x720 fmt=35 亮度均值=64 指纹=[64, 64, 64, 64, 64]
cameraserver: 10114（稳定）  SELinux: Enforcing
```

**相机帧被成功替换为恒定灰度，且在 Enforcing 模式下稳定工作。**

### 最后两个坑

#### 坑 9：const 数组的写入被编译器优化掉

trampoline 池声明为 `const`，`memcpy` 到池里被当作「写 const 对象」直接优化掉，
注入后读 `/proc/pid/mem` 得到**全 0**，跳进去就是 `udf` → SIGILL。

#### 坑 10：非 const 又会导致库加载失败

改成非 const 后，该段带上写标志，链接器据此生成「同时可写可执行」的段：

```
E linker: "/system/lib64/libvcam.so" has load segments that are both writable and executable
```

Android 链接器**拒绝加载**这种库，`dlopen` 直接返回 0。

**最终解法**：`const volatile` + volatile 存储写入。
- `const` 保证段只读 → 不触发 RWX 检查
- `volatile` 保证写入不被优化删除

```cpp
extern "C" __attribute__((section(".text.tramp"), used, aligned(4096)))
const volatile unsigned char g_tramp_pool[4096] = {0};

// 写入
volatile uint8_t* v = t;
for (int i = 0; i < 32; ++i) v[i] = code[i];
```

### 验证方法

在**不打开相机**（不会触发崩溃）的前提下直接读目标内存：

```bash
P=$(pidof cameraserver)
su -c "dd if=/proc/$P/mem bs=1 skip=<trampoline地址> count=32 2>/dev/null" | od -An -tx1
# 正确结果: 5f 24 03 d5 ... 51 00 00 58   (bti c ... ldr x17,#8)
```

## 五、历史状态（2026-12-05 17:35，已解决）

**已验证成功**：

| 环节 | 证据 |
|---|---|
| ptrace 注入 | `dlopen 成功，句柄=0x...` |
| 库加载 | `/proc/<pid>/maps` 里有 4 段 libvcam 映射 |
| 钩子安装 | `已安装 target=0x... trampoline=0x... replace=0x...` |
| 钩子被调用 | 崩溃栈里出现 `hookOut+224`，且上层是 `Camera3OutputStream::returnBufferCheckedLocked` |
| 代码确实被改写 | 读回 `51 00 00 58 20 02 1f d6`（`ldr x17,#8; br x17`） |

**仍有两个 bug**：

1. **trampoline 执行到全 0 → SIGILL**
   `pc = libvcam+0x4000`（池首页），内容是 0（`udf`）。
   说明写入没有落到被执行的那块内存，需要排查池的实际映射与写入目标是否一致。

2. **像素写入 API 尚未跑通**
   `GraphicBuffer` 包装对象构造路径已改好（mmap + 自构造），
   但被 trampoline 的 SIGILL 挡住，尚未验证。

## 五、调试技巧（很有用，记下来）

### 免重启热替换库

```bash
adb push new.so /data/local/tmp/libvcam_new.so
su -c 'chcon u:object_r:system_file:s0 /data/local/tmp/libvcam_new.so'
su -c 'mount --bind /data/local/tmp/libvcam_new.so /system/lib64/libvcam.so'
su -c 'setprop ctl.restart cameraserver'   # 重新加载
su -c 'umount /system/lib64/libvcam.so'    # 还原
```

### 直接读内存验证代码是否被改写

```bash
P=$(pidof cameraserver)
BASE=$(grep libcameraservice.so /proc/$P/maps | head -1 | cut -d- -f1)
su -c "dd if=/proc/$P/mem bs=1 skip=$((BASE + 0x351fb0)) count=16 2>/dev/null" | od -An -tx1
# 原始: 5f 24 03 d5 (bti c)
# 已 hook: 51 00 00 58 20 02 1f d6 (ldr x17,#8 / br x17)
```

### 安全阀

`service.sh` 里限制最多重试 3 次，避免注入失败导致 cameraserver 无限崩溃循环。
实测这个保护是必要的——第一次池共用页的 bug 就造成了相机反复崩溃。

---

## 六、5 分钟后台稳定性测试（2026-12-05 17:48–17:53）

测试条件：开机自动注入、SELinux **Enforcing**、探针 App 打开相机后切到后台。

| 时间 | cameraserver | App 进程 | 崩溃记录 |
|---|---|---|---|
| 17:49:15 第1分钟 | 3048 | 26788 | 0 |
| 17:50:20 第2分钟 | 3048 | 26788 | 0 |
| 17:51:21 第3分钟 | 3048 | 26788 | 0 |
| 17:52:27 第4分钟 | 3048 | 26788 | 0 |
| 17:53:32 第5分钟 | 3048 | 26788 | 0 |

**结论：5 分钟内 cameraserver pid 始终为 3048 未变、App 进程存活、崩溃缓冲 0 条。**

同时验证系统相机（`com.oplus.camera`）也受影响：

```
已替换第 600 帧 1920x1440 fmt=0x23
已替换第 780 帧 1920x1440 fmt=0x23
```

截屏确认取景框为均匀深灰（Y=64），即替换生效。

### 待确认

微信扫码时看到的是灰屏还是真实画面，决定是否还需要处理
`HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED`(0x22) 这类预览流。
当前 paint() 只处理 YUV_420_888(0x23) 与 NV21(0x11)，其它格式会跳过。

---

## 七、微信路径排查（2026-12-05 18:01）

### 结论：微信也被替换了

同时抓取 `dumpsys media.camera` 与 hook 日志：

```
18:01:01 : CONNECT  device 0 client for package com.tencent.mm (PID 4485)
18:01:03   VCamNative: 已替换第 1560 帧 2340x1080 fmt=0x23
18:01:07   VCamNative: 已替换第 1680 帧 2340x1080 fmt=0x23
18:01:09 : DISCONNECT device 0  →  CONNECT device 1 (切前置)
18:01:10 : DISCONNECT device 1
```

**微信相机会话期间，钩子在持续替换帧（2340x1080，YUV_420_888）。**

### 微信用的是 Camera1 API

`dumpsys media.camera` 里能看到 Camera1 的参数项：

```
picture-format: jpeg
preview-format: yuv420sp
```

这是 `android.hardware.Camera`（2013 年的老接口）的 parameters，Camera2 没有这种键。

但 Camera1 在系统内部会被 Camera1API 层转换成 Camera3Device 会话，
**仍然经过同一个 cameraserver、同一个出帧函数**，所以照样被覆盖。

### 教训

不要看到「应用层预览格式是 yuv420sp」就以为 cameraserver 内部也是 NV21。
实际到 Camera3 层已统一成 YUV_420_888(0x23)。
判断依据要用 hook 日志里打印的真实 fmt。

---

## 八、关键修复：第三方 App 的预览流走 PreviewFrameSpacer

### 现象

只有**系统相机**的预览被替换成填充色，微信等第三方 App 的预览仍是真实画面。
但日志显示我们一直在替换 2340x1080 的帧。

### 根因（来自 `dumpsys media.camera` 的流列表）

微信扫码时创建了**两路输出流**：

```
Stream[0]: Consumer = SurfaceTexture-0-12671-0     Dims 2340x1080  format 0x1000
Stream[1]: Consumer = Camera2-CallbackConsumer     Dims 2340x1080  format 0x23
```

- `Stream[1]`(0x23) = **扫码分析流**，走 `Camera3OutputStream::queueBufferToConsumer`，我们替换了
- `Stream[0]`(0x1000) = **屏幕预览流**，**不经过** `queueBufferToConsumer`

`Stream[0]` 实际走的是 Android 14+ 新增的预览节流层：

```
Camera3OutputStream → PreviewFrameSpacer → Surface
                            ↑ 之前没 hook 的一层
```

符号：
```
_ZN7android7camera318PreviewFrameSpacer18queuePreviewBufferElliP19ANativeWindowBufferi
android::camera3::PreviewFrameSpacer::queuePreviewBuffer(long, long, int, ANativeWindowBuffer*, int)
```

### 修复

新增第三个 hook，覆盖 `queuePreviewBuffer`。安装后微信扫码取景框立刻变成填充色。

日志印证：
```
发现流: 2340x1080 fmt=0x23    ← 分析流
发现流: 2340x1080 fmt=0x11    ← 预览流（新 hook 抓到的，NV21）
```

### 结论：需要 hook 三处

| # | 函数 | 覆盖场景 |
|---|---|---|
| 1 | `Camera3OutputStream::queueBufferToConsumer` | 普通输出流（系统相机预览等） |
| 2 | `Camera3SharedOutputStream::queueBufferToConsumer` | 共享输出流 |
| 3 | `PreviewFrameSpacer::queuePreviewBuffer` | **第三方 App 的屏幕预览流** |

只 hook 前两个会导致「分析流被替换、预览流照旧」的假象——
排查时极容易误判为「钩子没生效」。

### 排查方法论

判断某路流到底走哪里，看 `dumpsys media.camera` 里的这部分：

```
Stream configuration:
  Stream[N]: Output
    Consumer name: <SurfaceTexture-0-xxx | Camera2-CallbackConsumer | ...>
    Dims: W x H, format 0xNN
```

`Consumer name` 直接说明这路流的去处：
- `SurfaceTexture-*` → 屏幕预览
- `Camera2-CallbackConsumer` → 应用的回调/分析

---

## 九、第三方 App 预览：三条路径与私有格式问题（进行中）

### 已解决

| App | 预览流格式 | 状态 |
|---|---|---|
| 系统相机 | 0x23 YUV_420_888 | ✅ 填充正确显示 |
| 微信 | 0x11 NV21（经 PreviewFrameSpacer） | ✅ 整屏填充色 |

### 未解决

| App | 预览流格式 | 现象 |
|---|---|---|
| QQ / B站 | 0x1000（厂商私有） | ⚠️ 变黑 |

B站扫码的流结构（`dumpsys media.camera`）：

```
SurfaceView[...QRcodeCaptureActivity](BLAST Consumer)  4096x1864  format 0x1000  ← 预览
Camera2-CallbackConsumer                               4096x1864  format 0x23    ← 扫码分析
Camera2-JpegConsumer                                   4096x3072  format 0x21
```

我们的 hook 确实收到了 0x1000 的帧（日志有 `发现流: 4096x1864 fmt=0x1000`），
但填充后屏幕显示为**黑色**，说明写入到达了 buffer 但布局理解错误。

两种可能：
1. **平铺(tiled)** —— 可按分块规则写，有解
2. **压缩(UBWC/AFBC)** —— CPU 无法线性写，需要换方案（例如把整块 buffer 替换成自建的普通 NV21 buffer）

### 诊断过程中的教训

用「只打印前 N 次」的方式做诊断很危险：

```cpp
static std::atomic<int> n{0};
if (n.fetch_add(1) < 3) LOGE(...);
```

实测中这 3 次额度被更早的调用（甚至上一个相机会话）消耗掉了，
真正要排查的时刻一条日志都没有，导致误判「代码没执行到」。

**正确做法**：按时间节流（每秒一次），或用 `__android_log_ratio_limit`，
或干脆在日志里带上调用来源标识以便区分。

### 下一步

1. 用按时间节流的日志重新确认 0x1000 帧到底停在哪一步（handle 判空？lock 失败？）
2. 若 handle 为空 → 说明该 buffer 类型的 ANativeWindowBuffer 布局不同，需换偏移
3. 若能 lock 成功 → dump gralloc handle 的私有字段，判断平铺还是压缩

---

## 十、HAL 层探测两次崩溃的复盘

目标是 hook 最底层入口：

```
0x4f9138  android::camera3::processCaptureResult(CaptureOutputStates&, const camera_capture_result*)
```

这是所有相机帧进入 cameraserver 的唯一入口，一个 hook 就能覆盖全部 App。

### 崩溃 1：解引用推断出来的指针

第一版探测按猜测的布局取 `output_buffers` 偏移并直接解引用：

```cpp
uint32_t num = r[1];
const uintptr_t bufs = *(uintptr_t*)(result + 8);   // 猜的偏移
if (num > 0 && num < 16 && bufs > 0x1000) {
    const uint32_t* b0 = (const uint32_t*)bufs;      // ← 布局猜错 = 垃圾指针
    LOGI(... b0[0] ...);
}
```

布局猜错 → 解引用垃圾地址 → `SEGV_MAPERR` → cameraserver 死 →
**所有相机 App 闪退、黑屏**。因为这是唯一入口，一崩全崩。

### 崩溃 2：「零解引用」也不够

改成只读 `result` 自身指向的内存后仍然崩：

```
#01 libvcam.so hookHAL+336
#00 pc 0x741bd192c8 <unknown>
signal 11 SEGV_MAPERR (read)
```

原因：读了前 16 个字（64 字节），而 `camera_capture_result` 结构体
**没有那么长**。对象恰好落在页尾时，`r[8]` 之后越过映射边界 → 段错误。

### 结论：在最底层做探测的三条硬规则

1. **不跟随任何推断出来的指针**
2. **读结构体也不能超过其真实大小**——不知道大小就只读前 1～2 个字
3. 真要批量读，先用 `/proc/self/maps` 校验目标区间是否完整映射

### 附带发现

这台机器的 `cameraserver` 重启非常频繁（相机开关、注入失败都会触发），
手动注入完全跟不上，必须有看门狗常驻自动重注入：

```sh
while true; do
  P=$(pidof cameraserver)
  if [ "$P" != "$LAST" ]; then
    vcam_inject "$P" /system/lib64/libvcam.so && LAST="$P"
  fi
  sleep 3
done
```

---

## 十一、深入厂商 HAL（camerahalserver）的探索结果

### 层次结构（实测）

```
App → cameraserver (Camera3Device, domain cameraserver)
        → camerahalserver (MTK 厂商 HAL, domain mtk_hal_camera, pid 常驻)
              → 内核 camera 驱动 / V4L2
```

`camerahalserver` 是 `/vendor/bin/hw/camerahalserver -> mt6989/camerahalserver`，
SELinux 标签 `mtk_hal_camera_exec`，加载了 40+ 个 MTK 相机库
（`libmtkcam.featurepipe.streaming.so`、`libcamalgo.fdft.so` 等）。

### 能做的

- **ptrace 可读 HAL 内存**：`/proc/<hal>/mem` 读到 ELF 头，无 AVC 拒绝
- 注入器能 attach 并布置 dlopen 调用

### 卡住的

**dlopen 在 HAL 进程里失败（返回 0）**，路径为 `/data/local/tmp/...` 和
`/system/lib64/...` 都试过。原因是厂商进程有**受限的链接器命名空间**，
只允许从 `/vendor/lib64` 等少数目录加载。

要绕过需要在 `/vendor/lib64` 下放置库（模块需要支持挂载 /vendor），
属于额外工程。

### 顺带修掉的注入器 bug

HAL 进程的映射条目远超注入器原上限 4096 条，导致解析被截断后
报「目标里找不到 libdl.so」。已把 `MAX_MAPS` 提到 32768。

### 重要的架构判断

MTK 的相机管线里，**ISP 硬件通过 DMA 直接把像素写入 gralloc 缓冲区**，
CPU 侧通常不参与像素搬运。因此：

> 往下层走并不能绕开「私有格式缓冲区怎么写」这个问题——
> 任何层拿到的都是同一块 gralloc 缓冲区、同一种私有格式。

也就是说：**覆盖不全的问题在 OutputStream 层已经解决**（实测三种流都能收到），
真正的阻塞点是**写入私有格式缓冲区（0x1000，疑似 AFBC 压缩）**，
这与在哪一层 hook 无关。

### AFBC 实验（失败，已回滚）

从 `libmtkcam_grallocutils.so` 挖出：

```
ro.vendor.afbc.enable = 3
ro.vendor.arm.gralloc.no_afbc_usage_flags = 0x0200000000000000
ro.vendor.arm.gralloc.no_afbc_usage_mask  = 0x1200000000000000
toAfbcFormat(NSCam::EImageFormat)
```

尝试用 `resetprop ro.vendor.afbc.enable 0` 关闭 AFBC 并重启相机栈：

**结果：相机直接起不来**，cameraserver 反复崩溃，所有 App 无法连相机。
AFBC 是显示/相机共用的机制，不能全局关闭。已改回 `3` 并重启恢复。

---

## 十二、0x1000 私有格式：两次尝试都失败，根因确定

### 现象链

微信预览流格式会在 `0x11`(NV21) 与 `0x1000`(私有) 之间变化：

| 格式 | lockYCbCr | 普通 lock | 结果 |
|---|---|---|---|
| 0x11 NV21 | ✅ | — | 替换成功（画面变绿） |
| 0x23 YUV_420_888 | ✅ | — | 替换成功（系统相机） |
| **0x1000 私有** | ❌ | ❌ | 真实画面 |

实测日志：

```
E/VCamNative: lockYCbCr 失败 fmt=0x1000 2340x1080，尝试普通 lock
E/VCamNative: 普通 lock 也失败 fmt=0x1000
```

**两种 lock 全部失败**，说明该缓冲区 CPU 完全拿不到指针，
与之前从 `libmtkcam_grallocutils.so` 里挖到的 AFBC 压缩机制吻合。

### 尝试一：换自己的缓冲区（失败，被 CFI 拦下）

思路：不写原 buffer，用 AHardwareBuffer 自己分配一块标准 YUV，
构造 GraphicBuffer 包装后代替原 buffer 传给下游。

分配链（避开 std::string 的 libc++ ABI 问题）：

```
AHardwareBuffer_allocate(C API)
  → AHardwareBuffer_getNativeHandle
  → GraphicBuffer(w,h,0x23,usage,stride,1,handle,false)
```

结果：cameraserver 崩溃

```
signal 11 SEGV_ACCERR
#00 libdl.so __cfi_slowpath+28                    ← CFI 检查失败
#01 PreviewFrameSpacer::deque::emplace_back<...>
#02 PreviewFrameSpacer::queuePreviewBuffer+88
```

**`__cfi_slowpath` 是 Android 的控制流完整性检查。** 在裸内存上手工构造
C++ 对象，其虚表/回调指针无法通过 CFI 校验，一被下游拷贝就 abort。
这条路需要真正的构造函数（会正确建立 vptr），而不是把对象摆到 mmap 内存里。

### 结论

`0x1000` 这种私有格式在当前层面**无法被 CPU 写入，也无法用自建缓冲区替换**。

剩余可能的方向：
1. 让 App 不要选这个格式（不可控）
2. 走 GPU 侧渲染（EGL + 纹理，工作量大且 cameraserver 内建 GL 环境复杂）
3. 在厂商 HAL 层介入（需要突破链接器命名空间限制，且 ISP 是 DMA 直写）

### 今天实际可用的能力

- 系统相机（0x23）预览：**可替换**
- 微信在 0x11 格式时：**可替换**
- 分析流（0x23）在所有 App：**可替换**（微信扫码解码用的就是这一路）

---

## 十三、方案 2：改 usage 禁用 AFBC —— 失败（HAL 不接受）

从 `Camera3OutputStream.cpp` 源码确认了 AFBC 的决策点：

```cpp
// Camera3OutputStream.cpp:577
res = native_window_set_usage(mConsumer.get(), mUsage);
```

`mUsage` 来自 `getEndpointUsage(uint64_t*)`。于是 hook 它并 OR 进 bit 57：

```cpp
*usage |= 0x0200000000000000ULL;   // 来自 MTK libmtkcam_grallocutils.so
```

### 结果：钩子生效，但相机会话直接失败

```
21:00:52  CONNECT  device 0  com.tencent.mm
21:00:56  DISCONNECT                       ← 4 秒后断开
21:00:59  CONNECT
21:01:02  DISCONNECT
```

日志确认 usage 位已加上（`0x200000000000100`），但**整场没有任何帧**流过
（无 `发现流`），相机连上就断。

### 结论

**MTK 的相机 HAL 不接受非压缩（非 AFBC）的输出缓冲区。**
流配置阶段就失败，App 拿不到画面直接退出。

这与之前「全局改 `ro.vendor.afbc.enable=0` 导致相机完全不可用」的观察一致。
AFBC 在这台机器上是相机链路的硬性要求，无法从 usage 层面绕过。

---

## 十四、dma-buf 直接 mmap：ENODEV，硬件层面不支持 CPU 访问

第三种 CPU 访问方式：绕过 gralloc 的 lock，直接 mmap native_handle 里的 dma-buf fd。

```c
int fd = handle->data[0];
void* m = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
```

实测：

```
发现流: 2340x1080 fmt=0x1000
lockYCbCr 失败 fmt=0x1000，尝试普通 lock
普通 lock 也失败 fmt=0x1000
mmap dma-buf 失败 fd=36 errno=19
```

**errno 19 = ENODEV。**

注意这不是权限问题（权限问题会是 EACCES=13），而是**该 dma-buf 的导出方
根本不提供 CPU 映射实现**——即这块内存从设计上就不支持 CPU 访问。

### 三种 CPU 路径全部封死

| 方式 | 结果 | 性质 |
|---|---|---|
| `GraphicBuffer::lockYCbCr` | 失败 | gralloc 策略拒绝 |
| `GraphicBuffer::lock` | 失败 | 同上 |
| 直接 `mmap` dma-buf fd | **ENODEV** | **硬件不支持 CPU 映射** |

### 结论

`0x1000` 是只有 ISP 与 GPU/显示控制器能访问的硬件格式缓冲区。
任何 CPU 侧方案（写、锁、映射、替换）都不可能成功。

要让画面可替换，只剩两条：
1. **GPU 侧（EGL）** —— GPU 原生支持该格式，渲染即可写入
2. **换设备/ROM** —— 走官方虚拟相机 API，不碰这一层

### 顺带修复

`getEndpointUsage` 的 no-AFBC 钩子会让相机会话在 4 秒内失败
（CONNECT 后立即 DISCONNECT，全程无帧），已改为默认关闭，
需 `persist.vcam.noafbc=1` 才启用。

---

## 十五、UFBC 确认 + format 伪装实验失败（终局证据）

### 源码确认：MTK 用 UFBC 压缩

从 `OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_mt6989`
（MTK 相机内核驱动源码，**公开可查**）中确认：

```c
// kernel_device_modules-6.1/drivers/media/platform/mtk-isp/imgsys/mtk_header_desc.h
#define V4L2_PIX_FMT_UFBC_NV21  v4l2_fourcc('V','F','2','8')
    /* YUV-8bit UFBC packed 4:2:0 2plane, (Y)(VU) */
```

UFBC = Universal Frame Buffer Compression，即 MTK 的帧缓冲压缩格式。

### handle 私有布局（实测 dump）

```
numFds=3  numInts=60
ints[0..3]:   0     2340  1080  4096      ← width / height / format(0x1000)
ints[4..7]:   2368  1088  2368  1088      ← stride / vstride
ints[8..11]:  4026368  0  131328  0       ← 131328 = usage 0x20100
ints[14]:     0x0800100C                   ← 打包字段
ints[16]:     4096                         ← 又一处 format
```

### format 伪装实验：-ENOSYS

复制 handle、把 ints[3] 与 ints[16] 从 0x1000 改成 0x11(NV21)，
再用复制品构造 GraphicBuffer 并 lockYCbCr：

```
伪装实验: 原 ints[3]=4096 ints[16]=4096
伪装实验: lockYCbCr 返回 -38          ← -ENOSYS
结论 = 仍然锁不住
```

### 四次尝试四个错误码，同一结论

| 方式 | 返回值 | 含义 |
|---|---|---|
| lockYCbCr | 失败 | gralloc 拒绝 |
| lock | 失败 | 同上 |
| mmap dma-buf fd | **ENODEV** | 导出方无 mmap 实现 |
| 伪装 format 再 lock | **ENOSYS** | 该 buffer 类型未实现 CPU 访问 |

**UFBC 缓冲区在 CPU 侧没有任何访问路径。** 这是硬件+驱动设计决定，
与权限、策略、格式标签均无关。

### 剩余方案

1. GPU 侧（EGL）—— GPU 原生支持 UFBC，是唯一正规写入方式
2. 换设备/AOSP ROM —— 走官方虚拟相机 API
3. 仅替换分析流（0x23）—— 功能可用，预览不变

### 附：内核路线已排除（用户决策）

虽然 MTK 相机驱动源码公开、理论上可改，但：
- 刷内核/内核模块**普适性极低**，绑定具体设备与内核版本
- 与本项目「root 级通用方案」的定位冲突
- 因此明确排除

---

## 十六、GPU（EGL）路径也失败 —— UFBC 只有 ISP 能写（终局）

### 第一次：缺 HW_RENDER

```
EGL 初始化成功（1.5）                       ← GL 上下文在 cameraserver 里成功建立
EGL: FBO 不完整 state=0x8cd6（glErr=0x502） ← INCOMPLETE_ATTACHMENT / INVALID_OPERATION
```

缓冲区 usage = `0x20100` = HW_CAMERA_WRITE | HW_TEXTURE，**缺 HW_RENDER**。

### 第二次：补上 HW_RENDER 仍然失败

在 `getEndpointUsage` 里 OR 进 HW_RENDER(0x200)：

```
0x1000 诊断: usage=0x20300        ← HW_RENDER 已生效
EGL: FBO 不完整 state=0x8cd6       ← 依旧失败
```

**即使 usage 正确，EGL 仍拒绝把该缓冲区绑成渲染目标。**

### 结论：UFBC 是 MTK 私有格式，Mali GPU 不认

| 硬件 | UFBC 访问能力 |
|---|---|
| ISP（产生方） | ✅ 写 |
| 显示控制器 | ✅ 读（解压显示） |
| CPU | ❌ 四种方式（lockYCbCr / lock / mmap / 伪装format）全部失败 |
| GPU（Mali） | ❌ 即使有 HW_RENDER 也不支持 |

GPU 原生支持的是 ARM 标准 **AFBC**，而 MTK 用的是自家 **UFBC**。
**只有 ISP 和显示控制器认识这个格式。**

### 最终结论

`0x1000` 缓冲区**只有 ISP 能写**。要改变内容只能让 ISP 写不同的东西，
那需要 HAL 层的虚拟相机能力 —— 即最初被 ColorOS 堵死的官方路线。

至此，在「root 用户态、不碰内核」的约束下，
**所有已知技术路径均已穷尽并证否。**

### 本次实验的完整清单

| 层 | 尝试 | 结果 |
|---|---|---|
| cameraserver | lockYCbCr / lock / mmap / 伪装format | ❌ 全部失败 |
| cameraserver | 自建 buffer 替换（手工 / 真正构造） | ❌ CFI |
| cameraserver | 改 usage 禁 AFBC | ❌ HAL 拒绝，会话失败 |
| cameraserver | **EGL/GPU 渲染** | ❌ UFBC 不受 GPU 支持 |
| 厂商 HAL | 注入 | ✅ 可注入，但帧不经 CPU，无处理点 |
| 内核 | — | 按普适性要求排除 |
