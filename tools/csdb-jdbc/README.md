# csdb-jdbc

教学版 CSDB 的最小 JDBC 驱动。驱动不实现数据库私有线协议，而是通过 csdbm 已有的 HTTP `POST /sql` 接口执行 SQL，因此不需要修改 C 存储引擎、WAL 或文件格式。

- JDK：17+
- 构建：Maven，或直接 `javac`
- JDBC URL：`jdbc:csdb://127.0.0.1:18080`
- 也支持显式 HTTP 写法：`jdbc:csdb:http://127.0.0.1:18080`

> 当前 csdbm 启动时已经绑定一个 `.csdb` 文件，URL 中的路径不用于服务端选库。

## 快速开始

先启动服务：

```powershell
.\build\csdbm.exe .\build\students.csdb --serve 18080
```

构建并安装驱动：

```powershell
cd tools\csdb-jdbc
mvn -DskipTests package
mvn install
```

Maven 坐标：

```xml
<dependency>
  <groupId>edu.csdb</groupId>
  <artifactId>csdb-jdbc</artifactId>
  <version>0.1.0</version>
</dependency>
```

驱动通过 `META-INF/services/java.sql.Driver` 自动注册，普通 JDBC 代码无需 `Class.forName`：

```java
import java.sql.*;

public class Demo {
    public static void main(String[] args) throws Exception {
        try (Connection conn = DriverManager.getConnection(
                "jdbc:csdb://127.0.0.1:18080");
             Statement st = conn.createStatement();
             ResultSet rs = st.executeQuery(
                     "SELECT id, name, score FROM students WHERE score >= 60 ORDER BY score DESC LIMIT 10")) {

            while (rs.next()) {
                System.out.println(
                        rs.getLong("id") + "," +
                        rs.getString("name") + "," +
                        rs.getInt("score"));
            }
        }
    }
}
```

更新与事务：

```java
try (Connection conn = DriverManager.getConnection("jdbc:csdb://127.0.0.1:18080");
     Statement st = conn.createStatement()) {

    conn.setAutoCommit(false);
    st.executeUpdate("INSERT INTO students VALUES (...)");
    conn.rollback(); // 或 conn.commit();
}
```

## 已实现范围

- `DriverManager` 自动注册与 `jdbc:csdb:` URL 解析。
- `Connection`：
  - `createStatement()`
  - `setAutoCommit / getAutoCommit`
  - `commit / rollback`
  - `close / isClosed / isValid`
  - 最小 `DatabaseMetaData` 产品与驱动信息。
- `Statement`：
  - `executeQuery`
  - `executeUpdate`
  - `execute`
  - `getResultSet / getUpdateCount / getMoreResults`
- `ResultSet`：
  - `next / close / wasNull / findColumn`
  - `getString / getInt / getLong / getDouble / getBigDecimal / getObject`
  - `ResultSetMetaData` 列名和教学级类型推断。
- 事务映射：
  - 每个 JDBC 连接生成独立 `session` id，随 `/sql` 请求发往服务端，连接之间的事务句柄互不串扰。
  - `autoCommit=false` 后，第一条 INSERT/UPDATE/DELETE 前懒发送 `BEGIN`。
  - `commit()` / `rollback()` 映射为服务端 `COMMIT` / `ROLLBACK`。
  - 关闭未提交连接时尽力回滚。
  - 也允许直接执行 `BEGIN/COMMIT/ROLLBACK`。

当前服务端写入只支持按主键插入、更新、删除单行，因此成功的 INSERT/UPDATE/DELETE 返回更新计数 `1`；DDL 和事务语句返回 `0`。

## 明确不支持

第一版目标是让普通 Java 程序和教学 demo 跑通，以下能力会抛出 `SQLFeatureNotSupportedException` 或保持最小实现：

- `PreparedStatement` 参数绑定、批处理和自增主键回填。
- 连接池、XA、保存点、事务隔离级别协商。
- `DatabaseMetaData` 的表/列目录浏览，因此 DBeaver/DataGrip 的图形化对象树暂不完整。
- 可滚动、可更新、服务端游标和多结果集。
- 日期/时间、二进制、数组、自定义类型；当前行协议以文本和数字为主。

协议中空 CSV 字段按 SQL `NULL` 处理；由于服务端目前不能区分“空字符串”和 `NULL`，文本空值会读取为 `null`。

## 冒烟测试

一键脚本会构建 C 服务、导入 1 行示例库、编译驱动和 `JdbcSmoke`，并验证查询、更新、提交和回滚：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\jdbc-smoke.ps1 -Port 18130
```

也可以在已启动的服务上直接运行：

```powershell
cd tools\csdb-jdbc
mvn -DskipTests package
javac -cp target\csdb-jdbc-0.1.0.jar -d target\test-classes src\test\java\edu\csdb\jdbc\JdbcSmoke.java
java -cp "target\csdb-jdbc-0.1.0.jar;target\test-classes" edu.csdb.jdbc.JdbcSmoke http://127.0.0.1:18080
```
