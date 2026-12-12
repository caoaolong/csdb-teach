# csdb-client

终端 SQL 客户端（类 mysql），连接已启动的 `csdbm --serve`。

## 安装与运行

```bash
# 终端 1：启动后端
./build/csdbm ./build/students.csdb --serve 18080

# 终端 2：客户端
cd tools/csdb-client
npm install
npm run build
node dist/cli.js
# 或
node dist/cli.js -h 127.0.0.1 -P 18080

# 一次性执行（不进 REPL）
node dist/cli.js -e "SHOW TABLES;"
node dist/cli.js -e "SELECT * FROM students WHERE id = 1;"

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
| `-e, --execute <sql>` | 执行后退出；可多条，以 `;` 分隔；末尾分号可省略 |
| `;` | REPL 中结束并执行语句（支持多行） |
| `exit` / `quit` / `\q` | 退出 |
| `Ctrl+C` | 清空当前缓冲；空缓冲再按一次退出 |
| `Ctrl+D` | 退出 |

## 开发

```bash
npm run build
npm test
```
