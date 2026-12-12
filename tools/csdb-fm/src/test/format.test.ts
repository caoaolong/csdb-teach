import assert from 'node:assert/strict';
import { Buffer } from 'node:buffer';
import { describe, it } from 'node:test';
import {
  DBD_ROW_SIZE,
  DBI_ENTRY_SIZE,
  DBI_HEADER_SIZE,
  PAGE_HEADER_SIZE,
  PAGE_SIZE,
  cstr,
  detectKind,
  escapeCell,
  freeChain,
  hexDump,
  isTombstone,
  parseDbdHeader,
  parseDbdRow,
  parsePageHeader,
  parseDbiEntry,
  parseDbiHeader,
  parseFreeNext,
  rowOffset,
  rowToCsv,
} from '../format.js';

function writePageHeader(buf: Buffer, pageNo: number, type: number, slotCount: number): void {
  const base = pageNo * PAGE_SIZE;
  const dv = new DataView(buf.buffer, buf.byteOffset + base, PAGE_HEADER_SIZE);
  buf.write('CSPG', base, 'ascii');
  dv.setUint16(4, type, true);
  dv.setUint32(8, pageNo, true);
  dv.setUint32(12, type === 1 ? 0 : 1, true);
  dv.setUint32(16, type === 3 ? 1 : 0, true);
  dv.setUint16(20, slotCount, true);
}

/** 构造 .csdb 测试块：页 0 头 + 页 1 上 2 行 */
function makeDbd(): Buffer {
  const buf = Buffer.alloc(PAGE_SIZE * 2);
  const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  writePageHeader(buf, 0, 1, 0);
  writePageHeader(buf, 1, 2, 2);
  buf.write('CSDB0001', PAGE_HEADER_SIZE, 'ascii');
  dv.setUint32(PAGE_HEADER_SIZE + 8, 1, true);
  dv.setUint32(PAGE_HEADER_SIZE + 12, DBD_ROW_SIZE, true);
  dv.setBigUint64(PAGE_HEADER_SIZE + 16, 2n, true);
  // 行 #0
  const b0 = rowOffset(0);
  dv.setBigInt64(b0, 7n, true);
  buf.write('20240001', b0 + 8, 'ascii');
  buf.write('alice', b0 + 24, 'ascii');
  buf.write('女', b0 + 88, 'utf8');
  dv.setInt32(b0 + 96, 20, true);
  buf.write('CS', b0 + 100, 'ascii');
  dv.setInt32(b0 + 180, 90, true);
  // 行 #1（含逗号的名字在二进制里原样存，不加引号）
  const b1 = rowOffset(1);
  dv.setBigInt64(b1, 9n, true);
  buf.write('S002', b1 + 8, 'ascii');
  buf.write('doe, john', b1 + 24, 'ascii');
  dv.setInt32(b1 + 96, 21, true);
  dv.setInt32(b1 + 180, 80, true);
  return buf;
}

function makeDbi(): Buffer {
  const buf = Buffer.alloc(DBI_HEADER_SIZE + 2 * DBI_ENTRY_SIZE);
  const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  buf.write('CSDBIDX1', 0, 'ascii');
  dv.setBigInt64(8, 100n, true);
  dv.setBigInt64(16, 1700000000n, true);
  dv.setBigUint64(24, 2n, true);
  dv.setBigInt64(32, 7n, true);
  dv.setBigInt64(40, 19n, true);
  dv.setBigInt64(48, 9n, true);
  dv.setBigInt64(56, 44n, true);
  return buf;
}

describe('detectKind', () => {
  it('按魔数区分 dbd / dbi / unknown', () => {
    assert.equal(detectKind(makeDbd()), 'dbd');
    assert.equal(detectKind(makeDbi()), 'dbi');
    assert.equal(detectKind(Buffer.alloc(32)), 'unknown');
    assert.equal(detectKind(Buffer.alloc(3)), 'unknown');
  });
});

describe('csdb', () => {
  it('文件头解析正确', () => {
    const h = parseDbdHeader(makeDbd());
    assert.equal(h.version, 1);
    assert.equal(h.rowSize, 280);
    assert.equal(h.rowCount, 2n);
    assert.equal(h.freeHead, 0n);
    assert.equal(h.indexCount, 0n);
    assert.equal(h.indexFirstPage, 0);
  });

  it('行解析正确（含中文与零填充）', () => {
    const r0 = parseDbdRow(makeDbd(), 0);
    assert.equal(r0.id, 7n);
    assert.equal(r0.studentNo, '20240001');
    assert.equal(r0.name, 'alice');
    assert.equal(r0.gender, '女');
    assert.equal(r0.age, 20);
    assert.equal(r0.score, 90);
    assert.equal(r0.offset, PAGE_SIZE + PAGE_HEADER_SIZE);
    const buf = makeDbd();
    const r1 = parseDbdRow(buf, 1);
    assert.equal(r1.name, 'doe, john');
    assert.equal(r1.offset, PAGE_SIZE + PAGE_HEADER_SIZE + DBD_ROW_SIZE);
  });

  it('页头解析正确', () => {
    const p0 = parsePageHeader(makeDbd(), 0);
    assert.equal(p0.type, 1);
    assert.equal(p0.pageNo, 0);
    const p1 = parsePageHeader(makeDbd(), 1);
    assert.equal(p1.type, 2);
    assert.equal(p1.tableId, 1);
    assert.equal(p1.slotCount, 2);
  });

  it('越界行抛 RangeError', () => {
    assert.throws(() => parseDbdRow(makeDbd(), 100), RangeError);
  });
});

describe('cstr / escape / tombstone', () => {
  it('cstr 读到 NUL', () => {
    const b = Buffer.alloc(8);
    b.write('ab', 0);
    assert.equal(cstr(b, 0, 8), 'ab');
  });
  it('escapeCell RFC4180', () => {
    assert.equal(escapeCell('a,b'), '"a,b"');
  });
  it('isTombstone', () => {
    assert.equal(isTombstone(0n), true);
    assert.equal(isTombstone(-1n), true);
    assert.equal(isTombstone(1n), false);
  });
  it('rowToCsv', () => {
    const r = parseDbdRow(makeDbd(), 1);
    assert.match(rowToCsv(r), /doe, john/);
  });
});

describe('dbi', () => {
  it('头与条目', () => {
    const h = parseDbiHeader(makeDbi());
    assert.equal(h.count, 2n);
    const e0 = parseDbiEntry(makeDbi(), 0);
    assert.equal(e0.id, 7n);
    assert.equal(e0.offset, 19n);
  });
});

describe('hexDump', () => {
  it('产出 hex 行', () => {
    const lines = hexDump(Buffer.from([0x00, 0x41]));
    assert.ok(lines.length >= 1);
  });
});

describe('freeChain', () => {
  it('空链', () => {
    assert.deepEqual(freeChain(makeDbd()), []);
  });
  it('可读链指针', () => {
    const buf = makeDbd();
    const next = parseFreeNext(buf, rowOffset(0));
    assert.equal(typeof next, 'bigint');
  });
});
