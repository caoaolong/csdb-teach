import { EditorState } from '@codemirror/state';
import { EditorView, keymap } from '@codemirror/view';
import { sql } from '@codemirror/lang-sql';

const COLS = ['id', 'student_no', 'name', 'gender', 'age', 'major', 'grade', 'course', 'score', 'email', 'phone'];

const SAMPLE = [
  'SELECT * FROM students WHERE id = 1;',
  'UPDATE students SET score = 99 WHERE id = 1;',
  "INSERT INTO students VALUES (3, 'S003', 'cc', 'x', 21, 'm', 'g', 'c', 70, 'h@x.com', '13800000003');",
  'DELETE FROM students WHERE id = 2;',
].join('\n');

function base(): string {
  return (document.getElementById('base') as HTMLInputElement).value.replace(/\/+$/, '');
}

function setStatus(ok: boolean, msg: string): void {
  const el = document.getElementById('status')!;
  el.textContent = msg;
  el.style.color = ok ? '#6a9955' : '#f48771';
}

function esc(s: string): string {
  return s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
}

const view = new EditorView({
  state: EditorState.create({
    doc: SAMPLE,
    extensions: [
      sql(),
      keymap.of([{ key: 'Ctrl-Enter', run: () => { run(); return true; } }]),
      EditorView.lineWrapping,
    ],
  }),
  parent: document.getElementById('editor')!,
});

async function ping(): Promise<void> {
  try {
    const r = await fetch(`${base()}/health`);
    const j = await r.json();
    setStatus(j.ok === 1, j.ok === 1 ? '已连接' : '后端异常');
  } catch {
    setStatus(false, '连接失败：先启动 csdbm <db> --serve <port>');
  }
}

async function run(): Promise<void> {
  const hint = document.getElementById('hint')!;
  const right = document.getElementById('right')!;
  const statements = view.state.doc
    .toString()
    .split(';')
    .map((s) => s.trim())
    .filter((s) => s.length > 0);
  right.innerHTML = '';
  for (const sqlText of statements) {
    const box = document.createElement('div');
    box.innerHTML = `<div class="meta">&gt; ${esc(sqlText.slice(0, 120))}</div>`;
    right.appendChild(box);
    hint.textContent = '执行中…';
    try {
      const t0 = performance.now();
      const r = await fetch(`${base()}/sql`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ sql: sqlText }),
      });
      const j = await r.json();
      const ms = (performance.now() - t0).toFixed(1);
      if (j.ok !== 1) {
        box.innerHTML += `<div class="err">${esc(String(j.error ?? '未知错误'))}</div>`;
        continue;
      }
      if (Array.isArray(j.rows) && j.rows.length > 0) {
        const rows: string[][] = (j.rows as string[]).map((line) => String(line).split(','));
        let html = '<table><tr>' + COLS.map((c) => `<th>${c}</th>`).join('') + '</tr>';
        for (const cells of rows) {
          html += '<tr>' + cells.map((c) => `<td>${esc(c)}</td>`).join('') + '</tr>';
        }
        html += '</table>';
        box.innerHTML += html;
      }
      box.innerHTML += `<div class="meta ok">${esc(String(j.extra ?? ''))} · ${ms} ms（含网络） · ${j.count ?? 0} 行</div>`;
    } catch (e) {
      box.innerHTML += `<div class="err">请求失败：${esc(e instanceof Error ? e.message : String(e))}</div>`;
      break;
    }
  }
  hint.textContent = '';
}

(document.getElementById('run') as HTMLButtonElement).onclick = run;
(document.getElementById('ping') as HTMLButtonElement).onclick = ping;
(document.getElementById('sample') as HTMLButtonElement).onclick = () => {
  view.dispatch({ changes: { from: 0, to: view.state.doc.length, insert: SAMPLE } });
};
ping();
