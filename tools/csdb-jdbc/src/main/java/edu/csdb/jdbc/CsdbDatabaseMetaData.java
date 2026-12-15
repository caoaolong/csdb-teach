package edu.csdb.jdbc;

import java.sql.DatabaseMetaData;
import java.sql.SQLException;

/** 最小 DatabaseMetaData：只回答驱动/产品基本信息，不提供 GUI 表目录浏览。 */
final class CsdbDatabaseMetaData {

    private CsdbDatabaseMetaData() {
    }

    static DatabaseMetaData create(String url) {
        return JdbcProxy.of(DatabaseMetaData.class, (proxy, method, args) -> {
            if (JdbcProxy.isObjectMethod(method)) {
                return JdbcProxy.handleObjectMethods(proxy, method, args);
            }
            switch (method.getName()) {
                case "getDatabaseProductName":
                    return "CSDB Teach";
                case "getDatabaseProductVersion":
                    return "4.x";
                case "getDriverName":
                    return "csdb-jdbc";
                case "getDriverVersion":
                    return "0.1.0";
                case "getJDBCMajorVersion":
                    return 4;
                case "getJDBCMinorVersion":
                    return 3;
                case "getURL":
                    return url;
                case "getUserName":
                    return "";
                case "isReadOnly":
                    return Boolean.FALSE;
                case "supportsTransactions":
                    return Boolean.TRUE;
                case "supportsResultSetType":
                    return args.length == 1 && (Integer) args[0] == java.sql.ResultSet.TYPE_FORWARD_ONLY;
                case "supportsResultSetConcurrency":
                    return args.length == 2
                            && (Integer) args[0] == java.sql.ResultSet.TYPE_FORWARD_ONLY
                            && (Integer) args[1] == java.sql.ResultSet.CONCUR_READ_ONLY;
                case "nullsAreSortedHigh", "nullsAreSortedLow":
                    return Boolean.FALSE;
                case "unwrap":
                    Class<?> iface = (Class<?>) args[0];
                    if (iface.isInstance(proxy)) return proxy;
                    throw new SQLException("不是 " + iface.getName() + " 的包装");
                case "isWrapperFor":
                    return ((Class<?>) args[0]).isInstance(proxy);
                default:
                    throw JdbcProxy.unsupported(method);
            }
        });
    }
}
