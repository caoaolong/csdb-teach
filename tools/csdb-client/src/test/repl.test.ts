import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import { takeCompleteStatements } from '../repl.js';

describe('takeCompleteStatements', () => {
  it('按引号外的分号拆分多条语句', () => {
    const r = takeCompleteStatements('SELECT 1; SELECT 2;');
    assert.deepEqual(r.done, ['SELECT 1', 'SELECT 2']);
    assert.equal(r.rest, '');
  });

  it('单引号字符串内的分号不切分', () => {
    const r = takeCompleteStatements("SELECT 'a;b' FROM t; SELECT 2");
    assert.deepEqual(r.done, ["SELECT 'a;b' FROM t"]);
    assert.equal(r.rest, ' SELECT 2');
  });

  it('处理单引号内转义与双写', () => {
    const r = takeCompleteStatements("SELECT 'it''s;ok', 'a\\';b'; SELECT 3;");
    assert.equal(r.done.length, 2);
    assert.equal(r.done[0], "SELECT 'it''s;ok', 'a\\';b'");
    assert.equal(r.done[1], 'SELECT 3');
  });

  it('双引号字符串内的分号不切分', () => {
    const r = takeCompleteStatements('SELECT "a;b", "c\\";d";');
    assert.deepEqual(r.done, ['SELECT "a;b", "c\\";d"']);
  });

  it('反引号标识符内的分号不切分', () => {
    const r = takeCompleteStatements('SELECT `a;b` FROM `t``;x`;');
    assert.deepEqual(r.done, ['SELECT `a;b` FROM `t``;x`']);
  });

  it('-- 行注释内的分号不切分', () => {
    const r = takeCompleteStatements('-- 注释;不是语句\nSELECT 1; SELECT 2;');
    assert.equal(r.done.length, 2);
    assert.match(r.done[0]!, /SELECT 1$/);
    assert.equal(r.done[1], 'SELECT 2');
  });

  it('块注释内的分号不切分', () => {
    const r = takeCompleteStatements('SELECT /* a;b */ 1; SELECT 2;');
    assert.deepEqual(r.done, ['SELECT /* a;b */ 1', 'SELECT 2']);
  });

  it('未闭合字符串留在 rest 中继续累积', () => {
    const r = takeCompleteStatements("SELECT 'a;b");
    assert.deepEqual(r.done, []);
    assert.equal(r.rest, "SELECT 'a;b");
    const r2 = takeCompleteStatements("SELECT 'a;b'; SELECT 2;");
    assert.deepEqual(r2.done, ["SELECT 'a;b'", 'SELECT 2']);
  });

  it('模板代码里大量分号不会被误切（模拟 pig 模板）', () => {
    const tpl = "INSERT INTO t VALUES ('<div style=\"a:1\">`x`</div>; body{color:red;} it''s; -- not comment');";
    const r = takeCompleteStatements(tpl);
    assert.deepEqual(r.done, [tpl.slice(0, -1)]);
  });
});