import assert from 'node:assert/strict';
import { Buffer } from 'node:buffer';
import { describe, it } from 'node:test';
import {
  DBD_ROW_SIZE,
  IDX_REC_CAP,
  META_OFF,
  META_SIZE,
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
  cstr,
  dataPageChain,
  dataPageRows,
  detectKind,
  escapeCell,
  freePageChain,
  freeSlotChain,
  hexDump,
  isTombstone,
  offsetToSlot,
  pageCount,
  pageStats,
  pageTypeName,
  parseIdxRecs,
  parseMeta,
  parsePageHeader,
  parseRowAt,
  rowToCsv,
  rowsPerPage,
  slotToOffset,
} from '../format.js';

/**
 * 构造最小的 v4 布局（7 页）：
 *   page 0  meta      库头（CSDBD004，catalog_page=1，1 张表）
 *   page 1  meta      表目录：students → 表块 page 2
 *   page 2  meta      表块：db_header_t(56B) + 表名；data_first=3、index_root=6、树高 2
 *   page 3  data      2 行：id=7 / id=9
 *   page 4  空闲
 *   page 5  leaf      2 条：id=7→(3,0)、id=9→(3,1)
 *   page 6  inner     1 条：key=7 → 子页 5（根）
 */
function makeDb(): Buffer {
  const buf = Buffer.alloc(PAGE_SIZE * 7);
  const dv = (off: number, len: number) => new DataView(buf.buffer, buf.byteOffset + off, len);

  // page 0：页头（40B：32B 基础 + 8B page_lsn）+ 库头
  let d = dv(0, PAGE_HEADER_SIZE);
  d.setUint32(0, 0, true);
  d.setUint16(4, PT_META, true);
  d.setUint16(8, 0, true);
  d.setUint16(10, PAGE_BODY_OFF, true);
  buf.write('CSDBD004', META_OFF, 'ascii');
  d = dv(META_OFF, 40);
  d.setUint32(8, 4, true); // version
  d.setUint32(12, DBD_ROW_SIZE, true);
  d.setUint32(16, 1, true); // table_count
  d.setUint32(20, 1, true); // catalog_page
  d.setBigUint64(24, 0n, true);

  // page 1：表目录（1 槽，40B）
  d = dv(PAGE_SIZE, PAGE_HEADER_SIZE);
  d.setUint32(0, 1, true);
  d.setUint16(4, PT_META, true);
  d.setUint16(8, 1, true);
  d.setUint16(10, PAGE_BODY_OFF, true);
  buf.write('students', PAGE_SIZE + PAGE_BODY_OFF, 'ascii');
  d = dv(PAGE_SIZE + PAGE_BODY_OFF + 32, 8);
  d.setUint32(0, 2, true); // meta_page

  // page 2：表块（db_header_t 56B + 表名 32B）
  d = dv(PAGE_SIZE * 2, PAGE_HEADER_SIZE);
  d.setUint32(0, 2, true);
  d.setUint16(4, PT_META, true);
  d.setUint16(8, 0, true);
  d.setUint16(10, PAGE_BODY_OFF, true);
  const tbl = PAGE_SIZE * 2 + PAGE_BODY_OFF;
  buf.write('CSDBTBL1', tbl, 'ascii');
  d = dv(tbl, 56);
  d.setUint32(8, 1, true); // 表块版本
  d.setUint32(12, DBD_ROW_SIZE, true);
  d.setBigUint64(16, 2n, true); // row_count
  d.setUint32(24, 3, true); // data_first
  d.setUint32(28, 3, true); // data_last
  d.setUint32(32, 6, true); // index_root
  d.setUint32(36, 2, true); // index_height
  d.setBigUint64(40, 0n, true);
  d.setUint32(48, 0, true);
  d.setUint32(52, 2, true); // meta_page
  buf.write('students', tbl + 56, 'ascii');

  // page 3：数据页，2 行
  d = dv(PAGE_SIZE * 3, PAGE_HEADER_SIZE);
  d.setUint32(0, 3, true);
  d.setUint16(4, PT_DATA, true);
  d.setUint16(8, 2, true);
  d.setUint16(10, PAGE_BODY_OFF, true);
  const b0 = slotToOffset(3, 0);
  const b1 = slotToOffset(3, 1);
  const d0 = dv(b0, DBD_ROW_SIZE);
  d0.setBigInt64(0, 7n, true);
  buf.write('20240001', b0 + 8, 'ascii');
  buf.write('alice', b0 + 24, 'ascii');
  buf.write('女', b0 + 88, 'utf8');
  d0.setInt32(96, 20, true);
  buf.write('CS', b0 + 100, 'ascii');
  d0.setInt32(180, 90, true);
  const d1 = dv(b1, DBD_ROW_SIZE);
  d1.setBigInt64(0, 9n, true);
  buf.write('S002', b1 + 8, 'ascii');
  buf.write('doe, john', b1 + 24, 'ascii');
  d1.setInt32(96, 21, true);
  d1.setInt32(180, 80, true);

  // page 5：索引叶页
  d = dv(PAGE_SIZE * 5, PAGE_HEADER_SIZE);
  d.setUint32(0, 5, true);
  d.setUint16(4, PT_IDX_LEAF, true);
  d.setUint16(8, 2, true);
  d.setUint16(10, PAGE_BODY_OFF, true);
  const leaf = dv(PAGE_SIZE * 5 + PAGE_BODY_OFF, 2 * 16);
  leaf.setBigInt64(0, 7n, true);
  leaf.setUint32(8, 3, true);
  leaf.setUint16(12, 0, true);
  leaf.setBigInt64(16, 9n, true);
  leaf.setUint32(24, 3, true);
  leaf.setUint16(28, 1, true);

  // page 6：索引内部页（根）
  d = dv(PAGE_SIZE * 6, PAGE_HEADER_SIZE);
  d.setUint32(0, 6, true);
  d.setUint16(4, PT_IDX_INNER, true);
  d.setUint16(6, 1, true);
  d.setUint16(8, 1, true);
  d.setUint16(10, PAGE_BODY_OFF, true);
  const inner = dv(PAGE_SIZE * 6 + PAGE_BODY_OFF, 16);
  inner.setBigInt64(0, 7n, true);
  inner.setUint32(8, 5, true);
  return buf;
}

describe('detectKind', () => {
  it('识别 csdb / 未知', () => {
    assert.equal(detectKind(makeDb()), 'csdb');
    assert.equal(detectKind(Buffer.alloc(32)), 'unknown');
    const junk = Buffer.alloc(64);
    junk.write('CSDBD001', 0, 'ascii');
    assert.equal(detectKind(junk), 'unknown');
  });
});

describe('页头', () => {
  it('解析 page 0 / page 1', () => {
    const buf = makeDb();
    const h0 = parsePageHeader(buf, 0);
    assert.equal(h0.pageType, PT_META);
    assert.equal(h0.freeOff, 40);
    const h1 = parsePageHeader(buf, 3);
    assert.equal(h1.pageType, PT_DATA);
    assert.equal(h1.nSlots, 2);
    assert.equal(pageTypeName(h1.pageType), 'data');
    assert.equal(pageCount(buf), 7);
  });

  it('页号不符时报错（页错位）', () => {
    const buf = makeDb();
    // 把 page 1 的 page_no 改成 9，模拟错位
    new DataView(buf.buffer, buf.byteOffset + PAGE_SIZE, 4).setUint32(0, 9, true);
    assert.throws(() => parsePageHeader(buf, 1), /页号校验失败/);
  });

  it('越界抛 RangeError', () => {
    assert.throws(() => parsePageHeader(makeDb(), 99), RangeError);
  });
});

describe('元数据', () => {
  it('字段解析正确（v4 库头 + 表目录 + 表块）', () => {
    const m = parseMeta(makeDb());
    assert.equal(m.magic, 'CSDBTBL1');
    assert.equal(m.tableName, 'students');
    assert.equal(m.tableCount, 1);
    assert.equal(m.catalogPage, 1);
    assert.equal(m.rowSize, 280);
    assert.equal(m.rowCount, 2n);
    assert.equal(m.dataFirst, 3);
    assert.equal(m.dataLast, 3);
    assert.equal(m.indexRoot, 6);
    assert.equal(m.indexHeight, 2);
    assert.equal(m.freeSlotHead, 0n);
  });

  it('魔数不符时给出提示', () => {
    const bad = Buffer.alloc(PAGE_SIZE);
    bad.write('CSDBD002', META_OFF, 'ascii');
    assert.throws(() => parseMeta(bad), /魔数不匹配/);
  });
});

describe('行寻址', () => {
  it('每页 14 个槽位', () => {
    assert.equal(rowsPerPage(280), 14);
    assert.equal(rowsPerPage(1024), 3);
  });

  it('(页, 槽) 与偏移互转', () => {
    assert.equal(slotToOffset(1, 0), PAGE_SIZE + 40);
    assert.equal(slotToOffset(1, 1), PAGE_SIZE + 40 + 280);
    assert.deepEqual(offsetToSlot(slotToOffset(3, 2)), { page: 3, slot: 2 });
    assert.equal(offsetToSlot(PAGE_SIZE), null); // 落在页头里
    assert.equal(offsetToSlot(PAGE_SIZE + 33), null); // 非槽位对齐
  });

  it('行内容解析（含中文 / 逗号 / 零填充）', () => {
    const buf = makeDb();
    const r0 = parseRowAt(buf, 3, 0);
    assert.equal(r0.id, 7n);
    assert.equal(r0.studentNo, '20240001');
    assert.equal(r0.name, 'alice');
    assert.equal(r0.gender, '女');
    assert.equal(r0.age, 20);
    assert.equal(r0.score, 90);
    assert.equal(r0.page, 3);
    assert.equal(r0.slot, 0);
    const r1 = parseRowAt(buf, 3, 1);
    assert.equal(r1.name, 'doe, john');
  });

  it('槽位越界抛 RangeError', () => {
    assert.throws(() => parseRowAt(makeDb(), 3, 14), RangeError);
  });

  it('数据页链与全局行序', () => {
    const buf = makeDb();
    const meta = parseMeta(buf);
    const chain = dataPageChain(buf, meta);
    assert.equal(chain.length, 1);
    assert.equal(chain[0]!.used, 2);
    assert.equal(dataPageRows(buf, 3).length, 2);
    const idx = buildRowIndex(buf, meta);
    assert.equal(idx.length, 2);
    assert.equal(idx.pages[1], 3);
    assert.equal(idx.slots[1], 1);
    assert.equal(idx.pageStart.get(3), 0);
  });
});

describe('B+ 树索引', () => {
  it('叶页 / 内部页条目', () => {
    const buf = makeDb();
    const leaf = parseIdxRecs(buf, 5);
    assert.equal(leaf.length, 2);
    assert.equal(leaf[0]!.key, 7n);
    assert.deepEqual({ page: leaf[1]!.page, slot: leaf[1]!.slot }, { page: 3, slot: 1 });
    const inner = parseIdxRecs(buf, 6);
    assert.equal(inner[0]!.page, 5);
  });

  it('逐层展开', () => {
    const buf = makeDb();
    const s = btreeSurvey(buf, parseMeta(buf));
    assert.equal(s.height, 2);
    assert.equal(s.root, 6);
    assert.deepEqual(s.leaves, [5]);
    assert.equal(s.innerCount, 1);
    assert.equal(s.total, 2);
    assert.equal(IDX_REC_CAP, 253); // 4056 / 16
  });

  it('命中与未命中', () => {
    const buf = makeDb();
    const meta = parseMeta(buf);
    const hit = btreeLookup(buf, meta, 9n);
    assert.equal(hit.found, true);
    assert.deepEqual(hit.loc, { page: 3, slot: 1 });
    assert.equal(hit.steps.length, 2);

    const miss = btreeLookup(buf, meta, 8n);
    assert.equal(miss.found, false);
    assert.equal(miss.loc, null);
    assert.equal(miss.leafCandidate?.key, 7n); // 落在 7 与 9 之间

    const below = btreeLookup(buf, meta, 1n);
    assert.equal(below.found, false);
    assert.equal(below.leafCandidate, null); // 小于最小 key
  });
});

describe('空闲链 / 统计', () => {
  it('空链', () => {
    const buf = makeDb();
    const meta = parseMeta(buf);
    assert.deepEqual(freeSlotChain(buf, meta), []);
    assert.deepEqual(freePageChain(buf, meta), []);
  });

  it('页统计', () => {
    const st = pageStats(makeDb());
    assert.equal(st.total, 7);
    assert.equal(st.byType[PT_META], 3); // 库头 + 目录 + 表块
    assert.equal(st.byType[PT_DATA], 1);
    assert.equal(st.byType[PT_IDX_LEAF], 1);
    assert.equal(st.byType[PT_IDX_INNER], 1);
    // page 4 是空白页：页头全 0，记为异常
    assert.ok(st.corrupt.includes(4));
  });
});

describe('输出工具', () => {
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
  it('rowToCsv 会转义逗号', () => {
    assert.match(rowToCsv(parseRowAt(makeDb(), 3, 1)), /"doe, john"/);
  });
  it('hexDump 产出 hex 行', () => {
    const lines = hexDump(Buffer.from([0x00, 0x41]));
    assert.ok(lines.length >= 1);
    assert.match(lines[0]!, /^00000000/);
  });
});
