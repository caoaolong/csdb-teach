import { readFileSync, statSync } from 'node:fs';
import type { Buffer } from 'node:buffer';

/**
 * csdb-teach v3 二进制格式解析（与 inc/storage/page.h、record.h、btree.h 的 C 布局对应）。
 *
 * v3 = 单一 .csdb 文件，页大小 4096，每页 32B 页头（page_no / page_type / level / n_slots /
 * prev / next …），页类型决定页体的解释方式：
 *   page 0        元数据页：页头 + 56B 元数据（magic CSDBD003、数据页链、B+ 树根页/树高）
 *   data          数据页：14 个 280B 定长槽位，prev/next 串成全表扫描链
 *   index-leaf    索引叶页：254 条 16B 条目，key(id) → (数据页号, 槽位)
 *   index-inner   索引内部页：254 条 16B 条目，key(子树最小 id) → 子页号
 *   free          空闲页：挂在 free_page_head 链上
 *
 * 前提：C 端按本机字节序 fwrite 结构体，x86-64 上即小端（LE），
 * 这里一律按 LE 解码。换大端机器需同步两边（教学暂不处理）。
 */

export const PAGE_SIZE = 4096;
export const PAGE_HEADER_SIZE = 32;
export const PAGE_BODY_OFF = 32;
export const PAGE_BODY_SIZE = PAGE_SIZE - PAGE_HEADER_SIZE; // 4064

export const DB_MAGIC = 'CSDBD003';
export const DB_MAGIC_V4 = 'CSDBD004';
export const DB_VERSION = 3;
export const META_OFF = PAGE_BODY_OFF; // 元数据紧接页头
export const META_SIZE = 56;

export const DBD_ROW_SIZE = 280;
export const IDX_REC_SIZE = 16;
/** 每页索引条目容量 = 4064 / 16 = 254（C 端可被 -DIDX_REC_CAP 覆盖） */
export const IDX_REC_CAP = Math.floor(PAGE_BODY_SIZE / IDX_REC_SIZE);

/** 空闲槽链指针位置：offsetof(student_t, student_no) = 8，借用学号前 8 字节 */
export const FREE_NEXT_OFF = 8;

export const PT_FREE = 0;
export const PT_META = 1;
export const PT_DATA = 2;
export const PT_IDX_LEAF = 3;
export const PT_IDX_INNER = 4;

export function pageTypeName(t: number): string {
  switch (t) {
    case PT_FREE:
      return 'free';
    case PT_META:
      return 'meta';
    case PT_DATA:
      return 'data';
    case PT_IDX_LEAF:
      return 'index-leaf';
    case PT_IDX_INNER:
      return 'index-inner';
    default:
      return `unknown(${t})`;
  }
}

function dvAt(buf: Buffer, off: number, len: number): DataView {
  return new DataView(buf.buffer, buf.byteOffset + off, len);
}

export function pageCount(buf: Buffer): number {
  return Math.floor(buf.length / PAGE_SIZE);
}

/* ------------------------------ 页头 ------------------------------ */

export interface PageHeader {
  pageNo: number;
  pageType: number;
  level: number;
  nSlots: number;
  freeOff: number;
  fragBytes: number;
  flags: number;
  prevPage: number;
  nextPage: number;
  checksum: number;
  reserved: number;
}

/** 读第 pageNo 页的页头，并校验页头里的 page_no 与所在位置一致 */
export function parsePageHeader(buf: Buffer, pageNo: number): PageHeader {
  if (!Number.isInteger(pageNo) || pageNo < 0) throw new RangeError(`页号非法: ${pageNo}`);
  const base = pageNo * PAGE_SIZE;
  if (base + PAGE_SIZE > buf.length) {
    throw new RangeError(`页 #${pageNo} 越界（文件 ${buf.length} 字节 = ${pageCount(buf)} 个整页）`);
  }
  const dv = dvAt(buf, base, PAGE_HEADER_SIZE);
  const h: PageHeader = {
    pageNo: dv.getUint32(0, true),
    pageType: dv.getUint16(4, true),
    level: dv.getUint16(6, true),
    nSlots: dv.getUint16(8, true),
    freeOff: dv.getUint16(10, true),
    fragBytes: dv.getUint16(12, true),
    flags: dv.getUint16(14, true),
    prevPage: dv.getUint32(16, true),
    nextPage: dv.getUint32(20, true),
    checksum: dv.getUint32(24, true),
    reserved: dv.getUint32(28, true),
  };
  if (h.pageNo !== pageNo) {
    throw new Error(`页号校验失败：第 ${pageNo} 页的页头写的是 ${h.pageNo}（页错位或文件被截断）`);
  }
  return h;
}

/* ----------------------------- 文件类型 ----------------------------- */

export type FileKind = 'v3' | 'legacy' | 'unknown';

/** v3 的魔数在 page 0 的页体里（偏移 32），不在文件开头——开头是页头 */
export function detectKind(buf: Buffer): FileKind {
  if (buf.length >= META_OFF + 8) {
    const magic = buf.subarray(META_OFF, META_OFF + 8).toString('ascii');
    if (magic === DB_MAGIC || magic === DB_MAGIC_V4) return 'v3';
  }
  if (buf.length >= 8) {
    const head = buf.subarray(0, 8).toString('ascii');
    if (head === 'CSDBD001' || head === 'CSDBD002' || head === 'CSDBIDX1') return 'legacy';
  }
  return 'unknown';
}

export interface LoadedFile {
  path: string;
  buf: Buffer;
  size: number;
}

export function loadFile(path: string): LoadedFile {
  const st = statSync(path);
  if (!st.isFile()) throw new Error(`不是普通文件: ${path}`);
  return { path, buf: readFileSync(path), size: st.size };
}

/* --------------------------- 元数据（page 0） --------------------------- */

export interface DbdMeta {
  magic: string;
  version: number;
  rowSize: number;
  /** 已分配槽数（含墓碑） */
  rowCount: bigint;
  dataFirst: number;
  dataLast: number;
  indexRoot: number;
  indexHeight: number;
  freeSlotHead: bigint;
  freePageHead: number;
  reserved: number;
  /** v4：表名（v3 无此字段） */
  tableName?: string;
  /** v4：表数量与目录页 */
  tableCount?: number;
  catalogPage?: number;
  /** v4：库头原始偏移信息（展示用） */
  libMagic?: string;
}

/** v4 库头（page 0 页体，40 字节） */
export interface LibHeader {
  magic: string;
  version: number;
  rowSize: number;
  tableCount: number;
  catalogPage: number;
  freePageHead: bigint;
}

export function parseLibHeader(buf: Buffer): LibHeader {
  const dv = dvAt(buf, META_OFF, 40);
  return {
    magic: buf.subarray(META_OFF, META_OFF + 8).toString('ascii'),
    version: dv.getUint32(8, true),
    rowSize: dv.getUint32(12, true),
    tableCount: dv.getUint32(16, true),
    catalogPage: dv.getUint32(20, true),
    freePageHead: dv.getBigUint64(24, true),
  };
}

/** v4 表目录槽位（36 → 实际 40 字节含填充） */
export interface CatalogSlot {
  name: string;
  metaPage: number;
}

export function parseCatalog(buf: Buffer, lib: LibHeader): CatalogSlot[] {
  if (lib.catalogPage === 0) return [];
  const hdr = parsePageHeader(buf, lib.catalogPage);
  const out: CatalogSlot[] = [];
  for (let i = 0; i < hdr.nSlots; i++) {
    const base = lib.catalogPage * PAGE_SIZE + PAGE_BODY_OFF + i * 40;
    if (base + 40 > buf.length) break;
    const name = cstr(buf, base, 32);
    const dv = dvAt(buf, base, 40);
    const metaPage = dv.getUint32(32, true);
    if (metaPage !== 0) out.push({ name, metaPage });
  }
  return out;
}

/** v4：读某表表块（页体 = db_header_t 56B + 表名 32B） */
export function parseTableMeta(buf: Buffer, metaPage: number): DbdMeta {
  const base = metaPage * PAGE_SIZE + PAGE_BODY_OFF;
  if (base + 88 > buf.length) throw new Error(`表元数据页 ${metaPage} 越界`);
  const dv = dvAt(buf, base, 56);
  return {
    magic: buf.subarray(base, base + 8).toString('ascii'),
    version: dv.getUint32(8, true),
    rowSize: dv.getUint32(12, true),
    rowCount: dv.getBigUint64(16, true),
    dataFirst: dv.getUint32(24, true),
    dataLast: dv.getUint32(28, true),
    indexRoot: dv.getUint32(32, true),
    indexHeight: dv.getUint32(36, true),
    freeSlotHead: dv.getBigUint64(40, true),
    freePageHead: dv.getUint32(48, true),
    reserved: dv.getUint32(52, true),
    tableName: cstr(buf, base + 56, 32),
  };
}

function parseMetaV4(buf: Buffer): DbdMeta {
  const lib = parseLibHeader(buf);
  if (lib.version !== 4) throw new Error(`v4 版本字段是 ${lib.version}，期望 4`);
  const slots = parseCatalog(buf, lib);
  if (slots.length === 0) throw new Error('v4 库没有任何表（目录为空）');
  const meta = parseTableMeta(buf, slots[0].metaPage);
  meta.tableCount = slots.length;
  meta.catalogPage = lib.catalogPage;
  meta.libMagic = lib.magic;
  return meta;
}

export function parseMeta(buf: Buffer): DbdMeta {
  if (buf.length < PAGE_SIZE) throw new Error(`文件过短（${buf.length} 字节），不是 csdb 数据文件`);
  const magic = buf.subarray(META_OFF, META_OFF + 8).toString('ascii');
  if (magic === DB_MAGIC_V4) {
    return parseMetaV4(buf);
  }
  if (magic !== DB_MAGIC) {
    const head = buf.subarray(0, 8).toString('ascii');
    if (head === 'CSDBD001' || head === 'CSDBD002') {
      throw new Error(`这是旧格式 ${head}（v1/v2），v3 页式格式不兼容；请用 csdbm <csv> import 重新导入`);
    }
    if (head === 'CSDBIDX1') throw new Error('这是 v2 的 .dbi 索引文件，v3 已把索引内嵌进 .csdb');
    throw new Error(`魔数不匹配（page 0 页体读到 "${magic}"），不是 csdb v3 数据文件`);
  }
  const hdr = parsePageHeader(buf, 0);
  if (hdr.pageType !== PT_META) {
    throw new Error(`第 0 页类型是 ${pageTypeName(hdr.pageType)}，期望 meta`);
  }
  const dv = dvAt(buf, META_OFF, META_SIZE);
  const meta: DbdMeta = {
    magic,
    version: dv.getUint32(8, true),
    rowSize: dv.getUint32(12, true),
    rowCount: dv.getBigUint64(16, true),
    dataFirst: dv.getUint32(24, true),
    dataLast: dv.getUint32(28, true),
    indexRoot: dv.getUint32(32, true),
    indexHeight: dv.getUint32(36, true),
    freeSlotHead: dv.getBigUint64(40, true),
    freePageHead: dv.getUint32(48, true),
    reserved: dv.getUint32(52, true),
  };
  if (meta.version !== DB_VERSION) throw new Error(`版本字段是 ${meta.version}，期望 ${DB_VERSION}`);
  if (meta.rowSize === 0 || meta.rowSize > PAGE_BODY_SIZE) {
    throw new Error(`行宽字段非法: ${meta.rowSize}`);
  }
  return meta;
}

/* ------------------------------ 数据页 ------------------------------ */

/** 每页可放整行数（行不跨页），v3 下为 14 */
export function rowsPerPage(rowSize: number = DBD_ROW_SIZE): number {
  return Math.floor(PAGE_BODY_SIZE / rowSize);
}

/** 第 slot 行在该页内的字节偏移（页内相对） */
export function pageSlotOff(slot: number, rowSize: number = DBD_ROW_SIZE): number {
  return PAGE_BODY_OFF + slot * rowSize;
}

/** (页号, 槽位) → 文件绝对偏移 */
export function slotToOffset(pageNo: number, slot: number, rowSize: number = DBD_ROW_SIZE): number {
  return pageNo * PAGE_SIZE + pageSlotOff(slot, rowSize);
}

/** 绝对偏移 → (页号, 槽位)；非法返回 null */
export function offsetToSlot(off: number, rowSize: number = DBD_ROW_SIZE): { page: number; slot: number } | null {
  if (!Number.isInteger(off) || off < PAGE_SIZE) return null;
  const page = Math.floor(off / PAGE_SIZE);
  const inPage = off % PAGE_SIZE;
  if (inPage < PAGE_BODY_OFF) return null;
  const rem = inPage - PAGE_BODY_OFF;
  if (rem % rowSize !== 0) return null;
  const slot = rem / rowSize;
  if (slot >= rowsPerPage(rowSize)) return null;
  return { page, slot };
}

/** 行内字段表（偏移/大小与 inc/storage/record.h:student_t 一致） */
export const DBD_FIELDS = [
  { name: 'id', off: 0, size: 8, type: 'int64' },
  { name: 'student_no', off: 8, size: 16, type: 'char' },
  { name: 'name', off: 24, size: 64, type: 'char' },
  { name: 'gender', off: 88, size: 8, type: 'char' },
  { name: 'age', off: 96, size: 4, type: 'int32' },
  { name: 'major', off: 100, size: 32, type: 'char' },
  { name: 'grade', off: 132, size: 16, type: 'char' },
  { name: 'course', off: 148, size: 32, type: 'char' },
  { name: 'score', off: 180, size: 4, type: 'int32' },
  { name: 'email', off: 184, size: 64, type: 'char' },
  { name: 'phone', off: 248, size: 32, type: 'char' },
] as const;

export interface StudentRow {
  id: bigint;
  studentNo: string;
  name: string;
  gender: string;
  age: number;
  major: string;
  grade: string;
  course: string;
  score: number;
  email: string;
  phone: string;
  /** 所在数据页号 */
  page: number;
  /** 页内槽位 */
  slot: number;
  /** 该行首字节在文件中的绝对偏移 */
  offset: number;
}

/** 零填充 C 字符串：读到 NUL 为止，剩余忽略 */
export function cstr(buf: Buffer, off: number, len: number): string {
  const slice = buf.subarray(off, off + len);
  const nul = slice.indexOf(0);
  return slice.subarray(0, nul < 0 ? len : nul).toString('utf8');
}

export function parseRowAt(
  buf: Buffer,
  pageNo: number,
  slot: number,
  rowSize: number = DBD_ROW_SIZE,
): StudentRow {
  const rpp = rowsPerPage(rowSize);
  if (slot < 0 || slot >= rpp) throw new RangeError(`槽位越界: ${slot}（每页 ${rpp} 个槽位）`);
  const base = slotToOffset(pageNo, slot, rowSize);
  if (base + rowSize > buf.length) {
    throw new RangeError(`页 #${pageNo} 槽位 ${slot} 越界（文件 ${buf.length} 字节）`);
  }
  const dv = dvAt(buf, base, rowSize);
  return {
    id: dv.getBigInt64(0, true),
    studentNo: cstr(buf, base + 8, 16),
    name: cstr(buf, base + 24, 64),
    gender: cstr(buf, base + 88, 8),
    age: dv.getInt32(96, true),
    major: cstr(buf, base + 100, 32),
    grade: cstr(buf, base + 132, 16),
    course: cstr(buf, base + 148, 32),
    score: dv.getInt32(180, true),
    email: cstr(buf, base + 184, 64),
    phone: cstr(buf, base + 248, 32),
    page: pageNo,
    slot,
    offset: base,
  };
}

/** 页内已用槽位对应的行（n_slots 决定读几个） */
export function dataPageRows(buf: Buffer, pageNo: number, rowSize: number = DBD_ROW_SIZE): StudentRow[] {
  const h = parsePageHeader(buf, pageNo);
  if (h.pageType !== PT_DATA) {
    throw new Error(`页 #${pageNo} 类型是 ${pageTypeName(h.pageType)}，不是 data 页`);
  }
  const n = Math.min(h.nSlots, rowsPerPage(rowSize));
  const out: StudentRow[] = [];
  for (let s = 0; s < n; s++) out.push(parseRowAt(buf, pageNo, s, rowSize));
  return out;
}

export interface DataPageInfo {
  pageNo: number;
  prev: number;
  next: number;
  /** 已用槽位 */
  used: number;
  /** 每页容量 */
  capacity: number;
  freeOff: number;
}

/** 沿 data_first → next 走完整条数据页链（全表扫描顺序） */
export function dataPageChain(buf: Buffer, meta: DbdMeta): DataPageInfo[] {
  const out: DataPageInfo[] = [];
  const total = pageCount(buf);
  const seen = new Set<number>();
  let page = meta.dataFirst;
  while (page !== 0) {
    if (page >= total || seen.has(page)) break;
    seen.add(page);
    const h = parsePageHeader(buf, page);
    if (h.pageType !== PT_DATA) {
      throw new Error(`数据页链在页 #${page} 断链：该页类型是 ${pageTypeName(h.pageType)}`);
    }
    out.push({
      pageNo: page,
      prev: h.prevPage,
      next: h.nextPage,
      used: h.nSlots,
      capacity: rowsPerPage(meta.rowSize),
      freeOff: h.freeOff,
    });
    page = h.nextPage;
  }
  return out;
}

export interface RowIndex {
  /** 全局行序 → 数据页号 */
  pages: Int32Array;
  /** 全局行序 → 页内槽位 */
  slots: Uint16Array;
  length: number;
  /** 数据页号 → 该页首行的全局行序 */
  pageStart: Map<number, number>;
  /** 数据页链（扫描顺序） */
  chain: DataPageInfo[];
}

/** 建立"全局行序 → (页, 槽)"映射：按数据页链顺序 + 页内槽位升序 */
export function buildRowIndex(buf: Buffer, meta: DbdMeta): RowIndex {
  const chain = dataPageChain(buf, meta);
  let total = 0;
  for (const p of chain) total += p.used;
  const pages = new Int32Array(total);
  const slots = new Uint16Array(total);
  const pageStart = new Map<number, number>();
  let i = 0;
  for (const p of chain) {
    pageStart.set(p.pageNo, i);
    for (let s = 0; s < p.used; s++) {
      pages[i] = p.pageNo;
      slots[i] = s;
      i++;
    }
  }
  return { pages, slots, length: total, pageStart, chain };
}

/** 墓碑行判定（id <= 0，与 C 端 TOMBSTONE_ID 一致） */
export function isTombstone(id: bigint): boolean {
  return id <= 0n;
}

/* ------------------------------ 索引页 ------------------------------ */

export interface IdxRec {
  key: bigint;
  /** 叶：数据页号；内部页：子页号 */
  page: number;
  /** 叶：页内槽位；内部页：恒 0 */
  slot: number;
}

export function parseIdxRecs(buf: Buffer, pageNo: number): IdxRec[] {
  const h = parsePageHeader(buf, pageNo);
  if (h.pageType !== PT_IDX_LEAF && h.pageType !== PT_IDX_INNER) {
    throw new Error(`页 #${pageNo} 类型是 ${pageTypeName(h.pageType)}，不是索引页`);
  }
  const n = Math.min(h.nSlots, IDX_REC_CAP);
  const out: IdxRec[] = [];
  if (n === 0) return out;
  const dv = dvAt(buf, pageNo * PAGE_SIZE + PAGE_BODY_OFF, n * IDX_REC_SIZE);
  for (let i = 0; i < n; i++) {
    const o = i * IDX_REC_SIZE;
    out.push({ key: dv.getBigInt64(o, true), page: dv.getUint32(o + 8, true), slot: dv.getUint16(o + 12, true) });
  }
  return out;
}

export interface BtreeSurvey {
  height: number;
  root: number;
  /** nodesByLevel[0] 是叶子层（level 0），最后一项是根 */
  nodesByLevel: number[][];
  leaves: number[];
  innerCount: number;
  total: number;
}

/** 自根向下逐层展开（只读页头，不解析条目内容以外的东西） */
export function btreeSurvey(buf: Buffer, meta: DbdMeta): BtreeSurvey {
  if (meta.indexRoot === 0 || meta.indexHeight === 0) {
    return { height: 0, root: 0, nodesByLevel: [], leaves: [], innerCount: 0, total: 0 };
  }
  const nodesByLevel: number[][] = [];
  let cur = [meta.indexRoot];
  for (let lvl = meta.indexHeight - 1; lvl >= 0; lvl--) {
    nodesByLevel[lvl] = cur;
    if (lvl === 0) break;
    const next: number[] = [];
    for (const p of cur) {
      const h = parsePageHeader(buf, p);
      if (h.pageType !== PT_IDX_INNER) {
        throw new Error(`页 #${p} 应为 index-inner（第 ${lvl} 层），实际是 ${pageTypeName(h.pageType)}`);
      }
      for (const r of parseIdxRecs(buf, p)) next.push(r.page);
    }
    if (next.length > 200000) throw new Error('索引层页数异常，疑似页链成环');
    cur = next;
  }
  const leaves = nodesByLevel[0] ?? [];
  const total = nodesByLevel.reduce((a, b) => a + b.length, 0);
  return { height: meta.indexHeight, root: meta.indexRoot, nodesByLevel, leaves, innerCount: total - leaves.length, total };
}

export interface LookupStep {
  page: number;
  level: number;
  kind: 'inner' | 'leaf';
  nSlots: number;
  /** 选中条目下标；-1 表示没有 <= key 的条目 */
  index: number;
  /** 选中条目的 key */
  key: bigint | null;
  /** 内部页走向的子页号 */
  child: number | null;
}

export interface LookupResult {
  found: boolean;
  key: bigint;
  /** 命中的 (数据页, 槽位) */
  loc: { page: number; slot: number } | null;
  /** 下探路径（含根与叶） */
  steps: LookupStep[];
  /** 叶页里 <= key 的最后一条（即使 key 不相等也返回，便于看"落在哪一格"） */
  leafCandidate: IdxRec | null;
}

/** 返回 key <= target 的条目个数（即第一条 > target 的下标），与 C 端 keys_le 一致 */
function keysLe(recs: IdxRec[], key: bigint): number {
  let lo = 0;
  let hi = recs.length;
  while (lo < hi) {
    const mid = lo + ((hi - lo) >> 1);
    if (recs[mid]!.key <= key) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

/** 模拟 btree_lookup：根 → 内部页二分 → 叶页二分 */
export function btreeLookup(buf: Buffer, meta: DbdMeta, key: bigint): LookupResult {
  const steps: LookupStep[] = [];
  if (meta.indexRoot === 0 || meta.indexHeight === 0) {
    return { found: false, key, loc: null, steps, leafCandidate: null };
  }
  let page = meta.indexRoot;
  for (let lvl = meta.indexHeight - 1; lvl > 0; lvl--) {
    const h = parsePageHeader(buf, page);
    if (h.pageType !== PT_IDX_INNER) {
      throw new Error(`页 #${page} 应为 index-inner，实际是 ${pageTypeName(h.pageType)}`);
    }
    const recs = parseIdxRecs(buf, page);
    if (recs.length === 0) return { found: false, key, loc: null, steps, leafCandidate: null };
    const u = keysLe(recs, key);
    const c = u === 0 ? 0 : u - 1;
    const rec = recs[c]!;
    steps.push({ page, level: lvl, kind: 'inner', nSlots: recs.length, index: c, key: rec.key, child: rec.page });
    page = rec.page;
  }
  const h = parsePageHeader(buf, page);
  if (h.pageType !== PT_IDX_LEAF) {
    throw new Error(`页 #${page} 应为 index-leaf，实际是 ${pageTypeName(h.pageType)}`);
  }
  const recs = parseIdxRecs(buf, page);
  const u = keysLe(recs, key);
  const cand = u === 0 ? null : recs[u - 1]!;
  steps.push({
    page,
    level: 0,
    kind: 'leaf',
    nSlots: recs.length,
    index: cand ? u - 1 : -1,
    key: cand ? cand.key : null,
    child: null,
  });
  if (!cand || cand.key !== key) {
    return { found: false, key, loc: null, steps, leafCandidate: cand };
  }
  return { found: true, key, loc: { page: cand.page, slot: cand.slot }, steps, leafCandidate: cand };
}

/* ----------------------------- 空闲链 ----------------------------- */

export interface FreeSlotEntry {
  /** 槽位绝对偏移 */
  off: bigint;
  page: number;
  slot: number;
  /** 下一个空闲槽的绝对偏移，0 = 链尾 */
  next: bigint;
}

export function parseFreeNext(buf: Buffer, absOff: number): bigint {
  if (absOff < 0 || absOff + FREE_NEXT_OFF + 8 > buf.length) return 0n;
  return dvAt(buf, absOff + FREE_NEXT_OFF, 8).getBigInt64(0, true);
}

/** 沿 free_slot_head 走空闲槽链（insert 复用已删槽位时用） */
export function freeSlotChain(buf: Buffer, meta: DbdMeta, rowSize: number = DBD_ROW_SIZE): FreeSlotEntry[] {
  const out: FreeSlotEntry[] = [];
  if (meta.freeSlotHead === 0n) return out;
  const seen = new Set<string>();
  let off = meta.freeSlotHead;
  while (off !== 0n) {
    const key = off.toString();
    if (seen.has(key)) break;
    seen.add(key);
    const loc = offsetToSlot(Number(off), rowSize);
    if (!loc) break;
    const next = parseFreeNext(buf, Number(off));
    out.push({ off, page: loc.page, slot: loc.slot, next });
    off = next;
  }
  return out;
}

/** 沿 free_page_head 走空闲页链（页被释放后复用） */
export function freePageChain(buf: Buffer, meta: DbdMeta): number[] {
  const out: number[] = [];
  const total = pageCount(buf);
  const seen = new Set<number>();
  let page = meta.freePageHead;
  while (page !== 0) {
    if (page >= total || seen.has(page)) break;
    seen.add(page);
    out.push(page);
    page = parsePageHeader(buf, page).nextPage;
  }
  return out;
}

/* ------------------------------ 全文件统计 ------------------------------ */

export interface PageStats {
  total: number;
  /** 各页类型计数，下标即页类型 */
  byType: number[];
  /** 页头校验失败的页号（最多留 20 个） */
  corrupt: number[];
}

export function pageStats(buf: Buffer): PageStats {
  const total = pageCount(buf);
  const byType = [0, 0, 0, 0, 0];
  const corrupt: number[] = [];
  for (let p = 0; p < total; p++) {
    try {
      const h = parsePageHeader(buf, p);
      if (h.pageType < byType.length) byType[h.pageType]! += 1;
    } catch {
      if (corrupt.length < 20) corrupt.push(p);
    }
  }
  return { total, byType, corrupt };
}

/* --------------------------------- 输出 --------------------------------- */

/** RFC4180 转义（与 C 端 csv_escape 一致），供 --dump 输出 CSV 行 */
export function escapeCell(v: string): string {
  if (v.includes('"') || v.includes(',') || v.includes('\n') || v.includes('\r')) {
    return `"${v.replace(/"/g, '""')}"`;
  }
  return v;
}

export function rowToCsv(r: StudentRow): string {
  return [
    String(r.id),
    escapeCell(r.studentNo),
    escapeCell(r.name),
    escapeCell(r.gender),
    String(r.age),
    escapeCell(r.major),
    escapeCell(r.grade),
    escapeCell(r.course),
    String(r.score),
    escapeCell(r.email),
    escapeCell(r.phone),
  ].join(',');
}

/** 经典 hex+ascii，每行 16 字节，base 为该段在文件中的起始偏移 */
export function hexDump(buf: Buffer, base: number = 0): string[] {
  const lines: string[] = [];
  for (let i = 0; i < buf.length; i += 16) {
    const chunk = buf.subarray(i, Math.min(i + 16, buf.length));
    const hex = [...chunk].map((b) => b.toString(16).padStart(2, '0')).join(' ');
    const ascii = [...chunk].map((b) => (b >= 32 && b < 127 ? String.fromCharCode(b) : '.')).join('');
    lines.push(`${(base + i).toString(16).padStart(8, '0')}  ${hex.padEnd(48)}  ${ascii}`);
  }
  return lines;
}

export function fmtOff(n: number | bigint): string {
  const s = typeof n === 'bigint' ? n.toString() : String(n);
  return `${s} (0x${BigInt(s).toString(16)})`;
}

export function fmtBytes(n: number): string {
  if (n < 1024) return `${n} B`;
  if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KB`;
  return `${(n / 1024 / 1024).toFixed(1)} MB`;
}
