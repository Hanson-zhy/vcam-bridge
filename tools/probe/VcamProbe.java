import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.SurfaceTexture;
import android.view.Surface;

/**
 * VCam 最小闭环探针。
 *
 * 目标：用 Android 官方虚拟相机接口创建出一个相机，并向它喂纯色画面。
 *
 * 全反射实现，避免 @SystemApi 在公开 android.jar 里缺失导致的编译问题。
 * 运行方式（root）：
 *   CLASSPATH=/data/local/tmp/vcam.jar app_process /system/bin VcamProbe
 */
public class VcamProbe {

    static Object mgr;                 // IVirtualDeviceManager
    static Object vdev;                // IVirtualDevice
    static Object vcamConfig;          // VirtualCameraConfig
    static volatile Surface drawSurface;
    static volatile boolean sessionConfigured = false;
    static volatile Object lastSessionConfig;

    static final int W = 1280;
    static final int H = 720;
    static final int FMT_PRIVATE = 0x22;   // ImageFormat.PRIVATE
    static final int FMT_RGBA8888 = 1;     // ImageFormat.FLEX_RGBA_8888

    public static void main(String[] args) throws Exception {
        log("=== VCam 最小闭环 ===");
        log("uid=" + uid());

        if (!bindService()) return;

        // 支持性
        try {
            Class<?> vdm = Class.forName("android.companion.virtual.VirtualDeviceManager");
            Method sup = vdm.getDeclaredMethod("isVirtualCameraSupported");
            log("isVirtualCameraSupported = " + sup.invoke(null));
        } catch (Throwable t) {
            Throwable c = (t instanceof InvocationTargetException)
                    ? ((InvocationTargetException) t).getCause() : t;
            log("查支持性失败: " + c);
        }

        Object params = buildDeviceParams("vcam-probe");
        if (params == null) return;

        log("\n--- createVirtualDevice ---");
        int did = 1;
        try { if (args.length > 0) did = Integer.parseInt(args[0]); } catch (Throwable ignore) {}
        log("尝试 deviceId=" + did);
        vdev = callCreateVirtualDevice(did, params);
        if (vdev == null) {
            log("!! 创建虚拟设备失败，终止");
            return;
        }
        log("vdev = " + vdev);
        try {
            Method gid = vdev.getClass().getMethod("getDeviceId");
            log("deviceId = " + gid.invoke(vdev));
        } catch (Throwable ignore) {}

        Object config = buildCameraConfig();
        if (config == null) return;

        log("\n--- registerVirtualCamera ---");
        Object regResult = registerCamera(config);
        if (regResult == null && !sessionConfigured) {
            // 有些实现注册是异步的，先继续等回调
            log("(注册返回空，继续等待回调)");
        }

        // 等待回调把 Surface 交上来
        for (int i = 0; i < 40 && !sessionConfigured; i++) {
            Thread.sleep(100);
        }
        if (!sessionConfigured) {
            log("!! 20 秒内没有收到 onConfigureSession");
        } else {
            log("会话已配置，surface = " + drawSurface);
        }

        // 持续喂帧
        log("\n--- 开始绘制 ---");
        int frame = 0;
        while (true) {
            try {
                drawFrame(frame++);
            } catch (Throwable t) {
                log("绘制失败: " + t);
            }
            Thread.sleep(200);
            if (frame % 25 == 0) log("已绘制 " + frame + " 帧");
        }
    }

    // =====================================================================
    // 服务绑定
    // =====================================================================
    static boolean bindService() {
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Method get = sm.getDeclaredMethod("getService", String.class);
            get.setAccessible(true);
            Object binder = get.invoke(null, "virtualdevice");
            if (binder == null) { log("!! 无 virtualdevice 服务"); return false; }
            Class<?> stub = Class.forName("android.companion.virtual.IVirtualDeviceManager$Stub");
            Method asInterface = stub.getDeclaredMethod("asInterface",
                    Class.forName("android.os.IBinder"));
            asInterface.setAccessible(true);
            mgr = asInterface.invoke(null, binder);
            log("manager = " + mgr);
            return mgr != null;
        } catch (Throwable t) {
            log("!! 绑定失败: " + t);
            return false;
        }
    }

    // =====================================================================
    // VirtualDeviceParams
    // =====================================================================
    static Object buildDeviceParams(String name) {
        try {
            Class<?> b = Class.forName("android.companion.virtual.VirtualDeviceParams$Builder");
            Object builder = b.getDeclaredConstructor().newInstance();
            try {
                Method setName = b.getMethod("setName", String.class);
                builder = setName.invoke(builder, name);
            } catch (Throwable t) {
                log("(setName 不可用，跳过)");
            }
            Method build = b.getMethod("build");
            Object p = build.invoke(builder);
            log("params = " + p);
            return p;
        } catch (Throwable t) {
            log("!! 构造 params 失败: " + t);
            return null;
        }
    }

    // =====================================================================
    // createVirtualDevice
    // =====================================================================
    /** 构造一个可用的 AttributionSource（用反射，避免编译期依赖）。 */
    static Object buildAttributionSource() {
        try {
            Class<?> as = Class.forName("android.content.AttributionSource");
            // (int uid, String packageName, String attributionTag)
            Constructor<?> k = as.getDeclaredConstructor(int.class, String.class, String.class);
            k.setAccessible(true);
            String pkg = System.getProperty("vcam.pkg", "android");
            Object v = k.newInstance(uid(), pkg, (String) null);
            log("attributionSource = " + v);
            return v;
        } catch (Throwable t) {
            log("!! AttributionSource 构造失败: " + t);
            return null;
        }
    }

    static Object callCreateVirtualDevice(int deviceId, Object params) {
        try {
            Class<?> iface = Class.forName("android.companion.virtual.IVirtualDeviceManager");
            Method target = null;
            for (Method m : iface.getDeclaredMethods()) {
                if (m.getName().equals("createVirtualDevice")) { target = m; break; }
            }
            if (target == null) { log("!! 接口上没有 createVirtualDevice"); return null; }
            Class<?>[] ps = target.getParameterTypes();
            Object[] a = new Object[ps.length];
            for (int i = 0; i < ps.length; i++) {
                String n = ps[i].getSimpleName();
                if (ps[i] == int.class) {
                    a[i] = deviceId;
                } else if (n.contains("VirtualDeviceParams")) {
                    a[i] = params;
                } else if (ps[i].getName().endsWith("AttributionSource")) {
                    a[i] = buildAttributionSource();
                } else if (ps[i].getName().endsWith("IBinder")) {
                    // token：必须是真实 Binder
                    a[i] = Class.forName("android.os.Binder").getDeclaredConstructor().newInstance();
                } else if (ps[i].isInterface() && n.endsWith("Listener")) {
                    // 服务端对这些 listener 做了 requireNonNull
                    a[i] = Proxy.newProxyInstance(
                            VcamProbe.class.getClassLoader(),
                            new Class<?>[]{ps[i]},
                            new NullHandler());
                    log("  -> 为 " + n + " 生成空实现代理");
                } else {
                    a[i] = null;
                }
            }
            target.setAccessible(true);
            return target.invoke(mgr, a);
        } catch (InvocationTargetException ite) {
            Throwable c = ite.getCause();
            log("!! createVirtualDevice 异常: " + (c == null ? "?" : c.getClass().getName()
                    + " : " + c.getMessage()));
            return null;
        } catch (Throwable t) {
            log("!! createVirtualDevice 反射失败: " + t);
            return null;
        }
    }

    // =====================================================================
    // VirtualCameraConfig
    // =====================================================================
    static Object buildCameraConfig() {
        try {
            Class<?> b = Class.forName("android.companion.virtual.camera.VirtualCameraConfig$Builder");
            Object builder = b.getDeclaredConstructor().newInstance();

            // addStreamConfig(width, height, format, maxBuffers)
            Method addStream = b.getMethod("addStreamConfig", int.class, int.class, int.class, int.class);
            builder = addStream.invoke(builder, W, H, FMT_PRIVATE, 2);
            log("addStreamConfig(" + W + "x" + H + ", fmt=0x" + Integer.toHexString(FMT_PRIVATE) + ", 2)");

            try {
                builder = b.getMethod("setLensFacing", int.class).invoke(builder, 1); // BACK
            } catch (Throwable t) { log("(setLensFacing 不可用)"); }
            try {
                builder = b.getMethod("setSensorOrientation", int.class).invoke(builder, 90);
            } catch (Throwable t) { log("(setSensorOrientation 不可用)"); }

            // 回调：用动态代理实现 VirtualCameraCallback
            Class<?> cbIface = Class.forName("android.companion.virtual.camera.VirtualCameraCallback");
            Object cb = Proxy.newProxyInstance(
                    VcamProbe.class.getClassLoader(),
                    new Class<?>[]{cbIface},
                    new CallbackHandler());

            Method setCb = b.getMethod("setVirtualCameraCallback",
                    java.util.concurrent.Executor.class, cbIface);
            java.util.concurrent.Executor exec = Runnable::run;
            builder = setCb.invoke(builder, exec, cb);
            log("setVirtualCameraCallback 已设置");

            Object cfg = b.getMethod("build").invoke(builder);
            log("config = " + cfg);
            return cfg;
        } catch (Throwable t) {
            log("!! 构造 config 失败: " + t);
            t.printStackTrace(System.out);
            return null;
        }
    }

    static Object registerCamera(Object config) {
        try {
            Method target = null;
            for (Method m : vdev.getClass().getMethods()) {
                if (m.getName().equals("registerVirtualCamera")) { target = m; break; }
            }
            if (target == null) {
                log("!! vdev 上没有 registerVirtualCamera，尝试反射内部接口");
                return registerViaField(config);
            }
            target.setAccessible(true);
            Object r = target.invoke(vdev, config);
            log("registerVirtualCamera 返回: " + r);
            return r;
        } catch (InvocationTargetException ite) {
            Throwable c = ite.getCause();
            log("!! registerVirtualCamera 异常: " + (c == null ? "?" : c.getClass().getName()
                    + " : " + c.getMessage()));
            return null;
        } catch (Throwable t) {
            log("!! registerVirtualCamera 失败: " + t);
            return null;
        }
    }

    /** vdev 是 IVirtualDevice 的代理，直接按 AIDL 接口调。 */
    static Object registerViaField(Object config) {
        try {
            Class<?> iface = Class.forName("android.companion.virtual.IVirtualDevice");
            Method target = null;
            for (Method m : iface.getDeclaredMethods()) {
                if (m.getName().equals("registerVirtualCamera")) { target = m; break; }
            }
            if (target == null) { log("!! AIDL 上也没有"); return null; }
            target.setAccessible(true);
            Object r = target.invoke(vdev, config);
            log("AIDL registerVirtualCamera 返回: " + r);
            return r;
        } catch (InvocationTargetException ite) {
            Throwable c = ite.getCause();
            log("!! AIDL registerVirtualCamera 异常: " + (c == null ? "?" : c.getClass().getName()
                    + " : " + c.getMessage()));
            return null;
        } catch (Throwable t) {
            log("!! AIDL registerVirtualCamera 失败: " + t);
            return null;
        }
    }

    // =====================================================================
    // 回调实现
    // =====================================================================
    /** 所有方法返回默认值的空实现，用于 listener 类参数。 */
    static class NullHandler implements InvocationHandler {
        private static final Object BINDER = newBinder();

        static Object newBinder() {
            try {
                return Class.forName("android.os.Binder").getDeclaredConstructor().newInstance();
            } catch (Throwable t) { return null; }
        }

        @Override
        public Object invoke(Object proxy, Method method, Object[] args) {
            // AIDL 序列化会调 asBinder()，返回 null 会被服务端 requireNonNull 拦下
            if ("asBinder".equals(method.getName())) return BINDER;
            if (method.getReturnType() == void.class) return null;
            if (method.getReturnType() == boolean.class) return false;
            if (method.getReturnType() == int.class) return 0;
            if (method.getReturnType() == long.class) return 0L;
            return null;
        }
    }

    static class CallbackHandler implements InvocationHandler {
        @Override
        public Object invoke(Object proxy, Method method, Object[] args) {
            String n = method.getName();
            log("[callback] " + n + " 参数数=" + (args == null ? 0 : args.length));
            if ("onConfigureSession".equals(n) && args != null && args.length == 2) {
                lastSessionConfig = args[0];
                Object consumer = args[1];
                try {
                    setupSurface();
                    if (consumer != null && drawSurface != null) {
                        Method accept = consumer.getClass().getMethod("accept", Object.class, long.class);
                        accept.setAccessible(true);
                        accept.invoke(consumer, drawSurface, 1L);
                        log("[callback] 已把 Surface 交回虚拟相机");
                        sessionConfigured = true;
                    }
                } catch (Throwable t) {
                    log("[callback] 交回 Surface 失败: " + t);
                }
            }
            if (method.getReturnType() == void.class) return null;
            if (method.getReturnType() == boolean.class) return false;
            if (method.getReturnType() == int.class) return 0;
            if (method.getReturnType() == long.class) return 0L;
            return null;
        }
    }

    static void setupSurface() {
        if (drawSurface != null) return;
        SurfaceTexture st = new SurfaceTexture(0);
        st.setDefaultBufferSize(W, H);
        drawSurface = new Surface(st);
        log("已创建绘制用 Surface");
    }

    // =====================================================================
    static void drawFrame(int frame) {
        if (drawSurface == null) return;
        Canvas c = null;
        try {
            c = drawSurface.lockCanvas(null);
            if (c == null) return;
            // 明显的纯色，方便肉眼确认
            int color = (frame / 5) % 2 == 0 ? Color.RED : Color.GREEN;
            c.drawColor(color);
            // 加一条白条，便于确认画面在动
            c.drawRect(0, (frame * 7) % H, W, ((frame * 7) % H) + 40,
                    new android.graphics.Paint() {{ setColor(Color.WHITE); }});
        } finally {
            if (c != null) {
                try { drawSurface.unlockCanvasAndPost(c); } catch (Throwable ignore) {}
            }
        }
    }

    static int uid() {
        try {
            Class<?> p = Class.forName("android.os.Process");
            Method m = p.getDeclaredMethod("myUid");
            m.setAccessible(true);
            return (Integer) m.invoke(null);
        } catch (Throwable t) { return -1; }
    }

    static void log(String s) {
        System.out.println(s);
    }
}
