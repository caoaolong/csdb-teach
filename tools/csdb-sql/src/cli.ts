#!/usr/bin/env node
import { Command } from 'commander';
import { spawn, exec } from 'node:child_process';
import { createServer } from 'node:http';
import type { IncomingMessage, ServerResponse } from 'node:http';
import { readFile } from 'node:fs/promises';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { existsSync } from 'node:fs';

const program = new Command();
const here = dirname(fileURLToPath(import.meta.url));
function defaultCsdbm(): string {
  const base = join(here, '..', '..', '..', 'build', 'csdbm');
  return existsSync(base) ? base : base + '.exe';
}

const MIME: Record<string, string> = {
  '.html': 'text/html',
  '.js': 'text/javascript',
  '.css': 'text/css',
  '.woff2': 'font/woff2',
  '.woff': 'font/woff',
};

/* 静态文件：/ -> index.html，其余按路径取，扩展名定 MIME */
async function serveStatic(req: IncomingMessage, res: ServerResponse): Promise<void> {
  try {
    const url = (req.url ?? '/').split('?')[0];
    const rel = url === '/' ? 'index.html' : url.replace(/^\/+/, '');
    if (rel.includes('..')) throw new Error('bad path');
    const data = await readFile(join(here, rel));
    const ext = rel.slice(rel.lastIndexOf('.'));
    res.writeHead(200, { 'Content-Type': MIME[ext] ?? 'application/octet-stream' });
    res.end(data);
  } catch {
    res.writeHead(404);
    res.end('not found');
  }
}

program
  .name('csdb-sql')
  .description('SQL 网页客户端：左编辑器右结果，连接 csdb 后端服务')
  .version('0.1.0');

program
  .command('serve <dbd>')
  .description('启动后端 + 静态页（浏览器打开 http://127.0.0.1:<web>）')
  .option('-p, --port <n>', '后端 --serve 端口', '18080')
  .option('-w, --web <n>', '网页端口', '18081')
  .option('--csdbm <path>', 'csdbm 可执行文件路径', defaultCsdbm())
  .action(async (dbd: string, opts: { port: string; web: string; csdbm: string }) => {
    const backend = spawn(opts.csdbm, [dbd, '--serve', opts.port], { stdio: 'inherit' });
    backend.on('exit', (c) => {
      console.error(`后端退出（code=${c}），网页服务同步关闭`);
      process.exit(c ?? 1);
    });
    const server = createServer(serveStatic);
    server.listen(Number(opts.web), '127.0.0.1', () => {
      const url = `http://127.0.0.1:${opts.web}/`;
      console.log(`网页: ${url}（后端默认指向同页面的输入框，可改）`);
      const open =
        process.platform === 'win32' ? 'start' : process.platform === 'darwin' ? 'open' : 'xdg-open';
      exec(`${open} ${url}`);
    });
    const stop = () => {
      backend.kill();
      server.close();
      process.exit(0);
    };
    process.on('SIGINT', stop);
    process.on('SIGTERM', stop);
  });

program
  .command('open')
  .description('只打开网页（后端需已手动启动）')
  .option('-w, --web <n>', '网页端口', '18081')
  .action((opts: { web: string }) => {
    const server = createServer(serveStatic);
    server.listen(Number(opts.web), '127.0.0.1', () => {
      console.log(`网页: http://127.0.0.1:${opts.web}/`);
    });
  });

program.parse(process.argv);
