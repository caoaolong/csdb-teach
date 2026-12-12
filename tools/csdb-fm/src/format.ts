import { readFileSync, statSync } from 'node:fs';
import type { Buffer } from 'node:buffer';

/**
 * csdb-teach 二进制格式解析（与 inc/record.h、inc/index.h 的 C 布局对应）。
 *
 * 前提：C 端按本机字节序 fwrite 结构体，x86-64 上即小端（LE），
 * 这里一律按 LE 解码。换大端机器需同步两边（教学暂不处理）。
 */

export const DBD_MAGIC = 'CSDB0001';
export const DBI_MAGIC = 'CSDBIDX1';
export const PAGE_HEADER_SIZE = 32;
export const DB_HEADER_OFFSET = PAGE_HEADER_SIZE;
export const DBD_HEADER_SIZE = 64;
export const DBD_ROW_SIZE = 280;
export const PAGE_SIZE = 4096;
export const DBI_HEADER_SIZE = 32;
export const DBI_ENTRY_SIZE = 16;

export const PAGE_TYPE_NAMES: Record<number, string> = {
  0: 'FREE',
  1: 'META',
  2: 'DATA',
  3: 'INDEX',
};

export interface PageHeader {
  type: number;
  level: number;
  pageNo: number;
  tableId: number;
  indexId: number;
  slotCount: number;
}

export function parsePageHeader(buf: Buffer, pageNo: number): PageHeader {
  const base = pageNo * PAGE_SIZE;
  if (base + PAGE_HEADER_SIZE > buf.length) throw new RangeError(`页 #${pageNo} 越界（文件 ${buf.length} 字节）`);
  if (buf.subarray(base, base + 4).toString('ascii') !== 'CSPG') throw new Error(`页 #${pageNo} 页头魔数不匹配`);
  const dv = new DataView(buf.buffer, buf.byteOffset + base, PAGE_HEADER_SIZE);
  const header = {
    type: dv.getUint16(4, true),
    level: dv.getUint16(6, true),
    pageNo: dv.getUint32(8, true),
    tableId: dv.getUint32(12, true),
    indexId: dv.getUint32(16, true),
    slotCount: dv.getUint16(20, true),
  };
  if (header.pageNo !== pageNo) throw new Error(`页头页号不匹配：文件位置 ${pageNo}，页头 ${header.pageNo}`);
  return header;
}

/** 每页可容纳完整行数（行不跨页，扣除 32B 页头） */
export function rowsPerPage(rowSize: number = DBD_ROW_SIZE): number {
  return Math.floor((PAGE_SIZE - PAGE_HEADER_SIZE) / rowSize);
}

/** 第 rid 行首字节偏移（数据从 page 1 起，页内先跳过页头） */
export function rowOffset(rid: number, rowSize: number = DBD_ROW_SIZE): number {
  const rpp = rowsPerPage(rowSize);
  const page = 1 + Math.floor(rid / rpp);
  const slot = rid % rpp;
  return page * PAGE_SIZE + PAGE_HEADER_SIZE + slot * rowSize;
}

/** 绝对偏移 → 行号；非法返回 -1 */
export function offsetToRid(off: bigint, rowSize: number = DBD_ROW_SIZE): number {
  if (off < BigInt(PAGE_SIZE + PAGE_HEADER_SIZE)) return -1;
  const rpp = BigInt(rowsPerPage(rowSize));
  const page = off / BigInt(PAGE_SIZE);
  const pageOff = off % BigInt(PAGE_SIZE);
  if (pageOff < BigInt(PAGE_HEADER_SIZE)) return -1;
  const payloadOff = pageOff - BigInt(PAGE_HEADER_SIZE);
  if (payloadOff % BigInt(rowSize) !== 0n) return -1;
  const slot = payloadOff / BigInt(rowSize);
  if (slot >= rpp) return -1;
  return Number((page - 1n) * rpp + slot);
}

export type FileKind = 'dbd' | 'dbi' | 'unknown';

export function detectKind(buf: Buffer): FileKind {
  if (buf.length < 8) return 'unknown';
  const magic = buf.subarray(0, 8).toString('ascii');
  const dbMagic = buf.length >= DB_HEADER_OFFSET + 8
    ? buf.subarray(DB_HEADER_OFFSET, DB_HEADER_OFFSET + 8).toString('ascii')
    : '';
  if (dbMagic === DBD_MAGIC) return 'dbd';
  if (magic === DBI_MAGIC) return 'dbi';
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

/* ------------------------------- .csdb ------------------------------- */

export interface DbdHeader {
  version: number;
  rowSize: number;
  rowCount: bigint;
  freeHead: bigint;
  indexCount: bigint;
  dataVersion: bigint;
  indexVersion: bigint;
  indexFirstPage: number;
}

export function parseDbdHeader(buf: Buffer): DbdHeader {
  if (buf.length < DB_HEADER_OFFSET + DBD_HEADER_SIZE) throw new Error(`文件过短（${buf.length} 字节），不是 .csdb`);
  if (detectKind(buf) !== 'dbd') throw new Error('魔数不匹配，不是 .csdb 主文件');
  const dv = new DataView(buf.buffer, buf.byteOffset + DB_HEADER_OFFSET, DBD_HEADER_SIZE);
  return {
    version: dv.getUint32(8, true),
    rowSize: dv.getUint32(12, true),
    rowCount: dv.getBigUint64(16, true),
    freeHead: dv.getBigUint64(24, true),
    indexCount: dv.getBigUint64(32, true),
    dataVersion: dv.getBigUint64(40, true),
    indexVersion: dv.getBigUint64(48, true),
    indexFirstPage: dv.getUint32(56, true),
  };
}

/** 内嵌索引条目（位于 .csdb 数据页之后，每页先跳过页头） */
export function parseEmbeddedIndexEntry(buf: Buffer, header: DbdHeader, index: number): DbiEntry {
  if (index < 0) throw new RangeError(`索引条目号越界: ${index}`);
  if (header.indexFirstPage === 0) throw new Error('主文件尚无内嵌索引');
  const perPage = Math.floor((PAGE_SIZE - PAGE_HEADER_SIZE) / DBI_ENTRY_SIZE);
  const page = header.indexFirstPage + Math.floor(index / perPage);
  const slot = index % perPage;
  const base = page * PAGE_SIZE + PAGE_HEADER_SIZE + slot * DBI_ENTRY_SIZE;
  if (base + DBI_ENTRY_SIZE > buf.length) throw new RangeError(`索引条目 #${index} 越界（文件 ${buf.length} 字节）`);
  const dv = new DataView(buf.buffer, buf.byteOffset + base, DBI_ENTRY_SIZE);
  return { id: dv.getBigInt64(0, true), offset: dv.getBigInt64(8, true) };
}

/** 空闲链指针在行内偏移（与 C 端 FREE_NEXT_OFF 一致） */
export const FREE_NEXT_OFF = 8;

/** 读某槽位的链指针（next 空闲偏移），行首 base 需合法 */
export function parseFreeNext(buf: Buffer, rowBase: number): bigint {
  const dv = new DataView(buf.buffer, buf.byteOffset + rowBase + FREE_NEXT_OFF, 8);
  return dv.getBigInt64(0, true);
}

/** 沿 freeHead 走空闲链，返回槽位行号数组（防环封顶） */
export function freeChain(buf: Buffer): number[] {
  const h = parseDbdHeader(buf);
  if (h.freeHead === 0n) return [];
  const out: number[] = [];
  const seen = new Set<string>();
  let off = h.freeHead;
  const total = Number(h.rowCount);
  while (off !== 0n) {
    const key = off.toString();
    if (seen.has(key)) break;
    seen.add(key);
    const rid = offsetToRid(off, h.rowSize);
    if (!Number.isInteger(rid) || rid < 0 || rid >= total) break;
    out.push(rid);
    const base = rowOffset(rid, h.rowSize);
    if (base + DBD_ROW_SIZE > buf.length) break;
    off = parseFreeNext(buf, base);
  }
  return out;
}

/** 墓碑行判定（id <= 0，与 C 端一致） */
export function isTombstone(id: bigint): boolean {
  return id <= 0n;
}

/** 行内字段表（偏移/大小与 inc/record.h:student_t 一致） */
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
  /** 该行首字节在文件中的绝对偏移 */
  offset: number;
}

/** 零填充 C 字符串：读到 NUL 为止，剩余忽略 */
export function cstr(buf: Buffer, off: number, len: number): string {
  const slice = buf.subarray(off, off + len);
  const nul = slice.indexOf(0);
  return slice.subarray(0, nul < 0 ? len : nul).toString('utf8');
}

export function parseDbdRow(buf: Buffer, index: number, rowSize: number = DBD_ROW_SIZE): StudentRow {
  if (index < 0) throw new RangeError(`行号越界: ${index}`);
  const base = rowOffset(index, rowSize);
  if (base + rowSize > buf.length) throw new RangeError(`行 #${index} 越界（文件 ${buf.length} 字节）`);
  const dv = new DataView(buf.buffer, buf.byteOffset + base, rowSize);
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
    offset: base,
  };
}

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

/* ------------------------------- .dbi ------------------------------- */

export interface DbiHeader {
  dbSize: bigint;
  dbMtime: bigint;
  count: bigint;
}

export function parseDbiHeader(buf: Buffer): DbiHeader {
  if (buf.length < DBI_HEADER_SIZE) throw new Error(`文件过短（${buf.length} 字节），不是 .dbi`);
  if (detectKind(buf) !== 'dbi') throw new Error('魔数不匹配，不是 .dbi 索引文件');
  const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  return {
    dbSize: dv.getBigInt64(8, true),
    dbMtime: dv.getBigInt64(16, true),
    count: dv.getBigUint64(24, true),
  };
}

export interface DbiEntry {
  id: bigint;
  offset: bigint;
}

export function parseDbiEntry(buf: Buffer, index: number): DbiEntry {
  if (index < 0) throw new RangeError(`条目号越界: ${index}`);
  const base = DBI_HEADER_SIZE + index * DBI_ENTRY_SIZE;
  if (base + DBI_ENTRY_SIZE > buf.length) throw new RangeError(`条目 #${index} 越界（文件 ${buf.length} 字节）`);
  const dv = new DataView(buf.buffer, buf.byteOffset + base, DBI_ENTRY_SIZE);
  return { id: dv.getBigInt64(0, true), offset: dv.getBigInt64(8, true) };
}

/* -------------------------------- hex ------------------------------- */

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
