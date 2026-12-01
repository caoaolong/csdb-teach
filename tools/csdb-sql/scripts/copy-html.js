import { copyFile, mkdir } from 'node:fs/promises';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url)); // scripts/
const src = join(here, '..', 'src', 'index.html');
const dist = join(here, '..', 'dist');
await mkdir(dist, { recursive: true });
await copyFile(src, join(dist, 'index.html'));
console.log('html 已复制到 dist/');
