# csdb-teach

教学用的小型关系数据库：从 4KB 页、B+ 树索引、WAL 一直做到 SQL / GraphQL 接口，配套终端客户端、二进制文件查看器和数据生成器。C11 写引擎，Node.js 写工具。

当前版本 **v4**：单文件多表（`CSDBD004`），索引内嵌在数据文件里，页级校验和 + 预写日志。

## 目录结构

```
main.c                  CLI 入口：import / index / --serve
inc/                    头文件
  parser/               SQL 词法与语法、GraphQL 解析、语句结构
  executor/             执行器（点查、范围、扫描、更新、删除、插入）
  storage/              page / pager / record / btree / catalog / wal / engine / index
  command/              HTTP 服务、CSV 导入
src/                    对应实现
scripts/
  regress.ps1           全链路回归（构建 → 导入 → serve → SQL/GraphQL → fm）
  import.sql            SQLite 风格的表结构参考（教学对照用）
third_party/
  mongoose/             HTTP 服务（单文件 C 库）
  compat/               MinGW 缺的 alloca.h
tools/
  csdb-client/          终端 SQL 客户端 + 本地 GraphiQL 网页
  csdb-fm/              文件格式 TUI 查看器（页 / 记录 / B+ 树 / 布局）
  csdb-gd/              faker 造数，导出 CSV
build/                  构建产物与样例库（已 gitignore）
```

## 构建

需要 `gcc` + `make`（Windows 上可用 Cygwin / MinGW / MSYS2；MinGW 会额外链接 `ws2_32`）：

```bash
make          # 产出 build/csdbm.exe
make clean    # 只删构建产物，保留 *.csv / *.csdb / *.csdb-wal
```

工具需要 Node.js >= 18：

```bash
cd tools/csdb-client && npm install && npm run build
cd tools/csdb-fm     && npm install && npm run build
cd tools/csdb-gd     && npm install && npm run build
```

## 快速开始

```bash
# 1. 导入 CSV（首个参数是源文件，第二个是库，第三个可选表名；表已存在则报错）
./build/csdbm.exe build/students.csv import build/students.csdb
./build/csdbm.exe build/other.csv    import build/students.csdb courses   # 追加第二张表

# 2. 重建 B+ 树索引（索引损坏或手工改过数据文件后）
./build/csdbm.exe build/students.csdb index

# 3. 起 HTTP 服务（启动时先重放 <库>.csdb-wal）
./build/csdbm.exe build/students.csdb --serve 18080
```

CSV 需要 11 列、首行表头：`id,student_no,name,gender,age,major,grade,course,score,email,phone`。没有现成数据可以用 `tools/csdb-gd` 生成。

### 客户端

```bash
cd tools/csdb-client

node dist/cli.js -P 18080                          # 交互 REPL（类 mysql）
node dist/cli.js -P 18080 -e "SHOW TABLES;"        # 一次性执行
node dist/cli.js --mode graphql -P 18080           # 起本地 GraphiQL 网页并打开浏览器
node dist/cli.js --mode graphql --no-open -w 18083 # 指定网页端口，不自动开浏览器
```

### 看文件

```bash
node tools/csdb-fm/dist/cli.js build/students.csdb           # TUI：元数据 / 页 / 记录 / 详情 / 索引 / 布局
node tools/csdb-fm/dist/cli.js --meta build/students.csdb    # 库头 + 表块 + 页统计
node tools/csdb-fm/dist/cli.js --lookup 500 build/students.csdb  # B+ 树下探路径
```

格式细节见 [`tools/csdb-fm/README.md`](tools/csdb-fm/README.md)。

## HTTP 接口

| 方法 | 路径 | 说明 |
| ---- | ---- | ---- |
| GET | `/health` | `{"ok":1,"service":"csdb"}` |
| POST | `/sql` | `{"sql":"SELECT * FROM students WHERE id = 1"}` |
| POST | `/graphql` | `{"query":"...","variables":{...}}` |

```bash
curl -s http://127.0.0.1:18080/health
curl -s -X POST http://127.0.0.1:18080/sql \
  -H "Content-Type: application/json" \
  -d '{"sql":"SELECT id,name,score FROM students WHERE score >= 90 LIMIT 3"}'
```

`/sql` 返回 `{"ok":1,"columns":[...],"rows":["1,张三,95", ...],"count":n}`；失败返回 `{"ok":0,"error":"..."}`。

## SQL 能力边界

| 语句 | 支持范围 |
| ---- | ---- |
| `SELECT` | `SELECT 列清单\|* FROM 表 [WHERE …] [ORDER BY 列 [DESC]] [LIMIT n]`；`WHERE` 支持 `id = / BETWEEN / >= > <= <`，非 id 列支持 `= >= > <= <`（走扫描，不支持 `BETWEEN`）；最多两个谓词，用 `AND` / `OR` 连接 |
| `INSERT` | `INSERT INTO 表 VALUES (11 个值)`，必须给全 11 列 |
| `UPDATE` | `UPDATE 表 SET 单列 = 值 WHERE id = N`（一次只能改一列） |
| `DELETE` | `DELETE FROM 表 WHERE id = N`（按 id 删除，槽位回收进空闲链） |
| `SHOW` | `SHOW DATABASES`（当前文件即一个库）、`SHOW TABLES` |
| `CREATE / DROP` | `CREATE TABLE 表名`、`DROP TABLE 表名`；表名限字母数字下划线、1–31 字符，单库最多 32 张表 |
| `DESCRIBE` | `DESCRIBE 表`，返回固定 11 列的类型 |

**所有表共用同一套行结构**：280B 定长、11 列学生表字段（`id` 为 bigint 主键）。`CREATE TABLE` 只建表名不建列，这是刻意的教学简化。

## GraphQL 能力边界

- 查询：`student(id: N)` 点查；`students(id|first|minId|maxId)` 列表；**任意表名也可作列表根字段**（如 `courses(first: 10) { ... }`），或用 `table` 参数指定表。
- 变更：`insertStudent(... 11 个字段 ...)`、`updateStudent(id, 列...)`、`deleteStudent(id)`。
- 不支持嵌套字段、别名、单请求多根字段；`variables` 只支持标量。
- 示例：

```graphql
{ student(id: 500) { id name score } }
```

## 文件格式（v4）

```
page 0        32B 页头 + 40B 库头（CSDBD004 / version=4 / 表数 / 目录页号 / 库级空闲页链）
目录页        32B 页头 + N × 40B 槽（表名 32B + 表块页号）
表块页        每表一个：32B 页头 + 56B 表头（CSDBTBL1）+ 32B 表名
数据页        32B 页头 + 14 × 280B 槽位，prev/next 串成全表扫描链
索引叶页      254 × 16B，id → (数据页, 槽位)
索引内部页    254 × 16B，子树最小 key → 子页号
空闲页        page_type=0，挂在库级或表级 free_page_head 链上
```

- 页头 32B：页号、类型、层、条目数、prev/next、整页 FNV-1a 校验和（读页校验，校验失败整页拒绝）。
- 删除行打墓碑（`id <= 0`），槽位进空闲槽链；`insert` 优先复用空闲槽，再考虑新页。
- WAL：`<库>.csdb-wal`，redo-only 物理字节日志，写完 `fsync`；进程启动时重放 checkpoint 之后的帧，因此崩溃后能恢复到已落盘的状态。

## 测试

```powershell
# 全链路回归：构建 + 小库导入 + 起服务 + SQL/GraphQL + fm 校验（70 例）
powershell -ExecutionPolicy Bypass -File scripts\regress.ps1 -Port 18093
```

覆盖：范围查询与比较符、投影/排序/LIMIT、AND/OR 组合、DDL（建表/删表/隔离/DESCRIBE）、CRUD、GraphQL 单表与多表、fm 元数据与下探、B+ 树借条与合并、页校验和损坏拒绝。

工具自带单元测试：

```bash
cd tools/csdb-fm && npm test && npm run smoke
cd tools/csdb-client && npm test
cd tools/csdb-gd && npm test
```

## 已知限制（教学定位）

- **没有事务**：WAL 只做 redo 恢复，没有 `BEGIN/COMMIT/ROLLBACK`，也没有 undo，做不到语句级回滚和隔离级别。
- **没有并发控制**：mongoose 单线程事件循环 + 单进程访问库文件，多客户端同时写没有加锁保护。
- **只索引主键**：非 id 列过滤走全表扫描；没有二级索引、JOIN、聚合、GROUP BY、子查询。
- **表结构固定**：行宽 280B、11 列；文本列定长，超长截断。
- **单文件单库**：一个 `.csdb` 就是一个库，最多 32 张表，没有用户/权限/鉴权。
- 磁盘格式按小端写死；换大端机器需要 C 端和 csdb-fm 一起改。

## 下一步

- 事务与回滚：WAL 帧带事务号和 before-image，恢复时回退未提交事务，再补页级锁与隔离级别。
- 查询层：`EXPLAIN`（复用 csdb-fm 的代价模型）、非 id 列二级索引、JOIN 与聚合。

## 版本

- **v4.0**（当前）：多表目录 + 每表表块 + 索引内嵌，SQL DDL/CRUD/排序/投影/范围，GraphQL 单表与多表，WAL 恢复，页校验和，70 例回归全通过。
- v3：单表，`.csdb` 内嵌索引，`CSDBD003`（已不兼容，需重新 import）。
- 更早：`.dbd` 数据 + `.dbi` 独立索引文件（已移除）。