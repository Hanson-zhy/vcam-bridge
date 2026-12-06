# 清理版（已验证可用）—— 2026-12-06 18:16

## 与 research-version 的区别

| | research-version | clean-verified（本版） |
|---|---|---|
| 行数 | 1665 | 682 |
| 库大小 | 511KB | 95KB |
| 钩子数 | 6+ | **3**（三个流输出） |
| 实验代码 | 全部保留 | 全部删除 |

## 保留的唯一路径

```
三个流输出钩子
  Camera3OutputStream::queueBufferToConsumer
  Camera3SharedOutputStream::queueBufferToConsumer
  PreviewFrameSpacer::queuePreviewBuffer
        ↓
  paint()
    fmt=0x1000 → 立刻 return anwb（原样放行，一个字节不碰）
    fmt=0x23/0x11/YV12 → 包装 GraphicBuffer → lockYCbCr
                        → blit_shared_frame（等比缩放+黑边）→ unlock
    其他 → 跳过
        ↓
  blit_shared_frame()
    读 /data/misc/cameraserver/vcam_frame.i420
    等比缩放 + 居中 + 黑边（绝不拉伸）
```

## 部署与验证

```bash
# 部署
adb push stage71/system/lib64/libvcam.so /data/local/tmp/libvcam_ok.so
adb shell su -c 'umount /system/lib64/libvcam.so; \
  chcon u:object_r:system_file:s0 /data/local/tmp/libvcam_ok.so; \
  mount --bind /data/local/tmp/libvcam_ok.so /system/lib64/libvcam.so'
adb shell su -c 'setprop ctl.stop cameraserver; setprop ctl.start cameraserver'
```

实测日志（微信扫一扫）：

```
已安装 target=... × 3
发现流: 2340x1080 fmt=0x23
共享帧已贴入第 1 帧：源 480x360 → 目标 2340x1080（等比 1440x1080，黑边 左右450）
0x23 出现 5 次、共享帧贴入 1 次
```

## 重写时踩的两个坑（都已修）

1. **符号少了后缀**：`queueBufferToConsumer` 完整名字需要
   `RKNSt3__16vectorImNS8_9allocatorImEEEE` 结尾（第三个参数的
   `std::vector<unsigned long> const&`）。少了一截 → dlsym 失败 →
   只剩一个钩子在工作 → 微信的 0x23 流没被覆盖。

2. **误加 follow_thunk**：三个流输出钩子要用符号原始地址，
   不能做桩跟随（HAL 符号才需要）。

## 回退

```bash
git checkout backup/research-version   # 回到保留全部实验代码的版本
git checkout clean-verified-2026-12-06 # 回到本版
```
