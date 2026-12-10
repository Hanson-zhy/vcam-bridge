# VCam 控制台（PC 端）

实时把电脑屏幕的一段区域推给手机，让手机相机看到它。

**支持 Windows 7 / 10 / 11。**

---

## 为什么用 Qt5 而不是 Qt6

| | Win7 | Win10 | Win11 |
|---|---|---|---|
| Qt6（PySide6） | ❌ | ✅ | ✅ |
| **Qt5（PySide2/PyQt5）** | ✅ | ✅ | ✅ |

Qt6 最低要求 Windows 10 1809，而 Qt5.15 是最后支持 Win7 的 LTS。
另外 **Win7 上 Python 最高只能装 3.8**（3.9+ 已放弃 Win7）。

所以：**Python 3.8 + Qt5 是三台机器唯一共同解。**

---

## 安装

### Windows 11（家里）
```bat
python -m pip install PySide2==5.15.2.1 numpy mss
```

### Windows 7（机房）
1. 装 **Python 3.8.10**（[官网最后一个支持 Win7 的版本](https://www.python.org/downloads/release/python-3810/)）
2. 装依赖：

   ```bat
   python -m pip install PySide2==5.15.2.1 numpy mss
   ```

### Windows 10（比赛机）
同上，Python 3.8 或更高都行。

> 想用 PyQt5 也可以，代码自动识别：
> `pip install PyQt5==5.15.11 numpy mss`

可选（只有开「时钟/文字」叠层时才需要）：
```bat
python -m pip install pillow
```

---

## 运行

```bat
cd vcam\pc\gui
python main.py              :: 从矩形控制台启动
python main.py --strip      :: 直接以长条模式启动
python main.py --autostart  :: 启动后立刻开始推流
```

---

## 两套窗口

### 矩形控制台（普通系统窗口）
完整参数：端口、帧率、输出尺寸、取景区、附加信息、超时。

### 竖向长条（无边框 + 置顶 + 可拖动）
- 状态显示成一个**图标**：绿=推流中，灰=未启动，黄=异常
- 鼠标**悬停**在图标上弹出状态小面板，移开自动收起
- 拖动空白处移动位置
- `▣` 切换回矩形窗口

---

## 取景区

点「显示取景框」后屏幕上出现一个浮框：

- **默认锁定尺寸**（防止误碰），只能拖动位置
- 取消勾选「锁定尺寸」后，拖右下角可以自由调整大小
  —— 二维码变大时框不够用，就靠这个放开
- 框内部是**点击穿透**的，不会挡住你操作下面的内容
- 不显示取景框时，推整个屏幕

---

## 附加信息（默认全部关闭）

默认推流画面**只有取景内容 + 黑边**，不叠加任何东西。

需要时再打开：

| 项目 | 说明 |
|---|---|
| 时钟 | 右上角显示 `HH:MM:SS` |
| 心跳条 | 底部一条来回扫动的短线，用来肉眼判断链路是否还在更新 |
| 自定义文字 | 显示在二维码旁边，内容随意填 |

> 这些就是原来测试帧 `test_frames.py` 里二维码周边那些装饰，
> 现在改成可开关，默认一个都不显示。

---

## 按需启动（不影响正常相机）

这是整套设计的关键：

```
PC 端：画面 60 秒没有变化 → 自动停止推流
   ↓
共享帧文件不再更新
   ↓
手机端 libvcam 检测到文件超过 3 秒没变 → 放行真实画面
   ↓
相机恢复正常工作
```

**不会一直占着手机相机。** 你需要时才开，PC 停止后手机自动回到真实画面。

超时时间可在界面上调，填 `0` 表示不超时。

手机端的陈旧判定阈值用属性调：
```bash
adb shell su -c 'setprop persist.vcam.stale 3'
```

---

## 手机端要做什么

1. 部署 `libvcam.so` 并注入 cameraserver（见项目根目录 README）
2. 启动收帧服务（监听固定端口 8400）：
   ```bash
   adb shell su -c '/data/adb/modules/vcam_bridge/bin/vcam_ctl.sh start'
   ```
   **不需要在手机上配置电脑地址**——方向是电脑主动连手机。
3. 界面上会显示要填的地址，照抄即可

之后：**打开推流 → 手机相机显示电脑画面；停止推流 → 3 秒后恢复真实画面。**

---

## 协议

和 `pc/test_frames.py` 完全一致：

```
方向：电脑（客户端） → 手机（服务端，固定端口 8400）
传输：裸 TCP 字节流，不是 HTTP——连上就持续写「16 字节头 + I420」

（`/frame.yuv`、`/stream.yuv` 是旧版「手机来拉」的 HTTP 端点，
仍保留在 stream_server.py 里作为备选模式，当前不走。）
GET /status       JSON 状态
```

头格式（小端）：
```
[0:4]  "VCAM"
[4:8]  width  u32
[8:12] height u32
[12:16] format u32 = 1 (I420)
```

---

## 文件

| 文件 | 作用 |
|---|---|
| `main.py` | 入口，管理两套窗口 |
| `controller.py` | 状态与控制中枢 |
| `stream_server.py` | 抓屏 → 裁剪 → 黑边 → I420 → HTTP |
| `ui_panel.py` | 矩形控制台 |
| `ui_strip.py` | 竖向长条 + 悬停浮层 |
| `ui_frame.py` | 屏幕上的取景框 |
| `qtcompat.py` | PySide2 / PyQt5 兼容层 |
| `theme.py` | 配色 |
