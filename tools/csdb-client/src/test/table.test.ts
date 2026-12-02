import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import { formatAsciiTable } from '../table.js';
import { parseCsvLine } from '../csv.js';

describe('parseCsvLine', () => {
  it('拆简单字段', () => {
    assert.deepEqual(parseCsvLine('1,a,b'), ['1', 'a', 'b']);
  });
  it('处理引号与逗号', () => {
    assert.deepEqual(parseCsvLine('1,"a,b",c'), ['1', 'a,b', 'c']);
  });
  it('处理双引号转义', () => {
    assert.deepEqual(parseCsvLine('"a""b",x'), ['a"b', 'x']);
  });
});

describe('formatAsciiTable', () => {
  it('画对齐表', () => {
    const out = formatAsciiTable(['id', 'name'], [['1', 'Ann'], ['2', 'Bob']]);
    const lines = out.split('\n');
    assert.equal(lines[0], '+----+------+');
    assert.equal(lines[1], '| id | name |');
    assert.match(lines[3]!, /^\| 1\s+\| Ann\s+\|$/);
    assert.equal(lines.at(-1), '+----+------+');
  });
});
