import React, { useMemo, useState } from 'react';
import type { Buffer } from 'node:buffer';
import { Box, Text, useApp, useInput } from 'ink';
import {
  DBD_FIELDS,
  DBD_ROW_SIZE,
  IDX_REC_CAP,
  META_OFF,
  PAGE_BODY_OFF,
  PAGE_HEADER_SIZE,
  PAGE_SIZE,
  PT_DATA,
  PT_FREE,
  PT_IDX_INNER,
  PT_IDX_LEAF,
  PT_META,
  btreeLookup,
  btreeSurvey,
  buildRowIndex,
  dataPageRows,
  fmtBytes,
  fmtOff,
  freePageChain,
  freeSlotChain,
  hexDump,
  isTombstone,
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
  type BtreeSurvey,
  type DbdMeta,
  type LookupResult,
  type PageHeader,
  type RowIndex,
  type StudentRow,
} from './format.js';

export interface FmInput {
  path: string;
  buf: Buffer;
}

type View = 'meta' | 'pages' | 'rows' | 'detail' | 'index' | 'layout';

const VIEWS: Array<{ key: View; label: string }> = [
  { key: 'meta', label: '元数据' },
  { key: 'pages', label: '页' },
  { key: 'rows', label: '记录' },
  { key: 'detail', label: '详情' },
  { key: 'index', label: '索引' },
  { key: 'layout', label: '布局' },
];

const WIN = 11; // 列表窗口行数
const PAGE_STEP = 16; // PgUp/PgDn 跨页数
/** v4 库头长度（page 0 页体） */
const LIB_SIZE = 40;
/** v4 表头长度（表元数据页页体前 56B，其后 32B 是表名） */
const TBL_HEAD_SIZE = 56;

function clamp(n: number, lo: number, hi: number): number {
  return Math.min(hi, Math.max(lo, n));
}

function KV({ k, v }: { k: string; v: React.ReactNode }) {
  return (
    <Text>
      <Text color="cyan">{k.padEnd(16)}</Text>
      {v}
    </Text>
  );
}

function typeLabel(t: number): string {
  const zh =
    t === PT_FREE ? '空闲页' : t === PT_META ? '元数据页' : t === PT_DATA ? '数据页' : t === PT_IDX_LEAF ? '索引叶页' : t === PT_IDX_INNER ? '索引内部页' : '未知';
  return `${t} ${pageTypeName(t)}（${zh}）`;
}

function rowLine(r: StudentRow): string {
  const tomb = isTombstone(r.id) ? ' [墓碑]' : '';
  return `id=${String(r.id)}  ${r.studentNo || '-'}  ${r.name || '-'}  ${r.score}分${tomb}`;
}

/* ------------------------------ 1. 元数据 ------------------------------ */

export function MetaView({ file }: { file: FmInput }) {
  const { buf } = file;
  const meta = useMemo(() => parseMeta(buf), [buf]);
  const stats = useMemo(() => pageStats(buf), [buf]);
  const lib = useMemo(() => parseLibHeader(buf), [buf]);
  const slots = useMemo(() => parseCatalog(buf, lib), [buf, lib]);
  const h0 = parsePageHeader(buf, 0);
  const dataPages = stats.byType[PT_DATA] ?? 0;
  const leaves = stats.byType[PT_IDX_LEAF] ?? 0;
  const inners = stats.byType[PT_IDX_INNER] ?? 0;
  const tablePage = slots[0]?.metaPage ?? 0;
  const tableBase = tablePage * PAGE_SIZE + PAGE_BODY_OFF;
  const tableName = meta.tableName ?? slots[0]?.name ?? '?';
  return (
    <Box flexDirection="column">
      <Text bold>
        page 0 · 库头页：{PAGE_HEADER_SIZE}B 页头 + {LIB_SIZE}B 库头
      </Text>
      <Box marginTop={1} flexDirection="column">
        <Text dimColor>-- 页头 --</Text>
        <KV k="page_no" v={String(h0.pageNo)} />
        <KV k="page_type" v={typeLabel(h0.pageType)} />
        <KV k="level / n_slots" v={`${h0.level} / ${h0.nSlots}`} />
        <KV k="free_off" v={`${h0.freeOff}（页体起点，库头紧跟页头）`} />
        <KV k="prev / next" v={`${h0.prevPage} / ${h0.nextPage}`} />
      </Box>
      <Box marginTop={1} flexDirection="column">
        <Text dimColor>-- 库头（偏移 {META_OFF} 起，{LIB_SIZE}B）--</Text>
        <KV k={`@${META_OFF} magic`} v={lib.magic} />
        <KV k={`@${META_OFF + 8} version`} v={`${lib.version}（v4 多表格式）`} />
        <KV k={`@${META_OFF + 12} row_size`} v={`${lib.rowSize}（每页 ${rowsPerPage(lib.rowSize)} 个槽位）`} />
        <KV k={`@${META_OFF + 16} table_count`} v={`${lib.tableCount} 张表`} />
        <KV k={`@${META_OFF + 20} catalog_page`} v={`#${lib.catalogPage}${lib.catalogPage === 0 ? '（空目录）' : ''}`} />
        <KV k={`@${META_OFF + 24} free_page_head`} v={`${String(lib.freePageHead)}（u64，库级空闲页链头，0=空）`} />
        <KV k={`@${META_OFF + 32} reserved`} v="对齐填充" />
      </Box>
      <Box marginTop={1} flexDirection="column">
        <Text dimColor>
          -- 表目录 page #{lib.catalogPage}：{slots.length} 个 40B 槽位 --
        </Text>
        {slots.length === 0 ? <Text dimColor>（空目录）</Text> : null}
        {slots.map((s, i) => (
          <Text key={s.name}>
            <Text color="cyan">[{i}]</Text> {s.name.padEnd(16)} → 表元数据页 #{s.metaPage}
          </Text>
        ))}
      </Box>
      <Box marginTop={1} flexDirection="column">
        <Text dimColor>
          -- 表块「{tableName}」page #{tablePage}：{TBL_HEAD_SIZE}B 表头 + 32B 表名 --
        </Text>
        <KV k={`@${tableBase} magic`} v={meta.magic} />
        <KV k={`@${tableBase + 8} version`} v={String(meta.version)} />
        <KV k={`@${tableBase + 12} row_size`} v={String(meta.rowSize)} />
        <KV k={`@${tableBase + 16} row_count`} v={`${String(meta.rowCount)} 个已分配槽（含墓碑）`} />
        <KV k={`@${tableBase + 24} data_first`} v={`#${meta.dataFirst}（数据页链头）`} />
        <KV k={`@${tableBase + 28} data_last`} v={`#${meta.dataLast}（数据页链尾）`} />
        <KV k={`@${tableBase + 32} index_root`} v={`#${meta.indexRoot}${meta.indexRoot === 0 ? '（空树）' : ''}`} />
        <KV k={`@${tableBase + 36} index_height`} v={String(meta.indexHeight)} />
        <KV k={`@${tableBase + 40} free_slot`} v={`${String(meta.freeSlotHead)}（空闲槽链头，0=空）`} />
        <KV k={`@${tableBase + 48} free_page`} v={`#${meta.freePageHead}（表级空闲页链头，0=空）`} />
        <KV k={`@${tableBase + 56} name`} v={tableName} />
      </Box>
      <Box marginTop={1} flexDirection="column">
        <Text dimColor>
          -- 全文件 {stats.total} 页 / {fmtBytes(file.buf.length)} --
        </Text>
        <Text>
          <Text color="cyan">数据页</Text> {dataPages} · <Text color="cyan">索引叶</Text> {leaves} ·{' '}
          <Text color="cyan">索引内部</Text> {inners} · <Text color="cyan">空闲</Text> {stats.byType[PT_FREE] ?? 0}
          {stats.corrupt.length > 0 ? ` · 页头异常 ${stats.corrupt.length}+ 页（如 #${stats.corrupt.slice(0, 3).join(', #')}）` : ' · 页头全部通过校验'}
        </Text>
      </Box>
      <Box marginTop={1} flexDirection="column">
        <Text dimColor>-- 前 {META_OFF + LIB_SIZE} 字节（页头 + 库头）--</Text>
        {hexDump(buf.subarray(0, META_OFF + LIB_SIZE), 0).map((l, i) => (
          <Text key={i}>{l}</Text>
        ))}
      </Box>
      {slots.length > 1 ? (
        <Box marginTop={1}>
          <Text dimColor>提示：目录里还有 {slots.length - 1} 张表，当前只展开第一张「{tableName}」。</Text>
        </Box>
      ) : null}
    </Box>
  );
}

/* -------------------------------- 2. 页 -------------------------------- */

export function PagesView({ file, pageNo }: { file: FmInput; pageNo: number }) {
  const { buf } = file;
  const meta = parseMeta(buf);
  const h = parsePageHeader(buf, pageNo);
  const total = pageCount(buf);
  const lib = parseLibHeader(buf);
  const slots = parseCatalog(buf, lib);
  const tablePage = slots[0]?.metaPage ?? 0;
  let body: React.ReactNode = null;
  if (h.pageType === PT_DATA) {
    const rows = dataPageRows(buf, pageNo, meta.rowSize);
    body = (
      <Box flexDirection="column">
        <Text dimColor>
          -- 页体：{rowsPerPage(meta.rowSize)} 个 {meta.rowSize}B 槽位，已用 {h.nSlots} --
        </Text>
        {rows.length === 0 ? <Text dimColor>（本页无行）</Text> : null}
        {rows.map((r) => (
          <Text key={r.slot} color={isTombstone(r.id) ? 'gray' : undefined}>
            槽{String(r.slot).padStart(2)} @+{String(PAGE_BODY_OFF + r.slot * meta.rowSize).padStart(4)}  {rowLine(r)}
          </Text>
        ))}
      </Box>
    );
  } else if (h.pageType === PT_IDX_LEAF) {
    const recs = parseIdxRecs(buf, pageNo);
    body = (
      <Box flexDirection="column">
        <Text dimColor>-- 页体：{recs.length} 条 leaf 条目（key 升序），前 {Math.min(12, recs.length)} 条 --</Text>
        {recs.slice(0, 12).map((r, i) => (
          <Text key={i}>
            [{String(i).padStart(3)}] id={String(r.key)} → 数据页 #{r.page} 槽 {r.slot}
          </Text>
        ))}
        {recs.length > 12 ? <Text dimColor>… 其余 {recs.length - 12} 条省略</Text> : null}
      </Box>
    );
  } else if (h.pageType === PT_IDX_INNER) {
    const recs = parseIdxRecs(buf, pageNo);
    body = (
      <Box flexDirection="column">
        <Text dimColor>-- 页体：{recs.length} 条 inner 条目（子树最小 key → 子页号）--</Text>
        {recs.slice(0, 12).map((r, i) => (
          <Text key={i}>
            [{String(i).padStart(3)}] key={String(r.key)} → 子页 #{r.page}
          </Text>
        ))}
        {recs.length > 12 ? <Text dimColor>… 其余 {recs.length - 12} 条省略</Text> : null}
      </Box>
    );
  } else if (h.pageType === PT_FREE) {
    body = (
      <Box flexDirection="column">
        <Text dimColor>-- 空闲页：页体已释放，靠 next_page 串在 free_page_head 链上 --</Text>
        <Text>下一空闲页 #{h.nextPage}（0=链尾）</Text>
      </Box>
    );
  } else if (h.pageType === PT_META) {
    if (pageNo === 0) {
      body = (
        <Box flexDirection="column">
          <Text dimColor>-- 库头（偏移 {PAGE_BODY_OFF} 起，{LIB_SIZE}B）--</Text>
          <Text>magic {lib.magic} · version {lib.version} · row_size {lib.rowSize}</Text>
          <Text>
            table_count {lib.tableCount} · catalog_page #{lib.catalogPage} · free_page_head{' '}
            {String(lib.freePageHead)}
          </Text>
          <Text dimColor>表目录与表块明细见视图 1（元数据）</Text>
        </Box>
      );
    } else if (pageNo === lib.catalogPage) {
      body = (
        <Box flexDirection="column">
          <Text dimColor>-- 表目录：{slots.length} 个 40B 槽位（表名 32B + 元数据页号）--</Text>
          {slots.length === 0 ? <Text dimColor>（空目录）</Text> : null}
          {slots.map((s, i) => (
            <Text key={s.name}>
              [{i}] {s.name.padEnd(16)} → 表元数据页 #{s.metaPage}
            </Text>
          ))}
        </Box>
      );
    } else if (pageNo === tablePage) {
      const b = pageNo * PAGE_SIZE + PAGE_BODY_OFF;
      body = (
        <Box flexDirection="column">
          <Text dimColor>
            -- 表块：{TBL_HEAD_SIZE}B 表头 + 32B 表名（共 88B）--
          </Text>
          <Text>
            magic {meta.magic} · version {meta.version} · row_count {String(meta.rowCount)}
          </Text>
          <Text>
            data #{meta.dataFirst} .. #{meta.dataLast} · index_root #{meta.indexRoot} · height{' '}
            {meta.indexHeight}
          </Text>
          <Text>
            free_slot {String(meta.freeSlotHead)} · free_page #{meta.freePageHead} · name{' '}
            {meta.tableName ?? '?'}
          </Text>
          <Text dimColor>表名在页体偏移 +{TBL_HEAD_SIZE}（绝对 {b + TBL_HEAD_SIZE}）</Text>
        </Box>
      );
    } else {
      body = <Text dimColor>-- 普通元数据页：不承载库头/目录/表块 --</Text>;
    }
  } else {
    body = <Text dimColor>-- 未知页类型，页体未解读 --</Text>;
  }
  return (
    <Box flexDirection="column">
      <Text bold>
        页 #{pageNo} / {total - 1} · {typeLabel(h.pageType)}
      </Text>
      <Box marginTop={1} flexDirection="column">
        <KV k="page_no" v={String(h.pageNo)} />
        <KV k="level" v={h.pageType === PT_IDX_LEAF ? '0（叶子）' : String(h.level)} />
        <KV k="n_slots" v={String(h.nSlots)} />
        <KV k="free_off" v={`${h.freeOff}${h.pageType === PT_DATA && h.freeOff === PAGE_BODY_OFF ? '（数据页未维护该字段）' : ''}`} />
        <KV k="frag / flags" v={`${h.fragBytes} / ${h.flags}`} />
        <KV k="prev / next" v={`#${h.prevPage} / #${h.nextPage}（0=无）`} />
        <KV k="checksum" v={`${h.checksum}（整页 FNV-1a，0=未校验）`} />
        <KV k="offset" v={fmtOff(pageNo * PAGE_SIZE)} />
      </Box>
      <Box marginTop={1} flexDirection="column">
        {body}
      </Box>
      <Box marginTop={1} flexDirection="column">
        <Text dimColor>-- 页头 32B --</Text>
        {hexDump(buf.subarray(pageNo * PAGE_SIZE, pageNo * PAGE_SIZE + PAGE_HEADER_SIZE), pageNo * PAGE_SIZE).map((l, i) => (
          <Text key={i}>{l}</Text>
        ))}
      </Box>
    </Box>
  );
}

/* ------------------------------- 3. 记录 ------------------------------- */

export function RowsView({ file, idx, cursor }: { file: FmInput; idx: RowIndex; cursor: number }) {
  const { buf } = file;
  if (idx.length === 0) return <Text dimColor>空库（0 行，数据页链为空）</Text>;
  const start = clamp(cursor - Math.floor(WIN / 2), 0, Math.max(0, idx.length - WIN));
  const lines: React.ReactNode[] = [];
  for (let i = start; i < Math.min(start + WIN, idx.length); i++) {
    const on = i === cursor;
    const r = parseRowAt(buf, idx.pages[i]!, idx.slots[i]!);
    lines.push(
      <Text key={i} color={on ? 'green' : undefined} bold={on}>
        {on ? '❯ ' : '  '}
        {`#${String(i).padStart(7)} 页#${String(r.page).padStart(5)} 槽${String(r.slot).padStart(2)}  ${rowLine(r)}`}
      </Text>,
    );
  }
  const cur = parseRowAt(buf, idx.pages[cursor]!, idx.slots[cursor]!);
  return (
    <Box flexDirection="column">
      <Text dimColor>
        共 {idx.length} 行（按数据页链顺序编号，页内按槽位升序）· 光标 #{cursor}/{idx.length - 1}
      </Text>
      {lines}
      <Box marginTop={1}>
        <Text dimColor>
          当前行绝对偏移 {fmtOff(cur.offset)} = 页 {cur.page} × {PAGE_SIZE} + {PAGE_BODY_OFF} + 槽{' '}
          {cur.slot} × {DBD_ROW_SIZE}
        </Text>
      </Box>
    </Box>
  );
}

/* ------------------------------- 4. 详情 ------------------------------- */

export function DetailView({ file, idx, cursor }: { file: FmInput; idx: RowIndex; cursor: number }) {
  const { buf } = file;
  if (idx.length === 0) return <Text dimColor>空库（0 行）</Text>;
  const r = parseRowAt(buf, idx.pages[cursor]!, idx.slots[cursor]!);
  const h = parsePageHeader(buf, r.page);
  const rec = r as unknown as Record<string, string | number | bigint>;
  const tomb = isTombstone(r.id);
  const freeChain = tomb ? freeSlotChain(buf, parseMeta(buf)) : [];
  const freePos = freeChain.findIndex((e) => e.page === r.page && e.slot === r.slot);
  return (
    <Box flexDirection="column">
      <Text bold>
        行 #{cursor} · 页 #{r.page} 槽 {r.slot} · 偏移 {fmtOff(r.offset)}
      </Text>
      <Text dimColor>
        所在页：{pageTypeName(h.pageType)} · 页内已用 {h.nSlots}/{rowsPerPage()} · next=#{h.nextPage}
      </Text>
      {tomb ? (
        <Text color="yellow">
          [墓碑：id&lt;=0，已删除]{freePos < 0 ? '' : ` · 位于空闲槽链第 ${freePos} 位（insert 会优先复用）`}
        </Text>
      ) : null}
      <Box marginTop={1} flexDirection="column">
        {DBD_FIELDS.map((f) => (
          <Text key={f.name}>
            <Text color="cyan">
              +{String(f.off).padStart(3)} 宽{String(f.size).padStart(3)}
            </Text>{' '}
            {f.name} ({f.type}) = {String(rec[camel(f.name)] ?? '')}
          </Text>
        ))}
      </Box>
      <Box marginTop={1} flexDirection="column">
        <Text dimColor>-- 行原始字节（{DBD_ROW_SIZE}B，定长所以 UPDATE 原地改值不移位）--</Text>
        {hexDump(buf.subarray(r.offset, r.offset + DBD_ROW_SIZE), r.offset).map((l, i) => (
          <Text key={i}>{l}</Text>
        ))}
      </Box>
    </Box>
  );
}

/** student_no -> studentNo，其余保持 */
function camel(name: string): string {
  return name.replace(/_([a-z])/g, (_, c: string) => c.toUpperCase());
}

/* ------------------------------- 5. 索引 ------------------------------- */

export function IndexView({
  file,
  meta,
  survey,
  treePages,
  cursor,
  keyBuf,
  lookup,
  inputMode,
}: {
  file: FmInput;
  meta: DbdMeta;
  survey: BtreeSurvey;
  treePages: number[];
  cursor: number;
  keyBuf: string;
  lookup: LookupResult | null;
  inputMode: boolean;
}) {
  const { buf } = file;
  if (survey.total === 0) {
    return (
      <Box flexDirection="column">
        <Text dimColor>空树（index_root = 0）：库里有行但没有索引页，可运行 csdbm &lt;db&gt; index 重建</Text>
      </Box>
    );
  }
  const pageNo = treePages[clamp(cursor, 0, treePages.length - 1)]!;
  const h = parsePageHeader(buf, pageNo);
  const recs = parseIdxRecs(buf, pageNo);
  return (
    <Box flexDirection="column">
      <Text bold>
        树高 {survey.height} · 根页 #{survey.root} · 叶页 {survey.leaves.length} · 内部页 {survey.innerCount}（本页在树序第{' '}
        {cursor + 1}/{treePages.length}）
      </Text>
      <Text dimColor>
        层页数：{survey.nodesByLevel.map((l, i) => `L${i}=${l.length}`).join(' · ')}（L0 为叶子）
      </Text>
      <Box marginTop={1} flexDirection="column">
        <Text>
          页 #{pageNo} · {pageTypeName(h.pageType)} · level {h.level} · {recs.length}/{IDX_REC_CAP} 条
        </Text>
        {recs.slice(0, 10).map((r, i) => (
          <Text key={i}>
            {h.pageType === PT_IDX_INNER
              ? `[${String(i).padStart(3)}] key=${String(r.key)} → 子页 #${r.page}`
              : `[${String(i).padStart(3)}] id=${String(r.key)} → 数据页 #${r.page} 槽 ${r.slot}`}
          </Text>
        ))}
        {recs.length > 10 ? <Text dimColor>… 其余 {recs.length - 10} 条省略</Text> : null}
      </Box>
      <Box marginTop={1} flexDirection="column">
        <Text>
          <Text color="yellow">查 id = </Text>
          {keyBuf.length > 0 ? keyBuf : <Text dimColor>（按 / 进入输入，回车查找）</Text>}
          {inputMode ? <Text color="green">▌</Text> : null}
        </Text>
        {lookup ? (
          <Box flexDirection="column">
            {lookup.steps.map((s, i) => (
              <Text key={i}>
                <Text color="cyan">{s.kind === 'leaf' ? '叶页' : '内页'}</Text> #{s.page} L{s.level} {s.nSlots} 条 ·{' '}
                {s.index < 0 ? '无 <= key 的条目' : `取第 ${s.index} 条 key=${String(s.key)}`}
                {s.child !== null ? ` → 页 #${s.child}` : ''}
              </Text>
            ))}
            {lookup.found && lookup.loc ? (
              <Text>
                <Text color="green">命中</Text> 数据页 #{lookup.loc.page} 槽 {lookup.loc.slot} ·{' '}
                {(() => {
                  try {
                    const r = parseRowAt(buf, lookup.loc.page, lookup.loc.slot);
                    return `${String(r.id)} ${r.studentNo} ${r.name}（行内 id ${String(r.id) === String(lookup.key) ? '与 key 一致 ✓' : '与 key 不一致 ✗'}）`;
                  } catch {
                    return '（该页/槽读不出来）';
                  }
                })()}
              </Text>
            ) : (
              <Text>
                <Text color="red">未命中</Text>
                {lookup.leafCandidate ? `（落点前一格：leaf 里的 id=${String(lookup.leafCandidate.key)}）` : ''}
              </Text>
            )}
          </Box>
        ) : (
          <Text dimColor>回车沿 根 → 内部页 → 叶页 下探，打印每一步取的是哪一条</Text>
        )}
      </Box>
    </Box>
  );
}

/* ------------------------------- 6. 布局 ------------------------------- */

export function LayoutView({ file, meta, survey, idx, pageNo }: { file: FmInput; meta: DbdMeta; survey: BtreeSurvey; idx: RowIndex; pageNo: number }) {
  const { buf, path } = file;
  const total = pageCount(buf);
  const lib = parseLibHeader(buf);
  const slots = parseCatalog(buf, lib);
  const dataStart = meta.dataFirst;
  const dataEnd = meta.dataLast;
  const leaves = survey.leaves;
  const leafStart = leaves.length > 0 ? leaves[0]! : 0;
  const leafEnd = leaves.length > 0 ? leaves[leaves.length - 1]! : 0;
  const innerPages = survey.nodesByLevel.slice(1).flat();
  const innerStart = innerPages.length > 0 ? Math.min(...innerPages) : 0;
  const line = (range: string, desc: string, hit: boolean) => (
    <Text key={range} color={hit ? 'green' : undefined} bold={hit}>
      {range.padEnd(22)} {desc}
      {hit ? '  <-- 你在这里' : ''}
    </Text>
  );
  return (
    <Box flexDirection="column">
      <Text bold>
        {path.split(/[\\/]/).pop()} · {total} 页 · {fmtBytes(buf.length)}
      </Text>
      <Box marginTop={1} flexDirection="column">
        {line('[0]', `库头页：${PAGE_HEADER_SIZE}B 页头 + ${LIB_SIZE}B 库头（${lib.magic}，${lib.tableCount} 张表）`, pageNo === 0)}
        {line(
          `[${slots[0]?.metaPage ?? 0}]`,
          `表块「${meta.tableName ?? '?'}」：${TBL_HEAD_SIZE}B 表头 + 32B 表名`,
          pageNo === (slots[0]?.metaPage ?? -1),
        )}
        {line(
          `[${lib.catalogPage}]`,
          `表目录：${slots.length} 个 40B 槽位（表名 + 表元数据页号）`,
          pageNo === lib.catalogPage,
        )}
        {line(
          `[${dataStart} .. ${dataEnd}]`,
          `数据页 × ${idx.chain.length}：每页 32B 页头 + ${rowsPerPage(meta.rowSize)} × ${meta.rowSize}B，prev/next 串成扫描链`,
          pageNo >= dataStart && pageNo <= dataEnd,
        )}
        {line(`[${leafStart} .. ${leafEnd}]`, `索引叶页 × ${leaves.length}：${IDX_REC_CAP} 条 × 16B，id → (页, 槽)`, pageNo >= leafStart && pageNo <= leafEnd)}
        {line(
          `[${innerStart} .. ${survey.root}]`,
          `索引内部页 × ${survey.innerCount}（含根 #${survey.root}，树高 ${survey.height}）：子页首 key → 子页号`,
          pageNo >= innerStart && pageNo <= survey.root,
        )}
      </Box>
      <Box marginTop={1} flexDirection="column">
        <Text dimColor>
          单一文件多表：行数据与索引同库，索引约占索引页 16B × {String(meta.rowCount)} ≈{' '}
          {fmtBytes(Number(meta.rowCount) * 16)}
        </Text>
        <Text dimColor>
          点查代价 = 树高 {survey.height} 次页读（{survey.height * PAGE_SIZE} B），与总行数无关；全表扫描要顺着 data 页链走 {idx.chain.length} 页
        </Text>
        {freePageChain(buf, meta).length > 0 ? (
          <Text dimColor>空闲页链：{freePageChain(buf, meta).map((p) => `#${p}`).join(' → ')}（delete 释放的页可复用）</Text>
        ) : null}
      </Box>
    </Box>
  );
}

/* -------------------------------- App -------------------------------- */

export default function App({ file }: { file: FmInput }) {
  const { exit } = useApp();
  const { buf } = file;
  const meta = useMemo(() => parseMeta(buf), [buf]);
  const idx = useMemo(() => buildRowIndex(buf, meta), [buf, meta]);
  const survey = useMemo(() => safeSurvey(buf, meta), [buf, meta]);
  const treePages = useMemo(() => survey.nodesByLevel.slice().reverse().flat(), [survey]);

  const [view, setView] = useState<View>('meta');
  const [pageNo, setPageNo] = useState(0);
  const [rowCursor, setRowCursor] = useState(0);
  const [idxCursor, setIdxCursor] = useState(0);
  const [keyBuf, setKeyBuf] = useState('');
  const [lookup, setLookup] = useState<LookupResult | null>(null);
  /** 索引视图的输入模式：按 / 进入，避免数字键与 1-6 视图切换冲突 */
  const [inputMode, setInputMode] = useState(false);

  const maxPage = pageCount(buf) - 1;
  const maxRow = Math.max(0, idx.length - 1);
  const maxIdx = Math.max(0, treePages.length - 1);

  useInput((input, key) => {
    if (inputMode) {
      if (key.escape) {
        setInputMode(false);
        return;
      }
      if (key.return) {
        setInputMode(false);
        if (keyBuf.length > 0) {
          try {
            setLookup(btreeLookup(buf, meta, BigInt(keyBuf)));
          } catch {
            setLookup(null);
          }
        }
        return;
      }
      if (key.backspace || key.delete) {
        setKeyBuf((k) => k.slice(0, -1));
        setLookup(null);
        return;
      }
      if (/^[0-9]$/.test(input)) {
        setKeyBuf((k) => (k.length < 18 ? k + input : k));
        setLookup(null);
      }
      return;
    }

    if (input === 'q' || key.escape) return exit();
    if (input === '1') return setView('meta');
    if (input === '2') return setView('pages');
    if (input === '3') return setView('rows');
    if (input === '4') return setView('detail');
    if (input === '5') return setView('index');
    if (input === '6') return setView('layout');

    if (view === 'pages') {
      if (key.upArrow || input === 'k') return setPageNo((p) => clamp(p - 1, 0, maxPage));
      if (key.downArrow || input === 'j') return setPageNo((p) => clamp(p + 1, 0, maxPage));
      if (key.pageUp) return setPageNo((p) => clamp(p - PAGE_STEP, 0, maxPage));
      if (key.pageDown) return setPageNo((p) => clamp(p + PAGE_STEP, 0, maxPage));
      if (input === 'g') return setPageNo(0);
      if (input === 'G') return setPageNo(maxPage);
      if (input === 'd') return setPageNo(meta.dataFirst);
      if (input === 'i') return setPageNo(meta.indexRoot);
      if (key.return) {
        const start = idx.pageStart.get(pageNo);
        if (start !== undefined) {
          setRowCursor(start);
          setView('rows');
        }
      }
      return;
    }

    if (view === 'rows' || view === 'detail') {
      if (key.upArrow || input === 'k') setRowCursor((c) => clamp(c - 1, 0, maxRow));
      else if (key.downArrow || input === 'j') setRowCursor((c) => clamp(c + 1, 0, maxRow));
      else if (key.pageUp) setRowCursor((c) => clamp(c - rowsPerPage(), 0, maxRow));
      else if (key.pageDown) setRowCursor((c) => clamp(c + rowsPerPage(), 0, maxRow));
      else if (input === 'g') setRowCursor(0);
      else if (input === 'G') setRowCursor(maxRow);
      else if (key.return && view === 'rows') setView('detail');
      else if (key.return && view === 'detail') setView('rows');
      else if (input === 'p' && idx.length > 0) setPageNo(idx.pages[rowCursor]!);
      return;
    }

    if (view === 'index') {
      if (key.upArrow || input === 'k') return setIdxCursor((c) => clamp(c - 1, 0, maxIdx));
      if (key.downArrow || input === 'j') return setIdxCursor((c) => clamp(c + 1, 0, maxIdx));
      if (key.pageUp) return setIdxCursor((c) => clamp(c - PAGE_STEP, 0, maxIdx));
      if (key.pageDown) return setIdxCursor((c) => clamp(c + PAGE_STEP, 0, maxIdx));
      if (input === 'g') return setIdxCursor(0);
      if (input === 'G') return setIdxCursor(maxIdx);
      if (input === '/') {
        setInputMode(true);
        return;
      }
      if (input === 'c') {
        setKeyBuf('');
        setLookup(null);
        return;
      }
      if (key.return && keyBuf.length > 0) {
        try {
          setLookup(btreeLookup(buf, meta, BigInt(keyBuf)));
        } catch {
          setLookup(null);
        }
      }
      return;
    }

    if (view === 'meta' && key.return) setView('pages');
  });

  const vi = VIEWS.findIndex((v) => v.key === view);
  const hint =
    view === 'pages'
      ? '↑↓ 翻页 · PgUp/PgDn 跨 16 页 · g/G 首末 · d 数据首页 · i 索引根页 · 回车看该页记录'
      : view === 'rows' || view === 'detail'
        ? '↑↓/jk 移行 · PgUp/PgDn 跨页 · g/G 首尾 · 回车切换列表/详情 · p 跳到所在页 · 数字键切视图'
        : view === 'index'
          ? inputMode ? '输入 id（0-9）· 回车查找 · Esc 取消 · Backspace 删字符' : '↑↓ 浏览索引页 · / 输入 id 查找 · c 清空 · q 退出'
          : '1-6 切换视图 · q 退出';

  return (
    <Box flexDirection="column">
      <Box marginBottom={1}>
        <Text bold color="cyan">
          ◉ csdb 数据文件
        </Text>
        <Text dimColor>
          {' '}
          {file.path} · {pageCount(buf)} 页 · {String(meta.rowCount)} 行 · 树高 {meta.indexHeight}
        </Text>
      </Box>
      <Box marginBottom={1}>
        {VIEWS.map((v, i) => (
          <Text key={v.key} color={i === vi ? 'green' : undefined} bold={i === vi}>
            {` ${i + 1}.${v.label} `}
          </Text>
        ))}
      </Box>
      {view === 'meta' && <MetaView file={file} />}
      {view === 'pages' && <PagesView file={file} pageNo={pageNo} />}
      {view === 'rows' && <RowsView file={file} idx={idx} cursor={rowCursor} />}
      {view === 'detail' && <DetailView file={file} idx={idx} cursor={rowCursor} />}
      {view === 'index' && (
        <IndexView
          file={file}
          meta={meta}
          survey={survey}
          treePages={treePages}
          cursor={idxCursor}
          keyBuf={keyBuf}
          lookup={lookup}
          inputMode={inputMode}
        />
      )}
      {view === 'layout' && <LayoutView file={file} meta={meta} survey={survey} idx={idx} pageNo={pageNo} />}
      <Box marginTop={1}>
        <Text dimColor>{hint}</Text>
      </Box>
    </Box>
  );
}

/** 索引损坏时不炸整个界面：退回"空树"呈现，把错误留在视图外 */
function safeSurvey(buf: Buffer, meta: DbdMeta): BtreeSurvey {
  try {
    return btreeSurvey(buf, meta);
  } catch {
    return { height: meta.indexHeight, root: meta.indexRoot, nodesByLevel: [], leaves: [], innerCount: 0, total: 0 };
  }
}
