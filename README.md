# csdb-teach

教学用的小型关系数据库：从 4KB 页、B+ 树索引、WAL 一直做到 SQL / GraphQL 接口，配套终端客户端、JDBC 驱动、二进制文件查看器和数据生成器。C11 写引擎，Node.js/Java 写外围工具。

当前版本 **v7**：单文件多表（`CSDBD004` / 表结构 `CSDBTBL1`），索引内嵌在数据文件里，页级校验和 + 预写日志；支持 MySQL dump 风格的多库、schema v2 自定义列/新类型/约束、变长行 slotted 页 + 溢出页，以及通用表 INSERT/UPDATE/SELECT。

## 目录结构

```
main.c                  CLI 入口：import / index / --serve
inc/                    头文件
  parser/               SQL 词法与语法、GraphQL 解析、语句结构
  executor/             执行器（点查、范围、扫描、更新、删除、插入）
  storage/              page / pager / record / btree / catalog / schema / vrow / redo / undo / engine / index
  command/              HTTP 服务、CSV 导入
src/                    对应实现
scripts/
  regress.ps1           全链路回归（构建 → 导入 → serve → SQL/GraphQL → fm）
  pig-smoke.ps1         pig.sql / pig_config.sql 冒烟与 -Verify 验收断言
  jdbc-smoke.ps1        JDBC 驱动冒烟（URL 选库、schema/vrow、更新计数、并发事务）
  import.sql            SQLite 风格的表结构参考（教学对照用）
tests/
  pig.sql               817 条 MySQL dump 业务库测试数据
  pig_config.sql        62 条 MySQL dump 配置库测试数据（含 2 条 UPDATE）
  vrow_storage_test.c   变长行 / 溢出页存储单测
third_party/
  mongoose/             HTTP 服务（单文件 C 库）
  compat/               MinGW 缺的 alloca.h
tools/
  csdb-client/          终端 SQL 客户端 + 本地 GraphiQL 网页
  csdb-fm/              文件格式 TUI 查看器（页 / 记录 / B+ 树 / 布局）
  csdb-gd/              faker 造数，导出 CSV
  csdb-jdbc/            最小 JDBC 驱动（通过 HTTP /sql 适配，JDK 17 + Maven）
build/                  构建产物与样例库（已 gitignore）
```

## 构建

需要 `gcc` + `make`（Windows 上可用 Cygwin / MinGW / MSYS2；MinGW 会额外链接 `ws2_32`）：

```bash
make          # 产出 build/csdbm.exe
make clean    # 只删构建产物，保留 *.csv / *.csdb / *.csdb-redo / *.csdb-undo
```

Windows 构建会把 `csdbm.exe` 链接为 GUI 子系统程序：从桌面、快捷方式或后台 `Start-Process` 启动不会弹出命令行窗口；从终端启动时会附着父控制台保留正常输出，重定向到管道/文件时仍可被脚本捕获。

工具需要 Node.js >= 18：

```bash
cd tools/csdb-client && npm install && npm run build
cd tools/csdb-fm     && npm install && npm run build
cd tools/csdb-gd     && npm install && npm run build
```

JDBC 驱动需要 JDK 17+ 和 Maven：

```bash
cd tools/csdb-jdbc && mvn -DskipTests package
```

## 快速开始

```bash
# 1. 导入 CSV（首个参数是源文件，第二个是库，第三个可选表名；表已存在则报错）
./build/csdbm.exe build/students.csv import build/students.csdb
./build/csdbm.exe build/other.csv    import build/students.csdb courses   # 追加第二张表

# 2. 重建 B+ 树索引（索引损坏或手工改过数据文件后）
./build/csdbm.exe build/students.csdb index

# 3. 起 HTTP 服务：第一个参数是工作目录（目录下每个 <库名>.csdb 是一个数据库）
#    --db 可选，指定新会话未 USE 时的初始库；省略则会话需先执行 USE <库名>
#    前台运行并输出启动日志，Ctrl+C 停止；后台运行可用 Start-Process -WindowStyle Hidden
./build/csdbm.exe build --serve 18080 --db students
```

CSV 需要 11 列、首行表头：`id,student_no,name,gender,age,major,grade,course,score,email,phone`。没有现成数据可以用 `tools/csdb-gd` 生成。

### 客户端

```bash
cd tools/csdb-client

node dist/cli.js -P 18080                          # 交互 REPL（类 mysql）
node dist/cli.js -P 18080 -e "SHOW TABLES;"        # 一次性执行
node dist/cli.js -P 18080 -f tests/test.sql        # 执行 SQL 文件（按 ; 拆条，任一失败退出码 1）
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

`/sql` 与 `/graphql` 的请求体都可带可选 `"session"` 字段（最长 63 字节）：事务句柄按会话保存，不带则落默认会话，行为与旧版一致。

```bash
curl -s http://127.0.0.1:18080/health
curl -s -X POST http://127.0.0.1:18080/sql \
  -H "Content-Type: application/json" \
  -d '{"sql":"SELECT id,name,score FROM students WHERE score >= 90 LIMIT 3"}'
```

`/sql` 返回 `{"ok":1,"columns":[...],"rows":["1,张三,95", ...],"count":n}`；失败返回 `{"ok":0,"error":"..."}`。

事务示例（同一会话跨 HTTP 请求保持；服务端最多允许 8 个活动事务，按 `session` 隔离，写入路径使用页级锁）：

```bash
curl -s -X POST http://127.0.0.1:18080/sql -H "Content-Type: application/json" -d '{"sql":"BEGIN","session":"c1"}'
curl -s -X POST http://127.0.0.1:18080/sql -H "Content-Type: application/json" -d '{"sql":"UPDATE students SET score = 60 WHERE id = 1","session":"c1"}'
curl -s -X POST http://127.0.0.1:18080/sql -H "Content-Type: application/json" -d '{"sql":"ROLLBACK","session":"c1"}'   # 或 COMMIT
```

## SQL 能力边界

| 语句 | 支持范围 |
| ---- | ---- |
| 多库 | `CREATE DATABASE [IF NOT EXISTS] 库名 [DEFAULT CHARACTER SET ...] [COLLATE ...]`、`USE 库名`（库名映射为工作目录下的 `<库名>.csdb`）、`SHOW DATABASES`；启动语法 `csdbm <工作目录> --serve <port> [--db <初始库名>]`，未指定 `--db` 时新会话需先 `USE`；`SET NAMES ...` / `SET FOREIGN_KEY_CHECKS = ...` 为兼容 no-op。事务内拒绝 `USE` / `CREATE DATABASE` |
| `SELECT`（旧式学生表） | `SELECT [DISTINCT] 列清单\|* FROM 表 [WHERE …] [ORDER BY 列 [DESC]] [LIMIT n]`；`WHERE` 支持 `id = / BETWEEN / >= > <= <`，非 id 列支持 `= >= > <= <` 与文本列 `LIKE`（`%` 匹配任意串、`_` 匹配单个 UTF-8 字符，均走扫描，不支持 `BETWEEN`）；最多两个谓词，用 `AND` / `OR` 连接。`DISTINCT` 按最终投影行去重，可与普通 `ORDER BY/LIMIT` 组合，不支持与聚合/GROUP BY 同用 |
| `SELECT`（自定义列通用表） | `SELECT *` / 列清单 / 聚合清单 `FROM 表 [WHERE pred [AND pred ...]] [ORDER BY 单列 [ASC\|DESC]] [LIMIT n]`；列名保持 schema 文本匹配（支持反引号），`WHERE` 支持 `= != <> < <= > >=` 与 `= NULL` / `!= NULL` 形式（与 NULL 比较按 SQL UNKNOWN 不命中），条件间仅支持 `AND`；聚合支持 `COUNT(*\|列)`、`SUM/AVG(数值列)`、`MIN/MAX(任意列)`；支持 `USE` 当前库查询与 `EXPLAIN` 简易计划（SCAN/WHERE/PROJECT/AGGREGATE/SORT/LIMIT）。暂不支持 `GROUP BY / HAVING / DISTINCT / LIKE / OR` |
| 聚合（旧式学生表） | `SELECT COUNT(*\|列)、SUM/AVG(数值列)、MIN/MAX(任意列) …`，可多个并列，可带上述 `WHERE`；配合 `GROUP BY 单列` 时每组一行，选择列只能是分组列或聚合，可用 `HAVING 聚合 比较符 值` 过滤分组；分组结果可按分组键或 SELECT 中出现的聚合表达式 `ORDER BY`，排序完成后再 `LIMIT`；无 `GROUP BY` 时结果固定单行，空集 `COUNT=0`、其余为 `NULL`（空字段） |
| `EXPLAIN` | `EXPLAIN SELECT …` 返回计划行：学生表展示访问路径（主键点查/范围、过滤扫描、全表扫描）、`AND/OR` 谓词、`GROUP BY/HAVING`、`DISTINCT`、投影/聚合、排序与 `LIMIT`；通用表展示 SCAN/WHERE/PROJECT/AGGREGATE/SORT/LIMIT；不真正执行查询 |
| `INSERT` | 通用表：`INSERT INTO 表 [(列清单)] VALUES (...)`，支持部分列清单、`NULL`、`DEFAULT`、`CURRENT_TIMESTAMP/NOW()`、MySQL 转义（`\n \r \t \' \" \\`）、主键/唯一键查重、`AUTO_INCREMENT`；旧式学生表保持按 11 列位置给值。单行 VALUES |
| `UPDATE` | 旧式学生表保持 `UPDATE 表 SET 单列 = 常量 WHERE id = N`；通用表（含 vrow 变长表）支持 `UPDATE 表 SET 列 = 常量\|NULL\|NOW()\|REPLACE(源列, from, to) [, 列 = ...] [WHERE pred [AND pred ...]]`，谓词比较符同通用表 SELECT，未命中返回 0 行；支持事务回滚。`REPLACE` 为二进制全量非递归替换，`NOW()` 生成当前本地时间 |
| `DELETE` | `DELETE FROM 表 WHERE id = N`（按 id 删除，槽位回收进空闲链；当前仅固定 11 列学生表路径） |
| `CREATE / DROP` | `CREATE TABLE 表名`（无列定义）建旧式 11 列学生表；`CREATE TABLE 表名 (列定义..., 主键/唯一键/索引/外键约束...) [表选项]` 建 schema v2 通用表。类型支持 `bigint / int(integer) / tinyint / smallint / decimal(p,s)(numeric) / varchar(n) / char(n) / text(tinytext/mediumtext/longtext) / blob(tinyblob/mediumblob/longblob) / date / time / datetime[(n)] / timestamp` 与 `unsigned`、显示宽度；列属性支持 `NOT NULL / NULL / DEFAULT 常量 / DEFAULT CURRENT_TIMESTAMP[(n)] / ON UPDATE CURRENT_TIMESTAMP / AUTO_INCREMENT`；表级支持 `PRIMARY KEY (单/复合) USING BTREE`、`UNIQUE KEY`、`KEY/INDEX`、`CONSTRAINT ... FOREIGN KEY ... REFERENCES ...`；表选项支持 `ENGINE / AUTO_INCREMENT=N / DEFAULT CHARSET / COLLATE / ROW_FORMAT / COMMENT`（字符集/排序规则/注释/非唯一索引/外键只解析不参与约束执行）。`DROP TABLE [IF EXISTS]` 回收表数据页、索引页、溢出页与元数据页。单库最多 64 张表，单表最多 32 列 |
| `SHOW` | `SHOW DATABASES`（扫描工作目录下 `*.csdb`）、`SHOW TABLES`（当前库表清单，上限 `DB_TABLE_MAX=64`） |
| `DESCRIBE` | `DESCRIBE 表`：前 3 列固定 `Column,Type,Null`；固定学生表返回 11 列定义；通用表返回各自列名 / 类型 / 可空性 |
| 事务 | `BEGIN`（或 `START TRANSACTION`）、`COMMIT`、`ROLLBACK`；支持 `SAVEPOINT 名称`、`ROLLBACK [WORK] TO [SAVEPOINT] 名称`、`RELEASE SAVEPOINT 名称`（保存点可嵌套，回滚到保存点保留该保存点并丢弃其后保存点，RELEASE 丢弃命名保存点及其后保存点；事务提交/回滚/崩溃恢复时保存点一并清除）。事务内支持 INSERT/UPDATE/DELETE，DDL 需在事务外执行 |

**两种表结构并存**：`CREATE TABLE 表名`（不带列定义）建的是旧式固定 11 列学生结构（280B 行）；`CREATE TABLE 表名 (列定义...)` 建 schema v2 通用表（`GSC2`，32 列 / 8 键定义），schema 存在表元数据页 `TABLE_SCHEMA_OFF` 处。通用表若列数 ≤ 16 且各列定长宽度之和 ≤ `PAGE_BODY_SIZE`，仍以定长兼容行存储（复用旧扫描/UPDATE 路径）；否则 `row_size=0` 走 `vrow.c` 的 slotted 数据页 + 行记录 v2 + `PT_OVERFLOW` 溢出链。旧 `GSC1` schema 文件只读兼容加载为 v2。通用表 `DELETE` 与 GraphQL 仍未接入，GraphQL 继续面向旧式学生表。

仓库自带 `tests/test.sql`（Oracle 经典 emp/dept 建表与插数脚本）、`tests/pig_config.sql`（62 条 MySQL dump 配置库）与 `tests/pig.sql`（817 条业务库）；后者可用 `scripts\pig-smoke.ps1` 端到端执行与验收。

## GraphQL 能力边界

- 查询：`student(id: N)` 点查；`students(id|first|minId|maxId)` 列表；**任意表名也可作列表根字段**（如 `courses(first: 10) { ... }`），或用 `table` 参数指定表。
- 变更：`insertStudent(... 11 个字段 ...)`、`updateStudent(id, 列...)`、`deleteStudent(id)`。
- 不支持嵌套字段、别名、单请求多根字段；`variables` 只支持标量。
- 示例：

```graphql
{ student(id: 500) { id name score } }
```

## JDBC 驱动

`tools/csdb-jdbc` 提供最小 JDBC 驱动，通过 HTTP `/sql` 适配当前服务，URL 支持连接服务端 `--db` 初始库或直接指定多库：

```text
jdbc:csdb://127.0.0.1:18270
jdbc:csdb://127.0.0.1:18270/pig
jdbc:csdb://127.0.0.1:18270/?database=pig_config
```

支持 `Statement` 查询/更新、内存 `ResultSet`、列元数据、`getCatalog/setCatalog` 映射当前库与 `USE`、`isValid` 健康探测，以及 `setAutoCommit/commit/rollback` 到服务端事务的映射；DML 更新计数解析服务端影响行数（通用表未命中 `UPDATE` 返回 `0`）。暂不支持 `PreparedStatement` 和 GUI 工具所需的完整 `DatabaseMetaData`。详见 [`tools/csdb-jdbc/README.md`](tools/csdb-jdbc/README.md)。

```powershell
powershell -ExecutionPolicy Bypass -File scripts\jdbc-smoke.ps1 -Port 18270
```

## 文件格式（v7）

```
page 0        40B 页头 + 40B 库头（CSDBD004 / version=4 / 表数 / 目录页号 / 库级空闲页链）
目录页        40B 页头 + N × 40B 槽（表名 32B + 表块页号）
表块页        每表一个：40B 页头 + 56B 表头（CSDBTBL1）+ 32B 表名 = 88B；
              带列定义的通用表在页体偏移 128（TABLE_SCHEMA_OFF）处存 schema v2（GSC2，最多 32 列 / 8 键定义）
定长数据页    PT_DATA：40B 页头 + 14 × 280B 槽位（旧式学生表）；通用定长兼容表同理按定长行槽排列，prev/next 串成全表扫描链
slotted 数据页 PT_DATA（vrow）：40B 页头 + 自页体起点向右的 4B 槽目录（off/len，len=0 空闲）+ 自页尾向左的行记录，页内可压缩整理
溢出页        PT_OVERFLOW：40B 页头 + 4056B 数据碎片，next_page 串链；首页 reserved 存整列总长度，n_slots 存本页有效字节数
索引叶页      253 × 16B，id → (数据页, 槽位)
索引内部页    253 × 16B，子树最小 key → 子页号
空闲页        page_type=0，挂在库级或表级 free_page_head 链上
```

- 页头 40B：页号、类型（`PT_FREE=0 / PT_META=1 / PT_DATA=2 / PT_IDX_LEAF=3 / PT_IDX_INNER=4 / PT_OVERFLOW=5`）、层、条目数、prev/next、整页 FNV-1a 校验和、页级 `page_lsn`（最后一次写入该页的 redo LSN）。
- 表目录与表块：库头 `db_lib_t` 40B，`DB_TABLE_MAX=64`、表名上限 31 字符；每表一个 `db_table_t`（88B = `db_header_t` 56B + 表名 32B），表头 `magic=CSDBTBL1`，`version=1` 为固定 11 列学生结构、`version=2` 为通用 schema 表。`DROP TABLE` 将数据页、索引页、溢出页与元数据页回收进空闲页链。
- schema v2：`TABLE_SCHEMA_MAGIC=0x32435347`（"GSC2"）、`version=2`，支持 32 列、8 个键定义（主键/唯一键/普通索引/外键，单键最多 6 列）；`gcol_def_t` 80B、`gkey_def_t` 40B。旧 `GSC1`（version=1）仍只读兼容加载为 v2；`schema->row_size>0` 为定长兼容行，`row_size=0` 为变长行。
- 变长行存储（`vrow.c`）：行记录 v2 布局为 `[alive 1B][flags 1B][ncols 1B][NULL 位图 ceil(ncols/8)B][每列 4B 描述符][列数据...]`。描述符 bit31=1 表示溢出（低 31 位为溢出首页页号），bit31=0 表示内联（bits[15:0] 行内偏移、bits[30:16] 长度）。单列超过 `VROW_INLINE_MAX=1024` 或行记录超过 `VROW_MAX_ROW_BYTES=4000` 时将大列写入 `PT_OVERFLOW` 链（单列上限 65535B，页体 4056B 全用于数据，溢出页由表空闲页链分配）；读取时按需读溢出列，删除/更新/`DROP TABLE` 沿描述符回收溢出链；slotted 数据页支持空闲槽复用与页内压缩整理。
- 删除旧式定长行打墓碑（`id <= 0`），槽位进空闲槽链；`insert` 优先复用空闲槽，再考虑新页；变长行删除直接将槽 `len` 置 0。
- 缓冲池（`bufpool.c`）：进程级共享 64 帧 CLOCK 缓存，所有 `pager` 句柄复用；页帧记录 `data / clean / dirty / txn_id / no_redo`。事务内单条语句只改缓存并写 `REDO_PAGE`（`pg->log_dirty`），不立即写数据页；脏页在淘汰、显式 `flush`、CHECKPOINT 或进程退出 `atexit` 时刷盘，写盘前保证对应 redo 已 `fsync`（WAL）。截断/原子替换文件时失效对应页帧。`pager` 的 `FILE*` 关闭 stdio 缓冲，避免与缓冲池刷盘句柄读到旧页。
- Redo：`<库>.csdb-redo`，只记页级物理差异字节段（REDO_PAGE）与 TXN_BEGIN/COMMIT/ABORT、CHECKPOINT。数据页落盘前必须先追加 REDO_PAGE 并 `fsync`；LSN 是记录结束处的逻辑字节位置。CHECKPOINT（`redo_checkpoint`）按每批 16 页分批刷该库全部脏页，追加 CHECKPOINT 记录；仅当全部脏页刷完、无活动事务时才压缩日志（重置 `base_lsn` 并截断到 32B 文件头）并清空 undo。`redo_maybe_checkpoint` 在脏页 ≥ 48 或 redo ≥ 1MB 且当前无活动事务时自动触发 CHECKPOINT。
- Undo：`<库>.csdb-undo`，保存未提交事务的前像：结构性页修改记整页前像 `UNDO_PAGE`（同事务同页只记一次），行级 UPDATE 记行片段前像 `UNDO_ROW`（页内偏移 + 长度 + 旧字节，同事务同页同片段只记一次）；页/行被修改前先落盘并 `fsync`。多活动事务下按 `txn_id` 隔离，COMMIT/ROLLBACK 只通过 `undo_remove_txn` 删除本事务记录、保留其它活动事务前像；无活动事务的检查点才整体清空，只保留 32B 文件头。回滚（含保存点回滚）先还原整页前像再按行前像写回行片段，避免同页并发事务的其它行修改被整页覆盖；崩溃恢复同样分两遍应用整页/行前像。
- 并发控制（`lock.h/lock.c`）：进程级锁管理器 `lock_mgr_t`（函数指针对象），锁键为 `(db_path, page_no, slot)`：页锁 `slot=LOCK_SLOT_NONE`，行锁用真实槽位。页 S 与页 S 兼容、页 S 与行锁兼容、页 X 与同页所有行锁冲突；行锁仅同槽位冲突（S/S 兼容，任一 X 互斥），不同槽位互不阻塞。普通 UPDATE 走 `pager_write_row`：只取行 X 不取页 X，只捕获 `UNDO_ROW`；点查/范围/全表扫描读取有效行前取行 S 防脏读；B+ 树分裂/合并、页分配、INSERT/DELETE 的结构写仍取页 X 与 `LOCK_PAGE_EXTENT` 伪页锁。事务句柄以 `txn_id` 为锁所有者，严格 2PL：锁持有到 COMMIT/ROLLBACK 统一释放；非事务 pager 句柄通过 `new_owner()` 申请唯一临时 owner，`pager_close` 只释放本句柄请求的锁。冲突时登记等待者并在条件变量上睡眠（默认等锁超时 1000ms），等待期间通过 `engine_gate_leave_for_wait()` 临时让出存储闸门，让持锁会话的 COMMIT/ROLLBACK 或其它会话继续执行；释放锁时广播唤醒等待者，成功后自动继续本语句。等待前用 wait-for graph（DFS 判环）做死锁检测，检测到环时当前请求者被选为牺牲者并回滚其事务，返回“检测到死锁，当前事务被选为牺牲者并回滚”；超时返回“锁等待超时（目标页正被其他会话锁定）”；S→X 升级若仍有其它持有者同样按死锁处理。
- 服务端并发模型（`serve.c` + `gate.h/gate.c`）：mongoose 事件循环只负责收发 HTTP，`/sql` 与 `/graphql` 请求复制参数后交给 16 线程固定工作线程池异步执行，结果用 `mg_wakeup` 回到事件循环再写响应；每个会话有独立互斥量保证同一会话请求串行（事务句柄不会被并发改写），不同会话可并行进入。所有存储引擎调用持有进程级 `engine_gate`，使缓冲池、事务登记、redo/undo 文件与锁表无需各自加锁；唯一让出闸门的位置是等锁。等待者栈上仍使用的页帧通过 `pinned`（`pager_get` 等锁期间）和 `lock_mgr->has_any_holder()`（只保护正在等的所有者持有的页）禁止淘汰。
- 事务模型：最多 8 个活动事务，事务状态收在 `txn_t` 对象里，由调用方（服务端会话表）持有句柄；事务内每条语句只写脏页 redo 并留脏页在缓冲池，不逐语句刷数据页、也不打 CHECKPOINT。COMMIT 只保证 redo 提交点落盘：先补齐尚未写日志的脏页 redo，再写 TXN_COMMIT，随后只删除本事务 undo 并释放本事务全部页锁，数据页留待后续淘汰或 CHECKPOINT 刷盘；自动提交语句通过隐式事务执行同样的加锁/undo/提交流程，并按阈值触发 `redo_maybe_checkpoint`。`ROLLBACK` 用 undo 前像整页还原（跳过本事务新页）、截断本事务新页、释放本事务锁并做一次完整 CHECKPOINT；`CHECKPOINT` 需在事务外显式执行（`STMT_CHECKPOINT`）。Redo 日志中 TXN_BEGIN/COMMIT/ABORT 按 `txn_id` 配对，TXN_GROW 记录事务首次扩展文件页的起始页号；进程崩溃后启动时 `redo_recover` 重放已提交页变化、按 undo 还原所有未提交事务并只截断未提交事务新页，最后补 ABORT/CHECKPOINT。

## 测试

```powershell
# 全链路回归：构建 + 小库导入 + 起服务 + SQL/GraphQL + fm 校验（305 例）
powershell -ExecutionPolicy Bypass -File scripts\regress.ps1 -Port 18252

# MySQL dump 冒烟与验收：pig_config.sql 62 条 + pig.sql 817 条，-Verify 40 项断言
powershell -ExecutionPolicy Bypass -File scripts\pig-smoke.ps1 -Port 18250 -Only all -Verify -Strict
```

覆盖：范围查询与比较符、`LIKE`、`DISTINCT`、投影/排序/LIMIT、`AND/OR` 组合、聚合/GROUP BY/HAVING/聚合排序、事务保存点、缓冲池脏页延迟落盘与淘汰回滚、COMMIT 不刷页（redo 重放/崩溃恢复）、自动提交延迟落盘与显式 `CHECKPOINT`、多活动事务与页级 S/X 锁（同页写写阻塞超时/不同页并行、防脏读、COMMIT 释放锁后可见、按事务清理 undo、双事务崩溃只回滚未提交事务）、多线程真实等锁（等待期间其它会话查询不受阻、提交唤醒等待者无需重试、死锁检测并回滚牺牲者、超时语义保留）、行级锁（同页不同行并发 UPDATE、同行写写等待并唤醒、点查/范围/全表扫描防脏读、行级 Undo 回滚不覆盖同页其它行、保存点行级回滚、同页并发行更新崩溃恢复）、DDL（建表/删表/隔离/DESCRIBE）、CRUD、GraphQL 单表与多表、fm 元数据与下探、B+ 树借条与合并、页校验和损坏拒绝。

`pig-smoke.ps1` 覆盖：客户端引号/注释感知 SQL 拆分、多库建库/切换、48 张表建表与 634 行数据导入、19 张有数据表行数汇总、`gen_template` 大字段（id=7 为 2498 字符、id=43 为 15397 字符）、`DESCRIBE`/`EXPLAIN`、配置库 2 条 `UPDATE`（多列 SET + AND、`REPLACE()`/`NOW()`）、未命中 UPDATE 0 行与 `REPLACE` 未命中内容不变、事务内读己写与 `ROLLBACK` 恢复（配置库 + `gen_template` 变长行表）。`-NoBuild` 可跳过重新构建，`-KeepArtifacts` 保留临时库。

变长行 / 溢出页存储单测 `tests/vrow_storage_test.c`（直接调用存储层，覆盖定长/变长边界、slotted 页压缩、`PT_OVERFLOW` 读写与回收；编译命令见文件头注释）：

```powershell
# 已构建 build\vrow_storage_test.exe 时直接运行
.\build\vrow_storage_test.exe
```

工具自带单元测试：

```bash
cd tools/csdb-fm && npm test && npm run smoke
cd tools/csdb-client && npm test   # 13 例，含 SQL 文件拆分/引号语句测试
cd tools/csdb-gd && npm test
```

JDBC 驱动冒烟（含双连接并发等待/提交唤醒/死锁牺牲者回滚）：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\jdbc-smoke.ps1 -Port 18270
```

## 已知限制（教学定位）

- **并发控制是行级锁 MVP + 进程级存储闸门**：已支持最多 8 个活动事务、16 线程异步请求、页/行 S/X 锁、条件变量等待队列和 wait-for graph 死锁检测。UPDATE 已有行已行级并发（同页不同行互不阻塞），但 INSERT/DELETE 及 B+ 树分裂/合并、页分配仍持页 X 或 EXTENT 锁，不是完全并发的行级 DML；没有间隙锁/MVCC/可切换隔离级别，扫描仍按读已提交加行 S（未提交行会阻塞读，不是快照读）。同页多事务写入时缓冲池页帧 `txn_id` 与 `REDO_PAGE` 差异段归属仍按整页记录，极端并发下 redo 归属存在边界窗口（崩溃恢复依赖行前像 Undo 校正未提交行），尚未做到 redo 行级归属。存储执行仍由进程级 `engine_gate` 串行化，多个请求只有在等锁时才真正并行推进，不是多核并行存储引擎；同会话请求由会话锁串行。死锁检测固定选择“当前发起冲突请求的事务”作为牺牲者并回滚整个事务（不做回滚代价评估），也不支持 `NOWAIT`；工作线程池固定 16 个，超过 16 个请求同时等锁会占满线程池。保存点前像只保存在事务内存中（不写独立日志），崩溃时仍按 Undo 回滚整个未提交事务。
- **DDL 不支持事务**：`CREATE/DROP TABLE` 必须在事务外执行；不带列定义的 `CREATE TABLE` 仍只建表名，沿用 280B/11 列学生结构。
- **通用表查询能力有限**：自定义列通用表已支持 `SELECT *` / 列投影 / WHERE（仅 AND）/ COUNT・SUM・AVG・MIN・MAX 聚合 / 单列 ORDER BY / LIMIT / `EXPLAIN`，以及 INSERT（列清单、DEFAULT/NULL/NOW()/转义、唯一键查重、AUTO_INCREMENT）、UPDATE（多列 SET、`REPLACE()`、`NOW()`、AND 谓词、0 行返回）与 `DESCRIBE`；暂不支持 `GROUP BY / HAVING / DISTINCT / LIKE / OR`，通用表 `DELETE` 与 GraphQL 仍未接入。固定 11 列学生表保留原有完整查询能力（含 DISTINCT/LIKE/OR/GROUP BY/HAVING 与单列 UPDATE/DELETE）。
- **只索引主键**：固定学生表使用 B+ 树按 id 索引；通用表的主键/唯一键查重在写入时全表扫描，非主键列过滤也走全表扫描；没有二级索引、JOIN、子查询。聚合支持 `GROUP BY` 单列、`HAVING` 聚合谓词，以及按分组键或 SELECT 聚合值排序；暂不支持多列分组、`GROUP BY` 表达式、`ROLLUP`、`DISTINCT` 与聚合/GROUP BY 混用，也不能按未出现在 SELECT 中的聚合排序。`LIKE` 不支持 `ESCAPE` 和字符集排序规则；`AVG` 保留两位小数，整数 `SUM` 可能溢出。
- **固定学生表结构不变**：不带列定义创建的仍是 280B 行宽、11 列；文本列定长，超长截断。
- **多库按文件隔离**：每个库是工作目录下的独立 `<库名>.csdb`（`CREATE DATABASE` / `USE` / `SHOW DATABASES` 管理，启动时 `--db` 可选指定初始库，每个库首次访问时做一次 redo 恢复），单库最多 64 张表、单表最多 32 列；没有跨库查询、用户/权限/鉴权。
- 磁盘格式按小端写死；换大端机器需要 C 端和 csdb-fm 一起改。

## 下一步

- 查询层：通用表补 `GROUP BY / HAVING / DISTINCT / LIKE / OR` 与通用 `DELETE`/GraphQL；固定学生表补两表 JOIN、条件范围 UPDATE/DELETE，或非 id 列二级索引 + 优化器选索引。
- 并发控制：MVCC / 快照隔离或可切换隔离级别；把行锁扩展到 DELETE/INSERT 与索引键范围（间隙锁）；死锁牺牲者选择引入代价评估与 `NOWAIT`/锁等待统计；把工作线程池改为请求级非阻塞锁等待，并将 redo 页差异归属细化到事务/行级。

## 版本

- **v7.1-workdir**（当前）：服务启动从“单个 `.csdb` 文件路径”改为“工作目录 + 可选 `--db <初始库名>`”；`csdbm <工作目录> --serve <port> [--db <库名>]`，目录下每个 `<库名>.csdb` 为一个数据库。`CREATE DATABASE` / `USE` / `SHOW DATABASES` 全部基于工作目录管理；未指定 `--db` 时会话需先 `USE`，需要当前库的 SQL/GraphQL 返回明确提示；每个库在本进程首次访问时按需做 redo/undo 恢复，启动时只恢复初始库。`csdbm.exe` 使用控制台子系统：终端内启动会阻塞并输出启动日志（Ctrl+C 停止），测试脚本后台启动时使用 `-WindowStyle Hidden` 避免弹窗。`regress.ps1` / `pig-smoke.ps1` / `jdbc-smoke.ps1` 及客户端/JDBC 文档已同步为工作目录启动；回归 305/305、pig 879/879 与 40 项验收、JDBC 双冒烟通过。
- **v7.0-mysqldump**：面向 `tests/pig.sql` / `tests/pig_config.sql` 的 MySQL dump 兼容与变长行存储。多库（`CREATE DATABASE` / `USE` / `SHOW DATABASES`，独立 `.csdb` 文件，动态 SQL/JSON 请求体、客户端引号/注释感知 SQL 拆分）；schema v2（`GSC2`，32 列 / 8 键，补全 tinyint/smallint/bigint/decimal/varchar/char/text/blob/date/time/datetime/timestamp、unsigned、NOT NULL/DEFAULT/CURRENT_TIMESTAMP/ON UPDATE/AUTO_INCREMENT、主键/唯一键/索引/外键与表选项解析）；变长行存储（slotted 数据页、行记录 v2、`PT_OVERFLOW` 溢出链、页内压缩、DROP 回收溢出页）；通用表 INSERT（部分列清单、DEFAULT/NULL/NOW()、MySQL 转义、唯一键查重、AUTO_INCREMENT）、UPDATE（多列 SET、`REPLACE()`、`NOW()`、AND 谓词、未命中 0 行与事务回滚）；通用表 SELECT（`*`/投影、WHERE AND、COUNT/SUM/AVG/MIN/MAX、ORDER BY、LIMIT、`EXPLAIN`）与动态输出缓冲。新增 `scripts/pig-smoke.ps1`（`pig_config 62/62`、`pig 817/817`、`-Verify` 40 项断言）；JDBC 驱动支持 URL 库路径/多库 `USE`、`getCatalog/setCatalog`、`isValid`、服务端影响行数解析与 schema/vrow 冒烟；Windows 构建链接 `-mwindows` 并附着父控制台，后台启动 `csdbm.exe` 不再弹出命令行窗口；回归 305/305、客户端 `npm test` 13/13、`vrow_storage_test` 通过。
- **v6.2-row-lock**：行级锁（Record Lock）MVP。锁管理器锁键从 `(db_path,page_no)` 扩展为 `(db_path,page_no,slot)`（页锁 `LOCK_SLOT_NONE`），兼容矩阵为页 S 与行锁兼容、页 X 排斥同页全部行锁、不同槽位互不冲突；pager 新增 `lock_row / write_row / restore_row`，普通 UPDATE 改走行 X 锁与行级写路径，不再取页 X / 捕获整页前像；点查、范围与全表扫描读取有效行前取行 S 防脏读；Undo 新增变长 `UNDO_ROW` 行片段前像（页内偏移 + 长度），事务/保存点回滚与崩溃恢复均按“先整页、后行前像”两遍还原，避免同页其它并发事务的行修改被整页覆盖；`undo_remove_txn` 支持变长记录清理。新增 30 例行锁回归（`rl-*`：同页不同行并发写、同行等待唤醒、点查/范围/全表防脏读、行级回滚隔离、保存点行级回滚、同页并发行更新崩溃恢复），回归 275 → 305 例；JDBC 双冒烟通过。已知边界：INSERT/DELETE 与 B+ 树结构写仍为页级锁，redo 页归属仍按整页记录。
- **v6.1-wait-deadlock**：多线程异步服务 + 锁等待队列 + 死锁检测。mongoose 事件循环与 16 线程工作线程池分离（`mg_wakeup` 回传响应），会话级互斥量 + 进程级 `engine_gate` 保护共享状态；等锁时让出闸门并睡眠在条件变量上，释放锁广播唤醒，默认超时改为 1000ms；非事务 pager 改用唯一临时锁 owner，避免并发自动提交共享 owner=0 误释放；缓冲池淘汰跳过等锁线程 pinned/持锁页帧。锁管理器新增 `new_owner / has_any_holder`，等待前用 wait-for graph DFS 检测环，死锁时当前请求者作为牺牲者返回错误并由服务端回滚事务。新增 18 例回归（真实等锁被提交唤醒、等待期间其它会话不被阻塞、死锁检测与牺牲者回滚、超时保留），回归 257 → 275 例；JDBC 新增双连接并发冒烟 `JdbcConcurrentSmoke`（真实等待/提交唤醒/死锁回滚）并接入 `jdbc-smoke.ps1`。
- **v6.0-concurrency**：多活动事务（上限 8）与页级 S/X 锁。新增 `lock.h/lock.c` 锁管理器对象（`db_path+page_no` 粒度、`LOCK_PAGE_EXTENT` 文件增长伪锁、100ms 等锁超时、S→X 升级冲突检测）；`txn_t` 以 txn_id 作为锁所有者，COMMIT/ROLLBACK 只清本事务 undo 并释放本事务锁（严格 2PL）；`undo_remove_txn` 按事务重写 undo 文件；`redo_recover` 按 txn_id 追踪交错事务并依据 `REDO_TXN_GROW` 只截断未提交事务新页；`pager` 读数据/索引页加 S 锁、写路径预加 X 锁，B+ 树/记录/目录写页前先锁；自动提交 DML 与 schema 表 INSERT 改为隐式事务；服务端同会话重复 BEGIN 拒绝、锁错误透出。新增并发回归 24 例（多活动事务、同页写写阻塞、不同页并行、防脏读、本会话读己写、提交释放锁、undo 按事务保留、双事务崩溃恢复），回归 233 → 257 例。
- **v5.3-checkpoint-decouple**：COMMIT 与 CHECKPOINT 解耦。缓冲池新增 `dirty_count` / `flush_batch`（每批最多 16 页，先保 redo 再写页并 fsync），分页器暴露 `pager_dirty_count` / `pager_flush_path_batch`；`redo_checkpoint` 分批刷完所有脏页后仅在无活动事务且无剩余脏页时压缩 redo 并清空 undo，新增 `redo_maybe_checkpoint`（脏页 ≥ 48 或 redo ≥ 1MB 且无活动事务时自动触发）；`txn_commit` 只补齐 redo 并写提交点、清空 undo，不再强制刷数据页或压缩日志，自动提交语句（exec/schema）改走 `redo_maybe_checkpoint`；新增 SQL `CHECKPOINT` 语句（事务内拒绝）。回归 215 → 233 例。
- **v5.2-bufpool**：新增进程级缓冲池 `bufpool.c`（64 帧 CLOCK 缓存、页级 `data/clean/dirty`、按事务记录脏页归属），`pager_t` 句柄改为共享缓冲池视图；语句结束用 `log_dirty` 只写 `REDO_PAGE` 不刷数据页，脏页在淘汰/显式 flush/CHECKPOINT/退出时按 WAL（先 redo fsync 再写页）刷盘；回滚/保存点回滚同步还原缓存页，文件截断/替换失效页帧。补齐脏页延迟落盘、提交刷盘、缓冲池崩溃恢复与超过 64 页淘汰回滚测试，回归 193 → 215 例。
- **v5.1-savepoint**：事务对象 `txn_t` 增加 `savepoint / rollback_to / release_savepoint` 方法；`SAVEPOINT` 记录当时文件页数，此后首次改页时按保存点分别保存该页内存前像，`ROLLBACK TO` 整页还原并截断保存点后新增页；`RELEASE SAVEPOINT` 级联释放；提交/回滚/恢复时清理。回归 172 → 193 例。
- **v5.0-redo-undo**：对齐 InnoDB 的 Redo/Undo 分离、页级 LSN、Checkpoint——页头扩为 40B 并加入 `page_lsn`；`redo.c` 记录页差异字节段，数据页落盘前先写 redo 并 fsync，无活动事务时 checkpoint 压缩日志；`undo.c` 只保存未提交事务整页前像；恢复时重放已提交 redo、按 undo 回滚未提交事务并截断新页；删除旧 `wal.c`。
- **v4.7-schema**：支持带列定义的 `CREATE TABLE`（decimal/varchar/char/int/date、NOT NULL、DEFAULT）、`DROP TABLE IF EXISTS`、任意列数 `INSERT` 与 `NULL`（通用表按 schema 定长编码，另加 `SELECT *`/`DESCRIBE`/空闲槽复用/WAL 记录）；可正确执行 `tests/test.sql`；客户端新增 `-f/--file` 执行 SQL 文件。
- **v4.6-session**：事务上下文对象化——`txn_t` 句柄替代 `txn.c` / `wal.c` 的进程级全局状态，pager 绑定所属事务捕获前像；HTTP `/sql`、`/graphql` 支持可选 `session` 字段按会话保存事务句柄，JDBC 驱动为每个连接生成 session id。
- **v4.5-jdbc**：新增 `tools/csdb-jdbc` 最小 JDBC 驱动，通过 HTTP `/sql` 适配查询、更新、结果集元数据和事务提交/回滚；提供 `scripts/jdbc-smoke.ps1` 冒烟验证。
- **v4.4**：查询表达力补全——文本列 `LIKE`（`%`/`_`，UTF-8 字符级通配）、`SELECT DISTINCT` 投影去重（含与 `ORDER BY/LIMIT` 组合的正确截断顺序）、分组结果按 SELECT 中的聚合表达式排序；`EXPLAIN` 展示对应节点；回归 142 例。
- **v4.3**：`GROUP BY` 单列分组与 `HAVING` 聚合过滤，分组列/聚合可按任意顺序出现在 SELECT，支持分组键排序与 `LIMIT`；`EXPLAIN` 展示分组与 HAVING；回归 129 例。
- **v4.2**：`EXPLAIN` 执行计划与无分组聚合 `COUNT/SUM/AVG/MIN/MAX`；聚合可复用现有 WHERE/范围/AND-OR 扫描路径，空集返回 `0/NULL`；回归 106 例。
- **v4.1**：事务 `BEGIN/COMMIT/ROLLBACK`，页级 UNDO 前像 + 崩溃未提交事务自动撤销，事务内新页回滚截断；回归 91 例。
- **v4.0**：多表目录 + 每表表块 + 索引内嵌，SQL DDL/CRUD/排序/投影/范围，GraphQL 单表与多表，WAL 恢复，页校验和。
- v3：单表，`.csdb` 内嵌索引，`CSDBD003`（已不兼容，需重新 import）。
- 更早：`.dbd` 数据 + `.dbi` 独立索引文件（已移除）。