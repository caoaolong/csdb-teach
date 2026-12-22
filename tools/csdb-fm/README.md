# csdb-fm

可视化查看 csdb-teach **v4** 二进制格式的 TUI 工具：单一 `.csdb` 文件 = 库头 + 表目录 + 每表元数据块 + 数据页 + 内嵌 B+ 树索引。

解析逻辑与 `inc/storage/page.h`、`record.h`、`catalog.h`、`btree.h` 的 C 布局一一对应（x86-64 小端）。

> v4（`CSDBD004`）与 v3 不兼容：v3 的魔数是 `CSDBD003`、所有表共用一个 56B 元数据；v4 改成"一个库头 + 一张表目录 + 每表一份 88B 表块"，索引仍然内嵌在 `.csdb` 里。
> 打开 v3 或更旧的库会直接报「魔数不匹配」，请用 `csdbm <csv> import <库.csdb> [表名]` 重新导入。

## 安装与运行

```bash
cd tools/csdb-fm
npm install
npm run build

# TUI 交互查看（样例库由根目录 make + import 生成）
node dist/cli.js ../../build/students.csdb

# 或安装为全局命令
npm link
csdb-fm ../../build/students.csdb
```

需要 Node.js >= 18。文件整体读入内存（100 万行 ≈ 294MB），工具只读，不写文件。

## v4 文件结构

```
page 0        40B 页头 + 40B 库头（magic CSDBD004 / version=4 / row_size / table_count / catalog_page / free_page_head）
目录页        40B 页头 + N × 40B 表目录槽（表名 32B + 表元数据页号）
表块页        每表一个：40B 页头 + 56B 表头（magic CSDBTBL1）+ 32B 表名，共 88B 页体
数据页        40B 页头 + 14 个 280B 定长槽位，prev/next 串成全表扫描链
索引叶页      253 条 × 16B，id → (数据页号, 槽位)
索引内部页    253 条 × 16B，子树最小 key → 子页号（根页是树里页号最大的那个）
空闲页        page_type=0，靠 next_page 串在空闲页链上（库级、表级各一条链）
```

页头 40B 统一格式（32B 基础 + 8B `page_lsn`；`parsePageHeader` 会校验页头里的 `page_no` 与所在位置是否一致）：

| 偏移 | 字段 | 说明 |
| ---- | ---- | ---- |
| 0 | `page_no` u32 | 页号，回读校验用 |
| 4 | `page_type` u16 | 0 free / 1 meta / 2 data / 3 index-leaf / 4 index-inner |
| 6 | `level` u16 | B+ 树层级，叶子 0 |
| 8 | `n_slots` u16 | 页内条目数（数据页为已用槽数，目录页为表数） |
| 10 | `free_off` u16 | 页内空闲区起点（数据页当前未维护，恒为 40，工具会标注） |
| 12 | `frag_bytes` / `flags` u16 | 碎片 / 保留 |
| 16 / 20 | `prev_page` / `next_page` u32 | 同类页前驱/后继，0 表示无 |
| 24 | `checksum` u32 | 整页 FNV-1a（字段本身按 0 计），读页校验；存量 0 跳过 |
| 28 | `reserved` u32 | 对齐填充 |
| 32 | `page_lsn` u64 | v5 起每页 LSN（重做/刷盘顺序标记） |

**库头**（page 0 页体，偏移 40 起，40B）：

| 相对偏移 | 字段 | 说明 |
| ---- | ---- | ---- |
| 0 | `magic` 8B | `CSDBD004` |
| 8 | `version` u32 | 4 |
| 12 | `row_size` u32 | 行宽，当前 280 |
| 16 | `table_count` u32 | 表数量，上限 32 |
| 20 | `catalog_page` u32 | 表目录页号，0 表示空目录 |
| 24 | `free_page_head` u64 | 库级空闲页链头，0 表示空 |
| 32 | `reserved` u32 | 对齐填充 |

**表目录槽**（目录页页体，40B/条）：`name` 32B（表名）+ `meta_page` u32（该表块页号）+ `reserved` u32。`meta_page=0` 的空槽不列出。

**表块**（每表一个元数据页，页体 88B = 56B 表头 + 32B 表名）：

| 相对偏移 | 字段 | 说明 |
| ---- | ---- | ---- |
| 0 | `magic` 8B | `CSDBTBL1` |
| 8 | `version` u32 | 1 |
| 12 | `row_size` u32 | 280 |
| 16 | `row_count` u64 | 已分配槽数（含墓碑） |
| 24 | `data_first` / 28 `data_last` | 数据页链头 / 链尾 |
| 32 | `index_root` u32 | B+ 树根页号，0 表示空树 |
| 36 | `index_height` u32 | 树高（单叶树为 1） |
| 40 | `free_slot_head` u64 | 空闲槽绝对偏移链头，0 表示空 |
| 48 | `free_page_head` u32 | 表级空闲页链头，0 表示空 |
| 52 | `reserved` u32 | 页号只在内存上下文用，不落盘 |
| 56 | `name` 32B | 表名（零填充 C 字符串） |

**行**（`student_t`，280B 定长，字段偏移与 `record.h` 一致）：

| 偏移 | 字段 | 类型 | 长度 |
| ---- | ---- | ---- | ---- |
| 0 | `id` | int64 | 8（`id <= 0` 视为墓碑，真实 id 从 1 开始） |
| 8 | `student_no` | char | 16（删除后前 8B 借给空闲槽链存 next 偏移） |
| 24 | `name` | char | 64 |
| 88 | `gender` | char | 8 |
| 96 | `age` | int32 | 4 |
| 100 | `major` | char | 32 |
| 132 | `grade` | char | 16 |
| 148 | `course` | char | 32 |
| 180 | `score` | int32 | 4 |
| 184 | `email` | char | 64 |
| 248 | `phone` | char | 32 |

注意：v4 的库头魔数在 **page 0 页体偏移 40**（40B 页头之后），不在文件开头（文件开头是页头，前 4 字节是 `page_no = 0`）；表块魔数同样在自己的表块页页体偏移 40。

## TUI 视图

| 键 | 视图 | 内容 |
| -- | ---- | ---- |
| 1 | 元数据 | page 0 页头 + 40B 库头逐字段 → 表目录每个槽（表名 → 表块页号）→ 当前表块 88B 逐字段（含绝对偏移）→ 全文件页类型统计 + 页头 hex |
| 2 | 页 | 按页号浏览：页头全字段 + 页体解读（库头 / 表目录 / 表块 / 数据页槽位 / 叶页 id→页槽 / 内部页 key→子页 / 空闲页链） |
| 3 | 记录 | 按「数据页链顺序 + 槽位升序」的全局行序浏览，每行标出所在页与槽位 |
| 4 | 详情 | 当前行全字段（行内偏移）+ 所在页摘要 + 280B 原始 hex |
| 5 | 索引 | 树高/层页数统计 + 逐页浏览索引页 + 输入 id 走一遍根→内部页→叶页的下探路径 |
| 6 | 布局 | 文件 ASCII 布局图（库头/表块/目录/数据页/叶页/内部页区间）+ 点查与全表扫描代价，标注「你在这里」 |

按键：

| 按键 | 作用 |
| ---- | ---- |
| 1–6 | 切换视图 |
| ↑ / ↓（j / k） | 页视图翻页；记录/详情视图移行；索引视图换索引页 |
| PgUp / PgDn | 跨 16 页 / 跨一页（14 行） |
| g / G | 跳到首 / 末 |
| 回车 | 页视图：跳到该页第一条记录；记录视图：进详情 |
| d / i | 页视图：跳到数据首页 / 索引根页 |
| p | 记录视图：跳到当前行所在的数据页 |
| / | 索引视图：进入 id 输入模式（避免与 1–6 切视图冲突） |
| c | 索引视图：清空查询 |
| q / Esc | 退出 |

## 非交互模式（脚本 / CI）

```bash
node dist/cli.js --meta  ../../build/students.csdb      # 库头 + 当前表块 + 页类型统计（单行机器可读 + 摘要）
node dist/cli.js --tree  ../../build/students.csdb      # 树高、根页、各层页数、叶页区间
node dist/cli.js --lookup 500 ../../build/students.csdb # B+ 树下探路径 + 命中行
node dist/cli.js --page 0 ../../build/students.csdb     # 单页：页头 + 页体（库头/目录/表块都会按页号解读）
node dist/cli.js --row 0 ../../build/students.csdb      # 第 0 行（全局行序）全字段 + hex
node dist/cli.js --pages --limit 20 ../../build/students.csdb  # 页地图
node dist/cli.js --hex 32,72 ../../build/students.csdb  # [32,72) 的 hex（正好是 v4 库头）
node dist/cli.js --dump --limit 5 ../../build/students.csdb    # 转 CSV
```

`--meta` 示例输出（1000 行样例库）：

```
kind=csdb lib=CSDBD004 lib_version=4 tables=1 catalog_page=2 table=students meta_page=1 magic=CSDBTBL1 version=1 row_size=280 row_count=1000 data_first=3 data_last=74 index_root=79 index_height=2 free_slot_head=0 free_page_head=0 pages=80 bytes=327680
每页槽位 14 · 每页索引条目 253 · 文件 320.0 KB
页类型统计：meta=3 data=72 index-leaf=4 index-inner=1 free=0
```

`--lookup` 示例输出：

```
查 id=500：树高 2，根页 #79
  内部页 #79  L1  4 条  取第 1 条 key=255 → 下一层 #76
  叶页 #76  L0  253 条  取第 245 条 key=500
命中：数据页 #38 槽 9（偏移 158200 (0x269f8)）
  500,20261500,雷煜城,女,47,数据科学与大数据技术,大三,编译原理,27,...
  行内 id=500 与 key 一致 ✓
```

无 TTY 时只能用以上 flags。

## 开发

```bash
npm run build   # tsc 编译到 dist/
npm test        # 编译 + node --test（内存构造 fixture，不依赖真实大文件）
npm run smoke   # 编译 + 用假 stdin/stdout 渲染 TUI，逐视图截图式输出
npm run smoke -- ../../build/students.csdb   # 也可指定库文件
```

目录结构：

```
src/
  cli.tsx          # 命令行入口（flags / TUI 启动）
  app.tsx          # Ink TUI（6 个视图）
  format.ts        # v4 解析：页头 / 库头 / 表目录 / 表块 / 行寻址 / 索引页 / B+ 树下探 / 空闲链 / 统计
  test/            # node:test 单元测试
scripts/
  tui-smoke.mjs    # TUI 冒烟：mock TTY，按键驱动并打印每帧
```

## 已知限制

- 只读 v4。v3（`CSDBD003`）与更早格式会明确报错，需要重新 import。
- **多表库只展开目录里的第一张表**（`parseMeta` 取目录第 0 槽），元数据视图会提示还有几张表，但暂不支持切换表查看。
- **只按固定 11 列学生结构解析表块与行**：`CREATE TABLE 表名 (...)` 建出的通用 schema 表（表块 `version=2`，列定义在表元数据页 `TABLE_SCHEMA_OFF`）可被页/页头统计看到，但记录/详情/索引下探的行字段解码、`--dump` 仍按 `student_t` 布局，不解析 schema 列定义；查看通用表数据请用 `csdb-client` 或 HTTP `/sql`。
- 全文件读入内存，`--dump` 百万行会输出海量 CSV（用 `--limit`）。
- `--pages` 对百万行库有 7.5 万行输出，默认不截断，建议配 `--limit`。
- B+ 树删除会再平衡（合并/借条），但半满以上未满的页常见，TUI 显示的 `n_slots` 小于 254 属正常现象。
- 解析按小端写死（C 端在本机 x86-64 上直接 fwrite 结构体），换大端机器需要两边一起改。