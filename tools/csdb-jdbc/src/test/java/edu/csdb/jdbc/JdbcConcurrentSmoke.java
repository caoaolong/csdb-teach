package edu.csdb.jdbc;

import java.sql.Connection;
import java.sql.DriverManager;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/**
 * 双连接并发冒烟：验证 JDBC 两个事务连接在服务端真实等锁、提交唤醒和死锁回滚。
 *
 * <p>用法：{@code java edu.csdb.jdbc.JdbcConcurrentSmoke http://127.0.0.1:18093}</p>
 */
public final class JdbcConcurrentSmoke {

    private JdbcConcurrentSmoke() {
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 1) {
            throw new IllegalArgumentException("缺少 csdbm 地址");
        }
        String url = "jdbc:csdb:" + args[0].replaceAll("/+$", "");

        try (Connection setup = DriverManager.getConnection(url);
             Connection ca = DriverManager.getConnection(url);
             Connection cb = DriverManager.getConnection(url);
             Connection cc = DriverManager.getConnection(url)) {

            try (Statement st = setup.createStatement()) {
                try {
                    st.execute("DROP TABLE jdbc_concurrent");
                } catch (SQLException ignored) {
                    // 首次运行表不存在
                }
                check(st.executeUpdate("CREATE TABLE jdbc_concurrent") == 0, "建表失败");
                for (int id = 1; id <= 30; id++) {
                    check(st.executeUpdate(insert(id, id == 1 ? 90 : 60)) == 1,
                            "插入基础行失败 id=" + id);
                }
            }

            ca.setAutoCommit(false);
            cb.setAutoCommit(false);
            try (Statement sa = ca.createStatement();
                 Statement sb = cb.createStatement();
                 Statement sc = cc.createStatement()) {

                // 1) B 等 A 持有的页锁；A 提交后 B 被唤醒并成功（不依赖客户端重试）
                check(sa.executeUpdate("UPDATE jdbc_concurrent SET score = 41 WHERE id = 1") == 1,
                        "A 更新 id=1 失败");
                AtomicReference<Throwable> bError = new AtomicReference<>();
                AtomicInteger bRows = new AtomicInteger(-1);
                CountDownLatch bDone = new CountDownLatch(1);
                Thread tb = new Thread(() -> {
                    try {
                        bRows.set(sb.executeUpdate(
                                "UPDATE jdbc_concurrent SET score = 42 WHERE id = 1"));
                    } catch (Throwable t) {
                        bError.set(t);
                    } finally {
                        bDone.countDown();
                    }
                }, "jdbc-waiter");
                tb.start();
                Thread.sleep(250);
                check(bDone.getCount() == 1, "B 应处于等锁状态而不是立即失败");
                try (ResultSet rs = sc.executeQuery(
                        "SELECT score FROM jdbc_concurrent WHERE id = 30")) {
                    check(rs.next() && rs.getInt(1) == 60, "等待期间其它连接读取其它页应正常");
                }
                ca.commit();
                check(bDone.await(3, TimeUnit.SECONDS), "A 提交后 B 应在超时前被唤醒");
                if (bError.get() != null) {
                    throw new IllegalStateException("JDBC CONCURRENT FAIL: 等待者异常", bError.get());
                }
                check(bRows.get() == 1, "等待者更新行数应为 1");
                cb.commit();
                try (ResultSet rs = sc.executeQuery(
                        "SELECT score FROM jdbc_concurrent WHERE id = 1")) {
                    check(rs.next() && rs.getInt(1) == 42, "提交后应看到 B 写入的 42");
                }

                // 2) 死锁：A 持 id=1 要 id=30，B 持 id=30 要 id=1；后到者 B 成为牺牲者
                check(sa.executeUpdate("UPDATE jdbc_concurrent SET score = 51 WHERE id = 1") == 1,
                        "A 更新 id=1 失败");
                check(sb.executeUpdate("UPDATE jdbc_concurrent SET score = 52 WHERE id = 30") == 1,
                        "B 更新 id=30 失败");
                AtomicReference<Throwable> aError = new AtomicReference<>();
                AtomicInteger aRows = new AtomicInteger(-1);
                CountDownLatch aDone = new CountDownLatch(1);
                Thread ta = new Thread(() -> {
                    try {
                        aRows.set(sa.executeUpdate(
                                "UPDATE jdbc_concurrent SET score = 53 WHERE id = 30"));
                    } catch (Throwable t) {
                        aError.set(t);
                    } finally {
                        aDone.countDown();
                    }
                }, "jdbc-deadlock-waiter");
                ta.start();
                Thread.sleep(250);
                check(aDone.getCount() == 1, "A 应处于等锁状态");
                boolean deadlock = false;
                try {
                    sb.executeUpdate("UPDATE jdbc_concurrent SET score = 54 WHERE id = 1");
                } catch (SQLException ex) {
                    deadlock = String.valueOf(ex.getMessage()).contains("死锁");
                }
                check(deadlock, "B 应收到死锁错误");
                check(aDone.await(3, TimeUnit.SECONDS), "牺牲者回滚后 A 应被唤醒");
                if (aError.get() != null) {
                    throw new IllegalStateException("JDBC CONCURRENT FAIL: A 等锁异常", aError.get());
                }
                check(aRows.get() == 1, "A 被唤醒后应更新成功");
                ca.commit();
                try (ResultSet rs = sc.executeQuery(
                        "SELECT score FROM jdbc_concurrent WHERE id = 1")) {
                    check(rs.next() && rs.getInt(1) == 51, "id=1 应为 A 写入的 51");
                }
                try (ResultSet rs = sc.executeQuery(
                        "SELECT score FROM jdbc_concurrent WHERE id = 30")) {
                    check(rs.next() && rs.getInt(1) == 53, "id=30 应为 A 写入的 53（B 已回滚）");
                }
            }

            try (Statement st = setup.createStatement()) {
                check(st.executeUpdate("DROP TABLE jdbc_concurrent") == 0, "删表失败");
            }
            System.out.println(
                    "JDBC CONCURRENT SMOKE OK: real wait/commit wakeup/deadlock victim rollback");
        }
    }

    private static String insert(int id, int score) {
        return "INSERT INTO jdbc_concurrent VALUES (" + id + ", 'S" + id + "', 'n" + id
                + "', '1', 20, 'm', 'g', 'c', " + score
                + ", 'jdc" + id + "@example.com', '1380000" + id + "')";
    }

    private static void check(boolean condition, String message) {
        if (!condition) {
            throw new IllegalStateException("JDBC CONCURRENT FAIL: " + message);
        }
    }
}