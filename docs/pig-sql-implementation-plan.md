# pig /pig\_config SQL 兼容实现路线图

面向 `tests/pig.sql` 与 `tests/pig_config.sql` 两个 MySQL dump 的逐步落地方案。每个阶段都能单独编译、单独验收，并保持现有 `scripts/regress.ps1` 全绿。

> 进度：Phase 0–7 已完成（冒烟脚本、执行链路、多库/词法、CREATE TABLE 全语法 + schema v2、变长行 slotted 页 + PT_OVERFLOW 溢出页、INSERT 列清单/默认值/NULL/NOW()/类型规范化/主键唯一键查重/AUTO_INCREMENT、通用表 UPDATE + `REPLACE()`/`NOW()`/多列 SET/AND 谓词、通用表 SELECT 投影/WHERE/聚合/ORDER BY/LIMIT/EXPLAIN 与动态缓冲及 2.1 验收断言）。

## 1. 目标

在 csdb 上**正确执行**两个 dump，并把数据完整落盘、可查询、可回滚：



```
make
# 启动工作目录服务（--db 可选，指定默认库）
.\build\csdbm.exe build\pigrun --serve 18250 --db main
# 用客户端整文件执行
node tools\csdb-client\dist\cli.js -P 18250 -f tests\pig_config.sql
node tools\csdb-client\dist\cli.js -P 18250 -f tests\pig.sql
```

“正确执行” 的口径见第 2 节；不是把语句吞掉当 no-op，而是建表结构、数据、约束元数据、事务与 UPDATE 结果都对。

## 2. 验收口径（完成定义）

### 2.1 功能验收



| 检查项           | pig\_config.sql                                                                                                                                                   | pig.sql                                                                                                                                                                                                                                                                                                                 |
| ------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 所有语句返回 `ok:1` | 62 / 62                                                                                                                                                           | 817 / 817                                                                                                                                                                                                                                                                                                               |
| `SHOW TABLES` | 12 张                                                                                                                                                              | 48 张                                                                                                                                                                                                                                                                                                                    |
| 有数据的表 / 总行数   | 3 张 / **9** 行（`config_info=7, roles=1, users=1`）                                                                                                                  | 19 张 / **634** 行                                                                                                                                                                                                                                                                                                        |
| 重点表行数         | `config_info=7`                                                                                                                                                   | `sys_area=31, sys_dept=14, sys_dict=22, sys_dict_item=74, sys_i18n=68, sys_menu=123, sys_oauth_client_details=4, sys_post=1, sys_public_param=25, sys_role=2, sys_role_menu=123, sys_user=1, sys_user_post=1, sys_user_role=1, sys_user_dept=1, gen_field_type=49, gen_group=4, gen_template=45, gen_template_group=45` |
| 大字段           | `config_info.content` 约 1.5KB                                                                                                                                     | `gen_template.template_code` 最大 **约 15.6KB**（单条 INSERT 16.8KB），与源文件按 MySQL 转义解码后逐字节一致                                                                                                                                                                                                                                   |
| 特殊值           | 两条 UPDATE 后 `config_info.id=1`：`md5='9ed950c40a8c97dbae4275619d3ebe87'`，`content` 同时含 `never-refreshable: datasource`、`worker-id:`、`datacenter-id:`；`\n` 已解码为真实换行 | `sys_menu.menu_id=4015` 的 `create_time/update_time` 为执行时 `NOW()`；其余 NULL / 空串 / 单引号等值正常                                                                                                                                                                                                                                 |
| 元数据           | `DESCRIBE` 显示正确的类型 / 可空 / 主键                                                                                                                                      | 同左                                                                                                                                                                                                                                                                                                                      |
| 事务            | `ROLLBACK` 能把 UPDATE 后的 `content` 还原                                                                                                                              | 每个 `BEGIN…COMMIT` 正常提交，脏页最终落盘，重启后数据仍在                                                                                                                                                                                                                                                                                   |

> 注：
>
> `pig.sql`
>
>  中 
>
> `sys_api_key`
>
>  前没有 
>
> `DROP TABLE IF EXISTS`
>
> ，同一库
>
> **二次执行**
>
> 到该表会报 “表已存在”，这是 dump 自身特性；冒烟脚本每次用全新文件。

### 2.2 回归验收



* `powershell -ExecutionPolicy Bypass -File scripts\regress.ps1 -Port <未被系统排除的端口>`：现有 305 例全过（注意本机 17934–18233 属于 Windows 排除端口段，选 18250 之后）。

* `tools\csdb-client` 单元测试：拆分器新增用例通过。

* 旧学生表路径（280B 定长行、B+ 树索引、行级锁）行为不变。

## 3. 实测现状与硬限制

对 `tests/pig.sql`（817 条）与 `tests/pig_config.sql`（62 条）按引号感知拆分后的统计，以及对应的代码限制：



| 能力          | 实测需求                                                                                                                                         | 当前实现                                                                               | 位置                                                         |
| ----------- | -------------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------- | ---------------------------------------------------------- |
| 语句类型        | `CREATE DATABASE`、`USE`、`SET NAMES`、`SET FOREIGN_KEY_CHECKS`                                                                                 | 无                                                                                  | `src/parser/sql.c` 的 `sql_parser_parse` 分派                 |
| 表数量         | pig.sql 48 张                                                                                                                                 | `DB_TABLE_MAX 32`                                                                  | `inc/storage/catalog.h`                                    |
| 每表列数        | 最大 27（`gen_table`），10 张表 >16 列                                                                                                               | `GEN_MAX_COLS 16`；`stmt_t.proj[11]/sel_*[11]/agg_*[11]/ins_vals[16][128]/row[280]` | `inc/storage/schema.h`、`inc/parser/stmt.h`                 |
| 列类型         | bigint、int、tinyint、smallint、decimal(p,s)、varchar(n)、char(n)、text、longtext、blob、date、time、datetime\[(n)]、timestamp；`unsigned`；`int(11)` 等显示宽度 | 仅 decimal/int/varchar/char/date                                                    | `parse_create`、`schema_from_coldefs`                       |
| 列长度         | `varchar(4096)`、`varchar(2000)` 共 5 列                                                                                                        | `varchar/char` 上限 1024                                                             | `schema_from_coldefs`                                      |
| 行宽          | 4 张表声明宽度 > 4056B；单值 15.6KB                                                                                                                   | 定长行、必须 `row_size <= PAGE_BODY_SIZE(4056)`                                          | `schema_from_coldefs`、`schema.h` 行布局                       |
| 行输出 / 编码缓冲  | 15.6KB 值                                                                                                                                     | `tmp[128]`、`raw[1025]/esc[2060]`、`line[2048]`、`serve.c cols[768]`                  | `schema.c`、`serve.c`                                       |
| 列属性         | `CHARACTER SET`、`COLLATE`、`COMMENT`、`AUTO_INCREMENT`、`DEFAULT NULL/常量/CURRENT_TIMESTAMP[(3)]`、`ON UPDATE CURRENT_TIMESTAMP`                  | 只认 `NULL/NOT NULL/DEFAULT 常量`，其余报 “约束不支持”                                          | `parse_create`                                             |
| 表级约束        | `PRIMARY KEY (单/复合) USING BTREE`、`UNIQUE KEY`、`KEY/INDEX`、`CONSTRAINT … FOREIGN KEY … REFERENCES … ON DELETE/UPDATE`                         | 不解析（解析到列清单结尾 `)` 直接要求结尾）                                                           | `parse_create`                                             |
| 表选项         | `ENGINE=InnoDB`、`AUTO_INCREMENT=N`（64 位）、`DEFAULT CHARSET`、`COLLATE`、`ROW_FORMAT`、`COMMENT`                                                  | 不解析                                                                                | `parse_create`                                             |
| INSERT 形态   | 459 条无列清单、175 条带列清单；单行 VALUES                                                                                                                | 只支持 `INSERT INTO t VALUES (...)`，值截断 127B，最多 16 列                                  | `parse_insert`、`stmt_t.ins_vals`                           |
| INSERT 值    | `NULL`、`\n \r \t \' \" \\` 转义、`NOW()`（1 处）、最长 15.6KB                                                                                         | lexer 把 `\n` 存成 `n`；token 上限 255B；无 `NOW()`                                        | `lex_next`、`parse_insert`                                  |
| UPDATE      | 2 条：多列 SET、`REPLACE(col, from, to)`、`WHERE id=? AND data_id=?`，在 `BEGIN…COMMIT` 内                                                            | 固定 11 列学生表、单列、简单值、`WHERE id=N`                                                     | `parse_update`、`exec_update`                               |
| 通用表查询       | 验收需要 `COUNT(*)`、投影、`WHERE`                                                                                                                   | 仅 `SELECT * [LIMIT]`、`DESCRIBE`、`INSERT`                                           | `exec.c`、`server_exec_sql`                                 |
| 客户端 `-f`    | pig.sql 字符串内 **998 个分号**                                                                                                                     | 按每个 `;` 硬切                                                                         | `tools/csdb-client/src/repl.ts` 的 `takeCompleteStatements` |
| HTTP `/sql` | 单条 SQL 最大 **16.8KB**                                                                                                                         | `char sql[4096]` + `extract_json_str` 截断                                           | `src/command/serve.c` `server_handle_http`                 |
| 事务分布        | pig.sql 39 个 `BEGIN/COMMIT`（单事务最多 123 条 INSERT）；pig\_config.sql 11 个（UPDATE 在事务中）；所有 INSERT 都在显式事务内                                          | 事务已可用（最多 8 活动事务）                                                                   | `txn.c`、`serve.c`                                          |

数据侧结论（已逐值校验）：没有 `int32` 溢出值（最大 1.6e8）、没有向 `NOT NULL` 列写 `NULL`、`varchar` 按字符数均未超长，因此类型收窄 / 约束冲突不是本次阻塞点。

## 4. 开工前要拍板的三个设计决策

### D1 多库语义（`CREATE DATABASE` / `USE`）

推荐：**库名映射为启动库同目录下的独立&#x20;**`.csdb`**&#x20;文件**，保持 “一文件一库”。



* `server_t` 增加 `db_root`（启动库路径的目录）和每个会话的 `current_db[64]`；默认库名 = 启动库文件名去掉 `.csdb`，解析到原始 `db_path`。

* `CREATE DATABASE [IF NOT EXISTS] name …`：目标为 `<db_root>/<name>.csdb`；不存在则 `pager_create` + `db_lib_init` + `flush` + 重置 redo 日志，存在且带 `IF NOT EXISTS` 则成功返回。

* `USE name`：会话存在事务句柄时拒绝（与 `CREATE/DROP TABLE` 同一条规则）；否则切换 `current_db`。

* 所有后续存储调用（`txn_begin`、`pager_open*`、`exec_*`、`redo_checkpoint`、`genrow_*`）改用**解析后的 db\_path**。

* `SHOW DATABASES`：扫描 `db_root/*.csdb`；`SHOW TABLES` 看当前库。

* 不推荐方案：把 `CREATE DATABASE/USE` 当 no-op —— `pig` 和 `pig_config` 会混进同一库，且 60 张表必然撞 `DB_TABLE_MAX`。

### D2 变长行与溢出页（核心改造）

推荐：**slotted 数据页 + 按列溢出页**，仅作用于通用表；旧学生表（`DB_TABLE_VERSION=1`，280B 定长）代码路径一行不改。



* 数据页页体：页头 40B 后是槽目录 `{uint16 off; uint16 len;}`（`len==0` 为空闲槽），行记录从页尾向前紧致排列，插入 / 更新不够时页内压缩（compaction）。

* 行记录 v2（列数可变、字节变长）：

  `[0] 存活标志 | [1] flags | [2..3] ncols | [4..] NULL 位图(ceil(ncols/8)) | 每列 4B 描述符 | 列数据...`

  描述符两种：内联（页内偏移 + 长度）或溢出（溢出页链首页号 + 总长度）。

* 溢出页：新页类型 `PT_OVERFLOW = 5`，40B 页头 + 净荷，`next_page` 串联；单列超过内联阈值（建议 1024B，或整行超过约 3000B 时把最大列转溢出）就写溢出链，挂在表的页链上（可复用 `hdr.free_page_head` 分配、释放时逐页 `db_free_page_push`）。

* 逻辑上不再有 `row_size`/`rows_per_page`；`db_header_t` 里 `row_size` 字段对通用表填 0 表示 varlen。删除 `DROP TABLE` 时要沿数据页→行的溢出描述符回收溢出页。

* 写路径与事务：通用表变长写继续用**页级 X 锁 +&#x20;**`pager_mark_dirty`**&#x20;全页前像 Undo**（`genrow_insert` 现有做法），`UPDATE` 采用 “删旧槽 + 插新槽”，不做原地原地挪动，避免行级片段 Undo 无法表达长度变化；redo 仍按页差异记录，回滚靠整页前像。

* 老通用表兼容：`TABLE_SCHEMA_MAGIC` 升版（如 `"GSC2"`，`version=2`），新代码拒绝旧 `GSC1` 通用表文件（教学项目重跑 `test.sql` 重建即可）；若必须兼容，可保留 v1 读写分支。

### D3 约束 / 注释的保留强度



* **必须存储并执行**：列类型、`NOT NULL`、`DEFAULT`（含 `CURRENT_TIMESTAMP`）、主键 / 唯一键列清单、`AUTO_INCREMENT` 标记、表选项 `AUTO_INCREMENT=N`。

* **建议存储、INSERT 时校验唯一性**：`PRIMARY KEY`、`UNIQUE KEY`（数据无冲突，普通全表扫描判重即可，不要求建二级索引）。

* **只解析、不参与执行**：`ENGINE`、`CHARSET/COLLATE`、`ROW_FORMAT`、`COMMENT`（列 / 表注释可丢弃，避免撑爆 meta 页）、`KEY/INDEX`（非唯一），`CONSTRAINT … FOREIGN KEY`（`FOREIGN_KEY_CHECKS=0` 场景；可把外键信息记进元数据但不强制）。

## 5. schema 元数据 v2 草案

当前 `table_schema_t` = 12B 头 + `gcol_def_t[16]`（76B / 列），存在表 meta 页 `TABLE_SCHEMA_OFF`（128）起，剩余 3968B。v2 建议：



```
#define GEN_MAX_COLS 32
#define GEN_MAX_KEYS 8
#define GEN_DEFAULT_LEN 32

typedef struct {              /* ≈ 84B/列，27~32 列仍 < 2900B */
    char     name[32];
    uint8_t  type;            /* 扩展 gcol_type_t */
    uint8_t  flags;           /* NOT_NULL | UNSIGNED | AUTO_INC | HAS_DEFAULT | DEFAULT_NOW | ON_UPDATE_NOW */
    uint8_t  charset;         /* 0=默认 1=utf8 2=utf8mb4 */
    uint8_t  collate;         /* 0=默认 1=bin 2=general_ci */
    uint16_t arg1, arg2;      /* 长度/精度/小数位/时间精度 */
    uint16_t dflt_len;
    uint16_t reserved;
    uint32_t off;             /* 仅用于旧定长布局兼容，v2 可填 0 */
    char     dflt[32];
} gcol_def_t;

typedef struct {              /* ≈ 48B/键 */
    char     name[32];
    uint8_t  kind;            /* 1=PK 2=UNIQUE 3=INDEX 4=FK */
    uint8_t  ncols;
    uint8_t  cols[6];
} gkey_def_t;

typedef struct {
    uint32_t magic;           /* "GSC2" */
    uint8_t  version;         /* 2 */
    uint8_t  ncols;
    uint8_t  nkeys;
    uint8_t  reserved;
    uint32_t auto_inc;        /* 下一自增值低 32 位；完整 64 位见下 */
    uint64_t auto_inc64;
    gcol_def_t cols[GEN_MAX_COLS];   /* 32*84 = 2688 */
    gkey_def_t keys[GEN_MAX_KEYS];   /* 8*48 = 384 */
} table_schema_t;                    /* 总计 ≈ 3092B < 3968B，单页可放 */
```



* 类型枚举：`GCOL_DECIMAL / GCOL_TINYINT / GCOL_SMALLINT / GCOL_INT / GCOL_BIGINT / GCOL_VARCHAR / GCOL_CHAR / GCOL_TEXT / GCOL_BLOB / GCOL_DATE / GCOL_TIME / GCOL_DATETIME / GCOL_TIMESTAMP`，`longtext` 归 `GCOL_TEXT`，`datetime(n)` 用 `arg1=n`。

* `schema_load` 校验 `magic/version/ncols<=GEN_MAX_COLS`；`DESCRIBE` 的 `schema_type_name` 覆盖新类型（`bigint unsigned`、`varchar(255)`、`datetime(3)` 等）。

* 若日后要坚持保存注释，把注释放第二张 `PT_META` 页（`meta_page` 后接续页），不塞进 3968B。

* Phase 3 实际落地：头结构增加 `uint32_t row_size`（旧定长兼容行宽，0 表示变长行），`gcol_def_t` 80B、`gkey_def_t` 40B、`table_schema_t` 2912B（单页剩余 3968B 足够）；`schema_load` 兼容读旧版 `GSC1` 并转换为 v2。过渡方案：≤16 列且全部定长、总宽 ≤ `PAGE_BODY_SIZE` 的表继续走旧定长行编码/扫描（保证 `tests/test.sql` 可重复执行），其余表 `row_size=0` 暂拒 INSERT，待 Phase 4 的 `vrow` 接管（已由 Phase 4 接管）。

## 6. 分阶段落地

每阶段建议单独提交；阶段内先写失败用例（或冒烟脚本断言），再实现，再跑 `scripts\regress.ps1`。

### Phase 0：冒烟脚本与基线（0.5 天）



* 新增 `scripts\pig-smoke.ps1`（可参考 `regress.ps1` 的起库 / 健康检查 / JSON POST 写法）：


  * 参数 `-Port`（默认 18250）、`-Only config|pig|all`。

  * 新建临时目录 `build\pigrun-<guid>\`、初始化空库（可用 `csdbm build\students.csv import <dir>\seed.csdb` 后删表，或直接调用新加的空库创建入口）、起服务。

  * 内置**引号感知拆分器**（PowerShell 实现）或调用客户端 `-f`；逐条 POST `/sql`，统计每类语句 ok/fail 并输出前 N 条错误。

* 当前基线：`pig_config.sql` 62 条全失败，`pig.sql` 817 条全失败（后续每阶段记录通过数变化）。

* 验收：脚本能跑完并打印汇总；不修改任何引擎代码。

### Phase 1：执行链路（客户端拆分 + 服务端 SQL 长度）

改动：



1. `tools/csdb-client/src/repl.ts` 的 `takeCompleteStatements` 改为状态机：单引号 / 双引号（支持 `\` 转义与 `''`）、反引号、`--` 行注释、`/* */` 块注释内的 `;` 不作为切分点；`runSqlBatch` 保持 “失败继续、最终退出码 1”。同步补 `src/test/` 单测，`npm run build` 更新 `dist`。

2. `src/command/serve.c`：

* 去掉 `char sql[4096]`；按 `hm->body.len` 堆分配，新增 `extract_json_str_alloc()`（完整 JSON 字符串解码：`\" \\ \/ \b \f \n \r \t \uXXXX`(UTF-8 编码)，正确定位同层键，不靠前缀扫描）；`job->sql` 接管所有权。

* 检查 `mg_wakeup` 路径与 `sql_job_t` 大小（传的是指针，无影响）。

验收：



* `node tools\csdb-client\dist\cli.js -P 18250 -e "SELECT 1"` 行为不变；`-f tests\test.sql` 正常。

* 拆分器单测：`SELECT 'a;b';`、`'it''s;ok'`、模板里 `` `a;b` ``、`-- x;y` 等不被误切。

* POST 一条 16KB 的 `SELECT '...'`（或 `CREATE TABLE`）返回 “解析失败 / 表不存在” 等业务错误，而不是截断后的 `语句后有多余内容`。

* `regress.ps1` 305 例通过。

### Phase 2：词法 + 库级语句（`CREATE DATABASE` / `USE` / `SET`）

改动：



1. `src/parser/sql.c`：

* `lexer_t` 支持 `T_QIDENT`（反引号标识符，` ` \`\` 转义为反引号）；标识符 / 关键字判断统一走 `lx->text`。

* 字符串 token 动态化（或让 `stmt_t` 持有 arena，Phase 5 一起做；本阶段可先提供 `sql_unescape_mysql(dst, cap, src, len)` 处理 `\n \r \t \0 \b \Z \' \" \\` 与 `''`）。

* 新增语句类型与解析：`STMT_CREATE_DB`、`STMT_USE`、`STMT_SET`（`SET NAMES x`、`SET FOREIGN_KEY_CHECKS = 0|1`）；`stmt_t` 增加 `db_name[32]`、`if_not_exists` 等字段。

1. `src/command/serve.c`：

* `session_slot_t` 增加 `current_db`；新增 `resolve_db_path(server, sess, path_buf)`；`server_exec_sql` 内所有存储调用换成解析后的 `db_path`。

* `CREATE DATABASE`：`pager_create` + `db_lib_init` + 落盘（或用独立 `engine_create_db()` 封装，按 import 的初始化流程处理 redo/undo 文件）；`IF NOT EXISTS` 已存在返回 ok。

* `USE`：事务活动中拒绝；库文件不存在报错。

* `SET`：返回 ok（可记到会话槽，无实际作用）。

* `SHOW DATABASES` 列目录 `*.csdb`。

验收：



* `CREATE DATABASE IF NOT EXISTS `pig\_config`DEFAULT CHARACTER SET utf8mb4 COLLATE utf8mb4_general_ci; USE`pig\_config`; SET NAMES utf8mb4; SET FOREIGN_KEY_CHECKS = 0;` 连续执行均 ok；`SHOW DATABASES` 出现 `pig_config`；`SHOW TABLES` 为空。

* 冒烟脚本跑 `pig_config.sql`：前 4 条通过，第 5 条 `DROP TABLE IF EXISTS` 通过，第 6 条停在 `CREATE TABLE`（解析错误）。

* 默认库（启动参数路径）的 `SHOW DATABASES` 结果保持原有格式，`regress.ps1` 305 例通过。

### Phase 3：CREATE TABLE 语法 + schema v2

改动：



1. `parse_create`（`src/parser/sql.c`）重写为通用 DDL 解析：

* 类型：`bigint[(m)] [unsigned]`、`int/integer[(m)] [unsigned]`、`tinyint[(m)]`、`smallint[(m)]`、`decimal|numeric(p,s)`、`varchar(n)`、`char(n)`、`text`、`longtext`、`blob`、`date`、`time[(n)]`、`datetime[(n)]`、`timestamp[(n)]`；类型名大小写不敏感（`sys_role_widget` 用大写 `BIGINT/VARCHAR`）。

* 列属性循环：`CHARACTER SET x`、`COLLATE x`、`NOT NULL`、`NULL`、`DEFAULT NULL|'str'|数字|CURRENT_TIMESTAMP[(n)]`、`ON UPDATE CURRENT_TIMESTAMP`、`AUTO_INCREMENT`、`UNSIGNED`、`COMMENT '...'`（解析后丢弃）。

* 顶层项分派：以 `` ` `` 开头为列定义；否则解析表级约束：`PRIMARY KEY (...)`、`UNIQUE KEY name (...)`、`KEY|INDEX name (...)`、`CONSTRAINT name FOREIGN KEY (...) REFERENCES tbl (...) [ON DELETE ...] [ON UPDATE ...]`，支持末尾 `USING BTREE`；括号内列名解析成 schema 下标（可延后到 schema 组装阶段）。

* 表选项尾：`ENGINE=...`、`AUTO_INCREMENT=N`（`strtoull`，64 位）、`DEFAULT CHARSET=...`、`COLLATE=...`、`ROW_FORMAT=...`、`COMMENT='...'`，循环到 EOF。

* `stmt_t` 增加 `gkey_def_t keys[GEN_MAX_KEYS]`、`nkeys`、`auto_inc`、`table_comment` 可省。

1. `inc/storage/schema.h` + `src/storage/schema.c`：

* 新枚举 / 新 `gcol_def_t`/`gkey_def_t`/`table_schema_t`（见第 5 节）；`schema_from_coldefs` 不再计算固定行宽、不再限制 1024/4056，列数上限 32；校验：decimal `1<=p<=18`、时间精度 `0..6`、`varchar/char` 长度 `1..65535`、列名唯一、主键列存在且非空。

* `schema_store/load` 写 `GSC2`；`schema_type_name` 输出完整类型（含 `unsigned`/ 精度）。

* 本阶段 `schema_row_to_csv`/`schema_encode_row` 可先保留旧实现，待 Phase 4 替换（新表暂不能插数据）。

1. `inc/storage/catalog.h`：`DB_TABLE_MAX` 提到 64（目录页容量 `CAT_CAP=101` 足够）；`db_table_create_schema` 放开 `row_size<=PAGE_BODY_SIZE` 校验（varlen 表 `hdr.row_size=0`）；`db_table_list` 调用方数组同步。

2. `serve.c`：`DESCRIBE` 适配新类型；建表提示信息去掉固定行宽；`CREATE TABLE` 遇到同名仍报 “表已存在”（与 MySQL 一致）。

验收：



* 用冒烟脚本执行两个文件的全部 `CREATE TABLE`：`pig_config.sql` 12 张、`pig.sql` 48 张创建成功；`SHOW TABLES` 数量正确；`DESCRIBE gen_table` 27 列、`DESCRIBE config_info` 17 列且类型正确；重启服务后 `SHOW TABLES`/`DESCRIBE` 仍正确（schema 已落盘）。

* `regress.ps1` 通过（注意回归里带列定义的建表用例改用新 schema 后，`DESCRIBE` 输出前 3 列格式保持不变；`test.sql` 可重新执行）。

### Phase 4：变长行存储 + 溢出页

改动（建议新增 `inc/storage/vrow.h` / `src/storage/vrow.c`，与旧 `record.c`/`schema.c` 分离，降低回归风险）：



1. `page.h`：新增 `#define PT_OVERFLOW 5u`；`page_type_name` 补名称。

2. `schema.c`：新行编码 / 解码：

* `row_v2_encode(schema, vals, null_mask, nvals, &rowbuf, &overflow_list)`：生成行记录 v2，超阈值列写溢出描述符；`rowbuf` 动态（`malloc` 增长）。

* `row_v2_decode(schema, pager, rowwork)`：按描述符读内联或溢出链，得到每列 `(ptr,len,is_null)`；提供 `row_v2_to_csv`（动态缓冲，大字段转义由调用方 `sb_t` 承接）。

* 溢出页：`ovf_write(pg, txn, hdr, data, len, &first_page)`、`ovf_read(pg, first_page, out, len)`、`ovf_free(pg, hdr, first_page)`；页头 `page_type=PT_OVERFLOW`，`next_page` 串链，页体可用 4056B，最后一页 `n_slots`/`frag_bytes` 可存本页有效长度。

1. slotted 数据页（`vrow.c`）：

* `vpage_init(pg, page)`、`vpage_find_free(pg, page, need)`（必要时页内 compaction）、`vpage_insert(pg, hdr, slot_dir...)`、`vpage_delete`、`vpage_update_move`、扫描迭代器 `vrow_scan_begin/next`。

* 空闲槽链：可以在槽目录里用 `off=0,len=0` 标记空闲，另设每页空闲槽计数；跨页新页用 `db_data_page_new` + `pg->init_page(PT_DATA)`，`hdr.data_first/data_last` 沿用。

1. `genrow_insert` 改用 vrow；`genrow_scan_csv` 改用迭代器 + 动态 CSV 缓冲（回调签名可保持 `const char *csv`，即可容忍 16KB 行）；`db_table_drop` 遍历数据页时回收溢出页链。

2. 事务 / 锁：`vrow_*` 写页前 `pg->lock_x(page)`（或经 `mark_dirty` 自动取 X 锁）并 `mark_dirty` 捕获整页前像；溢出页分配用 `pg->grow`（事务回滚按 `txn->grow_npage` 截断）；避免走 `pager_write_row` 行级路径。

3. 缓存注意：缓冲池 64 帧，16KB 行会占用多个溢出页；确认 `pager_flush_path_batch` / `redo_checkpoint` / 淘汰回滚对 `PT_OVERFLOW` 页无特殊假设（页类型只在 `page_type_name`/ 校验出现）。

验收：



* 单元测试（可在 `serve` 外写 C 小测试或走 SQL）：`CREATE TABLE t (id bigint, body longtext)`，插入 20KB 字符串，`SELECT *` 读回逐字节一致；`ROLLBACK` 后表为空且文件可被 `CHECKPOINT` 清理；`DROP TABLE` 后页数回收（`--meta` 或内部统计）。

* 把 `pig.sql` 的 634 条 INSERT 全量执行成功；`pig_config.sql` 的 9 条 INSERT 执行成功。

* `SELECT * FROM gen_template LIMIT 45` 能返回 45 行且不截断；`sys_job` 等宽 schema 建表后插一条样本正确。

* 现有 `regress.ps1` 中通用表 INSERT/`SELECT *`/`DESCRIBE`（v4.7 用例）按新格式全部通过（相关断言如提示文案 “行宽 N 字节” 需同步调整）。

* Phase 4 实际落地：
  * `page.h` 新增 `PT_OVERFLOW 5u`，`page_type_name` 输出 `overflow`。
  * 新增 `inc/storage/vrow.h` / `src/storage/vrow.c`：行记录 v2 = `[alive][flags][ncols][NULL 位图 ceil(ncols/8)][每列 4B 描述符][内联列数据]`；描述符 `bit31=1` 为溢出首页页号，否则 `bits[15:0]=行内偏移, bits[30:16]=长度`；单列 >1024B 或行记录超出 4000B 时写 `PT_OVERFLOW` 溢出链（页头 `n_slots`=本页有效字节、首页 `reserved`=整列总长、`next_page` 串链，页体可用 4056B）。
  * slotted 数据页：页头 `n_slots` 槽数、槽目录 `{uint16 off; uint16 len;}` 从 `PAGE_BODY_OFF` 向右、行数据从页尾向左，`free_off` 记录行区起点；`len==0` 为空闲槽，插入优先复用；空间不足时 `vpage_compact` 页内整理；提供 `vpage_init/find_free/insert/delete` 与 `vrow_scan_begin/next`。
  * `genrow_insert` / `genrow_scan_csv` 对 `row_size==0` 表切换到 vrow 路径（≤16 列定长表仍走旧兼容路径）；扫描先复制行记录再解码，避免解码溢出列时缓冲池淘汰当前数据页帧；`stmt_t.ins_null` 与 `genrow_insert` 的 NULL 位图扩为 `uint32_t`，支持 32 列；`db_header_load` 允许 v2 `row_size==0`。
  * 事务/锁：`vrow_*` 通过 `pg->lock_x` + `pg->mark_dirty` 捕获整页前像；溢出页 / 新数据页用 `pg->grow`（回滚按 `txn->grow_npage` 截断）或复用表空闲页链；`db_table_drop` 遍历数据页槽位，收集并回收各行溢出页链与数据页。
  * 验证：`make` 无警告；新增 `tests/vrow_storage_test.c` 全部通过（20KB 字符串跨 6 个溢出页往返逐字节一致、事务 ROLLBACK 后仅保留已提交行并可 CHECKPOINT、DROP 后空闲页回收 ≥7 页、100 行跨多页 slotted 插入/删除/复用空闲槽、20 列高下标 NULL 位图）；`scripts/regress.ps1 -Port 18250` 305/305；`tests/test.sql` 重跑通过；`scripts/pig-smoke.ps1` 中 `pig.sql` CREATE 48/48、INSERT 458/634（此前被 Phase 3 过渡守卫拒绝的 127 条变长表 INSERT 已全部成功；剩余 176 条为带列清单 INSERT，需 Phase 5 解析器）、`pig_config.sql` 的 9 条 INSERT 同样因带列清单待 Phase 5；HTTP SQL 实测变长表 INSERT / SELECT * / NULL / BEGIN…ROLLBACK / DROP 后重建复用均正确。

### Phase 5：INSERT 语义增强

改动：



1. 解析器（`parse_insert` + `stmt_t`）：

* 支持可选列清单：`INSERT INTO `t` (`c1`,`c2`) VALUES (...)`，存列名数组 `ins_cols[32][32]`、`has_col_list`。

* 值不再定长：`stmt_t` 改为持有堆上的 `ins_vals[32]`（复用解析阶段 arena，`stmt_t` 增加 `void *arena`；新增 `stmt_free(stmt_t*)`，`serve.c` 所有返回路径、`distinct_scan` 拷贝等注意由原 stmt 统一释放）。

* 值表达式：`NULL`、单 / 双引号字符串（MySQL 转义解码后存入 arena）、整 / 小数、`NOW()`/`CURRENT_TIMESTAMP`（标记 `VAL_NOW`，执行时取当前本地时间 `YYYY-MM-DD HH:MM:SS`）。

* 列数上限 32；值长度上限按 64KB 兜底（本次最大 15.6KB）。

1. 执行（`serve.c` 通用表 INSERT 分支 / `genrow_insert`）：

* 列清单 → schema 下标映射；无列清单要求值个数 == schema 列数；未知列报错。

* 省略的列：有默认值填默认（`DEFAULT CURRENT_TIMESTAMP` 取当前时间；数字 / 字符串默认原样），否则 NULL；再走 `NOT NULL` 校验。

* 表达式值按列类型校验 / 规范化：`bigint/int` 用 `strtoll`（64 位）、无符号校验；`tinyint/smallint` 范围；`decimal` 沿用 `parse_decimal`；`datetime/timestamp` 接受 `YYYY-MM-DD HH:MM:SS[.f]`（`datetime(3)` 保留 3 位）；`date` 沿用 `valid_date`；`time` `HH:MM:SS`；`varchar/char` 按 UTF-8 字符数判长度（不按字节），存原始字节。

* 主键 / 唯一键查重：数据页扫描对比（注意比较按列类型：数值按值、文本按字节）；冲突返回错误（dump 数据无冲突）。`AUTO_INCREMENT`：值缺省时分配表计数器并回写 `auto_inc`（本次 dump 不依赖，但一并实现）。

* 更新 `serve.c` 里 `const char *vals[GEN_MAX_COLS]` 等数组到 32。

1. 仍是 “通用表 INSERT 自动提交” 或显式事务内执行 —— 保持现有隐式事务包装。

验收：



* `pig.sql` 817 条全部通过（Phase 3+4+5 之后冒烟脚本 `pig.sql` 应 817/817）；`pig_config.sql` 除 2 条 UPDATE 外全通过。

* 行数校验：对 19 张有数据表 `SELECT COUNT(*)` 与第 2 节一致（`COUNT(*)` 若未在 Phase 7 前实现，可先用 `SELECT *` 数行）。

* 转义校验：`sys_oauth_client_details.additional_information` 读回为 `{"enc_flag":"1","captcha_flag":"1"...}`（`\"` 变 `"`）；`gen_template.template_code` 中 `\n` 为真实换行、`\'` 为单引号。

* 错误用例：未知列、值个数不符、NOT NULL 插 NULL、bigint 非法值报明确错误；`ROLLBACK` 能撤销一批 INSERT。

* `regress.ps1` 通过（原有通用表 INSERT 用例的提示 / 行为保持一致）。

* Phase 5 实际落地：
  * 解析器：`stmt_t` 新增 `ins_cols[32][32]`、`has_col_list`、`nins_cols`、`ins_now`、`void *arena`，`ins_vals` 改为 `const char *[32]` 指针数组；新增 `stmt_free(stmt_t*)`（arena 块链表统一释放），`sql_parse` 失败路径自动清理，`serve.c` 在 INSERT 分支统一释放。
  * `lexer_t.text` 扩展到 64KB（`LEX_TEXT_CAP 65536`）并增加 `overflow` 标记；`parse_insert` 支持可选列清单、`NULL`、`NOW()`/`CURRENT_TIMESTAMP`（可带可选精度括号）、单/双引号字符串与数字/裸标识符，值动态分配进 arena；列清单与 VALUES 个数不匹配延迟到执行器报明确错误。
  * `schema.c` 新增共享的 `schema_normalize_value`：decimal/整型范围与规范化、`date`、`time HH:MM:SS[.f]`、`datetime/timestamp YYYY-MM-DD HH:MM:SS[.f]`（按列精度保留小数位）、`varchar/char` 按 UTF-8 字符数检查、`text/blob` 64KB 上限；旧定长行路径与 vrow 路径统一调用。
  * `schema.c` 新增 `genrow_check_unique`：扫描定长/变长现有行检查 `PRIMARY KEY` 与 `UNIQUE KEY` 冲突（唯一键含 NULL 按 MySQL 语义跳过），冲突返回主键/唯一键名称与列值；`vrow.c` 的本地校验逻辑收敛到 `schema_normalize_value`。
  * `serve.c` 新增 `server_exec_insert_stmt`：列清单→schema 下标映射（未知列/重复指定/个数不匹配报错）、缺省列按 DEFAULT / DEFAULT CURRENT_TIMESTAMP / AUTO_INCREMENT / NULL 补齐、NOT NULL 校验、`NOW()` 取当前本地时间 `YYYY-MM-DD HH:MM:SS`、规范化后先查重再写入、AUTO_INCREMENT 缺省分配并回写 `table_schema_t.auto_inc64`（显式值也推进到 `max(next, v+1)`）；保持隐式事务 / 显式事务与回滚逻辑。
  * 验证：`make` 无警告；`build/vrow_storage_test.exe` 全部通过；`scripts/pig-smoke.ps1` 中 `pig.sql` **817/817**（INSERT 634/634）、`pig_config.sql` **60/62**（仅剩 2 条 Phase 6 的 `UPDATE ... REPLACE(...)`）；行数与第 2 节一致（pig 19 张表共 634 行、pig_config `config_info=7, roles=1, users=1`）；`sys_oauth_client_details.additional_information` 读回为 `{"enc_flag":"1","captcha_flag":"1","online_quantity":"1"}`，`gen_template.template_code` 与 `config_info.content` 含真实换行与单引号；HTTP 专项用例覆盖未知列、列清单/值个数不匹配、NOT NULL 插 NULL、bigint 非法值、主键/唯一键冲突、DEFAULT/NOW()/AUTO_INCREMENT、类型规范化（`'007'`→`7`）与 BEGIN…ROLLBACK 撤销批量 INSERT 均通过；`scripts/regress.ps1 -Port 18250` **305/305**；`tests/test.sql` 经客户端执行通过。

### Phase 6：通用表 UPDATE + `REPLACE()`

改动：



1. `stmt.h` 扩展通用 UPDATE 结构（保留旧字段兼容学生表路径）：



```
#define UPD_MAX_ASSIGN 32
#define UPD_MAX_WHERE  16
typedef enum { UEXPR_CONST, UEXPR_NULL, UEXPR_REPLACE } uexpr_kind_t;
typedef struct {
    uexpr_kind_t kind;
    int  col;                 /* REPLACE 的源列 */
    char *s1, *s2;            /* REPLACE 的 from/to（已 unescape，arena 持有） */
    char *val; int is_null;   /* 常量 */
    int  val_now;             /* NOW() 常量 */
} upd_expr_t;
typedef struct { int col; filter_op_t op; int is_null; int64_t ival; char *sval; } upd_pred_t;
/* stmt_t 新增：char upd_set_col[UPD_MAX_ASSIGN][32]; upd_expr_t upd_set[UPD_MAX_ASSIGN]; int nupd_set;
 *           upd_pred_t upd_where[UPD_MAX_WHERE]; int nupd_where; */
```



1. `parse_update`（`sql.c`）重写：

* `UPDATE [backtick]TABLE SET col = expr [, col = expr ...] WHERE pred [AND pred ...]`

* `expr` 支持：常量（数字 / 字符串 / NULL）、`NOW()`、`REPLACE(col, str, str)`（列名必须是目标表列，字符串同样走 MySQL 转义解码）。

* 谓词支持 `列 op 值`，`op ∈ {=, !=, <>, <, <=, >, >=}`，连接词只做 `AND`（如需 `OR` 可后续加括号支持）；保留旧写法 `UPDATE 表 SET 单列 = 值 WHERE id = N` 的解析结果与旧执行器路径兼容（根据目标表是学生表还是 schema 表分流）。

1. 执行新增 `genrow_update(db_path, txn, pg, hdr, schema, st)`（可放 `vrow.c` 或 `serve.c` 调 `vrow` 接口）：

* 页 X 锁 + 全页前像 undo（整条语句一个隐式事务时按现有 `BEGIN` 隐式事务流程，或显式事务内复用 `sess->txn`—— 注意 pig\_config 的 UPDATE 在显式事务里，必须写 `sess->txn`）。

* 扫描所有有效行；按 `WHERE`（多列 AND，数值按数值比较、文本按字节比较）过滤；对命中行求值所有赋值（`REPLACE` 对当前列值做二进制的全量查找替换，未命中保持原值；`NOW()` 取当前时间）；`NOT NULL` 等校验；重新编码为 varlen 行，原地更新（同槽覆盖，不够则删旧槽 + 插新槽）；统计 `affected` 返回给 `serve.c`。

* `serve.c` UPDATE 分支：解析后的表若为 schema 表走 `genrow_update`，否则走旧 `exec_update`；成功提示改为 `已更新 %d 行`（学生表仍为 1，不破坏旧断言）；失败且事务活动时保持现有自动回滚逻辑或按 lock 错误透出。

1. `SET` 表达式求值中 `NOW()` 与 Phase 5 共用 `now_str()` helper。

验收：



* `pig_config.sql` 62/62 全部通过。

* 查询验证（Phase 7 后可直接 SQL，之前可用 `SELECT * FROM config_info`）：`id=1` 行的 `md5='9ed950c40a8c97dbae4275619d3ebe87'`，`content` 里 `  cloud:` 下紧跟 `    refresh:`、`      never-refreshable: datasource`、`    nacos:`；`mybatis-plus` 段出现 `sequence:` 与 `worker-id:`/`datacenter-id:`；行数仍为 7。

* 回滚验证：`BEGIN; UPDATE config_info SET md5='x' WHERE id=1; ROLLBACK;` 后 md5 恢复原值，`content` 不变。

* `UPDATE` 未命中返回 0 行；多列赋值生效。

* `regress.ps1` 通过（旧学生表 UPDATE 语义不变）。

* Phase 6 实际落地：
  * 解析器：`stmt.h` 增加 `UPD_MAX_ASSIGN/UPD_MAX_WHERE`、`uexpr_kind_t`、`upd_expr_t`、`upd_pred_t`，以及 `stmt_t` 的 `upd_set_col/upd_set/nupd_set/upd_where/nupd_where`；`filter_op_t` 追加 `FILT_NE`。`sql.c` 词法新增 `!=`/`<>`（`T_NE`），重写 `parse_update`：支持多列 SET（常量、字符串、NULL、`NOW()/CURRENT_TIMESTAMP`、`REPLACE(col, from, to)`）与多谓词 AND（`= != <> < <= > >=`），字符串统一进 stmt arena；`stmt_free` 同步清理 UPDATE 字段。
  * 执行器：`serve.c` 新增 `server_exec_update_stmt`、`server_genrow_update`、`upd_collect_matches`、`upd_apply_one` 等：先按目标表版本分流（schema 表走通用路径，旧式 11 列学生表还原为旧 `stmt_parse_update` + `exec_update`，保持行锁/索引/提示兼容）；schema 表定长行直接覆盖行槽，变长行先删旧槽再插新记录（同页优先，放不下找其它页/新建数据页），新行编码时写新溢出页、落位后通过 `vrow_row_overflow_heads` + `ovf_free` 回收旧溢出链；WHERE 数值列按数值比较、其它列按字节比较；`NOW()` 整条语句取同一本地时间；自动提交开启隐式事务，显式事务复用 `sess->txn`。
  * `schema.h/schema.c` 导出 `schema_col_width` 供定长行解码使用；`exec.c` 与 `serve.c` 的过滤符 switch 补齐 `FILT_NE`。
  * 验证：`make` 无警告；`pig-smoke.ps1 -Only all -Strict` **879/879**（`pig_config.sql` **62/62**、`pig.sql` **817/817**，UPDATE 2/2）；`config_info.id=1` 的 `md5='9ed950c40a8c97dbae4275619d3ebe87'`，`content` 同时含 `never-refreshable: datasource`、`worker-id:`、`datacenter-id:` 且片段顺序正确，行数仍为 7；显式事务内 `UPDATE` 后 `ROLLBACK` 可完整还原 `content/md5`，未命中返回“已更新 0 行”，多列赋值与 `!=` 谓词生效，未知列报明确错误；定长 schema 表 UPDATE / `REPLACE` / 多谓词 / `NOW()` 专项通过；`regress.ps1` **305/305**；`vrow_storage_test` 通过；客户端 `npm test` **13/13** 且 `tests/test.sql` 经客户端执行通过。

### Phase 7：通用表查询与输出补齐（验收能力）

改动：



* `server_exec_sql` 的 `STMT_QUERY` 分支在 schema 表上也支持：`SELECT *`、指定列投影、`WHERE`（复用 Phase 6 `upd_pred_t`/ 解析逻辑，支持 `AND`）、`COUNT(*)`（及 `MIN/MAX/SUM/AVG` 按需）、`ORDER BY col [DESC]`、`LIMIT n`。执行方式：vrow 扫描 + 过滤 + 投影 / 聚合，输出 CSV。

* 去掉固定缓冲：`aggregate_json` 列名缓冲 `cols[768]` 改动态；`genrow_scan_csv` 行缓冲动态；`schema_row_to_csv` 返回堆缓冲或写入 `sb_t`。

* `DESCRIBE`：前 3 列保持 `Column,Type,Null` 以兼容现有回归；如需展示 Key/Default/Extra 追加列时同步更新回归断言。

* `SHOW TABLES` 数组使用新 `DB_TABLE_MAX`。

* 可选：`SELECT` 支持 `USE` 后的当前库；`EXPLAIN` 对通用表给简单计划行。

验收：



* 第 2.1 节所有校验 SQL 可执行并通过（脚本化断言）。

* `SELECT COUNT(*) FROM sys_menu` = 123；`SELECT COUNT(*) FROM gen_template` = 45；`SELECT data_id, md5 FROM config_info WHERE id = 1` 正确。

* `SELECT * FROM gen_template WHERE id = 7` 返回的 `template_code` 字符数与转义解码后的源文件一致。

* `regress.ps1` 305 例通过。

#### Phase 7 实际落地

* **解析**：`inc/parser/stmt.h` 增加 `q_generic / q_star / q_sel[] / q_where[] / q_has_order / q_order_col / q_limit`（`q_sel_t` 支持普通列与 `COUNT/SUM/AVG/MIN/MAX`）。`src/parser/sql.c` 新增 `select_needs_generic()` 轻量预扫描：发现非旧 11 列学生表标识符（含反引号列）时走 `parse_select_generic()`，其余查询保持原 `parse_select_legacy()`，不改变 305 条旧回归解析结果；`stmt_free()` 同步清理新字段。
* **执行**：`src/command/serve.c` 的 `STMT_QUERY` 分派先按表名查 catalog，命中 `DB_TABLE_VERSION_SCHEMA` 即进入 `server_exec_schema_query()`，否则回落旧学生表执行器（`q_generic` 指向非 schema 表时明确报错）。通用执行器包含：
  * `genq_build_plan()`：统一解析 `SELECT * / 列投影 / 聚合`（兼容旧解析器按学生列下标返回的 schema 查询，通过 `stmt_col_name()` 反查列名）、`WHERE`（复用 `upd_pred_t`，支持 AND，含 id 点查/范围、pred2 与多列条件）、`ORDER BY col [ASC|DESC]`、`LIMIT n`；暂不支持 GROUP BY / HAVING / DISTINCT / LIKE / OR，遇到时返回明确错误。
  * 扫描复用 `upd_collect_matches()`（签名扩展为显式谓词数组，定长与 vrow 行统一经 `upd_extract_fixed/vrow` 解码），聚合支持 `COUNT(*) / COUNT(col) / SUM / AVG / MIN / MAX`（空集除 COUNT 外输出空），排序使用稳定插入排序，输出 CSV 与 `columns` JSON 全程动态缓冲（`upd_sb_t` + `genq_csv_field` + `genq_json_field`）。
  * `EXPLAIN` 对 schema 表输出简易计划（SCAN / WHERE / PROJECT / AGGREGATE / SORT / LIMIT）。
* **动态缓冲**：新增 `agg_columns_json_alloc()` 替换固定 `cols[1024]` 聚合列名缓冲；`schema.c` 新增 `schema_row_to_csv_alloc()`（动态 CSV 字段转义），`genrow_scan_csv()` 定长分支改用该函数并移除 `char line[2048]`；`SELECT *` 的 schema 列名 JSON 改为动态构建。
* **验收脚本**：`scripts/pig-smoke.ps1` 新增 `-Verify` 开关与 C# 内联辅助（SQL 字符串解码、INSERT 指定列取值、CSV 行解析），执行第 2.1 节验收断言：表数量、重点表行数、投影/WHERE/AND、`MIN/MAX/SUM/AVG`、`ORDER BY DESC LIMIT`、UPDATE 后 `content` 标记与真实换行、`gen_template.id=7` 的 `template_code` 与源文件 MySQL 转义解码后逐字符一致（`SELECT template_code` 与 `SELECT *` 两种路径），以及通用表 `EXPLAIN`。
* **验证结果**：`make` 无警告；`scripts\pig-smoke.ps1 -Port 18250 -Only all -Verify -Strict` 语句 `pig_config.sql 62/62`、`pig.sql 817/817`，校验断言 `28/28` 通过（含 `sys_menu=123`、`gen_template=45`、19 张重点表共 634 行，`data_id/md5` 投影结果正确，`gen_template.id=7` 2498 字符一致，最大 `template_code`（id=43）15397 字符逐字符一致，`DESCRIBE` 前 3 列正确）；`regress.ps1` 305/305 通过；`vrow_storage_test`、客户端 `npm test` 13/13 与 `tests/test.sql` 客户端执行均通过。

### Phase 8：端到端脚本、回归与文档



* `scripts\pig-smoke.ps1` 完成最终断言（可加 `-Verify` 开关）：执行两个文件 + 行数 / 内容 / UPDATE / 回滚检查，全部通过时退出码 0。

* 更新 `README.md`：SQL 能力边界（新类型、多库、UPDATE 表达式、通用表查询）、文件格式章节（`PT_OVERFLOW`、slotted 页、schema v2）、测试章节、版本记录（新增 v7 条目）。

* 可选：`tools/csdb-fm` 的 `--meta` / TUI 适配 varlen 页与溢出页（至少不因 `row_size=0` 崩；其单元测试保持通过）。

* 最终检查：`git status` 只包含预期改动；`build\` 下临时产物不入库。

#### Phase 8 实际落地

* **`scripts/pig-smoke.ps1` 最终断言**：在 `Verify-Config` 增加 `BEGIN` → 多列 `UPDATE ... SET c_desc=..., md5=... WHERE id = 1 AND data_id = 'application-dev.yml'`（断言 `已更新 1 行`）→ 事务内读己写 → `ROLLBACK` → 校验原始 `c_desc/md5` 恢复；增加 `WHERE id = 999` 未命中返回 `已更新 0 行`；增加 `REPLACE(content, '___NO_SUCH_TOKEN___', 'x')` 未命中时 content 前后完全一致。在 `Verify-Pig` 增加 vrow 大表 `gen_template.id=7` 的 `BEGIN` → `UPDATE template_desc='phase8-rollback'`（`已更新 1 行`）→ 读己写 → `ROLLBACK` → 恢复原值断言。`-Verify` 总断言由 28 项增加到 40 项。
* **`README.md`**：顶部版本口径更新到 v7；目录结构补 `scripts/pig-smoke.ps1`、`tests/pig*.sql`、`tests/vrow_storage_test.c`；构建说明补 Windows GUI 子系统与父控制台附着；SQL 能力边界重写为多库、schema v2 类型/约束/表选项、跨列 INSERT、通用表 UPDATE 表达式与通用表 SELECT/EXPLAIN，同时保留旧学生表兼容边界；文件格式章节更新为 v7，补表块/schema v2、定长兼容行 vs vrow slotted 数据页、行记录 v2 与 `PT_OVERFLOW` 溢出链；测试章节补 `pig-smoke -Verify`、vrow 单测与客户端 13 例；已知限制与下一步同步刷新；版本记录新增 `v7.0-mysqldump`（含 `-mwindows` 无控制台窗口修复）。
* **Windows 控制台窗口修复**：`main.c` 增加 `win_console_init()`（附着父控制台、保留重定向、无控制台时输出到 NUL），`Makefile` 在 Windows 下链接 `-mwindows`；`objdump` 子系统为 `Windows GUI`，后台启动不再弹出命令行窗口，终端/管道输出仍正常。
* **最终验证**：`make` 无待编译项；`scripts\pig-smoke.ps1 -Port 18250 -Only all -Verify -Strict -NoBuild` → `pig_config 62/62`、`pig 817/817`、总计 `879/879`、校验 `pass=40 fail=0`；`scripts\regress.ps1 -Port 18252` → `REGRESS PASS (305 cases)`；`build\vrow_storage_test.exe` → `all checks passed`；`tools/csdb-client` `npm test` → 13/13 通过。清理 `build\` 下历史测试目录/日志/临时可执行文件，保留样例数据与 `csdbm.exe`；`git status` 仅含预期源码/脚本/文档/测试改动，`build\` 已被 `.gitignore` 忽略。

## 7. 关键接口清单（按文件）



| 文件                                                    | 现有符号                                                                       | 改动                                                                                                            |
| ----------------------------------------------------- | -------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------- |
| `tools/csdb-client/src/repl.ts`                       | `takeCompleteStatements`                                                   | 引号 / 注释感知拆分                                                                                                   |
| `src/command/serve.c`                                 | `server_handle_http`、`extract_json_str`、`server_exec_sql`、`session_slot_t` | 动态 SQL 缓冲；会话 `current_db` + 路径解析；`CREATE DB`/`USE`/`SET`；通用表 INSERT/UPDATE/SELECT 分派；去掉 `GEN_MAX_COLS` 假设的栈数组 |
| `src/parser/sql.c`                                    | `lex_next`、`parse_create`、`parse_insert`、`parse_update`、`sql_parser_parse` | 反引号、转义、新语句类型、新 DDL/DML 语法                                                                                     |
| `inc/parser/stmt.h`                                   | `stmt_t`、`stmt_type_t`、`filter_op_t`                                       | 新语句类型、键 / 列清单、UPDATE 表达式 / 谓词、值 arena                                                                         |
| `inc/storage/schema.h` / `schema.c`                   | `gcol_def_t`、`table_schema_t`、`schema_*`、`genrow_*`                        | v2 schema、类型扩展、varlen 编解码、溢出读写、扫描动态缓冲                                                                         |
| `inc/storage/vrow.h` / `vrow.c`（新增）                   | —                                                                          | slotted 页、行记录 v2、溢出链、通用表 UPDATE / 扫描迭代器                                                                       |
| `inc/storage/catalog.h` / `catalog.c`                 | `DB_TABLE_MAX`、`db_table_create_schema`、`db_table_drop`                    | 64 表、varlen 表校验、DROP 回收溢出页                                                                                    |
| `inc/storage/page.h`                                  | `PT_*`                                                                     | 新增 `PT_OVERFLOW=5`                                                                                            |
| `inc/storage/record.h`                                | `db_header_t`                                                              | 通用表 `row_size=0` 约定（结构大小不变）                                                                                   |
| `src/storage/pager.c` / `txn.c` / `undo.c` / `redo.c` | 现有页前像 / 差异日志                                                               | 原则上不改；仅确认新页类型与变长页离线 / 恢复语义（Phase 4 加回归）                                                                       |
| `scripts/pig-smoke.ps1`（新增）                           | —                                                                          | 端到端冒烟与验收断言                                                                                                    |
| `README.md`                                           | 能力边界 / 格式 / 版本 / 测试                                                        | Phase 8 更新                                                                                                    |

## 8. 测试矩阵



| 层级        | 用例                                                                                                                                    | 覆盖阶段 |
| --------- | ------------------------------------------------------------------------------------------------------------------------------------- | ---- |
| 客户端单测     | 字符串内 `;`、`''`、`--` 注释、`/* */`、反引号、窗口尾部残句                                                                                              | 1    |
| HTTP 入口   | 16.8KB SQL 完整到达；20KB 中文 / 转义 JSON；原有小请求兼容                                                                                             | 1    |
| 词法 / 库    | `CREATE DATABASE IF NOT EXISTS` 两次；`USE` 切库；事务内 `USE` 拒绝；`SET` no-op                                                                  | 2    |
| DDL       | 48+12 张表逐一建立；复合主键 / 唯一键 / 无主键表；`datetime(3)`、`varchar(4096)`、`longtext`、`blob`、`unsigned`、`ON UPDATE CURRENT_TIMESTAMP`；重启后 schema 仍在 | 3    |
| varlen 存储 | 插入 20KB 单值并读回；更新后长度变化；删除复用槽；溢出页回收；`CHECKPOINT`/ 崩溃恢复 / 回滚                                                                             | 4    |
| INSERT    | 列清单 / 无列清单、NULL、默认值、`NOW()`、转义 `\n \r \t \' \" \\`、bigint / 十进制 / 时间校验、唯一键冲突                                                          | 5    |
| UPDATE    | pig\_config 两条原样执行；多列 SET；REPLACE 未命中；WHERE 未命中（0 行）；`ROLLBACK` 还原；行锁 / 事务                                                            | 6    |
| 查询 / 验收   | 各表 COUNT、投影、WHERE、ORDER BY、LIMIT；`SELECT * FROM gen_template` 返回大字段                                                                   | 7    |
| 回归        | `scripts\regress.ps1` 305 例；`tests\test.sql`；`tools/csdb-client` npm test                                                             | 1–8  |

## 9. 风险与回滚



1. **变长存储改动面最大**：影响 `schema.c`、`catalog.c` 及事务恢复。缓解：新代码放 `vrow.c`，旧 `student_t` 路径零改动；旧通用表 `GSC1` 文件直接拒绝或保留只读兼容；Phase 4 完成后先跑全套回归 + 专门的回滚 / 崩溃测试再进入 Phase 5。

2. `stmt_t`**&#x20;改为持有堆内存**：`serve.c` 中 `stmt_t st` 是栈变量且有 `stmt_t distinct_scan = st` 拷贝，需明确 “由原 stmt 的 arena 统一释放、拷贝只借用指针”，避免栈爆炸（不能把 32×16KB 放进 `stmt_t`）。所有提前 return 路径用统一 cleanup。

3. **缓冲池 64 帧 vs 大字段**：16KB 行跨多个溢出页，事务中可能触发淘汰；WAL 已保证淘汰前先写 redo，但需在 Phase 4 增加 “单事务插入 45 条 gen\_template（15.6KB×15）” 压测，确认不丢页、回滚正确。

4. **端口排除**：本机 Windows 排除 17934–18233，测试用 18250+，脚本参数化端口。

5. **重复执行&#x20;**`pig.sql`：`sys_api_key` 无 DROP，二次执行报 “表已存在” 属预期；冒烟脚本每次新库。

6. **回滚策略**：每阶段独立提交，若 Phase 4 新布局不稳定，可在 `schema` 层用魔数版本开关切回旧实现（仅旧学生表 / 旧通用表），保证主线始终可回归。

## 10. 工作量粗估



| 阶段 | 内容                                  | 估时      |
| -- | ----------------------------------- | ------- |
| 0  | 冒烟脚本与基线                             | 0.5 天   |
| 1  | 客户端拆分 + 服务端动态 SQL                   | 0.5–1 天 |
| 2  | 词法 + 库级 / SET 语句 + 多库路由             | 1 天     |
| 3  | CREATE TABLE 全语法 + schema v2        | 1.5–2 天 |
| 4  | 变长行 + 溢出页 + 事务恢复验证                  | 2–3 天   |
| 5  | INSERT 语义（列清单 / 转义 / NOW / 默认 / 类型） | 1–1.5 天 |
| 6  | 通用表 UPDATE + REPLACE                | 1–1.5 天 |
| 7  | 通用表查询与动态输出                          | 1–1.5 天 |
| 8  | 端到端脚本、README、全量回归                   | 0.5–1 天 |

合计约 **9–13 个工作日**；关键路径是 Phase 4，建议按阶段顺序推进、每阶段收口后再进入下一阶段。