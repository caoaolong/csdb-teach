package edu.csdb.jdbc;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.sql.SQLFeatureNotSupportedException;

/**
 * JDBC 接口很大，而教学版第一刀只实现核心方法。
 * 用 JDK 动态代理把未实现方法统一转成明确的 SQLFeatureNotSupportedException。
 */
final class JdbcProxy {

    private JdbcProxy() {
    }

    @SuppressWarnings("unchecked")
    static <T> T of(Class<T> iface, InvocationHandler handler) {
        return (T) Proxy.newProxyInstance(
                iface.getClassLoader(),
                new Class<?>[]{iface},
                handler);
    }

    static Object handleObjectMethods(Object proxy, Method method, Object[] args) {
        return switch (method.getName()) {
            case "toString" -> proxy.getClass().getName() + "@"
                    + Integer.toHexString(System.identityHashCode(proxy));
            case "hashCode" -> System.identityHashCode(proxy);
            case "equals" -> proxy == args[0];
            default -> null;
        };
    }

    static boolean isObjectMethod(Method method) {
        return method.getDeclaringClass() == Object.class;
    }

    static SQLFeatureNotSupportedException unsupported(Method method) {
        return new SQLFeatureNotSupportedException(
                "csdb-jdbc 最小驱动暂不支持 " + method.getDeclaringClass().getSimpleName()
                        + "." + method.getName());
    }
}
