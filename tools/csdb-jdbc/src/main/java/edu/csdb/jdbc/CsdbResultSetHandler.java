package edu.csdb.jdbc;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.math.BigDecimal;
import java.nio.charset.StandardCharsets;
import java.sql.ResultSet;
import java.sql.ResultSetMetaData;
import java.sql.SQLException;
import java.util.List;

/** 内存只读、前向 ResultSet。空 CSV 字段按 SQL NULL 处理。 */
final class CsdbResultSetHandler implements InvocationHandler {

    private final List<String> columns;
    private final List<List<String>> rows;
    private int rowIndex = -1;
    private boolean closed;
    private boolean wasNull;

    CsdbResultSetHandler(List<String> columns, List<List<String>> rows) {
        this.columns = columns;
        this.rows = rows;
    }

    private void checkOpen() throws SQLException {
        if (closed) {
            throw new SQLException("ResultSet 已关闭");
        }
    }

    private int columnIndex(Object key) throws SQLException {
        if (key instanceof Integer idx) {
            if (idx < 1 || idx > columns.size()) {
                throw new SQLException("列序号越界：" + idx);
            }
            return idx - 1;
        }
        String label = String.valueOf(key);
        for (int i = 0; i < columns.size(); i++) {
            if (columns.get(i).equalsIgnoreCase(label)) {
                return i;
            }
        }
        throw new SQLException("未知列名：" + label);
    }

    private String rawCell(Object key) throws SQLException {
        checkOpen();
        if (rowIndex < 0 || rowIndex >= rows.size()) {
            throw new SQLException("当前不在有效行，请先调用 next()");
        }
        int idx = columnIndex(key);
        List<String> row = rows.get(rowIndex);
        String value = idx < row.size() ? row.get(idx) : "";
        wasNull = value == null || value.isEmpty();
        return wasNull ? null : value;
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        if (JdbcProxy.isObjectMethod(method)) {
            return JdbcProxy.handleObjectMethods(proxy, method, args);
        }

        String name = method.getName();
        switch (name) {
            case "next":
                checkOpen();
                rowIndex++;
                wasNull = false;
                return rowIndex < rows.size();
            case "close":
                closed = true;
                return null;
            case "isClosed":
                return closed;
            case "wasNull":
                return wasNull;
            case "findColumn":
                return columnIndex(args[0]) + 1;
            case "getMetaData":
                return CsdbResultSetMetaData.create(columns);
            case "getRow":
                return rowIndex + 1;
            case "getType":
                return ResultSet.TYPE_FORWARD_ONLY;
            case "getConcurrency":
                return ResultSet.CONCUR_READ_ONLY;
            case "getFetchDirection":
                return ResultSet.FETCH_FORWARD;
            case "getFetchSize":
                return 0;
            case "getWarnings":
                return null;
            case "clearWarnings":
                return null;
            case "getString": {
                String v = rawCell(args[0]);
                return v;
            }
            case "getBoolean": {
                String v = rawCell(args[0]);
                if (v == null) return false;
                return "1".equals(v) || Boolean.parseBoolean(v);
            }
            case "getByte": {
                String v = rawCell(args[0]);
                return v == null ? (byte) 0 : Byte.parseByte(v.trim());
            }
            case "getShort": {
                String v = rawCell(args[0]);
                return v == null ? (short) 0 : Short.parseShort(v.trim());
            }
            case "getInt": {
                String v = rawCell(args[0]);
                if (v == null) return 0;
                return (int) Double.parseDouble(v.trim());
            }
            case "getLong": {
                String v = rawCell(args[0]);
                if (v == null) return 0L;
                return (long) Double.parseDouble(v.trim());
            }
            case "getFloat": {
                String v = rawCell(args[0]);
                return v == null ? 0f : Float.parseFloat(v.trim());
            }
            case "getDouble": {
                String v = rawCell(args[0]);
                return v == null ? 0d : Double.parseDouble(v.trim());
            }
            case "getBigDecimal": {
                String v = rawCell(args[0]);
                return v == null ? null : new BigDecimal(v.trim());
            }
            case "getBytes": {
                String v = rawCell(args[0]);
                return v == null ? null : v.getBytes(StandardCharsets.UTF_8);
            }
            case "getObject": {
                String v = rawCell(args[0]);
                if (v == null) {
                    return null;
                }
                try {
                    if (v.matches("-?\\d+")) {
                        long n = Long.parseLong(v);
                        return n >= Integer.MIN_VALUE && n <= Integer.MAX_VALUE ? (Object) (int) n : n;
                    }
                    if (v.matches("-?\\d+\\.\\d+")) {
                        return Double.parseDouble(v);
                    }
                } catch (NumberFormatException ignored) {
                    // 按字符串返回
                }
                return v;
            }
            case "unwrap":
                Class<?> iface = (Class<?>) args[0];
                if (iface.isInstance(proxy)) {
                    return proxy;
                }
                throw new SQLException("不是 " + iface.getName() + " 的包装");
            case "isWrapperFor":
                return ((Class<?>) args[0]).isInstance(proxy);
            default:
                throw JdbcProxy.unsupported(method);
        }
    }
}
