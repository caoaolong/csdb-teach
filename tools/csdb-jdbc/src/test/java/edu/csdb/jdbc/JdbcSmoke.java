package edu.csdb.jdbc;

import java.sql.Connection;
import java.sql.DriverManager;
import java.sql.ResultSet;
import java.sql.ResultSetMetaData;
import java.sql.Statement;

/**
 * 无 JUnit 依赖的 JDBC 冒烟程序。
 *
 * <p>用法：{@code java edu.csdb.jdbc.JdbcSmoke http://127.0.0.1:18093}</p>
 */
public final class JdbcSmoke {

    private JdbcSmoke() {
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 1) {
            throw new IllegalArgumentException("缺少 csdbm 地址，例如 http://127.0.0.1:18093");
        }
        String url = "jdbc:csdb:" + args[0].replaceAll("/+$", "");

        try (Connection conn = DriverManager.getConnection(url);
             Statement st = conn.createStatement()) {

            executeIgnoringError(st, "DROP TABLE jdbc_smoke");
            mustUpdate(st, "CREATE TABLE jdbc_smoke", 0);

            mustUpdate(st, insert(9001, "alice", 91), 1);

            try (ResultSet rs = st.executeQuery(
                    "SELECT name, score FROM jdbc_smoke WHERE id = 9001")) {
                ResultSetMetaData md = rs.getMetaData();
                check(md.getColumnCount() == 2, "结果应有 2 列");
                check("name".equalsIgnoreCase(md.getColumnLabel(1)), "第一列应为 name");
                check(rs.next(), "应查到 9001");
                check("alice".equals(rs.getString(1)), "name 应为 alice");
                check(rs.getInt(2) == 91, "score 应为 91");
                check(!rs.next(), "不应有第二行");
            }

            mustUpdate(st, "UPDATE jdbc_smoke SET score = 95 WHERE id = 9001", 1);
            try (ResultSet rs = st.executeQuery(
                    "SELECT score FROM jdbc_smoke WHERE id = 9001")) {
                check(rs.next() && rs.getInt(1) == 95, "UPDATE 后分数应为 95");
            }

            conn.setAutoCommit(false);
            mustUpdate(st, insert(9002, "rolled-back", 1), 1);
            conn.rollback();
            checkCount(st, 9002, 0, "ROLLBACK 后 9002 应不存在");

            mustUpdate(st, insert(9003, "committed", 2), 1);
            conn.commit();
            checkCount(st, 9003, 1, "COMMIT 后 9003 应存在");
            conn.setAutoCommit(true);

            mustUpdate(st, "DELETE FROM jdbc_smoke WHERE id = 9001", 1);
            checkCount(st, 9001, 0, "DELETE 后 9001 应不存在");

            mustUpdate(st, "DROP TABLE jdbc_smoke", 0);
            System.out.println("JDBC SMOKE OK: query/update/transaction/delete");
        }
    }

    private static String insert(int id, String name, int score) {
        return "INSERT INTO jdbc_smoke VALUES (" + id + ", 'S" + id + "', '" + name
                + "', '1', 20, 'm', 'g', 'c', " + score
                + ", 'jd@example.com', '1380000" + id + "')";
    }

    private static void mustUpdate(Statement st, String sql, int expected) throws Exception {
        int actual = st.executeUpdate(sql);
        check(actual == expected, "更新计数应为 " + expected + "，实际 " + actual + "：" + sql);
    }

    private static void checkCount(Statement st, int id, int expected, String message)
            throws Exception {
        try (ResultSet rs = st.executeQuery(
                "SELECT COUNT(*) FROM jdbc_smoke WHERE id = " + id)) {
            check(rs.next(), "COUNT 应返回一行");
            check(rs.getInt(1) == expected, message + "，实际 count=" + rs.getInt(1));
        }
    }

    private static void executeIgnoringError(Statement st, String sql) {
        try {
            st.execute(sql);
        } catch (Exception ignored) {
            // 首次运行时表不存在
        }
    }

    private static void check(boolean condition, String message) {
        if (!condition) {
            throw new IllegalStateException("JDBC SMOKE FAIL: " + message);
        }
    }
}
