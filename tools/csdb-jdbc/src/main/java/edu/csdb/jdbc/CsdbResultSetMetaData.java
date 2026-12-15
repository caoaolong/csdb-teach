package edu.csdb.jdbc;

import java.math.BigDecimal;
import java.sql.ResultSetMetaData;
import java.sql.SQLException;
import java.sql.Types;
import java.util.List;

/** 最小结果集元数据：列名来自 /sql 的 columns，类型按列名做教学级推断。 */
final class CsdbResultSetMetaData {

    private CsdbResultSetMetaData() {
    }

    static ResultSetMetaData create(List<String> columns) {
        return JdbcProxy.of(ResultSetMetaData.class, (proxy, method, args) -> {
            if (JdbcProxy.isObjectMethod(method)) {
                return JdbcProxy.handleObjectMethods(proxy, method, args);
            }
            String name = method.getName();
            switch (name) {
                case "getColumnCount":
                    return columns.size();
                case "getColumnLabel":
                case "getColumnName": {
                    int i = (Integer) args[0] - 1;
                    checkIndex(i, columns.size());
                    return columns.get(i);
                }
                case "getColumnType": {
                    int i = (Integer) args[0] - 1;
                    return inferType(columns.get(i));
                }
                case "getColumnTypeName": {
                    int type = inferType(columns.get((Integer) args[0] - 1));
                    return switch (type) {
                        case Types.BIGINT -> "BIGINT";
                        case Types.INTEGER -> "INTEGER";
                        case Types.DECIMAL -> "DECIMAL";
                        default -> "VARCHAR";
                    };
                }
                case "getColumnClassName": {
                    int type = inferType(columns.get((Integer) args[0] - 1));
                    return switch (type) {
                        case Types.BIGINT -> Long.class.getName();
                        case Types.INTEGER -> Integer.class.getName();
                        case Types.DECIMAL -> BigDecimal.class.getName();
                        default -> String.class.getName();
                    };
                }
                case "isNullable":
                    return ResultSetMetaData.columnNullableUnknown;
                case "isSigned":
                    return Boolean.TRUE;
                case "isReadOnly":
                    return Boolean.TRUE;
                case "isAutoIncrement", "isCurrency", "isWritable", "isDefinitelyWritable":
                    return Boolean.FALSE;
                case "getPrecision", "getScale", "getDisplaySize":
                    return 0;
                case "getSchemaName", "getCatalogName", "getTableName":
                    return "";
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

    private static void checkIndex(int i, int size) throws SQLException {
        if (i < 0 || i >= size) {
            throw new SQLException("列序号越界：" + (i + 1));
        }
    }

    private static int inferType(String label) {
        String n = label.toUpperCase();
        if (n.startsWith("COUNT") || n.equals("ID")) {
            return Types.BIGINT;
        }
        if (n.startsWith("AVG") || n.startsWith("SUM")) {
            return Types.DECIMAL;
        }
        if (n.equals("AGE") || n.equals("SCORE")) {
            return Types.INTEGER;
        }
        if (n.startsWith("MIN") || n.startsWith("MAX")) {
            // MIN/MAX 可能作用于文本列；无法仅从标签稳定判断时按字符串返回。
            if (n.contains("SCORE") || n.contains("AGE") || n.contains("ID")) {
                return Types.INTEGER;
            }
            return Types.VARCHAR;
        }
        return Types.VARCHAR;
    }
}
