# VCam 项目 bug 根因分析

> 记录 2026-12-06 这一轮开发中出现的 5 个 bug，逐个追到设计层面的原因。
> 目的不是「修掉就好」，而是找出**为什么当时没发现**、**什么机制能防住**。

---

## Bug 1：0x1000 返回自建缓冲区，导致微信预览黑屏、扫不出码

**代价：最大。** 直接导致「微信扫码」结论反反复复，绕了近一天。

### 现象

- 微信扫一扫预览黑屏
- 分析流 `0x23` 不再创建
- 扫码必然失败

### 根因链

```
paint() 对 0x1000 的两种 lock 都失败
   ↓
代码走「降级」路径：make_replacement_buffer() 自建一块 YUV 缓冲区
   ↓
return repl;   ← 把自己造的对象交给 SurfaceTexture
   ↓
BufferQueue 校验失败（这对象不在任何 slot 里）
   ↓
预览黑屏 → Camera1 兼容层单次抓帧请求失败 → 0x23 不创建 → 扫不出码
```

### 设计层原因

把 `ANativeWindowBuffer` 当成了「一块内存」，实际上它是**带所有权语义的对象**：

- 生产者与消费者通过 `BufferQueue` 通信，每个 buffer 对应一个 slot
- `queueBuffer` 时校验该 buffer 是否属于自己管辖的 slot
- 塞野生对象进去 → 校验失败

**当时的错误心智模型**：「我拿到一块能写的缓冲区，交给下游显示，总比黑屏好。」
正确的模型是：**这个位置只允许转发已有的 buffer，不允许创造新的 buffer。**

### 为什么当时没发现

黑屏有两种成因，现象完全相同：

1. 「写不进去」→ 画面保持原样（其实是真实画面，不算黑）
2. 「塞了非法对象」→ 黑屏

当时把黑屏归因成了第 1 种，继续在「怎么写得进去」上加大投入，
而真正的问题在「不该造新对象」。

### 定位方式

对比日志发现：凡是走了「返回自建缓冲区」分支的会话，
之后的整个会话里 `0x23` 再没出现过；而没走这个分支的会话正常。
改成 `return anwb` 后立即恢复。

### 预防

**铁律已写入代码注释**：`paint()` 只允许返回入参 `anwb` 本身。
任何「造一个新 buffer」的想法，必须先确认目标位置的所有权语义。

---

## Bug 2：`queueBufferToConsumer` 的 mangled name 少了一截

**代价：重写后功能全失效，排查 2 轮。**

### 现象

```
符号未找到: _ZN7android7camera319Camera3OutputStream21queueBufferToConsumer
            ERNS_2spI13ANativeWindowEEP19ANativeWindowBufferi
```

钩子装不上，但程序不崩、不报错，只是「画面不动」。

### 根因链

```
重写时手工抄写 mangled name
   ↓
该常量在源码里跨 3 行拼接，第 3 行是参数后缀
   ↓
抄写时只抄了前 2 行
   ↓
dlsym 失败（dlsym 要求精确匹配）
```

完整名字需要末尾的参数类型后缀：

```
...P19ANativeWindowBufferi
   RKNSt3__16vectorImNS8_9allocatorImEEEE     ← 第四个参数 std::vector<uint64_t> const&
```

### 为什么当时没发现

**① 对比时用了 `grep -A2`**

```bash
grep -A2 "SYM_OUT =" backup/vcam.cpp
```

这个常量跨 3 行，`-A2` 只能看到前 2 行，所以和备份对比时显示「完全一致」。
实际上长度差 38 字符（112 vs 150）。

**② 失败是静默的一半**

四个钩子里三个装上了（`PreviewFrameSpacer` 没有这个符号问题），
启动日志看起来正常，只有两条「符号未找到」被淹没在输出里。

### 定位方式

用 Python 逐字节对比备份与新版的两组常量，才发现长度不同。

### 预防

**用工具生成，不要手抄**：

```bash
readelf --dyn-syms -W libcameraservice.so | grep queueBufferToConsumer
```

并在构造函数里做**符号自检汇总**（一条日志列出所有符号的解析结果），
而不是每个失败单独打一条容易被忽略的日志。

---

## Bug 3：给真函数套了 `follow_thunk`

**代价：造成一次功能回归。**

### 现象

三个流钩子里两个装到了错误地址，画面不动。

### 根因链

```
HAL 符号确实指向跳转桩表：
    <sym>     bti c ; b #0x377340
    <sym>+8   bti c ; b #0x377250
   ↓
为了跟到真身，写了 follow_thunk()：识别 bti+b 模式并跟随
   ↓
重写时「为保险起见」把 follow_thunk 也套到了三个流钩子上
   ↓
但这三个符号本身就是真函数，只是开头恰好也是 bti c + b
   ↓
跟随跳到了错误位置 → 钩子装歪
```

### 设计层原因

**判断依据选错了**：用「开头字节形状」判断是不是跳转桩。
而「`bti c` 紧跟 `b`」是 ARM64 函数的常见开头，不是跳转桩的独有特征。

正确的判据应该是：

- 跟随目标是否落在同一段跳板区（地址相邻、成表排列）
- 或者用符号名反查：`dladdr()` 看目标地址归属哪个符号

### 预防

`follow_thunk` **只对已确认是桩表的符号使用**，不做启发式判断。
新增钩子时明确标注「是否需要跟随」，而不是默认套上。

---

## Bug 4：`should_log` 只有 8 个槽位，调用点有 9 个

**代价：掩盖了锁失败，排查时「什么日志都没有」。**

### 现象

`paint()` 进去了、打印了流信息，然后**什么也没有**：
没有贴帧日志、没有失败日志，函数就像凭空返回了。

### 根因链

```cpp
static bool should_log(const char* key) {
    static const char* keys[8] = {0};     // 容量 8
    ...
}
```

实际调用点 9 个：

```
nofile / mmapframe / badmagic / badfmt / shortfile /
badfields / skip1000 / skipfmt / lockfail
```

第 9 个（`lockfail`）永远返回 `false` —— 锁失败时一条日志都不打。

### 设计层原因

容量是硬编码数字，与调用点数量之间**没有绑定关系**，
新增 key 时不会报错，超出后**静默返回 false**。

### 预防

1. 容量放大到 16（当前做法）
2. **超限时应打一条告警**（一次性），而不是静默丢弃
3. 更彻底的做法：把 key 改成枚举，用 `static_assert` 校验数量

---

## Bug 5：变量改名漏改后缀（`t` → `tramp`）

**代价：两次 CI 失败。**

### 现象

```
error: use of undeclared identifier 't'
```

### 根因

把 `install_hook()` 里的 `t` 重命名为 `tramp` 时，
有两处引用没改到：`LOGI` 的回读日志、`__builtin___clear_cache`。

### 性质

纯机械性错误，**编译器必然能抓**。问题不在这个 bug 本身，
而在于**发现它的方式**：每次都要等 CI（约 2 分钟 + 排队）。

### 预防

建立本地编译能力，把反馈周期从「分钟级 + 排队」降到「秒级」。

---

## 元根因：为什么这一轮集中爆发

五个 bug 里有四个来自同一次动作：**一次性大规模手工重写（1665 行 → 866 行）**。

重写时缺少三种基本的工程保护：

| 缺失的保护 | 导致的 bug |
|---|---|
| 本地能编译 | Bug 5（两次 CI 往返） |
| 符号自动校验 | Bug 2（手抄 150 字符的串） |
| 静默失败可观测 | Bug 4（第 9 个 key 永远静默） |
| 所有权语义检查清单 | Bug 1（造野生对象） |
| 改动范围评审 | Bug 3（"为保险起见" 扩大改动） |

---

## 落地改进（按性价比排序）

### ① 建立本地编译能力（收益最大）

每次改代码不用等 CI。装 NDK 后：

```bash
export ANDROID_NDK_HOME=<ndk>
cd native && cmake -B build \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 \
  && cmake --build build
```

### ② 符号自检汇总

构造函数里收集所有符号的解析结果，最后打一行汇总：

```cpp
LOGI("符号: out=%s shared=%s preview=%s hal=%s gb=%s",
     pOut?"✓":"✗", pShared?"✓":"✗", pPreview?"✓":"✗",
     pHal?"✓":"✗", g_gb_ctor?"✓":"✗");
```

一眼能看出缺了哪个，而不是在几十行日志里找「符号未找到」。

### ③ 静默失败一律至少打一次

`should_log` 超限时打告警；所有 `return` 早退的分支至少 `verbose` 模式下可见。

### ④ 编译开启警告

```
-Wall -Wextra -Werror
```

能提前抓出未使用变量、类型不匹配这类问题。

### ⑤ 重写前列出「不可改动的约束」

这次重写前的约束清单应该是：

```
1. paint() 只返回入参 anwb，绝不构造新 buffer
2. 符号名从 .so 导出，不手抄
3. follow_thunk 只用于确认是桩表的符号
4. 0x1000 一律放行
```

把这几条写在重写任务的最前面，比事后 review 更有效。
