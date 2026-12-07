// VCam —— cameraserver 进程内的相机帧替换
//
// =====================================================================
// 这一版只保留「已验证可用」的那一条路径，研究阶段的实验代码全部删除。
//
// 已验证可用的链路（2026-12-06 实测，微信扫一扫能扫出注入的二维码）：
//
//   PC 生成 I420 帧  →  HTTP  →  手机侧拉流器（独立 Node 进程）
//        →  原子写入 /data/misc/cameraserver/vcam_frame.i420
//        →  本库 mmap 读取 + 等比缩放 + 黑边
//        →  写进相机 YUV 缓冲区（lockYCbCr）
//
// 流处理策略：
//   fmt = 0x1000（MTK UFBC 私有格式）  → 原样放行，一个字节都不碰
//   fmt = 0x23 / 0x11 / YV12（标准）    → 替换成 PC 画面
//   其他格式                            → 跳过
//
// 为什么 0x1000 必须完全放行（血泪教训）：
//   它是 UFBC 硬件压缩缓冲区，六种写入方式全部实测失败
//   （lockYCbCr / lock / mmap(fd) / 伪装 format / 自建 buffer 替换 / EGL 渲染）。
//   研究阶段这里留了实验代码，其中「自己分配一块缓冲区返回给下游」这一条，
//   会让 SurfaceTexture 拿到不归它管的内存 → 预览黑屏 →
//   Camera1 兼容层的单次抓帧请求失败 → 0x23 分析流不创建 → 微信扫不出码。
//   改成一进函数就 return anwb 之后，整条链路自动恢复。
//
// 注入方式：ptrace 注入到运行中的 cameraserver（见 inject/vcam_inject.c），
//   加载本库后由 constructor 安装内联钩子。
// =====================================================================

#include <android/log.h>
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>   // atoi
#include <unistd.h>

#include <atomic>

#include <sys/mman.h>

#define LOG_TAG "VCamNative"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

// =====================================================================
// trampoline 池：必须放在本库的代码段里
//
// 不能用 mmap 申请匿名内存——Android 10+ 的 W^X 策略禁止同时可写可执行的
// 匿名映射（execmem），实测 mmap(PROT_RWX, MAP_ANON) 返回 EACCES。
// 放在 .text 里则是文件映射，mprotect 成 RWX 写入即可。
//
// aligned(4096)：必须独占一页。否则与正在执行的构造函数共页，
// 写页属性时会让当前指令段 SIGSEGV（实测踩过，表现为 cameraserver 崩溃循环）。
//
// const volatile 是折中：
//   非 const → 链接器生成「同时可写可执行」的段，Android 链接器拒绝加载；
//   const   → 写入属于 UB，普通 memcpy 会被优化掉，池永远全 0（实测 SIGILL）；
//   const volatile + volatile 存储 → 既可执行又能真正写进去。
// =====================================================================
extern "C" __attribute__((section(".text.tramp"), used, aligned(4096), visibility("default")))
const volatile unsigned char g_tramp_pool[4096] = {0};

// =====================================================================
// 符号真身追踪
//
// 注意：目前只有「曾经」用于 HAL 符号。三个流输出钩子实测**不需要**跟随，
// 直接钩符号地址即可；给它们套 follow_thunk 反而会把钩子装到错误位置
// （该符号本身就是真函数，只是开头恰好与桩模式相似）。
//
//
// 实测某些符号地址并不是函数本体，而是一张 8 字节一格的桩表：
//      <sym>       bti c ; b #0x377340
//      <sym>+8     bti c ; b #0x377250   ← 下一格的另一个函数
// 内联钩子改写前 16 字节等于同时改掉两个桩，会把调用者张冠李戴到错误函数。
// 这里连续跟随，直到遇到正常函数序言。
// =====================================================================
static void* follow_thunk(void* p) {
    for (int i = 0; i < 6; ++i) {
        if (p == nullptr) return p;
        const uint32_t* w = (const uint32_t*)p;
        if (w[0] == 0xd503245fu && (w[1] & 0xFC000000u) == 0x14000000u) {
            int32_t imm = (int32_t)(w[1] & 0x03FFFFFFu);
            if (imm & 0x02000000) imm -= 0x04000000;   // 符号扩展
            p = (char*)p + 8 + (int64_t)imm * 4;
            continue;
        }
        break;
    }
    return p;
}

/** 判断 [addr, addr+len) 是否完整落在当前进程的可读映射内。 */
static bool range_is_readable(const void* addr, size_t len) {
    if (addr == nullptr || len == 0) return false;
    uintptr_t cur = (uintptr_t)addr;
    const uintptr_t end = cur + len;

    FILE* f = fopen("/proc/self/maps", "r");
    if (f == nullptr) return false;

    char line[1024];
    bool ok = false;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long s = 0, e = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) != 3) continue;
        if (strchr(perms, 'r') == nullptr) continue;
        if (s <= cur && cur < e) {
            cur = (uintptr_t)e;
            if (cur >= end) { ok = true; break; }
        }
    }
    fclose(f);
    return ok;
}

// =====================================================================
// 最小 ARM64 内联钩子
//
// 不用现成库的原因：And64InlineHook 等 2018 年的实现不处理 ARMv8.5 的 BTI，
// 而本机函数以 `bti c`(0xd503245f) 开头，实测静默失败。
//
// 做法：
//   目标函数前 16 字节 ←  ldr x17,#8 ; br x17 ; <8 字节 replace 地址>
//   原 16 字节搬到 trampoline，末尾跳回「目标+16」
// 目标函数的前 4 条指令都是位置无关的 prologue，直接搬移无需重定位。
// =====================================================================
struct InlineHook {
    void* target = nullptr;
    void* trampoline = nullptr;
    void* replace = nullptr;
    uint8_t saved[16] = {0};
    bool ok = false;
};

/**
 * 把地址所在页改成 RWX。
 *
 * 注意：写完后**不要**改回 RX —— 实测第二步会被 Android 17 内核拒绝
 * （EACCES 且无 SELinux 记录），保持 RWX 是可用的折中。
 * 另外 SELinux 需要 execmem + execmod（见模块的 sepolicy.rule）。
 */
static bool make_writable(void* addr, size_t len) {
    uintptr_t page = reinterpret_cast<uintptr_t>(addr) & ~(uintptr_t)(getpagesize() - 1);
    size_t total = ((reinterpret_cast<uintptr_t>(addr) + len) - page);
    if (mprotect(reinterpret_cast<void*>(page), total,
                 PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        LOGE("mprotect(RWX) 失败 addr=%p errno=%d", addr, errno);
        return false;
    }
    return true;
}

static bool install_hook(InlineHook& h, const char* tag) {
    if (h.target == nullptr || h.replace == nullptr) return false;

    static std::atomic<int> poolIdx{0};
    int idx = poolIdx.fetch_add(1);
    if (idx * 64 + 64 > (int)sizeof(g_tramp_pool)) {
        LOGE("%s: trampoline 池已满", tag);
        return false;
    }
    uint8_t* tramp = (uint8_t*)(g_tramp_pool + idx * 64);
    if (!make_writable(tramp, 64)) {
        LOGE("%s: trampoline 池无法改为可写", tag);
        return false;
    }
    h.trampoline = tramp;

    uint8_t* tgt = (uint8_t*)h.target;
    memcpy(h.saved, tgt, 16);

    // trampoline = 原始 16 字节 + 跳回 target+16
    uint8_t code[32];
    memcpy(code, h.saved, 16);
    uint64_t back = (uint64_t)(tgt + 16);
    uint32_t* c32 = (uint32_t*)(code + 16);
    c32[0] = 0x58000051u;   // ldr x17, #8
    c32[1] = 0xD61F0220u;   // br  x17
    memcpy(code + 24, &back, 8);
    {
        volatile uint8_t* v = tramp;
        for (int i = 0; i < 32; ++i) v[i] = code[i];
    }

    // 改写目标前 16 字节：跳进 replace
    if (!make_writable(tgt, 16)) {
        LOGE("%s: 无法写入目标代码页", tag);
        return false;
    }
    uint32_t patch[4];
    patch[0] = 0x58000051u;
    patch[1] = 0xD61F0220u;
    uint64_t dest = (uint64_t)h.replace;
    memcpy(&patch[2], &dest, 8);
    memcpy(tgt, patch, 16);

    __builtin___clear_cache((char*)tgt, (char*)tgt + 16);
    __builtin___clear_cache((char*)tramp, (char*)tramp + 32);

    h.ok = true;
    LOGI("%s: 已安装 target=%p trampoline=%p replace=%p", tag, h.target, h.trampoline, h.replace);
    LOGI("%s: 池回读 %02x %02x %02x %02x | %02x %02x %02x %02x", tag,
         tramp[0], tramp[1], tramp[2], tramp[3],
         tramp[16], tramp[17], tramp[18], tramp[19]);
    return true;
}

// =====================================================================
// 结构镜像（与 AOSP 对齐，字段偏移见注释，便于日后核对）
// =====================================================================
struct android_native_base_local {
    int magic;         // 0
    int version;       // 4
    void* reserved[4]; // 8..39
    void (*incRef)(void*);  // 40
    void (*decRef)(void*);  // 48
};                     // sizeof = 56

struct ANWB {
    android_native_base_local common;  // 0..55
    int width;              // 56
    int height;             // 60
    int stride;             // 64
    int format;             // 68
    int usage_deprecated;   // 72
    int _pad;               // 76
    uintptr_t layerCount;   // 80
    void* reserved1[1];     // 88
    const void* handle;     // 96
    uint64_t usage;         // 104
    void* reserved_proc[7];
};

// NDK 未暴露 cutils 的 native_handle_t，这里放最小定义
struct native_handle_local {
    int version;
    int numFds;
    int numInts;
    int data[0];
};

struct android_ycbcr_t {
    void* y;
    void* cb;
    void* cr;
    size_t ystride;
    size_t cstride;
    size_t chroma_step;
    uint32_t reserved[8];
};

// =====================================================================
// 目标符号
// =====================================================================

// 预览节流层（Android 14+ 新增），夹在输出流与 Surface 之间。
// 第三方 App（微信等）的预览流走这里。
// HAL 回调：所有相机帧进入 cameraserver 的唯一入口（主注入点）
constexpr const char* SYM_HAL =
    "_ZN7android7camera320processCaptureResultERNS0_19CaptureOutputStatesEPKNS0_21camera_capture_resultE";

constexpr const char* SYM_PREVIEW =
    "_ZN7android7camera318PreviewFrameSpacer18queuePreviewBufferElliP19ANativeWindowBufferi";

constexpr const char* SYM_OUT =
    "_ZN7android7camera319Camera3OutputStream21queueBufferToConsumer"
    "ERNS_2spI13ANativeWindowEEP19ANativeWindowBufferi"
    "RKNSt3__16vectorImNS8_9allocatorImEEEE";

constexpr const char* SYM_SHARED =
    "_ZN7android7camera325Camera3SharedOutputStream21queueBufferToConsumer"
    "ERNS_2spI13ANativeWindowEEP19ANativeWindowBufferi"
    "RKNSt3__16vectorImNS8_9allocatorImEEEE";

// GraphicBuffer 包装 + 锁
constexpr const char* SYM_GB_CTOR     = "_ZN7android13GraphicBufferC1EPK13native_handleNS0_16HandleWrapMethodEjjijmj";
constexpr const char* SYM_GB_DTOR     = "_ZN7android13GraphicBufferD1Ev";
constexpr const char* SYM_GB_LOCK_YUV = "_ZN7android13GraphicBuffer9lockYCbCrEjP13android_ycbcr";
constexpr const char* SYM_GB_UNLOCK   = "_ZN7android13GraphicBuffer6unlockEv";

// 像素格式
constexpr int FMT_YUV420_888   = 0x23;        // YUV_420_888      → 可写
constexpr int FMT_NV21         = 0x11;        // YCrCb_420_SP     → 可写
constexpr int FMT_YV12_FOURCC  = 0x32315659;  // "YV12"           → 可写
constexpr int FMT_PRIVATE_1000 = 0x1000;      // MTK UFBC 私有    → 只放行

constexpr uint32_t USAGE_SW_RW = 0x3 | 0x30;  // SW_READ_OFTEN | SW_WRITE_OFTEN

// =====================================================================
// 函数指针类型与全局
// =====================================================================
typedef void (*fn_queue)(void*, void*, ANWB*, int, void*);
typedef void (*fn_preview)(void*, int64_t, int64_t, int, ANWB*, int);

typedef void (*fn_gb_ctor)(void*, const void* handle, int wrapMethod,
                           uint32_t w, uint32_t h, int32_t format,
                           uint32_t usage, uint32_t layerCount, uint32_t stride);
typedef void (*fn_gb_dtor)(void*);
typedef int  (*fn_gb_lock_yuv)(void*, uint32_t, android_ycbcr_t*);
typedef int  (*fn_gb_unlock)(void*);

fn_gb_ctor     g_gb_ctor     = nullptr;
fn_gb_dtor     g_gb_dtor     = nullptr;
fn_gb_lock_yuv g_gb_lock_yuv = nullptr;
fn_gb_unlock   g_gb_unlock   = nullptr;

typedef void (*fn_hal)(void* states, const void* result);

fn_hal     g_orig_hal     = nullptr;
fn_queue   g_orig_out     = nullptr;
fn_queue   g_orig_shared  = nullptr;
fn_preview g_orig_preview = nullptr;

static InlineHook g_halHook;
static InlineHook g_outHook;
static InlineHook g_sharedHook;
static InlineHook g_previewHook;

// 重入保护：本库在 paint() 里也会触发 Surface 操作，可能再次进入 hook
std::atomic<bool> g_inHook{false};

// 回调层最近一次成功写像素的时间（monotonic 纳秒）。
// 流层据此判断是否降级：回调层健康时不重复劳动。
std::atomic<int64_t> g_cbLastPaintNs{0};

static int64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/** 回调层是否健康：2 秒内写过像素。false 时流层接管。 */
static bool cb_healthy() {
    const int64_t t = g_cbLastPaintNs.load();
    return t != 0 && (now_ns() - t) < 2000000000LL;
}

// =====================================================================
// 运行期开关
//
// 用系统属性而不是文件：cameraserver 跑在 u:r:cameraserver:s0，
// 没有 /data/adb 的访问权。
// =====================================================================
bool enabled() {
    char v[PROP_VALUE_MAX] = {0};
    if (__system_property_get("persist.vcam.enable", v) > 0) return v[0] != '0';
    if (__system_property_get("vcam.enable", v) > 0) return v[0] != '0';
    return true;   // 默认开启
}

/** persist.vcam.verbose=1 时打印排查细节。 */
static bool verbose_enabled() {
    static std::atomic<int> cached{-1};
    int v = cached.load();
    if (v < 0) {
        char b[PROP_VALUE_MAX] = {0};
        v = (__system_property_get("persist.vcam.verbose", b) > 0 && b[0] == '1') ? 1 : 0;
        cached.store(v);
    }
    return v == 1;
}

/** 按秒节流：同一 key 每秒最多打印一次。 */
static bool should_log(const char* key) {
    // 容量必须 >= 实际调用点数量，否则超出的 key 会被静默丢弃（踩过）
    static const char* keys[16] = {0};
    static int64_t times[16] = {0};
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now = (int64_t)ts.tv_sec;
    for (int i = 0; i < 16; ++i) {
        if (keys[i] == key) {
            if (times[i] == now) return false;
            times[i] = now;
            return true;
        }
        if (keys[i] == nullptr) {
            keys[i] = key;
            times[i] = now;
            return true;
        }
    }
    return false;
}

// =====================================================================
// 共享帧读取 + 等比缩放 + 黑边
//
// 数据来源：/data/misc/cameraserver/vcam_frame.i420
//   该目录属主就是 cameraserver（SELinux 上下文 oplus_algo_data_file），
//   本库在 cameraserver 进程内读自己的数据目录天然被允许，
//   不需要额外 sepolicy、不需要重启设备。
//
// 文件格式（与 pc/server.py 的 /frame.yuv 一致，小端）：
//   [0:4]   "VCAM"
//   [4:8]   width  u32
//   [8:12]  height u32
//   [12:16] format u32 = 1 (I420)
//   [16:]   Y(w*h) + U(w/2*h/2) + V(w/2*h/2)，紧排
//
// 缩放策略：等比缩放 + 居中 + 黑边，绝不拉伸。
//   QR 码被拉伸会显著降低解码成功率（实测微信的编码器比 OpenCV 严格）。
// =====================================================================
static const char* FRAME_PATH = "/data/misc/cameraserver/vcam_frame.i420";

/**
 * 显示器方向修正。
 *
 * 前置摄像头通常需要 270° 旋转 + 水平镜像才能正立（后置一般为 0°）。
 * 这里用属性控制而不是自动判断：相机朝向信息不在缓冲区里，
 * 而流层拿到的窗口指针也无法可靠反推。
 *
 *   persist.vcam.rotate = 0 | 90 | 180 | 270   （顺时针旋转角度）
 *   persist.vcam.mirror = 0 | 1                （水平镜像）
 */
struct Orient {
    int rotate;   // 0/90/180/270
    bool mirror;
};

/**
 * 按摄像头 ID 解析方向。
 *
 *   persist.vcam.rot.<id> = 0|90|180|270    例如 persist.vcam.rot.1 = 270
 *   persist.vcam.mir.<id> = 0|1             例如 persist.vcam.mir.1 = 1
 *
 * 未配置的摄像头（包括后置）一律 0°/不镜像，不会被影响。
 * camId 为空（流层路径，拿不到 ID）时同样返回 0。
 */
static Orient read_orient(const char* camId) {
    Orient o{0, false};
    if (camId == nullptr || camId[0] == 0) return o;

    char key[64];
    char b[PROP_VALUE_MAX] = {0};

    snprintf(key, sizeof(key), "persist.vcam.rot.%s", camId);
    if (__system_property_get(key, b) > 0) {
        int r = atoi(b);
        if (r == 90 || r == 180 || r == 270 || r == 0) o.rotate = r;
    }
    b[0] = 0;
    snprintf(key, sizeof(key), "persist.vcam.mir.%s", camId);
    if (__system_property_get(key, b) > 0) {
        o.mirror = atoi(b) != 0;
    }
    return o;
}

/**
 * 按需启动的第一道闸门：**有没有新鲜帧可贴？**
 *
 * 为什么要有它：完整替换流程要付 mmap + GraphicBuffer 构造 + lockYCbCr +
 * unlock + 析构 的代价。没有帧输入时这些全是白付，相机白白变卡。
 *
 * 这里只做一次 stat（而且最多每 200ms 一次，结果缓存），
 * 没有帧就直接放行——开销接近于零。
 *
 * persist.vcam.ondemand = 0 可关掉这个闸门（退回「每帧都试」的旧行为）。
 */
static bool frame_available() {
    static std::atomic<int64_t> lastCheckNs{0};
    static std::atomic<int>     lastResult{0};

    // 关闭按需模式 → 永远返回 true（保持旧行为）
    static const bool ondemand = []() {
        char b[PROP_VALUE_MAX] = {0};
        return !(__system_property_get("persist.vcam.ondemand", b) > 0 && b[0] == '0');
    }();
    if (!ondemand) return true;

    const int64_t now = now_ns();
    const int64_t lc = lastCheckNs.load();
    if (lc != 0 && now - lc < 200000000LL) {
        return lastResult.load() == 1;      // 200ms 内直接吃缓存
    }

    int stale_sec = 5;
    char b[PROP_VALUE_MAX] = {0};
    if (__system_property_get("persist.vcam.stale", b) > 0) {
        int v = atoi(b);
        if (v >= 1 && v <= 600) stale_sec = v;
    }

    struct stat st;
    const bool ok = (stat(FRAME_PATH, &st) == 0) &&
                    ((long)(time(nullptr) - st.st_mtime) <= stale_sec);

    lastCheckNs.store(now);
    lastResult.store(ok ? 1 : 0);
    return ok;
}

enum BlitResult {
    BLIT_FAIL  = 0,   // 读不到/格式异常 → 上层回退纯色
    BLIT_OK    = 1,   // 正常贴入
    BLIT_STALE = 2,   // 共享帧已停更 → 上层放行真实画面
};

static BlitResult blit_shared_frame(uint8_t* yp, size_t ystride,
                              uint8_t* cbp, uint8_t* crp, size_t cstride, size_t chroma_step,
                              int dstW, int dstH, const char* camId) {
    if (yp == nullptr || dstW <= 0 || dstH <= 0) return BLIT_FAIL;

    int fd = open(FRAME_PATH, O_RDONLY);
    if (fd < 0) {
        if (should_log("nofile")) LOGI("共享帧文件打不开 %s（errno=%d）", FRAME_PATH, errno);
        return BLIT_FAIL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 64) {
        close(fd);
        return BLIT_FAIL;
    }

    // 新鲜度：用同一个 fd 的 mtime 判断，不再单独 stat（那条路可能因
    // 进程上下文差异而失败，导致明明在更新却判成停更）。
    {
        int stale_sec = 5;
        char b[PROP_VALUE_MAX] = {0};
        if (__system_property_get("persist.vcam.stale", b) > 0) {
            int v = atoi(b);
            if (v >= 1 && v <= 600) stale_sec = v;
        }
        const long age = (long)(time(nullptr) - st.st_mtime);
        if (age > stale_sec) {
            static std::atomic<int> sd{0};
            if (sd.fetch_add(1) < 3) {
                LOGI("停更判定: age=%ld 秒 > 阈值 %d（mtime=%ld now=%ld）",
                     age, stale_sec, (long)st.st_mtime, (long)time(nullptr));
            } else if (should_log("stale")) {
                LOGI("共享帧已停更 %ld 秒，放行真实画面", age);
            }
            close(fd);
            return BLIT_STALE;
        }
    }
    const size_t fsz = (size_t)st.st_size;
    void* m = mmap(nullptr, fsz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        if (should_log("mmapframe")) LOGE("共享帧 mmap 失败 errno=%d", errno);
        return BLIT_FAIL;
    }

    bool ok = false;
    const uint8_t* b = (const uint8_t*)m;
    do {
        if (memcmp(b, "VCAM", 4) != 0) {
            if (should_log("badmagic")) LOGE("共享帧 magic 不对");
            break;
        }
        uint32_t sw = 0, sh = 0, fmt = 0;
        memcpy(&sw, b + 4, 4);
        memcpy(&sh, b + 8, 4);
        memcpy(&fmt, b + 12, 4);
        if (fmt != 1 || sw < 16 || sh < 16 || sw > 4096 || sh > 4096) {
            if (should_log("badfmt")) LOGE("共享帧参数异常 w=%u h=%u fmt=%u", sw, sh, fmt);
            break;
        }
        const size_t ysz = (size_t)sw * sh;
        const size_t csz = (size_t)(sw / 2) * (sh / 2);
        if (fsz < 16 + ysz + csz * 2) {
            if (should_log("shortfile")) LOGE("共享帧长度不足 %zu", fsz);
            break;
        }
        const uint8_t* sy = b + 16;
        const uint8_t* su = sy + ysz;
        const uint8_t* sv = su + csz;

        // ---- 方向修正：旋转后源尺寸会交换 ----
        const Orient orient = read_orient(camId);
        const int rot = orient.rotate;
        const bool mir = orient.mirror;
        const int rw = (rot == 90 || rot == 270) ? (int)sh : (int)sw;   // 旋转后宽
        const int rh = (rot == 90 || rot == 270) ? (int)sw : (int)sh;   // 旋转后高

        // ---- 等比缩放：按旋转后的尺寸铺满，居中，四周黑边 ----
        int64_t fitW = (int64_t)rw * dstH / rh;
        int outW, outH;
        if (fitW <= dstW) { outH = dstH; outW = (int)fitW; }
        else { outW = dstW; outH = (int)((int64_t)rh * dstW / rw); }
        if (outW < 2) outW = 2;
        if (outH < 2) outH = 2;
        const int offX = (dstW - outW) / 2;
        const int offY = (dstH - outH) / 2;

        // 整幅填黑（limited range 黑=16，色度中性=128）
        for (int r = 0; r < dstH; ++r) {
            memset(yp + (size_t)r * ystride, 16, (size_t)dstW);
        }
        if (cbp != nullptr && crp != nullptr) {
            const int dcw = (dstW + 1) / 2;
            const int dch = (dstH + 1) / 2;
            for (int r = 0; r < dch; ++r) {
                for (int c = 0; c < dcw; ++c) {
                    const size_t di = (size_t)r * cstride + (size_t)c * chroma_step;
                    cbp[di] = 128;
                    crp[di] = 128;
                }
            }
        }

        // 亮度平面：逆映射采样（旋转 + 镜像 + 缩放一次完成）
        for (int r = 0; r < outH; ++r) {
            uint8_t* drow = yp + (size_t)(offY + r) * ystride + offX;
            // 目标行 → 旋转后坐标
            int ry = (int)((int64_t)r * rh / outH);
            for (int c = 0; c < outW; ++c) {
                int rx = (int)((int64_t)c * rw / outW);
                if (mir) rx = rw - 1 - rx;
                int sx, sy2;
                switch (rot) {
                    case 90:  sx = ry;         sy2 = (int)sh - 1 - rx; break;
                    case 180: sx = (int)sw - 1 - rx; sy2 = (int)sh - 1 - ry; break;
                    case 270: sx = (int)sw - 1 - ry; sy2 = rx;         break;
                    default:  sx = rx;         sy2 = ry;               break;
                }
                drow[c] = sy[(size_t)sy2 * sw + sx];
            }
        }

        // 色度平面（chroma_step 可能是 1 或 2）
        if (cbp != nullptr && crp != nullptr) {
            const int ocw = (outW + 1) / 2;
            const int och = (outH + 1) / 2;
            const int scw = (int)(sw / 2);
            const int sch = (int)(sh / 2);
            const int cox = offX / 2;
            const int coy = offY / 2;
            const int rcw = (rw + 1) / 2;      // 旋转后色度宽
            const int rch = (rh + 1) / 2;      // 旋转后色度高
            for (int r = 0; r < och; ++r) {
                const int ry = (int)((int64_t)r * rch / och);
                for (int c = 0; c < ocw; ++c) {
                    int rx = (int)((int64_t)c * rcw / ocw);
                    if (mir) rx = rcw - 1 - rx;
                    int sx, sy2;
                    switch (rot) {
                        case 90:  sx = ry;         sy2 = sch - 1 - rx; break;
                        case 180: sx = scw - 1 - rx; sy2 = sch - 1 - ry; break;
                        case 270: sx = scw - 1 - ry; sy2 = rx;         break;
                        default:  sx = rx;         sy2 = ry;           break;
                    }
                    const size_t di = (size_t)(coy + r) * cstride +
                                      (size_t)(cox + c) * chroma_step;
                    const size_t si = (size_t)sy2 * scw + sx;
                    cbp[di] = su[si];
                    crp[di] = sv[si];
                }
            }
        }
        ok = true;

        static std::atomic<uint32_t> okCount{0};
        uint32_t n = okCount.fetch_add(1) + 1;

        // 每路流（按目标尺寸区分）各自记一次首帧。
        // 目的：把「日志」和「画面」对齐 —— 看到「本路流首帧」就说明这一路确实被写过。
        // paint() 由 g_inHook 串行化，这里不需要额外加锁。
        static uint64_t seenKeys[8] = {0};
        static uint32_t seenCount = 0;
        const uint64_t key = ((uint64_t)(uint32_t)dstW << 32) | (uint32_t)dstH;
        bool found = false;
        for (uint32_t i = 0; i < seenCount; ++i) {
            if (seenKeys[i] == key) { found = true; break; }
        }
        if (!found && seenCount < 8) {
            seenKeys[seenCount++] = key;
            LOGI("本路流首帧已贴入：全局第 %u 帧，目标 %dx%d（源 %ux%u，等比 %dx%d，黑边 上下%d 左右%d）",
                 n, dstW, dstH, sw, sh, outW, outH, offY, offX);
        } else if (n % 120 == 0) {
            LOGI("共享帧已贴入第 %u 帧：源 %ux%u → 目标 %dx%d", n, sw, sh, dstW, dstH);
        }
    } while (false);

    munmap(m, fsz);
    return ok ? BLIT_OK : BLIT_FAIL;
}

// =====================================================================
// 帧替换主体
//
// 唯一入口。任何拿不准的情况都原样返回 anwb —— 绝不返回自建对象，
// 那是把相机管线搞坏的直接原因。
// =====================================================================
ANWB* paint(ANWB* anwb, void* window, const char* camId, bool* didPaint = nullptr) {
    if (didPaint) *didPaint = false;
    if (anwb == nullptr) return anwb;
    const int w = anwb->width;
    const int h = anwb->height;
    const int fmt = anwb->format;

    // 字段合理性检查：布局对不上就挡下，避免写坏内存
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || anwb->stride <= 0) {
        if (should_log("badfields")) {
            LOGE("buffer 字段不合理: w=%d h=%d stride=%d fmt=0x%x", w, h, anwb->stride, fmt);
        }
        return anwb;
    }

    // ---- 0x1000 原样放行 ----
    // MTK UFBC 私有硬件压缩格式，只有 ISP 能写、显示控制器能读。
    // 六种写入方式全部实测失败，这里什么都不做。
    if (fmt == FMT_PRIVATE_1000) {
        if (should_log("skip1000")) LOGI("0x1000 放行（UFBC 私有格式，不做任何处理）");
        return anwb;
    }

    // ---- 只处理标准可锁格式 ----
    if (fmt != FMT_YUV420_888 && fmt != FMT_NV21 && fmt != FMT_YV12_FOURCC) {
        if (should_log("skipfmt")) {
            LOGI("跳过不支持的格式: fmt=0x%x %dx%d stride=%d", fmt, w, h, anwb->stride);
        }
        return anwb;
    }

    // 按需启动：没有新鲜帧就立刻放行，不 lock、不 mmap、不构造对象。
    // 这一步让「没在推流时」的相机开销降到接近零。
    if (!frame_available()) {
        if (should_log("nofeed")) LOGI("暂无帧输入，跳过替换（相机保持原生）");
        return anwb;
    }

    // 流识别：尺寸/格式/消费端窗口任一变化就打印，便于排查「替换了却看不到」
    {
        uint64_t tuple = ((uint64_t)(uint32_t)w << 40) |
                         ((uint64_t)(uint32_t)h << 20) |
                         ((uint64_t)(uint32_t)fmt << 8) |
                         ((uint64_t)(uintptr_t)window & 0xff);
        static std::atomic<uint64_t> lastTuple{0};
        if (lastTuple.exchange(tuple) != tuple) {
            LOGI("发现流: %dx%d fmt=0x%x window=%p", w, h, fmt, window);
        }
    }

    // 包一层 GraphicBuffer 再 lockYCbCr：直接用 gralloc handle 锁不方便，
    // libui 的包装类已经把 wrap + lock 的组合摸通了。
    void* gbStorage = mmap(nullptr, 2048, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (gbStorage == MAP_FAILED) return anwb;
    memset(gbStorage, 0, 2048);

    g_gb_ctor(gbStorage, anwb->handle, 0 /*WRAP_HANDLE*/,
              (uint32_t)w, (uint32_t)h, fmt, USAGE_SW_RW, 1u, (uint32_t)anwb->stride);

    android_ycbcr_t yc;
    memset(&yc, 0, sizeof(yc));
    if (g_gb_lock_yuv(gbStorage, USAGE_SW_RW, &yc) != 0 || yc.y == nullptr) {
        static std::atomic<int> lf{0};
        const int n = lf.fetch_add(1) + 1;
        if (n <= 3 || should_log("lockfail")) {
            LOGE("lockYCbCr 失败第 %d 次 fmt=0x%x %dx%d stride=%d y=%p", n, fmt, w, h, anwb->stride, yc.y);
        }
        g_gb_dtor(gbStorage);
        munmap(gbStorage, 2048);
        return anwb;
    }

    // 贴入真实画面。三态结果：
    //   BLIT_STALE → 共享帧已停更，放行真实画面（不写像素）
    //   BLIT_OK    → 正常贴入
    //   BLIT_FAIL  → 内容异常，回退纯色（明显提示，不是黑屏）
    uint8_t* yp = (uint8_t*)yc.y;
    const BlitResult br = blit_shared_frame(yp, yc.ystride,
                                            (uint8_t*)yc.cb, (uint8_t*)yc.cr,
                                            yc.cstride, yc.chroma_step, w, h, camId);
    if (br == BLIT_STALE) {
        g_gb_unlock(gbStorage);
        g_gb_dtor(gbStorage);
        munmap(gbStorage, 2048);
        return anwb;          // didPaint 保持 false
    }
    if (didPaint) *didPaint = true;
    if (br != BLIT_OK) {
        const uint8_t yVal = 150;   // 鲜艳绿：链路未通时的明显提示
        for (int r = 0; r < h; ++r) {
            memset(yp + (size_t)r * yc.ystride, yVal, (size_t)w);
        }
        if (yc.cb && yc.cr) {
            const int cw = (w + 1) / 2;
            const int ch = (h + 1) / 2;
            uint8_t* cbp = (uint8_t*)yc.cb;
            uint8_t* crp = (uint8_t*)yc.cr;
            for (int r = 0; r < ch; ++r) {
                for (int c = 0; c < cw; ++c) {
                    cbp[(size_t)r * yc.cstride + (size_t)c * yc.chroma_step] = 44;
                    crp[(size_t)r * yc.cstride + (size_t)c * yc.chroma_step] = 21;
                }
            }
        }
    }

    g_gb_unlock(gbStorage);
    g_gb_dtor(gbStorage);
    munmap(gbStorage, 2048);
    return anwb;
}

// =====================================================================
// 回调层：HAL processCaptureResult
//
// 位置比流输出层更上游——所有相机帧进入 cameraserver 的唯一入口。
// 与流层面对的是同一批缓冲区，两层可以并存：谁先写都行，内容一致。
//
// 这一层有两个特有的坑，都在下面处理掉：
//   1. output_buffers 是 Top-Byte Ignore 标记指针，高字节 0xb4 是 tag
//   2. camera_stream_buffer_t.buffer 是 buffer_handle_t*（二级间接）
// =====================================================================
struct CallbackStreamBuffer {
    void*    stream;         // 0x00
    void*    buffer;         // 0x08  buffer_handle_t*（需解一层引用）
    int32_t  acquireFence;   // 0x10
    int32_t  releaseFence;   // 0x14
    int32_t  status;         // 0x18
};

struct CallbackCaptureResult {
    uint32_t frameNumber;        // 0x00
    uint32_t pad0;
    const void* metadata;        // 0x08
    uint32_t numOutputBuffers;   // 0x10
    uint32_t pad1;
    const CallbackStreamBuffer* outputBuffers;  // 0x18
    const void* inputBuffer;     // 0x20
    uint32_t partialResult;      // 0x28
};

/** 剥掉 arm64 TBI 高字节标签（0xb4 等）。 */
static inline const void* untag_ptr(const void* p) {
    return (const void*)((uintptr_t)p & 0x00FFFFFFFFFFFFFFULL);
}

typedef int (*fn_sync_wait)(int, int);
static fn_sync_wait g_sync_wait = nullptr;

/** 判断 p 是否像一个 native_handle（version == sizeof(native_handle_t) == 12）。 */
static bool looks_like_handle(const void* p) {
    if (p == nullptr || !range_is_readable(p, sizeof(native_handle_local))) return false;
    const native_handle_local* h = (const native_handle_local*)p;
    return h->version == (int)sizeof(native_handle_local) &&
           h->numFds >= 0 && h->numFds <= 8 &&
           h->numInts >= 0 && h->numInts <= 128;
}

/** 从 handle 私有数据里取尺寸/格式（MTK 布局：ints[1..3]，ints[4]=stride）。 */
static bool handle_dims(const native_handle_local* h, int* w, int* hgt, int* fmt, int* stride) {
    if (h == nullptr || h->numInts < 6) return false;
    const int* ints = (const int*)(h->data + h->numFds);
    *w = ints[1];
    *hgt = ints[2];
    *fmt = ints[3];
    *stride = ints[4];
    return *w > 0 && *w < 16384 && *hgt > 0 && *hgt < 16384 &&
           *stride >= *w && *stride < 32768;
}

static void paint_one_buffer_at_callback(const void* handlePtr, const CallbackStreamBuffer& sb,
                                         const char* camId) {
    // 等 HAL 写完（acquire fence），否则会读到半帧
    if (sb.acquireFence >= 0 && g_sync_wait != nullptr) {
        g_sync_wait(sb.acquireFence, 300);
    }

    const native_handle_local* h = (const native_handle_local*)handlePtr;
    int w = 0, hgt = 0, fmt = 0, stride = 0;
    if (!handle_dims(h, &w, &hgt, &fmt, &stride)) return;

    if (fmt == FMT_PRIVATE_1000) return;    // 与流层一致：0x1000 绝不碰
    if (fmt != FMT_YUV420_888 && fmt != FMT_NV21 && fmt != FMT_YV12_FOURCC) return;

    // 借用 paint()：栈上构造临时 ANWB，不涉及对象布局
    ANWB fake;
    memset(&fake, 0, sizeof(fake));
    fake.width  = w;
    fake.height = hgt;
    fake.stride = stride;
    fake.format = fmt;
    fake.handle = handlePtr;
    fake.usage  = USAGE_SW_RW;

    bool painted = false;
    paint(&fake, nullptr, camId, &painted);
    // 只有真的写了像素才算「回调层健康」。否则（例如共享帧停更放行）
    // 不能让流层误以为回调层在干活而永久让路。
    if (painted) g_cbLastPaintNs.store(now_ns());

    static std::atomic<uint32_t> cnt{0};
    static std::atomic<uint32_t> wrote{0};
    uint32_t n = cnt.fetch_add(1) + 1;
    const uint32_t wcount = painted ? (wrote.fetch_add(1) + 1) : wrote.load();
    if (n == 1 || n % 120 == 0) {
        LOGI("回调层已处理第 %u 帧 %dx%d fmt=0x%x（其中写入 %u 帧）",
             n, w, hgt, fmt, wcount);
    }
}

// ---------------------------------------------------------------- 人脸元数据
//
// 我们在下游替换了像素，但人脸/人体检测是在厂商 HAL 里完成的（上游），
// 检测结果以 metadata 形式往下传。若不处理，App 会收到
// 「我们的画面 + 真实世界的人脸框」，两者对不上。
//
// 这里在交出结果前把与人脸相关的几项元数据清空。
// tag 值取自本机 dumpsys media.camera 的实测输出：
//   1114112 faceDetectMode / 1114116 faceIds / 1114117 faceLandmarks
//   1114118 faceRectangles / 1114119 faceScores
//
// 使用 libcamera_metadata.so 的官方 API 修改，不手工解析结构体。
constexpr uint32_t TAG_FACE_DETECT_MODE = 0x00110000;   // 1114112
constexpr uint32_t TAG_FACE_IDS         = 0x00110004;   // 1114116
constexpr uint32_t TAG_FACE_LANDMARKS   = 0x00110005;   // 1114117
constexpr uint32_t TAG_FACE_RECTANGLES  = 0x00110006;   // 1114118
constexpr uint32_t TAG_FACE_SCORES      = 0x00110007;   // 1114119

// 与 camera_metadata.h 的 camera_metadata_entry_t 对齐（arm64）
struct CameraMetadataEntryLocal {
    size_t   index;      // 0
    uint32_t tag;        // 8
    uint8_t  type;       // 12
    uint8_t  _pad[3];    // 13..15
    size_t   count;      // 16
    union {              // 24
        uint8_t* u8;
        int32_t* i32;
        float*   f;
        int64_t* i64;
        double*  d;
        void*    raw;
    } data;
};

typedef int (*fn_find_entry)(const void*, uint32_t, CameraMetadataEntryLocal*);
typedef int (*fn_update_entry)(void*, size_t, const void*, size_t);
typedef void* (*fn_clone_meta)(const void*);
typedef void  (*fn_free_meta)(void*);
static fn_find_entry   g_find_entry   = nullptr;
static fn_update_entry g_update_entry = nullptr;
static fn_clone_meta   g_clone_meta   = nullptr;
static fn_free_meta    g_free_meta    = nullptr;

/**
 * 把本帧结果里的人脸元数据清空。
 *
 * 只改「检测结果」相关项，不动任何影响帧内容/图像管线的字段。
 * 人脸检测模式置 OFF(0)，其余几项计数置 0。
 */
static void strip_face_metadata(void* metadata) {
    if (metadata == nullptr || g_find_entry == nullptr || g_update_entry == nullptr) return;
    if (!range_is_readable(metadata, 32)) return;

    // 人脸检测模式 → OFF
    {
        CameraMetadataEntryLocal e;
        memset(&e, 0, sizeof(e));
        if (g_find_entry(metadata, TAG_FACE_DETECT_MODE, &e) == 0 && e.count >= 1 && e.data.u8) {
            const uint8_t off = 0;   // ANDROID_STATISTICS_FACE_DETECT_MODE_OFF
            g_update_entry(metadata, e.index, &off, 1);
        }
    }
    // 其余四项的计数清零
    const uint32_t tags[] = { TAG_FACE_RECTANGLES, TAG_FACE_SCORES,
                              TAG_FACE_IDS, TAG_FACE_LANDMARKS };
    for (uint32_t t : tags) {
        CameraMetadataEntryLocal e;
        memset(&e, 0, sizeof(e));
        if (g_find_entry(metadata, t, &e) == 0) {
            g_update_entry(metadata, e.index, nullptr, 0);
        }
    }
}

/**
 * 从 CaptureOutputStates 读出 cameraId。
 *
 * AOSP 定义（Camera3OutputUtils.h）：
 *   struct CaptureOutputStates {
 *       const std::string& cameraId;    // ← 第一个成员，是个引用（8 字节指针）
 *       ...
 *   };
 *
 * libc++ 的 std::string 有长短两种布局，靠 cap 的最低位区分：
 *   长串：(data*, size, cap) 且 cap & 1 == 1
 *   短串：(size<<1 存于首字节, 数据从 offset 1 开始)
 * 这里对两种都做尝试，并校验可读性与字符合法性，任何一步不成立就返回空。
 */
static bool read_camera_id(const void* states, char* out, size_t outSz) {
    if (states == nullptr || outSz < 2) return false;
    if (!range_is_readable(states, sizeof(void*))) return false;

    const void* strObj = untag_ptr(*(const void* const*)states);  // 引用 → std::string 对象地址（带 TBI 标签）
    if (strObj == nullptr || !range_is_readable(strObj, 24)) {
        if (verbose_enabled()) LOGE("cameraId: states=%p strObj=%p 不可读", states, strObj);
        return false;
    }

    if (verbose_enabled()) {
        static std::atomic<int> dumped{0};
        if (dumped.fetch_add(1) < 3) {
            const uint8_t* d = (const uint8_t*)strObj;
            LOGI("cameraId dump: states[0..7]=%016llx strObj=%p",
                 (unsigned long long)(*(const uint64_t*)states), strObj);
            LOGI("cameraId dump: str[0..7]  = %02x %02x %02x %02x %02x %02x %02x %02x",
                 d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
            LOGI("cameraId dump: str[8..15] = %02x %02x %02x %02x %02x %02x %02x %02x",
                 d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15]);
            LOGI("cameraId dump: str[16..23]= %02x %02x %02x %02x %02x %02x %02x %02x  (cap&1=%d)",
                 d[16], d[17], d[18], d[19], d[20], d[21], d[22], d[23],
                 (int)((*(const size_t*)(d + 16)) & 1u));
            LOGI("cameraId dump: 按短串读 len=%u 数据='%.*s'",
                 (unsigned)(d[0] >> 1), (int)(d[0] >> 1), (const char*)(d + 1));
        }
    }

    const uint8_t* q = (const uint8_t*)strObj;
    const size_t cap = *(const size_t*)(q + 16);

    if (cap & 1u) {
        // 长串：offset 0 是数据指针，offset 8 是长度
        const char* data = (const char*)untag_ptr(*(const void* const*)q);
        const size_t len = *(const size_t*)(q + 8);
        if (data == nullptr || len == 0 || len >= outSz) return false;
        if (!range_is_readable(data, len)) return false;
        memcpy(out, data, len);
        out[len] = 0;
        return true;
    }

    // 短串：首字节 = 长度 << 1，数据从 offset 1 开始
    const size_t len = q[0] >> 1;
    if (len == 0 || len >= outSz || len > 22) return false;
    if (!range_is_readable(q + 1, len)) return false;
    memcpy(out, q + 1, len);
    out[len] = 0;
    return true;
}

void hookHAL(void* states, const void* result) {
    {
        static std::atomic<uint64_t> calls{0};
        uint64_t n = calls.fetch_add(1) + 1;
        if (n == 1) LOGI("HAL 回调首次调用 result=%p", result);
        else if (n % 500 == 0) LOGI("HAL 回调计数: %llu", (unsigned long long)n);
    }

    // 摄像头 ID：决定这一路是否要旋转/镜像（未配置的摄像头保持原样）
    static thread_local char camId[32] = {0};
    {
        char tmp[32] = {0};
        if (read_camera_id(states, tmp, sizeof(tmp))) {
            if (strcmp(camId, tmp) != 0) {
                memcpy(camId, tmp, sizeof(camId));
                LOGI("回调层: cameraId=%s（旋转/镜像按此 ID 配置）", camId);
            }
        }
    }

    if (enabled() && result != nullptr && !g_inHook.exchange(true)) {
        const CallbackCaptureResult* r = (const CallbackCaptureResult*)untag_ptr(result);
        if (r != nullptr && range_is_readable(r, sizeof(CallbackCaptureResult))) {
            const uint32_t cnt = r->numOutputBuffers;
            const CallbackStreamBuffer* bufs =
                (const CallbackStreamBuffer*)untag_ptr(r->outputBuffers);
            if (cnt > 0 && cnt <= 8 && bufs != nullptr &&
                range_is_readable(bufs, (size_t)cnt * sizeof(CallbackStreamBuffer))) {
                for (uint32_t i = 0; i < cnt; ++i) {
                    // buffer 字段是 buffer_handle_t*，解一层引用再剥标签
                    const void* slot = untag_ptr(bufs[i].buffer);
                    const void* hk = slot;
                    if (!looks_like_handle(hk) && hk != nullptr &&
                        range_is_readable(hk, sizeof(void*))) {
                        hk = untag_ptr(*(const void* const*)hk);
                    }
                    if (looks_like_handle(hk)) {
                        paint_one_buffer_at_callback(hk, bufs[i], camId);
                    }
                }
            }
        }
        g_inHook.store(false);
    }

    // 像素已被替换时，同步清掉这一帧的人脸检测结果，避免画面与人脸框对不上。
    //
    // 关键：**不能原地改** HAL 传来的元数据 —— 实测那样会 SIGSEGV，
    // 因为那块内存对我们不可写。正确做法是 clone 一份可写副本，
    // 改副本，把结果结构里的指针换掉，调用完再释放。
    void* clonedMeta = nullptr;
    if (enabled() && result != nullptr && g_clone_meta != nullptr && g_free_meta != nullptr) {
        CallbackCaptureResult* rr = (CallbackCaptureResult*)untag_ptr(result);
        if (rr != nullptr && range_is_readable(rr, sizeof(CallbackCaptureResult))) {
            void* origMeta = (void*)untag_ptr(rr->metadata);
            static std::atomic<uint32_t> total{0}, withMeta{0};
            const uint32_t tot = total.fetch_add(1) + 1;
            if (origMeta != nullptr) {
                void* copy = g_clone_meta(origMeta);
                if (copy != nullptr) {
                    strip_face_metadata(copy);
                    rr->metadata = copy;      // 换成改过的副本
                    clonedMeta = copy;
                    const uint32_t wm = withMeta.fetch_add(1) + 1;
                    if (wm == 1) {
                        LOGI("人脸元数据剥离已生效（clone=%p，原始不被修改）", copy);
                    }
                }
            }
            if (tot == 1 || tot % 60 == 0) {
                LOGI("结果统计: 共 %u 次，带元数据 %u 次", tot, withMeta.load());
            }
        }
    }

    if (g_orig_hal) g_orig_hal(states, result);

    // 调用结束后释放副本（原函数已同步消费完元数据）
    if (clonedMeta != nullptr) g_free_meta(clonedMeta);
}

// =====================================================================
// 钩子函数
//
// 三个钩子都只替换像素内容，**永远返回原缓冲区对象**。
// =====================================================================
void hookOut(void* thiz, void* window, ANWB* anwb, int fenceFd, void* vec) {
    ANWB* use = anwb;
    // 回调层健康时由它写像素，这里让路；回调层失效则自动降级到这里
    if (enabled() && !cb_healthy() && !g_inHook.exchange(true)) {
        use = paint(anwb, window, nullptr);
        g_inHook.store(false);
    }
    if (g_orig_out) g_orig_out(thiz, window, use, fenceFd, vec);
}

void hookShared(void* thiz, void* window, ANWB* anwb, int fenceFd, void* vec) {
    ANWB* use = anwb;
    // 回调层健康时由它写像素，这里让路；回调层失效则自动降级到这里
    if (enabled() && !cb_healthy() && !g_inHook.exchange(true)) {
        use = paint(anwb, window, nullptr);
        g_inHook.store(false);
    }
    if (g_orig_shared) g_orig_shared(thiz, window, use, fenceFd, vec);
}

void hookPreview(void* thiz, int64_t ts, int64_t frameNumber, int colorSpace,
                 ANWB* anwb, int fenceFd) {
    ANWB* use = anwb;
    if (enabled() && !cb_healthy() && !g_inHook.exchange(true)) {
        use = paint(anwb, thiz, nullptr);
        g_inHook.store(false);
    }
    if (g_orig_preview) g_orig_preview(thiz, ts, frameNumber, colorSpace, use, fenceFd);
}

// =====================================================================
// 初始化
// =====================================================================
void* sym(void* handle, const char* name) {
    void* p = handle ? dlsym(handle, name) : nullptr;
    if (p == nullptr) LOGE("符号未找到: %s", name);
    return p;
}

__attribute__((constructor)) void vcamInit() {
    LOGI("libvcam 已加载 pid=%d", getpid());

    void* hCam = dlopen("libcameraservice.so", RTLD_NOW);
    if (hCam == nullptr) {
        LOGE("dlopen libcameraservice 失败: %s", dlerror());
        return;
    }
    void* hUi = dlopen("libui.so", RTLD_NOW);
    if (hUi == nullptr) {
        LOGE("dlopen libui 失败: %s", dlerror());
        return;
    }

    g_gb_ctor     = (fn_gb_ctor)sym(hUi, SYM_GB_CTOR);
    g_gb_dtor     = (fn_gb_dtor)sym(hUi, SYM_GB_DTOR);
    g_gb_lock_yuv = (fn_gb_lock_yuv)sym(hUi, SYM_GB_LOCK_YUV);
    g_gb_unlock   = (fn_gb_unlock)sym(hUi, SYM_GB_UNLOCK);
    if (!g_gb_ctor || !g_gb_dtor || !g_gb_lock_yuv || !g_gb_unlock) {
        LOGE("GraphicBuffer 相关符号缺失，无法替换");
        return;
    }

    // ---- 主注入点：HAL 回调 ----
    // 该符号指向跳转桩表（bti c ; b <真身>），必须跟随到真身再挂钩
    void* pHal = sym(hCam, SYM_HAL);
    if (pHal != nullptr) {
        void* real = follow_thunk(pHal);
        if (real != pHal) LOGI("HAL 符号是跳转桩 %p，真身 %p", pHal, real);
        g_halHook.target = real;
        g_halHook.replace = (void*)hookHAL;
        if (install_hook(g_halHook, "HAL-processCaptureResult")) {
            g_orig_hal = (fn_hal)g_halHook.trampoline;
        }
    }
    if (g_orig_hal == nullptr) {
        LOGE("HAL 回调钩子未装上，将完全依赖流层");
    }

    // ---- 兜底：流输出层 ----
    void* pOut = sym(hCam, SYM_OUT);
    if (pOut) {
        g_outHook.target = pOut;
        g_outHook.replace = (void*)hookOut;
        if (install_hook(g_outHook, "Camera3OutputStream")) {
            g_orig_out = (fn_queue)g_outHook.trampoline;
        }
    }

    void* pShared = sym(hCam, SYM_SHARED);
    if (pShared) {
        g_sharedHook.target = pShared;
        g_sharedHook.replace = (void*)hookShared;
        if (install_hook(g_sharedHook, "Camera3SharedOutputStream")) {
            g_orig_shared = (fn_queue)g_sharedHook.trampoline;
        }
    }

    void* pPreview = sym(hCam, SYM_PREVIEW);
    if (pPreview) {
        g_previewHook.target = pPreview;
        g_previewHook.replace = (void*)hookPreview;
        if (install_hook(g_previewHook, "PreviewFrameSpacer")) {
            g_orig_preview = (fn_preview)g_previewHook.trampoline;
        }
    }

    void* hMeta = dlopen("libcamera_metadata.so", RTLD_NOW);
    if (hMeta != nullptr) {
        g_find_entry   = (fn_find_entry)dlsym(hMeta, "find_camera_metadata_entry");
        g_update_entry = (fn_update_entry)dlsym(hMeta, "update_camera_metadata_entry");
        g_clone_meta   = (fn_clone_meta)dlsym(hMeta, "clone_camera_metadata");
        g_free_meta    = (fn_free_meta)dlsym(hMeta, "free_camera_metadata");
    }
    if (g_find_entry == nullptr || g_update_entry == nullptr) {
        LOGE("camera_metadata API 不可用，人脸元数据将原样透传");
    }

    void* hSync = dlopen("libsync.so", RTLD_NOW);
    if (hSync != nullptr) {
        g_sync_wait = (fn_sync_wait)dlsym(hSync, "sync_wait");
    }

    LOGI("开关: %s（共享帧 %s）", enabled() ? "已启用" : "未启用", FRAME_PATH);
    LOGI("注入点: 回调层%s + 流层兜底（回调健康时流层让路）",
         g_orig_hal != nullptr ? "已就绪" : "不可用");
}

}  // namespace
