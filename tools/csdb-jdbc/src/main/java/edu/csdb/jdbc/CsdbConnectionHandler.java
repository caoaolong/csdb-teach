package edu.csdb.jdbc;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.sql.Connection;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;

/**
 * 最小连接：把 JDBC 事务方法映射为服务端 BEGIN/COMMIT/ROLLBACK。
 * DML 在 autoCommit=false 时懒开启事务。
 */
final class CsdbConnectionHandler implements InvocationHandler {

    final CsdbHttpClient client;
    private final String url;
    /** 每个 JDBC 连接一个会话 id：服务端按它挂事务句柄，连接间事务互不串。 */
    private final String sessionId = "jdbc-" + java.util.UUID.randomUUID();
    private Connection self;

    private boolean closed;
    private boolean autoCommit = true;
    private boolean txnActive;
    private boolean readOnly;

    CsdbConnectionHandler(String url, CsdbHttpClient client) {
        this.url = url;
        this.client = client;
    }

    void setSelf(Connection self) {
        this.self = self;
    }

    boolean isClosed() {
        return closed;
    }

    /** 执行 SQL，并维护懒事务和显式事务关键字状态。 */
    SqlResponse execute(String sql) throws SQLException {
        checkOpen();
        if (sql == null || sql.isBlank()) {
            throw new SQLException("SQL 不能为空");
        }

        String keyword = firstKeyword(sql);
        try {
            if (!autoCommit && isDml(keyword) && !txnActive) {
                SqlResponse begin = client.postSql("BEGIN", sessionId);
                if (!begin.ok) {
                    throw new SQLException("开启事务失败：" + begin.error);
                }
                txnActive = true;
            }

            SqlResponse response = client.postSql(sql, sessionId);
            if (!response.ok) {
                if (response.error != null && response.error.contains("事务已回滚")) {
                    txnActive = false;
                }
                throw new SQLException(response.error != null
                        ? response.error : "SQL 执行失败，服务端未返回错误信息");
            }

            switch (keyword) {
                case "BEGIN", "START" -> txnActive = true;
                case "COMMIT" -> txnActive = false;
                case "ROLLBACK" -> txnActive = false;
                default -> {
                }
            }
            return response;
        } catch (InterruptedException ex) {
            Thread.currentThread().interrupt();
            throw new SQLException("调用 csdbm 被中断", ex);
        } catch (java.io.IOException ex) {
            throw new SQLException("无法连接 csdbm：" + ex.getMessage(), ex);
        }
    }

    private void commitInternal() throws SQLException {
        if (!txnActive) {
            return;
        }
        SqlResponse r = execute("COMMIT");
        if (!r.ok) {
            throw new SQLException("COMMIT 失败：" + r.error);
        }
        txnActive = false;
    }

    private void rollbackInternal() throws SQLException {
        if (!txnActive) {
            return;
        }
        try {
            SqlResponse r = client.postSql("ROLLBACK", sessionId);
            if (!r.ok) {
                throw new SQLException("ROLLBACK 失败：" + r.error);
            }
        } catch (Exception ignored) {
            // 关闭连接时尽力回滚；进程退出或网络中断由服务端崩溃恢复处理。
        } finally {
            txnActive = false;
        }
    }

    void checkOpen() throws SQLException {
        if (closed) {
            throw new SQLException("连接已关闭");
        }
    }

    static String firstKeyword(String sql) {
        String s = sql.trim();
        int i = 0;
        while (i < s.length() && Character.isLetterOrDigit(s.charAt(i))) {
            i++;
        }
        return i == 0 ? "" : s.substring(0, i).toUpperCase();
    }

    private static boolean isDml(String keyword) {
        return keyword.equals("INSERT") || keyword.equals("UPDATE") || keyword.equals("DELETE");
    }

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        if (JdbcProxy.isObjectMethod(method)) {
            return JdbcProxy.handleObjectMethods(proxy, method, args);
        }

        String name = method.getName();
        switch (name) {
            case "createStatement":
                checkOpen();
                return JdbcProxy.of(java.sql.Statement.class,
                        new CsdbStatementHandler(this, self));
            case "prepareStatement":
            case "prepareCall":
                throw new SQLFeatureNotSupportedException(
                        "最小驱动暂不支持预编译语句，请使用 Statement 拼接字面量");
            case "nativeSQL":
                return args[0];
            case "setAutoCommit":
                checkOpen();
                boolean next = (Boolean) args[0];
                if (autoCommit && !next) {
                    autoCommit = false;
                } else if (!autoCommit && next) {
                    commitInternal();
                    autoCommit = true;
                }
                return null;
            case "getAutoCommit":
                checkOpen();
                return autoCommit;
            case "commit":
                checkOpen();
                if (autoCommit) {
                    throw new SQLException("autoCommit=true 时不能显式 commit");
                }
                commitInternal();
                return null;
            case "rollback":
                checkOpen();
                if (autoCommit) {
                    throw new SQLException("autoCommit=true 时不能显式 rollback");
                }
                rollbackInternal();
                return null;
            case "close":
                if (!closed) {
                    rollbackInternal();
                    closed = true;
                }
                return null;
            case "isClosed":
                return closed;
            case "isValid":
                return !closed;
            case "getMetaData":
                return CsdbDatabaseMetaData.create(url);
            case "setReadOnly":
                this.readOnly = (Boolean) args[0];
                return null;
            case "isReadOnly":
                return readOnly;
            case "getTransactionIsolation":
                return Connection.TRANSACTION_READ_COMMITTED;
            case "setTransactionIsolation":
                if ((Integer) args[0] != Connection.TRANSACTION_READ_COMMITTED
                        && (Integer) args[0] != Connection.TRANSACTION_SERIALIZABLE) {
                    throw new SQLFeatureNotSupportedException("仅接受教学版默认隔离级别");
                }
                return null;
            case "getCatalog":
            case "getSchema":
                return null;
            case "setCatalog", "setSchema":
                return null;
            case "getWarnings":
                return null;
            case "clearWarnings":
                return null;
            case "getNetworkTimeout":
                return 30_000;
            case "abort":
                closed = true;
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
}
