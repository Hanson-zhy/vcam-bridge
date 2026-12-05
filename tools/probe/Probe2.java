import java.lang.reflect.Method;
import java.lang.reflect.InvocationTargetException;

/**
 * 虚拟相机权限探针 v2。
 *
 * 目标：
 *   1. 列出 IVirtualDevice 的方法，找到 camera 注册入口
 *   2. 试探 createVirtualDevice 是否被权限拦截
 *   3. 试探 IVirtualDevice.createVirtualCamera 是否被权限拦截
 *
 * 判据：SecurityException = 被权限挡；其它异常 = 权限已过，只是参数不对。
 */
public class Probe2 {

    static Object manager;

    public static void main(String[] args) {
        System.out.println("=== vcam 探针 v2 ===");
        System.out.println("uid=" + uid());
        if (!bind()) return;

        dumpMethods("android.companion.virtual.IVirtualDevice");
        dumpMethods("android.companion.virtual.camera.IVirtualCameraService");

        // 1) createVirtualDevice 权限试探
        attempt("android.companion.virtual.IVirtualDeviceManager", manager,
                "createVirtualDevice", new Class<?>[]{
                        Class.class, // 占位，下面按实际签名重填
                });

        // 直接用签名精确调用
        callWithDefaults("android.companion.virtual.IVirtualDeviceManager", manager, "createVirtualDevice");
    }

    static int uid() {
        try {
            Class<?> p = Class.forName("android.os.Process");
            Method m = p.getDeclaredMethod("myUid");
            m.setAccessible(true);
            return (Integer) m.invoke(null);
        } catch (Throwable t) { return -1; }
    }

    static boolean bind() {
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Method get = sm.getDeclaredMethod("getService", String.class);
            get.setAccessible(true);
            Object binder = get.invoke(null, "virtualdevice");
            if (binder == null) { System.out.println("!! 无 virtualdevice"); return false; }
            Class<?> stub = Class.forName("android.companion.virtual.IVirtualDeviceManager$Stub");
            Method asInterface = stub.getDeclaredMethod("asInterface", Class.forName("android.os.IBinder"));
            asInterface.setAccessible(true);
            manager = asInterface.invoke(null, binder);
            System.out.println("manager = " + manager);
            return manager != null;
        } catch (Throwable t) {
            System.out.println("!! bind 失败: " + t);
            return false;
        }
    }

    static void dumpMethods(String className) {
        System.out.println("\n=== " + className + " ===");
        try {
            Class<?> c = Class.forName(className);
            for (Method m : c.getDeclaredMethods()) {
                if (m.getName().startsWith("TRANSACTION_")) continue;
                StringBuilder sb = new StringBuilder("  " + m.getName() + "(");
                Class<?>[] ps = m.getParameterTypes();
                for (int i = 0; i < ps.length; i++) {
                    if (i > 0) sb.append(", ");
                    sb.append(ps[i].getSimpleName());
                }
                sb.append(")");
                System.out.println(sb);
            }
        } catch (Throwable t) {
            System.out.println("  !! 不可用: " + t);
        }
    }

    static void attempt(String cls, Object target, String name, Class<?>[] sig) {
        // 保留给未来用，当前走 callWithDefaults
    }

    /** 按声明签名调方法，基本类型给 0，引用类型给 null。 */
    static void callWithDefaults(String className, Object target, String name) {
        System.out.println("\n--- 调用 " + name + " ---");
        try {
            Class<?> c = Class.forName(className);
            Method target_m = null;
            for (Method m : c.getDeclaredMethods()) {
                if (m.getName().equals(name)) { target_m = m; break; }
            }
            if (target_m == null) { System.out.println("  没有该方法"); return; }

            Class<?>[] ps = target_m.getParameterTypes();
            Object[] args = new Object[ps.length];
            for (int i = 0; i < ps.length; i++) {
                Class<?> p = ps[i];
                if (p == int.class) args[i] = 0;
                else if (p == long.class) args[i] = 0L;
                else if (p == boolean.class) args[i] = false;
                else args[i] = null;
                System.out.println("    arg[" + i + "] " + p.getSimpleName() + " = " + args[i]);
            }

            target_m.setAccessible(true);
            try {
                Object r = target_m.invoke(target, args);
                System.out.println("  成功，返回: " + r);
            } catch (InvocationTargetException ite) {
                Throwable cause = ite.getCause();
                String cn = cause == null ? "null" : cause.getClass().getName();
                System.out.println("  异常: " + cn + " : " + (cause == null ? "" : cause.getMessage()));
                if (cn.contains("SecurityException")) {
                    System.out.println("  >>> 被权限拦截");
                } else {
                    System.out.println("  >>> 权限未拦截（参数/状态问题）");
                }
            }
        } catch (Throwable t) {
            System.out.println("  !! 反射失败: " + t);
        }
    }
}
