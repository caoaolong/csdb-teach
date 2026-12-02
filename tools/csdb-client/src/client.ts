export type SqlOk = {
  ok: 1;
  columns?: string[];
  rows?: string[];
  count?: number;
  extra?: string;
};

export type SqlErr = {
  ok: 0;
  error?: string;
};

export type SqlResult = SqlOk | SqlErr;

export class CsdbHttpClient {
  constructor(readonly base: string) {}

  static fromHostPort(host: string, port: number): CsdbHttpClient {
    return new CsdbHttpClient(`http://${host}:${port}`);
  }

  async health(): Promise<boolean> {
    const r = await fetch(`${this.base}/health`);
    if (!r.ok) return false;
    const j = (await r.json()) as { ok?: number };
    return j.ok === 1;
  }

  async execSql(sql: string): Promise<SqlResult> {
    const r = await fetch(`${this.base}/sql`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ sql }),
    });
    return (await r.json()) as SqlResult;
  }
}
