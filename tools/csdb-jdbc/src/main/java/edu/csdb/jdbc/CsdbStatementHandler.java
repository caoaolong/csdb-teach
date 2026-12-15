package edu.csdb.jdbc;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;

/** 最小 Statement：查询返回内存 ResultSet，DML 按服务端单行写入模型返回 1。 */
final class CsdbStatementHandler implements InvocationHandler {

    private final CsdbConnectionHandler conn;
    private final java.sql.Connection connectionProxy;

    private ResultSet currentRs;
    private int updateCount = -1;
    private boolean closed;
    private int queryTimeout;
    private int maxRows;

    CsdbStatementHandler(CsdbConnectionHandler conn, java.sql.Connection connectionProxy) {
        this.conn = conn;
        this.connectionProxy = connectionProxy;
    }

    private void checkOpen() throws SQLException {
        if (closed) {
            throw new SQLException("Statement 已关闭");
        }
        conn.checkOpen();
    }

    private ResultSet resultSet(SqlResponse response) {
        return JdbcProxy.of(ResultSet.class,
                new CsdbResultSetHandler(response.columns, response.rows));
    }

    private int inferredUpdateCount(String sql, SqlResponse response) {
        String kw = CsdbConnectionHandler.firstKeyword(sql);
        if (kw.equals("INSERT") || kw.equals("UPDATE") || kw.equals("DELETE")) {
            // 当前服务端只支持按主键写一行，成功时固定影响 1 行。
            return 1;
        }
        if (response.count > 0 && (kw.equals("INSERT") || kw.equals("UPDATE") || kw.equals("DELETE"))) {
            return response.count;
        }
        return 0;
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        if (JdbcProxy.isObjectMethod(method)) {
            return JdbcProxy.handleObjectMethods(proxy, method, args);
        }

        String name = method.getName();
        switch (name) {
            case "executeQuery": {
                checkOpen();
                closeCurrentRs();
                updateCount = -1;
                SqlResponse r = conn.execute((String) args[0]);
                if (!r.hasResultSet()) {
                    throw new SQLException("该 SQL 不返回结果集，请使用 executeUpdate/execute：" + args[0]);
                }
                currentRs = resultSet(r);
                return currentRs;
            }
            case "executeUpdate": {
                checkOpen();
                closeCurrentRs();
                String sql = (String) args[0];
                SqlResponse r = conn.execute(sql);
                if (r.hasResultSet()) {
                    throw new SQLException("查询语句不能调用 executeUpdate，请使用 executeQuery");
                }
                updateCount = inferredUpdateCount(sql, r);
                return updateCount;
            }
            case "execute": {
                checkOpen();
                closeCurrentRs();
                String sql = (String) args[0];
                SqlResponse r = conn.execute(sql);
                if (r.hasResultSet()) {
                    currentRs = resultSet(r);
                    updateCount = -1;
                    return Boolean.TRUE;
                }
                currentRs = null;
                updateCount = inferredUpdateCount(sql, r);
                return Boolean.FALSE;
            }
            case "getResultSet":
                checkOpen();
                return currentRs;
            case "getUpdateCount":
                checkOpen();
                return updateCount;
            case "getMoreResults":
                checkOpen();
                closeCurrentRs();
                updateCount = -1;
                return Boolean.FALSE;
            case "getConnection":
                return connectionProxy;
            case "close":
                closeCurrentRs();
                closed = true;
                return null;
            case "isClosed":
                return closed;
            case "setMaxRows":
                maxRows = (Integer) args[0];
                return null;
            case "getMaxRows":
                return maxRows;
            case "setQueryTimeout":
                queryTimeout = (Integer) args[0];
                return null;
            case "getQueryTimeout":
                return queryTimeout;
            case "setFetchSize", "setFetchDirection", "setEscapeProcessing", "setCursorName":
                return null;
            case "getFetchSize":
                return 0;
            case "getFetchDirection":
                return ResultSet.FETCH_FORWARD;
            case "getResultSetType":
                return ResultSet.TYPE_FORWARD_ONLY;
            case "getResultSetConcurrency":
                return ResultSet.CONCUR_READ_ONLY;
            case "getWarnings":
                return null;
            case "clearWarnings":
                return null;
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

    private void closeCurrentRs() throws SQLException {
        if (currentRs != null) {
            currentRs.close();
            currentRs = null;
        }
    }
}
