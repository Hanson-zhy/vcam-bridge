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
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <atomic>

#include "third_party/And64InlineHook.hpp"

#define LOG_TAG "VCamNative"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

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
constexpr const char* SYM_GB_FROM     = "_ZN7android13GraphicBuffer4fromEP19ANativeWindowBuffer";
constexpr const char* SYM_GB_LOCK_YUV = "_ZN7android13GraphicBuffer9lockYCbCrEjP13android_ycbcr";
constexpr const char* SYM_GB_UNLOCK   = "_ZN7android13GraphicBuffer6unlockEv";

// HAL_PIXEL_FORMAT_YCbCr_420_888 / NV21
constexpr int FMT_YUV420_888 = 0x23;
constexpr int FMT_NV21       = 0x11;

// GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN
constexpr uint32_t USAGE_SW_RW = 0x3 | 0x30;

// ---------------------------------------------------------------- 函数指针
typedef void* (*fn_gb_from)(ANWB*);
typedef int   (*fn_gb_lock_yuv)(void*, uint32_t, android_ycbcr_t*);
typedef int   (*fn_gb_unlock)(void*);
typedef void  (*fn_queue)(void*, void*, ANWB*, int, void*);

fn_gb_from     g_gb_from      = nullptr;
fn_gb_lock_yuv g_gb_lock_yuv  = nullptr;
fn_gb_unlock   g_gb_unlock    = nullptr;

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
    int n = __system_property_get("vcam.paint", v);
    if (n > 0) return v[0] != '0';
    return true;  // 默认开启
}

/** 把一帧刷成固定灰度。Y=64，色度=128（中性灰）。 */
void paint(ANWB* anwb) {
    if (anwb == nullptr) return;
    int w = anwb->width;
    int h = anwb->height;
    int fmt = anwb->format;

    // 合理性检查：布局若对不上，这里会先挡下，避免写坏内存
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || anwb->stride <= 0) {
        static std::atomic<int> warned{0};
        if (warned++ < 3) {
            LOGE("buffer 字段不合理，疑似结构偏移不符: w=%d h=%d stride=%d fmt=%d",
                 w, h, anwb->stride, fmt);
        }
        return;
    }
    if (fmt != FMT_YUV420_888 && fmt != FMT_NV21) {
        static std::atomic<int> warned{0};
        if (warned++ < 5) LOGI("跳过非 YUV 帧: fmt=0x%x %dx%d stride=%d", fmt, w, h, anwb->stride);
        return;
    }

    void* gb = g_gb_from(anwb);
    if (gb == nullptr) return;

    android_ycbcr_t yc;
    memset(&yc, 0, sizeof(yc));
    if (g_gb_lock_yuv(gb, USAGE_SW_RW, &yc) != 0 || yc.y == nullptr) {
        static std::atomic<int> warned{0};
        if (warned++ < 3) LOGE("lockYCbCr 失败 fmt=0x%x", fmt);
        return;
    }

    const uint64_t seq = g_frameSeq.fetch_add(1);
    const uint8_t yVal = 64;   // 固定灰度，便于用指纹确认

    uint8_t* yp = (uint8_t*)yc.y;
    for (int r = 0; r < h; ++r) {
        memset(yp + (size_t)r * yc.ystride, yVal, (size_t)w);
    }

    // 色度置中性
    if (yc.cb && yc.cr) {
        const int cw = (w + 1) / 2;
        const int ch = (h + 1) / 2;
        uint8_t* cbp = (uint8_t*)yc.cb;
        uint8_t* crp = (uint8_t*)yc.cr;
        for (int r = 0; r < ch; ++r) {
            for (int c = 0; c < cw; ++c) {
                cbp[(size_t)r * yc.cstride + (size_t)c * yc.chroma_step] = 128;
                crp[(size_t)r * yc.cstride + (size_t)c * yc.chroma_step] = 128;
            }
        }
    }

    g_gb_unlock(gb);

    if (seq == 0) {
        LOGI("首帧已替换: %dx%d stride=%d fmt=0x%x ystride=%zu cstride=%zu chroma_step=%zu",
             w, h, anwb->stride, fmt, yc.ystride, yc.cstride, yc.chroma_step);
    } else if (seq % 60 == 0) {
        LOGI("已替换第 %llu 帧 %dx%d fmt=0x%x", (unsigned long long)seq, w, h, fmt);
    }
}

// ---------------------------------------------------------------- hook 体
void hookOut(void* thiz, void* window, ANWB* anwb, int fenceFd, void* vec) {
    if (enabled() && !g_inHook.exchange(true)) {
        paint(anwb);
        g_inHook.store(false);
    }
    if (g_orig_out) g_orig_out(thiz, window, anwb, fenceFd, vec);
}

void hookShared(void* thiz, void* window, ANWB* anwb, int fenceFd, void* vec) {
    if (enabled() && !g_inHook.exchange(true)) {
        paint(anwb);
        g_inHook.store(false);
    }
    if (g_orig_shared) g_orig_shared(thiz, window, anwb, fenceFd, vec);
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

    // 安全闸：默认只加载、不 hook。
    // 第一次实验只验证 LD_PRELOAD 能否生效（cameraserver 带 capabilities，
    // exec 时可能置 AT_SECURE=1，导致动态链接器直接忽略 LD_PRELOAD）。
    // 确认这条日志出现后，再 setprop vcam.hook 1 打开真正的替换。
    char hk[PROP_VALUE_MAX] = {0};
    if (__system_property_get("vcam.hook", hk) == 0 || hk[0] != '1') {
        LOGI("vcam.hook 未开启，本次只做加载验证，不安装 hook");
        return;
    }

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

    g_gb_from     = (fn_gb_from)sym(hUi, SYM_GB_FROM);
    g_gb_lock_yuv = (fn_gb_lock_yuv)sym(hUi, SYM_GB_LOCK_YUV);
    g_gb_unlock   = (fn_gb_unlock)sym(hUi, SYM_GB_UNLOCK);
    if (!g_gb_from || !g_gb_lock_yuv || !g_gb_unlock) {
        LOGE("GraphicBuffer 相关符号缺失，无法替换");
        return;
    }

    void* pOut = sym(hCam, SYM_OUT);
    if (pOut) {
        A64HookFunction(pOut, (void*)hookOut, (void**)&g_orig_out);
        LOGI("已 hook Camera3OutputStream::queueBufferToConsumer @ %p", pOut);
    }

    void* pShared = sym(hCam, SYM_SHARED);
    if (pShared) {
        A64HookFunction(pShared, (void*)hookShared, (void**)&g_orig_shared);
        LOGI("已 hook Camera3SharedOutputStream::queueBufferToConsumer @ %p", pShared);
    }

    LOGI("开关: %s", enabled() ? "已启用" : "未启用（创建 /data/local/tmp/vcam.enable 生效）");
}

}  // namespace
