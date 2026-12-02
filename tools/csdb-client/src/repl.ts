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

/** 从缓冲中拆出以 ; 结束的完整语句；未闭合部分留在 rest */
function takeCompleteStatements(text: string): { done: string[]; rest: string } {
  const done: string[] = [];
  let start = 0;
  for (let i = 0; i < text.length; i++) {
    if (text[i] === ';') {
      const stmt = text.slice(start, i).trim();
      if (stmt.length > 0) done.push(stmt);
      start = i + 1;
    }
  }
  const rest = text.slice(start);
  return { done, rest: rest.trim().length > 0 ? rest : '' };
}

async function runOne(client: CsdbHttpClient, sql: string): Promise<void> {
  const t0 = performance.now();
  try {
    const j = await client.execSql(sql);
    const sec = ((performance.now() - t0) / 1000).toFixed(3);
    if (j.ok !== 1) {
      process.stdout.write(`ERROR: ${j.error ?? '未知错误'}\n`);
      return;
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
  } catch (e) {
    process.stdout.write(
      `ERROR: request failed: ${e instanceof Error ? e.message : String(e)}\n`,
    );
  }
}
