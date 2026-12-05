import java.lang.reflect.Method;
import java.lang.reflect.InvocationTargetException;

/**
 * 虚拟相机权限探针。
 *
 * 目的：判断普通进程（以及 root 进程）调用 VirtualDeviceManager 的
 * registerVirtualCamera 时，是卡在【权限】还是【参数】。
 *
 * 判据：
 *   SecurityException          → 权限没过，需要 signature/系统级
 *   NullPointerException 等    → 权限已过，只是参数不合法（说明这条路可行）
 *
 * 全部用反射实现，不依赖 android.jar，普通 javac 即可编译。
 */
public class Probe {

    private static Object binder;
    private static Object service;

    public static void main(String[] args) {
        System.out.println("=== vcam 虚拟相机权限探针 ===");
        System.out.println("uid=" + currentUid());

        if (!resolveService()) {
            return;
        }

        // 先看看这个接口上有哪些方法
        dumpMethods();

        // 逐个试探：哪些被权限挡住
        probe("registerVirtualCamera");
        probe("unregisterVirtualCamera");
        probe("createVirtualDevice");
        probe("getVirtualDevices");
    }

    private static int currentUid() {
        try {
            Class<?> p = Class.forName("android.os.Process");
            Method m = p.getDeclaredMethod("myUid");
            m.setAccessible(true);
            return (Integer) m.invoke(null);
        } catch (Throwable t) {
            return -1;
        }
    }

    private static boolean resolveService() {
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Method get = sm.getDeclaredMethod("getService", String.class);
            get.setAccessible(true);
            String svc = System.getProperty("vcam.service", "virtualdevice");
            System.out.println("尝试服务: " + svc);
            binder = get.invoke(null, svc);
            System.out.println("binder(virtual_device) = " + binder);
            if (binder == null) {
                System.out.println("!! 拿不到 virtual_device 服务");
                return false;
            }

            // IVirtualDeviceManager$Stub.asInterface
            Class<?> stub = Class.forName("android.companion.virtual.IVirtualDeviceManager$Stub");
            Method asInterface = stub.getDeclaredMethod("asInterface", Class.forName("android.os.IBinder"));
            asInterface.setAccessible(true);
            service = asInterface.invoke(null, binder);
            System.out.println("service = " + service);
            return service != null;
        } catch (Throwable t) {
            System.out.println("!! 解析服务失败: " + t);
            t.printStackTrace(System.out);
            return false;
        }
    }

    private static void dumpMethods() {
        System.out.println("\n=== IVirtualDeviceManager 方法 ===");
        try {
            Class<?> iface = Class.forName("android.companion.virtual.IVirtualDeviceManager");
            for (Method m : iface.getDeclaredMethods()) {
                if (m.getName().startsWith("TRANSACTION_")) continue;
                StringBuilder sb = new StringBuilder();
                sb.append(m.getReturnType().getSimpleName()).append(" ").append(m.getName()).append("(");
                Class<?>[] ps = m.getParameterTypes();
                for (int i = 0; i < ps.length; i++) {
                    if (i > 0) sb.append(", ");
                    sb.append(ps[i].getSimpleName());
                }
                sb.append(")");
                System.out.println("  " + sb);
            }
        } catch (Throwable t) {
            System.out.println("!! 列方法失败: " + t);
        }
    }

    /**
     * 用 null 参数调用目标方法，观察异常类型来判断权限关卡。
     */
    private static void probe(String name) {
        System.out.println("\n--- probe: " + name + " ---");
        try {
            Class<?> iface = Class.forName("android.companion.virtual.IVirtualDeviceManager");
            Method target = null;
            for (Method m : iface.getDeclaredMethods()) {
                if (m.getName().equals(name)) { target = m; break; }
            }
            if (target == null) {
                System.out.println("  (该接口没有这个方法)");
                return;
            }
            target.setAccessible(true);
            Object[] nullArgs = new Object[target.getParameterCount()];
            try {
                Object r = target.invoke(service, nullArgs);
                System.out.println("  调用成功，返回: " + r);
            } catch (InvocationTargetException ite) {
                Throwable cause = ite.getCause();
                String cn = cause == null ? "null" : cause.getClass().getName();
                System.out.println("  抛异常类型: " + cn);
                System.out.println("  消息: " + (cause == null ? "-" : cause.getMessage()));
                if ("java.lang.SecurityException".equals(cn)) {
                    System.out.println("  >>> 结论: 被权限拦截（需要系统级/签名）");
                } else {
                    System.out.println("  >>> 结论: 权限未拦截（异常来自参数校验，这条路通）");
                }
            }
        } catch (Throwable t) {
            System.out.println("  !! 反射失败: " + t);
        }
    }
}
