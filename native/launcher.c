// cameraserver 启动垫片。
//
// 模块把 /system/bin/cameraserver 换成这个可执行文件，原二进制改名为
// /system/bin/cameraserver.bin（由模块 installer 在设备上复制）。
// 本程序只做一件事：设置 LD_PRELOAD 后 exec 原二进制，
// 于是 libvcam.so 的 constructor 会在 cameraserver 里先于主逻辑执行。
//
// 不用 shell 脚本的原因是 SELinux：cameraserver 域执行 shell 容易触发
// domain transition 拒绝；而一个放在 /system/bin 的 ELF 是 system_file，
// 执行路径干净得多。

#include <stdlib.h>
#include <unistd.h>
#include <stdio.h>

#define REAL_BINARY "/system/bin/cameraserver.bin"
#define PRELOAD_LIB "/system/lib64/libvcam.so"

int main(int argc, char **argv) {
    setenv("LD_PRELOAD", PRELOAD_LIB, 1);

    argv[0] = (char *)REAL_BINARY;
    execv(REAL_BINARY, argv);

    // execv 返回说明失败了，尽量留下痕迹
    perror("vcam: execv " REAL_BINARY " failed");
    return 127;
}
