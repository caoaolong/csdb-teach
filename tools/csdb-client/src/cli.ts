#!/usr/bin/env node
import { Command } from 'commander';
import { CsdbHttpClient } from './client.js';
import { runRepl, runSqlBatch } from './repl.js';

const program = new Command();

program
  .name('csdb-client')
  .description('终端 SQL 客户端（类 mysql），连接已启动的 csdb --serve')
  .version('0.1.0')
  .helpOption('--help', '显示帮助')
  .option('-h, --host <host>', '后端主机', '127.0.0.1')
  .option('-P, --port <n>', '后端端口', '18080')
  .option('-e, --execute <sql>', '执行 SQL 后退出（可多条，以 ; 分隔）')
  .action(async (opts: { host: string; port: string; execute?: string }) => {
    const port = Number(opts.port);
    if (!Number.isInteger(port) || port <= 0 || port > 65535) {
      console.error(`错误: 非法端口 ${opts.port}`);
      process.exit(1);
    }

    const client = CsdbHttpClient.fromHostPort(opts.host, port);
    try {
      const ok = await client.health();
      if (!ok) {
        console.error(
          `错误: 后端异常（${client.base}/health）。请先启动: csdbm <库.csdb> --serve ${port}`,
        );
        process.exit(1);
      }
    } catch (e) {
      console.error(
        `错误: 连接失败 ${client.base}（${e instanceof Error ? e.message : String(e)}）\n` +
          `请先启动: csdbm <库.csdb> --serve ${port}`,
      );
      process.exit(1);
    }

    if (opts.execute !== undefined) {
      const ok = await runSqlBatch(client, opts.execute);
      process.exit(ok ? 0 : 1);
    }

    console.log(`Connected to csdb at ${opts.host}:${port}`);
    await runRepl(client);
  });

program.parse(process.argv);
