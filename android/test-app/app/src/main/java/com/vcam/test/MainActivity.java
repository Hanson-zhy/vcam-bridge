package com.vcam.test;

import android.Manifest;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.TotalCaptureResult;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Size;
import android.view.Surface;
import android.widget.FrameLayout;
import android.widget.TextView;
import android.widget.Toast;

import android.app.Activity;

import java.util.Collections;

/**
 * VCam 验证用测试 App。
 *
 * 只做一件事：用标准 Camera2 打开后置相机并显示预览。
 * 如果 cameraserver 层的帧替换生效，这个预览里出现的将是【电脑端的画面】，
 * 而不是手机真实摄像头拍到的东西。
 *
 * 同时把相机实际协商出来的格式/分辨率打到屏幕上，方便对照 hook 端需要转的格式。
 */
public class MainActivity extends Activity {

    private static final String TAG = "VcamTest";

    private CameraManager cameraManager;
    private CameraDevice cameraDevice;
    private CameraCaptureSession session;
    private SurfaceTexture previewTexture;
    private Surface previewSurface;
    private HandlerThread bgThread;
    private Handler bgHandler;
    private TextView infoView;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        FrameLayout root = new FrameLayout(this);

        infoView = new TextView(this);
        infoView.setText("正在打开相机...\n");
        infoView.setPadding(24, 24, 24, 24);
        infoView.setTextColor(0xFFFFFFFF);
        infoView.setBackgroundColor(0x88000000);

        root.addView(infoView);
        setContentView(root);

        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.CAMERA}, 100);
            return;
        }
        startBackgroundThread();
        openCamera();
    }

    private void startBackgroundThread() {
        bgThread = new HandlerThread("VcamBg");
        bgThread.start();
        bgHandler = new Handler(bgThread.getLooper());
    }

    private void openCamera() {
        try {
            cameraManager = (CameraManager) getSystemService(CAMERA_SERVICE);
            CameraCharacteristics chars = cameraManager.getCameraCharacteristics("0");
            Integer facing = chars.get(CameraCharacteristics.LENS_FACING);
            android.hardware.camera2.params.StreamConfigurationMap map =
                    chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            Size[] sizes = map.getOutputSizes(SurfaceTexture.class);

            Size previewSize = sizes != null && sizes.length > 0 ? sizes[0] : new Size(1080, 2400);
            Log.i(TAG, "facing=" + facing + " previewSize=" + previewSize.getWidth() + "x" + previewSize.getHeight());

            infoView.setText("相机 0 已就绪\nfacing=" + facing
                    + "\npreview=" + previewSize.getWidth() + "x" + previewSize.getHeight());

            previewTexture = new SurfaceTexture(0);
            previewTexture.setDefaultBufferSize(previewSize.getWidth(), previewSize.getHeight());
            previewSurface = new Surface(previewTexture);

            cameraManager.openCamera("0", new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice camera) {
                    cameraDevice = camera;
                    createSession();
                }

                @Override
                public void onDisconnected(CameraDevice camera) {
                    camera.close();
                }

                @Override
                public void onError(CameraDevice camera, int error) {
                    Log.e(TAG, "camera error " + error);
                    runOnUiThread(() -> Toast.makeText(MainActivity.this,
                            "相机打开失败: " + error, Toast.LENGTH_LONG).show());
                }
            }, bgHandler);
        } catch (Exception e) {
            Log.e(TAG, "openCamera failed", e);
            infoView.setText("打开相机异常:\n" + e);
        }
    }

    private void createSession() {
        try {
            CaptureRequest.Builder builder = cameraDevice.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            builder.addTarget(previewSurface);
            cameraDevice.createCaptureSession(
                    Collections.singletonList(previewSurface),
                    new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession s) {
                            session = s;
                            try {
                                s.setRepeatingRequest(builder.build(), null, bgHandler);
                                Log.i(TAG, "preview session started");
                                runOnUiThread(() -> infoView.setText(
                                        "预览中 ✓\n若画面是电脑内容 → 帧替换成功"));
                            } catch (Exception e) {
                                Log.e(TAG, "startPreview failed", e);
                            }
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession s) {
                            Log.e(TAG, "configure failed");
                        }
                    }, bgHandler);
        } catch (Exception e) {
            Log.e(TAG, "createSession failed", e);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (grantResults.length > 0 && grantResults[0] == PackageManager.PERMISSION_GRANTED) {
            startBackgroundThread();
            openCamera();
        } else {
            infoView.setText("需要相机权限");
        }
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (session != null) session.close();
        if (cameraDevice != null) cameraDevice.close();
        if (bgThread != null) bgThread.quitSafely();
    }
}
