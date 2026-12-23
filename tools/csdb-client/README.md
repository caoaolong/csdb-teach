# csdb-client

终端客户端（类 mysql），连接已启动的 `csdbm --serve`。默认 `sql` 模式走终端 REPL；`--mode graphql` 改起本地 GraphiQL 网页并打开浏览器。

## 安装与运行

```bash
# 终端 1：启动后端（第一个参数是工作目录，--db 可选指定初始库）
./build/csdbm ./build --serve 18080 --db students

# 终端 2：客户端
cd tools/csdb-client
npm install
npm run build
node dist/cli.js
# 或
node dist/cli.js -h 127.0.0.1 -P 18080

# 一次性执行（不进 REPL，仅 SQL 模式）
node dist/cli.js -e "SHOW TABLES;"
node dist/cli.js -e "SELECT * FROM students WHERE id = 1;"

# GraphQL 网页（GraphiQL 本地页，自动打开浏览器；先起后端）
node dist/cli.js --mode graphql
node dist/cli.js --mode graphql -P 18080 -w 18083 --no-open

npm link   # 可选：全局命令 csdb-client
```

需要 Node.js >= 18。

## 用法

交互：

```
csdb> SELECT * FROM students WHERE id = 1;
+----+------------+------+...
| id | student_no | name |...
...
1 rows in set (0.012 sec)

csdb> exit
```

| 操作 | 说明 |
|------|------|
| `-m, --mode <sql\|graphql>` | 启动模式，默认 `sql`（终端 REPL）；`graphql` 起本地 GraphiQL 网页 |
| `-w, --web <n>` | GraphQL 网页端口（默认 18083） |
| `--no-open` | GraphQL 模式不打开浏览器 |
| `-e, --execute <sql>` | SQL 模式执行后退出；可多条，以 `;` 分隔；末尾分号可省略（GraphQL 模式不支持） |
| `;` | REPL 中结束并执行语句（支持多行） |
| `exit` / `quit` / `\q` | 退出 |
| `Ctrl+C` | 清空当前缓冲；空缓冲再按一次退出 |
| `Ctrl+D` | 退出 |

## 开发

```bash
npm run build
npm test
```
