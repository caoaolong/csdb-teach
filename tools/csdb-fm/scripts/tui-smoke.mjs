import React from 'react';
import { Readable, Writable } from 'node:stream';
import { render } from 'ink';
import App from '../dist/app.js';
import { loadFile } from '../dist/format.js';

const FILE = process.argv[2] ?? '../../build/students3.dbd';
const loaded = loadFile(FILE);

class FakeStdin extends Readable {
  constructor() {
    super({ read() {} });
    this.isTTY = true;
    this.isRaw = false;
  }
  setRawMode(v) {
    this.isRaw = v;
    return this;
  }
  ref() {}
  unref() {}
}

let out = '';
const stdout = new Writable({
  write(chunk, _enc, cb) {
    out += chunk.toString();
    cb();
  },
});
stdout.isTTY = true;
stdout.columns = 120;
stdout.rows = 45;

const stdin = new FakeStdin();
const stderr = new Writable({ write(c, e, cb) { cb(); } });

const inst = render(React.createElement(App, { file: { path: FILE, buf: loaded.buf } }), {
  stdout,
  stdin,
  stderr,
  debug: true,
  exitOnCtrlC: false,
  patchConsole: false,
});

const wait = (ms) => new Promise((r) => setTimeout(r, ms));

await wait(300);
console.log('=== 初始（元数据视图） ===');
console.log(out.split('\n').filter((l) => l.trim()).slice(0, 14).join('\n'));

const steps = [
  ['2', '页视图'],
  ['3', '记录视图'],
  ['4', '详情视图'],
  ['5', '索引视图'],
  ['6', '布局视图'],
];

for (const [key, label] of steps) {
  out = '';
  stdin.push(key);
  await wait(250);
  const lines = out.split('\n').filter((l) => l.trim());
  console.log(`\n=== ${label}（按键 ${key}） ===`);
  console.log(lines.slice(0, 16).join('\n'));
}

// 页视图导航：2 → j j → 回车（跳到该页首行）
out = '';
stdin.push('2');
await wait(120);
stdin.push('j');
await wait(120);
stdin.push('j');
await wait(120);
console.log('\n=== 页视图按两次 j ===');
console.log(out.split('\n').filter((l) => l.trim()).slice(-8, -5).join('\n'));
out = '';
stdin.push('\r');
await wait(250);
console.log('\n=== 页视图回车 → 记录视图（应停在该页首行） ===');
console.log(out.split('\n').filter((l) => l.trim()).slice(3, 8).join('\n'));

// 索引视图里输 500000 回车
out = '';
stdin.push('5');
await wait(150);
stdin.push('/');
await wait(60);
for (const ch of '500000') {
  stdin.push(ch);
  await wait(40);
}
stdin.push('\r');
await wait(300);
console.log('\n=== 索引查找 id=500000 ===');
console.log(out.split('\n').filter((l) => l.trim()).slice(-14).join('\n'));

inst.unmount();
inst.cleanup();
stdin.push(null);
process.exit(0);
