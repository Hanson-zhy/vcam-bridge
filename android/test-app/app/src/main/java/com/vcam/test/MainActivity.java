package com.vcam.test;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Size;
import android.view.Surface;
import android.widget.FrameLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.nio.ByteBuffer;

/**
 * VCam 验证用探针 App。
 *
 * 它不显示画面，而是**测量**相机送来的帧：
 *   - 帧序号、尺寸、像素格式
 *   - 亮度均值、以及若干采样点的 Y 值（构成一个"指纹"）
 *
 * 这样就能判断 cameraservice 层的帧替换是否生效：
 *   · 未替换 → 指纹随场景变化（真实摄像头画面）
 *   · 已替换 → 指纹变成 PC 那张图（稳定、可预期）
 *
 * 用 ImageReader + YUV_420_888，因为 YUV 是相机原始输出，
 * 也是 hook 端最可能要改写的格式。
 */
public class MainActivity extends Activity {

    private static final String TAG = "VcamProbe";

    /** 期望的采集分辨率；相机不支持时会退化为最接近的。 */
    private static final Size TARGET = new Size(1280, 720);

    private CameraManager cameraManager;
    private CameraDevice cameraDevice;
    private CameraCaptureSession session;
    private ImageReader reader;
    private HandlerThread bgThread;
    private Handler bgHandler;
    private TextView statusView;

    private long frameCount = 0;
    private int actualW = 0, actualH = 0, actualFormat = 0;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        statusView = new TextView(this);
        statusView.setTextSize(13f);
        statusView.setPadding(32, 32, 32, 32);
        statusView.setTextColor(0xFF101010);
        statusView.setText("初始化...\n");

        ScrollView scroll = new ScrollView(this);
        scroll.addView(statusView);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(0xFFF0F0F0);
        root.addView(scroll);
        setContentView(root);

        // 先尝试引导虚拟相机（官方 VirtualCamera API），结果只记录不阻塞
        try {
            String boot = VcamBootstrapper.bootstrap(this);
            Log.i(TAG, "===== virtual camera bootstrap =====\n" + boot);
            try {
                java.io.FileOutputStream f = new java.io.FileOutputStream(
                        new java.io.File(getFilesDir(), "bootstrap.txt"));
                f.write(boot.getBytes("UTF-8"));
                f.close();
            } catch (Throwable ignore) { }
            statusView.setText("引导结果:\n" + boot + "\n");
        } catch (Throwable t) {
            Log.e(TAG, "bootstrap 崩了", t);
        }

        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.CAMERA}, 100);
            return;
        }
        startBg();
        openCamera();
    }

    private void startBg() {
        if (bgThread != null) return;
        bgThread = new HandlerThread("vcam-probe");
        bgThread.start();
        bgHandler = new Handler(bgThread.getLooper());
    }

    private void openCamera() {
        try {
            cameraManager = (CameraManager) getSystemService(CAMERA_SERVICE);

            CameraCharacteristics chars = cameraManager.getCameraCharacteristics("0");
            StreamConfigurationMap map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            Size[] yuvSizes = map.getOutputSizes(ImageFormat.YUV_420_888);
            Size pick = choose(yuvSizes);
            Log.i(TAG, "相机 0 可用 YUV 尺寸: " + yuvSizes.length + "，选用 " + pick);

            reader = ImageReader.newInstance(pick.getWidth(), pick.getHeight(), ImageFormat.YUV_420_888, 3);
            reader.setOnImageAvailableListener(this::onFrame, bgHandler);

            cameraManager.openCamera("0", new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice cam) {
                    cameraDevice = cam;
                    Log.i(TAG, "相机已打开");
                    createSession();
                }

                @Override
                public void onDisconnected(CameraDevice cam) {
                    cam.close();
                    cameraDevice = null;
                }

                @Override
                public void onError(CameraDevice cam, int error) {
                    Log.e(TAG, "相机错误 " + error);
                    runOnUiThread(() -> statusView.setText("相机错误: " + error + "\n"));
                }
            }, bgHandler);

        } catch (Exception e) {
            Log.e(TAG, "openCamera 失败", e);
            statusView.setText("打开相机异常:\n" + e + "\n");
        }
    }

    /** 优先选目标尺寸，否则选与 720p 最接近的。 */
    private Size choose(Size[] sizes) {
        if (sizes == null || sizes.length == 0) return TARGET;
        for (Size s : sizes) {
            if (s.getWidth() == TARGET.getWidth() && s.getHeight() == TARGET.getHeight()) return s;
        }
        Size best = sizes[0];
        long bestD = Long.MAX_VALUE;
        long want = (long) TARGET.getWidth() * TARGET.getHeight();
        for (Size s : sizes) {
            long d = Math.abs((long) s.getWidth() * s.getHeight() - want);
            if (d < bestD) { bestD = d; best = s; }
        }
        return best;
    }

    private void createSession() {
        try {
            Surface surface = reader.getSurface();
            CaptureRequest.Builder b = cameraDevice.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            b.addTarget(surface);
            b.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON);

            cameraDevice.createCaptureSession(
                    java.util.Collections.singletonList(surface),
                    new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession s) {
                            session = s;
                            try {
                                s.setRepeatingRequest(b.build(), null, bgHandler);
                                Log.i(TAG, "预览会话已启动");
                            } catch (Exception e) {
                                Log.e(TAG, "setRepeatingRequest 失败", e);
                            }
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession s) {
                            Log.e(TAG, "会话配置失败");
                        }
                    }, bgHandler);
        } catch (Exception e) {
            Log.e(TAG, "createSession 失败", e);
        }
    }

    // =====================================================================
    // 帧测量
    // =====================================================================
    private void onFrame(ImageReader r) {
        Image img = null;
        try {
            img = r.acquireLatestImage();
            if (img == null) return;

            frameCount++;
            actualW = img.getWidth();
            actualH = img.getHeight();
            actualFormat = img.getFormat();

            Image.Plane[] planes = img.getPlanes();
            ByteBuffer yBuf = planes[0].getBuffer();
            int rowStride = planes[0].getRowStride();
            int pixStride = planes[0].getPixelStride();

            // 亮度均值 + 5 点采样指纹
            long sum = 0;
            int n = 0;
            int[] probes = new int[5];
            int[][] pts = {
                    {actualW / 4, actualH / 4},
                    {3 * actualW / 4, actualH / 4},
                    {actualW / 2, actualH / 2},
                    {actualW / 4, 3 * actualH / 4},
                    {3 * actualW / 4, 3 * actualH / 4},
            };

            // 采样：隔行取样，避免大图遍历太慢
            for (int y = 0; y < actualH; y += 8) {
                int rowOff = y * rowStride;
                for (int x = 0; x < actualW; x += 8) {
                    int idx = rowOff + x * pixStride;
                    if (idx < yBuf.limit()) {
                        sum += (yBuf.get(idx) & 0xFF);
                        n++;
                    }
                }
            }
            for (int i = 0; i < pts.length; i++) {
                int idx = pts[i][1] * rowStride + pts[i][0] * pixStride;
                probes[i] = idx < yBuf.limit() ? (yBuf.get(idx) & 0xFF) : -1;
            }
            int mean = n > 0 ? (int) (sum / n) : -1;

            if (frameCount % 15 == 0) {
                String line = String.format(
                        "帧 #%d  %dx%d  fmt=%d  rowStride=%d\n亮度均值=%d\n指纹=[%d, %d, %d, %d, %d]\n",
                        frameCount, actualW, actualH, actualFormat, rowStride,
                        mean, probes[0], probes[1], probes[2], probes[3], probes[4]);
                Log.i(TAG, line.replace('\n', ' '));
                runOnUiThread(() -> statusView.setText(line
                        + "\n相机 0 · YUV_420_888\n"
                        + "指纹稳定=PC画面 / 波动=真实场景\n"));
            }
        } catch (Exception e) {
            Log.e(TAG, "读帧失败", e);
        } finally {
            if (img != null) img.close();
        }
    }

    @Override
    public void onRequestPermissionsResult(int req, String[] p, int[] g) {
        super.onRequestPermissionsResult(req, p, g);
        if (g.length > 0 && g[0] == PackageManager.PERMISSION_GRANTED) {
            startBg();
            openCamera();
        }
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (session != null) session.close();
        if (cameraDevice != null) cameraDevice.close();
        if (reader != null) reader.close();
        if (bgThread != null) bgThread.quitSafely();
    }
}
