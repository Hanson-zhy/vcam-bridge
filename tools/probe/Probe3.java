import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.lang.reflect.Field;

/**
 * 把虚拟相机相关 @SystemApi 类的真实签名打印出来，
 * 用于手写 stub jar（这样应用代码可以正常编译，运行时用系统的真类）。
 */
public class Probe3 {

    static final String[] CLASSES = {
            "android.companion.virtual.VirtualDeviceManager",
            "android.companion.virtual.VirtualDevice",
            "android.companion.virtual.VirtualDeviceParams",
            "android.companion.virtual.VirtualDeviceParams$Builder",
            "android.companion.virtual.camera.VirtualCamera",
            "android.companion.virtual.camera.VirtualCameraConfig",
            "android.companion.virtual.camera.VirtualCameraConfig$Builder",
            "android.companion.virtual.camera.VirtualCameraCallback",
            "android.companion.virtual.camera.VirtualCameraStreamConfig",
            "android.companion.virtual.camera.VirtualCameraStreamConfig$Builder",
    };

    public static void main(String[] args) {
        for (String cn : CLASSES) {
            dump(cn);
        }
    }

    static String tn(Class<?> c) {
        if (c.isArray()) return tn(c.getComponentType()) + "[]";
        return c.getName();
    }

    static void dump(String name) {
        System.out.println("\n=== " + name + " ===");
        Class<?> c;
        try {
            c = Class.forName(name);
        } catch (Throwable t) {
            System.out.println("  !! 不存在: " + t);
            return;
        }
        System.out.println("  modifiers: " + java.lang.reflect.Modifier.toString(c.getModifiers()));
        if (c.getSuperclass() != null) System.out.println("  extends: " + c.getSuperclass().getName());

        for (Constructor<?> k : c.getDeclaredConstructors()) {
            StringBuilder sb = new StringBuilder("  <init>(");
            Class<?>[] ps = k.getParameterTypes();
            for (int i = 0; i < ps.length; i++) {
                if (i > 0) sb.append(", ");
                sb.append(tn(ps[i]));
            }
            sb.append(")");
            System.out.println(sb);
        }

        for (Method m : c.getDeclaredMethods()) {
            if (m.isSynthetic()) continue;
            StringBuilder sb = new StringBuilder("  ");
            sb.append(java.lang.reflect.Modifier.toString(m.getModifiers() & java.lang.reflect.Modifier.methodModifiers())).append(" ");
            sb.append(tn(m.getReturnType())).append(" ").append(m.getName()).append("(");
            Class<?>[] ps = m.getParameterTypes();
            for (int i = 0; i < ps.length; i++) {
                if (i > 0) sb.append(", ");
                sb.append(tn(ps[i]));
            }
            sb.append(")");
            System.out.println(sb);
        }

        for (Field f : c.getDeclaredFields()) {
            if (f.isSynthetic()) continue;
            System.out.println("  field " + tn(f.getType()) + " " + f.getName());
        }
    }
}
