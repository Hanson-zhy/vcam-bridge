package com.vcam.test;

import android.companion.CompanionDeviceManager;
import android.companion.AssociationInfo;
import android.content.Context;
import android.os.Binder;
import android.util.Log;

import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.List;
import java.util.concurrent.Executor;

/**
 * 虚拟相机引导器。
 *
 * 以**本应用自己的身份**调用 Android 官方虚拟相机接口：
 *   CompanionDeviceManager.getMyAssociations()  → 拿到自己的关联 ID（合法，公开 API）
 *   IVirtualDeviceManager.createVirtualDevice    → 创建虚拟设备
 *   IVirtualDevice.registerVirtualCamera         → 注册虚拟相机
 *
 * 前置条件（缺一不可）：
 *   1. 清单里声明了 CompanionDeviceService
 *   2. 持有某个伴随设备角色（本机用 COMPANION_DEVICE_WATCH，其 profile 权限是 normal）
 *   3. 该角色对应的关联已建立
 *   4. 拿到 internal|role 级的 android.permission.CREATE_VIRTUAL_DEVICE
 *
 * 因 VirtualDeviceManager / VirtualCameraConfig 属 @SystemApi，公开 android.jar 里没有，
 * 故这里全部走反射 + 动态代理。
 */
public final class VcamBootstrapper {

    private static final String TAG = "VcamBootstrap";

    private VcamBootstrapper() {}

    /** 入口：创建虚拟设备并注册虚拟相机。返回可读的结果描述。 */
    public static String bootstrap(Context ctx) {
        StringBuilder out = new StringBuilder();

        int assocId = findMyAssociationId(ctx, out);
        if (assocId < 0) {
            out.append("失败：找不到本应用的伴随设备关联\n");
            return out.toString();
        }
        out.append("关联 ID = ").append(assocId).append('\n');

        Object mgr = getManager(ctx, out);
        if (mgr == null) {
            out.append("失败：拿不到 virtualdevice 服务\n");
            return out.toString();
        }

        Object params = buildDeviceParams("vcam");
        if (params == null) {
            out.append("失败：构造 VirtualDeviceParams 失败\n");
            return out.toString();
        }

        Object vdev = createVirtualDevice(mgr, assocId, params, out);
        if (vdev == null) {
            out.append("失败：createVirtualDevice 未成功\n");
            return out.toString();
        }

        Object config = buildCameraConfig(out);
        if (config == null) {
            out.append("失败：构造 VirtualCameraConfig 失败\n");
            return out.toString();
        }

        registerVirtualCamera(vdev, config, out);
        return out.toString();
    }

    // ------------------------------------------------------------------
    /** 用公开 API 拿自己的关联 ID。 */
    private static int findMyAssociationId(Context ctx, StringBuilder out) {
        try {
            CompanionDeviceManager cdm = ctx.getSystemService(CompanionDeviceManager.class);
            if (cdm == null) {
                out.append("CompanionDeviceManager 为空\n");
                return -1;
            }
            List<AssociationInfo> list = cdm.getMyAssociations();
            out.append("我的关联数 = ").append(list == null ? 0 : list.size()).append('\n');
            if (list == null) return -1;
            for (AssociationInfo a : list) {
                out.append("  关联 ").append(a.getId())
                   .append(" profile=").append(a.getDeviceProfile()).append('\n');
                return a.getId();
            }
        } catch (Throwable t) {
            out.append("getMyAssociations 异常: ").append(t).append('\n');
        }
        return -1;
    }

    // ------------------------------------------------------------------
    /**
     * 取 VirtualDeviceManager。
     *
     * 优先用 getSystemService("virtual_device")——这是公开入口，
     * 返回 public 的 VirtualDeviceManager 实例，避免直接摸 AIDL Stub
     * （后者在应用侧既受 hidden API 限制，asInterface 的签名也不好对齐）。
     */
    private static Object getManager(Context ctx, StringBuilder out) {
        // 1) 直接按类取（VirtualDeviceManager 是公开类）
        try {
            Object m = ctx.getSystemService(Class.forName("android.companion.virtual.VirtualDeviceManager"));
            if (m != null) {
                out.append("manager 来源: getSystemService(Class)\n");
                return m;
            }
            out.append("getSystemService(Class) 返回 null\n");
        } catch (Throwable t) {
            out.append("getSystemService(Class) 失败: ").append(t).append('\n');
        }

        // 2) 按名字取，两种命名都试
        for (String name : new String[]{"virtual_device", "virtualdevice"}) {
            try {
                Object m = ctx.getSystemService(name);
                if (m != null) {
                    out.append("manager 来源: getSystemService(\"").append(name).append("\")\n");
                    return m;
                }
            } catch (Throwable t) {
                out.append("getSystemService(").append(name).append(") 失败: ").append(t).append('\n');
            }
        }
        out.append("getSystemService 各路径均为 null\n");
        // 兜底：走 ServiceManager + 遍历方法找 asInterface
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Method get = sm.getDeclaredMethod("getService", String.class);
            get.setAccessible(true);
            Object binder = get.invoke(null, "virtualdevice");
            if (binder == null) return null;
            Class<?> stub = Class.forName("android.companion.virtual.IVirtualDeviceManager$Stub");
            int tried = 0;
            for (Method m : stub.getMethods()) {
                if (!"asInterface".equals(m.getName())) continue;
                if (m.getParameterCount() != 1) continue;
                tried++;
                try {
                    m.setAccessible(true);
                    Object r = m.invoke(null, binder);
                    out.append("manager 来源: Stub.asInterface(")
                       .append(m.getParameterTypes()[0].getSimpleName()).append(")\n");
                    if (r != null) return r;
                } catch (Throwable e) {
                    out.append("  asInterface 调用失败: ").append(e).append('\n');
                }
            }
            out.append("Stub 里找到 asInterface 候选数=").append(tried).append('\n');
        } catch (Throwable t) {
            out.append("Stub 兜底失败: ").append(t).append('\n');
        }
        return null;
    }

    private static Object buildDeviceParams(String name) {
        try {
            Class<?> b = Class.forName("android.companion.virtual.VirtualDeviceParams$Builder");
            Object builder = b.getDeclaredConstructor().newInstance();
            try {
                builder = b.getMethod("setName", String.class).invoke(builder, name);
            } catch (Throwable ignored) { }
            return b.getMethod("build").invoke(builder);
        } catch (Throwable t) {
            Log.e(TAG, "buildDeviceParams 失败", t);
            return null;
        }
    }

    private static Object createVirtualDevice(Object mgr, int assocId, Object params, StringBuilder out) {
        try {
            Method target = null;
            // 先在真实类（public 的 VirtualDeviceManager）上找，再退到 AIDL 接口
            for (Class<?> c : new Class<?>[]{ mgr.getClass(),
                    Class.forName("android.companion.virtual.VirtualDeviceManager"),
                    Class.forName("android.companion.virtual.IVirtualDeviceManager") }) {
                for (Method m : c.getMethods()) {
                    if (m.getName().equals("createVirtualDevice") && m.getParameterCount() == 2) {
                        target = m; break;
                    }
                }
                if (target != null) break;
            }
            if (target == null) {
                for (Class<?> c : new Class<?>[]{ mgr.getClass(),
                        Class.forName("android.companion.virtual.IVirtualDeviceManager") }) {
                    for (Method m : c.getMethods()) {
                        if (m.getName().equals("createVirtualDevice")) { target = m; break; }
                    }
                    if (target != null) break;
                }
            }
            if (target == null) { out.append("接口上没有 createVirtualDevice\n"); return null; }

            Class<?>[] ps = target.getParameterTypes();
            Object[] a = new Object[ps.length];
            for (int i = 0; i < ps.length; i++) {
                String n = ps[i].getSimpleName();
                if (ps[i] == int.class) {
                    a[i] = assocId;
                } else if (n.contains("VirtualDeviceParams")) {
                    a[i] = params;
                } else if (ps[i].getName().endsWith("AttributionSource")) {
                    a[i] = buildAttributionSource();
                } else if (ps[i].getName().endsWith("IBinder")) {
                    a[i] = new Binder();
                } else if (ps[i].isInterface() && n.endsWith("Listener")) {
                    a[i] = Proxy.newProxyInstance(VcamBootstrapper.class.getClassLoader(),
                            new Class<?>[]{ps[i]}, new NullHandler());
                } else {
                    a[i] = null;
                }
            }
            target.setAccessible(true);
            Object r = target.invoke(mgr, a);
            out.append("createVirtualDevice 成功: ").append(r).append('\n');
            return r;
        } catch (InvocationTargetException ite) {
            Throwable c = ite.getCause();
            out.append("createVirtualDevice 异常: ")
               .append(c == null ? "?" : c.getClass().getSimpleName() + " : " + c.getMessage())
               .append('\n');
            return null;
        } catch (Throwable t) {
            out.append("createVirtualDevice 反射失败: ").append(t).append('\n');
            return null;
        }
    }

    private static Object buildAttributionSource() {
        try {
            Class<?> as = Class.forName("android.content.AttributionSource");
            Constructor<?> k = as.getDeclaredConstructor(int.class, String.class, String.class);
            k.setAccessible(true);
            // 用本进程真实的 uid 和包名——不伪造任何身份
            return k.newInstance(android.os.Process.myUid(),
                    "com.vcam.test", (String) null);
        } catch (Throwable t) {
            Log.e(TAG, "buildAttributionSource 失败", t);
            return null;
        }
    }

    private static Object buildCameraConfig(StringBuilder out) {
        try {
            Class<?> b = Class.forName("android.companion.virtual.camera.VirtualCameraConfig$Builder");
            Object builder = b.getDeclaredConstructor().newInstance();

            int w = 1280, h = 720, fmtPrivate = 0x22, maxBuf = 2;
            builder = b.getMethod("addStreamConfig", int.class, int.class, int.class, int.class)
                    .invoke(builder, w, h, fmtPrivate, maxBuf);
            out.append("addStreamConfig ").append(w).append('x').append(h).append('\n');

            try { builder = b.getMethod("setLensFacing", int.class).invoke(builder, 1); }
            catch (Throwable ignored) { }
            try { builder = b.getMethod("setSensorOrientation", int.class).invoke(builder, 90); }
            catch (Throwable ignored) { }

            Class<?> cbIface = Class.forName("android.companion.virtual.camera.VirtualCameraCallback");
            Object cb = Proxy.newProxyInstance(VcamBootstrapper.class.getClassLoader(),
                    new Class<?>[]{cbIface}, new CameraCallbackHandler());
            Method setCb = b.getMethod("setVirtualCameraCallback", Executor.class, cbIface);
            builder = setCb.invoke(builder, (Executor) Runnable::run, cb);

            return b.getMethod("build").invoke(builder);
        } catch (InvocationTargetException ite) {
            Throwable c = ite.getCause();
            out.append("buildCameraConfig 异常: ")
               .append(c == null ? "?" : c.getClass().getSimpleName() + " : " + c.getMessage())
               .append('\n');
            return null;
        } catch (Throwable t) {
            out.append("buildCameraConfig 失败: ").append(t).append('\n');
            return null;
        }
    }

    private static void registerVirtualCamera(Object vdev, Object config, StringBuilder out) {
        try {
            Class<?> iface = Class.forName("android.companion.virtual.IVirtualDevice");
            Method target = null;
            for (Method m : iface.getDeclaredMethods()) {
                if (m.getName().equals("registerVirtualCamera")) { target = m; break; }
            }
            if (target == null) { out.append("IVirtualDevice 上没有 registerVirtualCamera\n"); return; }
            target.setAccessible(true);
            Object r = target.invoke(vdev, config);
            out.append("registerVirtualCamera 返回: ").append(r).append('\n');
        } catch (InvocationTargetException ite) {
            Throwable c = ite.getCause();
            out.append("registerVirtualCamera 异常: ")
               .append(c == null ? "?" : c.getClass().getSimpleName() + " : " + c.getMessage())
               .append('\n');
        } catch (Throwable t) {
            out.append("registerVirtualCamera 失败: ").append(t).append('\n');
        }
    }

    // ------------------------------------------------------------------
    static class NullHandler implements InvocationHandler {
        private static final Object BINDER = newBinder();
        static Object newBinder() {
            try { return Binder.class.getDeclaredConstructor().newInstance(); }
            catch (Throwable t) { return null; }
        }
        @Override
        public Object invoke(Object proxy, Method method, Object[] args) {
            if ("asBinder".equals(method.getName())) return BINDER;
            Class<?> r = method.getReturnType();
            if (r == void.class) return null;
            if (r == boolean.class) return false;
            if (r == int.class) return 0;
            if (r == long.class) return 0L;
            return null;
        }
    }

    static class CameraCallbackHandler implements InvocationHandler {
        @Override
        public Object invoke(Object proxy, Method method, Object[] args) {
            Log.i(TAG, "[cameraCallback] " + method.getName()
                    + " 参数数=" + (args == null ? 0 : args.length));
            if ("onConfigureSession".equals(method.getName()) && args != null && args.length == 2) {
                Log.i(TAG, "[cameraCallback] 拿到 session 配置，可以开始喂帧了");
            }
            Class<?> r = method.getReturnType();
            if (r == void.class) return null;
            if (r == boolean.class) return false;
            if (r == int.class) return 0;
            if (r == long.class) return 0L;
            return null;
        }
    }
}
