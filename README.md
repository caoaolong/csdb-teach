# csdb-teach

教学用的小型关系数据库：从 4KB 页、B+ 树索引、WAL 一直做到 SQL / GraphQL 接口与 MySQL Wire Protocol 兼容，配套终端客户端、二进制文件查看器和数据生成器。C11 写引擎，Node.js 写外围工具。

当前版本 **v4**：单文件多表（`CSDBD004`），索引内嵌在数据文件里，页级校验和 + 预写日志。

## 目录结构

```
main.c                  CLI 入口：import / index / --serve
inc/                    头文件
  parser/               SQL 词法与语法、GraphQL 解析、语句结构
  executor/             执行器（点查、范围、扫描、更新、删除、插入）
  storage/              page / pager / record / btree / catalog / redo / undo / engine / index
  command/              HTTP 服务、CSV 导入、MySQL 兼容前端
  cache/                Redis 兼容缓存服务（sds/dict/obj/db/resp/server/cmd/persist/script）
src/                    对应实现
  cache/                缓存服务实现（不依赖 Redis 源码）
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
make clean    # 只删构建产物，保留 *.csv / *.csdb / *.csdb-redo / *.csdb-undo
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

# 3. 起 HTTP 服务 + 可选 MySQL 兼容端口（启动时先按 <库>.csdb-redo / .csdb-undo 恢复）
./build/csdbm.exe build/students.csdb --serve 18080 --mysql-port 18081
```

### 运行模式 `--mode`

支持 `prod`（默认）和 `dev` 两种运行模式：

```bash
./build/csdbm.exe build/data --serve 18270 --mysql-port 18271            # prod（默认，当前生产行为）
./build/csdbm.exe build/data --serve 18270 --mysql-port 18271 --mode dev # 开发模式
```

`dev` 模式会在目标旁创建开发目录：目录目标为 `<目录>.csdb-dev/`，单文件目标为 `<文件>-dev/`（如 `students.csdb-dev/`）。目录内包含：

- `changes.log`：改动摘要（JSONL），记录除 `SELECT/SHOW/DESCRIBE` 之外的所有 SQL、执行结果、耗时与回滚提示
- `backups/`：`DELETE`、`UPDATE`、`ALTER TABLE`、`DROP TABLE` 执行前的整表快照 SQL（含原始结构和数据，可直接执行恢复）；`DROP DATABASE` 执行前保存完整 `.csdb` 文件
- `baseline/<run>/`：服务启动时各 `.csdb` 的基线快照，可整体回滚到本次启动前

`prod` 模式不创建任何开发日志或备份，保持原有行为。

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
| `SELECT` | `SELECT [DISTINCT] 列清单\|* FROM 表 [WHERE …] [ORDER BY 列 [DESC]] [LIMIT n]`；`WHERE` 支持 `id = / BETWEEN / >= > <= <`，非 id 列支持 `= >= > <= <` 与文本列 `LIKE`（`%` 匹配任意串、`_` 匹配单个 UTF-8 字符，均走扫描，不支持 `BETWEEN`）；最多两个谓词，用 `AND` / `OR` 连接。`DISTINCT` 按最终投影行去重，可与普通 `ORDER BY/LIMIT` 组合，不支持与聚合/GROUP BY 同用 |
| 聚合 | `SELECT COUNT(*\|列)、SUM/AVG(数值列)、MIN/MAX(任意列) …`，可多个并列，可带上述 `WHERE`；配合 `GROUP BY 单列` 时每组一行，选择列只能是分组列或聚合，可用 `HAVING 聚合 比较符 值` 过滤分组；分组结果可按分组键或 SELECT 中出现的聚合表达式 `ORDER BY`，排序完成后再 `LIMIT`；无 `GROUP BY` 时结果固定单行，空集 `COUNT=0`、其余为 `NULL`（空字段） |
| `EXPLAIN` | `EXPLAIN SELECT …` 返回计划行：访问路径（主键点查/范围、过滤扫描、全表扫描）、`AND/OR` 谓词、`GROUP BY/HAVING`、`DISTINCT`、投影/聚合、排序与 `LIMIT`；不真正执行查询 |
| `INSERT` | `INSERT INTO 表 VALUES (...)`，按目标表列数给值，常量可带引号，支持 `NULL`；可加尾部 `NOWAIT`（通用表 INSERT 的 NOWAIT 在打开页面/索引锁冲突时立即报错） |
| `UPDATE` | `UPDATE 表 SET 单列 = 值 WHERE id = N [NOWAIT]`（一次只能改一列，固定 11 列学生表；`NOWAIT` 锁冲突立即报错） |
| `DELETE` | `DELETE FROM 表 WHERE id = N [NOWAIT]`（按 id 删除，槽位回收进空闲链，固定 11 列学生表；`NOWAIT` 锁冲突立即报错） |
| `SHOW` | `SHOW DATABASES`（当前文件即一个库）、`SHOW TABLES`、`SHOW LOCKS`（当前持有/等待锁数 + waits/timeouts/deadlocks/victim_aborts/nowait_denied/wait_ms 统计） |
| `CREATE / DROP` | `CREATE TABLE 表名 [(列 类型 [约束], ...)]`、`DROP TABLE [IF EXISTS] 表名`；类型支持 `decimal(p,s)`、`int`、`varchar(n)`、`char(n)`、`date`，约束支持 `NOT NULL / NULL / DEFAULT`。表名限字母数字下划线、1–31 字符，单库最多 32 张表，单表最多 16 列 |
| `DESCRIBE` | `DESCRIBE 表`：固定学生表返回 11 列定义；通用表返回各自列名 / 类型 / 可空性 |
| 事务 | `BEGIN`（或 `START TRANSACTION`）、`COMMIT`、`ROLLBACK`；支持 `SAVEPOINT 名称`、`ROLLBACK [WORK] TO [SAVEPOINT] 名称`、`RELEASE SAVEPOINT 名称`（保存点可嵌套，回滚到保存点保留该保存点并丢弃其后保存点，RELEASE 丢弃命名保存点及其后保存点；事务提交/回滚/崩溃恢复时保存点一并清除）。事务内支持 INSERT/UPDATE/DELETE，DDL 需在事务外执行 |

**两种表结构并存 + 统一行视图（v7.0）**：`CREATE TABLE 表名`（不带列定义）建的是旧的固定 11 列学生结构（280B 行）；`CREATE TABLE 表名 (列定义...)` 建通用表（v4.7），列定义与行宽存本表元数据页，行按 schema 定长编码（`decimal` 按定点文本规范化，NULL 用位图）。v7.0 新增 `rowview.h/rowview.c` 统一行视图：学生表与通用表的列名/偏移/类型/行宽收敛为 `row_desc_t`，执行器只通过 `row_view_alive / is_null / get_int / get_text / get_decimal / cmp / cell_csv / to_csv` 读行，不再直接解引用 `student_t`。v7.0 第 3 步起解析器只做语法解析、列名统一延迟到执行期按目标表 `row_desc_t` 解析（`stmt_resolve / stmt_resolve_pred`），学生表与通用表共用同一执行路径；通用表已支持全部 `SELECT` 形态、`UPDATE`/`DELETE`（行级写 + 主键索引同步）与 GraphQL 查询/变更（`insertStudent/updateStudent/deleteStudent` + `table` 参数）。**通用表主键约定**：带列定义的表里名为 `id` 的列必须是 `int`（建表时校验类型并强制 NOT NULL），成为主键：值必须为正整数且全表唯一，`INSERT` 先判重再写行并维护内嵌 B+ 树索引（`index_root/index_height`），`DROP TABLE` 回收整棵索引树；没有 `id int` 列的通用表不建索引，只能全表扫描；`csdbm <库> index [表名]` 可为指定通用表按 `id` 列重建索引。

仓库自带 `tests/test.sql`（Oracle 经典 emp/dept 建表与插数脚本），可直接 `node dist/cli.js -P 18080 -f ../../tests/test.sql` 执行。

## GraphQL 能力边界

- 查询：`student(id: N)` 点查；`students(id|first|minId|maxId)` 列表；**任意表名也可作列表根字段**（如 `courses(first: 10) { ... }`），或用 `table` 参数指定表。
- 变更：`insertStudent(... 11 个字段 ...)`、`updateStudent(id, 列...)`、`deleteStudent(id)`。
- 不支持嵌套字段、别名、单请求多根字段；`variables` 只支持标量。
- 示例：

```graphql
{ student(id: 500) { id name score } }
```

## JDBC / MySQL 协议

服务端内置 MySQL Wire Protocol 前端，客户端直接使用标准 `mysql-connector-j`，无需额外 JDBC 驱动：

```powershell
./build/csdbm.exe build/students.csdb --serve 18080 --mysql-port 18081
```

连接 URL：

```text
jdbc:mysql://127.0.0.1:18081/students?useSSL=false&allowPublicKeyRetrieval=true&serverTimezone=Asia/Shanghai&characterEncoding=utf8
```

支持 `USE`、`SHOW`、DDL/DML、事务、文本协议与二进制协议 PreparedStatement（`COM_STMT_PREPARE/EXECUTE/FETCH/CLOSE/RESET/SEND_LONG_DATA`，含服务端游标与 `useCursorFetch`）、多语句/多结果集（`allowMultiQueries`/`rewriteBatchedStatements`）、按表 schema 输出列类型/可空/主键/自增/长度/小数位与 NULL 标记、按错误类别映射 MySQL 错误码与 SQLSTATE、`insert_id`/`LAST_INSERT_ID()` 与常见 `DatabaseMetaData.getTables()` 探测；也支持目录多库模式。当前实现 `mysql_native_password`（不校验用户名/密码），未实现 SSL/TLS、压缩、`LOCAL INFILE` 与完整权限体系。

## 内置 Redis 兼容缓存服务

参考 Redis 源码（sds / dict / adlist / zskiplist / resp / rdb / aof / scripting 等模块的职责划分）在项目内自行实现的缓存服务，不引入 Redis 源码，可作为 pig 等 Spring Boot 应用（Lettuce / Spring Data Redis）的 Redis 平替：

```powershell
# 单独启动缓存服务（默认监听 127.0.0.1:6379；数据目录默认 <目标>.redis）
./build/csdbm.exe build/students.csdb --redis-port 6379 --redis-dir build/students.csdb.redis

# 与 HTTP / MySQL 兼容端口同进程启动
./build/csdbm.exe data --serve 18080 --mysql-port 18081 --redis-port 6379
```

缓存模块位于 `inc/cache`、`src/cache`（`cache_sds`、`cache_util`、`cache_dict`、`cache_obj`、`cache_db`、`cache_resp`、`cache_server`、`cache_cmd*`、`cache_persist`、`cache_script`），各对象把方法函数指针直接放在结构体里，与项目其余模块风格一致。

- **协议**：RESP2 / RESP3（`HELLO 2|3` 切换，RESP3 下 `HELLO` 返回 map、`HGETALL` 返回 map、`ZRANGE ... WITHSCORES` 返回嵌套二元数组、发布订阅使用 push）；支持流水线与内联命令。
- **命令**：key 通用命令（`DEL/UNLINK/EXISTS/TYPE/KEYS/SCAN/RENAME/COPY/MOVE/EXPIRE/PEXPIRE/EXPIREAT/PEXPIREAT/TTL/PTTL/PERSIST/TOUCH/OBJECT` 等）；string（`SET` 含 `EX/PX/EXAT/PXAT/NX/XX/GET`、`GET/SETEX/PSETEX/GETSET/GETDEL/GETEX/MGET/MSET/MSETNX/APPEND/STRLEN/INCR/DECR/INCRBY/DECRBY/INCRBYFLOAT/SETRANGE/GETRANGE/GETBIT/SETBIT`）；list（`LPUSH/RPUSH/LPOP/RPOP/LRANGE/LINDEX/LSET/LREM/LTRIM/LINSERT/LMOVE/RPOPLPUSH/BLPOP/BRPOP` 等）；hash（`HSET/HMSET/HSETNX/HGET/HMGET/HGETALL/HDEL/HEXISTS/HLEN/HKEYS/HVALS/HINCRBY/HINCRBYFLOAT/HSTRLEN/HSCAN`）；set（`SADD/SREM/SMEMBERS/SISMEMBER/SMISMEMBER/SCARD/SPOP/SRANDMEMBER/SMOVE/SINTER/SUNION/SDIFF/SINTERSTORE/SUNIONSTORE/SDIFFSTORE/SSCAN`）；zset（`ZADD` 含 `NX/XX/GT/LT/CH/INCR`、`ZSCORE/ZMSCORE/ZINCRBY/ZCARD/ZCOUNT/ZRANGE/ZREVRANGE/ZRANGEBYSCORE/ZREVRANGEBYSCORE/ZRANGEBYLEX/ZREVRANGEBYLEX/ZRANK/ZREVRANK/ZREM/ZREMRANGEBYRANK/ZREMRANGEBYSCORE/ZREMRANGEBYLEX/ZLEXCOUNT/ZPOPMIN/ZPOPMAX/ZSCAN`）；位操作（`BITCOUNT` 支持 `BYTE/BIT` 区间、`BITPOS`、`BITOP AND/OR/XOR/NOT`）；HyperLogLog（`PFADD/PFCOUNT/PFMERGE`）；GEO（`GEOADD/GEOPOS/GEODIST/GEOHASH/GEOSEARCH/GEORADIUS/GEORADIUSBYMEMBER`，含 `NX/XX/CH/COUNT/ANY/ASC/DESC/WITHCOORD/WITHDIST/WITHHASH/STORE/STOREDIST`）；Stream（`XADD` 含 `NOMKSTREAM/MAXLEN` 与 `*`/`ms-*` ID、`XLEN/XRANGE/XREVRANGE/XREAD` 含 `COUNT/BLOCK/STREAMS`、`XDEL/XTRIM MAXLEN`）；连接/管理（`PING/ECHO/QUIT/SELECT/AUTH/HELLO/CLIENT/CONFIG/COMMAND/INFO/DBSIZE/FLUSHDB/FLUSHALL/SAVE/BGSAVE/LASTSAVE/BGREWRITEAOF/TIME/ROLE/READONLY/READWRITE/WAIT/MEMORY/RESET/LOLWUT/PUBSUB/REPLICAOF/SLAVEOF/REPLCONF/PSYNC`）；事务（`MULTI/EXEC/DISCARD/WATCH/UNWATCH`）；发布订阅（`SUBSCRIBE/PSUBSCRIBE/UNSUBSCRIBE/PUNSUBSCRIBE/PUBLISH/PUBSUB`）；脚本（`EVAL/EVALSHA/SCRIPT LOAD|EXISTS|FLUSH|KILL|DEBUG|HELP`）。
- **Lua 脚本**：内置最小 Lua 子集解释器（词法/递归下降 AST/闭包块作用域/表/函数/常用内置函数），实现 `redis.call/pcall`、`KEYS/ARGV`、`tonumber/tostring/type/error/assert/pcall`、`string.*`、`table.*`、`math.*`、`cjson.encode`（简化），支持 pig `RedisUtils` 的分布式锁释放脚本（`if redis.call('get', KEYS[1]) == ARGV[1] then return redis.call('del', KEYS[1]) else return 0 end`）。
- **扩展数据结构实现**：位操作直接按字符串字节位计算；HyperLogLog 仍是 `string` 类型，内容为 8 字节魔数 `CSDBHLL1` + 8 字节保留 + 16384 个 1 字节寄存器（PFADD 用 64 位哈希更新寄存器最大值，PFCOUNT/PFMERGE 取并集后用标准 HLL 估算与线性计数修正，对非本格式字符串返回 `WRONGTYPE Key is not a valid HyperLogLog string value.`）；GEO 基于 `zset`（score 保存 52 位 geohash 整数编码，`GEOHASH` 输出标准 11 位字符串，距离用 haversine 公式）；Stream 为新增对象类型 `stream`（有序条目数组，每条含毫秒-序号 ID 与字段值列表），支持阻塞 `XREAD BLOCK`（`XADD` 唤醒等待客户端）。
- **逻辑库**：默认 16 个（db 0..15），`SELECT` 切换；pig 配置 `spring.data.redis.database: 5` 对应 db 5。默认监听 `127.0.0.1:6379`（由 `--redis-port` 决定）。
- **过期与淘汰**：惰性删除 + cron 线程每 100ms 主动抽样（每库最多 16 轮、每次 20 样本、过期比例 ≤25% 提前停止）；支持 `SET ... EX/PX/EXAT/PXAT` 与 `EXPIRE` 族。
- **内存上限与淘汰**：支持 `maxmemory`（`CONFIG SET maxmemory 64mb` 等写法：`b/k/kb/m/mb/g/gb`，k=1000、kb=1024）与 `maxmemory-policy`：`noeviction`（默认）、`allkeys-lru`、`allkeys-random`、`volatile-lru`、`volatile-random`、`volatile-ttl`（未实现 LFU 策略）；`maxmemory-samples` 默认 5。内存计数随写入增量维护（结构性增删由 db 钩子计量、集合原地扩容由命令前后快照补差值），`INFO memory` 输出 `used_memory`/`used_memory_peak`，`INFO stats` 输出 `evicted_keys`；开启 maxmemory 时 cron 每约 3 秒重算一次计数纠正误差。每条命令执行前检查并淘汰，淘汰的 key 以 `DEL` 写入 AOF 并触发 WATCH 失效；`noeviction` 或按策略无可淘汰 key 时，对可能增长内存的写命令返回 `OOM command not allowed when used memory > 'maxmemory'.`，`DEL/EXPIRE/FLUSHDB` 等释放类命令仍可执行。
- **持久化**：缓存目录默认 `<目标路径>.redis`，内含 `cache.rdb`（`CSDBRDB1` 魔数 + 版本 + `SELECTDB/EXPIRE_MS/TYPE/KEY/EOF` + CRC64，先写临时文件再原子替换）与 `cache.aof`（RESP 命令流）。启动时优先加载非空 AOF，否则加载 RDB，随后以追加模式打开 AOF。默认 `appendonly yes`、`appendfsync everysec`（与 Redis 默认配置不同；可用 `CONFIG SET appendfsync always|everysec|no` 调整）；`SAVE` 同步快照，`BGSAVE` 后台线程落盘，`BGREWRITEAOF` 按当前数据集重写等价命令并替换 AOF。新增 `stream` 类型随 RDB 与 AOF 持久化（AOF 重写为逐条 `XADD key id field value ...`），HLL 作为字符串由 `SET` 原样保存；`XADD` 的 `*`/`ms-*` ID 与生效的 `MAXLEN` 会规范化为确定性形式写入 AOF/复制流。
- **AOF 传播**：写命令执行后自动追加；特殊命令改写为确定性形式（`EXPIRE` → `PEXPIREAT`、`SET` → `SET ... PXAT`、`SPOP` → `SREM`、`BLPOP` → `LPOP` 等）；脚本内 `redis.call` 写命令由内层分发单独记录。
- **主从复制**：支持 `REPLICAOF host port | NO ONE`（`SLAVEOF` 同义）、`REPLCONF listening-port/capa/ack`、`PSYNC <replid> <offset>` 全量与部分重同步。主库维护 `master_repl_offset`、40 位十六进制 `repl_id` 与默认 1MiB 积压缓冲（`CONFIG SET repl-backlog-size`，下限 1KiB），每次写命令经 `repl_feed` 追加（附带必要的 `SELECT`），过期键删除与淘汰删除也以 `DEL` 传播；副本通过独立复制线程握手、接收 `CSDBRDB1` 内存快照（加载前清空本地库并重写本地 AOF）后按 RESP 流应用命令，期间按偏移回发 `REPLCONF ACK`，断线后按 `master_replid + offset` 尝试 `+CONTINUE` 续传，超出积压范围则回退全量。副本默认只读（`replica-read-only yes`，写命令返回 `READONLY`，且副本不按本地 `maxmemory` 自行淘汰，由主库淘汰并传播 `DEL`），`masterauth` 供连接带 `requirepass` 的主库时认证；`ROLE`、`INFO replication`、`HELLO` 的 role 字段按角色输出，`WAIT <numreplicas> <timeout_ms>` 会向副本发送 `REPLCONF GETACK` 要求立即回报 ACK 并等待达到指定数量（避免等副本每秒定时确认）。`REPLICAOF` 关系持久化到缓存目录下的 `replica.conf`（`host/port/masterauth`），重启自动恢复主从；`REPLICAOF NO ONE` 会删除该文件。全量同步时主库只在生成内存快照期间持锁，快照发送由后台线程在锁外完成，发送期间的新写命令进入该副本的 pending 队列、快照发完后按序补发再转为 online，慢副本不会阻塞主库与其他副本（发送超时 2 秒自动放弃本次同步）。限制：仅 csdbm 节点之间互通（快照为私有 `CSDBRDB1`，不与官方 Redis RDB 互通），不支持链式级联副本、哨兵/Cluster 自动故障切换，全量同步的内存快照生成阶段仍需持全局命令锁。
- **并发模型**：accept 线程为每个连接创建工作线程（客户端线程内解析 RESP 并分发命令），全局命令锁 `s->lock` 串行执行命令，客户端输出缓冲各自带互斥量以支持发布订阅推送。

测试脚本：

```powershell
python tests/test_redis_cache.py 16379
python tests/test_redis_evict.py 16379
python tests/test_redis_ext.py 16379     # 位操作 / HLL / GEO / Stream
python tests/test_redis_repl.py 16500 16501   # 自带主/副本进程，分别用两个空闲端口
```

脚本覆盖 RESP3 握手/连接命令、string/list/hash/set/zset、扩展命令与数据结构（位操作、HyperLogLog、GEO、Stream 含阻塞 XREAD）、事务、Lua 脚本（含分布式锁）、管理命令、发布订阅、RESP2，以及 `SAVE/BGREWRITEAOF` 持久化触发（Stream/HLL/GEO 另经 AOF 与 RDB 重载验证）；额外可用 pig-boot 依赖中的 Lettuce 7.8 客户端验证 `SELECT 5 + HELLO 3` 握手与常用命令（已验证通过）。

## 文件格式（v5）

```
page 0        40B 页头 + 40B 库头（CSDBD004 / version=4 / 表数 / 目录页号 / 库级空闲页链）
目录页        40B 页头 + N × 40B 槽（表名 32B + 表块页号）
表块页        每表一个：40B 页头 + 56B 表头（CSDBTBL1）+ 32B 表名
数据页        40B 页头 + 14 × 280B 槽位，prev/next 串成全表扫描链
索引叶页      253 × 16B，id → (数据页, 槽位)
索引内部页    253 × 16B，子树最小 key → 子页号
空闲页        page_type=0，挂在库级或表级 free_page_head 链上
```

- 页头 40B：页号、类型、层、条目数、prev/next、整页 FNV-1a 校验和、页级 `page_lsn`（最后一次写入该页的 redo LSN）。
- 删除行打墓碑（`id <= 0`），槽位进空闲槽链；`insert` 优先复用空闲槽，再考虑新页。
- 缓冲池（`bufpool.c`）：进程级共享 64 帧 CLOCK 缓存，所有 `pager` 句柄复用；页帧记录 `data / clean / dirty / txn_id / no_redo`。事务内单条语句只改缓存并写 `REDO_PAGE`（`pg->log_dirty`），不立即写数据页；脏页在淘汰、显式 `flush`、CHECKPOINT 或进程退出 `atexit` 时刷盘，写盘前保证对应 redo 已 `fsync`（WAL）。截断/原子替换文件时失效对应页帧。`pager` 的 `FILE*` 关闭 stdio 缓冲，避免与缓冲池刷盘句柄读到旧页。
- Redo：`<库>.csdb-redo`，只记页级物理差异字节段（REDO_PAGE）与 TXN_BEGIN/COMMIT/ABORT、CHECKPOINT。数据页落盘前必须先追加 REDO_PAGE 并 `fsync`；LSN 是记录结束处的逻辑字节位置。CHECKPOINT（`redo_checkpoint`）按每批 16 页分批刷该库全部脏页，追加 CHECKPOINT 记录；仅当全部脏页刷完、无活动事务时才压缩日志（重置 `base_lsn` 并截断到 32B 文件头）并清空 undo。`redo_maybe_checkpoint` 在脏页 ≥ 48 或 redo ≥ 1MB 且当前无活动事务时自动触发 CHECKPOINT。
- Undo：`<库>.csdb-undo`，保存未提交事务的前像：结构性页修改记整页前像 `UNDO_PAGE`（同事务同页只记一次），行级 UPDATE / DELETE（墓碑与空闲链后继两段字节）以及复用空闲槽的 INSERT 记行片段前像 `UNDO_ROW`（页内偏移 + 长度 + 旧字节，同事务同页同片段只记一次）；页/行被修改前先落盘并 `fsync`。多活动事务下按 `txn_id` 隔离，COMMIT/ROLLBACK 只通过 `undo_remove_txn` 删除本事务记录、保留其它活动事务前像；无活动事务的检查点才整体清空，只保留 32B 文件头。回滚（含保存点回滚）先还原整页前像再按行前像写回行片段，避免同页并发事务的其它行修改被整页覆盖；崩溃恢复同样分两遍应用整页/行前像。
- 并发控制（`lock.h/lock.c`）：进程级锁管理器 `lock_mgr_t`（函数指针对象），锁键为 `(db_path, page_no, slot)`：页锁 `slot=LOCK_SLOT_NONE`，行锁用真实槽位。页 S 与页 S 兼容、页 S 与行锁兼容、页 X 与同页所有行锁冲突；行锁仅同槽位冲突（S/S 兼容，任一 X 互斥），不同槽位互不阻塞。普通 UPDATE 与 DELETE 走 `pager_write_row`：只取行 X 不取页 X，只捕获 `UNDO_ROW`（DELETE 写墓碑与空闲槽链后继两段；表头空闲链指针写入元数据页仍持元数据页 X）；复用空闲槽的 INSERT 也改走行级写路径（行 X + 行 UNDO_ROW，不取数据页 X、不改页头）；追加新槽的 INSERT、B+ 树分裂/合并、索引页删除/插入、页分配的结构写仍取页 X 与 `LOCK_PAGE_EXTENT` 伪页锁。事务句柄以 `txn_id` 为锁所有者，严格 2PL：锁持有到 COMMIT/ROLLBACK 统一释放；非事务 pager 句柄通过 `new_owner()` 申请唯一临时 owner，`pager_close` 只释放本句柄请求的锁。冲突时登记等待者并在条件变量上睡眠（默认等锁超时 1000ms），等待期间通过 `engine_gate_leave_for_wait()` 临时让出存储闸门，让持锁会话的 COMMIT/ROLLBACK 或其它会话继续执行；释放锁时广播唤醒等待者，成功后自动继续本语句。等待前用 wait-for graph（DFS 找环）做死锁检测；S→X 升级若仍有其它持有者（例如别的会话读索引页留下的页 S）与普通冲突一样进入等待队列，环由 wait-for graph 判定；检测到环时按事务代价（`add_cost` 累计的已修改行/页数，释放 owner 时清零）选牺牲者：环上代价最小的事务被标记为牺牲者并唤醒，其等待请求返回“检测到死锁，当前事务被选为牺牲者并回滚”并由服务端回滚该事务，代价相同时请求者自己当牺牲者；请求者不是牺牲者时继续等锁，直到牺牲者回滚释放后成功。`NOWAIT`（`UPDATE/DELETE/INSERT ... NOWAIT`）：冲突时不让出闸门、不登记等待者，立即返回 `LOCK_WAIT_NOWAIT` 与“NOWAIT：目标行/页正被其他会话锁定，立即返回”；等锁超时返回“锁等待超时（目标页正被其他会话锁定）”。`SHOW LOCKS` 返回当前持有/等待数与累计统计（`waits/timeouts/deadlocks/victim_aborts/nowait_denied/wait_ms`）。缓冲池页帧新增 `claim`（认领）：修改页字节前若帧内还有上一个写者尚未落 redo 的脏差异，先把差异段按原 `txn_id` 写出 `REDO_PAGE` 再切换写者，使同页多事务交错写入时 redo 归属按事务切分。
- 服务端并发模型（`serve.c` + `gate.h/gate.c`）：mongoose 事件循环只负责收发 HTTP，`/sql` 与 `/graphql` 请求复制参数后交给 16 线程固定工作线程池异步执行，结果用 `mg_wakeup` 回到事件循环再写响应；每个会话有独立互斥量保证同一会话请求串行（事务句柄不会被并发改写），不同会话可并行进入。所有存储引擎调用持有进程级 `engine_gate`，使缓冲池、事务登记、redo/undo 文件与锁表无需各自加锁；唯一让出闸门的位置是等锁。等待者栈上仍使用的页帧通过 `pinned`（`pager_get` 等锁期间）和 `lock_mgr->has_any_holder()`（只保护正在等的所有者持有的页）禁止淘汰。
- 事务模型：最多 8 个活动事务，事务状态收在 `txn_t` 对象里，由调用方（服务端会话表）持有句柄；事务内每条语句只写脏页 redo 并留脏页在缓冲池，不逐语句刷数据页、也不打 CHECKPOINT。COMMIT 只保证 redo 提交点落盘：先补齐尚未写日志的脏页 redo，再写 TXN_COMMIT，随后只删除本事务 undo 并释放本事务全部页锁，数据页留待后续淘汰或 CHECKPOINT 刷盘；自动提交语句通过隐式事务执行同样的加锁/undo/提交流程，并按阈值触发 `redo_maybe_checkpoint`。`ROLLBACK` 用 undo 前像整页还原（跳过本事务新页）、截断本事务新页、释放本事务锁并做一次完整 CHECKPOINT；`CHECKPOINT` 需在事务外显式执行（`STMT_CHECKPOINT`）。Redo 日志中 TXN_BEGIN/COMMIT/ABORT 按 `txn_id` 配对，TXN_GROW 记录事务首次扩展文件页的起始页号；进程崩溃后启动时 `redo_recover` 重放已提交页变化、按 undo 还原所有未提交事务并只截断未提交事务新页，最后补 ABORT/CHECKPOINT。

## 测试

```powershell
# 全链路回归：构建 + 工具新鲜度预检 + 小库导入 + 起服务 + SQL/GraphQL + fm 校验（564 例）
powershell -ExecutionPolicy Bypass -File scripts\regress.ps1 -Port 18093
```

覆盖：范围查询与比较符、`LIKE`、`DISTINCT`、投影/排序/LIMIT、`AND/OR` 组合、聚合/GROUP BY/HAVING/聚合排序、事务保存点、缓冲池脏页延迟落盘与淘汰回滚、COMMIT 不刷页（redo 重放/崩溃恢复）、自动提交延迟落盘与显式 `CHECKPOINT`、多活动事务与页级 S/X 锁（同页写写阻塞超时/不同页并行、防脏读、COMMIT 释放锁后可见、按事务清理 undo、双事务崩溃只回滚未提交事务）、多线程真实等锁（等待期间其它会话查询不受阻、提交唤醒等待者无需重试、死锁检测并回滚牺牲者、超时语义保留）、行级锁（同页不同行并发 UPDATE、同行写写等待并唤醒、点查/范围/全表扫描防脏读、行级 Undo 回滚不覆盖同页其它行、保存点行级回滚、同页并发行更新崩溃恢复）、v6.3 并发线收尾（DELETE 行级写与行级回滚还原、空闲槽复用 INSERT 行级写与回滚、NOWAIT 立即拒绝、SHOW LOCKS 统计、按事务代价选死锁牺牲者、提交/未提交删除崩溃恢复、页帧认领下的同页交错写崩溃恢复）、v7.0 第 1/2 步（统一行视图下通用表主键约束、SELECT */点查/范围/排序/LIMIT/EXPLAIN、事务回滚主键索引、非首列主键、无主键表、260 行触发单叶分裂为两层、`index 表名` 重建与无主键拒绝、DROP 后不可查）、v7.0 第 3 步（列名延迟到执行期按表 schema 解析：通用表列投影、任意列 WHERE/LIKE、decimal 按数值比较与聚合、NULL 不参与聚合、GROUP BY/HAVING、多列 ORDER BY 各自 ASC/DESC、16 列上限、未知列/LIKE 用在非文本列/SUM 文本列拒绝、EXPLAIN 多列排序与分组、GraphQL 通用表字段投影与未知字段校验）、v7.0 第 4 步（通用表 UPDATE/DELETE：改名/改 decimal/置 NULL/类型与长度校验/未知列拒绝/改主键 id 同步改索引 key 与重复或非正拒绝、行级墓碑删除与空闲槽复用行级写、事务内更新+删除+复用插入回滚还原行与索引、保存点回滚、同页不同行并发行级锁与同行 NOWAIT、通用表 GraphQL 插入（含小数字面量/可空省略 NULL/主键判重/未知字段/缺 NOT NULL 字段）/更新/删除回显、NOT NULL 列置 NULL 拒绝、无主键表 UPDATE/DELETE 拒绝）、DDL（建表/删表/隔离/DESCRIBE）、CRUD、GraphQL 单表与多表、fm 元数据与下探、B+ 树借条与合并、页校验和损坏拒绝。

工具自带单元测试：

```bash
cd tools/csdb-fm && npm test && npm run smoke
cd tools/csdb-client && npm test
cd tools/csdb-gd && npm test
```

当前结果：`csdb-fm` 21/21（内存 fixture 已同步 40B 页头与 253 条索引容量）+ TUI 冒烟通过；`csdb-client` 4/4；`csdb-gd` 11/11。`csdb-fm` 仍是只读 v4 学生布局查看器（多表库只展开目录第一张表；通用 schema 表的行按 `student_t` 固定布局解码的限制见其 README）。

MySQL 协议兼容验证：使用标准 `mysql-connector-j` 8.0.33 与 9.5.0 实测连接、`SHOW`、DDL/DML、事务回滚、PreparedStatement、`DatabaseMetaData.getTables()` 以及 80 次连续短连接回收。

## 已知限制（教学定位）

- **并发控制是行级锁 + 进程级存储闸门**：已支持最多 8 个活动事务、16 线程异步请求、页/行 S/X 锁、条件变量等待队列、wait-for graph 死锁检测与代价评估牺牲者、`NOWAIT` 与 `SHOW LOCKS` 统计。UPDATE、DELETE 的数据页修改与复用空闲槽的 INSERT 已走行级写路径（行 X 锁 + 行片段 `UNDO_ROW`）；但 DELETE/INSERT 仍要改表头空闲链（元数据页 X 锁）与索引页（B+ 树索引页 X 锁，含 S→X 升级等待），这些锁持有到提交，所以同一张表上只要还有别的事务通过索引读过同一索引叶页（页 S 持到提交），另一个事务的 INSERT/DELETE 就会等锁直至超时或对方提交；纯 UPDATE 之间可真正按行并发。真正按行/键并发的 DML 还需要索引页行级锁或键值级锁（latch+锁分离）、间隙锁/MVCC；没有可切换隔离级别，扫描仍按读已提交加行 S（未提交行会阻塞读，不是快照读）。redo 差异段已按事务切换点用页帧 `claim` 切分归属（极端交错写不再依赖行前像 Undo 校正已提交数据），但仍是“整帧差异段”粒度而非行级 redo 记录。存储执行仍由进程级 `engine_gate` 串行化，多个请求只有在等锁时才真正并行推进，不是多核并行存储引擎；同会话请求由会话锁串行。`NOWAIT` 只支持 UPDATE/DELETE/INSERT；工作线程池固定 16 个，超过 16 个请求同时等锁会占满线程池。保存点前像只保存在事务内存中（不写独立日志），崩溃时仍按 Undo 回滚整个未提交事务。回归脚本会把旧 dist 的工具自动重建，避免工具落后于数据格式。
- **DDL 不支持事务**：`CREATE/DROP TABLE` 必须在事务外执行；不带列定义的 `CREATE TABLE` 仍只建表名，沿用 280B/11 列学生结构。
- **通用表读写能力（v7.0 第 4 步完成）**：解析器只做语法解析、列名统一延迟到执行期按目标表 `row_desc_t` 解析（`stmt_t` 列下标上限 11 → 16，列名 31 字节），学生表与通用表共用同一执行路径。通用表已支持全部 `SELECT` 形态：列投影（`SELECT *` 返回 schema 列名列表）、任意列 `WHERE`（`= / >= / > / <= / < / LIKE` 及与 `id` 点查/范围/`AND`/`OR` 组合）、`DISTINCT`、`LIMIT`、`ORDER BY` 多列（每列独立 `ASC/DESC`，含按 `GROUP BY` 列或 SELECT 中聚合值排序）、聚合 `COUNT(*) / COUNT(col) / SUM / AVG / MIN / MAX`（NULL 不参与，`decimal` 列按数值比较、聚合、排序：`SUM/AVG` 输出两位小数，`MIN/MAX` 输出原始文本）、单列 `GROUP BY` + `HAVING`、`EXPLAIN` 计划、`DESCRIBE`、`INSERT`（主键判重/自增索引维护/空闲槽复用/事务回滚）与 `DROP`；`UPDATE 表 SET 列 = 值 WHERE id = N`（单列赋值，按 schema 校验类型/长度/NOT NULL，可置 NULL；改 `id` 时同步删除旧主键 key、插入新 key 并判重/校验正整数，行级写：行 X 锁 + 行片段 `UNDO_ROW`）；`DELETE FROM 表 WHERE id = N`（行级墓碑 + 空闲链头更新 + 主键索引删除，事务/保存点回滚完整还原行与索引）；GraphQL 通用表查询按字段名投影（上限 16 字段，NULL→null、int→数字、其余字符串，`__typename` 为 `"Row"`，未知字段在执行期报错）与变更 `insertStudent/updateStudent/deleteStudent` 带 `table` 参数按 schema 列名校验、缺省可空列写 NULL、回显变更后行（GraphQL 数值字面量支持小数）。仍未支持：GraphQL 通用表筛选参数（仅支持 `id / minId / maxId / first` 参数，无任意列过滤）；`UPDATE` 仍为单列赋值（多列需分多条语句）；通用表上的 `INSERT` 按列数位置取值（不支持部分列名清单）；没有 `id int` 列的通用表没有主键索引，只能全表扫描，按 `WHERE id` 的查询/UPDATE/DELETE 报错。`LIKE` 只支持文本列（`varchar/char/date`），整数/小数列用 `LIKE` 报错。
- **只索引主键**：非 id 列过滤走全表扫描；没有二级索引、JOIN、子查询。聚合支持 `GROUP BY` 单列、`HAVING` 聚合谓词，以及按分组键或 SELECT 聚合值排序；暂不支持多列分组、`GROUP BY` 表达式、`ROLLUP`、`DISTINCT` 与聚合/GROUP BY 混用，也不能按未出现在 SELECT 中的聚合排序。`LIKE` 不支持 `ESCAPE` 和字符集排序规则；`AVG` 保留两位小数，整数 `SUM` 可能溢出。
- **固定学生表结构不变**：不带列定义创建的仍是 280B 行宽、11 列；文本列定长，超长截断。
- **单文件单库**：一个 `.csdb` 就是一个库，最多 32 张表，没有用户/权限/鉴权。
- 磁盘格式按小端写死；换大端机器需要 C 端和 csdb-fm 一起改。

## 下一步

- 查询层：两表 JOIN（嵌套循环起步）、非 id 列二级索引 + 优化器选索引、`IN`、多列 `GROUP BY`、多列 `UPDATE` 赋值、GraphQL 任意列过滤参数。
- 工具层（可选增强）：`csdb-fm` 支持切换多表并解析通用 schema 表（列定义在 `TABLE_SCHEMA_OFF`）的行；有 `csgv` 环境时补跑 `mysql-connector-j` 兼容冒烟并覆盖事务/并发用例。
- 并发控制（后续真正缺的部分）：索引叶页的行级/键值级锁（消除 INSERT/DELETE 与其它事务索引读的页级互斥）；间隙锁防止范围幻读；MVCC / 快照隔离或可切换隔离级别；把工作线程池改为请求级非阻塞锁等待；把 redo 页差异归属从“整帧差异段按事务切分”细化到行级 redo 记录。

## 版本

- **v7.0-step5-wrapup（当前）**：v7.0 收尾与工具层核对。`csdb-fm` 单元测试的内存 fixture 仍按 v5 之前的 32B 页头 / 254 条索引容量构造，7 例失败；已把 fixture 页头、页体偏移统一改为 `PAGE_HEADER_SIZE=40` / `PAGE_BODY_OFF=40`（库头魔数在页体偏移 40），索引容量断言改为 `IDX_REC_CAP == 253`，其余断言随偏移更新，`npm test` 21/21 通过；`csdb-fm/README.md` 页头说明同步为 40B（新增 `page_lsn`）、容量 253，并在已知限制中注明只按固定 11 列学生结构解析表块与行、不解析通用 schema 表（`version=2`）列定义。`csdb-client`（4/4）、`csdb-gd`（11/11）单元测试通过；`csdb-fm` TUI 冒烟对新导入库通过。JDBC 驱动只通过 HTTP `/sql` 访问服务（v7.0 第 3/4 步未改返回格式），本机无 JDK/Maven，`scripts\jdbc-smoke.ps1` 未重跑。引擎代码未改，全量回归保持 564 例通过。
- **v7.0-step4-generic-writes**：通用表写路径与 GraphQL 变更。`stmt_t` 新增延迟 UPDATE 字段（`upd_col_name / upd_val[256] / upd_is_null`）与 `stmt_parse_update_raw()`：`sql.c` 的 `UPDATE` 只记录列名与文本值，执行期在 `exec_update` 按目标表分支处理——学生表仍转成 `stmt_parse_update` 的固定布局 `assign`（保持原校验/错误），通用表用新增 `schema_encode_cell()` 按 `table_schema_t` 校验编码单列（int 范围、decimal 精度、varchar/char/date 与长度、NULL 位图与 NOT NULL 拒绝）；`UPDATE` 走行级写：行 X 锁 + 行后读当前行校验存活与主键一致 + `pager_write_row` 整行写（行片段 `UNDO_ROW`），改 `id` 列时新值须正整数且不与他人重复，先删旧 key、再插新 key（同一事务内撤销/重做覆盖行与索引页）。`DELETE` 通用表路径：行 X 锁 + 校验存活与主键 + 16 字节行级写墓碑与空闲链后继 + 表头空闲链更新 + 主键索引删除；无主键表 UPDATE/DELETE 报错。`genrow_insert` 空闲槽复用改走行级写（行 X 锁 + 探测首字节非存活 + `pager_write_row`，不取数据页 X 锁、不改页头）；并修复同事务“DELETE → 复用空闲槽 INSERT → ROLLBACK”的撤销区间重叠问题：复用插入把行拆成前 16 字节与尾部两段写，与 DELETE 的 16 字节行片段撤销区间不重叠，回滚后原行完整还原（`exec_insert` 学生表复用槽路径同步改为分段写）。`serve.c` GraphQL：`gql_table_kind()` 探测目标表是通用 schema 表还是旧式学生表；通用表 `insertStudent` 按 schema 列名校验（未知字段、缺 NOT NULL 列、缺省可空列写 NULL）、`schema_encode_row` + `genrow_insert` 并回显行视图；`updateStudent` 逐字段 `stmt_parse_update_raw` + `exec_update` 后回显；`deleteStudent` 回显行视图快照（`gql_collect` 新增通用表首行快照 `snap_desc/snap_row/snap_is_schema` 与 `gql_snap_obj()`）；旧式学生表与旧式 11 列布局表保持原三列逻辑。GraphQL 词法数字 token 支持小数（`score: 77.5`，执行期按列类型解析）。回归：原 `gt-unsup-update/delete` 2 例改为正向断言（临时行 9），新增 70 例 `q4-* / q4-nn-* / gql-q4-*`（更新/删除可见性、decimal 与 NULL、类型/长度/NOT NULL/未知列拒绝、改主键与重复/非正拒绝、空闲槽复用、事务内更新+改主键+删除+复用插入回滚、保存点回滚、同页不同行并发行级锁与同行 NOWAIT、无主键表写拒绝、GraphQL 通用表插入/小数字面量/省略可空列/主键判重/未知字段/缺 NOT NULL 字段/更新/删除回显/变更后查询），回归 492 → 564 例。已知边界：`UPDATE` 仍只支持单列赋值；GraphQL 通用表无任意列过滤参数；JDBC 冒烟本环境无 JDK/Maven 未重跑。
- **v7.0-step3-deferred-columns**：解析器列名延迟到执行期按表 schema 解析。`stmt_t` 改为保存列名（`proj_name / sel_col_name / agg_col_name / group_col_name / having.col_name / filter_col_name / pred2.col_name / order[].col_name`）与解析后的列下标两套字段，列下标上限 11 → 16（`STMT_MAX_COLS = GEN_MAX_COLS`），`ORDER BY` 改为 `stmt_order_t order[8]` 多列结构（每列独立 `desc`，聚合排序项存函数与参数列名）；新增 `stmt_resolve()` / `stmt_resolve_pred()` 在打开表拿到 `row_desc_t` 后完成列名校验、下标解析与类型校验：未知列、`LIKE` 只支持文本列、`SUM/AVG` 只支持数值列、整型/小数列要求数字字面量、`HAVING` 文本/数值阈值选择。`sql.c` 的 SELECT 列表/聚合/WHERE 非 id 过滤/AND-OR 第二谓词/GROUP BY/HAVING/ORDER BY 全部只记名字；`GROUP BY` 非分组列、`ORDER BY` 未选中聚合等语义校验改为按名字比较。`rowview` 新增 `ROW_COL_DECIMAL`：通用表 `decimal` 列在比较（`row_view_cmp`）、`WHERE` 比较符、`SUM/AVG/MIN/MAX` 聚合、`HAVING`、分组/多列排序中按数值处理（`SUM/AVG` 两位小数，`MIN/MAX` 输出原始文本，NULL 不参与）；`row_view_get_int` 拒绝小数列，新增 `row_view_get_decimal` / `row_desc_col_is_numeric`。执行器：`exec_query_cb` 排序分支收集后按结果行描述符解析 `ORDER BY` 多列；AND 第二谓词在首行描述符上解析；全表/过滤/OR 扫描解析后执行；`exec_aggregate_cb` 先载入目标表描述符（空表聚合也能解析列名），聚合累加器支持 decimal 双精度之和/最值，分组输出记录改为多列排序键（每列独立 ASC/DESC）。`serve.c` 去掉“通用表只放行 `SELECT *`”的限制，查询入口统一用表 `row_desc_t` 做 `stmt_resolve` 并返回精确错误；`sql_collect_row` 按列名取投影列，`EXPLAIN` 计划按列名/多列 ORDER BY 生成，聚合列名按 SELECT 项列名/聚合参数名生成（不再依赖学生表列下标）。GraphQL：`parse_selection` 不再按学生表列白名单拒绝字段（只收集字段名，上限 16、列名 31 字节），执行期用 `gql_validate_fields` 按目标表 schema 校验并报“未知字段 X”。新增 80 例回归（`q3-*` / `wide-*` / `gql-generic-*`：通用表列投影、点查投影、NULL 字段、任意列 WHERE/LIKE、decimal 数值比较非字典序、AND/OR/BETWEEN 组合、未知列/LIKE 非文本/SUM 文本拒绝、多列 ORDER BY 混合 ASC/DESC、聚合含 NULL/decimal、GROUP BY/HAVING、分组多列排序、EXPLAIN、16 列投影/过滤/聚合、16 字段 GraphQL 投影与未知字段校验），原 `gt-unsup-*` 3 例改为正向断言，回归 412 → 492 例。当时边界（v7.0 第 4 步已完成）：通用表 `UPDATE/DELETE`、GraphQL 变更与 `genrow_insert` 空闲槽复用行级写；GraphQL 通用表无任意列过滤参数；JDBC 冒烟本环境无 JDK/Maven 未重跑。
- **v7.0-rowview-pk**：第 1 步统一行视图 + 第 2 步通用表主键 B+ 树索引。新增 `rowview.h/rowview.c`（`row_desc_t` / `row_view_t` 及存活、NULL、整数、文本、比较、CSV、主键列查找接口），学生表（固定 11 列）与通用 schema 表（按列定义）的描述符统一，`exec_row_cb` 改为接收 `const row_view_t *`，执行器的扫描、范围、点查、ORDER BY、过滤、AND/OR、聚合/GROUP BY/HAVING（NULL 不参与 COUNT(col)/SUM/AVG/MIN/MAX）、UPDATE/DELETE/INSERT 全部改走行视图，不再直接解引用 `student_t`；`row_vec_t` 按值保存描述符副本。通用表接入 serve 统一执行器：移除 `SELECT *` 走 `genrow_scan_csv` 的特判，放行与列下标无关的 `SELECT * [WHERE id …] [ORDER BY id] [LIMIT n] [DISTINCT]` 与 `EXPLAIN`，其余形态明确报“通用表暂不支持该查询形态（v7.0 第 3 步支持）”，UPDATE/DELETE 明确报“通用表暂不支持（v7.0 第 4 步）”；GraphQL 通用表结果按 schema 列名输出 JSON（NULL→null、int→数字）。主键约定：带列定义的表列名 `id` 必须为 `int`（建表校验并强制 NOT NULL），值须为正整数且全表唯一（`genrow_insert` 先 `btree_lookup` 判重再写行并 `btree_insert` 维护索引）；`index.c:build_index_table` 通用化，`csdbm <库> index [表名]` 可为通用表重建主键索引，无 `id int` 列的表报错；修复 `btree_insert` 树高为 1 的单叶根满分裂时把旧叶误按内部页读取的缺陷（按 `index_height == 1` 取旧叶最小键，新根两路内部页，树高变 2）。新增 53 例 `gt-*` 回归（`gt`/`gt2`/`gt_nopk`/`gt_big`：建表与 id 类型校验、主键非空/正数/判重、SELECT */点查/范围/比较符/ORDER BY/LIMIT/EXPLAIN、不支持形态、事务回滚移除与提交保留索引项、非首列主键、无主键表、260 行单叶分裂后点查与范围、停服 `index gt_big` 重建与 `index gt_nopk` 拒绝、DROP 后不可查），回归 359 → 412 例。当时边界（v7.0 第 3 步已放开）：通用表列投影/非 id 过滤/聚合/多列排序与 GraphQL 字段投影待第 3 步；通用表 UPDATE/DELETE 与 `genrow_insert` 空闲槽复用行级写待第 4 步；JDBC 冒烟本环境无 JDK/Maven 未重跑。
- **v6.3-concurrency-wrap-up**：并发控制线收尾。DELETE 改走行级写路径：先取行 X 锁再校验，墓碑与空闲槽链后继两段用 `pager_write_row`（行 X + 行片段 `UNDO_ROW`），不再取数据页 X / 捕获整页前像（表头空闲链仍写元数据页 X、索引删除仍索引页 X）；复用空闲槽的 INSERT 同样走行级写路径并校验槽位仍是墓碑，槽位异常拒绝覆盖；append INSERT / B+ 树结构写仍页 X。缓冲池新增 `claim`（页帧认领）：写前发现帧内留有别的事务未落 redo 的差异段时，先按原 `txn_id` 写出 `REDO_PAGE` 再切换写者，收窄同页多事务交错写的 redo 归属窗口。锁管理器：新增 NOWAIT（`acquire_ex(..., nowait)`，冲突立即返回 `LOCK_WAIT_NOWAIT`，`UPDATE/DELETE/INSERT ... NOWAIT`）、`SHOW LOCKS` 统计（`waits/timeouts/deadlocks/victim_aborts/nowait_denied/wait_ms` 与当前持有/等待数）、按事务代价（`add_cost` 累计修改行/页数，释放清零）选死锁牺牲者（代价最小者被唤醒返回死锁错误并回滚，请求者继续等锁；代价相同仍由请求者牺牲）；S→X 升级不再直接判死锁，与普通冲突一样等锁并由 wait-for 环检测判定。回归脚本增加工具新鲜度预检（src 比 dist 新则自动 `npm run build`）；新增 54 例 v6.3 回归（`v63-*`：DELETE 行级回滚还原、空闲槽复用行级写与回滚、NOWAIT 立即失败、SHOW LOCKS 统计、代价牺牲者、提交/未提交删除崩溃恢复、页帧认领下的同页交错写崩溃恢复），回归 305 → 359 例。已知边界：索引页仍持页 X；通用表 INSERT 复用槽未改行级路径；NOWAIT 仅 DML；JDBC 冒烟本环境无 JDK/Maven 未重跑。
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