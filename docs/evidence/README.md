# 验证证据：2026-12-06 20:34

## 结论

微信扫一扫扫出了**本次现场生成的唯一字符串** `VCAM-INJECT-PROOF-2042`。

该字符串于 20:33 在服务器上生成（见 `pc/qr/proof_qr.png`），
2 分钟后的 20:34 由微信从注入画面中解出——**不可能是实物二维码**。

## 三份互相对应的证据

| 文件 | 内容 |
|---|---|
| `2026-12-06-2034-成功日志.log` | 注入库日志：微信的流被回调层写入 |
| `2026-12-06-2034-扫码结果截图.png` | 微信屏幕上显示的 `VCAM-INJECT-PROOF-2042` |
| `2026-12-06-2034-注入帧.i420` | 当时手机上的共享帧（解码确认内容一致） |

## 日志关键片段

```
HAL 回调首次调用 result=0x7aaabef850
发现流: 2340x1080 fmt=0x11 window=0x0
共享帧已贴入第 1080 帧：源 640x480 → 目标 1920x1440（等比 1920x1440，黑边 上下0 左右0）
回调层已处理第 1080 帧 1920x1440 fmt=0x11
```

- `window=0x0` → 这一路是**回调层**（HAL processCaptureResult）捕获的
- 微信走的是 `2340x1080 fmt=0x11`
- 源为 640×480（当时 `pc/test_frames.py --w 640 --h 480`）

## 复现方法

```bash
# 1. 服务器生成唯一二维码
PYTHONPATH=/root/DSH/.dsh-temp/pylibs python3 -c "
import segno; segno.make('VCAM-INJECT-PROOF-2042', error='m').save('pc/qr/proof_qr.png', scale=10, border=2)"

# 2. 起帧源
PYTHONPATH=/root/DSH/.dsh-temp/pylibs python3 pc/test_frames.py --port 8040 --w 640 --h 480 --qr pc/qr/proof_qr.png

# 3. 手机拉起流器 + 注入，打开微信扫一扫对准电脑
# 4. 微信应显示 VCAM-INJECT-PROOF-2042
```

## 注意

- **不要用内容常见的二维码验证**（比如 `Hello World`）——桌上若有同内容的实物码会混淆结论。
  必须用现场生成的唯一字符串。
- 日志抓取必须用**托管后台任务**，`nohup adb logcat &` 在 bash 调用结束时会随进程组被回收，
  表现为「日志为空」，容易被误判成「没有生效」。

> 注：本目录的证据来自「电脑服务端 + 手机拉流」时期。
> 传输方向后来反转为「电脑主动推给手机 8400 端口」，
> 但帧格式不变，证据中的画面内容与扫码结果依然有效。
