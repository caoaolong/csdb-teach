# csdb-fm

可视化查看 csdb-teach **v3** 二进制格式的 TUI 工具：单一 `.csdb` 文件 = 页头 + 数据页 + 内嵌 B+ 树索引。

解析逻辑与 `inc/storage/page.h`、`record.h`、`btree.h` 的 C 布局一一对应（x86-64 小端）。

> v3（`CSDBD003`）与 v2 不兼容：索引不再放独立 `.dbi`，而是内嵌进 `.csdb`；每页开头多了 32B 页头。
> 打开旧库会直接提示「这是 v1/v2 旧格式，请重新 import」，不做静默猜测。

## 安装与运行

```bash
cd tools/csdb-fm
npm install
npm run build

# TUI 交互查看
node dist/cli.js ../../build/students.csdb

# 或安装为全局命令
npm link
csdb-fm ../../build/students.csdb
```

需要 Node.js >= 18。文件整体读入内存（100 万行 ≈ 294MB），工具只读，不写文件。

## v3 文件结构

```
page 0        32B 页头 + 56B 元数据（magic CSDBD003 / row_count / data_first,last / index_root,height）
page 1..N     数据页：32B 页头 + 14 个 280B 定长槽位，prev/next 串成全表扫描链
page N+1..M   索引叶页：254 条 × 16B，id → (数据页号, 槽位)
page M+1..K   索引内部页：254 条 × 16B，子树最小 key → 子页号（根页是最后一个）
```

页头 32B 统一格式（`parsePageHeader` 会校验页头里的 `page_no` 与所在位置是否一致）：

| 偏移 | 字段 | 说明 |
| ---- | ---- | ---- |
| 0 | `page_no` u32 | 页号，回读校验用 |
| 4 | `page_type` u16 | 0 free / 1 meta / 2 data / 3 index-leaf / 4 index-inner |
| 6 | `level` u16 | B+ 树层级，叶子 0 |
| 8 | `n_slots` u16 | 页内条目数（数据页为已用槽数） |
| 10 | `free_off` u16 | 页内空闲区起点（数据页当前未维护，恒为 32，工具会标注） |
| 12 | `frag_bytes` / `flags` u16 | 碎片 / 保留 |
| 16 / 20 | `prev_page` / `next_page` u32 | 同类页前驱/后继，0 表示无 |
| 24 | `checksum` u32 | 整页 FNV-1a（字段本身按 0 计），读页校验；存量 0 跳过 |

注意：v3 的魔数在 **page 0 的页体偏移 32**，不在文件开头——文件开头是页头（前 4 字节是 `page_no = 0`）。

## TUI 视图

| 键 | 视图 | 内容 |
| -- | ---- | ---- |
| 1 | 元数据 | page 0 页头 + 56B 元数据逐字段（含绝对偏移）+ 全文件页类型统计 + 原始 hex |
| 2 | 页 | 按页号浏览：页头全字段 + 页体解读（数据页槽位 / 叶页 id→页槽 / 内部页 key→子页 / 空闲页链） |
| 3 | 记录 | 按「数据页链顺序 + 槽位升序」的全局行序浏览，每行标出所在页与槽位 |
| 4 | 详情 | 当前行全字段（行内偏移）+ 所在页摘要 + 280B 原始 hex |
| 5 | 索引 | 树高/层页数统计 + 逐页浏览索引页 + 输入 id 走一遍根→内部页→叶页的下探路径 |
| 6 | 布局 | 文件 ASCII 布局图（元数据/数据页/叶页/内部页区间）+ 点查与全表扫描代价，标注「你在这里」 |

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
node dist/cli.js --meta  ../../build/students.csdb      # 元数据 + 页类型统计（单行机器可读 + 摘要）
node dist/cli.js --tree  ../../build/students.csdb      # 树高、根页、各层页数、叶页区间
node dist/cli.js --lookup 500000 ../../build/students.csdb  # B+ 树下探路径 + 命中行
node dist/cli.js --page 71430 ../../build/students.csdb # 单页：页头 + 页体
node dist/cli.js --row 0 ../../build/students.csdb      # 第 0 行（全局行序）全字段 + hex
node dist/cli.js --pages --limit 20 ../../build/students.csdb  # 页地图
node dist/cli.js --hex 32,48 ../../build/students.csdb  # [32,48) 的 hex
node dist/cli.js --dump --limit 5 ../../build/students.csdb    # 转 CSV
```

`--lookup` 示例输出：

```
查 id=500000：树高 3，根页 #75384
  内部页 #75384  L2  16 条  取第 7 条 key=451613 → 下一层 #75375
  内部页 #75375  L1  254 条  取第 190 条 key=499873 → 下一层 #73398
  叶页 #73398  L0  254 条  取第 127 条 key=500000
命中：数据页 #35715 槽 3（偏移 146289512 (0x8b83368)）
  500000,2026501000,贺君浩,男,21,网络工程,大一,操作系统,48,...
  行内 id=500000 与 key 一致 ✓
```

无 TTY 时只能用以上 flags。

## 开发

```bash
npm run build   # tsc 编译到 dist/
npm test        # 编译 + node --test（内存构造 fixture，不依赖真实大文件）
npm run smoke   # 编译 + 用假 stdin/stdout 渲染 TUI，逐视图截图式输出
```

目录结构：

```
src/
  cli.tsx          # 命令行入口（flags / TUI 启动）
  app.tsx          # Ink TUI（6 个视图）
  format.ts        # v3 解析：页头 / 元数据 / 行寻址 / 索引页 / B+ 树下探 / 空闲链 / 统计
  test/            # node:test 单元测试
scripts/
  tui-smoke.mjs    # TUI 冒烟：mock TTY，按键驱动并打印每帧
```

## 已知限制

- 只读 v3。v1/v2 与 `.dbi` 会明确报错。
- 全文件读入内存，`--dump` 百万行会输出海量 CSV（用 `--limit`）。
- `--pages` 对百万行库有 7.5 万行输出，默认不截断，建议配 `--limit`。
- B+ 树删除会再平衡（合并/借条），但半满以上未满的页常见，TUI 显示的 `n_slots` 小于 254 属正常现象。
