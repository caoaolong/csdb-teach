import { copyFile, mkdir } from 'node:fs/promises';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url)); // scripts/
const root = join(here, '..');
const dist = join(root, 'dist');
const nm = join(root, 'node_modules');
await mkdir(dist, { recursive: true });
await mkdir(join(dist, 'assets'), { recursive: true });
await copyFile(join(root, 'src', 'index.html'), join(dist, 'index.html'));
await copyFile(
  join(nm, 'layui', 'dist', 'css', 'layui.css'),
  join(dist, 'assets', 'layui.css'),
);
for (const f of [
  'jetbrains-mono-latin-400-normal.woff2',
  'jetbrains-mono-latin-700-normal.woff2',
]) {
  await copyFile(
    join(nm, '@fontsource', 'jetbrains-mono', 'files', f),
    join(dist, 'assets', f),
  );
}
console.log('静态资源已复制到 dist/');
