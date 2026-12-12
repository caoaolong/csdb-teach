import assert from 'node:assert/strict';
import { Buffer } from 'node:buffer';
import { describe, it } from 'node:test';
import {
  DBD_ROW_SIZE,
  IDX_REC_CAP,
  META_OFF,
  META_SIZE,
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
 * 构造最小的 v3 布局（5 页）：
 *   page 0  meta     元数据（data_first=1、index_root=4、树高 2）
 *   page 1  data     2 行：id=7 / id=9
 *   page 2  空闲（未使用，页头全 0）
 *   page 3  leaf     2 条：id=7→(1,0)、id=9→(1,1)
 *   page 4  inner    1 条：key=7 → 子页 3（根）
 */
function makeDb(): Buffer {
  const buf = Buffer.alloc(PAGE_SIZE * 5);
  const dv = (off: number, len: number) => new DataView(buf.buffer, buf.byteOffset + off, len);

  // page 0：页头
  let d = dv(0, 32);
  d.setUint32(0, 0, true);
  d.setUint16(4, PT_META, true);
  d.setUint16(8, 0, true);
  d.setUint16(10, 32, true);
  // page 0：元数据
  buf.write('CSDBD003', META_OFF, 'ascii');
  d = dv(META_OFF, META_SIZE);
  d.setUint32(8, 3, true);
  d.setUint32(12, DBD_ROW_SIZE, true);
  d.setBigUint64(16, 2n, true);
  d.setUint32(24, 1, true); // data_first
  d.setUint32(28, 1, true); // data_last
  d.setUint32(32, 4, true); // index_root
  d.setUint32(36, 2, true); // index_height
  d.setBigUint64(40, 0n, true);
  d.setUint32(48, 0, true);

  // page 1：数据页，2 行
  d = dv(PAGE_SIZE, 32);
  d.setUint32(0, 1, true);
  d.setUint16(4, PT_DATA, true);
  d.setUint16(8, 2, true);
  d.setUint16(10, 32, true);
  const b0 = slotToOffset(1, 0);
  const b1 = slotToOffset(1, 1);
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

  // page 3：索引叶页
  d = dv(PAGE_SIZE * 3, 32);
  d.setUint32(0, 3, true);
  d.setUint16(4, PT_IDX_LEAF, true);
  d.setUint16(8, 2, true);
  d.setUint16(10, 32, true);
  const leaf = dv(PAGE_SIZE * 3 + 32, 2 * 16);
  leaf.setBigInt64(0, 7n, true);
  leaf.setUint32(8, 1, true);
  leaf.setUint16(12, 0, true);
  leaf.setBigInt64(16, 9n, true);
  leaf.setUint32(24, 1, true);
  leaf.setUint16(28, 1, true);

  // page 4：索引内部页（根）
  d = dv(PAGE_SIZE * 4, 32);
  d.setUint32(0, 4, true);
  d.setUint16(4, PT_IDX_INNER, true);
  d.setUint16(6, 1, true);
  d.setUint16(8, 1, true);
  d.setUint16(10, 32, true);
  const inner = dv(PAGE_SIZE * 4 + 32, 16);
  inner.setBigInt64(0, 7n, true);
  inner.setUint32(8, 3, true);
  return buf;
}

describe('detectKind', () => {
  it('区分 v3 / 旧格式 / 未知', () => {
    assert.equal(detectKind(makeDb()), 'v3');
    const v2 = Buffer.alloc(64);
    v2.write('CSDBD002', 0, 'ascii');
    assert.equal(detectKind(v2), 'legacy');
    const dbi = Buffer.alloc(64);
    dbi.write('CSDBIDX1', 0, 'ascii');
    assert.equal(detectKind(dbi), 'legacy');
    assert.equal(detectKind(Buffer.alloc(32)), 'unknown');
  });
});

describe('页头', () => {
  it('解析 page 0 / page 1', () => {
    const buf = makeDb();
    const h0 = parsePageHeader(buf, 0);
    assert.equal(h0.pageType, PT_META);
    assert.equal(h0.freeOff, 32);
    const h1 = parsePageHeader(buf, 1);
    assert.equal(h1.pageType, PT_DATA);
    assert.equal(h1.nSlots, 2);
    assert.equal(pageTypeName(h1.pageType), 'data');
    assert.equal(pageCount(buf), 5);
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
  it('字段解析正确', () => {
    const m = parseMeta(makeDb());
    assert.equal(m.magic, 'CSDBD003');
    assert.equal(m.version, 3);
    assert.equal(m.rowSize, 280);
    assert.equal(m.rowCount, 2n);
    assert.equal(m.dataFirst, 1);
    assert.equal(m.dataLast, 1);
    assert.equal(m.indexRoot, 4);
    assert.equal(m.indexHeight, 2);
    assert.equal(m.freeSlotHead, 0n);
  });

  it('旧格式给出可以看懂的提示', () => {
    const v2 = Buffer.alloc(PAGE_SIZE);
    v2.write('CSDBD002', 0, 'ascii');
    assert.throws(() => parseMeta(v2), /旧格式 CSDBD002/);
  });
});

describe('行寻址', () => {
  it('每页 14 个槽位', () => {
    assert.equal(rowsPerPage(280), 14);
    assert.equal(rowsPerPage(1024), 3);
  });

  it('(页, 槽) 与偏移互转', () => {
    assert.equal(slotToOffset(1, 0), PAGE_SIZE + 32);
    assert.equal(slotToOffset(1, 1), PAGE_SIZE + 32 + 280);
    assert.deepEqual(offsetToSlot(slotToOffset(3, 2)), { page: 3, slot: 2 });
    assert.equal(offsetToSlot(PAGE_SIZE), null); // 落在页头里
    assert.equal(offsetToSlot(PAGE_SIZE + 33), null); // 非槽位对齐
  });

  it('行内容解析（含中文 / 逗号 / 零填充）', () => {
    const buf = makeDb();
    const r0 = parseRowAt(buf, 1, 0);
    assert.equal(r0.id, 7n);
    assert.equal(r0.studentNo, '20240001');
    assert.equal(r0.name, 'alice');
    assert.equal(r0.gender, '女');
    assert.equal(r0.age, 20);
    assert.equal(r0.score, 90);
    assert.equal(r0.page, 1);
    assert.equal(r0.slot, 0);
    const r1 = parseRowAt(buf, 1, 1);
    assert.equal(r1.name, 'doe, john');
  });

  it('槽位越界抛 RangeError', () => {
    assert.throws(() => parseRowAt(makeDb(), 1, 14), RangeError);
  });

  it('数据页链与全局行序', () => {
    const buf = makeDb();
    const meta = parseMeta(buf);
    const chain = dataPageChain(buf, meta);
    assert.equal(chain.length, 1);
    assert.equal(chain[0]!.used, 2);
    assert.equal(dataPageRows(buf, 1).length, 2);
    const idx = buildRowIndex(buf, meta);
    assert.equal(idx.length, 2);
    assert.equal(idx.pages[1], 1);
    assert.equal(idx.slots[1], 1);
    assert.equal(idx.pageStart.get(1), 0);
  });
});

describe('B+ 树索引', () => {
  it('叶页 / 内部页条目', () => {
    const buf = makeDb();
    const leaf = parseIdxRecs(buf, 3);
    assert.equal(leaf.length, 2);
    assert.equal(leaf[0]!.key, 7n);
    assert.deepEqual({ page: leaf[1]!.page, slot: leaf[1]!.slot }, { page: 1, slot: 1 });
    const inner = parseIdxRecs(buf, 4);
    assert.equal(inner[0]!.page, 3);
  });

  it('逐层展开', () => {
    const s = btreeSurvey(makeDb(), parseMeta(makeDb()));
    assert.equal(s.height, 2);
    assert.equal(s.root, 4);
    assert.deepEqual(s.leaves, [3]);
    assert.equal(s.innerCount, 1);
    assert.equal(s.total, 2);
    assert.ok(IDX_REC_CAP >= 254);
  });

  it('命中与未命中', () => {
    const buf = makeDb();
    const meta = parseMeta(buf);
    const hit = btreeLookup(buf, meta, 9n);
    assert.equal(hit.found, true);
    assert.deepEqual(hit.loc, { page: 1, slot: 1 });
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
    assert.equal(st.total, 5);
    assert.equal(st.byType[PT_META], 1);
    assert.equal(st.byType[PT_DATA], 1);
    assert.equal(st.byType[PT_IDX_LEAF], 1);
    assert.equal(st.byType[PT_IDX_INNER], 1);
    // page 2 是空白页：页头全 0，page_no 恰好等于 2? 不是 → 记为异常
    assert.ok(st.corrupt.includes(2));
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
    assert.match(rowToCsv(parseRowAt(makeDb(), 1, 1)), /"doe, john"/);
  });
  it('hexDump 产出 hex 行', () => {
    const lines = hexDump(Buffer.from([0x00, 0x41]));
    assert.ok(lines.length >= 1);
    assert.match(lines[0]!, /^00000000/);
  });
});
