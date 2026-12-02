/** 把表头 + 行画成 mysql 风格 ASCII 表 */
export function formatAsciiTable(headers: string[], rows: string[][]): string {
  const width = headers.length;
  const norm = rows.map((r) => {
    const cells = r.slice(0, width);
    while (cells.length < width) cells.push('');
    return cells;
  });

  const colW = headers.map((h, j) => {
    let w = displayWidth(h);
    for (const row of norm) {
      w = Math.max(w, displayWidth(row[j] ?? ''));
    }
    return w;
  });

  const sep = '+' + colW.map((w) => '-'.repeat(w + 2)).join('+') + '+';
  const lines: string[] = [sep, formatRow(headers, colW), sep];
  for (const row of norm) {
    lines.push(formatRow(row, colW));
  }
  lines.push(sep);
  return lines.join('\n');
}

function formatRow(cells: string[], colW: number[]): string {
  const parts = cells.map((c, j) => ' ' + padRight(c, colW[j]!) + ' ');
  return '|' + parts.join('|') + '|';
}

function padRight(s: string, w: number): string {
  const pad = w - displayWidth(s);
  return s + (pad > 0 ? ' '.repeat(pad) : '');
}

/** 粗略显示宽度：ASCII 1，其余按 2（够教学中文用） */
function displayWidth(s: string): number {
  let n = 0;
  for (const ch of s) {
    const code = ch.codePointAt(0) ?? 0;
    n += code <= 0x7f ? 1 : 2;
  }
  return n;
}
