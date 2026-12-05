// VCam 注入器 —— 把 libvcam.so 注入到已运行的 cameraserver 进程。
//
// 为什么用 ptrace 而不是改系统文件：
//   实测已排除三条「声明式」路径：
//     1) 替换 /system/bin/cameraserver → 模块挂载的文件拿不到 cameraserver_exec 标签，
//        init 拒绝启动（无域转换），且挂载点只读无法 chcon
//     2) 覆盖 cameraserver.rc 加 setenv LD_PRELOAD → init 解析 rc 早于模块挂载，配置不生效
//     3) setprop wrap.cameraserver → ro.debuggable=0 时该机制被禁用
//   ptrace 不碰任何系统文件、不依赖启动时序：进程已在运行时才注入。
//
// 已实测前提（2026-12-05）：
//   · root(ksu) 可读 cameraserver 内存（读回 ELF magic 7f 45 4c 46）
//   · root(ksu) 可写 cameraserver 内存（写回相同字节成功，进程存活）
//   · 全程无 AVC 拒绝
//
// 用法：
//   vcam_inject <target_pid> <so_path>
//   vcam_inject -n <process_name> <so_path>

#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <asm/ptrace.h>

#define LOG(fmt, ...) fprintf(stdout, "[vcam_inject] " fmt "\n", ##__VA_ARGS__)
#define ERR(fmt, ...) fprintf(stderr, "[vcam_inject][E] " fmt "\n", ##__VA_ARGS__)

#define MAX_MAPS 32768

struct map_entry {
    uint64_t start;
    uint64_t end;
    uint64_t offset;
    char perms[8];
    char path[256];
};

static struct map_entry g_maps[MAX_MAPS];
static int g_map_count = 0;

// ------------------------------------------------------------------ 工具

static int read_maps(pid_t pid) {
    char fn[64];
    snprintf(fn, sizeof(fn), "/proc/%d/maps", pid);
    FILE *f = fopen(fn, "r");
    if (!f) return -1;

    char line[512];
    g_map_count = 0;
    while (fgets(line, sizeof(line), f) && g_map_count < MAX_MAPS) {
        struct map_entry *m = &g_maps[g_map_count];
        memset(m, 0, sizeof(*m));
        unsigned long long s, e, off;
        char perms[8];
        int n = 0;
        // 格式：start-end perms offset dev inode [path]
        if (sscanf(line, "%llx-%llx %7s %llx %*s %*s %n",
                   &s, &e, perms, &off, &n) < 4) {
            continue;
        }
        m->start = s;
        m->end = e;
        m->offset = off;
        strncpy(m->perms, perms, sizeof(m->perms) - 1);
        const char *p = line + n;
        while (*p == ' ') p++;
        if (*p) {
            size_t len = strlen(p);
            if (len && p[len - 1] == '\n') len--;
            if (len >= sizeof(m->path)) len = sizeof(m->path) - 1;
            memcpy(m->path, p, len);
            m->path[len] = 0;
        }
        g_map_count++;
    }
    fclose(f);
    return 0;
}

/** 找某个库的映射基址（取 offset==0 的第一段）。 */
static uint64_t find_lib_base(pid_t pid, const char *name) {
    if (read_maps(pid) != 0) return 0;
    for (int i = 0; i < g_map_count; i++) {
        if (g_maps[i].offset == 0 && strstr(g_maps[i].path, name)) {
            return g_maps[i].start;
        }
    }
    return 0;
}

static int mem_read(pid_t pid, uint64_t addr, void *buf, size_t len) {
    char fn[64];
    snprintf(fn, sizeof(fn), "/proc/%d/mem", pid);
    int fd = open(fn, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t r = pread(fd, buf, len, (off_t)addr);
    close(fd);
    return r == (ssize_t)len ? 0 : -1;
}

static int mem_write(pid_t pid, uint64_t addr, const void *buf, size_t len) {
    char fn[64];
    snprintf(fn, sizeof(fn), "/proc/%d/mem", pid);
    int fd = open(fn, O_RDWR);
    if (fd < 0) return -1;
    ssize_t r = pwrite(fd, buf, len, (off_t)addr);
    close(fd);
    return r == (ssize_t)len ? 0 : -1;
}

/**
 * 在目标的可执行段里找任意一条 BRK 指令，充当「dlopen 返回后的落点」：
 * 执行到它就触发 SIGTRAP，我们借此接管并恢复现场。
 *
 * BRK #imm16 的编码是 0xD4200000 | (imm16 << 5)，掩码 0xFFE0001F。
 * 注意：实测 bionic 用的是 BRK #1（0xD4200020），不是 #0，
 * 所以必须按掩码匹配，不能硬找 00 00 20 d4。
 */
static uint64_t find_brk_gadget(pid_t pid) {
    if (read_maps(pid) != 0) return 0;
    unsigned char buf[65536];

    for (int i = 0; i < g_map_count; i++) {
        struct map_entry *m = &g_maps[i];
        if (!strstr(m->perms, "x")) continue;
        uint64_t size = m->end - m->start;
        if (size == 0 || size > (64ULL << 20)) continue;

        for (uint64_t off = 0; off < size; off += sizeof(buf)) {
            size_t want = size - off < sizeof(buf) ? size - off : sizeof(buf);
            if (mem_read(pid, m->start + off, buf, want) != 0) break;
            for (size_t k = 0; k + 4 <= want; k += 4) {  // ARM64 指令 4 字节对齐
                uint32_t w;
                memcpy(&w, buf + k, 4);
                if ((w & 0xFFE0001Fu) == 0xD4200000u) {
                    LOG("命中 BRK，编码 0x%08x", w);
                    return m->start + off + k;
                }
            }
        }
    }
    return 0;
}

static pid_t find_pid_by_name(const char *name) {
    FILE *p = popen("ps -A -o PID,NAME", "r");
    if (!p) return -1;
    char line[256];
    pid_t found = -1;
    while (fgets(line, sizeof(line), p)) {
        int pid;
        char nm[128];
        if (sscanf(line, "%d %127s", &pid, nm) == 2) {
            if (strcmp(nm, name) == 0) { found = (pid_t)pid; break; }
        }
    }
    pclose(p);
    return found;
}

// ------------------------------------------------------------------ 主流程

int main(int argc, char **argv) {
    pid_t pid = -1;
    const char *so_path = NULL;

    if (argc == 4 && strcmp(argv[1], "-n") == 0) {
        pid = find_pid_by_name(argv[2]);
        so_path = argv[3];
        if (pid < 0) { ERR("找不到进程: %s", argv[2]); return 2; }
    } else if (argc == 3) {
        pid = (pid_t)atoi(argv[1]);
        so_path = argv[2];
    } else {
        ERR("用法: %s <pid> <so_path> | %s -n <name> <so_path>", argv[0], argv[0]);
        return 2;
    }

    LOG("目标 pid=%d, 待注入 %s", pid, so_path);

    // ---- 1. 定位目标里的 dlopen
    uint64_t dl_base = find_lib_base(pid, "libdl.so");
    if (dl_base == 0) { ERR("目标里找不到 libdl.so"); return 3; }

    Dl_info info;
    if (dladdr((void *)dlopen, &info) == 0 || info.dli_fbase == NULL) {
        ERR("无法解析本进程 dlopen 信息"); return 3;
    }
    uint64_t local_dlopen = (uint64_t)dlopen;
    uint64_t local_base = (uint64_t)info.dli_fbase;
    uint64_t dlopen_off = local_dlopen - local_base;
    uint64_t remote_dlopen = dl_base + dlopen_off;
    LOG("libdl 基址=0x%llx  dlopen 偏移=0x%llx  目标 dlopen=0x%llx",
        (unsigned long long)dl_base, (unsigned long long)dlopen_off,
        (unsigned long long)remote_dlopen);

    // ---- 2. 找 brk 落点
    uint64_t gadget = find_brk_gadget(pid);
    if (gadget == 0) { ERR("找不到 brk 指令作为返回落点"); return 4; }
    LOG("brk 落点 = 0x%llx", (unsigned long long)gadget);

    // ---- 3. 附加
    if (ptrace(PTRACE_ATTACH, pid, NULL, NULL) != 0) {
        ERR("PTRACE_ATTACH 失败: %s", strerror(errno)); return 5;
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        ERR("waitpid 失败: %s", strerror(errno));
        ptrace(PTRACE_DETACH, pid, NULL, NULL);
        return 5;
    }
    LOG("已附加，状态=0x%x", status);

    // ---- 4. 保存寄存器现场
    struct user_pt_regs saved, regs;
    struct iovec iov = { &saved, sizeof(saved) };
    if (ptrace(PTRACE_GETREGSET, pid, (void *)NT_PRSTATUS, &iov) != 0) {
        ERR("PTRACE_GETREGSET 失败: %s", strerror(errno));
        ptrace(PTRACE_DETACH, pid, NULL, NULL);
        return 6;
    }
    memcpy(&regs, &saved, sizeof(saved));

    // ---- 5. 把 .so 路径写进目标的栈区（栈向下增长，留出余量）
    uint64_t str_addr = (saved.sp - 0x1000) & ~0xFULL;
    size_t plen = strlen(so_path) + 1;
    if (mem_write(pid, str_addr, so_path, plen) != 0) {
        ERR("写路径到目标栈失败: %s", strerror(errno));
        ptrace(PTRACE_DETACH, pid, NULL, NULL);
        return 7;
    }
    LOG("路径已写入 0x%llx", (unsigned long long)str_addr);

    // ---- 6. 布置调用：dlopen(path, RTLD_NOW)
    regs.regs[0] = str_addr;        // x0 = path
    regs.regs[1] = 2;               // x1 = RTLD_NOW
    regs.pc = remote_dlopen;        // 跳到 dlopen
    regs.regs[30] = gadget;         // lr = brk 落点，返回时触发 SIGTRAP
    regs.sp = str_addr & ~0xFULL;   // 栈对齐

    iov.iov_base = &regs;
    iov.iov_len = sizeof(regs);
    if (ptrace(PTRACE_SETREGSET, pid, (void *)NT_PRSTATUS, &iov) != 0) {
        ERR("PTRACE_SETREGSET 失败: %s", strerror(errno));
        ptrace(PTRACE_DETACH, pid, NULL, NULL);
        return 8;
    }

    // ---- 7. 放行，等 SIGTRAP
    LOG("调用 dlopen 中...");
    if (ptrace(PTRACE_CONT, pid, NULL, NULL) != 0) {
        ERR("PTRACE_CONT 失败: %s", strerror(errno));
        ptrace(PTRACE_DETACH, pid, NULL, NULL);
        return 9;
    }

    int got_trap = 0;
    for (int i = 0; i < 200; i++) {   // 最多等 20 秒
        if (waitpid(pid, &status, 0) < 0) break;
        if (WIFSTOPPED(status)) {
            int sig = WSTOPSIG(status);
            if (sig == SIGTRAP || sig == SIGILL) {
                // 确认 pc 落在 gadget 上
                struct user_pt_regs now;
                struct iovec iv2 = { &now, sizeof(now) };
                if (ptrace(PTRACE_GETREGSET, pid, (void *)NT_PRSTATUS, &iv2) == 0) {
                    LOG("停在 pc=0x%llx, 返回值 x0=0x%llx",
                        (unsigned long long)now.pc, (unsigned long long)now.regs[0]);
                    if (now.regs[0] != 0) {
                        LOG("dlopen 成功，句柄=0x%llx", (unsigned long long)now.regs[0]);
                        got_trap = 1;
                    } else {
                        ERR("dlopen 返回空句柄，加载失败");
                        got_trap = 1;
                    }
                }
                break;
            }
            // 其他信号原样放回
            ptrace(PTRACE_CONT, pid, NULL, (void *)(long)sig);
        }
    }

    // ---- 8. 恢复现场并分离
    iov.iov_base = &saved;
    iov.iov_len = sizeof(saved);
    if (ptrace(PTRACE_SETREGSET, pid, (void *)NT_PRSTATUS, &iov) != 0) {
        ERR("恢复寄存器失败: %s", strerror(errno));
    }
    if (ptrace(PTRACE_DETACH, pid, NULL, NULL) != 0) {
        ERR("PTRACE_DETACH 失败: %s", strerror(errno));
        return 10;
    }

    if (!got_trap) { ERR("未等到注入完成的信号"); return 11; }
    LOG("注入完成，目标已恢复运行");
    return 0;
}
