package edu.csdb.jdbc;

import java.sql.Connection;
import java.sql.Driver;
import java.sql.DriverManager;
import java.sql.DriverPropertyInfo;
import java.sql.SQLException;
import java.sql.SQLFeatureNotSupportedException;
import java.util.Properties;
import java.util.logging.Logger;

/**
 * CSDB JDBC Driver。
 *
 * <p>URL：{@code jdbc:csdb://host:port}。驱动通过 csdbm 的 HTTP /sql 接口通信。</p>
 */
public final class CsdbDriver implements Driver {

    public static final int MAJOR = 0;
    public static final int MINOR = 1;

    static {
        try {
            DriverManager.registerDriver(new CsdbDriver());
        } catch (SQLException e) {
            throw new ExceptionInInitializerError(e);
        }
    }

    @Override
    public Connection connect(String url, Properties info) throws SQLException {
        if (!CsdbUrl.accepts(url)) {
            return null;
        }
        String base;
        try {
            base = CsdbUrl.httpBase(url);
        } catch (IllegalArgumentException e) {
            throw new SQLException(e.getMessage(), e);
        }

        CsdbConnectionHandler handler =
                new CsdbConnectionHandler(url, new CsdbHttpClient(base));
        Connection connection = JdbcProxy.of(Connection.class, handler);
        handler.setSelf(connection);
        return connection;
    }

    @Override
    public boolean acceptsURL(String url) {
        return CsdbUrl.accepts(url);
    }

    @Override
    public DriverPropertyInfo[] getPropertyInfo(String url, Properties info) {
        return new DriverPropertyInfo[0];
    }

    @Override
    public int getMajorVersion() {
        return MAJOR;
    }

    @Override
    public int getMinorVersion() {
        return MINOR;
    }

    @Override
    public boolean jdbcCompliant() {
        return false;
    }

    @Override
    public Logger getParentLogger() throws SQLFeatureNotSupportedException {
        throw new SQLFeatureNotSupportedException("csdb-jdbc 不使用 java.util.logging 父 logger");
    }
}
