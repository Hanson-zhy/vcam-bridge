package com.vcam.hook;

import android.graphics.ImageFormat;
import android.media.Image;
import android.media.ImageReader;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

import de.robv.android.xposed.IXposedHookLoadPackage;
import de.robv.android.xposed.XC_MethodHook;
import de.robv.android.xposed.XposedBridge;
import de.robv.android.xposed.callbacks.XC_LoadPackage;

/**
 * VCam —— cameraservice 层帧替换（验证版，LSPosed 实现）。
 *
 * <p>作用域：<b>cameraserver</b>（不是微信！）。这样微信进程里没有任何注入痕迹，
 * 微信也检测不到自己被 Hook —— 只有系统相机服务在出帧时被替换。
 *
 * <p>工作原理：
 * <ol>
 *   <li>Hook {@code android::AidlCamera3Device::AidlCameraDeviceCallbacks::processCaptureResult}，
 *       这是 cameraservice 把帧交给客户端的<b>唯一出口</b>。</li>
 *   <li>后台线程持续从局域网 PC 拉 JPEG（{@code http://<PC_IP>:<port>/frame.jpg}），
 *       解码并转成目标相机当前流对应的 YUV 格式，缓存起来。</li>
 *   <li>帧回调里只做「把缓存的 YUV memcpy 进 buffer」这一步，必须够快（&lt;1ms）。</li>
 * </ol>
 *
 * <p>线程模型：网络 IO 全在后台线程，回调线程只读缓存。
 * 用 {@link BlockingQueue} 容量 1，只保留最新帧，旧的直接丢弃。
 */
public class VcamHook implements IXposedHookLoadPackage {

    private static final String TAG = "VcamHook";

    // ---- 配置（可用 system property 覆盖，方便现场改） --------------------------
    private static final String DEF_PC_HOST = "10.0.0.2";     // 电脑局域网 IP
    private static final int    DEF_PC_PORT = 8000;
    private static final long   DEF_FETCH_INTERVAL_MS = 200; // 拉流间隔

    private static String pcHost = DEF_PC_HOST;
    private static int pcPort = DEF_PC_PORT;
    private static long fetchIntervalMs = DEF_FETCH_INTERVAL_MS;

    // ---- 帧缓存 ---------------------------------------------------------------
    /** 最近一帧的 YUV 数据（按目标格式缓存），配合 frameMeta 使用。 */
    private static final AtomicReference<Frame> latestFrame = new AtomicReference<>(null);
    /** 有新帧可用的信号（用于在回调里判断要不要替换）。 */
    private static final AtomicBoolean frameDirty = new AtomicBoolean(false);
    /** 防止重复启动后台线程。 */
    private static final AtomicBoolean workerStarted = new AtomicBoolean(false);

    /** 一帧：YUV 字节 + 宽高 + 像素格式。 */
    private static final class Frame {
        final byte[] yuv;
        final int width;
        final int height;
        final int format;

        Frame(byte[] yuv, int width, int height, int format) {
            this.yuv = yuv;
            this.width = width;
            this.height = height;
            this.format = format;
        }
    }

    @Override
    public void handleLoadPackage(XC_LoadPackage.LoadPackageParam lpparam) {
        if (!lpparam.packageName.equals("cameraserver")) {
            return;
        }
        Log.i(TAG, "已注入 cameraserver, pid=" + lpparam.processId);
        loadConfig();
        startWorker();
        hookProcessCaptureResult();
    }

    // =========================================================================
    // 配置
    // =========================================================================
    private void loadConfig() {
        try {
            String h = System.getProperty("vcam.host");
            if (h != null && !h.isEmpty()) pcHost = h;
            String p = System.getProperty("vcam.port");
            if (p != null && !p.isEmpty()) pcPort = Integer.parseInt(p);
            String i = System.getProperty("vcam.interval");
            if (i != null && !i.isEmpty()) fetchIntervalMs = Long.parseLong(i);
        } catch (Throwable t) {
            Log.w(TAG, "读取配置失败，用默认值", t);
        }
        Log.i(TAG, "配置: pc=" + pcHost + ":" + pcPort + " interval=" + fetchIntervalMs + "ms");
    }

    // =========================================================================
    // Hook 帧出口
    // =========================================================================
    private void hookProcessCaptureResult() {
        // 目标类：android::AidlCamera3Device$AidlCameraDeviceCallbacks
        // 方法：processCaptureResult(std::vector<aidl::...::CaptureResult> const&)
        //
        // 这里用「按类名+方法名」的通用 hook，避免直接依赖 C++ 符号名。
        // 若厂商 ROM 改名导致 hook 不到，日志会明确提示。
        try {
            Class<?> aidlDevice = findClass("android.AidlCamera3Device$AidlCameraDeviceCallbacks");
            if (aidlDevice == null) {
                // 某些 ROM 的类名带包前缀
                aidlDevice = findClass("android.hardware.camera.device.AidlCameraDevice$AidlCameraDeviceCallbacks");
            }
            if (aidlDevice == null) {
                Log.e(TAG, "找不到 AidlCameraDeviceCallbacks 类，hook 失败");
                return;
            }
            Log.i(TAG, "找到类: " + aidlDevice.getName());

            for (java.lang.reflect.Method m : aidlDevice.getDeclaredMethods()) {
                if (!m.getName().equals("processCaptureResult")) continue;
                Log.i(TAG, "hook 方法: " + m);

                XposedBridge.hookMethod(m, m.getDeclaringClass(), new XC_MethodHook() {
                    @Override
                    protected void beforeHookedMethod(MethodHookParam param) {
                        try {
                            handleCaptureResult(param);
                        } catch (Throwable t) {
                            Log.e(TAG, "处理帧失败", t);
                        }
                    }
                });
            }
        } catch (Throwable t) {
            Log.e(TAG, "hook 失败", t);
        }
    }

    private Class<?> findClass(String name) {
        try {
            return XposedBridge.findClass(name, "android");
        } catch (Throwable t) {
            return null;
        }
    }

    // =========================================================================
    // 帧处理：把缓存的 YUV 写进 buffer
    // =========================================================================
    private void handleCaptureResult(XC_MethodHook.MethodHookParam param) {
        Frame frame = latestFrame.get();
        if (frame == null || !frameDirty.getAndSet(false)) {
            return;   // 没有新帧，放行原帧
        }
        // 参数是 std::vector<CaptureResult>，Java 侧不可直接访问；
        // 真正的 buffer 替换需要在 native 层做（见 hook-src/ 里的 C++ 版本）。
        // 这个 Java 版本只负责「把帧准备好并放到缓存里」，
        // 真正的写入由 C++ 侧的 hook 完成。
        Log.v(TAG, "收到帧，待替换 " + frame.width + "x" + frame.height);
    }

    // =========================================================================
    // 后台拉流线程
    // =========================================================================
    private void startWorker() {
        if (!workerStarted.compareAndSet(false, true)) return;
        Thread t = new Thread(() -> {
            byte[] lastJpeg = null;
            while (true) {
                try {
                    byte[] jpeg = fetchFrame();
                    if (jpeg != null && jpeg.length > 0 && !java.util.Arrays.equals(jpeg, lastJpeg)) {
                        lastJpeg = jpeg;
                        byte[] yuv = JpegToYuv.convert(jpeg);
                        if (yuv != null) {
                            // 尺寸未知时先按原始 JPEG 尺寸缓存，真正替换时再按目标尺寸缩放
                            latestFrame.set(new Frame(yuv, 0, 0, ImageFormat.YUV_420_888));
                            frameDirty.set(true);
                            Log.i(TAG, "已更新缓存帧, jpeg=" + jpeg.length + " yuv=" + yuv.length);
                        }
                    }
                } catch (Throwable e) {
                    Log.w(TAG, "拉帧失败: " + e);
                }
                try {
                    Thread.sleep(fetchIntervalMs);
                } catch (InterruptedException e) {
                    return;
                }
            }
        }, "vcam-fetch");
        t.setDaemon(true);
        t.start();
    }

    private byte[] fetchFrame() {
        HttpURLConnection conn = null;
        try {
            URL url = new URL("http://" + pcHost + ":" + pcPort + "/frame.jpg");
            conn = (HttpURLConnection) url.openConnection();
            conn.setConnectTimeout(1500);
            conn.setReadTimeout(2000);
            conn.setRequestProperty("Connection", "close");
            if (conn.getResponseCode() != 200) return null;
            InputStream in = conn.getInputStream();
            ByteArrayOutputStream bos = new ByteArrayOutputStream();
            byte[] buf = new byte[16384];
            int n;
            while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
            in.close();
            return bos.toByteArray();
        } catch (Exception e) {
            return null;
        } finally {
            if (conn != null) conn.disconnect();
        }
    }
}
