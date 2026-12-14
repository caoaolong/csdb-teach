import { copyFile, mkdir } from 'node:fs/promises';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url)); // scripts/
const root = join(here, '..');
const distWeb = join(root, 'dist', 'web');
await mkdir(distWeb, { recursive: true });
await copyFile(join(root, 'src', 'web', 'index.html'), join(distWeb, 'index.html'));
console.log('web 页面已复制到 dist/web/');
