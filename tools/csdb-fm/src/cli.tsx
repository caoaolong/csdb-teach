#!/usr/bin/env node
import { Command } from 'commander';
import React from 'react';
import { render } from 'ink';
import App from './app.js';
import {
  DBD_FIELDS,
  DBD_ROW_SIZE,
  IDX_REC_CAP,
  META_OFF,
  PAGE_BODY_OFF,
  PAGE_HEADER_SIZE,
  PAGE_SIZE,
  PT_DATA,
  PT_IDX_INNER,
  PT_IDX_LEAF,
  PT_META,
  btreeLookup,
  btreeSurvey,
  buildRowIndex,
  dataPageRows,
  detectKind,
  fmtBytes,
  fmtOff,
  freePageChain,
  freeSlotChain,
  hexDump,
  isTombstone,
  loadFile,
  pageCount,
  pageStats,
  pageTypeName,
  parseIdxRecs,
  parseCatalog,
  parseLibHeader,
  parseMeta,
  parsePageHeader,
  parseRowAt,
  rowsPerPage,
  rowToCsv,
  slotToOffset,
} from './format.js';

const program = new Command();

program
  .name('csdb-fm')
  .description('可视化查看 csdb-teach 数据文件（.csdb：库头 + 表目录 + 数据页 + 内嵌 B+ 树索引）')
  .version('0.2.0')
  .argument('<file>', '.csdb 文件路径')
  .option('--meta', '打印 page 0 元数据与页统计后退出')
  .option('--head', '--meta 的别名')
  .option('--page <n>', '打印第 n 页（页头 + 页体解读）后退出')
  .option('--row <n>', '打印第 n 行（按数据页链的全局行序，0 起）后退出')
  .option('--lookup <id>', '按 id 走一遍 B+ 树查找，打印下探路径后退出')
  .option('--tree', '打印 B+ 树结构与各层页数后退出')
  .option('--pages', '打印页地图（页号/类型/层/条目数/prev/next），可用 --limit 截断')
  .option('--limit <n>', '限制输出行数（--pages / --dump 共用）')
  .option('--hex <off,len>', '只打印 [off, off+len) 的 hex 后退出（off 支持 0x 前缀）')
  .option('--dump', '逐行转储为 CSV 后退出（用 --limit 截断），适合脚本')
  .parse(process.argv);

type Opts = {
  meta?: boolean;
  head?: boolean;
  page?: string;
  row?: string;
  lookup?: string;
  tree?: boolean;
  pages?: boolean;
  limit?: string;
  hex?: string;
  dump?: boolean;
};

const opts = program.opts<Opts>();
const [file] = program.args as [string | undefined];

function fail(msg: string): never {
  console.error(`错误: ${msg}`);
  process.exit(1);
  throw new Error(msg); // 不可达：保证 `: never` 在 process 类型缺失时仍然成立
}

function parseNum(s: string, what: string): number {
  const n = s.startsWith('0x') || s.startsWith('0X') ? parseInt(s, 16) : Number(s);
  if (!Number.isInteger(n) || n < 0) fail(`${what} 非法: ${s}`);
  return n;
}

if (!file) fail('请给出 .csdb 文件路径');

let loaded;
try {
  loaded = loadFile(file);
} catch (e) {
  fail(e instanceof Error ? e.message : String(e));
}
const buf = loaded.buf;
const kind = detectKind(buf);
if (kind === 'unknown') {
  const magic = buf.subarray(META_OFF, META_OFF + 8).toString('ascii');
  fail(`魔数不匹配（page 0 页体读到 "${magic}"），不是 csdb 数据文件`);
}

let meta;
try {
  meta = parseMeta(buf);
} catch (e) {
  fail(e instanceof Error ? e.message : String(e));
}

if (opts.meta || opts.head) {
  const st = pageStats(buf);
  const lib = parseLibHeader(buf);
  const slots = parseCatalog(buf, lib);
  console.log(
    `kind=csdb lib=${lib.magic} lib_version=${lib.version} tables=${lib.tableCount} catalog_page=${lib.catalogPage} ` +
      `table=${meta.tableName ?? '?'} meta_page=${slots[0]?.metaPage ?? 0} magic=${meta.magic} version=${meta.version} ` +
      `row_size=${meta.rowSize} row_count=${String(meta.rowCount)} ` +
      `data_first=${meta.dataFirst} data_last=${meta.dataLast} index_root=${meta.indexRoot} index_height=${meta.indexHeight} ` +
      `free_slot_head=${String(meta.freeSlotHead)} free_page_head=${meta.freePageHead} pages=${st.total} bytes=${buf.length}`,
  );
  console.log(`每页槽位 ${rowsPerPage(meta.rowSize)} · 每页索引条目 ${IDX_REC_CAP} · 文件 ${fmtBytes(buf.length)}`);
  console.log(
    `页类型统计：meta=${st.byType[1]} data=${st.byType[PT_DATA]} index-leaf=${st.byType[PT_IDX_LEAF]} ` +
      `index-inner=${st.byType[PT_IDX_INNER]} free=${st.byType[0]}` +
      (st.corrupt.length > 0 ? ` · 页头异常 ${st.corrupt.length}+ 页：#${st.corrupt.slice(0, 5).join(', #')}` : ''),
  );
  if (meta.freeSlotHead !== 0n) {
    console.log(`空闲槽链：${freeSlotChain(buf, meta).length} 个槽可复用`);
  }
  if (meta.freePageHead !== 0) {
    console.log(`空闲页链：${freePageChain(buf, meta).map((p) => `#${p}`).join(' → ')}`);
  }
  process.exit(0);
}

if (opts.page !== undefined) {
  const n = parseNum(opts.page, '--page');
  const h = parsePageHeader(buf, n);
  console.log(`页 #${n} / ${pageCount(buf) - 1}  ${pageTypeName(h.pageType)}  偏移 ${fmtOff(slotToOffset(n, 0))}`);
  console.log(
    `页头：page_no=${h.pageNo} page_type=${h.pageType}(${pageTypeName(h.pageType)}) level=${h.level} ` +
      `n_slots=${h.nSlots} free_off=${h.freeOff} frag=${h.fragBytes} flags=${h.flags} ` +
      `prev=#${h.prevPage} next=#${h.nextPage} checksum=${h.checksum}`,
  );
  if (h.pageType === PT_META) {
    const lib = parseLibHeader(buf);
    const slots = parseCatalog(buf, lib);
    const tablePage = slots[0]?.metaPage ?? 0;
    if (n === 0) {
      console.log(`库头：magic=${lib.magic} version=${lib.version} row_size=${lib.rowSize} table_count=${lib.tableCount} catalog_page=#${lib.catalogPage} free_page_head=${String(lib.freePageHead)}`);
    } else if (n === lib.catalogPage) {
      console.log(`表目录：${slots.length} 个 40B 槽位（表名 32B + 元数据页号）`);
      slots.forEach((s, i) => console.log(`  [${i}] ${s.name} → 表元数据页 #${s.metaPage}`));
    } else if (n === tablePage) {
      console.log(`表块「${meta.tableName ?? '?'}」：56B 表头 + 32B 表名 @+${PAGE_BODY_OFF}`);
      console.log(`  表头：magic=${meta.magic} version=${meta.version} row_count=${String(meta.rowCount)} data_first=#${meta.dataFirst} data_last=#${meta.dataLast} index_root=#${meta.indexRoot} index_height=${meta.indexHeight}`);
      console.log(`  free_slot_head=${String(meta.freeSlotHead)} free_page_head=#${meta.freePageHead}`);
    } else {
      console.log('普通元数据页：不承载库头/目录/表块');
    }
  } else if (h.pageType === PT_DATA) {
    const rows = dataPageRows(buf, n, meta.rowSize);
    console.log(`页体：${rowsPerPage(meta.rowSize)} 槽 × ${meta.rowSize}B，已用 ${h.nSlots}`);
    for (const r of rows) {
      console.log(`  槽${String(r.slot).padStart(2)} @+${String(r.offset - n * PAGE_SIZE).padStart(4)}  ${rowToCsv(r)}${isTombstone(r.id) ? '  [墓碑]' : ''}`);
    }
  } else if (h.pageType === PT_IDX_LEAF || h.pageType === PT_IDX_INNER) {
    const recs = parseIdxRecs(buf, n);
    console.log(`页体：${recs.length} 条 × 16B（${h.pageType === PT_IDX_LEAF ? 'id → 数据页/槽' : '子树最小 key → 子页'}）`);
    for (const [i, r] of recs.entries()) {
      console.log(
        h.pageType === PT_IDX_INNER
          ? `  [${String(i).padStart(3)}] key=${String(r.key)} → 子页 #${r.page}`
          : `  [${String(i).padStart(3)}] id=${String(r.key)} → 页 #${r.page} 槽 ${r.slot}`,
      );
    }
  } else {
    console.log(`页体：空闲页，next_page=#${h.nextPage}`);
  }
  process.exit(0);
}

if (opts.lookup !== undefined) {
  const key = BigInt(opts.lookup);
  const r = btreeLookup(buf, meta, key);
  console.log(`查 id=${String(key)}：树高 ${meta.indexHeight}，根页 #${meta.indexRoot}`);
  for (const s of r.steps) {
    console.log(
      `  ${s.level > 0 ? '内部页' : '叶页'} #${s.page}  L${s.level}  ${s.nSlots} 条  ` +
        (s.index < 0 ? '无 <= key 的条目' : `取第 ${s.index} 条 key=${String(s.key)}`) +
        (s.child !== null ? ` → 下一层 #${s.child}` : ''),
    );
  }
  if (r.found && r.loc) {
    const row = parseRowAt(buf, r.loc.page, r.loc.slot);
    console.log(`命中：数据页 #${r.loc.page} 槽 ${r.loc.slot}（偏移 ${fmtOff(row.offset)}）`);
    console.log(`  ${rowToCsv(row)}`);
    console.log(`  行内 id=${String(row.id)} ${row.id === key ? '与 key 一致 ✓' : '与 key 不一致 ✗'}`);
  } else {
    console.log(`未命中${r.leafCandidate ? `（落点前一格 leaf 里的 id=${String(r.leafCandidate.key)}）` : ''}`);
  }
  process.exit(0);
}

if (opts.tree) {
  const s = btreeSurvey(buf, meta);
  if (s.total === 0) {
    console.log('空树（index_root = 0），可运行 csdbm <db> index 重建');
    process.exit(0);
  }
  console.log(`树高 ${s.height} · 根页 #${s.root} · 索引页共 ${s.total}（叶 ${s.leaves.length} + 内部 ${s.innerCount}）`);
  for (let lvl = s.nodesByLevel.length - 1; lvl >= 0; lvl--) {
    const pages = s.nodesByLevel[lvl]!;
    const head = pages.slice(0, 6).map((p) => `#${p}`).join(' ');
    const tail = pages.length > 6 ? ` … #${pages[pages.length - 1]}` : '';
    console.log(`  L${lvl}（${lvl === 0 ? '叶子' : '内部'}）：${pages.length} 页  ${head}${tail}`);
  }
  const first = s.leaves[0]!;
  const last = s.leaves[s.leaves.length - 1]!;
  console.log(`  叶页区间 #${first} .. #${last} · 每页 ${IDX_REC_CAP} 条 → 可索引 ${s.leaves.length * IDX_REC_CAP} 行`);
  process.exit(0);
}

if (opts.pages) {
  const limit = opts.limit === undefined ? Infinity : parseNum(opts.limit, '--limit');
  const total = pageCount(buf);
  for (let p = 0; p < total && p < limit; p++) {
    const h = parsePageHeader(buf, p);
    console.log(
      `#${String(p).padStart(6)} ${pageTypeName(h.pageType).padEnd(11)} L${h.level} n=${String(h.nSlots).padStart(3)} ` +
        `prev=#${h.prevPage} next=#${h.nextPage}`,
    );
  }
  if (total > limit) console.log(`… 共 ${total} 页，已截断到 ${limit}（用 --limit 调整）`);
  process.exit(0);
}

if (opts.hex !== undefined) {
  const [o, l] = opts.hex.split(',');
  if (o === undefined || l === undefined) fail('--hex 格式应为 off,len（off 支持 0x 前缀）');
  const off = parseNum(o, 'off');
  const len = parseNum(l, 'len');
  if (off + len > buf.length) fail(`越界：文件共 ${buf.length} 字节`);
  for (const line of hexDump(buf.subarray(off, off + len), off)) console.log(line);
  process.exit(0);
}

if (opts.row !== undefined) {
  const n = parseNum(opts.row, '--row');
  const idx = buildRowIndex(buf, meta);
  if (n >= idx.length) fail(`行号越界：共 ${idx.length} 行（按数据页链顺序）`);
  const r = parseRowAt(buf, idx.pages[n]!, idx.slots[n]!);
  const h = parsePageHeader(buf, r.page);
  console.log(`#${n} 页 #${r.page} 槽 ${r.slot} 偏移 ${fmtOff(r.offset)}${isTombstone(r.id) ? ' [墓碑：已删除]' : ''}`);
  console.log(`  所在页 ${pageTypeName(h.pageType)} 已用 ${h.nSlots}/${rowsPerPage(meta.rowSize)} next=#${h.nextPage}`);
  for (const f of DBD_FIELDS) {
    const v = (r as unknown as Record<string, unknown>)[snakeToCamel(f.name)];
    console.log(`  +${f.off} ${f.name}(${f.type}) = ${String(v)}`);
  }
  console.log(rowToCsv(r));
  console.log(`-- 行原始字节 --`);
  for (const line of hexDump(buf.subarray(r.offset, r.offset + DBD_ROW_SIZE), r.offset)) console.log(line);
  process.exit(0);
}

function snakeToCamel(s: string): string {
  return s.replace(/_([a-z])/g, (_, c: string) => c.toUpperCase());
}

if (opts.dump) {
  const limit = opts.limit === undefined ? Infinity : parseNum(opts.limit, '--limit');
  const idx = buildRowIndex(buf, meta);
  const n = Math.min(idx.length, limit);
  for (let i = 0; i < n; i++) console.log(rowToCsv(parseRowAt(buf, idx.pages[i]!, idx.slots[i]!)));
  process.exit(0);
}

// ---------------- TUI 交互模式 ----------------
if (!process.stdin.isTTY) {
  fail('当前 stdin 不是 TTY，无法显示 TUI；请用 --meta / --page / --row / --lookup / --tree / --pages / --hex / --dump');
}
render(<App file={{ path: file, buf }} />);
