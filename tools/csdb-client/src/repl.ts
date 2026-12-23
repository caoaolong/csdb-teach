import * as readline from 'node:readline';
import { COLS } from './cols.js';
import { parseCsvLine } from './csv.js';
import type { CsdbHttpClient } from './client.js';
import { formatAsciiTable } from './table.js';

const EXIT_CMDS = new Set(['exit', 'quit', '\\q']);

export async function runRepl(client: CsdbHttpClient): Promise<void> {
  const rl = readline.createInterface({
    input: process.stdin,
    output: process.stdout,
    terminal: true,
  });

  let buf = '';
  let interrupted = false;

  const prompt = (): void => {
    rl.setPrompt(buf.length === 0 ? 'csdb> ' : '    -> ');
    rl.prompt();
  };

  rl.on('SIGINT', () => {
    if (buf.length > 0) {
      buf = '';
      interrupted = false;
      process.stdout.write('^\n');
      prompt();
      return;
    }
    if (!interrupted) {
      interrupted = true;
      process.stdout.write('\n(再按一次 Ctrl+C 退出，或输入 exit)\n');
      prompt();
      return;
    }
    process.stdout.write('\nBye\n');
    rl.close();
  });

  rl.on('close', () => {
    process.exit(0);
  });

  prompt();

  for await (const line of rl) {
    interrupted = false;
    const trimmed = line.trim();

    if (buf.length === 0) {
      const cmd = trimmed.replace(/;+\s*$/, '').toLowerCase();
      if (EXIT_CMDS.has(cmd)) {
        process.stdout.write('Bye\n');
        rl.close();
        return;
      }
      if (trimmed.length === 0) {
        prompt();
        continue;
      }
    }

    buf += (buf.length === 0 ? '' : '\n') + line;

    const statements = takeCompleteStatements(buf);
    buf = statements.rest;
    for (const sql of statements.done) {
      await runOne(client, sql);
    }
    prompt();
  }
}

/**
 * 非交互执行一段 SQL（供 -e）。
 * 以 ; 拆多条；末尾无分号的剩余部分也当作一条执行。
 * 任一条失败返回 false（仍会继续跑完后续语句）。
 */
export async function runSqlBatch(client: CsdbHttpClient, sqlText: string): Promise<boolean> {
  const { done, rest } = takeCompleteStatements(sqlText);
  const stmts = [...done];
  if (rest.trim().length > 0) {
    stmts.push(rest.trim());
  }
  if (stmts.length === 0) {
    process.stderr.write('错误: -e 的 SQL 为空\n');
    return false;
  }
  let allOk = true;
  for (const sql of stmts) {
    const ok = await runOne(client, sql);
    if (!ok) allOk = false;
  }
  return allOk;
}

/**
 * 从缓冲中拆出以 ; 结束的完整语句；未闭合部分留在 rest。
 * 引号/反引号/转义/注释内的 ; 不切分：
 *   - 单引号、双引号：支持 \ 转义与 '' / "" 双写
 *   - 反引号标识符：支持 `` 转义
 *   - -- 行注释（到行尾）、# 行注释、/* *\/ 块注释
 */
export function takeCompleteStatements(text: string): { done: string[]; rest: string } {
  const done: string[] = [];
  let start = 0;
  let i = 0;
  type State = 'normal' | 'single' | 'double' | 'backtick' | 'lineComment' | 'blockComment';
  let state: State = 'normal';
  while (i < text.length) {
    const c = text[i]!;
    const next = i + 1 < text.length ? text[i + 1] : undefined;
    switch (state) {
      case 'normal':
        if (c === "'") {
          state = 'single';
          i++;
        } else if (c === '"') {
          state = 'double';
          i++;
        } else if (c === '`') {
          state = 'backtick';
          i++;
        } else if (c === '-' && next === '-') {
          state = 'lineComment';
          i += 2;
        } else if (c === '#') {
          state = 'lineComment';
          i++;
        } else if (c === '/' && next === '*') {
          state = 'blockComment';
          i += 2;
        } else if (c === ';') {
          const stmt = text.slice(start, i).trim();
          if (stmt.length > 0) done.push(stmt);
          start = i + 1;
          i++;
        } else {
          i++;
        }
        break;
      case 'single':
        if (c === '\\') {
          i += 2;
        } else if (c === "'" && next === "'") {
          i += 2;
        } else if (c === "'") {
          state = 'normal';
          i++;
        } else {
          i++;
        }
        break;
      case 'double':
        if (c === '\\') {
          i += 2;
        } else if (c === '"' && next === '"') {
          i += 2;
        } else if (c === '"') {
          state = 'normal';
          i++;
        } else {
          i++;
        }
        break;
      case 'backtick':
        if (c === '`' && next === '`') {
          i += 2;
        } else if (c === '`') {
          state = 'normal';
          i++;
        } else {
          i++;
        }
        break;
      case 'lineComment':
        if (c === '\n') state = 'normal';
        i++;
        break;
      case 'blockComment':
        if (c === '*' && next === '/') {
          state = 'normal';
          i += 2;
        } else {
          i++;
        }
        break;
    }
  }
  const rest = text.slice(start);
  return { done, rest: rest.trim().length > 0 ? rest : '' };
}

/** @returns 是否成功（ok=1） */
async function runOne(client: CsdbHttpClient, sql: string): Promise<boolean> {
  const t0 = performance.now();
  try {
    const j = await client.execSql(sql);
    const sec = ((performance.now() - t0) / 1000).toFixed(3);
    if (j.ok !== 1) {
      process.stdout.write(`ERROR: ${j.error ?? '未知错误'}\n`);
      return false;
    }
    const rows = Array.isArray(j.rows) ? j.rows : [];
    if (rows.length > 0) {
      const headers =
        Array.isArray(j.columns) && j.columns.length > 0 ? j.columns.map(String) : [...COLS];
      const parsed = rows.map((line) => parseCsvLine(String(line)));
      process.stdout.write(formatAsciiTable(headers, parsed) + '\n');
      const n = j.count ?? rows.length;
      process.stdout.write(`${n} rows in set (${sec} sec)\n`);
    } else {
      if (j.extra) process.stdout.write(`${j.extra}\n`);
      const n = j.count ?? 0;
      process.stdout.write(`Query OK, ${n} rows affected (${sec} sec)\n`);
    }
    if (j.extra && rows.length > 0) {
      process.stdout.write(`${j.extra}\n`);
    }
    return true;
  } catch (e) {
    process.stdout.write(
      `ERROR: request failed: ${e instanceof Error ? e.message : String(e)}\n`,
    );
    return false;
  }
}
