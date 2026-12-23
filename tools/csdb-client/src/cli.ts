#!/usr/bin/env node
import { Command } from 'commander';
import { exec } from 'node:child_process';
import { createServer } from 'node:http';
import type { IncomingMessage, ServerResponse } from 'node:http';
import { readFile } from 'node:fs/promises';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { CsdbHttpClient } from './client.js';
import { runRepl, runSqlBatch } from './repl.js';

const here = dirname(fileURLToPath(import.meta.url));
const webRoot = join(here, 'web');

const MIME: Record<string, string> = {
  '.html': 'text/html',
  '.js': 'text/javascript',
  '.css': 'text/css',
  '.ttf': 'font/ttf',
  '.woff': 'font/woff',
  '.woff2': 'font/woff2',
};

/* 静态页：/ -> index.html，其余按路径取（防 ../ 穿越） */
async function serveWeb(req: IncomingMessage, res: ServerResponse): Promise<void> {
  try {
    const url = new URL(req.url ?? '/', 'http://127.0.0.1');
    const rel = url.pathname === '/' ? 'index.html' : url.pathname.replace(/^\/+/, '');
    if (rel.includes('..')) throw new Error('bad path');
    const data = await readFile(join(webRoot, rel));
    const ext = rel.slice(rel.lastIndexOf('.'));
    res.writeHead(200, { 'Content-Type': MIME[ext] ?? 'application/octet-stream' });
    res.end(data);
  } catch {
    res.writeHead(404);
    res.end('not found');
  }
}

/* 起网页服务并（可选）开浏览器；阻塞到信号退出 */
async function runGraphqlWeb(opts: {
  host: string;
  port: number;
  web: number;
  open: boolean;
}): Promise<void> {
  const endpoint = `http://${opts.host}:${opts.port}/graphql`;
  const url = `http://127.0.0.1:${opts.web}/?endpoint=${encodeURIComponent(endpoint)}`;
  const server = createServer(serveWeb);
  await new Promise<void>((resolve, reject) => {
    server.once('error', reject);
    server.listen(opts.web, '127.0.0.1', () => resolve());
  });
  console.log(`GraphQL 网页: ${url}`);
  if (opts.open) {
    const openCmd =
      process.platform === 'win32' ? 'start' : process.platform === 'darwin' ? 'open' : 'xdg-open';
    exec(`${openCmd} ${url}`);
  }
  await new Promise<void>((resolve) => {
    const stop = () => {
      server.close();
      resolve();
    };
    process.once('SIGINT', stop);
    process.once('SIGTERM', stop);
  });
  process.exit(0);
}

const program = new Command();

program
  .name('csdb-client')
  .description('终端客户端（SQL REPL / GraphQL 网页），连接已启动的 csdb --serve')
  .version('0.1.0')
  .helpOption('--help', '显示帮助')
  .option('-h, --host <host>', '后端主机', '127.0.0.1')
  .option('-P, --port <n>', '后端端口', '18080')
  .option('-m, --mode <mode>', '启动模式: sql（终端 REPL）| graphql（GraphiQL 网页）', 'sql')
  .option('-w, --web <n>', 'GraphQL 网页端口', '18083')
  .option('--no-open', 'GraphQL 模式不打开浏览器')
  .option('-e, --execute <sql>', 'SQL 模式执行后退出（可多条，以 ; 分隔）')
  .option('-f, --file <path>', 'SQL 模式执行文件中的全部语句后退出（按 ; 拆分）')
  .action(
    async (opts: {
      host: string;
      port: string;
      mode: string;
      web: string;
      open: boolean;
      execute?: string;
      file?: string;
    }) => {
      const mode = opts.mode;
      if (mode !== 'sql' && mode !== 'graphql') {
        console.error(`错误: 非法模式 ${mode}（sql | graphql）`);
        process.exit(1);
      }
      const port = Number(opts.port);
      if (!Number.isInteger(port) || port <= 0 || port > 65535) {
        console.error(`错误: 非法端口 ${opts.port}`);
        process.exit(1);
      }
      const webPort = Number(opts.web);
      if (!Number.isInteger(webPort) || webPort <= 0 || webPort > 65535) {
        console.error(`错误: 非法网页端口 ${opts.web}`);
        process.exit(1);
      }

    const client = CsdbHttpClient.fromHostPort(opts.host, port);
    try {
      const ok = await client.health();
      if (!ok) {
        console.error(
          `错误: 后端异常（${client.base}/health）。请先启动: csdbm <工作目录> --serve ${port} [--db <初始库名>]`,
        );
        process.exit(1);
      }
    } catch (e) {
      console.error(
        `错误: 连接失败 ${client.base}（${e instanceof Error ? e.message : String(e)}）\n` +
          `请先启动: csdbm <工作目录> --serve ${port} [--db <初始库名>]`,
      );
      process.exit(1);
    }

    if (mode === 'graphql') {
      if (opts.execute !== undefined) {
        console.error('错误: --mode graphql 不支持 -e，请打开网页执行');
        process.exit(1);
      }
      await runGraphqlWeb({ host: opts.host, port, web: webPort, open: opts.open });
      return;
    }

    if (opts.execute !== undefined) {
      const ok = await runSqlBatch(client, opts.execute);
      process.exit(ok ? 0 : 1);
    }

    if (opts.file !== undefined) {
      let text: string;
      try {
        text = (await readFile(opts.file, 'utf8')).replace(/^\uFEFF/, '');
      } catch (e) {
        console.error(`错误: 无法读取 SQL 文件 ${opts.file}: ${e instanceof Error ? e.message : String(e)}`);
        process.exit(1);
      }
      const ok = await runSqlBatch(client, text);
      process.exit(ok ? 0 : 1);
    }

    console.log(`Connected to csdb (SQL) at ${opts.host}:${port}`);
    await runRepl(client);
    },
  );

program.parse(process.argv);
