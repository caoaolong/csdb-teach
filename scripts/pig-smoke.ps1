# pig.sql / pig_config.sql 冒烟脚本（Phase 0）
# 用法：powershell -ExecutionPolicy Bypass -File scripts\pig-smoke.ps1 [-Port 18250] [-Only config|pig|all] [-Strict] [-Verify] [-KeepArtifacts] [-NoBuild]
# 行为：make -> 临时目录里 import 一个默认库 main.csdb -> 起 serve -> 引号感知拆分 SQL 文件 -> 逐条 POST /sql
#       -> 按语句类型汇总 ok/fail、错误分布与失败样例；-Strict 时有失败则退出码 1。
#       -Verify 额外执行第 2.1 节验收断言（表数量 / 重点表行数 / 投影 / WHERE / 聚合 / ORDER BY / LIMIT / 大字段比对）。
param(
    [int]$Port = 18250,
    [ValidateSet('config', 'pig', 'all')]
    [string]$Only = 'all',
    [switch]$Strict,
    [switch]$Verify,
    [switch]$KeepArtifacts,
    [switch]$NoBuild
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$exe = Join-Path $root 'build\csdbm.exe'
$tmp = Join-Path $root ("build\pigrun-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
$proc = $null
$totalOk = 0
$totalFail = 0
$script:exitCode = 0

# ---- 引号感知拆分器（C# 内联，避免 PowerShell 逐字符循环过慢） ----
if (-not ('CsdbSqlSplit' -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;

public static class CsdbSqlSplit
{
    public static string[] Split(string text)
    {
        var done = new List<string>();
        int start = 0, i = 0, n = text.Length;
        string state = "normal";
        while (i < n)
        {
            char c = text[i];
            char next = (i + 1 < n) ? text[i + 1] : '\0';
            switch (state)
            {
                case "normal":
                    if (c == '\'') { state = "single"; i++; }
                    else if (c == '"') { state = "double"; i++; }
                    else if (c == (char)96) { state = "backtick"; i++; }
                    else if (c == '-' && next == '-') { state = "line"; i += 2; }
                    else if (c == '#') { state = "line"; i++; }
                    else if (c == '/' && next == '*') { state = "block"; i += 2; }
                    else if (c == ';')
                    {
                        string stmt = text.Substring(start, i - start).Trim();
                        if (stmt.Length > 0) done.Add(stmt);
                        start = i + 1;
                        i++;
                    }
                    else i++;
                    break;
                case "single":
                    if (c == '\\') i += 2;
                    else if (c == '\'' && next == '\'') i += 2;
                    else if (c == '\'') { state = "normal"; i++; }
                    else i++;
                    break;
                case "double":
                    if (c == '\\') i += 2;
                    else if (c == '"' && next == '"') i += 2;
                    else if (c == '"') { state = "normal"; i++; }
                    else i++;
                    break;
                case "backtick":
                    if (c == (char)96 && next == (char)96) i += 2;
                    else if (c == (char)96) { state = "normal"; i++; }
                    else i++;
                    break;
                case "line":
                    if (c == '\n') state = "normal";
                    i++;
                    break;
                case "block":
                    if (c == '*' && next == '/') { state = "normal"; i += 2; }
                    else i++;
                    break;
            }
        }
        if (start < n)
        {
            string rest = text.Substring(start).Trim();
            if (rest.Length > 0) done.Add(rest);
        }
        return done.ToArray();
    }
}
"@
}

if (-not ('CsdbPigVerify' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Text;

public static class CsdbPigVerify
{
    // 解析服务端返回的一行 CSV（支持双引号包裹、"" 转义与嵌入换行）
    public static string[] SplitCsv(string line)
    {
        var fields = new List<string>();
        var cur = new StringBuilder();
        bool inQ = false;
        for (int i = 0; i < line.Length; i++)
        {
            char c = line[i];
            if (inQ)
            {
                if (c == '"')
                {
                    if (i + 1 < line.Length && line[i + 1] == '"') { cur.Append('"'); i++; }
                    else inQ = false;
                }
                else cur.Append(c);
            }
            else
            {
                if (c == '"' && cur.Length == 0) inQ = true;
                else if (c == ',') { fields.Add(cur.ToString()); cur.Clear(); }
                else cur.Append(c);
            }
        }
        fields.Add(cur.ToString());
        return fields.ToArray();
    }

    private static string DecodeSqlString(string s, ref int i)
    {
        var sb = new StringBuilder();
        i++; // 跳过开头单引号
        while (i < s.Length)
        {
            char c = s[i];
            if (c == '\\')
            {
                i++;
                if (i >= s.Length) break;
                char e = s[i++];
                switch (e)
                {
                    case 'n': sb.Append('\n'); break;
                    case 'r': sb.Append('\r'); break;
                    case 't': sb.Append('\t'); break;
                    case '0': sb.Append('\0'); break;
                    case 'b': sb.Append('\b'); break;
                    case 'Z': sb.Append('\x1a'); break;
                    default: sb.Append(e); break;
                }
            }
            else if (c == '\'')
            {
                if (i + 1 < s.Length && s[i + 1] == '\'') { sb.Append('\''); i += 2; }
                else { i++; break; }
            }
            else { sb.Append(c); i++; }
        }
        return sb.ToString();
    }

    // 从带列清单的 INSERT 语句中取出指定列的已解码值
    public static string ExtractInsertValue(string stmt, string column)
    {
        int lp = stmt.IndexOf('(');
        if (lp < 0) return null;
        int rp = stmt.IndexOf(')', lp);
        if (rp < 0) return null;
        string[] cols = stmt.Substring(lp + 1, rp - lp - 1).Split(',');
        int idx = -1;
        for (int k = 0; k < cols.Length; k++)
        {
            string nm = cols[k].Trim().Trim('`');
            if (String.Equals(nm, column, StringComparison.OrdinalIgnoreCase)) { idx = k; break; }
        }
        if (idx < 0) return null;
        int v = stmt.IndexOf("VALUES", rp, StringComparison.OrdinalIgnoreCase);
        if (v < 0) return null;
        int i = stmt.IndexOf('(', v);
        if (i < 0) return null;
        i++;
        int cur = 0;
        while (i < stmt.Length)
        {
            while (i < stmt.Length && (Char.IsWhiteSpace(stmt[i]) || stmt[i] == ',')) i++;
            if (i >= stmt.Length) break;
            string val;
            if (stmt[i] == '\'')
            {
                val = DecodeSqlString(stmt, ref i);
            }
            else
            {
                int start = i, depth = 0;
                while (i < stmt.Length)
                {
                    char c = stmt[i];
                    if (c == '(') depth++;
                    else if (c == ')') { if (depth == 0) break; depth--; }
                    else if (c == ',' && depth == 0) break;
                    i++;
                }
                val = stmt.Substring(start, i - start).Trim();
            }
            if (cur == idx) return val;
            cur++;
            while (i < stmt.Length && Char.IsWhiteSpace(stmt[i])) i++;
            if (i < stmt.Length && stmt[i] == ',') { i++; continue; }
            if (i < stmt.Length && stmt[i] == ')') break;
        }
        return null;
    }
}
'@
}

function Invoke-Sql([string]$sql) {
    $json = @{ sql = $sql } | ConvertTo-Json -Compress
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($json)
    try {
        $resp = Invoke-WebRequest -Uri "http://127.0.0.1:$Port/sql" -Method Post `
            -ContentType 'application/json; charset=utf-8' -Body $bytes -UseBasicParsing -TimeoutSec 120
        if ($null -ne $resp.RawContentStream) {
            $text = [System.Text.Encoding]::UTF8.GetString($resp.RawContentStream.ToArray())
        }
        else {
            $text = $resp.Content
        }
        return ($text | ConvertFrom-Json)
    }
    catch {
        return [pscustomobject]@{ ok = 0; error = ("HTTP: " + $_.Exception.Message) }
    }
}

function Get-StmtKind([string]$s) {
    $t = $s
    while ($t -match '^(?s)\s*(--[^\n]*(\n|$)|#[^\n]*(\n|$)|/\*.*?\*/)') {
        $t = $t.Substring($Matches[0].Length)
    }
    $t = $t.TrimStart()
    if ($t -match '(?i)^CREATE\s+TABLE') { return 'CREATE TABLE' }
    if ($t -match '(?i)^CREATE\s+(DATABASE|SCHEMA)') { return 'CREATE DATABASE' }
    if ($t -match '(?i)^DROP\s+TABLE') { return 'DROP TABLE' }
    if ($t -match '(?i)^INSERT\b') { return 'INSERT' }
    if ($t -match '(?i)^UPDATE\b') { return 'UPDATE' }
    if ($t -match '(?i)^DELETE\b') { return 'DELETE' }
    if ($t -match '(?i)^SELECT\b') { return 'SELECT' }
    if ($t -match '(?i)^SHOW\b') { return 'SHOW' }
    if ($t -match '(?i)^(DESCRIBE|DESC)\b') { return 'DESCRIBE' }
    if ($t -match '(?i)^BEGIN\b') { return 'BEGIN' }
    if ($t -match '(?i)^COMMIT\b') { return 'COMMIT' }
    if ($t -match '(?i)^USE\b') { return 'USE' }
    if ($t -match '(?i)^SET\b') { return 'SET' }
    if ($t -match '(?i)^([A-Za-z_]+)') { return $Matches[1].ToUpper() }
    return '?'
}

function One-Line([string]$s, [int]$max = 90) {
    $x = ($s -replace '\s+', ' ').Trim()
    if ($x.Length -gt $max) { $x = $x.Substring(0, $max) + '...' }
    return $x
}

function Run-File([string]$relFile) {
    $path = Join-Path $root $relFile
    $raw = [System.IO.File]::ReadAllText($path, [System.Text.Encoding]::UTF8)
    $raw = $raw.TrimStart([char]0xFEFF)
    $stmts = [CsdbSqlSplit]::Split($raw)
    $ok = 0
    $fail = 0
    $byKind = @{}
    $byErr = @{}
    $samples = New-Object System.Collections.Generic.List[string]
    Write-Host ""
    Write-Host ("=== {0}  ({1} 条)" -f $relFile, $stmts.Count)
    for ($idx = 0; $idx -lt $stmts.Count; $idx++) {
        $stmt = $stmts[$idx]
        $kind = Get-StmtKind $stmt
        if (-not $byKind.ContainsKey($kind)) {
            $byKind[$kind] = @{ ok = 0; fail = 0 }
        }
        $res = Invoke-Sql $stmt
        if ($res.ok -eq 1) {
            $ok++
            $byKind[$kind].ok++
        }
        else {
            $fail++
            $byKind[$kind].fail++
            $err = [string]$res.error
            if ($err.Length -gt 140) { $err = $err.Substring(0, 140) + '...' }
            if (-not $byErr.ContainsKey($err)) { $byErr[$err] = 0 }
            $byErr[$err]++
            if ($samples.Count -lt 12) {
                $samples.Add(("  [#{0}] {1} | {2}`n        -> {3}" -f $idx, $kind, (One-Line $stmt), $err))
            }
        }
        if ($stmts.Count -ge 200 -and (($idx + 1) % 200) -eq 0) {
            Write-Host ("  ... {0}/{1}" -f ($idx + 1), $stmts.Count)
        }
    }
    Write-Host ("  合计: ok={0} fail={1}" -f $ok, $fail)
    foreach ($k in ($byKind.Keys | Sort-Object)) {
        $v = $byKind[$k]
        Write-Host ("  {0,-16} ok={1,-4} fail={2}" -f $k, $v.ok, $v.fail)
    }
    if ($byErr.Count -gt 0) {
        Write-Host "  错误分布:"
        foreach ($e in ($byErr.Keys | Sort-Object { -$byErr[$_] })) {
            Write-Host ("    {0}x  {1}" -f $byErr[$e], $e)
        }
        Write-Host "  失败样例:"
        foreach ($s in $samples) { Write-Host $s }
    }
    return @{ ok = $ok; fail = $fail }
}

# ---- Phase 7：第 2.1 节验收断言 ----
$script:verifyPass = 0
$script:verifyFail = 0

function VPass([string]$name) {
    $script:verifyPass++
    Write-Host ("  PASS  {0}" -f $name)
}

function VFail([string]$name, [string]$detail) {
    $script:verifyFail++
    Write-Host ("  FAIL  {0}  | {1}" -f $name, $detail)
}

function Get-Scalar([string]$sql) {
    $r = Invoke-Sql $sql
    if ($r.ok -eq 1 -and @($r.rows).Count -eq 1) {
        return [string]@($r.rows)[0]
    }
    return $null
}

function Check-Scalar([string]$name, [string]$sql, [string]$expected) {
    $got = Get-Scalar $sql
    if ($null -ne $got -and $got -ceq $expected) {
        VPass $name
    }
    else {
        VFail $name ("sql={0} expected={1} got={2}" -f $sql, $expected, $got)
    }
}

function Verify-Config {
    Write-Host ""
    Write-Host "=== Verify: pig_config（2.1 验收）"
    $r = Invoke-Sql 'USE `pig_config`'
    if ($r.ok -eq 1) { VPass 'USE pig_config' } else { VFail 'USE pig_config' ([string]$r.error) }

    $r = Invoke-Sql 'SHOW TABLES'
    if ($r.ok -eq 1 -and [int]$r.count -eq 12) { VPass 'SHOW TABLES = 12' }
    else { VFail 'SHOW TABLES = 12' ("count={0}" -f $r.count) }

    $expect = [ordered]@{ config_info = 7; roles = 1; users = 1 }
    $total = 0
    foreach ($k in $expect.Keys) {
        $n = Get-Scalar ("SELECT COUNT(*) FROM {0}" -f $k)
        if ($null -ne $n -and $n -ceq [string]$expect[$k]) {
            VPass ("COUNT({0}) = {1}" -f $k, $expect[$k])
            $total += [int]$n
        }
        else {
            VFail ("COUNT({0}) = {1}" -f $k, $expect[$k]) ("got={0}" -f $n)
        }
    }
    if ($total -eq 9) { VPass '有数据表总行数 = 9' } else { VFail '有数据表总行数 = 9' ("got={0}" -f $total) }

    Check-Scalar '投影 + WHERE：data_id, md5' `
        'SELECT data_id, md5 FROM config_info WHERE id = 1' `
        'application-dev.yml,9ed950c40a8c97dbae4275619d3ebe87'
    Check-Scalar 'WHERE AND（schema 专有列）' `
        "SELECT COUNT(*) FROM config_info WHERE id = 1 AND data_id = 'application-dev.yml'" '1'
    Check-Scalar '聚合 MIN/MAX/SUM/AVG' `
        'SELECT MIN(id), MAX(id), SUM(id), AVG(id) FROM config_info' '1,8,32,4.57'

    $r = Invoke-Sql 'SELECT id FROM config_info WHERE id > 2 AND id <= 8 ORDER BY id DESC LIMIT 2'
    $rows = @($r.rows)
    if ($r.ok -eq 1 -and $rows.Count -eq 2 -and [string]$rows[0] -eq '8' -and [string]$rows[1] -eq '7') {
        VPass 'id 范围 + AND + ORDER BY DESC + LIMIT'
    }
    else {
        VFail 'id 范围 + AND + ORDER BY DESC + LIMIT' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4))
    }

    $r = Invoke-Sql 'SELECT content FROM config_info WHERE id = 1'
    $rows = @($r.rows)
    if ($r.ok -eq 1 -and $rows.Count -eq 1) {
        $content = [CsdbPigVerify]::SplitCsv([string]$rows[0])[0]
        $ok = $content.Contains('never-refreshable: datasource') -and
              $content.Contains('worker-id:') -and
              $content.Contains('datacenter-id:') -and
              $content.Contains("`n")
        if ($ok) { VPass 'UPDATE 后 content 含 3 个标记与真实换行' }
        else { VFail 'UPDATE 后 content 含 3 个标记与真实换行' ("len={0}" -f $content.Length) }
    }
    else {
        VFail 'UPDATE 后 content 含 3 个标记与真实换行' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4))
    }

    # UPDATE：多列 SET / WHERE 未命中 / REPLACE 未命中 / 事务 ROLLBACK
    $orig = Invoke-Sql 'SELECT c_desc, md5 FROM config_info WHERE id = 1'
    $origRows = @($orig.rows)
    if ($orig.ok -eq 1 -and $origRows.Count -eq 1) {
        $origLine = [string]$origRows[0]
        $r = Invoke-Sql 'BEGIN'
        if ($r.ok -eq 1) { VPass 'BEGIN（UPDATE 回滚测试）' } else { VFail 'BEGIN（UPDATE 回滚测试）' ([string]$r.error) }

        $r = Invoke-Sql "UPDATE config_info SET c_desc = 'phase8-tx', md5 = 'phase8-md5' WHERE id = 1 AND data_id = 'application-dev.yml'"
        if ($r.ok -eq 1 -and ([string]$r.extra) -match '已更新 1 行') { VPass 'UPDATE 多列 SET WHERE AND 命中 1 行' }
        else { VFail 'UPDATE 多列 SET WHERE AND 命中 1 行' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4)) }

        $r = Invoke-Sql 'SELECT c_desc, md5 FROM config_info WHERE id = 1'
        $rows = @($r.rows)
        if ($r.ok -eq 1 -and $rows.Count -eq 1 -and [string]$rows[0] -eq 'phase8-tx,phase8-md5') {
            VPass '事务内读己写（多列 SET）'
        }
        else { VFail '事务内读己写（多列 SET）' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4)) }

        $r = Invoke-Sql 'ROLLBACK'
        if ($r.ok -eq 1) { VPass 'ROLLBACK（UPDATE 回滚测试）' } else { VFail 'ROLLBACK（UPDATE 回滚测试）' ([string]$r.error) }

        $r = Invoke-Sql 'SELECT c_desc, md5 FROM config_info WHERE id = 1'
        $rows = @($r.rows)
        if ($r.ok -eq 1 -and $rows.Count -eq 1 -and [string]$rows[0] -ceq $origLine) {
            VPass 'ROLLBACK 还原 UPDATE 修改'
        }
        else { VFail 'ROLLBACK 还原 UPDATE 修改' ("before={0} resp={1}" -f $origLine, ($r | ConvertTo-Json -Compress -Depth 4)) }
    }
    else {
        VFail 'UPDATE 回滚前读取原始值' ("resp={0}" -f ($orig | ConvertTo-Json -Compress -Depth 4))
    }

    $r = Invoke-Sql "UPDATE config_info SET c_desc = 'x' WHERE id = 999"
    if ($r.ok -eq 1 -and ([string]$r.extra) -match '已更新 0 行') { VPass 'UPDATE WHERE 未命中返回 0 行' }
    else { VFail 'UPDATE WHERE 未命中返回 0 行' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4)) }

    $before = Invoke-Sql 'SELECT content FROM config_info WHERE id = 1'
    $beforeRows = @($before.rows)
    $r = Invoke-Sql "UPDATE config_info SET content = REPLACE(content, '___NO_SUCH_TOKEN___', 'x') WHERE id = 1 AND data_id = 'application-dev.yml'"
    $after = Invoke-Sql 'SELECT content FROM config_info WHERE id = 1'
    $afterRows = @($after.rows)
    if ($before.ok -eq 1 -and $beforeRows.Count -eq 1 -and $r.ok -eq 1 -and
        ([string]$r.extra) -match '已更新 1 行' -and $after.ok -eq 1 -and $afterRows.Count -eq 1 -and
        [string]$beforeRows[0] -ceq [string]$afterRows[0]) {
        VPass 'REPLACE 未命中时 content 保持不变'
    }
    else {
        VFail 'REPLACE 未命中时 content 保持不变' ("beforeLen={0} afterLen={1} update={2}" -f `
            $(if ($beforeRows.Count -eq 1) { ([string]$beforeRows[0]).Length } else { -1 }), `
            $(if ($afterRows.Count -eq 1) { ([string]$afterRows[0]).Length } else { -1 }), `
            ($r | ConvertTo-Json -Compress -Depth 4))
    }

    $r = Invoke-Sql 'DESCRIBE config_info'
    $cols = @($r.columns)
    $rows = @($r.rows)
    $hasDataId = $false
    foreach ($row in $rows) { if ([string]$row -eq 'data_id,varchar(255),NO') { $hasDataId = $true } }
    if ($r.ok -eq 1 -and $cols.Count -eq 3 -and [string]$cols[0] -eq 'Column' -and
        [string]$cols[1] -eq 'Type' -and [string]$cols[2] -eq 'Null' -and $hasDataId) {
        VPass 'DESCRIBE 前 3 列与 NOT NULL/类型正确'
    }
    else {
        VFail 'DESCRIBE 前 3 列与 NOT NULL/类型正确' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4))
    }
}

function Verify-Pig {
    Write-Host ""
    Write-Host "=== Verify: pig（2.1 验收）"
    $r = Invoke-Sql 'USE `pig`'
    if ($r.ok -eq 1) { VPass 'USE pig' } else { VFail 'USE pig' ([string]$r.error) }

    $r = Invoke-Sql 'SHOW TABLES'
    if ($r.ok -eq 1 -and [int]$r.count -eq 48) { VPass 'SHOW TABLES = 48' }
    else { VFail 'SHOW TABLES = 48' ("count={0}" -f $r.count) }

    $expect = [ordered]@{
        sys_area = 31; sys_dept = 14; sys_dict = 22; sys_dict_item = 74; sys_i18n = 68
        sys_menu = 123; sys_oauth_client_details = 4; sys_post = 1; sys_public_param = 25
        sys_role = 2; sys_role_menu = 123; sys_user = 1; sys_user_post = 1; sys_user_role = 1
        sys_user_dept = 1; gen_field_type = 49; gen_group = 4; gen_template = 45; gen_template_group = 45
    }
    $total = 0
    $bad = 0
    foreach ($k in $expect.Keys) {
        $n = Get-Scalar ("SELECT COUNT(*) FROM {0}" -f $k)
        if ($null -eq $n -or $n -cne [string]$expect[$k]) {
            $bad++
            VFail ("COUNT({0}) = {1}" -f $k, $expect[$k]) ("got={0}" -f $n)
        }
        else {
            $total += [int]$n
        }
    }
    if ($bad -eq 0) { VPass ("19 张重点表行数全部一致（共 {0} 行）" -f $total) }
    if ($total -eq 634) { VPass '有数据表总行数 = 634' } else { VFail '有数据表总行数 = 634' ("got={0}" -f $total) }

    Check-Scalar 'COUNT(*) sys_menu' 'SELECT COUNT(*) FROM sys_menu' '123'
    Check-Scalar 'COUNT(*) gen_template' 'SELECT COUNT(*) FROM gen_template' '45'
    Check-Scalar 'schema 专有列 WHERE' 'SELECT COUNT(*) FROM sys_menu WHERE menu_id > 0' '123'
    Check-Scalar 'WHERE AND' "SELECT COUNT(*) FROM sys_menu WHERE menu_id > 0 AND name != '__no_such_name__'" '123'
    Check-Scalar '聚合 MIN/MAX/SUM/AVG' 'SELECT MIN(id), MAX(id), SUM(id), AVG(id) FROM gen_template' '1,45,1035,23.00'

    $r = Invoke-Sql 'SELECT menu_id, name FROM sys_menu ORDER BY menu_id DESC LIMIT 3'
    $rows = @($r.rows)
    $okOrder = ($r.ok -eq 1 -and $rows.Count -eq 3)
    if ($okOrder) {
        $ids = @()
        foreach ($row in $rows) {
            $f = [CsdbPigVerify]::SplitCsv([string]$row)
            if ($f.Count -lt 2) { $okOrder = $false; break }
            $ids += [long]$f[0]
        }
        if ($okOrder -and -not ($ids[0] -gt $ids[1] -and $ids[1] -gt $ids[2])) { $okOrder = $false }
    }
    if ($okOrder) { VPass 'ORDER BY menu_id DESC LIMIT 3' }
    else { VFail 'ORDER BY menu_id DESC LIMIT 3' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4)) }

    # 大字段：源文件 INSERT 解码后的 template_code（id=7 及最大字段）与服务端返回逐字符一致
    $raw = [System.IO.File]::ReadAllText((Join-Path $root 'tests\pig.sql'), [System.Text.Encoding]::UTF8)
    $raw = $raw.TrimStart([char]0xFEFF)
    $stmts = [CsdbSqlSplit]::Split($raw)
    $srcCode = $null
    $maxCode = $null
    $maxId = $null
    foreach ($s in $stmts) {
        if ($s -match '(?is)^INSERT\s+INTO\s+`gen_template`') {
            $idv = [CsdbPigVerify]::ExtractInsertValue($s, 'id')
            $code = [CsdbPigVerify]::ExtractInsertValue($s, 'template_code')
            if ($null -ne $code) {
                if ($idv -eq '7') { $srcCode = $code }
                if ($null -eq $maxCode -or $code.Length -gt $maxCode.Length) {
                    $maxCode = $code
                    $maxId = $idv
                }
            }
        }
    }
    if ($null -ne $srcCode) {
        VPass ("源文件解析 gen_template.id=7 template_code（{0} 字符）" -f $srcCode.Length)
    }
    else {
        VFail '源文件解析 gen_template.id=7 template_code' '未找到 INSERT 语句'
    }

    if ($null -ne $srcCode) {
        $r = Invoke-Sql 'SELECT template_code FROM gen_template WHERE id = 7'
        $rows = @($r.rows)
        if ($r.ok -eq 1 -and $rows.Count -eq 1) {
            $got = [CsdbPigVerify]::SplitCsv([string]$rows[0])[0]
            if ($got -ceq $srcCode) { VPass ("投影大字段逐字符一致（{0} 字符）" -f $got.Length) }
            else { VFail '投影大字段逐字符一致' ("srcLen={0} gotLen={1}" -f $srcCode.Length, $got.Length) }
        }
        else {
            VFail '投影大字段逐字符一致' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4))
        }

        $r = Invoke-Sql 'SELECT * FROM gen_template WHERE id = 7'
        $rows = @($r.rows)
        $idx = -1
        if ($r.ok -eq 1) {
            $cols = @($r.columns)
            for ($i = 0; $i -lt $cols.Count; $i++) {
                if ([string]$cols[$i] -eq 'template_code') { $idx = $i; break }
            }
        }
        if ($r.ok -eq 1 -and $rows.Count -eq 1 -and $idx -ge 0) {
            $fields = [CsdbPigVerify]::SplitCsv([string]$rows[0])
            if ($fields.Count -gt $idx -and $fields[$idx] -ceq $srcCode) {
                VPass ("SELECT * 大字段逐字符一致（第 {0} 列，{1} 字符）" -f $idx, $fields[$idx].Length)
            }
            else {
                VFail 'SELECT * 大字段逐字符一致' ("cols={0} srcLen={1}" -f $fields.Count, $srcCode.Length)
            }
        }
        else {
            VFail 'SELECT * 大字段逐字符一致' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4))
        }
    }

    # 事务回滚（vrow 大表通用 UPDATE）
    $origDesc = Invoke-Sql 'SELECT template_desc FROM gen_template WHERE id = 7'
    $origDescRows = @($origDesc.rows)
    if ($origDesc.ok -eq 1 -and $origDescRows.Count -eq 1) {
        $origDescLine = [string]$origDescRows[0]
        $r = Invoke-Sql 'BEGIN'
        if ($r.ok -eq 1) { VPass 'BEGIN（vrow UPDATE 回滚测试）' } else { VFail 'BEGIN（vrow UPDATE 回滚测试）' ([string]$r.error) }

        $r = Invoke-Sql "UPDATE gen_template SET template_desc = 'phase8-rollback' WHERE id = 7"
        if ($r.ok -eq 1 -and ([string]$r.extra) -match '已更新 1 行') { VPass 'vrow UPDATE 命中 1 行' }
        else { VFail 'vrow UPDATE 命中 1 行' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4)) }

        $r = Invoke-Sql 'SELECT template_desc FROM gen_template WHERE id = 7'
        $rows = @($r.rows)
        if ($r.ok -eq 1 -and $rows.Count -eq 1 -and [string]$rows[0] -eq 'phase8-rollback') {
            VPass 'vrow 事务内读己写'
        }
        else { VFail 'vrow 事务内读己写' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4)) }

        $r = Invoke-Sql 'ROLLBACK'
        if ($r.ok -eq 1) { VPass 'ROLLBACK（vrow UPDATE 回滚测试）' } else { VFail 'ROLLBACK（vrow UPDATE 回滚测试）' ([string]$r.error) }

        $r = Invoke-Sql 'SELECT template_desc FROM gen_template WHERE id = 7'
        $rows = @($r.rows)
        if ($r.ok -eq 1 -and $rows.Count -eq 1 -and [string]$rows[0] -ceq $origDescLine) {
            VPass 'ROLLBACK 还原 vrow UPDATE 修改'
        }
        else { VFail 'ROLLBACK 还原 vrow UPDATE 修改' ("before={0} resp={1}" -f $origDescLine, ($r | ConvertTo-Json -Compress -Depth 4)) }
    }
    else {
        VFail 'vrow UPDATE 回滚前读取原始值' ("resp={0}" -f ($origDesc | ConvertTo-Json -Compress -Depth 4))
    }

    $r = Invoke-Sql 'EXPLAIN SELECT * FROM sys_menu WHERE menu_id = 1'
    if ($r.ok -eq 1 -and @($r.rows).Count -ge 1) { VPass '通用表 EXPLAIN 计划' }
    else { VFail '通用表 EXPLAIN 计划' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4)) }

    if ($null -ne $maxCode) {
        $r = Invoke-Sql ("SELECT template_code FROM gen_template WHERE id = {0}" -f $maxId)
        $rows = @($r.rows)
        if ($r.ok -eq 1 -and $rows.Count -eq 1) {
            $got = [CsdbPigVerify]::SplitCsv([string]$rows[0])[0]
            if ($got -ceq $maxCode) { VPass ("最大 template_code 逐字符一致（id={0}，{1} 字符）" -f $maxId, $got.Length) }
            else { VFail '最大 template_code 逐字符一致' ("id={0} srcLen={1} gotLen={2}" -f $maxId, $maxCode.Length, $got.Length) }
        }
        else {
            VFail '最大 template_code 逐字符一致' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4))
        }
    }

    $r = Invoke-Sql 'DESCRIBE sys_menu'
    $cols = @($r.columns)
    $rows = @($r.rows)
    $hasMenuId = $false
    foreach ($row in $rows) { if ([string]$row -like 'menu_id,bigint,*') { $hasMenuId = $true } }
    if ($r.ok -eq 1 -and $cols.Count -eq 3 -and [string]$cols[0] -eq 'Column' -and
        [string]$cols[1] -eq 'Type' -and [string]$cols[2] -eq 'Null' -and $hasMenuId) {
        VPass 'DESCRIBE sys_menu 前 3 列与类型正确'
    }
    else {
        VFail 'DESCRIBE sys_menu 前 3 列与类型正确' ("resp={0}" -f ($r | ConvertTo-Json -Compress -Depth 4))
    }
}

try {
    New-Item -ItemType Directory -Path $tmp -Force | Out-Null

    if (-not $NoBuild) {
        Push-Location $root
        make
        if ($LASTEXITCODE -ne 0) { throw 'make 构建失败' }
        Pop-Location
    }
    if (-not (Test-Path -LiteralPath $exe)) { throw "缺少 $exe，请先 make" }

    # 临时目录作为工作目录启动服务（SQL 文件内 CREATE/USE 业务库；种子库 main.csdb 保留在目录中）
    $csv = Join-Path $tmp 'seed.csv'
    Set-Content -Path $csv -Encoding Ascii -Value @(
        'id,student_no,name,gender,age,major,grade,course,score,email,phone',
        '1,S001,seed,1,20,m,g,c,90,e1@x.com,13800000001'
    )
    $db = Join-Path $tmp 'main.csdb'
    & $exe $csv import $db | Out-Null
    if ($LASTEXITCODE -ne 0) { throw '初始化默认库失败' }

    $slog = Join-Path $tmp 'serve.log'
    $serr = Join-Path $tmp 'serve.err.log'
    $proc = Start-Process -FilePath $exe -ArgumentList "`"$tmp`" --serve $Port" `
        -RedirectStandardOutput $slog -RedirectStandardError $serr -WindowStyle Hidden -PassThru
    $healthy = $false
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        try {
            $h = Invoke-WebRequest -Uri "http://127.0.0.1:$Port/health" -UseBasicParsing -TimeoutSec 2
            if ($h.Content -like '*"ok":1*') { $healthy = $true; break }
        }
        catch { }
    }
    if (-not $healthy) { throw "服务未就绪（端口 $Port 可能被占用），日志: $serr" }

    $files = @()
    if ($Only -eq 'config' -or $Only -eq 'all') { $files += 'tests\pig_config.sql' }
    if ($Only -eq 'pig' -or $Only -eq 'all') { $files += 'tests\pig.sql' }

    foreach ($f in $files) {
        $r = Run-File $f
        $totalOk += $r.ok
        $totalFail += $r.fail
    }

    Write-Host ""
    Write-Host ("总计: ok={0} fail={1}" -f $totalOk, $totalFail)
    if ($Verify) {
        if ($Only -eq 'config' -or $Only -eq 'all') { Verify-Config }
        if ($Only -eq 'pig' -or $Only -eq 'all') { Verify-Pig }
        Write-Host ""
        Write-Host ("校验汇总: pass={0} fail={1}" -f $script:verifyPass, $script:verifyFail)
        if ($script:verifyFail -gt 0) {
            $script:exitCode = 1
        }
    }
    if ($KeepArtifacts) { Write-Host ("临时目录保留: {0}" -f $tmp) }
    if ($Strict -and $totalFail -gt 0) {
        $script:exitCode = 1
    }
}
catch {
    Write-Host ("错误: " + $_.Exception.Message)
    $script:exitCode = 1
}
finally {
    if ($proc -and -not $proc.HasExited) {
        Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
        Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    }
    if (-not $KeepArtifacts -and (Test-Path -LiteralPath $tmp)) {
        Start-Sleep -Milliseconds 200
        Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
    }
}
exit $script:exitCode