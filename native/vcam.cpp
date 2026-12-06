// VCam —— cameraserver 进程内的相机帧替换（最小验证版）
//
// 注入方式：/system/bin/cameraserver 被替换成一个 launcher，
//          它设置 LD_PRELOAD=/system/lib64/libvcam.so 后 exec 原二进制。
// 因此在 cameraserver 启动时本库的 constructor 就会被调用。
//
// 第一阶段（本文件）：不联网，直接把每一帧的 Y 平面刷成固定灰度、色度置中性。
// 目的只有一个：证明 hook 点选对了、buffer 写得进去。
// 验证方法：VcamTest 探针 App 的指纹会从"随场景波动"变成固定的 [64,64,64,64,64]。
//
// 第二阶段再接入局域网拉流（/root/DSH/vcam/pc/server.py）。

#include <android/log.h>
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <atomic>

#include <sys/mman.h>
#include <unistd.h>

#define LOG_TAG "VCamNative"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

// =====================================================================
// 最小 ARM64 内联钩子
//
// 为什么不用 And64InlineHook：实测它的 A64HookFunction 在本机的
// libcameraservice 上静默失败（函数前导字节完全没被改写，也没有任何
// A64_HOOK 日志）。原因是该库 2018 年编写，不处理 ARMv8.5 的 BTI 保护
// ——目标函数以 `bti c`(0xd503245f) 开头。
//
// 本实现只做最简单的覆盖：
//   原函数前 16 字节 ←  ldr x17, #8 ; br x17 ; <8字节目标地址>
//   原前 16 字节搬到 trampoline，末尾跳回「原函数+16」
// 目标函数前 4 条指令均为位置无关的 prologue（bti/stp/mov/str），
// 直接搬移无需重定位。
// =====================================================================

/**
 * trampoline 池，放在本库的代码段里。
 *
 * 不能用 mmap 申请匿名内存：Android 10+ 的 W^X 策略禁止同时可写可执行
 * 的匿名映射（execmem），实测 mmap(PROT_RWX, MAP_ANON) 返回 EACCES(errno 13)。
 * 放在 .text 里则是文件映射，mprotect 成 RW 写入、再改回 RX 是允许的。
 */
// 注意 aligned(4096)：必须让池独占一页。
// 否则它和正在执行的构造函数代码共用一页，而写入时需要把页设为
// 「可写不可执行」，会立刻让当前指令段 SIGSEGV（实测踩过，
// 表现为 cameraserver 反复崩溃重启）。
// 这里必须用 const：
//   非 const 会让该段带上写标志，链接器据此生成「同时可写可执行」的段，
//   而 Android 链接器直接拒绝加载这种库
//   （error: has load segments that are both writable and executable）。
// 但 const 对象写入属于 UB，普通 memcpy 会被编译器优化掉，池永远是全 0。
// 折中：声明为 const volatile，用 volatile 存储写入，编译器无法删除。
extern "C" __attribute__((section(".text.tramp"), used, aligned(4096), visibility("default")))
const volatile unsigned char g_tramp_pool[4096] = {0};

/**
 * 判断 [addr, addr+len) 是否完整落在当前进程的「可读」映射里。
 *
 * 为什么需要：实测在 HAL 回调里读一个结构体的前 64 字节，
 * 若该对象正好位于内存页末尾，越界部分会落到未映射区域而 SEGV_MAPERR，
 * 由于那是相机数据唯一入口，一崩就是所有相机 App 闪退黑屏。
 *
 * 实现：遍历 /proc/self/maps，只要可读区间能连续覆盖整个范围即可。
 */
/**
 * 跟随「跳转桩」到函数真身。
 *
 * 实测 camera3::processCaptureResult 的符号地址 0x4f9138 并不是函数本体，
 * 而是一张 8 字节一格的桩表：
 *      0x4f9138  bti c ; b #0x377340
 *      0x4f9140  bti c ; b #0x377250   ← 下一格的另一个函数
 * 我们的 inline hook 会改写前 16 字节，等于同时改掉两个桩，
 * 导致跳到第二格的调用者被"张冠李戴"到错误函数——这就是
 * 代码跳进 /dev/ashmem/MessageQueue 不可执行区崩溃的原因。
 *
 * 这里连续跟随，直到遇到正常函数序言。
 */
static void* follow_thunk(void* p) {
    for (int i = 0; i < 6; ++i) {
        if (p == nullptr) return p;
        const uint32_t* w = (const uint32_t*)p;
        // bti c (0xd503245f) 紧跟 b imm26 (0x14......)
        if (w[0] == 0xd503245fu && (w[1] & 0xFC000000u) == 0x14000000u) {
            int32_t imm = (int32_t)(w[1] & 0x03FFFFFFu);
            if (imm & 0x02000000) imm -= 0x04000000;   // 符号扩展
            p = (char*)p + 8 + (int64_t)imm * 4;       // b 位于 p+4，目标 = p+4+imm*4
            continue;
        }
        break;
    }
    return p;
}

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
        if (strchr(perms, 'r') == nullptr) continue;   // 不可读则跳过
        if (s <= cur && cur < e) {
            cur = (uintptr_t)e;                        // 往后推进
            if (cur >= end) { ok = true; break; }
        }
    }
    fclose(f);
    return ok;
}

/** 三态探测：0=maps 里没有该地址，1=找到且可读，2=找到但不可读，3=maps 打不开 */
static int range_probe(const void* addr, size_t len, unsigned long long* segS = nullptr,
                       unsigned long long* segE = nullptr, char* permOut = nullptr) {
    if (addr == nullptr || len == 0) return 0;
    uintptr_t cur = (uintptr_t)addr;
    const uintptr_t end = cur + len;
    FILE* f = fopen("/proc/self/maps", "r");
    if (f == nullptr) return 3;
    char line[1024];
    int result = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long s = 0, e = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) != 3) continue;
        if (s <= cur && cur < e) {
            if (segS) *segS = s;
            if (segE) *segE = e;
            if (permOut) { memcpy(permOut, perms, 7); permOut[7] = 0; }
            if (strchr(perms, 'r') == nullptr) { result = 2; break; }
            cur = (uintptr_t)e;
            if (cur >= end) { result = 1; break; }
        }
    }
    fclose(f);
    return result;
}

struct InlineHook {
    void* target = nullptr;
    void* trampoline = nullptr;
    void* replace = nullptr;
    uint8_t saved[16] = {0};
    bool ok = false;
};

static InlineHook g_outHook;
static InlineHook g_sharedHook;
static InlineHook g_previewHook;
static InlineHook g_halHook;

/** 把地址所在页改成「可读可写、不可执行」——严格 W^X，写完再改回可执行。 */
static bool make_writable(void* addr, size_t len) {
    uintptr_t page = reinterpret_cast<uintptr_t>(addr) & ~(uintptr_t)(getpagesize() - 1);
    size_t total = ((reinterpret_cast<uintptr_t>(addr) + len) - page);
    // 直接一步到 RWX：实测「先 RW 写入、再 RX 还原」时，第二步会被
    // Android 17 内核拒绝（EACCES，且无 SELinux 记录），
    // 而保留执行位不摘掉的写入方式可以通过。
    int r = mprotect(reinterpret_cast<void*>(page), total,
                     PROT_READ | PROT_WRITE | PROT_EXEC);
    if (r != 0) {
        LOGE("mprotect(RWX) 失败 addr=%p errno=%d", addr, errno);
        return false;
    }
    return true;
}

/** 改回「可读可执行、不可写」。 */
static bool make_executable(void* addr, size_t len) {
    uintptr_t page = reinterpret_cast<uintptr_t>(addr) & ~(uintptr_t)(getpagesize() - 1);
    size_t total = ((reinterpret_cast<uintptr_t>(addr) + len) - page);
    int r = mprotect(reinterpret_cast<void*>(page), total, PROT_READ | PROT_EXEC);
    if (r != 0) {
        LOGE("mprotect(RX) 失败 addr=%p errno=%d", addr, errno);
        return false;
    }
    return true;
}

static bool install_hook(InlineHook& h, const char* tag) {
    if (h.target == nullptr || h.replace == nullptr) return false;

    // 1) 从 .text 里的池中取一块（每块 64 字节，够放 16 字节原码 + 16 字节跳回）
    static std::atomic<int> poolIdx{0};
    int idx = poolIdx.fetch_add(1);
    if (idx * 64 + 64 > (int)sizeof(g_tramp_pool)) {
        LOGE("%s: trampoline 池已满", tag);
        return false;
    }
    uint8_t* tramp = (uint8_t*)(g_tramp_pool + idx * 64);

    // 池在代码段里，先改成可写才能填内容
    if (!make_writable(tramp, 64)) {
        LOGE("%s: trampoline 池无法改为可写", tag);
        return false;
    }
    h.trampoline = tramp;

    uint8_t* t = (uint8_t*)tramp;
    uint8_t* tgt = (uint8_t*)h.target;

    // 2) 保存原前 16 字节
    memcpy(h.saved, tgt, 16);

    // 3) trampoline = 原始 16 字节 + 跳回 target+16，用 volatile 写避免被优化
    uint8_t code[32];
    memcpy(code, h.saved, 16);
    uint64_t back = (uint64_t)(tgt + 16);
    uint32_t* c32 = (uint32_t*)(code + 16);
    c32[0] = 0x58000051u;   // ldr x17, #8
    c32[1] = 0xD61F0220u;   // br  x17
    memcpy(code + 24, &back, 8);
    {
        volatile uint8_t* v = t;
        for (int i = 0; i < 32; ++i) v[i] = code[i];
    }

    // 4) 改写目标前 16 字节：跳进 replace
    if (!make_writable(tgt, 16)) {
        LOGE("%s: 无法写入目标代码页", tag);
        return false;
    }
    uint32_t patch[4];
    patch[0] = 0x58000051u;  // ldr x17, #8
    patch[1] = 0xD61F0220u;  // br  x17
    uint64_t dest = (uint64_t)h.replace;
    memcpy(&patch[2], &dest, 8);
    memcpy(tgt, patch, 16);

    __builtin___clear_cache((char*)tgt, (char*)tgt + 16);
    __builtin___clear_cache((char*)t, (char*)t + 32);

    // 注意：不再尝试把页面改回「只读可执行」——
    // 实测那一步会被内核拒绝（EACCES），保持 RWX 是可用的折中。

    h.ok = true;
    // 回读校验：确认写入真的落到被执行的那块内存上
    LOGI("%s: 已安装 target=%p trampoline=%p replace=%p", tag, h.target, h.trampoline, h.replace);
    LOGI("%s: 池回读 %02x %02x %02x %02x | %02x %02x %02x %02x", tag,
         t[0], t[1], t[2], t[3], t[16], t[17], t[18], t[19]);
    return true;
}


// ---------------------------------------------------------------- 结构镜像
// 与 AOSP frameworks/native/libs/nativewindow/include/system/window.h 对齐。
// 只在 arm64 上使用；字段偏移已在注释里标明，便于日后核对。
struct android_native_base_local {
    int magic;        // 0
    int version;      // 4
    void* reserved[4];// 8..39
    void (*incRef)(void*);  // 40
    void (*decRef)(void*);  // 48
};                    // sizeof = 56

struct ANWB {
    android_native_base_local common;  // 0..55
    int width;         // 56
    int height;        // 60
    int stride;        // 64
    int format;        // 68
    int usage_deprecated;  // 72
    int _pad;              // 76
    uintptr_t layerCount;  // 80
    void* reserved1[1];    // 88
    const void* handle;    // 96
    uint64_t usage;        // 104
    void* reserved_proc[7];
};

// native_handle_t 的最小本地定义（NDK 未暴露 cutils 头）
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

// ---------------------------------------------------------------- 目标符号
// android::camera3::Camera3OutputStream::queueBufferToConsumer(
//     sp<ANativeWindow>&, ANativeWindowBuffer*, int, vector<uint64_t> const&)
// 预览节流层：Android 14+ 新增，夹在输出流与 Surface 之间。
// 实测微信等第三方 App 的「屏幕预览流」走这里（format 0x1000），
// 不经过 queueBufferToConsumer，只 hook 后者会漏掉它们的预览。
// 【第 1 层】HAL 回调的最终落点：所有相机帧进入 cameraserver 的唯一入口。
// 参数是 C 结构体指针，布局稳定：
//   camera_capture_result { frame_number, num_output_buffers, output_buffers*, ... }
// 每个 output_buffer = { stream*, buffer_handle_t*, status, acquire_fence, release_fence }
constexpr const char* SYM_HAL =
    "_ZN7android7camera320processCaptureResultERNS0_19CaptureOutputStatesEPKNS0_21camera_capture_resultE";

constexpr const char* SYM_PREVIEW =
    "_ZN7android7camera318PreviewFrameSpacer18queuePreviewBufferElliP19ANativeWindowBufferi";

constexpr const char* SYM_OUT =
    "_ZN7android7camera319Camera3OutputStream21queueBufferToConsumer"
    "ERNS_2spI13ANativeWindowEEP19ANativeWindowBufferi"
    "RKNSt3__16vectorImNS8_9allocatorImEEEE";

// 共享输出流的同名重载
constexpr const char* SYM_SHARED =
    "_ZN7android7camera325Camera3SharedOutputStream21queueBufferToConsumer"
    "ERNS_2spI13ANativeWindowEEP19ANativeWindowBufferi"
    "RKNSt3__16vectorImNS8_9allocatorImEEEE";

// GraphicBuffer 侧（libui.so）
// 不用 GraphicBuffer::from()：实测它在 cameraserver 里会往 libui 的只读段
// （.eh_frame 区）写入而 SIGSEGV_ACCERR。改为自己用 handle 构造包装对象。
constexpr const char* SYM_GB_CTOR     = "_ZN7android13GraphicBufferC1EPK13native_handleNS0_16HandleWrapMethodEjjijmj";
constexpr const char* SYM_GB_DTOR     = "_ZN7android13GraphicBufferD1Ev";
constexpr const char* SYM_GB_LOCK_YUV = "_ZN7android13GraphicBuffer9lockYCbCrEjP13android_ycbcr";
constexpr const char* SYM_GB_UNLOCK   = "_ZN7android13GraphicBuffer6unlockEv";
// 普通 lock()：私有格式下 lockYCbCr 会失败，改用这个拿裸指针
constexpr const char* SYM_GB_LOCK     = "_ZN7android13GraphicBuffer4lockEjPPvPiS3_";
// 带 native_handle 的构造函数（不需要 std::string，可直接调用）
// 真正的分配构造函数：GraphicBuffer(w, h, fmt, usage, std::string)
// 由它内部走 GraphicBufferAllocator，对象、虚表、引用计数回调都会被正确建立，
// 从而能通过 CFI 校验（手工往裸内存里摆对象会被 __cfi_slowpath 拦下）。
constexpr const char* SYM_GB_CTOR_ALLOC =
    "_ZN7android13GraphicBufferC1EjjijNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE";

// HAL_PIXEL_FORMAT_YCbCr_420_888 / NV21
// AFBC 是按 usage 标志决定的（来自 MTK libmtkcam_grallocutils.so）：
//   no_afbc_usage_flags = 0x0200000000000000  (bit 57)
//   no_afbc_usage_mask  = 0x1200000000000000
// 相机输出流的 usage 由 getEndpointUsage() 决定，随后被
// native_window_set_usage(mConsumer, mUsage) 设给 Surface。
// 在这里 OR 进 bit57，gralloc 就会分配非压缩（可 CPU lock）的缓冲区。
constexpr const char* SYM_GET_USAGE_OUT =
    "_ZN7android7camera319Camera3OutputStream16getEndpointUsageEPm";
constexpr const char* SYM_GET_USAGE_SHARED =
    "_ZN7android7camera325Camera3SharedOutputStream16getEndpointUsageEPm";
constexpr uint64_t NO_AFBC_BIT  = 0x0200000000000000ULL;
// 实测 0x1000 缓冲区的 usage = 0x20100 = HW_CAMERA_WRITE | HW_TEXTURE，
// 缺 HW_RENDER(0x200) 位，导致 EGL 无法把它绑成渲染目标
// （GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT / GL_INVALID_OPERATION）。
// 补上这一位即可让 GPU 渲染进去，同时保持 AFBC 压缩不变（HAL 不受影响）。
constexpr uint64_t HW_RENDER_BIT = 0x0000000000000200ULL;
// Surface::query(int what, int* value)。what==NATIVE_WINDOW_FORMAT(2) 时
// 返回的是该 Surface 的缓冲区格式。MTK 的 gralloc 会把 App 请求的
// PRIVATE(0x22) 报成 0x1000，cameraservice 据此把整条链路配置成 UFBC。
// 在这里谎报成 0x11(NV21)，cameraservice 就会按 NV21 配置 ISP 与 BufferQueue。
constexpr const char* SYM_SURFACE_QUERY = "_ZNK7android7Surface5queryEiPi";
constexpr int NATIVE_WINDOW_FORMAT = 2;

constexpr int FMT_YUV420_888    = 0x23;
constexpr int FMT_NV21          = 0x11;
// HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED —— 由 gralloc 决定实际布局，
// 相机预览常用它，MTK 上底层通常是 YUV 4:2:0。
constexpr int FMT_IMPL_DEFINED  = 0x22;
// 厂商私有格式。实测微信扫码的「屏幕预览流」用的就是它：
//   Stream[0] Consumer=SurfaceTexture  Dims=2340x1080 format=0x1000
// 只处理 0x23 会导致「分析流被替换、显示流照旧」的假象。
constexpr int FMT_PRIVATE_1000  = 0x1000;
// fourcc 形式声明的格式。0x32315659 = ASCII "YV12"。
// 实测系统相机会开两路 YV12（1280x720 / 1280x960）专门送 AI 检测，
// 不认这个格式就会导致「预览已替换、但检测框仍基于真实画面」。
constexpr int FMT_YV12_FOURCC   = 0x32315659;

// GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN
constexpr uint32_t USAGE_SW_RW = 0x3 | 0x30;

// ---------------------------------------------------------------- 函数指针
typedef void  (*fn_gb_ctor)(void*, const void* handle, int wrapMethod,
                            uint32_t w, uint32_t h, int32_t fmt,
                            uint32_t usage, uint64_t layerCount, uint32_t stride);
typedef int   (*fn_gb_lock_yuv)(void*, uint32_t, android_ycbcr_t*);
typedef int   (*fn_gb_unlock)(void*);
typedef void  (*fn_gb_dtor)(void*);
typedef int   (*fn_gb_lock)(void*, uint32_t, void**, int*, int*);
typedef void  (*fn_gb_ctor_alloc)(void*, uint32_t, uint32_t, int32_t, uint32_t, void*);
typedef int32_t (*fn_get_usage)(void*, uint64_t*);
typedef void  (*fn_queue)(void*, void*, ANWB*, int, void*);
typedef void  (*fn_preview)(void*, int64_t, int64_t, int, ANWB*, int);
typedef void  (*fn_hal)(void* states, const void* result);

fn_gb_ctor     g_gb_ctor      = nullptr;
fn_gb_dtor     g_gb_dtor      = nullptr;
fn_gb_lock_yuv g_gb_lock_yuv  = nullptr;
fn_gb_unlock   g_gb_unlock    = nullptr;
fn_gb_lock     g_gb_lock      = nullptr;
fn_gb_ctor_alloc g_gb_ctor_alloc = nullptr;
fn_get_usage   g_orig_usage_out    = nullptr;
fn_get_usage   g_orig_usage_shared = nullptr;
static InlineHook g_usageOutHook, g_usageSharedHook;
static InlineHook g_queryHook;
typedef int32_t (*fn_query)(const void*, int, int*);
static fn_query g_orig_query = nullptr;
fn_preview     g_orig_preview = nullptr;
fn_hal         g_orig_hal     = nullptr;

fn_queue g_orig_out    = nullptr;
fn_queue g_orig_shared = nullptr;

// ---------------------------------------------------------------- 运行时状态
std::atomic<uint64_t> g_frameSeq{0};
std::atomic<bool>     g_inHook{false};

/**
 * 运行期开关。
 *
 * 用系统属性而不是文件：cameraserver 跑在 u:r:cameraserver:s0，
 * 没有 /data/adb 的访问权，用文件会永远读不到。
 * 属性读不到时默认开启（模块存在的意义就是替换画面）；
 * 要临时关闭：setprop vcam.paint 0
 */
bool enabled() {
    char v[PROP_VALUE_MAX] = {0};
    // 新：持久属性；旧：临时属性，两者都认，便于命令行临时覆盖
    if (__system_property_get("persist.vcam.enable", v) > 0) return v[0] != '0';
    if (__system_property_get("vcam.enable", v) > 0) return v[0] != '0';
    return true;  // 默认开启
}

/** 把一帧刷成固定灰度。Y=64，色度=128（中性灰）。 */
/** 按秒节流：同一 key 每秒最多打印一次，避免计数器被提前耗尽。 */
static bool should_log(const char* key) {
    static const char* keys[8] = {0};
    static int64_t times[8] = {0};
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now = (int64_t)ts.tv_sec;
    for (int i = 0; i < 8; ++i) {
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

/**
 * 0x1000 私有格式两种 lock 都失败（CPU 完全拿不到指针，疑似 AFBC 压缩）。
 * 那就换一块自己分配的普通 YUV 缓冲区顶上。
 *
 * 分配路径：AHardwareBuffer_allocate(C API) → getNativeHandle
 *          → GraphicBuffer(w,h,fmt,usage,stride,layerCount,handle,false)
 * 全程不碰 std::string，避免 libc++ ABI 问题。
 */
// =====================================================================
// GPU 侧写入实验（EGL）
//
// 动机：UFBC 缓冲区在 CPU 侧四种访问方式全部失败
//   （lockYCbCr / lock / mmap=ENODEV / 伪装format=ENOSYS）。
// 但 GPU 天生能访问 UFBC——它不需要 CPU 指针，直接把 buffer 绑成
// EGLImage 渲染即可。这是不碰内核前提下唯一可能写入的方式。
//
// 已知风险：该 buffer 的 usage 是 0x20100 = HW_CAMERA_WRITE | HW_TEXTURE，
// 没有 HW_RENDER 位。若驱动严格按 usage 校验，作为渲染目标会失败。
// =====================================================================
#define EGL_NATIVE_BUFFER_ANDROID 0x3140
#define EGL_IMAGE_PRESERVED_KHR   0x30D2
#define EGL_OPENGL_ES_API         0x30A0
#define EGL_OPENGL_ES2_BIT        0x0004
#define EGL_SURFACE_TYPE          0x3033
#define EGL_PBUFFER_BIT           0x0001
#define EGL_RENDERABLE_TYPE       0x3040
#define EGL_NONE                  0x3038
#define GL_RENDERBUFFER           0x8D41
#define GL_FRAMEBUFFER            0x8D40
#define GL_COLOR_ATTACHMENT0      0x8CE0
#define GL_FRAMEBUFFER_COMPLETE   0x8CD5

typedef void* EGLDisplay_t;
typedef void* EGLContext_t;
typedef void* EGLSurface_t;
typedef void* EGLImage_t;
typedef void* EGLConfig_t;

struct EglApi {
    bool ready = false;
    EGLDisplay_t dpy = nullptr;
    EGLContext_t ctx = nullptr;
    EGLSurface_t surf = nullptr;

    void* (*eglGetDisplay)(int) = nullptr;
    int   (*eglInitialize)(EGLDisplay_t, int*, int*) = nullptr;
    int   (*eglBindAPI)(unsigned) = nullptr;
    int   (*eglChooseConfig)(EGLDisplay_t, const int*, EGLConfig_t*, int, int*) = nullptr;
    EGLContext_t (*eglCreateContext)(EGLDisplay_t, EGLConfig_t, EGLContext_t, const int*) = nullptr;
    EGLSurface_t (*eglCreatePbufferSurface)(EGLDisplay_t, EGLConfig_t, const int*) = nullptr;
    int   (*eglMakeCurrent)(EGLDisplay_t, EGLSurface_t, EGLSurface_t, EGLContext_t) = nullptr;
    int   (*eglGetError)() = nullptr;
    void* (*eglGetProcAddress)(const char*) = nullptr;

    EGLImage_t (*eglCreateImageKHR)(EGLDisplay_t, EGLContext_t, unsigned, void*, const int*) = nullptr;
    int   (*eglDestroyImageKHR)(EGLDisplay_t, EGLImage_t) = nullptr;
    void  (*glEGLImageTargetRenderbufferStorageOES)(unsigned, EGLImage_t) = nullptr;

    void (*glGenRenderbuffers)(int, unsigned*) = nullptr;
    void (*glBindRenderbuffer)(unsigned, unsigned) = nullptr;
    void (*glGenFramebuffers)(int, unsigned*) = nullptr;
    void (*glBindFramebuffer)(unsigned, unsigned) = nullptr;
    void (*glFramebufferRenderbuffer)(unsigned, unsigned, unsigned, unsigned) = nullptr;
    unsigned (*glCheckFramebufferStatus)(unsigned) = nullptr;
    void (*glViewport)(int, int, int, int) = nullptr;
    void (*glClearColor)(float, float, float, float) = nullptr;
    void (*glClear)(unsigned) = nullptr;
    void (*glFinish)() = nullptr;
    unsigned (*glGetError)() = nullptr;
};

static EglApi g_egl;

static bool egl_init() {
    if (g_egl.ready) return true;
    void* hEgl = dlopen("libEGL.so", RTLD_NOW);
    void* hGl  = dlopen("libGLESv2.so", RTLD_NOW);
    if (hEgl == nullptr || hGl == nullptr) {
        LOGE("EGL: dlopen 失败 egl=%p gl=%p", hEgl, hGl);
        return false;
    }
    auto L = [](void* h, const char* n) { return dlsym(h, n); };
    g_egl.eglGetDisplay  = (decltype(g_egl.eglGetDisplay))L(hEgl, "eglGetDisplay");
    g_egl.eglInitialize  = (decltype(g_egl.eglInitialize))L(hEgl, "eglInitialize");
    g_egl.eglBindAPI     = (decltype(g_egl.eglBindAPI))L(hEgl, "eglBindAPI");
    g_egl.eglChooseConfig= (decltype(g_egl.eglChooseConfig))L(hEgl, "eglChooseConfig");
    g_egl.eglCreateContext=(decltype(g_egl.eglCreateContext))L(hEgl, "eglCreateContext");
    g_egl.eglCreatePbufferSurface=(decltype(g_egl.eglCreatePbufferSurface))L(hEgl, "eglCreatePbufferSurface");
    g_egl.eglMakeCurrent = (decltype(g_egl.eglMakeCurrent))L(hEgl, "eglMakeCurrent");
    g_egl.eglGetError    = (decltype(g_egl.eglGetError))L(hEgl, "eglGetError");
    g_egl.eglGetProcAddress=(decltype(g_egl.eglGetProcAddress))L(hEgl, "eglGetProcAddress");
    g_egl.glGenRenderbuffers=(decltype(g_egl.glGenRenderbuffers))L(hGl, "glGenRenderbuffers");
    g_egl.glBindRenderbuffer=(decltype(g_egl.glBindRenderbuffer))L(hGl, "glBindRenderbuffer");
    g_egl.glGenFramebuffers =(decltype(g_egl.glGenFramebuffers))L(hGl, "glGenFramebuffers");
    g_egl.glBindFramebuffer =(decltype(g_egl.glBindFramebuffer))L(hGl, "glBindFramebuffer");
    g_egl.glFramebufferRenderbuffer=(decltype(g_egl.glFramebufferRenderbuffer))L(hGl, "glFramebufferRenderbuffer");
    g_egl.glCheckFramebufferStatus=(decltype(g_egl.glCheckFramebufferStatus))L(hGl, "glCheckFramebufferStatus");
    g_egl.glViewport      = (decltype(g_egl.glViewport))L(hGl, "glViewport");
    g_egl.glClearColor    = (decltype(g_egl.glClearColor))L(hGl, "glClearColor");
    g_egl.glClear         = (decltype(g_egl.glClear))L(hGl, "glClear");
    g_egl.glFinish        = (decltype(g_egl.glFinish))L(hGl, "glFinish");
    g_egl.glGetError      = (decltype(g_egl.glGetError))L(hGl, "glGetError");
    if (g_egl.eglGetProcAddress != nullptr) {
        g_egl.eglCreateImageKHR =
            (decltype(g_egl.eglCreateImageKHR))g_egl.eglGetProcAddress("eglCreateImageKHR");
        g_egl.eglDestroyImageKHR =
            (decltype(g_egl.eglDestroyImageKHR))g_egl.eglGetProcAddress("eglDestroyImageKHR");
        g_egl.glEGLImageTargetRenderbufferStorageOES =
            (decltype(g_egl.glEGLImageTargetRenderbufferStorageOES))
            g_egl.eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
    }
    if (g_egl.eglGetDisplay == nullptr || g_egl.eglCreateImageKHR == nullptr ||
        g_egl.glEGLImageTargetRenderbufferStorageOES == nullptr) {
        LOGE("EGL: 关键函数缺失");
        return false;
    }
    g_egl.dpy = g_egl.eglGetDisplay(0 /*EGL_DEFAULT_DISPLAY*/);
    if (g_egl.dpy == nullptr) { LOGE("EGL: eglGetDisplay 失败"); return false; }
    int maj = 0, min = 0;
    if (!g_egl.eglInitialize(g_egl.dpy, &maj, &min)) {
        LOGE("EGL: eglInitialize 失败 err=0x%x", g_egl.eglGetError());
        return false;
    }
    g_egl.eglBindAPI(EGL_OPENGL_ES_API);
    const int cfgAttr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
    EGLConfig_t cfg = nullptr; int n = 0;
    if (!g_egl.eglChooseConfig(g_egl.dpy, cfgAttr, &cfg, 1, &n) || n < 1) {
        LOGE("EGL: eglChooseConfig 失败 err=0x%x", g_egl.eglGetError());
        return false;
    }
    const int ctxAttr[] = { 0x3098 /*EGL_CONTEXT_CLIENT_VERSION*/, 2, EGL_NONE };
    g_egl.ctx = g_egl.eglCreateContext(g_egl.dpy, cfg, nullptr, ctxAttr);
    if (g_egl.ctx == nullptr) {
        LOGE("EGL: eglCreateContext 失败 err=0x%x", g_egl.eglGetError());
        return false;
    }
    const int pbAttr[] = { 0x3057 /*EGL_WIDTH*/, 16, 0x3056 /*EGL_HEIGHT*/, 16, EGL_NONE };
    g_egl.surf = g_egl.eglCreatePbufferSurface(g_egl.dpy, cfg, pbAttr);
    if (!g_egl.eglMakeCurrent(g_egl.dpy, g_egl.surf, g_egl.surf, g_egl.ctx)) {
        LOGE("EGL: eglMakeCurrent 失败 err=0x%x", g_egl.eglGetError());
        return false;
    }
    g_egl.ready = true;
    LOGI("EGL 初始化成功（%d.%d）", maj, min);
    return true;
}

/** 用 GPU 把整块缓冲区清成绿色。返回 true 表示渲染命令已下发。 */
static bool egl_render_into(ANWB* anwb) {
    if (!egl_init()) return false;
    const int imgAttr[] = { EGL_IMAGE_PRESERVED_KHR, 1, EGL_NONE };
    EGLImage_t img = g_egl.eglCreateImageKHR(g_egl.dpy, nullptr /*EGL_NO_CONTEXT*/,
                                             EGL_NATIVE_BUFFER_ANDROID, anwb, imgAttr);
    if (img == nullptr) {
        LOGE("EGL: eglCreateImageKHR 失败 err=0x%x", g_egl.eglGetError());
        return false;
    }
    unsigned rb = 0;
    g_egl.glGenRenderbuffers(1, &rb);
    g_egl.glBindRenderbuffer(GL_RENDERBUFFER, rb);
    g_egl.glEGLImageTargetRenderbufferStorageOES(GL_RENDERBUFFER, img);
    unsigned e1 = g_egl.glGetError();

    unsigned fbo = 0;
    g_egl.glGenFramebuffers(1, &fbo);
    g_egl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    g_egl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    unsigned st = g_egl.glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        LOGE("EGL: FBO 不完整 state=0x%x（glErr=0x%x）", st, e1);
        g_egl.eglDestroyImageKHR(g_egl.dpy, img);
        return false;
    }
    g_egl.glViewport(0, 0, (int)anwb->width, (int)anwb->height);
    g_egl.glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
    g_egl.glClear(0x4000 /*GL_COLOR_BUFFER_BIT*/);
    g_egl.glFinish();
    unsigned e2 = g_egl.glGetError();
    g_egl.eglDestroyImageKHR(g_egl.dpy, img);
    LOGI("EGL 渲染完成 %dx%d glErr(after)=0x%x", anwb->width, anwb->height, e2);
    return true;
}

static ANWB* make_replacement_buffer(int w, int h) {
    if (g_gb_ctor_alloc == nullptr) return nullptr;

    struct Slot { int w, h; void* mem; ANWB* buf; };
    static Slot slots[4] = {};
    for (auto& sl : slots) {
        if (sl.w == w && sl.h == h && sl.buf != nullptr) return sl.buf;
    }

    // 构造一个 libc++ 短字符串（≤22 字符：内容 + 长度存在 [23]，高位为短串标志）
    struct LibcppStr { uint8_t b[24]; };
    LibcppStr name;
    memset(&name, 0, sizeof(name));
    const char* txt = "vcam";
    size_t n = 4;
    memcpy(name.b, txt, n);
    name.b[23] = (uint8_t)(n | 0x80);

    for (auto& sl : slots) {
        if (sl.buf != nullptr) continue;
        void* mem = mmap(nullptr, 2048, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) return nullptr;
        memset(mem, 0, 2048);

        // 真正走分配器；usage 含 CPU 读写与 GPU 采样
        const uint32_t usage = (1u << 2) | (1u << 3) | (1u << 8);
        g_gb_ctor_alloc(mem, (uint32_t)w, (uint32_t)h, FMT_YUV420_888, usage, &name);

        sl.w = w; sl.h = h; sl.mem = mem; sl.buf = (ANWB*)mem;
        if (should_log("newbuf")) {
            LOGI("已用真正构造函数分配 %dx%d gb=%p", w, h, mem);
        }
        return sl.buf;
    }
    return nullptr;
}

// =====================================================================
// 共享帧读取：把手机侧拉流器写下的 I420 帧贴进相机缓冲区
//
// 数据来源：/data/misc/cameraserver/vcam_frame.i420
//   —— 该目录属主就是 cameraserver（上下文 oplus_algo_data_file），
//      libvcam 在 cameraserver 进程内读自己的数据目录天然被 SELinux 允许，
//      不需要额外 sepolicy、不需要重启。
//
// 文件格式（与 pc/server.py 的 /frame.yuv 一致，小端）：
//   [0:4]   "VCAM"
//   [4:8]   width  u32
//   [8:12]  height u32
//   [12:16] format u32 = 1 (I420)
//   [16:]   Y 平面 (w*h) + U (w/2*h/2) + V (w/2*h/2)，紧排
//
// 目标缓冲区可能是 2340x1080（微信）或 1280x720（探针），源通常 640x480，
// 用最近邻缩放——二维码不在乎插值质量。
// =====================================================================
static const char* FRAME_PATH = "/data/misc/cameraserver/vcam_frame.i420";

/** 读取共享帧并缩放贴到目标平面。返回 true 表示成功贴入。 */
static bool blit_shared_frame(uint8_t* yp, size_t ystride,
                              uint8_t* cbp, uint8_t* crp, size_t cstride, size_t chroma_step,
                              int dstW, int dstH) {
    if (yp == nullptr || dstW <= 0 || dstH <= 0) return false;

    int fd = open(FRAME_PATH, O_RDONLY);
    if (fd < 0) {
        if (should_log("nofile")) LOGI("共享帧文件打不开 %s（errno=%d）", FRAME_PATH, errno);
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 64) {
        close(fd);
        return false;
    }
    const size_t fsz = (size_t)st.st_size;
    void* m = mmap(nullptr, fsz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        if (should_log("mmapframe")) LOGE("共享帧 mmap 失败 errno=%d", errno);
        return false;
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

        // ---- 等比缩放 + 居中 + 黑边（绝不拉伸）----
        //
        // 之前是硬拉伸到目标尺寸：640x480 → 2340x1080 横向放大 1.63 倍，
        // 二维码变成长方形，微信的解码器就扫不出来（OpenCV 扛得住，
        // 微信扛不住）。这里改成等比缩放，多出来的地方填黑。
        int64_t fitW = (int64_t)sw * dstH / sh;      // 按高度铺满时的宽度
        int outW, outH;
        if (fitW <= dstW) { outH = dstH; outW = (int)fitW; }
        else { outW = dstW; outH = (int)((int64_t)sh * dstW / sw); }
        if (outW < 2) outW = 2;
        if (outH < 2) outH = 2;
        const int offX = (dstW - outW) / 2;
        const int offY = (dstH - outH) / 2;

        // 先整幅填黑（limited range 的黑是 16；色度中性是 128）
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

        // ---- 亮度平面：等比缩放进中间的矩形 ----
        for (int r = 0; r < outH; ++r) {
            const int sr = (int)((int64_t)r * sh / outH);
            uint8_t* drow = yp + (size_t)(offY + r) * ystride + offX;
            const uint8_t* srow = sy + (size_t)sr * sw;
            if ((int)sw == outW) {
                memcpy(drow, srow, (size_t)outW);
            } else {
                for (int c = 0; c < outW; ++c) {
                    drow[c] = srow[(int)((int64_t)c * sw / outW)];
                }
            }
        }

        // ---- 色度平面（注意 chroma_step：可能是 1 或 2）----
        if (cbp != nullptr && crp != nullptr) {
            const int ocw = (outW + 1) / 2;
            const int och = (outH + 1) / 2;
            const int scw = (int)(sw / 2);
            const int sch = (int)(sh / 2);
            const int cox = offX / 2;
            const int coy = offY / 2;
            for (int r = 0; r < och; ++r) {
                const int sr = (int)((int64_t)r * sch / och);
                for (int c = 0; c < ocw; ++c) {
                    const int sc = (int)((int64_t)c * scw / ocw);
                    const size_t di = (size_t)(coy + r) * cstride +
                                      (size_t)(cox + c) * chroma_step;
                    const size_t si = (size_t)sr * scw + sc;
                    cbp[di] = su[si];
                    crp[di] = sv[si];
                }
            }
        }
        ok = true;

        static std::atomic<uint32_t> okCount{0};
        uint32_t n = okCount.fetch_add(1) + 1;
        if (n == 1 || n % 120 == 0) {
            LOGI("共享帧已贴入第 %u 帧：源 %ux%u → 目标 %dx%d（等比 %dx%d，黑边 上下%d 左右%d）",
                 n, sw, sh, dstW, dstH, outW, outH, offY, offX);
        }
    } while (false);

    munmap(m, fsz);
    return ok;
}

ANWB* paint(ANWB* anwb, void* window) {
    if (anwb == nullptr) return anwb;
    int w = anwb->width;
    int h = anwb->height;
    int fmt = anwb->format;

    // 合理性检查：布局若对不上，这里会先挡下，避免写坏内存
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || anwb->stride <= 0) {
        if (should_log("badfields")) {
            LOGE("buffer 字段不合理: w=%d h=%d stride=%d fmt=0x%x", w, h, anwb->stride, fmt);
        }
        return anwb;
    }
    if (fmt != FMT_YUV420_888 && fmt != FMT_NV21 &&
        fmt != FMT_IMPL_DEFINED && fmt != FMT_PRIVATE_1000 &&
        fmt != FMT_YV12_FOURCC) {
        if (should_log("skipfmt")) {
            LOGI("跳过不支持的格式: fmt=0x%x %dx%d stride=%d", fmt, w, h, anwb->stride);
        }
        return anwb;
    }

    // ---- 0x1000 直接放行 ----
    //
    // 这是 MTK 的 UFBC 私有硬件压缩格式：lockYCbCr / lock / mmap(fd) /
    // 伪装 format / 自建 buffer 替换 / EGL 渲染 —— 六种方式全部实测失败，
    // 只有 ISP 能写、显示控制器能读。
    //
    // 这里必须**什么都不做**：早期版本在这条路径上跑过 EGL 建上下文、
    // 分配替代缓冲区、诊断 dump 等实验，会干扰相机管线，导致 App 的预览变黑。
    if (fmt == FMT_PRIVATE_1000) {
        if (should_log("skip1000")) LOGI("0x1000 放行（UFBC 私有格式，不做任何处理）");
        return anwb;
    }

    // 识别每一路流：尺寸/格式/消费端窗口任一变化就打印，便于排查「替换了却看不到」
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

    // 0x1000 私有格式诊断：按时间节流（每秒最多一次），
    // 所有读取都在 ANativeWindowBuffer 结构体内部，不会越界。
    if (fmt == FMT_PRIVATE_1000) {
        static std::atomic<int64_t> lastLog{0};
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t now = (int64_t)ts.tv_sec;
        if (lastLog.exchange(now) != now) {
            const native_handle_local* h = (const native_handle_local*)anwb->handle;
            LOGI("0x1000 诊断: %dx%d stride=%d fmt=0x%x usage=0x%llx handle=%p",
                 w, h, anwb->stride, fmt,
                 (unsigned long long)anwb->usage, anwb->handle);
            if (h != nullptr) {
                LOGI("0x1000 handle: ver=%d numFds=%d numInts=%d",
                     h->version, h->numFds, h->numInts);
                // 把 fd 之后的整数区打出来，用宽高(2340/1080)定位格式字段
                int base = h->numFds;
                int n = h->numInts < 24 ? h->numInts : 24;
                for (int i = 0; i + 3 < n; i += 4) {
                    LOGI("0x1000 ints[%d..%d]: %d %d %d %d",
                         i, i + 3,
                         h->data[base + i], h->data[base + i + 1],
                         h->data[base + i + 2], h->data[base + i + 3]);
                }
            }
            // no_afbc 标志位检查
            const uint64_t mask  = 0x1200000000000000ULL;
            const uint64_t flags = 0x0200000000000000ULL;
            bool noAfbc = (anwb->usage & mask) == flags;
            LOGI("0x1000 AFBC 判定: usage&mask=0x%llx 期望=0x%llx -> %s",
                 (unsigned long long)(anwb->usage & mask),
                 (unsigned long long)flags,
                 noAfbc ? "线性(非AFBC)" : "可能是 AFBC 压缩");
        }
    }

    // ---- GPU 侧写入实验：EGL 渲染进 UFBC 缓冲区 ----
    if (fmt == FMT_PRIVATE_1000) {
        static std::atomic<int> gpuTried{0};
        if (gpuTried.fetch_add(1) < 1) {
            bool ok = egl_render_into(anwb);
            LOGI("GPU 实验: 结论 = %s", ok ? "EGL 渲染成功 ✅" : "EGL 渲染失败 ❌");
        }
    }

    // ---- 实验：复制 handle，把 format 从 0x1000 改成 0x11 ----
    // 依据：dump 出的私有数据里 ints[3] 与 ints[16] 均为 4096(=0x1000)，
    // 且紧邻 width=2340 / height=1080，符合私有 handle 的常规布局。
    // 只做 lock 验证（不写像素），避免布局误判导致内存破坏。
    if (fmt == FMT_PRIVATE_1000 && anwb->handle != nullptr) {
        static std::atomic<int> done{0};
        if (done.fetch_add(1) < 1) {
            const native_handle_local* src = (const native_handle_local*)anwb->handle;
            size_t csz = sizeof(native_handle_local) +
                         (size_t)(src->numFds + src->numInts) * sizeof(int);
            void* cp = mmap(nullptr, csz + 64, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (cp != MAP_FAILED) {
                memcpy(cp, src, csz);
                native_handle_local* dst = (native_handle_local*)cp;
                int* dstInts = dst->data + dst->numFds;
                LOGI("伪装实验: 原 ints[3]=%d ints[16]=%d", dstInts[3], dstInts[16]);
                dstInts[3] = FMT_NV21;
                dstInts[16] = FMT_NV21;

                // 用伪装后的 handle 构造包装对象
                void* mem2 = mmap(nullptr, 2048, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (mem2 != MAP_FAILED && g_gb_ctor != nullptr) {
                    memset(mem2, 0, 2048);
                    g_gb_ctor(mem2, cp, 0, (uint32_t)w, (uint32_t)h,
                              FMT_NV21, USAGE_SW_RW, 1u, (uint32_t)anwb->stride);
                    android_ycbcr_t yc2;
                    memset(&yc2, 0, sizeof(yc2));
                    int r2 = g_gb_lock_yuv ? g_gb_lock_yuv(mem2, USAGE_SW_RW, &yc2) : -1;
                    LOGI("伪装实验: lockYCbCr 返回 %d, y=%p cb=%p cr=%p ystride=%zu cstride=%zu step=%zu",
                         r2, yc2.y, yc2.cb, yc2.cr, yc2.ystride, yc2.cstride, yc2.chroma_step);
                    if (r2 == 0 && yc2.y != nullptr && g_gb_unlock) {
                        g_gb_unlock(mem2);
                    }
                    LOGI("伪装实验: 结论 = %s", (r2 == 0 && yc2.y) ? "改 format 后能锁 ✅" : "仍然锁不住 ❌");
                }
            }
        }
    }

    if (anwb->handle == nullptr) {
        static std::atomic<int> d3{0};
        if (d3.fetch_add(1) < 3) LOGE("handle 为空，跳过（fmt=0x%x %dx%d）", fmt, w, h);
        return anwb;
    }

    // 自己构造 GraphicBuffer 包装（HandleWrapMethod::WRAP_HANDLE = 0，不接管所有权）
    // 用 mmap 分配而不是静态数组：实测静态数组落在库的 rw 段末尾，
    // GraphicBuffer 默认构造写到偏移 +0xC0 之外时越界，报 SEGV_MAPERR。
    static uint8_t* gbStorage = nullptr;
    if (gbStorage == nullptr) {
        void* m = mmap(nullptr, 8192, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return anwb;
        memset(m, 0, 8192);
        gbStorage = (uint8_t*)m;
    }
    g_gb_ctor(gbStorage, anwb->handle, 0,
              (uint32_t)w, (uint32_t)h, fmt,
              USAGE_SW_RW, 1u, (uint32_t)anwb->stride);

    android_ycbcr_t yc;
    memset(&yc, 0, sizeof(yc));
    if (g_gb_lock_yuv(gbStorage, USAGE_SW_RW, &yc) != 0 || yc.y == nullptr) {
        if (should_log("lockfail")) LOGE("lockYCbCr 失败 fmt=0x%x %dx%d，尝试普通 lock", fmt, w, h);

        // 私有格式下 lockYCbCr 拿不到 YUV 平面，退化为拿裸指针按 NV21 写
        void* vaddr = nullptr;
        int bpp = 0, bps = 0;
        if (g_gb_lock != nullptr && g_gb_lock(gbStorage, USAGE_SW_RW, &vaddr, &bpp, &bps) == 0
            && vaddr != nullptr) {
            int stride = bps > 0 ? bps : anwb->stride;
            if (stride <= 0 || stride > 8192) stride = w;
            uint8_t* base = (uint8_t*)vaddr;
            for (int r = 0; r < h; ++r) {
                memset(base + (size_t)r * stride, 150, (size_t)w);
            }
            uint8_t* uv = base + (size_t)stride * h;
            const size_t uvLen = (size_t)stride * (h / 2);
            for (size_t i = 0; i + 1 < uvLen; i += 2) {
                uv[i] = 21;      // V
                uv[i + 1] = 44;  // U
            }
            if (should_log("lockplain")) {
                LOGI("普通 lock 成功 fmt=0x%x %dx%d stride=%d bpp=%d bps=%d",
                     fmt, w, h, stride, bpp, bps);
            }
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1) < 1) LOGI("已用普通 lock 替换首帧 fmt=0x%x", fmt);
            g_gb_unlock(gbStorage);
            g_gb_dtor(gbStorage);
            return anwb;
        }
        if (should_log("lockboth")) LOGE("普通 lock 也失败 fmt=0x%x", fmt);

        // 探测：native_handle 里带 dma-buf fd，gralloc 的 lock 是策略拒绝，
        // 但直接 mmap 该 fd 可能绕过。只读映射，不写入。
        if (anwb->handle != nullptr) {
            const native_handle_local* hh = (const native_handle_local*)anwb->handle;
            if (hh->numFds > 0) {
                int fd = hh->data[0];
                size_t sz = (size_t)anwb->stride * (size_t)h * 3 / 2;
                if (sz < 4096) sz = 4096;
                void* m = mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    if (should_log("mmapok")) {
                        const uint8_t* b = (const uint8_t*)m;
                        LOGI("mmap dma-buf 成功 fd=%d size=%zu 前16字节: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                             fd, sz, b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],
                             b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
                    }
                    munmap(m, sz);
                } else if (should_log("mmapfail")) {
                    LOGE("mmap dma-buf 失败 fd=%d errno=%d", fd, errno);
                }
            } else if (should_log("nofd")) {
                LOGE("native_handle 里没有 fd（numFds=%d）", hh->numFds);
            }
        }

        g_gb_dtor(gbStorage);
        ANWB* repl = make_replacement_buffer(w, h);
        if (repl != nullptr) {
            // 填我们自己这块（普通 YUV，可锁）
            void* vaddr = nullptr; int bpp = 0, bps = 0;
            if (g_gb_lock != nullptr && g_gb_lock(repl, USAGE_SW_RW, &vaddr, &bpp, &bps) == 0 && vaddr) {
                int stride = bps > 0 ? bps : w;
                uint8_t* base = (uint8_t*)vaddr;
                for (int r = 0; r < h; ++r) memset(base + (size_t)r * stride, 150, (size_t)w);
                uint8_t* uv = base + (size_t)stride * h;
                size_t uvLen = (size_t)stride * (h / 2);
                for (size_t i = 0; i + 1 < uvLen; i += 2) { uv[i] = 21; uv[i+1] = 44; }
                g_gb_unlock(repl);
                if (should_log("replfill")) LOGI("替代缓冲区已填充 %dx%d stride=%d", w, h, stride);
            } else if (should_log("repllock")) {
                LOGE("替代缓冲区也锁不住 bpp=%d bps=%d", bpp, bps);
            }
            return repl;
        }
        return anwb;
    }

    {
        static std::atomic<uintptr_t> seen[16];
        static std::atomic<int> seenCount{0};
        uintptr_t b = (uintptr_t)anwb;
        bool found = false;
        for (int i = 0; i < 16; ++i) {
            if (seen[i].load() == b) { found = true; break; }
            if (seen[i].load() == 0) { seen[i].store(b); seenCount.fetch_add(1); found = true; break; }
        }
        static std::atomic<bool> reported{false};
        if (found && !reported.load() && seenCount.load() >= 2) {
            reported.store(true);
            LOGI("检测到多个 buffer（共 %d 个），说明队列中有多块在轮转", seenCount.load());
        }
    }

    // 私有格式 0x1000 的缓冲区布局不明，做一次性详细诊断
    if (fmt == FMT_PRIVATE_1000) {
        static std::atomic<int> dumped{0};
        if (dumped.fetch_add(1) < 2) {
            const native_handle_local* h = (const native_handle_local*)anwb->handle;
            LOGI("0x1000 dump: handle=%p ver=%d numFds=%d numInts=%d",
                 h, h ? h->version : -1, h ? h->numFds : -1, h ? h->numInts : -1);
            if (h && h->numInts >= 8) {
                LOGI("0x1000 ints[0..7]=%d %d %d %d %d %d %d %d",
                     h->data[0], h->data[1], h->data[2], h->data[3],
                     h->data[4], h->data[5], h->data[6], h->data[7]);
            }
            LOGI("0x1000 lock: y=%p cb=%p cr=%p ystride=%zu cstride=%zu chroma_step=%zu",
                 yc.y, yc.cb, yc.cr, yc.ystride, yc.cstride, yc.chroma_step);
            LOGI("0x1000 anwb: w=%d h=%d stride=%d fmt=0x%x usage=0x%llx",
                 anwb->width, anwb->height, anwb->stride, anwb->format,
                 (unsigned long long)anwb->usage);
        }
    }

    const uint64_t seq = g_frameSeq.fetch_add(1);
    uint8_t* yp = (uint8_t*)yc.y;

    // 优先用手机侧拉流器写下的真实画面；拿不到才回退纯色（避免黑屏）
    bool blitted = blit_shared_frame(yp, yc.ystride,
                                     (uint8_t*)yc.cb, (uint8_t*)yc.cr,
                                     yc.cstride, yc.chroma_step, w, h);

    if (!blitted) {
        const uint8_t yVal = 150;  // 鲜艳绿：一眼能看出「链路没通」
        for (int r = 0; r < h; ++r) {
            memset(yp + (size_t)r * yc.ystride, yVal, (size_t)w);
        }
    }

    // 色度置中性（共享帧成功时已被覆盖）
    if (!blitted && yc.cb && yc.cr) {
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

    // 回读校验：确认写入确实落到这块 buffer 的 CPU 映射里
    {
        static std::atomic<int> checked{0};
        if (checked.fetch_add(1) < 5) {
            LOGI("写入校验: y[0]=%u y[1]=%u cb[0]=%u | buffer=%p",
                 (unsigned)yp[0], (unsigned)yp[1],
                 yc.cb ? (unsigned)((uint8_t*)yc.cb)[0] : 0u, anwb);
        }
    }

    g_gb_unlock(gbStorage);
    g_gb_dtor(gbStorage);

    if (seq == 0) {
        LOGI("首帧已替换: %dx%d stride=%d fmt=0x%x ystride=%zu cstride=%zu chroma_step=%zu",
             w, h, anwb->stride, fmt, yc.ystride, yc.cstride, yc.chroma_step);
    } else if (seq % 60 == 0) {
        LOGI("已替换第 %llu 帧 %dx%d fmt=0x%x", (unsigned long long)seq, w, h, fmt);
    }
    return anwb;
}

// ---------------------------------------------------------------- hook 体
void hookOut(void* thiz, void* window, ANWB* anwb, int fenceFd, void* vec) {
    static std::atomic<uint64_t> calls{0};
    uint64_t n = calls.fetch_add(1);
    if (n < 3) LOGI("hookOut 被调用第 %llu 次 anwb=%p", (unsigned long long)n + 1, anwb);
    ANWB* use = anwb;
    if (enabled() && !g_inHook.exchange(true)) {
        use = paint(anwb, window);
        g_inHook.store(false);
    }
    if (g_orig_out) g_orig_out(thiz, window, use, fenceFd, vec);
}

void hookShared(void* thiz, void* window, ANWB* anwb, int fenceFd, void* vec) {
    static std::atomic<uint64_t> calls{0};
    uint64_t n = calls.fetch_add(1);
    if (n < 3) LOGI("hookShared 被调用第 %llu 次 anwb=%p", (unsigned long long)n + 1, anwb);
    ANWB* use = anwb;
    if (enabled() && !g_inHook.exchange(true)) {
        use = paint(anwb, window);
        g_inHook.store(false);
    }
    if (g_orig_shared) g_orig_shared(thiz, window, use, fenceFd, vec);
}

/** 单个钩子开关：persist.vcam.hook.<name>=0 可关闭（默认开）。 */
static bool hook_enabled(const char* name) {
    char key[64];
    snprintf(key, sizeof(key), "persist.vcam.hook.%s", name);
    char v[PROP_VALUE_MAX] = {0};
    if (__system_property_get(key, v) > 0) return v[0] != '0';
    return true;
}

/** persist.vcam.verbose=1 时打印每次调用的细节日志（排查用）。 */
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

static bool noafbc_enabled() {
    char v[PROP_VALUE_MAX] = {0};
    return __system_property_get("persist.vcam.noafbc", v) > 0 && v[0] == '1';
}

static bool hwrender_enabled() {
    char v[PROP_VALUE_MAX] = {0};
    if (__system_property_get("persist.vcam.hwrender", v) > 0) return v[0] != '0';
    return false;  // 默认关闭：实测会影响部分 App 的流配置协商
}

int32_t hookUsageOut(void* thiz, uint64_t* usage) {
    int32_t r = g_orig_usage_out ? g_orig_usage_out(thiz, usage) : -1;
    if (r == 0 && usage != nullptr && hwrender_enabled()) {
        *usage |= HW_RENDER_BIT;
        if (should_log("hwrender")) LOGI("stream usage 已加 HW_RENDER: 0x%llx", (unsigned long long)*usage);
    }
    if (r == 0 && usage != nullptr && noafbc_enabled()) {
        *usage |= NO_AFBC_BIT;
        if (should_log("usageout")) LOGI("stream usage 已加 no-AFBC 位: 0x%llx", (unsigned long long)*usage);
    }
    return r;
}
int32_t hookUsageShared(void* thiz, uint64_t* usage) {
    int32_t r = g_orig_usage_shared ? g_orig_usage_shared(thiz, usage) : -1;
    if (r == 0 && usage != nullptr && hwrender_enabled()) {
        *usage |= HW_RENDER_BIT;
        if (should_log("hwrender2")) LOGI("shared usage 已加 HW_RENDER: 0x%llx", (unsigned long long)*usage);
    }
    if (r == 0 && usage != nullptr && noafbc_enabled()) {
        *usage |= NO_AFBC_BIT;
        if (should_log("usageshared")) LOGI("shared stream usage 已加 no-AFBC 位: 0x%llx", (unsigned long long)*usage);
    }
    return r;
}

void hookPreview(void* thiz, int64_t ts, int64_t frameNumber, int colorSpace,
                 ANWB* anwb, int fenceFd) {
    static std::atomic<uint64_t> calls{0};
    uint64_t n = calls.fetch_add(1);
    if (n < 3) LOGI("hookPreview 被调用第 %llu 次 anwb=%p", (unsigned long long)n + 1, anwb);
    ANWB* use = anwb;
    if (enabled() && !g_inHook.exchange(true)) {
        use = paint(anwb, thiz);
        g_inHook.store(false);
    }
    if (g_orig_preview) g_orig_preview(thiz, ts, frameNumber, colorSpace, use, fenceFd);
}

// 【第 1 层】HAL 回调 —— 所有相机帧进入 cameraserver 的唯一入口。
//
// 安全原则（吃过的亏）：
//   在这么底层的位置，结构体布局未确认前**绝不解除引用任何推断指针**。
//   上一次正是猜错了 output_buffers 的偏移，解引用了垃圾地址，
//   导致 cameraserver 段错误 → 全部相机 App 闪退、黑屏。
//
// 当前行为：
//   默认只计数并原样转发（零风险）；
//   仅当 persist.vcam.halprobe=1 时才打印 result 指向的原始内存字，
//   且同样不做任何解引用。
// ---------------------------------------------------------------------
// 回调层写像素
//
// 结构体布局由反汇编 libcameraservice.so 的 camera3::processCaptureResult
// 确认（真身 0x377340）：
//   ldr  w4, [x20]        → frame_number       @ 0x00
//   ldr  x8, [x20, #8]    → metadata 指针      @ 0x08
//   ldr  w5, [x20, #0x28] → partial_result     @ 0x28
// 与 AOSP 的 camera3_capture_result_t 完全一致。
// ---------------------------------------------------------------------
struct CallbackStreamBuffer {
    void*    stream;         // 0x00
    void*    buffer;         // 0x08  buffer_handle_t* 或 buffer_handle_t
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

// Android 的堆指针可能带 TBI（Top-Byte Ignore）标记：高字节是 tag，
// 真实地址要剥掉。实测 output_buffers = 0xb4000078e1b56520，
// 而 maps 最高只到 0x7ff141c000 —— 不剥就永远判定「不可读」。
// 剥离后 0x78e1b56520 正好落在 [78e1a00000-78e1c00000] rw-p。
static inline const void* untag_ptr(const void* p) {
    return (const void*)((uintptr_t)p & 0x00FFFFFFFFFFFFFFULL);
}

typedef int (*fn_sync_wait)(int, int);
static fn_sync_wait g_sync_wait = nullptr;

/** 判断 p 是否像一个 native_handle（version==12）。 */
static bool looks_like_handle(const void* p) {
    if (p == nullptr || !range_is_readable(p, sizeof(native_handle_local))) return false;
    const native_handle_local* h = (const native_handle_local*)p;
    return h->version == (int)sizeof(native_handle_local) &&
           h->numFds >= 0 && h->numFds <= 8 &&
           h->numInts >= 0 && h->numInts <= 128;
}

/** 从 handle 私有数据里取宽度/高度/格式（MTK 布局：ints[1..3]）。 */
static bool handle_dims(const native_handle_local* h, int* w, int* hgt, int* fmt, int* stride) {
    if (h == nullptr || h->numInts < 6) return false;
    const int* ints = (const int*)(h->data + h->numFds);
    *w = ints[1];
    *hgt = ints[2];
    *fmt = ints[3];
    *stride = ints[4];     // MTK 布局：ints[4] = stride
    return *w > 0 && *w < 16384 && *hgt > 0 && *hgt < 16384 &&
           *stride >= *w && *stride < 32768;
}

static void paint_one_buffer_at_callback(const void* handlePtr, const CallbackStreamBuffer& sb) {
    // 先等 HAL 写完（acquire fence）
    if (sb.acquireFence >= 0 && g_sync_wait != nullptr) {
        g_sync_wait(sb.acquireFence, 300);
    }
    int w = 0, hgt = 0, fmt = 0, stride = 0;
    const native_handle_local* h = (const native_handle_local*)handlePtr;
    bool dimsOk = handle_dims(h, &w, &hgt, &fmt, &stride);
    if (!dimsOk) {
        if (verbose_enabled()) {
            static std::atomic<int> dbg{0};
            if (dbg.fetch_add(1) < 5) {
                LOGE("回调写像素: 尺寸解析失败 numFds=%d numInts=%d",
                     h ? h->numFds : -1, h ? h->numInts : -1);
                if (h && h->numInts >= 8) {
                    const int* ints = (const int*)(h->data + h->numFds);
                    LOGI("回调写像素: ints[0..7]=%d %d %d %d %d %d %d %d",
                         ints[0], ints[1], ints[2], ints[3], ints[4], ints[5], ints[6], ints[7]);
                }
            }
        }
        return;
    }

    // 排除 0x1000：ARM gralloc 格式表里没有该格式，lock 必然 ENOSYS。
    // 不做任何尝试，直接跳过（不影响其他流）。
    if (fmt == FMT_PRIVATE_1000) {
        if (should_log("cb1000")) LOGI("回调层跳过 0x1000（gralloc 无 CPU 实现）");
        return;
    }
    if (fmt != FMT_YUV420_888 && fmt != FMT_NV21 && fmt != FMT_YV12_FOURCC) {
        if (should_log("cbother")) LOGI("回调层跳过 fmt=0x%x %dx%d", fmt, w, hgt);
        return;
    }

    // 借用现有 paint()：构造一个临时 ANWB（只在栈上，不涉及对象布局）
    ANWB fake;
    memset(&fake, 0, sizeof(fake));
    fake.width  = w;
    fake.height = hgt;
    fake.stride = stride;
    fake.format = fmt;
    fake.handle = handlePtr;
    fake.usage  = USAGE_SW_RW;

    paint(&fake, nullptr);

    static std::atomic<uint32_t> cnt{0};
    uint32_t n = cnt.fetch_add(1) + 1;
    if (n % 120 == 0) LOGI("回调层已处理第 %u 帧 %dx%d fmt=0x%x", n, w, hgt, fmt);
}

void hookHAL(void* states, const void* result) {
    static std::atomic<uint64_t> calls{0};
    uint64_t n = calls.fetch_add(1) + 1;

    // 计数日志：默认每 500 次一条（活着即可）；verbose 时每次调用都打
    if (verbose_enabled()) {
        LOGI("HAL 回调#%llu: states=%p result=%p",
             (unsigned long long)n, states, result);
    } else if (n % 500 == 0) {
        LOGI("HAL 回调计数: %llu", (unsigned long long)n);
    }

    // 原始字探测：只读 result 自身指向的内存，绝不跟随其中的任何指针
    char probe[PROP_VALUE_MAX] = {0};
    if (result != nullptr && __system_property_get("persist.vcam.halprobe", probe) > 0
        && probe[0] == '1' && n <= 20) {
        // 先校验这 64 字节是否完整映射；不满足就退到只读 2 个字
        size_t want = range_is_readable(result, 64) ? 16 : 2;
        const uint32_t* r = (const uint32_t*)result;
        if (want == 16) {
            LOGI("HAL 64B 已映射，raw[0..15]: %08x %08x %08x %08x %08x %08x %08x %08x",
                 r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
            LOGI("HAL raw[8..15]: %08x %08x %08x %08x %08x %08x %08x %08x",
                 r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
        } else {
            LOGI("HAL 仅前 8B 安全，raw[0..1]: %08x %08x", r[0], r[1]);
        }
    }

    // ---- 回调层写像素 ----
    //
    // 默认关闭：实测开启后每帧在回调线程上做「读共享文件 + 缩放 2340x1080」，
    // 会拖慢相机管线，导致 CameraX 的 ImageAnalysis 用例超时被丢弃
    // （微信扫码正是 CameraX Preview + ImageAnalysis，分析流 0x23 就消失了）。
    // 流层 hook 已经覆盖同一批 buffer，这里不再重复劳动。
    static const bool cbPaint = []() {
        char b[PROP_VALUE_MAX] = {0};
        return __system_property_get("persist.vcam.cbpaint", b) > 0 && b[0] == '1';
    }();
    if (!cbPaint) {
        if (g_orig_hal) g_orig_hal(states, result);
        return;
    }

    //
    // 注意：cameraservice 传进来的指针是 TBI 标记指针（高字节是 tag），
    // 必须先剥掉才能判断映射、才能解引用。
    if (enabled() && result != nullptr && range_is_readable(result, sizeof(CallbackCaptureResult))) {
        const CallbackCaptureResult* r = (const CallbackCaptureResult*)result;
        const uint32_t cnt = r->numOutputBuffers;
        const CallbackStreamBuffer* bufs =
            (const CallbackStreamBuffer*)untag_ptr(r->outputBuffers);
        if (verbose_enabled() && n <= 3) {
            LOGI("回调遍历#%llu: cnt=%u bufs=%p 可读=%d",
                 (unsigned long long)n, cnt, bufs,
                 (bufs && range_is_readable(bufs, cnt ? cnt * sizeof(CallbackStreamBuffer) : 1)) ? 1 : 0);
        }
        if (cnt > 0 && cnt <= 8 && bufs != nullptr &&
            range_is_readable(bufs, cnt * sizeof(CallbackStreamBuffer))) {

            for (uint32_t i = 0; i < cnt; i++) {
                const CallbackStreamBuffer& sb = bufs[i];
                const void* hk = untag_ptr(sb.buffer);
                // buffer 可能是 handle 本身，也可能是指向 handle 的指针
                if (!looks_like_handle(hk) && hk != nullptr &&
                    range_is_readable(hk, sizeof(void*))) {
                    hk = untag_ptr(*(const void* const*)hk);
                }

                if (looks_like_handle(hk)) {
                    paint_one_buffer_at_callback(hk, sb);
                }
            }
        }
    }

    if (g_orig_hal) g_orig_hal(states, result);
}

// =====================================================================
// 厂商 HAL 模式：注入到 camerahalserver（MTK 相机 HAL 进程）时使用。
//
// 这一步只做**纯计数**——不读任何内存、不碰任何指针，
// 因此不存在崩溃风险。目的只有一个：确认 MTK 的预览管线是否
// 以帧率在 CPU 侧被调用。
//
// 如果这些函数按 30fps 被调用 → 说明 CPU 参与每帧处理，往下做有意义；
// 如果几乎不调用 → 像素由 ISP 硬件直写 gralloc，讲下做没意义，
// 必须回到「私有格式怎么写」这个问题上。
// =====================================================================
void* sym(void* handle, const char* name);   // 前置声明，定义在初始化段

typedef void (*fn_uint)(void*, unsigned int);

static InlineHook g_fcHook, g_tpiHook, g_eisHook;
static std::atomic<uint64_t> g_fcCount{0}, g_tpiCount{0}, g_eisCount{0};

void hookFC(void* thiz, unsigned int v) {
    uint64_t n = g_fcCount.fetch_add(1) + 1;
    if (n % 60 == 1) LOGI("HAL计数 FrameControl::notify = %llu", (unsigned long long)n);
    if (g_fcHook.ok) ((fn_uint)g_fcHook.trampoline)(thiz, v);
}
void hookTPI(void* thiz, unsigned int v) {
    uint64_t n = g_tpiCount.fetch_add(1) + 1;
    if (n % 60 == 1) LOGI("HAL计数 TPI_AsyncNode::processEnque = %llu", (unsigned long long)n);
    if (g_tpiHook.ok) ((fn_uint)g_tpiHook.trampoline)(thiz, v);
}
void hookEIS(void* thiz, unsigned int v) {
    uint64_t n = g_eisCount.fetch_add(1) + 1;
    if (n % 60 == 1) LOGI("HAL计数 EISNode::processEnque = %llu", (unsigned long long)n);
    if (g_eisHook.ok) ((fn_uint)g_eisHook.trampoline)(thiz, v);
}

static void try_hal_mode() {
    LOGI("检测到 HAL 进程，进入计数模式（不使用任何相机帧数据）");
    void* h = dlopen("libmtkcam.featurepipe.streaming.so", RTLD_NOW);
    if (h == nullptr) {
        LOGE("dlopen MTK streaming 失败: %s", dlerror());
        return;
    }
    struct { const char* sym; InlineHook* hook; void* replace; const char* tag; } t[] = {
        {"_ZN5NSCam12NSCamFeature13NSFeaturePipe12FrameControl6notifyEj",
         &g_fcHook,  (void*)hookFC,  "FrameControl::notify"},
        {"_ZN5NSCam12NSCamFeature13NSFeaturePipe13TPI_AsyncNode12processEnqueEj",
         &g_tpiHook, (void*)hookTPI, "TPI_AsyncNode::processEnque"},
        {"_ZN5NSCam12NSCamFeature13NSFeaturePipe7EISNode12processEnqueEj",
         &g_eisHook, (void*)hookEIS, "EISNode::processEnque"},
    };
    for (auto& e : t) {
        void* p = sym(h, e.sym);
        if (p == nullptr) continue;
        e.hook->target = p;
        e.hook->replace = e.replace;
        install_hook(*e.hook, e.tag);
    }
    LOGI("HAL 计数钩子安装完毕");
}

int32_t hookSurfaceQuery(const void* thiz, int what, int* value) {
    int32_t r = g_orig_query ? g_orig_query(thiz, what, value) : -1;
    if (r == 0 && what == NATIVE_WINDOW_FORMAT && value != nullptr &&
        *value == FMT_PRIVATE_1000) {
        *value = FMT_NV21;
        if (should_log("surfq")) LOGI("Surface::query(FORMAT): 0x1000 -> 0x11");
    }
    return r;
}

// ---------------------------------------------------------------- 初始化
void* sym(void* handle, const char* name) {
    void* p = handle ? dlsym(handle, name) : nullptr;
    if (p == nullptr) {
        LOGE("符号未找到: %s", name);
    }
    return p;
}

__attribute__((constructor)) void vcamInit() {
    LOGI("libvcam 已加载 pid=%d", getpid());

    // 按进程名分流：注入到厂商 HAL 时走计数模式
    {
        char comm[64] = {0};
        FILE* cf = fopen("/proc/self/comm", "r");
        if (cf != nullptr) {
            if (fgets(comm, sizeof(comm), cf) != nullptr) {
                comm[strcspn(comm, "\n")] = 0;
            }
            fclose(cf);
        }
        if (strstr(comm, "camerahalserver") != nullptr) {
            try_hal_mode();
            return;
        }
    }

    // 钩子始终安装：是否真正替换画面由 persist.vcam.enable 控制。
    // 早期用过 vcam.hook 作为安装闸门，但非 persist 属性重启即失效，
    // 导致开机时永远走「只加载不 hook」分支，实测踩过。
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
    g_gb_lock     = (fn_gb_lock)sym(hUi, SYM_GB_LOCK);
    g_gb_ctor_alloc = (fn_gb_ctor_alloc)sym(hUi, SYM_GB_CTOR_ALLOC);
    if (!g_gb_ctor || !g_gb_dtor || !g_gb_lock_yuv || !g_gb_unlock) {
        LOGE("GraphicBuffer 相关符号缺失，无法替换");
        return;
    }

    void* pOut = sym(hCam, SYM_OUT);
    if (pOut) {
        g_outHook.target = hook_enabled("out") ? pOut : nullptr;
        g_outHook.replace = (void*)hookOut;
        if (install_hook(g_outHook, "Camera3OutputStream")) {
            g_orig_out = (fn_queue)g_outHook.trampoline;
        }
    }

    void* pShared = sym(hCam, SYM_SHARED);
    if (pShared) {
        g_sharedHook.target = hook_enabled("shared") ? pShared : nullptr;
        g_sharedHook.replace = (void*)hookShared;
        if (install_hook(g_sharedHook, "Camera3SharedOutputStream")) {
            g_orig_shared = (fn_queue)g_sharedHook.trampoline;
        }
    }

    void* pPreview = sym(hCam, SYM_PREVIEW);
    if (pPreview) {
        g_previewHook.target = hook_enabled("preview") ? pPreview : nullptr;
        g_previewHook.replace = (void*)hookPreview;
        if (install_hook(g_previewHook, "PreviewFrameSpacer")) {
            g_orig_preview = (fn_preview)g_previewHook.trampoline;
        }
    }

    void* pHal = sym(hCam, SYM_HAL);
    if (pHal != nullptr) {
        void* real = follow_thunk(pHal);
        if (real != pHal) LOGI("HAL 符号是跳转桩 %p，真身 %p", pHal, real);
        pHal = real;
    }
    if (pHal) {
        g_halHook.target = pHal;
        g_halHook.replace = (void*)hookHAL;
        if (install_hook(g_halHook, "HAL-processCaptureResult")) {
            g_orig_hal = (fn_hal)g_halHook.trampoline;
        }
    }

    // getEndpointUsage 位于流配置协商的关键路径上。usage 实验已关闭，
    // 这里默认不再安装，避免在协商过程中扰动（实测会影响部分 App 的流组合）。
    char ug[PROP_VALUE_MAX] = {0};
    const bool wantUsage =
        __system_property_get("persist.vcam.usage", ug) > 0 && ug[0] == '1';
    void* pUo = wantUsage ? sym(hCam, SYM_GET_USAGE_OUT) : nullptr;
    if (pUo != nullptr) {
        g_usageOutHook.target = pUo;
        g_usageOutHook.replace = (void*)hookUsageOut;
        if (install_hook(g_usageOutHook, "getEndpointUsage(out)")) {
            g_orig_usage_out = (fn_get_usage)g_usageOutHook.trampoline;
        }
    }
    void* pUs = wantUsage ? sym(hCam, SYM_GET_USAGE_SHARED) : nullptr;
    if (pUs != nullptr) {
        g_usageSharedHook.target = pUs;
        g_usageSharedHook.replace = (void*)hookUsageShared;
        if (install_hook(g_usageSharedHook, "getEndpointUsage(shared)")) {
            g_orig_usage_shared = (fn_get_usage)g_usageSharedHook.trampoline;
        }
    }

    void* hSync = dlopen("libsync.so", RTLD_NOW);
    if (hSync != nullptr) {
        g_sync_wait = (fn_sync_wait)dlsym(hSync, "sync_wait");
    }
    if (g_sync_wait == nullptr) LOGI("sync_wait 未找到，回调层将不等 fence");

    void* hGui = dlopen("libgui.so", RTLD_NOW);
    if (hGui != nullptr) {
        char sq[PROP_VALUE_MAX] = {0};
        const bool wantSurfQuery =
            __system_property_get("persist.vcam.surfquery", sq) > 0 && sq[0] == '1';
        void* pQ = wantSurfQuery ? sym(hGui, SYM_SURFACE_QUERY) : nullptr;
        if (pQ != nullptr) {
            g_queryHook.target = pQ;
            g_queryHook.replace = (void*)hookSurfaceQuery;
            if (install_hook(g_queryHook, "Surface::query")) {
                g_orig_query = (fn_query)g_queryHook.trampoline;
            }
        }
    }

    LOGI("开关: %s", enabled() ? "已启用" : "未启用");
}

}  // namespace
