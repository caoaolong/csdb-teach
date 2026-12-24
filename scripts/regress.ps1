# csdb 全链路回归：构建 -> 小库导入 -> serve -> SQL/GraphQL -> fm --lookup
# 用法：powershell -ExecutionPolicy Bypass -File scripts\regress.ps1 [-Port 18093] [-KeepArtifacts]
param(
    [int]$Port = 18093,
    [switch]$KeepArtifacts
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$exe = Join-Path $root 'build\csdbm.exe'
$tmp = Join-Path $root ("build\regress-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
$proc = $null
$passed = 0

function Assert-Case([string]$name, [string]$actual, [string]$expect) {
    if (-not $actual.Contains($expect)) {
        throw "FAIL [$name] 期望包含 [$expect]，实际: $actual"
    }
    $script:passed++
    Write-Host "PASS [$name]"
}

function Post-Json([string]$path, [string]$file) {
    return (curl.exe -s -X POST "http://127.0.0.1:$Port$path" -H "Content-Type: application/json" -d "@$file")
}

function Start-BgJson([string]$path, [string]$file, [string]$outFile) {
    $cargs = "-s -o `"$outFile`" -X POST `"http://127.0.0.1:$Port$path`" -H `"Content-Type: application/json`" -d `"@$file`""
    return (Start-Process -FilePath 'curl.exe' -ArgumentList $cargs -PassThru -WindowStyle Hidden)
}

function Wait-BgJson($p, [string]$outFile, [int]$timeoutMs = 5000) {
    if (-not $p.WaitForExit($timeoutMs)) {
        try { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } catch {}
        throw "后台请求超时: $outFile"
    }
    $seen = $false
    for ($i = 0; $i -lt 50; $i++) {
        if (Test-Path -LiteralPath $outFile) { $seen = $true; break }
        Start-Sleep -Milliseconds 20
    }
    if (-not $seen) { return '' }
    # 响应体是 UTF-8（含中文错误信息），按 UTF8 读避免默认代码页把中文读成乱码
    return (Get-Content -LiteralPath $outFile -Raw -Encoding UTF8)
}

function Write-Case([string]$name, [string]$body) {
    $p = Join-Path $tmp $name
    Set-Content -Path $p -Value $body -Encoding Ascii
    return $p
}

function Read-U64LE([string]$path, [int64]$offset) {
    $fs = [IO.File]::OpenRead($path)
    try {
        $fs.Seek($offset, [IO.SeekOrigin]::Begin) | Out-Null
        $buf = New-Object byte[] 8
        if ($fs.Read($buf, 0, 8) -ne 8) { throw "读取 $path 偏移 $offset 失败" }
        return [BitConverter]::ToUInt64($buf, 0)
    }
    finally { $fs.Close() }
}

function Log-Len([string]$path) {
    if (Test-Path -LiteralPath $path) { return (Get-Item -LiteralPath $path).Length }
    return -1
}

function Start-HealthyServe([string]$dbPath) {
    if ($script:proc -and -not $script:proc.HasExited) {
        Stop-Process -Id $script:proc.Id -Force -ErrorAction SilentlyContinue
        Wait-Process -Id $script:proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    }
    Start-Sleep -Milliseconds 500
    $script:proc = Start-Process -FilePath $exe -ArgumentList "`"$dbPath`" --serve $Port" `
        -RedirectStandardOutput $slog -RedirectStandardError $serr -WindowStyle Hidden -PassThru
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        $h = curl.exe -s "http://127.0.0.1:$Port/health" 2>$null
        if ($h -like '*"ok":1*') { return }
    }
    throw "v5 恢复服务未就绪: $dbPath"
}

try {
    New-Item -ItemType Directory -Path $tmp -Force | Out-Null

    # 构建后端并确认 fm/client 已构建且不过期（dist 缺失或 src 更新则重建，避免旧 dist 解析新格式失败）
    Push-Location $root
    make
    if ($LASTEXITCODE -ne 0) { throw 'make 构建失败' }
    Pop-Location
    foreach ($tool in 'csdb-fm', 'csdb-client') {
        $tdir = Join-Path $root "tools\$tool"
        $cli = Join-Path $tdir 'dist\cli.js'
        $stale = -not (Test-Path $cli)
        if (-not $stale) {
            $distTime = (Get-Item $cli).LastWriteTimeUtc
            $newest = Get-ChildItem (Join-Path $tdir 'src') -Recurse -File -ErrorAction SilentlyContinue |
                Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
            if ($newest -and $newest.LastWriteTimeUtc -gt $distTime) { $stale = $true }
        }
        if ($stale) {
            Write-Host "重建工具 $tool（dist 缺失或 src 更新）"
            npm --prefix $tdir run build
            if ($LASTEXITCODE -ne 0) { throw "$tool 构建失败（依赖缺失先 npm install）" }
        }
    }

    # 小库：手写 3 行 CSV 导入
    $csv = Join-Path $tmp 'small.csv'
    Set-Content -Path $csv -Encoding Ascii -Value @(
        'id,student_no,name,gender,age,major,grade,course,score,email,phone',
        '1,S001,aaa,1,20,m,g,c,90,e1@x.com,13800000001',
        '2,S002,bbb,1,21,m,g,c,80,e2@x.com,13800000002',
        '3,S003,ccc,1,22,m,g,c,70,e3@x.com,13800000003'
    )
    $db = Join-Path $tmp 'small.csdb'
    & $exe $csv import $db | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'import 失败' }

    # 起后端并等健康检查
    $slog = Join-Path $tmp 'serve.log'
    $serr = Join-Path $tmp 'serve.err.log'
    $proc = Start-Process -FilePath $exe -ArgumentList "`"$db`" --serve $Port" `
        -RedirectStandardOutput $slog -RedirectStandardError $serr -WindowStyle Hidden -PassThru
    $healthy = $false
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        $h = curl.exe -s "http://127.0.0.1:$Port/health" 2>$null
        if ($h -like '*"ok":1*') { $healthy = $true; break }
    }
    if (-not $healthy) { throw "服务未就绪（端口 $Port 可能被占用），日志: $serr" }

    # SQL 范围与点查
    $f = Write-Case 'between.json' '{"sql":"SELECT * FROM students WHERE id BETWEEN 2 AND 3"}'
    Assert-Case 'sql-between' (Post-Json '/sql' $f) '"count":2'
    $f = Write-Case 'ge.json' '{"sql":"SELECT * FROM students WHERE id >= 2 LIMIT 1"}'
    Assert-Case 'sql-ge-limit' (Post-Json '/sql' $f) '"count":1'
    $f = Write-Case 'gt.json' '{"sql":"SELECT * FROM students WHERE id > 2"}'
    Assert-Case 'sql-gt' (Post-Json '/sql' $f) '"count":1'
    $f = Write-Case 'lt.json' '{"sql":"SELECT * FROM students WHERE id < 3"}'
    Assert-Case 'sql-lt' (Post-Json '/sql' $f) '"count":2'
    $f = Write-Case 'le.json' '{"sql":"SELECT * FROM students WHERE id <= 2"}'
    Assert-Case 'sql-le' (Post-Json '/sql' $f) '"count":2'
    $f = Write-Case 'limit.json' '{"sql":"SELECT * FROM students LIMIT 2"}'
    Assert-Case 'sql-limit-all' (Post-Json '/sql' $f) '"count":2'
    $f = Write-Case 'empty.json' '{"sql":"SELECT * FROM students WHERE id BETWEEN 3 AND 2"}'
    Assert-Case 'sql-empty-range' (Post-Json '/sql' $f) '"count":0'
    $f = Write-Case 'eq.json' '{"sql":"SELECT * FROM students WHERE id = 1"}'
    Assert-Case 'sql-eq' (Post-Json '/sql' $f) '"count":1'
    $f = Write-Case 'proj.json' '{"sql":"SELECT id,name FROM students WHERE id = 2"}'
    Assert-Case 'sql-proj' (Post-Json '/sql' $f) '"columns":["id","name"]'
    $f = Write-Case 'ord-desc.json' '{"sql":"SELECT id,score FROM students ORDER BY score DESC LIMIT 2"}'
    Assert-Case 'sql-order-desc' (Post-Json '/sql' $f) '"rows":["1,90","2,80"]'
    $f = Write-Case 'ord-asc.json' '{"sql":"SELECT id,score FROM students ORDER BY score ASC LIMIT 1"}'
    Assert-Case 'sql-order-asc' (Post-Json '/sql' $f) '"rows":["3,70"]'
    $f = Write-Case 'ord-range.json' '{"sql":"SELECT name,id FROM students WHERE id BETWEEN 2 AND 3 ORDER BY id DESC"}'
    Assert-Case 'sql-range-order-proj' (Post-Json '/sql' $f) '"rows":["ccc,3","bbb,2"]'
    $f = Write-Case 'badcol.json' '{"sql":"SELECT bogus FROM students"}'
    Assert-Case 'sql-bad-col' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'badord.json' '{"sql":"SELECT * FROM students ORDER BY bogus"}'
    Assert-Case 'sql-bad-order-col' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'flt-name.json' '{"sql":"SELECT id FROM students WHERE name = ''bbb''"}'
    Assert-Case 'sql-filter-name' (Post-Json '/sql' $f) '"rows":["2"]'
    $f = Write-Case 'flt-score.json' '{"sql":"SELECT id,score FROM students WHERE score >= 80"}'
    Assert-Case 'sql-filter-score' (Post-Json '/sql' $f) '"rows":["1,90","2,80"]'
    $f = Write-Case 'flt-limit.json' '{"sql":"SELECT id FROM students WHERE score > 70 LIMIT 1"}'
    Assert-Case 'sql-filter-limit' (Post-Json '/sql' $f) '"rows":["1"]'
    $f = Write-Case 'flt-order.json' '{"sql":"SELECT id,score FROM students WHERE score >= 70 ORDER BY score ASC"}'
    Assert-Case 'sql-filter-order' (Post-Json '/sql' $f) '"rows":["3,70","2,80","1,90"]'
    $f = Write-Case 'flt-bad.json' '{"sql":"SELECT id FROM students WHERE bogus = 1"}'
    Assert-Case 'sql-filter-bad-col' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'and1.json' '{"sql":"SELECT id FROM students WHERE score >= 80 AND age < 21"}'
    Assert-Case 'sql-and-filter' (Post-Json '/sql' $f) '"rows":["1"]'
    $f = Write-Case 'and2.json' '{"sql":"SELECT id FROM students WHERE id >= 2 AND score >= 80"}'
    Assert-Case 'sql-and-range-filter' (Post-Json '/sql' $f) '"rows":["2"]'
    $f = Write-Case 'and3.json' '{"sql":"SELECT id FROM students WHERE id = 1 AND score > 100"}'
    Assert-Case 'sql-and-point-filtered' (Post-Json '/sql' $f) '"count":0'
    $f = Write-Case 'and4.json' '{"sql":"SELECT id,score FROM students WHERE score >= 70 AND name > ''a'' ORDER BY score ASC"}'
    Assert-Case 'sql-and-order' (Post-Json '/sql' $f) '"rows":["3,70","2,80","1,90"]'
    $f = Write-Case 'and5.json' '{"sql":"SELECT id FROM students WHERE id BETWEEN 2 AND 3 AND score >= 80"}'
    Assert-Case 'sql-between-and' (Post-Json '/sql' $f) '"rows":["2"]'
    $f = Write-Case 'or1.json' '{"sql":"SELECT id FROM students WHERE score >= 80 OR age < 21"}'
    Assert-Case 'sql-or-filter' (Post-Json '/sql' $f) '"rows":["1","2"]'
    $f = Write-Case 'or2.json' '{"sql":"SELECT id FROM students WHERE id = 1 OR score > 85"}'
    Assert-Case 'sql-or-point' (Post-Json '/sql' $f) '"rows":["1"]'
    $f = Write-Case 'or3.json' '{"sql":"SELECT id FROM students WHERE id BETWEEN 2 AND 3 OR score >= 90"}'
    Assert-Case 'sql-or-between' (Post-Json '/sql' $f) '"rows":["1","2","3"]'
    $f = Write-Case 'or4.json' '{"sql":"SELECT id,score FROM students WHERE age < 21 OR score >= 80 ORDER BY score DESC LIMIT 1"}'
    Assert-Case 'sql-or-order' (Post-Json '/sql' $f) '"rows":["1,90"]'
    $f = Write-Case 'or5.json' '{"sql":"SELECT id FROM students WHERE score >= 80 OR bogus = 1"}'
    Assert-Case 'sql-or-bad-col' (Post-Json '/sql' $f) '"ok":0'

    # LIKE 模糊匹配：% 任意串，_ 单个字符
    $f = Write-Case 'like-prefix.json' '{"sql":"SELECT id, name FROM students WHERE name LIKE ''a%''"}'
    Assert-Case 'like-prefix' (Post-Json '/sql' $f) '"rows":["1,aaa"]'
    $f = Write-Case 'like-underscore.json' '{"sql":"SELECT id FROM students WHERE name LIKE ''_b%''"}'
    Assert-Case 'like-underscore' (Post-Json '/sql' $f) '"rows":["2"]'
    $f = Write-Case 'like-and.json' '{"sql":"SELECT id FROM students WHERE score >= 80 AND name LIKE ''a%''"}'
    Assert-Case 'like-and-pred2' (Post-Json '/sql' $f) '"rows":["1"]'
    $f = Write-Case 'like-none.json' '{"sql":"SELECT id FROM students WHERE name LIKE ''z%''"}'
    Assert-Case 'like-no-match' (Post-Json '/sql' $f) '"count":0'
    $f = Write-Case 'like-int.json' '{"sql":"SELECT id FROM students WHERE age LIKE ''2%''"}'
    Assert-Case 'like-int-rejected' (Post-Json '/sql' $f) '"ok":0'

    # EXPLAIN：只出计划不执行
    $f = Write-Case 'exp-point.json' '{"sql":"EXPLAIN SELECT * FROM students WHERE id = 1"}'
    Assert-Case 'explain-point' (Post-Json '/sql' $f) 'INDEX point lookup on primary key'
    $f = Write-Case 'exp-range.json' '{"sql":"EXPLAIN SELECT * FROM students WHERE id BETWEEN 1 AND 2"}'
    Assert-Case 'explain-range' (Post-Json '/sql' $f) 'INDEX range scan on primary key'
    $f = Write-Case 'exp-filter.json' '{"sql":"EXPLAIN SELECT id FROM students WHERE score >= 80"}'
    Assert-Case 'explain-filter' (Post-Json '/sql' $f) 'SCAN filter on score >='
    $f = Write-Case 'exp-all.json' '{"sql":"EXPLAIN SELECT * FROM students"}'
    Assert-Case 'explain-full' (Post-Json '/sql' $f) 'SCAN full table'
    $f = Write-Case 'exp-agg.json' '{"sql":"EXPLAIN SELECT COUNT(*), AVG(score) FROM students WHERE id <= 2"}'
    $expAgg = Post-Json '/sql' $f
    Assert-Case 'explain-agg-access' $expAgg 'INDEX range scan on primary key'
    Assert-Case 'explain-agg-fn' $expAgg 'AGGREGATE COUNT(*), AVG(score)'

    # 聚合：3 行 90/80/70，age 20/21/22
    $f = Write-Case 'agg-all.json' '{"sql":"SELECT COUNT(*), SUM(score), AVG(score), MIN(score), MAX(score), SUM(age) FROM students"}'
    Assert-Case 'agg-full' (Post-Json '/sql' $f) '"rows":["3,240,80.00,70,90,63"]'
    $f = Write-Case 'agg-range.json' '{"sql":"SELECT COUNT(*), AVG(score) FROM students WHERE id >= 2"}'
    Assert-Case 'agg-range' (Post-Json '/sql' $f) '"rows":["2,75.00"]'
    $f = Write-Case 'agg-filter.json' '{"sql":"SELECT COUNT(*), AVG(score) FROM students WHERE score >= 80"}'
    Assert-Case 'agg-filter' (Post-Json '/sql' $f) '"rows":["2,85.00"]'
    $f = Write-Case 'agg-count-col.json' '{"sql":"SELECT COUNT(score) FROM students"}'
    Assert-Case 'agg-count-col' (Post-Json '/sql' $f) '"columns":["COUNT(score)"]'
    $f = Write-Case 'agg-minmax-text.json' '{"sql":"SELECT MIN(name), MAX(name) FROM students"}'
    Assert-Case 'agg-minmax-text' (Post-Json '/sql' $f) '"rows":["aaa,ccc"]'
    $f = Write-Case 'agg-miss.json' '{"sql":"SELECT COUNT(*), AVG(score), MAX(score) FROM students WHERE id = 999"}'
    Assert-Case 'agg-empty-set' (Post-Json '/sql' $f) '"rows":["0,,"]'
    $f = Write-Case 'agg-mix.json' '{"sql":"SELECT id, COUNT(*) FROM students"}'
    Assert-Case 'agg-mix-column-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'agg-order.json' '{"sql":"SELECT COUNT(*) FROM students ORDER BY id"}'
    Assert-Case 'agg-order-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'agg-sum-text.json' '{"sql":"SELECT SUM(name) FROM students"}'
    Assert-Case 'agg-sum-text-rejected' (Post-Json '/sql' $f) '"ok":0'

    # GROUP BY / HAVING：专用表 4 行，major = m,m,m,g；分数 90/80/70/60
    $f = Write-Case 'grp-create.json' '{"sql":"CREATE TABLE grp_t"}'
    Assert-Case 'group-setup-create' (Post-Json '/sql' $f) '"ok":1'
    $grpRows = @(
        @{ id = 1; age = 20; major = 'm'; score = 90 },
        @{ id = 2; age = 20; major = 'm'; score = 80 },
        @{ id = 3; age = 21; major = 'm'; score = 70 },
        @{ id = 4; age = 22; major = 'g'; score = 60 }
    )
    foreach ($r in $grpRows) {
        $body = '{"sql":"INSERT INTO grp_t VALUES (' + $r.id + ', ''S' + $r.id + ''', ''n' + $r.id +
                ''', ''1'', ' + $r.age + ', ''' + $r.major + ''', ''gr'', ''co'', ' + $r.score +
                ', ''e@x.com'', ''1380000000' + $r.id + ''')"}'
        $f = Write-Case ("grp-ins-$($r.id).json") $body
        Assert-Case "group-setup-insert-$($r.id)" (Post-Json '/sql' $f) '"ok":1'
    }

    $f = Write-Case 'grp-count.json' '{"sql":"SELECT major, COUNT(*) FROM grp_t GROUP BY major"}'
    $grp = Post-Json '/sql' $f
    Assert-Case 'group-count-cols' $grp '"columns":["major","COUNT(*)"]'
    Assert-Case 'group-count-rows' $grp '"rows":["g,1","m,3"]'
    $f = Write-Case 'grp-avg.json' '{"sql":"SELECT major, AVG(score) FROM grp_t GROUP BY major"}'
    Assert-Case 'group-avg' (Post-Json '/sql' $f) '"rows":["g,60.00","m,80.00"]'
    $f = Write-Case 'grp-having.json' '{"sql":"SELECT major, COUNT(*) FROM grp_t GROUP BY major HAVING COUNT(*) >= 2"}'
    Assert-Case 'group-having-count' (Post-Json '/sql' $f) '"rows":["m,3"]'
    $f = Write-Case 'grp-having-avg.json' '{"sql":"SELECT major, AVG(score) FROM grp_t GROUP BY major HAVING AVG(score) > 75.5"}'
    Assert-Case 'group-having-avg-decimal' (Post-Json '/sql' $f) '"rows":["m,80.00"]'
    $f = Write-Case 'grp-where.json' '{"sql":"SELECT major, COUNT(*), AVG(score) FROM grp_t WHERE score >= 80 GROUP BY major"}'
    Assert-Case 'group-where' (Post-Json '/sql' $f) '"rows":["m,2,85.00"]'
    $f = Write-Case 'grp-age.json' '{"sql":"SELECT age, COUNT(*) FROM grp_t GROUP BY age"}'
    Assert-Case 'group-int-key' (Post-Json '/sql' $f) '"rows":["20,2","21,1","22,1"]'
    $f = Write-Case 'grp-desc.json' '{"sql":"SELECT major, COUNT(*) FROM grp_t GROUP BY major ORDER BY major DESC"}'
    Assert-Case 'group-order-desc' (Post-Json '/sql' $f) '"rows":["m,3","g,1"]'
    $f = Write-Case 'grp-order-count.json' '{"sql":"SELECT major, COUNT(*) FROM grp_t GROUP BY major ORDER BY COUNT(*)"}'
    Assert-Case 'group-order-count-asc' (Post-Json '/sql' $f) '"rows":["g,1","m,3"]'
    $f = Write-Case 'grp-order-count-desc.json' '{"sql":"SELECT major, COUNT(*) FROM grp_t GROUP BY major ORDER BY COUNT(*) DESC"}'
    Assert-Case 'group-order-count-desc' (Post-Json '/sql' $f) '"rows":["m,3","g,1"]'
    $f = Write-Case 'grp-order-avg.json' '{"sql":"SELECT major, AVG(score) FROM grp_t GROUP BY major ORDER BY AVG(score) ASC"}'
    Assert-Case 'group-order-avg' (Post-Json '/sql' $f) '"rows":["g,60.00","m,80.00"]'
    $f = Write-Case 'grp-order-limit.json' '{"sql":"SELECT major, COUNT(*) FROM grp_t GROUP BY major ORDER BY COUNT(*) DESC LIMIT 1"}'
    Assert-Case 'group-order-before-limit' (Post-Json '/sql' $f) '"rows":["m,3"]'
    $f = Write-Case 'grp-limit.json' '{"sql":"SELECT major FROM grp_t GROUP BY major LIMIT 1"}'
    Assert-Case 'group-limit' (Post-Json '/sql' $f) '"rows":["g"]'
    $f = Write-Case 'grp-having-none.json' '{"sql":"SELECT major, COUNT(*) FROM grp_t GROUP BY major HAVING COUNT(*) > 9"}'
    Assert-Case 'group-having-empty' (Post-Json '/sql' $f) '"count":0'
    $f = Write-Case 'grp-explain.json' '{"sql":"EXPLAIN SELECT major, COUNT(*) FROM grp_t GROUP BY major HAVING COUNT(*) > 1"}'
    $gexp = Post-Json '/sql' $f
    Assert-Case 'group-explain-key' $gexp 'GROUP BY major'
    Assert-Case 'group-explain-having' $gexp 'HAVING COUNT(*) > 1'
    $f = Write-Case 'grp-order-explain.json' '{"sql":"EXPLAIN SELECT major, AVG(score) FROM grp_t GROUP BY major ORDER BY AVG(score) DESC"}'
    Assert-Case 'group-order-agg-explain' (Post-Json '/sql' $f) 'ORDER BY AVG(score) DESC'
    $f = Write-Case 'grp-badcol.json' '{"sql":"SELECT name, COUNT(*) FROM grp_t GROUP BY major"}'
    Assert-Case 'group-non-key-column-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'grp-badorder.json' '{"sql":"SELECT major, COUNT(*) FROM grp_t GROUP BY major ORDER BY SUM(score)"}'
    Assert-Case 'group-order-unselected-agg-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'grp-distinct.json' '{"sql":"SELECT DISTINCT major FROM grp_t"}'
    Assert-Case 'distinct-projection' (Post-Json '/sql' $f) '"rows":["m","g"]'
    $f = Write-Case 'grp-distinct-limit.json' '{"sql":"SELECT DISTINCT age FROM grp_t ORDER BY age DESC LIMIT 2"}'
    Assert-Case 'distinct-order-limit' (Post-Json '/sql' $f) '"rows":["22","21"]'
    $f = Write-Case 'grp-distinct-agg.json' '{"sql":"SELECT DISTINCT major, COUNT(*) FROM grp_t GROUP BY major"}'
    Assert-Case 'distinct-with-group-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'grp-multicol.json' '{"sql":"SELECT major, age, COUNT(*) FROM grp_t GROUP BY major, age"}'
    Assert-Case 'group-multi-column-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'grp-drop.json' '{"sql":"DROP TABLE grp_t"}'
    Assert-Case 'group-setup-drop' (Post-Json '/sql' $f) '"ok":1'

    # 无 GROUP BY 的 HAVING 作用于整体聚合（students 3 行）
    $f = Write-Case 'having-nogroup-true.json' '{"sql":"SELECT COUNT(*) FROM students HAVING COUNT(*) >= 3"}'
    Assert-Case 'having-no-group-true' (Post-Json '/sql' $f) '"rows":["3"]'
    $f = Write-Case 'having-nogroup-false.json' '{"sql":"SELECT COUNT(*) FROM students HAVING COUNT(*) > 3"}'
    Assert-Case 'having-no-group-false' (Post-Json '/sql' $f) '"count":0'

    $f = Write-Case 'ddl-create.json' '{"sql":"CREATE TABLE courses"}'
    Assert-Case 'ddl-create' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'ddl-dup.json' '{"sql":"CREATE TABLE courses"}'
    Assert-Case 'ddl-create-dup' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'ddl-show.json' '{"sql":"SHOW TABLES"}'
    Assert-Case 'ddl-show' (Post-Json '/sql' $f) '"courses"'
    $f = Write-Case 'ddl-ins.json' '{"sql":"INSERT INTO courses VALUES (100, ''C100'', ''mat'', ''1'', 18, ''m'', ''g'', ''c'', 77, ''c@x.com'', ''139'')"}'
    Assert-Case 'ddl-insert' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'ddl-q.json' '{"sql":"SELECT name,score FROM courses WHERE id = 100"}'
    Assert-Case 'ddl-query' (Post-Json '/sql' $f) '"rows":["mat,77"]'
    $f = Write-Case 'ddl-iso.json' '{"sql":"SELECT * FROM students WHERE id = 100"}'
    Assert-Case 'ddl-isolation' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'ddl-desc.json' '{"sql":"DESCRIBE courses"}'
    Assert-Case 'ddl-describe' (Post-Json '/sql' $f) '"Column","Type"'
    $f = Write-Case 'ddl-drop.json' '{"sql":"DROP TABLE courses"}'
    Assert-Case 'ddl-drop' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'ddl-show2.json' '{"sql":"SHOW TABLES"}'
    Assert-Case 'ddl-show-after-drop' (Post-Json '/sql' $f) '"count":1'
    $f = Write-Case 'ddl-drop2.json' '{"sql":"DROP TABLE courses"}'
    Assert-Case 'ddl-drop-missing' (Post-Json '/sql' $f) '"ok":0'

    # SQL 写后读
    $f = Write-Case 'upd.json' '{"sql":"UPDATE students SET score = 89 WHERE id = 1"}'
    Assert-Case 'sql-update' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'eq2.json' '{"sql":"SELECT * FROM students WHERE id = 1"}'
    Assert-Case 'sql-update-verify' (Post-Json '/sql' $f) ',89,'
    $ins = @'
{"sql":"INSERT INTO students VALUES (4, 'S004', 'ddd', '1', 23, 'm', 'g', 'c', 66, 'e4@x.com', '13800000004')"}
'@
    $f = Write-Case 'ins.json' $ins
    Assert-Case 'sql-insert' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'del.json' '{"sql":"DELETE FROM students WHERE id = 4"}'
    Assert-Case 'sql-delete' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'gone.json' '{"sql":"SELECT * FROM students WHERE id = 4"}'
    Assert-Case 'sql-delete-gone' (Post-Json '/sql' $f) '"ok":0'

    # 事务：运行时 ROLLBACK / COMMIT
    $f = Write-Case 'txn-begin.json' '{"sql":"BEGIN"}'
    Assert-Case 'txn-begin' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'txn-nested.json' '{"sql":"BEGIN"}'
    Assert-Case 'txn-nested-begin-rejected' (Post-Json '/sql' $f) '"ok":0'

    $txnIns = @'
{"sql":"INSERT INTO students VALUES (10, 'S010', 'tx', '1', 20, 'm', 'g', 'c', 60, 'e10@x.com', '13800000010')"}
'@
    $f = Write-Case 'txn-ins10.json' $txnIns
    Assert-Case 'txn-insert-in-open' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'txn-rb.json' '{"sql":"ROLLBACK"}'
    Assert-Case 'txn-rollback' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'txn-ins10-gone.json' '{"sql":"SELECT * FROM students WHERE id = 10"}'
    Assert-Case 'txn-rollback-insert' (Post-Json '/sql' $f) '"ok":0'

    $f = Write-Case 'txn-upd-b.json' '{"sql":"BEGIN"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-upd.json' '{"sql":"UPDATE students SET score = 55 WHERE id = 1"}'
    Assert-Case 'txn-update-in-open' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'txn-upd-rb.json' '{"sql":"ROLLBACK"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-upd-verify.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'txn-rollback-update' (Post-Json '/sql' $f) '"rows":["1,89"]'

    $f = Write-Case 'txn-del-b.json' '{"sql":"BEGIN"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-del.json' '{"sql":"DELETE FROM students WHERE id = 2"}'
    Assert-Case 'txn-delete-in-open' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'txn-del-rb.json' '{"sql":"ROLLBACK"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-del-verify.json' '{"sql":"SELECT id FROM students WHERE id = 2"}'
    Assert-Case 'txn-rollback-delete' (Post-Json '/sql' $f) '"count":1'

    $f = Write-Case 'txn-cins-b.json' '{"sql":"BEGIN"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-cins.json' @'
{"sql":"INSERT INTO students VALUES (11, 'S011', 'cm', '1', 20, 'm', 'g', 'c', 61, 'e11@x.com', '13800000011')"}
'@
    Assert-Case 'txn-commit-insert-exec' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'txn-commit.json' '{"sql":"COMMIT"}'
    Assert-Case 'txn-commit' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'txn-cins-verify.json' '{"sql":"SELECT id FROM students WHERE id = 11"}'
    Assert-Case 'txn-commit-insert' (Post-Json '/sql' $f) '"count":1'
    $f = Write-Case 'txn-cins-clean.json' '{"sql":"DELETE FROM students WHERE id = 11"}'
    Post-Json '/sql' $f | Out-Null

    $f = Write-Case 'txn-cupd-b.json' '{"sql":"BEGIN"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-cupd.json' '{"sql":"UPDATE students SET score = 71 WHERE id = 3"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-cupd-c.json' '{"sql":"COMMIT"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-cupd-verify.json' '{"sql":"SELECT id,score FROM students WHERE id = 3"}'
    Assert-Case 'txn-commit-update' (Post-Json '/sql' $f) '"rows":["3,71"]'
    $f = Write-Case 'txn-cupd-back.json' '{"sql":"UPDATE students SET score = 70 WHERE id = 3"}'
    Post-Json '/sql' $f | Out-Null

    # 无活动事务时 COMMIT/ROLLBACK 报错；事务内禁止 DDL
    $f = Write-Case 'txn-noop-commit.json' '{"sql":"COMMIT"}'
    Assert-Case 'txn-commit-without-begin' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'txn-ddl-b.json' '{"sql":"BEGIN"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-ddl.json' '{"sql":"CREATE TABLE txn_ddl_forbidden"}'
    Assert-Case 'txn-ddl-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'txn-ddl-rb.json' '{"sql":"ROLLBACK"}'
    Post-Json '/sql' $f | Out-Null

    # 事务内插入撑出新数据页/索引页后整体回滚：行数与文件页数都应回到事务前
    # （DROP TABLE 只回收页不缩文件，起始页数取决于此前 DDL 历史，需动态取）
    $growBefore = node (Join-Path $root 'tools\csdb-fm\dist\cli.js') --meta $db | Out-String
    $beforePages = [regex]::Match($growBefore, 'pages=(\d+)').Groups[1].Value
    if (-not $beforePages) { throw '无法解析事务前页数' }
    $f = Write-Case 'txn-grow-b.json' '{"sql":"BEGIN"}'
    Post-Json '/sql' $f | Out-Null
    $growFile = Join-Path $tmp 'txn-grow.json'
    for ($id = 400; $id -lt 412; $id++) {
        $growSql = '{"sql":"INSERT INTO students VALUES (' + $id + ', ''S' + $id + ''', ''g'', ''1'', 20, ''m'', ''g'', ''c'', 60, ''g' + $id + '@x.com'', ''1'')"}'
        Set-Content -Path $growFile -Encoding Ascii -Value $growSql
        $r = Post-Json '/sql' $growFile
        if ($r -notlike '*"ok":1*') { throw "txn-grow insert id=$id 失败: $r" }
    }
    $script:passed++
    Write-Host 'PASS [txn-grow-insert-loop]'
    $f = Write-Case 'txn-grow-rb.json' '{"sql":"ROLLBACK"}'
    Assert-Case 'txn-grow-rollback' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'txn-grow-count.json' '{"sql":"SELECT * FROM students"}'
    Assert-Case 'txn-grow-count-restored' (Post-Json '/sql' $f) '"count":3'
    $txnMeta = node (Join-Path $root 'tools\csdb-fm\dist\cli.js') --meta $db | Out-String
    Assert-Case 'txn-grow-pages-truncated' $txnMeta "pages=$beforePages"

    # 崩溃恢复：未 COMMIT 的 update+insert 在强杀进程后，重启自动撤销
    $f = Write-Case 'txn-crash-b.json' '{"sql":"BEGIN"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-crash-upd.json' '{"sql":"UPDATE students SET score = 41 WHERE id = 3"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'txn-crash-ins.json' @'
{"sql":"INSERT INTO students VALUES (12, 'S012', 'crash', '1', 20, 'm', 'g', 'c', 60, 'e12@x.com', '13800000012')"}
'@
    Post-Json '/sql' $f | Out-Null
    Stop-Process -Id $proc.Id -Force
    $proc = $null
    Start-Sleep -Seconds 1
    $proc = Start-Process -FilePath $exe -ArgumentList "`"$db`" --serve $Port" `
        -RedirectStandardOutput $slog -RedirectStandardError $serr -WindowStyle Hidden -PassThru
    $healthy = $false
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        $h = curl.exe -s "http://127.0.0.1:$Port/health" 2>$null
        if ($h -like '*"ok":1*') { $healthy = $true; break }
    }
    if (-not $healthy) { throw 'txn-crash 恢复后服务未就绪' }
    $f = Write-Case 'txn-crash-upd-verify.json' '{"sql":"SELECT id,score FROM students WHERE id = 3"}'
    Assert-Case 'txn-crash-update-undone' (Post-Json '/sql' $f) '"rows":["3,70"]'
    $f = Write-Case 'txn-crash-ins-verify.json' '{"sql":"SELECT * FROM students WHERE id = 12"}'
    Assert-Case 'txn-crash-insert-undone' (Post-Json '/sql' $f) '"ok":0'

    # GraphQL 查询/变量/变更
    $f = Write-Case 'gq-point.json' '{"query":"{ student(id: 2) { id name score } }"}'
    Assert-Case 'gql-student' (Post-Json '/graphql' $f) '"id":2'
    $f = Write-Case 'gq-range.json' '{"query":"{ students(minId: 2, maxId: 3) { id } }"}'
    Assert-Case 'gql-range' (Post-Json '/graphql' $f) '"id":3'
    $f = Write-Case 'gq-var.json' '{"variables":{"id":3},"query":"query ($id: Int!) { student(id: $id) { id name } }"}'
    Assert-Case 'gql-var' (Post-Json '/graphql' $f) '"id":3'
    $f = Write-Case 'gq-mut.json' '{"query":"mutation { updateStudent(id: 2, score: 81) { id score } }"}'
    Assert-Case 'gql-mutation' (Post-Json '/graphql' $f) '"score":81'
    $f = Write-Case 'gq-bad.json' '{"query":"{ students { bogus } }"}'
    Assert-Case 'gql-bad-field' (Post-Json '/graphql' $f) '"errors"'
    $f = Write-Case 'ddl-create-t.json' '{"sql":"CREATE TABLE teachers"}'
    Assert-Case 'gql-mt-create' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'gq-mt-ins.json' '{"query":"mutation { insertStudent(table: \"teachers\", input: {id: 12, student_no: \"T012\", name: \"xxx\", gender: \"1\", age: 32, major: \"m\", grade: \"g\", course: \"c\", score: 62, email: \"d@x.com\", phone: \"141\"}) { id score } }"}'
    Assert-Case 'gql-mt-insert' (Post-Json '/graphql' $f) '"score":62'
    $f = Write-Case 'gq-mt-root.json' '{"query":"{ teachers(first: 5) { id name } }"}'
    Assert-Case 'gql-mt-root-field' (Post-Json '/graphql' $f) '"id":12'
    $f = Write-Case 'gq-mt-arg.json' '{"query":"{ students(table: \"teachers\", id: 12) { id name } }"}'
    Assert-Case 'gql-mt-table-arg' (Post-Json '/graphql' $f) '"id":12'
    $f = Write-Case 'gq-mt-upd.json' '{"query":"mutation { updateStudent(table: \"teachers\", id: 12, score: 99) { id score } }"}'
    Assert-Case 'gql-mt-update' (Post-Json '/graphql' $f) '"score":99'
    $f = Write-Case 'gq-mt-del.json' '{"query":"mutation { deleteStudent(table: \"teachers\", id: 12) { id name } }"}'
    Assert-Case 'gql-mt-delete' (Post-Json '/graphql' $f) '"id":12'
    $f = Write-Case 'gq-mt-missing.json' '{"query":"{ nosuch(id: 1) { id } }"}'
    Assert-Case 'gql-mt-missing-table' (Post-Json '/graphql' $f) '"errors"'
    $f = Write-Case 'gq-mt-drop.json' '{"sql":"DROP TABLE teachers"}'
    Assert-Case 'gql-mt-drop' (Post-Json '/sql' $f) '"ok":1'

    # fm 只读复核（元数据 + 下探命中）
    $f = Write-Case 'small-ckpt.json' '{"sql":"CHECKPOINT"}'
    Post-Json '/sql' $f | Out-Null
    $meta = node (Join-Path $root 'tools\csdb-fm\dist\cli.js') --meta $db | Out-String
    Assert-Case 'fm-meta' $meta 'CSDBTBL1'
    $lookup = node (Join-Path $root 'tools\csdb-fm\dist\cli.js') --lookup 2 $db | Out-String
    Assert-Case 'fm-lookup' $lookup 'id=2'

    # B+ 树借条：600 行三叶，删首叶至下溢时从满兄弟借条（叶数不变）
    Stop-Process -Id $proc.Id -Force
    $proc = $null
    Start-Sleep -Seconds 1
    $midCsv = Join-Path $tmp 'mid.csv'
    $mlines = @('id,student_no,name,gender,age,major,grade,course,score,email,phone')
    $mlines += 1..600 | ForEach-Object { "{0},S{0},n{0},1,20,m,g,c,80,e{0}@x.com,13800000001" -f $_ }
    Set-Content -Path $midCsv -Encoding Ascii -Value $mlines
    $midDb = Join-Path $tmp 'mid.csdb'
    & $exe $midCsv import $midDb | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'mid import 失败' }
    $proc = Start-Process -FilePath $exe -ArgumentList "`"$midDb`" --serve $Port" `
        -RedirectStandardOutput $slog -RedirectStandardError $serr -WindowStyle Hidden -PassThru
    $healthy = $false
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        $h = curl.exe -s "http://127.0.0.1:$Port/health" 2>$null
        if ($h -like '*"ok":1*') { $healthy = $true; break }
    }
    if (-not $healthy) { throw 'mid 服务未就绪' }
    $delFile = Join-Path $tmp 'del.json'
    for ($id = 1; $id -le 130; $id++) {
        Set-Content -Path $delFile -Encoding Ascii -Value ('{"sql":"DELETE FROM students WHERE id = ' + $id + '"}')
        $r = Post-Json '/sql' $delFile
        if ($r -notlike '*"ok":1*') { throw "borrow-delete id=$id 失败: $r" }
    }
    $script:passed++
    Write-Host 'PASS [borrow-delete-loop]'
    $f = Write-Case 'b130.json' '{"sql":"SELECT * FROM students WHERE id = 130"}'
    Assert-Case 'borrow-deleted-gone' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'b257.json' '{"sql":"SELECT * FROM students WHERE id = 257"}'
    Assert-Case 'borrow-borrowed-row' (Post-Json '/sql' $f) '"count":1'
    $f = Write-Case 'mid-ckpt.json' '{"sql":"CHECKPOINT"}'
    Assert-Case 'borrow-checkpoint' (Post-Json '/sql' $f) '"ok":1'
    $midMeta = node (Join-Path $root 'tools\csdb-fm\dist\cli.js') --meta $midDb | Out-String
    Assert-Case 'borrow-leaf-count' $midMeta 'index-leaf=3'

    # B+ 树删除合并：300 行两叶，删至并为一叶（stop 旧服务后同端口重起）
    Stop-Process -Id $proc.Id -Force
    $proc = $null
    Start-Sleep -Seconds 1
    $bigCsv = Join-Path $tmp 'big.csv'
    $lines = @('id,student_no,name,gender,age,major,grade,course,score,email,phone')
    $lines += 1..300 | ForEach-Object { "{0},S{0},n{0},1,20,m,g,c,80,e{0}@x.com,13800000001" -f $_ }
    Set-Content -Path $bigCsv -Encoding Ascii -Value $lines
    $bigDb = Join-Path $tmp 'big.csdb'
    & $exe $bigCsv import $bigDb | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'big import 失败' }
    $proc = Start-Process -FilePath $exe -ArgumentList "`"$bigDb`" --serve $Port" `
        -RedirectStandardOutput $slog -RedirectStandardError $serr -WindowStyle Hidden -PassThru
    $healthy = $false
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        $h = curl.exe -s "http://127.0.0.1:$Port/health" 2>$null
        if ($h -like '*"ok":1*') { $healthy = $true; break }
    }
    if (-not $healthy) { throw 'big 服务未就绪' }
    $delFile = Join-Path $tmp 'del.json'
    for ($id = 128; $id -le 255; $id++) {
        Set-Content -Path $delFile -Encoding Ascii -Value ('{"sql":"DELETE FROM students WHERE id = ' + $id + '"}')
        $r = Post-Json '/sql' $delFile
        if ($r -notlike '*"ok":1*') { throw "merge-delete id=$id 失败: $r" }
    }
    $script:passed++
    Write-Host 'PASS [merge-delete-loop]'
    $f = Write-Case 'm300.json' '{"sql":"SELECT * FROM students WHERE id = 300"}'
    Assert-Case 'merge-survivor' (Post-Json '/sql' $f) '"count":1'
    $f = Write-Case 'm255.json' '{"sql":"SELECT * FROM students WHERE id = 255"}'
    Assert-Case 'merge-deleted-gone' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'big-ckpt.json' '{"sql":"CHECKPOINT"}'
    Assert-Case 'merge-checkpoint' (Post-Json '/sql' $f) '"ok":1'
    $bigMeta = node (Join-Path $root 'tools\csdb-fm\dist\cli.js') --meta $bigDb | Out-String
    Assert-Case 'merge-leaf-count' $bigMeta 'index-leaf=1'
    $bigLookup = node (Join-Path $root 'tools\csdb-fm\dist\cli.js') --lookup 300 $bigDb | Out-String
    Assert-Case 'merge-lookup' $bigLookup 'id=300'

    # 页校验：副本翻一字节后点查应整页拒绝（停旧服务同端口重起）
    Stop-Process -Id $proc.Id -Force
    $proc = $null
    Start-Sleep -Seconds 1
    $corruptDb = Join-Path $tmp 'corrupt.csdb'
    Copy-Item $bigDb $corruptDb
    $proc = Start-Process -FilePath $exe -ArgumentList "`"$corruptDb`" --serve $Port" `
        -RedirectStandardOutput $slog -RedirectStandardError $serr -WindowStyle Hidden -PassThru
    $healthy = $false
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        $h = curl.exe -s "http://127.0.0.1:$Port/health" 2>$null
        if ($h -like '*"ok":1*') { $healthy = $true; break }
    }
    if (-not $healthy) { throw 'corrupt 服务未就绪' }
    $f = Write-Case 'c1.json' '{"sql":"SELECT * FROM students WHERE id = 1"}'
    Assert-Case 'checksum-good' (Post-Json '/sql' $f) '"count":1'
    Stop-Process -Id $proc.Id -Force
    $fs = [IO.File]::OpenWrite($corruptDb)
    $fs.Seek(4128, 'Begin') | Out-Null
    $fs.WriteByte(0xFF)
    $fs.Close()
    $proc = Start-Process -FilePath $exe -ArgumentList "`"$corruptDb`" --serve $Port" `
        -RedirectStandardOutput $slog -RedirectStandardError $serr -WindowStyle Hidden -PassThru
    $healthy = $false
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        $h = curl.exe -s "http://127.0.0.1:$Port/health" 2>$null
        if ($h -like '*"ok":1*') { $healthy = $true; break }
    }
    if (-not $healthy) { throw 'corrupt2 服务未就绪' }
    Assert-Case 'checksum-corrupt' (Post-Json '/sql' $f) '"ok":0'

    # ================= v5 Redo/Undo/LSN/Checkpoint 针对性测试 =================
    # 独立小库，避免干扰前面用例的数据状态
    $v5db = Join-Path $tmp 'v5log.csdb'
    & $exe $csv import $v5db | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'v5 导入失败' }
    $v5redo = "$v5db-redo"
    $v5undo = "$v5db-undo"

    # import 原子替换后日志被重置为 32B 文件头
    Assert-Case 'v5-import-redo-header-only' "len=$(Log-Len $v5redo)|" 'len=32|'
    Assert-Case 'v5-import-undo-header-only' "len=$(Log-Len $v5undo)|" 'len=32|'

    Start-HealthyServe $v5db
    # 启动恢复会先做一次封口 checkpoint，base_lsn 以启动后的值为基准
    $v5base0 = Read-U64LE $v5redo 16

    # (1) 事务内写页：redo/undo 增长；另一会话自动提交触发 checkpoint 时不压缩
    $f = Write-Case 'v5-b1.json' '{"sql":"BEGIN","session":"v5a"}'
    Assert-Case 'v5-begin-a' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v5-u1.json' '{"sql":"UPDATE students SET score = 95 WHERE id = 1","session":"v5a"}'
    Assert-Case 'v5-update-a' (Post-Json '/sql' $f) '"ok":1'
    $len = Log-Len $v5redo
    Assert-Case 'v5-active-redo-appended' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    $len = Log-Len $v5undo
    Assert-Case 'v5-active-undo-written' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    $f = Write-Case 'v5-b-u2.json' '{"sql":"UPDATE students SET score = 81 WHERE id = 2","session":"v5b"}'
    # v6.2 行级锁：不同行即使同页也可并发写
    Assert-Case 'v5-other-session-different-row-allowed' (Post-Json '/sql' $f) '"ok":1'
    $len = Log-Len $v5redo
    Assert-Case 'v5-checkpoint-active-redo-kept' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    $len = Log-Len $v5undo
    Assert-Case 'v5-checkpoint-active-undo-kept' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    Assert-Case 'v5-checkpoint-active-base-unchanged' ("base=$(Read-U64LE $v5redo 16)|") "base=$v5base0|"

    # (2) COMMIT：只落 redo 提交点（不刷数据页，不压缩 redo），undo 清空；
    #     显式 CHECKPOINT 后才刷脏页、压缩 redo 并推进 base_lsn
    $f = Write-Case 'v5-c1.json' '{"sql":"COMMIT","session":"v5a"}'
    Assert-Case 'v5-commit-a' (Post-Json '/sql' $f) '"ok":1'
    $len = Log-Len $v5redo
    Assert-Case 'v5-commit-redo-kept' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    Assert-Case 'v5-commit-undo-header-only' "len=$(Log-Len $v5undo)|" 'len=32|'
    $v5base1 = Read-U64LE $v5redo 16
    Assert-Case 'v5-commit-base-waits-checkpoint' ("eq=" + ($v5base1 -eq $v5base0) + "|") 'eq=True|'
    $f = Write-Case 'v5-q1.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'v5-commit-visible' (Post-Json '/sql' $f) '"rows":["1,95"]'
    $f = Write-Case 'v5-ckpt.json' '{"sql":"CHECKPOINT"}'
    Assert-Case 'v5-explicit-checkpoint' (Post-Json '/sql' $f) '"ok":1'
    Assert-Case 'v5-checkpoint-redo-header-only' "len=$(Log-Len $v5redo)|" 'len=32|'
    Assert-Case 'v5-checkpoint-undo-header-only' "len=$(Log-Len $v5undo)|" 'len=32|'
    $v5base2 = Read-U64LE $v5redo 16
    Assert-Case 'v5-checkpoint-base-monotonic' ("gt=" + ($v5base2 -gt $v5base1) + "|") 'gt=True|'

    # (3) ROLLBACK：undo 还原并截断，日志同样压缩且 base_lsn 继续递增
    $f = Write-Case 'v5-b2.json' '{"sql":"BEGIN","session":"v5a"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v5-u3.json' '{"sql":"UPDATE students SET score = 66 WHERE id = 1","session":"v5a"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v5-rb1.json' '{"sql":"ROLLBACK","session":"v5a"}'
    Assert-Case 'v5-rollback-a' (Post-Json '/sql' $f) '"ok":1'
    Assert-Case 'v5-rollback-redo-header-only' "len=$(Log-Len $v5redo)|" 'len=32|'
    Assert-Case 'v5-rollback-undo-header-only' "len=$(Log-Len $v5undo)|" 'len=32|'
    $v5base3 = Read-U64LE $v5redo 16
    Assert-Case 'v5-rollback-base-monotonic' ("gt=" + ($v5base3 -gt $v5base2) + "|") 'gt=True|'
    $f = Write-Case 'v5-q2.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'v5-rollback-value-restored' (Post-Json '/sql' $f) '"rows":["1,95"]'

    # (4) 已提交事务的 redo 重放：
    #     COMMIT 不刷数据页也不压缩 redo；强杀服务并把数据页回退成事务前镜像（模拟页丢失/撕裂），
    #     重启应靠 redo 差异段恢复出 58。
    $snapDb = Join-Path $tmp 'v5-before-txn.csdb'
    Copy-Item -LiteralPath $v5db -Destination $snapDb -Force
    $f = Write-Case 'v5-b3.json' '{"sql":"BEGIN","session":"v5a"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v5-u4.json' '{"sql":"UPDATE students SET score = 58 WHERE id = 1","session":"v5a"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v5-c2.json' '{"sql":"COMMIT","session":"v5a"}'
    Assert-Case 'v5-commit-dirty-ok' (Post-Json '/sql' $f) '"ok":1'
    $len = Log-Len $v5redo
    Assert-Case 'v5-uncheckpointed-redo-kept' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    Assert-Case 'v5-commit-undo-cleared' "len=$(Log-Len $v5undo)|" 'len=32|'
    Stop-Process -Id $proc.Id -Force
    Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    $proc = $null
    Copy-Item -LiteralPath $snapDb -Destination $v5db -Force
    Start-HealthyServe $v5db
    $f = Write-Case 'v5-q3.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'v5-redo-replay-committed' (Post-Json '/sql' $f) '"rows":["1,58"]'
    Assert-Case 'v5-recover-redo-header-only' "len=$(Log-Len $v5redo)|" 'len=32|'
    Assert-Case 'v5-recover-undo-header-only' "len=$(Log-Len $v5undo)|" 'len=32|'
    $v5base4 = Read-U64LE $v5redo 16
    Assert-Case 'v5-recover-base-monotonic' ("gt=" + ($v5base4 -gt $v5base3) + "|") 'gt=True|'

    # (5) 恢复重入：未提交事务已落盘页变更 + undo 前像齐全，但数据页先被还原（模拟恢复在
    #     还原/截断完成后、补 ABORT 前再次崩溃）；重启后仍应回滚到 58，并封口清空日志。
    $snapOld = Join-Path $tmp 'v5-committed.csdb'
    Copy-Item -LiteralPath $v5db -Destination $snapOld -Force
    $f = Write-Case 'v5-b4.json' '{"sql":"BEGIN","session":"v5a"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v5-u5.json' '{"sql":"UPDATE students SET score = 44 WHERE id = 1","session":"v5a"}'
    Post-Json '/sql' $f | Out-Null
    Stop-Process -Id $proc.Id -Force
    Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    $proc = $null
    Copy-Item -LiteralPath $snapOld -Destination $v5db -Force
    Start-HealthyServe $v5db
    $f = Write-Case 'v5-q4.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'v5-recover-reentry-undone' (Post-Json '/sql' $f) '"rows":["1,58"]'
    Assert-Case 'v5-reentry-redo-header-only' "len=$(Log-Len $v5redo)|" 'len=32|'
    Assert-Case 'v5-reentry-undo-header-only' "len=$(Log-Len $v5undo)|" 'len=32|'

    # (6) SAVEPOINT / ROLLBACK TO SAVEPOINT / RELEASE SAVEPOINT
    $f = Write-Case 'sp-outside.json' '{"sql":"SAVEPOINT x","session":"v5sp"}'
    Assert-Case 'sp-outside-txn-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'sp-begin.json' '{"sql":"BEGIN","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-s1.json' '{"sql":"SAVEPOINT s1","session":"v5sp"}'
    Assert-Case 'sp-create-s1' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'sp-u90.json' '{"sql":"UPDATE students SET score = 90 WHERE id = 1","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-s2.json' '{"sql":"SAVEPOINT s2","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-u91.json' '{"sql":"UPDATE students SET score = 91 WHERE id = 1","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-s3.json' '{"sql":"SAVEPOINT s3","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-u92.json' '{"sql":"UPDATE students SET score = 92 WHERE id = 1","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-rb-s2.json' '{"sql":"ROLLBACK TO SAVEPOINT s2","session":"v5sp"}'
    Assert-Case 'sp-rollback-to-s2' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'sp-q90.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"v5sp"}'
    Assert-Case 'sp-s2-image-restored' (Post-Json '/sql' $f) '"rows":["1,90"]'
    $f = Write-Case 'sp-rb-s3.json' '{"sql":"ROLLBACK TO s3","session":"v5sp"}'
    Assert-Case 'sp-later-savepoint-discarded' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'sp-u93.json' '{"sql":"UPDATE students SET score = 93 WHERE id = 1","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-rb-s2-again.json' '{"sql":"ROLLBACK TO s2","session":"v5sp"}'
    Assert-Case 'sp-target-savepoint-kept' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'sp-q90b.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"v5sp"}'
    Assert-Case 'sp-repeat-rollback-s2' (Post-Json '/sql' $f) '"rows":["1,90"]'
    $f = Write-Case 'sp-rel-s2.json' '{"sql":"RELEASE SAVEPOINT s2","session":"v5sp"}'
    Assert-Case 'sp-release-s2' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'sp-rb-s2-gone.json' '{"sql":"ROLLBACK TO s2","session":"v5sp"}'
    Assert-Case 'sp-released-savepoint-gone' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'sp-rb-s1.json' '{"sql":"ROLLBACK TO SAVEPOINT s1","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-q58.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"v5sp"}'
    Assert-Case 'sp-s1-image-restored' (Post-Json '/sql' $f) '"rows":["1,58"]'
    # 回滚到较早保存点会丢弃其后创建的保存点
    $f = Write-Case 'sp-sa.json' '{"sql":"SAVEPOINT a","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-u70.json' '{"sql":"UPDATE students SET score = 70 WHERE id = 1","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-sb.json' '{"sql":"SAVEPOINT b","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-u71.json' '{"sql":"UPDATE students SET score = 71 WHERE id = 1","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-rb-a.json' '{"sql":"ROLLBACK TO a","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-q58b.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"v5sp"}'
    Assert-Case 'sp-outer-savepoint-restored' (Post-Json '/sql' $f) '"rows":["1,58"]'
    $f = Write-Case 'sp-rb-b-gone.json' '{"sql":"ROLLBACK TO b","session":"v5sp"}'
    Assert-Case 'sp-inner-savepoint-discarded' (Post-Json '/sql' $f) '"ok":0'
    # 回滚到保存点后继续修改并提交，提交结果应保留
    $f = Write-Case 'sp-u72.json' '{"sql":"UPDATE students SET score = 72 WHERE id = 1","session":"v5sp"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'sp-commit.json' '{"sql":"COMMIT","session":"v5sp"}'
    Assert-Case 'sp-commit-after-rollback' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'sp-q72.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'sp-commit-value-visible' (Post-Json '/sql' $f) '"rows":["1,72"]'
    $f = Write-Case 'sp-after-commit.json' '{"sql":"ROLLBACK TO a","session":"v5sp"}'
    Assert-Case 'sp-cleared-on-commit' (Post-Json '/sql' $f) '"ok":0'

    # 保存点回滚同时回收事务内新增的文件页
    $spBeforeLen = (Get-Item -LiteralPath $v5db).Length
    $f = Write-Case 'spg-begin.json' '{"sql":"BEGIN","session":"v5spg"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'spg-save.json' '{"sql":"SAVEPOINT g","session":"v5spg"}'
    Post-Json '/sql' $f | Out-Null
    for ($id = 900; $id -le 915; $id++) {
        $spgSql = '{"sql":"INSERT INTO students VALUES (' + $id + ', ''S' + $id + ''', ''sp'', ''1'', 20, ''m'', ''g'', ''c'', 60, ''sp' + $id + '@x.com'', ''1'')","session":"v5spg"}'
        $f = Write-Case "spg-$id.json" $spgSql
        $r = Post-Json '/sql' $f
        if ($r -notlike '*"ok":1*') { throw "spg insert id=$id 失败: $r" }
    }
    $spGrownLen = (Get-Item -LiteralPath $v5db).Length
    Assert-Case 'spg-file-grew' ("grew=" + ($spGrownLen -gt $spBeforeLen) + "|") 'grew=True|'
    $f = Write-Case 'spg-rb.json' '{"sql":"ROLLBACK TO g","session":"v5spg"}'
    Assert-Case 'spg-rollback' (Post-Json '/sql' $f) '"ok":1'
    $spAfterLen = (Get-Item -LiteralPath $v5db).Length
    Assert-Case 'spg-file-truncated' ("same=" + ($spAfterLen -eq $spBeforeLen) + "|") 'same=True|'
    $f = Write-Case 'spg-count.json' '{"sql":"SELECT * FROM students","session":"v5spg"}'
    Assert-Case 'spg-rows-restored' (Post-Json '/sql' $f) '"count":3'
    $f = Write-Case 'spg-commit.json' '{"sql":"COMMIT","session":"v5spg"}'
    Assert-Case 'spg-commit' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'spg-q900.json' '{"sql":"SELECT * FROM students WHERE id = 900"}'
    Assert-Case 'spg-new-rows-gone' (Post-Json '/sql' $f) '"ok":0'

    # (7) Buffer Pool 与脏页管理：
    #     - 事务内写页只进缓冲池并写 redo，数据页不立即落盘
    #     - 同进程其它 pager 句柄读到缓冲池中的最新脏页
    #     - COMMIT/CHECKPOINT 先刷脏页再压缩日志
    #     - 未提交脏页在缓冲池中崩溃，重启按 redo/undo 恢复
    $bpdb = Join-Path $tmp 'bufpool.csdb'
    & $exe $csv import $bpdb | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'bufpool 导入失败' }
    $bpredo = "$bpdb-redo"
    $bpundo = "$bpdb-undo"
    Start-HealthyServe $bpdb
    $f = Write-Case 'bp-begin.json' '{"sql":"BEGIN","session":"bp1"}'
    Post-Json '/sql' $f | Out-Null
    $bpHash0 = (Get-FileHash -LiteralPath $bpdb -Algorithm SHA256).Hash
    $f = Write-Case 'bp-u77.json' '{"sql":"UPDATE students SET score = 77 WHERE id = 1","session":"bp1"}'
    Assert-Case 'bp-update-in-txn' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'bp-q77.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"bp1"}'
    Assert-Case 'bp-dirty-hit-in-pool' (Post-Json '/sql' $f) '"rows":["1,77"]'
    $bpHash1 = (Get-FileHash -LiteralPath $bpdb -Algorithm SHA256).Hash
    Assert-Case 'bp-dirty-not-written-yet' ("same=" + ($bpHash1 -eq $bpHash0) + "|") 'same=True|'
    $len = Log-Len $bpredo
    Assert-Case 'bp-redo-logged' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    $len = Log-Len $bpundo
    Assert-Case 'bp-undo-written' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    $f = Write-Case 'bp-rb.json' '{"sql":"ROLLBACK","session":"bp1"}'
    Assert-Case 'bp-rollback' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'bp-q90.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'bp-rollback-restores-buffer' (Post-Json '/sql' $f) '"rows":["1,90"]'
    Assert-Case 'bp-rollback-redo-header' "len=$(Log-Len $bpredo)|" 'len=32|'
    # 再次事务修改并提交：COMMIT 只落 redo，不刷数据页、不压缩 redo；undo 清空
    $bpHashRb = (Get-FileHash -LiteralPath $bpdb -Algorithm SHA256).Hash
    $f = Write-Case 'bp-b2.json' '{"sql":"BEGIN","session":"bp1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'bp-u88.json' '{"sql":"UPDATE students SET score = 88 WHERE id = 1","session":"bp1"}'
    Post-Json '/sql' $f | Out-Null
    $bpHashDirty = (Get-FileHash -LiteralPath $bpdb -Algorithm SHA256).Hash
    Assert-Case 'bp-commit-not-yet-flushed' ("same=" + ($bpHashDirty -eq $bpHashRb) + "|") 'same=True|'
    $f = Write-Case 'bp-c.json' '{"sql":"COMMIT","session":"bp1"}'
    Assert-Case 'bp-commit' (Post-Json '/sql' $f) '"ok":1'
    $bpHashCommitted = (Get-FileHash -LiteralPath $bpdb -Algorithm SHA256).Hash
    Assert-Case 'bp-commit-keeps-dirty-page' ("same=" + ($bpHashCommitted -eq $bpHashDirty) + "|") 'same=True|'
    $len = Log-Len $bpredo
    Assert-Case 'bp-commit-redo-kept' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    Assert-Case 'bp-commit-undo-cleared' "len=$(Log-Len $bpundo)|" 'len=32|'
    $f = Write-Case 'bp-q88.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'bp-commit-visible' (Post-Json '/sql' $f) '"rows":["1,88"]'
    # COMMIT 后数据页仍未刷盘即强杀：重启靠 redo 重放已提交差异恢复到 88
    Stop-Process -Id $proc.Id -Force
    Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    $proc = $null
    Start-HealthyServe $bpdb
    $f = Write-Case 'bp-q88b.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'bp-committed-redo-replayed' (Post-Json '/sql' $f) '"rows":["1,88"]'
    Assert-Case 'bp-commit-recover-redo-header' "len=$(Log-Len $bpredo)|" 'len=32|'
    Assert-Case 'bp-commit-recover-undo-header' "len=$(Log-Len $bpundo)|" 'len=32|'
    # 自动提交语句同样只写 redo 不刷页；显式 CHECKPOINT 才刷脏页并压缩日志
    $bpHashBeforeAuto = (Get-FileHash -LiteralPath $bpdb -Algorithm SHA256).Hash
    $f = Write-Case 'bp-autocommit.json' '{"sql":"UPDATE students SET score = 79 WHERE id = 1"}'
    Assert-Case 'bp-autocommit' (Post-Json '/sql' $f) '"ok":1'
    $bpHashAfterAuto = (Get-FileHash -LiteralPath $bpdb -Algorithm SHA256).Hash
    Assert-Case 'bp-autocommit-not-flushed' ("same=" + ($bpHashAfterAuto -eq $bpHashBeforeAuto) + "|") 'same=True|'
    $len = Log-Len $bpredo
    Assert-Case 'bp-autocommit-redo-logged' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    $f = Write-Case 'bp-q79.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'bp-autocommit-visible' (Post-Json '/sql' $f) '"rows":["1,79"]'
    $f = Write-Case 'bp-ckpt.json' '{"sql":"CHECKPOINT"}'
    Assert-Case 'bp-explicit-checkpoint' (Post-Json '/sql' $f) '"ok":1'
    $bpHashAfterCkpt = (Get-FileHash -LiteralPath $bpdb -Algorithm SHA256).Hash
    Assert-Case 'bp-checkpoint-flushes-page' ("changed=" + ($bpHashAfterCkpt -ne $bpHashAfterAuto) + "|") 'changed=True|'
    Assert-Case 'bp-checkpoint-redo-header' "len=$(Log-Len $bpredo)|" 'len=32|'
    Assert-Case 'bp-checkpoint-undo-header' "len=$(Log-Len $bpundo)|" 'len=32|'
    # 脏页尚未落盘时强杀：重启后未提交事务按 redo/undo 回滚到已提交并 checkpoint 的 79
    $f = Write-Case 'bp-b3.json' '{"sql":"BEGIN","session":"bp1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'bp-u11.json' '{"sql":"UPDATE students SET score = 11 WHERE id = 1","session":"bp1"}'
    Post-Json '/sql' $f | Out-Null
    $bpHashCrash = (Get-FileHash -LiteralPath $bpdb -Algorithm SHA256).Hash
    Assert-Case 'bp-uncommitted-dirty-in-pool' ("same=" + ($bpHashCrash -eq $bpHashAfterCkpt) + "|") 'same=True|'
    Stop-Process -Id $proc.Id -Force
    Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    $proc = $null
    Start-HealthyServe $bpdb
    $f = Write-Case 'bp-q79b.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'bp-crash-dirty-undone' (Post-Json '/sql' $f) '"rows":["1,79"]'
    Assert-Case 'bp-recover-redo-header' "len=$(Log-Len $bpredo)|" 'len=32|'
    Assert-Case 'bp-recover-undo-header' "len=$(Log-Len $bpundo)|" 'len=32|'
    # 事务内 CHECKPOINT 应被拒绝
    $f = Write-Case 'bp-b4.json' '{"sql":"BEGIN","session":"bp1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'bp-ckpt-in-txn.json' '{"sql":"CHECKPOINT","session":"bp1"}'
    Assert-Case 'bp-checkpoint-in-txn-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'bp-rb-end.json' '{"sql":"ROLLBACK","session":"bp1"}'
    Post-Json '/sql' $f | Out-Null

    # (8) 缓冲池淘汰：事务内修改超过 64 个不同页，触发 CLOCK 淘汰脏页（按 WAL 先写 redo 再写数据页）；
    #     回滚后仍应读到全部原数据
    $evcsv = Join-Path $tmp 'evict.csv'
    $evlines = New-Object System.Collections.Generic.List[string]
    $evlines.Add('id,student_no,name,gender,age,major,grade,course,score,email,phone')
    for ($id = 1; $id -le 1000; $id++) {
        $evlines.Add("$id,S$id,n$id,1,20,m,g,c,60,e$id@x.com,13800000000")
    }
    Set-Content -Path $evcsv -Value $evlines -Encoding Ascii
    $evdb = Join-Path $tmp 'evict.csdb'
    & $exe $evcsv import $evdb | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'evict 导入失败' }
    Start-HealthyServe $evdb
    $f = Write-Case 'ev-begin.json' '{"sql":"BEGIN","session":"ev1"}'
    Post-Json '/sql' $f | Out-Null
    for ($id = 1; $id -le 967; $id += 14) {
        $f = Write-Case "ev-del-$id.json" ('{"sql":"DELETE FROM students WHERE id = ' + $id + '","session":"ev1"}')
        $r = Post-Json '/sql' $f
        if ($r -notlike '*"ok":1*') { throw "evict delete id=$id 失败: $r" }
    }
    $f = Write-Case 'ev-count-after.json' '{"sql":"SELECT COUNT(*) FROM students","session":"ev1"}'
    Assert-Case 'bp-evict-dirty-pages-count' (Post-Json '/sql' $f) '"rows":["930"]'
    $f = Write-Case 'ev-rb.json' '{"sql":"ROLLBACK","session":"ev1"}'
    Assert-Case 'bp-evict-rollback' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'ev-count-restored.json' '{"sql":"SELECT COUNT(*) FROM students"}'
    Assert-Case 'bp-evict-rollback-restored' (Post-Json '/sql' $f) '"rows":["1000"]'
    $f = Write-Case 'ev-q1.json' '{"sql":"SELECT id FROM students WHERE id = 1"}'
    Assert-Case 'bp-evict-row1-back' (Post-Json '/sql' $f) '"rows":["1"]'

    # (9) 并发控制：多活动事务 + 页级 S/X 锁（严格 2PL）
    #     - 两个会话可同时 BEGIN；同页写写阻塞超时，不同页可并行写
    #     - 活动事务的未提交数据仅本会话可见，其它会话读被 X 锁阻止（防脏读）
    #     - COMMIT 只清本事务 undo 并释放锁，另一事务的 undo 仍保留
    #     - 双事务期间崩溃：已提交事务重放保留，未提交事务回滚
    $ccsv = Join-Path $tmp 'concurrency.csv'
    $clines = New-Object System.Collections.Generic.List[string]
    $clines.Add('id,student_no,name,gender,age,major,grade,course,score,email,phone')
    for ($id = 1; $id -le 210; $id++) {
        $clines.Add("$id,S$id,n$id,1,20,m,g,c,60,e$id@x.com,13800000000")
    }
    Set-Content -Path $ccsv -Value $clines -Encoding Ascii
    $cdb = Join-Path $tmp 'concurrency.csdb'
    & $exe $ccsv import $cdb | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'concurrency 导入失败' }
    $credo = "$cdb-redo"
    $cundo = "$cdb-undo"
    Start-HealthyServe $cdb
    $f = Write-Case 'cc-b1.json' '{"sql":"BEGIN","session":"c1"}'
    Assert-Case 'cc-multi-active-begin-1' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'cc-b2.json' '{"sql":"BEGIN","session":"c2"}'
    Assert-Case 'cc-multi-active-begin-2' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'cc-u1.json' '{"sql":"UPDATE students SET score = 55 WHERE id = 1","session":"c1"}'
    Assert-Case 'cc-c1-update-page1' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'cc-r1-other.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"c2"}'
    Assert-Case 'cc-dirty-read-blocked-other-txn' (Post-Json '/sql' $f) '锁等待超时'
    $f = Write-Case 'cc-r1-auto.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'cc-dirty-read-blocked-autocommit' (Post-Json '/sql' $f) '锁等待超时'
    $f = Write-Case 'cc-r1-own.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"c1"}'
    Assert-Case 'cc-own-uncommitted-visible' (Post-Json '/sql' $f) '"rows":["1,55"]'
    $f = Write-Case 'cc-u2-other-page.json' '{"sql":"UPDATE students SET score = 56 WHERE id = 150","session":"c2"}'
    Assert-Case 'cc-different-page-parallel' (Post-Json '/sql' $f) '"ok":1'
    $len = Log-Len $cundo
    Assert-Case 'cc-undo-holds-two-txns' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    $f = Write-Case 'cc-commit1.json' '{"sql":"COMMIT","session":"c1"}'
    Assert-Case 'cc-commit-c1' (Post-Json '/sql' $f) '"ok":1'
    $len = Log-Len $cundo
    Assert-Case 'cc-commit-keeps-other-txn-undo' ("grow=" + ($len -gt 32) + "|") 'grow=True|'
    $f = Write-Case 'cc-r1-after-commit.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'cc-commit-visible-and-lock-released' (Post-Json '/sql' $f) '"rows":["1,55"]'
    $f = Write-Case 'cc-rollback2.json' '{"sql":"ROLLBACK","session":"c2"}'
    Assert-Case 'cc-rollback-c2' (Post-Json '/sql' $f) '"ok":1'
    $len = Log-Len $cundo
    Assert-Case 'cc-undo-cleared-after-all-end' "len=$len|" 'len=32|'
    $f = Write-Case 'cc-r150-after-rb.json' '{"sql":"SELECT id,score FROM students WHERE id = 150"}'
    Assert-Case 'cc-other-txn-rollback-restored' (Post-Json '/sql' $f) '"rows":["150,60"]'
    $f = Write-Case 'cc-b3.json' '{"sql":"BEGIN","session":"w1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'cc-b4.json' '{"sql":"BEGIN","session":"w2"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'cc-u3.json' '{"sql":"UPDATE students SET score = 70 WHERE id = 1","session":"w1"}'
    Assert-Case 'cc-writer-holds-page' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'cc-u4.json' '{"sql":"UPDATE students SET score = 71 WHERE id = 1","session":"w2"}'
    Assert-Case 'cc-write-write-blocks' (Post-Json '/sql' $f) '锁等待超时'
    $f = Write-Case 'cc-commit3.json' '{"sql":"COMMIT","session":"w1"}'
    Assert-Case 'cc-commit-w1' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'cc-b5.json' '{"sql":"BEGIN","session":"c3"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'cc-u5.json' '{"sql":"UPDATE students SET score = 66 WHERE id = 1","session":"c3"}'
    Assert-Case 'cc-lock-released-retry-succeeds' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'cc-commit5.json' '{"sql":"COMMIT","session":"c3"}'
    Assert-Case 'cc-commit-c3' (Post-Json '/sql' $f) '"ok":1'
    # 双活动事务：e1 提交后未刷页，e2 仍活动；强杀重启后只回滚 e2
    $f = Write-Case 'cc-eb1.json' '{"sql":"BEGIN","session":"e1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'cc-eu1.json' '{"sql":"UPDATE students SET score = 99 WHERE id = 1","session":"e1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'cc-eb2.json' '{"sql":"BEGIN","session":"e2"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'cc-eu2.json' '{"sql":"UPDATE students SET score = 111 WHERE id = 150","session":"e2"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'cc-ec1.json' '{"sql":"COMMIT","session":"e1"}'
    Assert-Case 'cc-commit-e1-with-e2-active' (Post-Json '/sql' $f) '"ok":1'
    Stop-Process -Id $proc.Id -Force
    Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    $proc = $null
    Start-HealthyServe $cdb
    $f = Write-Case 'cc-recover-q1.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'cc-crash-keeps-committed-txn' (Post-Json '/sql' $f) '"rows":["1,99"]'
    $f = Write-Case 'cc-recover-q150.json' '{"sql":"SELECT id,score FROM students WHERE id = 150"}'
    Assert-Case 'cc-crash-undoes-active-txn-only' (Post-Json '/sql' $f) '"rows":["150,60"]'
    Assert-Case 'cc-recover-redo-header' "len=$(Log-Len $credo)|" 'len=32|'
    Assert-Case 'cc-recover-undo-header' "len=$(Log-Len $cundo)|" 'len=32|'

    # (10) 多线程并发与真实等锁 / 死锁检测
    #     - 请求 A 持锁未提交，请求 B 同页写入进入等待；等待期间其它会话查询不被阻塞
    #     - A COMMIT 释放锁并广播唤醒 B，B 无需重试即成功
    #     - 两事务按相反顺序锁两页形成等待环：后到者立即被判为死锁牺牲者并回滚，
    #       先到者的等待随即被唤醒成功
    $ccsv2 = Join-Path $tmp 'concurrency2.csv'
    Set-Content -Path $ccsv2 -Value $clines -Encoding Ascii
    $cdb2 = Join-Path $tmp 'concurrency2.csdb'
    & $exe $ccsv2 import $cdb2 | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'concurrency2 导入失败' }
    Start-HealthyServe $cdb2
    $f = Write-Case 'mt-ba.json' '{"sql":"BEGIN","session":"mtA"}'
    Assert-Case 'mt-begin-a' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'mt-bb.json' '{"sql":"BEGIN","session":"mtB"}'
    Assert-Case 'mt-begin-b' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'mt-ua1.json' '{"sql":"UPDATE students SET score = 41 WHERE id = 1","session":"mtA"}'
    Assert-Case 'mt-a-locks-page' (Post-Json '/sql' $f) '"ok":1'
    $fb = Write-Case 'mt-ub1.json' '{"sql":"UPDATE students SET score = 42 WHERE id = 1","session":"mtB"}'
    $outB = Join-Path $tmp 'mt-ub1.resp'
    $pB = Start-BgJson '/sql' $fb $outB
    Start-Sleep -Milliseconds 180
    # B 正在等锁时，另一个会话查询其它页应立即返回，不被 B 的等锁阻塞
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $f = Write-Case 'mt-q-other.json' '{"sql":"SELECT id,score FROM students WHERE id = 150","session":"mtC"}'
    $ro = Post-Json '/sql' $f
    $sw.Stop()
    Assert-Case 'mt-other-session-not-blocked' $ro '"rows":["150,60"]'
    if ($sw.ElapsedMilliseconds -ge 500) { throw "等待锁期间其它会话查询过慢: $($sw.ElapsedMilliseconds)ms" }
    $f = Write-Case 'mt-ca.json' '{"sql":"COMMIT","session":"mtA"}'
    Assert-Case 'mt-commit-a' (Post-Json '/sql' $f) '"ok":1'
    $rB = Wait-BgJson $pB $outB 3000
    Assert-Case 'mt-waiter-woken-and-updated' $rB '"ok":1'
    $f = Write-Case 'mt-cb.json' '{"sql":"COMMIT","session":"mtB"}'
    Assert-Case 'mt-commit-b' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'mt-q1.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"mtC"}'
    Assert-Case 'mt-waiter-result-visible' (Post-Json '/sql' $f) '"rows":["1,42"]'
    # 死锁：dA 持 id1 等 id150；dB 持 id150 再要 id1
    $f = Write-Case 'dl-ba.json' '{"sql":"BEGIN","session":"dA"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'dl-bb.json' '{"sql":"BEGIN","session":"dB"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'dl-ua1.json' '{"sql":"UPDATE students SET score = 51 WHERE id = 1","session":"dA"}'
    Assert-Case 'dl-a-locks-id1' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'dl-ub1.json' '{"sql":"UPDATE students SET score = 52 WHERE id = 150","session":"dB"}'
    Assert-Case 'dl-b-locks-id150' (Post-Json '/sql' $f) '"ok":1'
    $fa = Write-Case 'dl-ua2.json' '{"sql":"UPDATE students SET score = 53 WHERE id = 150","session":"dA"}'
    $outA = Join-Path $tmp 'dl-ua2.resp'
    $pA = Start-BgJson '/sql' $fa $outA
    Start-Sleep -Milliseconds 180
    $f = Write-Case 'dl-ub2.json' '{"sql":"UPDATE students SET score = 54 WHERE id = 1","session":"dB"}'
    $rb = Post-Json '/sql' $f
    Assert-Case 'dl-deadlock-detected' $rb '检测到死锁'
    $rA = Wait-BgJson $pA $outA 3000
    Assert-Case 'dl-waiter-survives-and-succeeds' $rA '"ok":1'
    $f = Write-Case 'dl-b-commit.json' '{"sql":"COMMIT","session":"dB"}'
    Assert-Case 'dl-victim-txn-rolled-back' (Post-Json '/sql' $f) '没有活动事务'
    $f = Write-Case 'dl-a-commit.json' '{"sql":"COMMIT","session":"dA"}'
    Assert-Case 'dl-winner-commit' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'dl-q1.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"mtC"}'
    Assert-Case 'dl-id1-restored-by-victim-no-lost' (Post-Json '/sql' $f) '"rows":["1,51"]'
    $f = Write-Case 'dl-q150.json' '{"sql":"SELECT id,score FROM students WHERE id = 150","session":"mtC"}'
    Assert-Case 'dl-id150-winner-updated' (Post-Json '/sql' $f) '"rows":["150,53"]'
    # 超时语义保留：持锁事务不提交时，等待者约 1s 后超时
    $f = Write-Case 'wt-b1.json' '{"sql":"BEGIN","session":"t1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'wt-u1.json' '{"sql":"UPDATE students SET score = 61 WHERE id = 1","session":"t1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'wt-b2.json' '{"sql":"BEGIN","session":"t2"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'wt-u2.json' '{"sql":"UPDATE students SET score = 62 WHERE id = 1","session":"t2"}'
    Assert-Case 'mt-wait-timeout-still-works' (Post-Json '/sql' $f) '锁等待超时'
    $f = Write-Case 'wt-c1.json' '{"sql":"COMMIT","session":"t1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'wt-c2.json' '{"sql":"COMMIT","session":"t2"}'
    Assert-Case 'mt-timeout-victim-rolled-back' (Post-Json '/sql' $f) '没有活动事务'

    # (11) v6.2 行级锁（Record Lock）MVP
    #      - 同页不同行可并发写；同行写写等待，提交后唤醒
    #      - 未提交行对其他会话点查/范围/全表扫描阻塞（防脏读）
    #      - 行级 Undo：回滚只还原本行，不覆盖同页其他事务已提交行
    #      - 崩溃恢复：已提交行保留，未提交事务的行前像只还原对应行
    $rldb = Join-Path $tmp 'rowlock.csdb'
    & $exe $ccsv import $rldb | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'rowlock 导入失败' }
    Start-HealthyServe $rldb

    # 同页不同行并发更新（id=1 与 id=2 在同一数据页）
    $f = Write-Case 'rl-ba.json' '{"sql":"BEGIN","session":"rlA"}'
    Assert-Case 'rl-begin-a' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-bb.json' '{"sql":"BEGIN","session":"rlB"}'
    Assert-Case 'rl-begin-b' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-ua.json' '{"sql":"UPDATE students SET score = 71 WHERE id = 1","session":"rlA"}'
    Assert-Case 'rl-same-page-row-a-updates' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-ub.json' '{"sql":"UPDATE students SET score = 72 WHERE id = 2","session":"rlB"}'
    Assert-Case 'rl-same-page-row-b-updates' (Post-Json '/sql' $f) '"ok":1'
    # 事务 A 回滚只还原 id=1，不覆盖 B 对 id=2 的已提交修改
    $f = Write-Case 'rl-ra.json' '{"sql":"ROLLBACK","session":"rlA"}'
    Assert-Case 'rl-rollback-a' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-cb.json' '{"sql":"COMMIT","session":"rlB"}'
    Assert-Case 'rl-commit-b' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-q1.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'rl-row-rollback-restores-id1' (Post-Json '/sql' $f) '"rows":["1,60"]'
    $f = Write-Case 'rl-q2.json' '{"sql":"SELECT id,score FROM students WHERE id = 2"}'
    Assert-Case 'rl-row-rollback-keeps-id2' (Post-Json '/sql' $f) '"rows":["2,72"]'

    # 同行写写等待 + 提交唤醒
    $f = Write-Case 'rl-bc.json' '{"sql":"BEGIN","session":"rlC"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-bd.json' '{"sql":"BEGIN","session":"rlD"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-uc.json' '{"sql":"UPDATE students SET score = 73 WHERE id = 1","session":"rlC"}'
    Assert-Case 'rl-same-row-writer-c' (Post-Json '/sql' $f) '"ok":1'
    $fd = Write-Case 'rl-ud.json' '{"sql":"UPDATE students SET score = 74 WHERE id = 1","session":"rlD"}'
    $outD = Join-Path $tmp 'rl-ud.resp'
    $pD = Start-BgJson '/sql' $fd $outD
    Start-Sleep -Milliseconds 180
    # 等锁期间同页其它行查询不被阻塞
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $f = Write-Case 'rl-q-other-row.json' '{"sql":"SELECT id,score FROM students WHERE id = 2","session":"rlE"}'
    $ro = Post-Json '/sql' $f
    $sw.Stop()
    Assert-Case 'rl-other-row-not-blocked-while-waiting' $ro '"rows":["2,72"]'
    if ($sw.ElapsedMilliseconds -ge 500) { throw "同行等锁期间其它行查询过慢: $($sw.ElapsedMilliseconds)ms" }
    $f = Write-Case 'rl-cc.json' '{"sql":"COMMIT","session":"rlC"}'
    Assert-Case 'rl-commit-c' (Post-Json '/sql' $f) '"ok":1'
    $rD = Wait-BgJson $pD $outD 3000
    Assert-Case 'rl-row-waiter-woken-and-updated' $rD '"ok":1'
    $f = Write-Case 'rl-cd.json' '{"sql":"COMMIT","session":"rlD"}'
    Assert-Case 'rl-commit-d' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-q1-after.json' '{"sql":"SELECT id,score FROM students WHERE id = 1"}'
    Assert-Case 'rl-row-waiter-result-visible' (Post-Json '/sql' $f) '"rows":["1,74"]'

    # 防脏读：未提交行对点查、范围扫描、全表扫描均阻塞
    $f = Write-Case 'rl-be.json' '{"sql":"BEGIN","session":"rlF"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-ue.json' '{"sql":"UPDATE students SET score = 83 WHERE id = 3","session":"rlF"}'
    Assert-Case 'rl-uncommitted-row-e' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-q3-own.json' '{"sql":"SELECT id,score FROM students WHERE id = 3","session":"rlF"}'
    Assert-Case 'rl-own-row-visible' (Post-Json '/sql' $f) '"rows":["3,83"]'
    $f = Write-Case 'rl-q3-point.json' '{"sql":"SELECT id,score FROM students WHERE id = 3","session":"rlG"}'
    Assert-Case 'rl-dirty-read-point-blocked' (Post-Json '/sql' $f) '锁等待超时'
    $f = Write-Case 'rl-q3-range.json' '{"sql":"SELECT id,score FROM students WHERE id BETWEEN 2 AND 4","session":"rlG"}'
    Assert-Case 'rl-dirty-read-range-blocked' (Post-Json '/sql' $f) '锁等待超时'
    $f = Write-Case 'rl-q3-scan.json' '{"sql":"SELECT id,score FROM students","session":"rlG"}'
    Assert-Case 'rl-dirty-read-scan-blocked' (Post-Json '/sql' $f) '锁等待超时'
    $f = Write-Case 'rl-ce.json' '{"sql":"COMMIT","session":"rlF"}'
    Assert-Case 'rl-commit-e' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-q3-after.json' '{"sql":"SELECT id,score FROM students WHERE id = 3"}'
    Assert-Case 'rl-uncommitted-row-visible-after-commit' (Post-Json '/sql' $f) '"rows":["3,83"]'

    # 保存点行级回滚：只还原保存点后的行，保留保存点前同事务的修改
    $f = Write-Case 'rl-bi.json' '{"sql":"BEGIN","session":"rlH"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-uh1.json' '{"sql":"UPDATE students SET score = 86 WHERE id = 6","session":"rlH"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-sp.json' '{"sql":"SAVEPOINT rs1","session":"rlH"}'
    Assert-Case 'rl-savepoint' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-uh2.json' '{"sql":"UPDATE students SET score = 87 WHERE id = 6","session":"rlH"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-uh3.json' '{"sql":"UPDATE students SET score = 88 WHERE id = 7","session":"rlH"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-rbsp.json' '{"sql":"ROLLBACK TO SAVEPOINT rs1","session":"rlH"}'
    Assert-Case 'rl-rollback-to-savepoint' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'rl-q6-sp.json' '{"sql":"SELECT id,score FROM students WHERE id = 6","session":"rlH"}'
    Assert-Case 'rl-savepoint-keeps-pre-row' (Post-Json '/sql' $f) '"rows":["6,86"]'
    $f = Write-Case 'rl-q7-sp.json' '{"sql":"SELECT id,score FROM students WHERE id = 7","session":"rlH"}'
    Assert-Case 'rl-savepoint-restores-row' (Post-Json '/sql' $f) '"rows":["7,60"]'
    $f = Write-Case 'rl-ci.json' '{"sql":"COMMIT","session":"rlH"}'
    Assert-Case 'rl-commit-h' (Post-Json '/sql' $f) '"ok":1'

    # 崩溃恢复：同页两个并发行更新，已提交行重放保留，未提交行用 UNDO_ROW 单独还原
    $f = Write-Case 'rl-bj.json' '{"sql":"BEGIN","session":"rlJ"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-uj.json' '{"sql":"UPDATE students SET score = 91 WHERE id = 4","session":"rlJ"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-bk.json' '{"sql":"BEGIN","session":"rlK"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-uk.json' '{"sql":"UPDATE students SET score = 92 WHERE id = 5","session":"rlK"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'rl-cj.json' '{"sql":"COMMIT","session":"rlJ"}'
    Assert-Case 'rl-crash-commit-j' (Post-Json '/sql' $f) '"ok":1'
    Stop-Process -Id $proc.Id -Force
    Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    $proc = $null
    Start-HealthyServe $rldb
    $f = Write-Case 'rl-q4-crash.json' '{"sql":"SELECT id,score FROM students WHERE id = 4"}'
    Assert-Case 'rl-crash-keeps-committed-row' (Post-Json '/sql' $f) '"rows":["4,91"]'
    $f = Write-Case 'rl-q5-crash.json' '{"sql":"SELECT id,score FROM students WHERE id = 5"}'
    Assert-Case 'rl-crash-undoes-uncommitted-row' (Post-Json '/sql' $f) '"rows":["5,60"]'
    $f = Write-Case 'rl-q3-crash.json' '{"sql":"SELECT id,score FROM students WHERE id = 3"}'
    Assert-Case 'rl-crash-keeps-earlier-commit' (Post-Json '/sql' $f) '"rows":["3,83"]'

    # (12) v6.3 并发线收尾
    #      A. DELETE 行级写（行 X + 行片段 UNDO_ROW）与回滚完整还原
    #      B. INSERT 复用空闲槽行级写；回滚还原墓碑与空闲链
    #      C. NOWAIT 锁冲突立即失败；锁统计 SHOW LOCKS
    #      D. 死锁牺牲者按事务代价（已修改行数）选择：非请求者也可能被回滚
    #      E. 崩溃恢复：已提交删除持久、未提交删除按行还原；页帧认领保证 redo 归属正确
    $v63db = Join-Path $tmp 'v63.csdb'
    & $exe $ccsv import $v63db | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'v63 导入失败' }
    Start-HealthyServe $v63db

    # ---- A. DELETE 行级写与行级 Undo ----
    $f = Write-Case 'v63-ba.json' '{"sql":"BEGIN","session":"v63A"}'
    Assert-Case 'v63-begin-a' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63-da1.json' '{"sql":"DELETE FROM students WHERE id = 1","session":"v63A"}'
    Assert-Case 'v63-delete-a-ok' (Post-Json '/sql' $f) '已删除 1 行'
    $f = Write-Case 'v63-sa-own.json' '{"sql":"SELECT id FROM students WHERE id = 1","session":"v63A"}'
    Assert-Case 'v63-delete-own-invisible' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'v63-sa-other.json' '{"sql":"SELECT id,score FROM students WHERE id = 1","session":"v63B"}'
    Assert-Case 'v63-delete-uncommitted-blocks-other' (Post-Json '/sql' $f) '锁等待超时'
    $f = Write-Case 'v63-ra.json' '{"sql":"ROLLBACK","session":"v63A"}'
    Assert-Case 'v63-delete-rollback' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63-sa-restored.json' '{"sql":"SELECT id,student_no,name,score FROM students WHERE id = 1"}'
    Assert-Case 'v63-delete-rollback-restores-row' (Post-Json '/sql' $f) '"rows":["1,S1,n1,60"]'
    $f = Write-Case 'v63-ins211.json' '{"sql":"INSERT INTO students VALUES (211, ''S211'', ''n211'', ''1'', 20, ''m'', ''g'', ''c'', 60, ''e211@x.com'', ''138'')"}'
    Assert-Case 'v63-insert-append-after-rollback' (Post-Json '/sql' $f) '追加'

    # ---- B. 已提交删除 + 空闲槽复用（行级写）与回滚 ----
    $f = Write-Case 'v63-bc.json' '{"sql":"BEGIN","session":"v63C"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63-dc.json' '{"sql":"DELETE FROM students WHERE id = 2","session":"v63C"}'
    Assert-Case 'v63-delete-c-ok' (Post-Json '/sql' $f) '已删除 1 行'
    $f = Write-Case 'v63-cc.json' '{"sql":"COMMIT","session":"v63C"}'
    Assert-Case 'v63-commit-c' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63-q2-gone.json' '{"sql":"SELECT id FROM students WHERE id = 2"}'
    Assert-Case 'v63-committed-delete-gone' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'v63-bd.json' '{"sql":"BEGIN","session":"v63D"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63-ins600.json' '{"sql":"INSERT INTO students VALUES (600, ''S600'', ''n600'', ''1'', 20, ''m'', ''g'', ''c'', 99, ''e600@x.com'', ''138'')","session":"v63D"}'
    Assert-Case 'v63-reuse-slot-rowlevel-insert' (Post-Json '/sql' $f) '复用空闲槽'
    $f = Write-Case 'v63-q600-own.json' '{"sql":"SELECT id,name,score FROM students WHERE id = 600","session":"v63D"}'
    Assert-Case 'v63-reused-row-visible-own' (Post-Json '/sql' $f) '"rows":["600,n600,99"]'
    $f = Write-Case 'v63-q600-other.json' '{"sql":"SELECT id FROM students WHERE id = 600","session":"v63E"}'
    Assert-Case 'v63-reuse-uncommitted-blocks-other' (Post-Json '/sql' $f) '锁等待超时'
    $f = Write-Case 'v63-rd.json' '{"sql":"ROLLBACK","session":"v63D"}'
    Assert-Case 'v63-rollback-reuse-insert' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63-q600-gone.json' '{"sql":"SELECT id FROM students WHERE id = 600"}'
    Assert-Case 'v63-reuse-rollback-removes-row' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'v63-q2-still-gone.json' '{"sql":"SELECT id FROM students WHERE id = 2"}'
    Assert-Case 'v63-reuse-rollback-keeps-tombstone' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'v63-ins601.json' '{"sql":"INSERT INTO students VALUES (601, ''S601'', ''n601'', ''1'', 20, ''m'', ''g'', ''c'', 98, ''e601@x.com'', ''138'')"}'
    Assert-Case 'v63-free-slot-preserved-after-rollback' (Post-Json '/sql' $f) '复用空闲槽'
    $f = Write-Case 'v63-q601.json' '{"sql":"SELECT id,student_no,name FROM students WHERE id = 601"}'
    Assert-Case 'v63-reused-slot-content' (Post-Json '/sql' $f) '"rows":["601,S601,n601"]'

    # ---- C. NOWAIT 立即失败 + 锁统计 ----
    $f = Write-Case 'v63-bf.json' '{"sql":"BEGIN","session":"v63F"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63-uf.json' '{"sql":"UPDATE students SET score = 77 WHERE id = 3","session":"v63F"}'
    Assert-Case 'v63-f-holds-row3' (Post-Json '/sql' $f) '"ok":1'
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $f = Write-Case 'v63-nw-upd.json' '{"sql":"UPDATE students SET score = 11 WHERE id = 3 NOWAIT","session":"v63G"}'
    Assert-Case 'v63-nowait-update-denied' (Post-Json '/sql' $f) 'NOWAIT'
    $sw.Stop()
    if ($sw.ElapsedMilliseconds -ge 400) { throw "NOWAIT 未立即返回: $($sw.ElapsedMilliseconds)ms" }
    $script:passed++
    Write-Host "PASS [v63-nowait-fast]"
    $f = Write-Case 'v63-nw-del.json' '{"sql":"DELETE FROM students WHERE id = 3 NOWAIT","session":"v63G"}'
    Assert-Case 'v63-nowait-delete-denied' (Post-Json '/sql' $f) 'NOWAIT'
    $f = Write-Case 'v63-nw-ins.json' '{"sql":"INSERT INTO students VALUES (700, ''S700'', ''n700'', ''1'', 20, ''m'', ''g'', ''c'', 60, ''e700@x.com'', ''138'') NOWAIT","session":"v63G"}'
    Assert-Case 'v63-nowait-insert-denied' (Post-Json '/sql' $f) 'NOWAIT'
    $f = Write-Case 'v63-g-commit.json' '{"sql":"COMMIT","session":"v63G"}'
    Assert-Case 'v63-nowait-no-active-txn' (Post-Json '/sql' $f) '没有活动事务'
    $f = Write-Case 'v63-nw-q3own.json' '{"sql":"SELECT id,score FROM students WHERE id = 3","session":"v63F"}'
    Assert-Case 'v63-nowait-not-applied' (Post-Json '/sql' $f) '"rows":["3,77"]'
    $f = Write-Case 'v63-f-commit.json' '{"sql":"COMMIT","session":"v63F"}'
    Assert-Case 'v63-f-commit' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63-nw-ok.json' '{"sql":"UPDATE students SET score = 78 WHERE id = 3 NOWAIT"}'
    Assert-Case 'v63-nowait-succeeds-when-unlocked' (Post-Json '/sql' $f) '已更新 1 行'

    $f = Write-Case 'v63-show.json' '{"sql":"SHOW LOCKS"}'
    $rshow = Post-Json '/sql' $f
    Assert-Case 'v63-show-locks-columns' $rshow '"victim_aborts","nowait_denied"'
    if ($rshow -notmatch '"rows":\["(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+),(\d+)"\]') {
        throw "SHOW LOCKS 行格式异常: $rshow"
    }
    $script:passed++
    Write-Host "PASS [v63-show-locks-row-format]"
    if ([int]$Matches[3] -lt 1 -or [int]$Matches[4] -lt 1 -or [int]$Matches[7] -lt 3 -or [int]$Matches[8] -lt 0) {
        throw "SHOW LOCKS 统计值不符（期望 waits/timeouts/nowait_denied>0）: $rshow"
    }
    $script:passed++
    Write-Host "PASS [v63-show-locks-stats]"

    # ---- D. 代价评估选牺牲者：请求者代价大、持锁者代价小 -> 回滚持锁者 ----
    $f = Write-Case 'v63-dh-b.json' '{"sql":"BEGIN","session":"v63H"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63-dh-u.json' '{"sql":"UPDATE students SET score = 91 WHERE id = 10","session":"v63H"}'
    Assert-Case 'v63-cost-light-holds-id10' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63-dl-b.json' '{"sql":"BEGIN","session":"v63L"}'
    Post-Json '/sql' $f | Out-Null
    foreach ($kv in @(@(20, 81), @(21, 82), @(22, 83), @(23, 84))) {
        $f = Write-Case ("v63-dl-u" + $kv[0] + ".json") ('{"sql":"UPDATE students SET score = ' + $kv[1] + ' WHERE id = ' + $kv[0] + '","session":"v63L"}')
        $ru = Post-Json '/sql' $f
        if ($ru -notlike '*"ok":1*') { throw "v63L 更新 id=$($kv[0]) 失败: $ru" }
    }
    $script:passed++
    Write-Host "PASS [v63-cost-heavy-holds-4-rows]"
    $fh = Write-Case 'v63-dh-wait.json' '{"sql":"UPDATE students SET score = 92 WHERE id = 20","session":"v63H"}'
    $outH = Join-Path $tmp 'v63-dh.resp'
    $pH = Start-BgJson '/sql' $fh $outH
    Start-Sleep -Milliseconds 220
    $f = Write-Case 'v63-dl-req.json' '{"sql":"UPDATE students SET score = 93 WHERE id = 10","session":"v63L"}'
    $rL = Post-Json '/sql' $f
    Assert-Case 'v63-cost-requester-survives' $rL '"ok":1'
    $rH = Wait-BgJson $pH $outH 3000
    Assert-Case 'v63-cost-holder-rolled-back' $rH '检测到死锁'
    $f = Write-Case 'v63-dh-commit.json' '{"sql":"COMMIT","session":"v63H"}'
    Assert-Case 'v63-cost-victim-no-active-txn' (Post-Json '/sql' $f) '没有活动事务'
    $f = Write-Case 'v63-dl-commit.json' '{"sql":"COMMIT","session":"v63L"}'
    Assert-Case 'v63-cost-requester-commit' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63-cost-q10.json' '{"sql":"SELECT id,score FROM students WHERE id = 10"}'
    Assert-Case 'v63-cost-requester-update-kept' (Post-Json '/sql' $f) '"rows":["10,93"]'
    $f = Write-Case 'v63-cost-q20.json' '{"sql":"SELECT id,score FROM students WHERE id = 20"}'
    Assert-Case 'v63-cost-victim-update-undone' (Post-Json '/sql' $f) '"rows":["20,81"]'

    # ---- E1. 崩溃恢复：提交的删除持久、未提交的删除按行还原、空闲槽复用继续可用 ----
    $v63cdb = Join-Path $tmp 'v63crash.csdb'
    & $exe $ccsv import $v63cdb | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'v63crash 导入失败' }
    Start-HealthyServe $v63cdb
    $f = Write-Case 'v63c-k1.json' '{"sql":"BEGIN","session":"ck1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63c-u40.json' '{"sql":"UPDATE students SET score = 141 WHERE id = 40","session":"ck1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63c-c1.json' '{"sql":"COMMIT","session":"ck1"}'
    Assert-Case 'v63-crash-commit-k1' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63c-k3.json' '{"sql":"BEGIN","session":"ck3"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63c-d42.json' '{"sql":"DELETE FROM students WHERE id = 42","session":"ck3"}'
    Assert-Case 'v63-crash-committed-delete' (Post-Json '/sql' $f) '已删除 1 行'
    $f = Write-Case 'v63c-c3.json' '{"sql":"COMMIT","session":"ck3"}'
    Assert-Case 'v63-crash-commit-k3' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63c-k2.json' '{"sql":"BEGIN","session":"ck2"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63c-d41.json' '{"sql":"DELETE FROM students WHERE id = 41","session":"ck2"}'
    Assert-Case 'v63-crash-uncommitted-delete' (Post-Json '/sql' $f) '已删除 1 行'
    Stop-Process -Id $proc.Id -Force
    Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    $proc = $null
    Start-HealthyServe $v63cdb
    $f = Write-Case 'v63c-q40.json' '{"sql":"SELECT id,score FROM students WHERE id = 40"}'
    Assert-Case 'v63-crash-keeps-committed-update' (Post-Json '/sql' $f) '"rows":["40,141"]'
    $f = Write-Case 'v63c-q41.json' '{"sql":"SELECT id,student_no,name,score FROM students WHERE id = 41"}'
    Assert-Case 'v63-crash-undoes-uncommitted-delete' (Post-Json '/sql' $f) '"rows":["41,S41,n41,60"]'
    $f = Write-Case 'v63c-q42.json' '{"sql":"SELECT id FROM students WHERE id = 42"}'
    Assert-Case 'v63-crash-keeps-committed-delete' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'v63c-ins900.json' '{"sql":"INSERT INTO students VALUES (900, ''S900'', ''n900'', ''1'', 20, ''m'', ''g'', ''c'', 60, ''e900@x.com'', ''138'')"}'
    Assert-Case 'v63-crash-free-slot-survives' (Post-Json '/sql' $f) '复用空闲槽'
    $f = Write-Case 'v63c-q900.json' '{"sql":"SELECT id,student_no FROM students WHERE id = 900"}'
    Assert-Case 'v63-crash-reinsert-visible' (Post-Json '/sql' $f) '"rows":["900,S900"]'

    # ---- E2. 页帧认领：w2 删 id5 挂起等索引锁（尚未落 redo 的墓碑在页帧里），
    #          w3 改同页 id6 触发认领把墓碑按 w2 归属写出；w3 提交、w2 崩溃未提交 ----
    $v63pdb = Join-Path $tmp 'v63claim.csdb'
    & $exe $ccsv import $v63pdb | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'v63claim 导入失败' }
    Start-HealthyServe $v63pdb
    $f = Write-Case 'v63p-w1b.json' '{"sql":"BEGIN","session":"cw1"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63p-w1s.json' '{"sql":"SELECT id,score FROM students WHERE id = 150","session":"cw1"}'
    Assert-Case 'v63-claim-w1-holds-index-s' (Post-Json '/sql' $f) '"rows":["150,60"]'
    $f = Write-Case 'v63p-w2b.json' '{"sql":"BEGIN","session":"cw2"}'
    Post-Json '/sql' $f | Out-Null
    $fd5 = Write-Case 'v63p-w2d.json' '{"sql":"DELETE FROM students WHERE id = 5","session":"cw2"}'
    $outW2 = Join-Path $tmp 'v63p-w2.resp'
    $pW2 = Start-BgJson '/sql' $fd5 $outW2
    Start-Sleep -Milliseconds 220
    $f = Write-Case 'v63p-w3b.json' '{"sql":"BEGIN","session":"cw3"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'v63p-w3u.json' '{"sql":"UPDATE students SET score = 151 WHERE id = 6","session":"cw3"}'
    Assert-Case 'v63-claim-w3-updates-same-page' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63p-w3c.json' '{"sql":"COMMIT","session":"cw3"}'
    Assert-Case 'v63-claim-w3-commit' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'v63p-w1r.json' '{"sql":"ROLLBACK","session":"cw1"}'
    Assert-Case 'v63-claim-w1-release-index-s' (Post-Json '/sql' $f) '"ok":1'
    $rW2 = Wait-BgJson $pW2 $outW2 3000
    Assert-Case 'v63-claim-w2-delete-finishes' $rW2 '已删除 1 行'
    Stop-Process -Id $proc.Id -Force
    Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    $proc = $null
    Start-HealthyServe $v63pdb
    $f = Write-Case 'v63p-q6.json' '{"sql":"SELECT id,score FROM students WHERE id = 6"}'
    Assert-Case 'v63-claim-keeps-committed-same-page-row' (Post-Json '/sql' $f) '"rows":["6,151"]'
    $f = Write-Case 'v63p-q5.json' '{"sql":"SELECT id,student_no,name,score FROM students WHERE id = 5"}'
    Assert-Case 'v63-claim-undoes-uncommitted-delete' (Post-Json '/sql' $f) '"rows":["5,S5,n5,60"]'

    # (13) v7.0 第 1/2 步：统一行视图（学生表/通用表共用执行器）+ 通用表主键 B+ 树索引
    $f = Write-Case 'gt-create.json' '{"sql":"CREATE TABLE gt (id int, name varchar(10), age int, score decimal(4,1))"}'
    Assert-Case 'gt-create' (Post-Json '/sql' $f) '已创建表 gt（4 列'
    $f = Write-Case 'gt-bad-id-varchar.json' '{"sql":"CREATE TABLE gt_bad1 (id varchar(4), name varchar(8))"}'
    Assert-Case 'gt-id-must-be-int-varchar' (Post-Json '/sql' $f) '主键列 id 必须是 int 类型'
    $f = Write-Case 'gt-bad-id-date.json' '{"sql":"CREATE TABLE gt_bad2 (name varchar(4), id date)"}'
    Assert-Case 'gt-id-must-be-int-date' (Post-Json '/sql' $f) '主键列 id 必须是 int 类型'
    $f = Write-Case 'gt-nopk-create.json' '{"sql":"CREATE TABLE gt_nopk (name varchar(8), age int)"}'
    Assert-Case 'gt-create-without-pk' (Post-Json '/sql' $f) '已创建表 gt_nopk'
    $f = Write-Case 'gt-ins1.json' '{"sql":"INSERT INTO gt VALUES (1, ''alice'', 20, 90.5)"}'
    Assert-Case 'gt-insert-1' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'gt-ins2.json' '{"sql":"INSERT INTO gt VALUES (2, ''bob'', 21, 80)"}'
    Assert-Case 'gt-insert-2' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'gt-ins3.json' '{"sql":"INSERT INTO gt VALUES (3, NULL, NULL, 70)"}'
    Assert-Case 'gt-insert-3-null' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'gt-dup.json' '{"sql":"INSERT INTO gt VALUES (1, ''dup'', 22, 60)"}'
    Assert-Case 'gt-pk-duplicate-rejected' (Post-Json '/sql' $f) '主键已存在: 1'
    $f = Write-Case 'gt-null.json' '{"sql":"INSERT INTO gt VALUES (NULL, ''x'', 22, 60)"}'
    Assert-Case 'gt-pk-null-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'gt-zero.json' '{"sql":"INSERT INTO gt VALUES (0, ''x'', 22, 60)"}'
    Assert-Case 'gt-pk-zero-rejected' (Post-Json '/sql' $f) '主键列 id 必须为正整数'
    $f = Write-Case 'gt-neg.json' '{"sql":"INSERT INTO gt VALUES (-5, ''x'', 22, 60)"}'
    Assert-Case 'gt-pk-negative-rejected' (Post-Json '/sql' $f) '主键列 id 必须为正整数'
    $f = Write-Case 'gt-select-all.json' '{"sql":"SELECT * FROM gt"}'
    Assert-Case 'gt-select-all-through-rowview' (Post-Json '/sql' $f) '"rows":["1,alice,20,90.5","2,bob,21,80.0","3,,,70.0"]'
    $f = Write-Case 'gt-select-cols.json' '{"sql":"SELECT * FROM gt"}'
    Assert-Case 'gt-select-columns' (Post-Json '/sql' $f) '"columns":["id","name","age","score"]'
    $f = Write-Case 'gt-point.json' '{"sql":"SELECT * FROM gt WHERE id = 2"}'
    Assert-Case 'gt-pk-point-lookup' (Post-Json '/sql' $f) '"rows":["2,bob,21,80.0"]'
    $f = Write-Case 'gt-range.json' '{"sql":"SELECT * FROM gt WHERE id BETWEEN 1 AND 2"}'
    Assert-Case 'gt-pk-range-scan' (Post-Json '/sql' $f) '"count":2'
    $f = Write-Case 'gt-ge-limit.json' '{"sql":"SELECT * FROM gt WHERE id >= 2 LIMIT 1"}'
    Assert-Case 'gt-pk-ge-limit' (Post-Json '/sql' $f) '"rows":["2,bob,21,80.0"]'
    $f = Write-Case 'gt-order-desc.json' '{"sql":"SELECT * FROM gt ORDER BY id DESC"}'
    Assert-Case 'gt-order-by-pk-desc' (Post-Json '/sql' $f) '"rows":["3,,,70.0","2,bob,21,80.0","1,alice,20,90.5"]'
    $f = Write-Case 'gt-limit.json' '{"sql":"SELECT * FROM gt LIMIT 2"}'
    Assert-Case 'gt-limit' (Post-Json '/sql' $f) '"count":2'
    $f = Write-Case 'gt-miss.json' '{"sql":"SELECT * FROM gt WHERE id = 99"}'
    Assert-Case 'gt-point-miss' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'gt-explain.json' '{"sql":"EXPLAIN SELECT * FROM gt WHERE id = 2"}'
    Assert-Case 'gt-explain-uses-pk-index' (Post-Json '/sql' $f) 'INDEX point lookup on primary key (id = 2)'
    $f = Write-Case 'gt-proj.json' '{"sql":"SELECT name FROM gt"}'
    Assert-Case 'gt-projection-name' (Post-Json '/sql' $f) '"rows":["alice","bob",""]'
    $f = Write-Case 'gt-agg.json' '{"sql":"SELECT COUNT(*) FROM gt"}'
    Assert-Case 'gt-aggregate-count' (Post-Json '/sql' $f) '"rows":["3"]'
    $f = Write-Case 'gt-filter.json' '{"sql":"SELECT * FROM gt WHERE age > 20"}'
    Assert-Case 'gt-filter-age' (Post-Json '/sql' $f) '"rows":["2,bob,21,80.0"]'
    # v7.0 第 4 步起通用表 UPDATE/DELETE 已支持（原 gt-unsup-* 改为正向断言；用临时行 9 验证，保持 id=2 供后续断言）
    $f = Write-Case 'gt-upd-pre.json' '{"sql":"INSERT INTO gt VALUES (9, ''tmp'', 30, 55.5)"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'gt-upd.json' '{"sql":"UPDATE gt SET name = ''zz'' WHERE id = 9"}'
    Assert-Case 'gt-update' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'gt-upd-q9.json' '{"sql":"SELECT * FROM gt WHERE id = 9"}'
    Assert-Case 'gt-update-visible' (Post-Json '/sql' $f) '"rows":["9,zz,30,55.5"]'
    $f = Write-Case 'gt-del.json' '{"sql":"DELETE FROM gt WHERE id = 9"}'
    Assert-Case 'gt-delete' (Post-Json '/sql' $f) '已删除 1 行'
    $f = Write-Case 'gt-del-q9.json' '{"sql":"SELECT * FROM gt WHERE id = 9"}'
    Assert-Case 'gt-delete-removes-row-and-pk' (Post-Json '/sql' $f) '未找到该 ID 的行'
    # 事务内通用表 INSERT：回滚/提交都覆盖主键索引页
    $f = Write-Case 'gt-t-begin.json' '{"sql":"BEGIN","session":"gtT"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'gt-t-ins.json' '{"sql":"INSERT INTO gt VALUES (10, ''tmp'', 30, 55.5)","session":"gtT"}'
    Assert-Case 'gt-txn-insert' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'gt-t-ins-dup.json' '{"sql":"INSERT INTO gt VALUES (10, ''tmp2'', 31, 66.5)","session":"gtT"}'
    Assert-Case 'gt-txn-pk-dup-in-txn' (Post-Json '/sql' $f) '主键已存在: 10'
    $f = Write-Case 'gt-t-q10.json' '{"sql":"SELECT * FROM gt WHERE id = 10","session":"gtT"}'
    Assert-Case 'gt-txn-insert-visible-in-txn' (Post-Json '/sql' $f) '"rows":["10,tmp,30,55.5"]'
    $f = Write-Case 'gt-t-rb.json' '{"sql":"ROLLBACK","session":"gtT"}'
    Assert-Case 'gt-txn-rollback' (Post-Json '/sql' $f) '已回滚'
    $f = Write-Case 'gt-t-q10b.json' '{"sql":"SELECT * FROM gt WHERE id = 10"}'
    Assert-Case 'gt-txn-rollback-removes-index-entry' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'gt-t2-begin.json' '{"sql":"BEGIN","session":"gtT"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'gt-t2-ins.json' '{"sql":"INSERT INTO gt VALUES (11, ''keep'', 31, 66.5)","session":"gtT"}'
    Assert-Case 'gt-txn-insert2' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'gt-t2-c.json' '{"sql":"COMMIT","session":"gtT"}'
    Assert-Case 'gt-txn-commit' (Post-Json '/sql' $f) '已提交'
    $f = Write-Case 'gt-t2-q11.json' '{"sql":"SELECT * FROM gt WHERE id = 11"}'
    Assert-Case 'gt-txn-commit-keeps-row' (Post-Json '/sql' $f) '"rows":["11,keep,31,66.5"]'
    # 主键列不在第一列：执行期按列名解析到真正的主键列
    $f = Write-Case 'gt2-create.json' '{"sql":"CREATE TABLE gt2 (name varchar(8), id int, score decimal(3,0))"}'
    Assert-Case 'gt2-create' (Post-Json '/sql' $f) '已创建表 gt2（3 列'
    $f = Write-Case 'gt2-ins1.json' '{"sql":"INSERT INTO gt2 VALUES (''aa'', 2, 88)"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'gt2-ins2.json' '{"sql":"INSERT INTO gt2 VALUES (''bb'', 1, 77)"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'gt2-point.json' '{"sql":"SELECT * FROM gt2 WHERE id = 2"}'
    Assert-Case 'gt2-pk-not-first-column-point' (Post-Json '/sql' $f) '"rows":["aa,2,88"]'
    $f = Write-Case 'gt2-order.json' '{"sql":"SELECT * FROM gt2 ORDER BY id DESC"}'
    Assert-Case 'gt2-pk-not-first-column-order' (Post-Json '/sql' $f) '"rows":["aa,2,88","bb,1,77"]'
    # 无主键通用表：仍可全表扫描 / INSERT，但不能按 id 查
    $f = Write-Case 'gt-nopk-ins.json' '{"sql":"INSERT INTO gt_nopk VALUES (''x'', 1)"}'
    Assert-Case 'gt-nopk-insert' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'gt-nopk-sel.json' '{"sql":"SELECT * FROM gt_nopk"}'
    Assert-Case 'gt-nopk-select-all' (Post-Json '/sql' $f) '"rows":["x,1"]'
    $f = Write-Case 'gt-nopk-point.json' '{"sql":"SELECT * FROM gt_nopk WHERE id = 1"}'
    Assert-Case 'gt-nopk-point-rejected' (Post-Json '/sql' $f) '"ok":0'
    # 大表：260 行触发单叶 B+ 树分裂为 2 层（根内部页 + 左右叶页）
    $f = Write-Case 'gtb-create.json' '{"sql":"CREATE TABLE gt_big (id int, v varchar(4))"}'
    Assert-Case 'gt-big-create' (Post-Json '/sql' $f) '已创建表 gt_big'
    $bigOk = $true
    for ($i = 1; $i -le 260; $i++) {
        $f = Write-Case ("gtb-i$i.json") ('{"sql":"INSERT INTO gt_big VALUES (' + $i + ', ''v' + $i + ''')"}')
        $rb = Post-Json '/sql' $f
        if ($rb -notlike '*"ok":1*') { throw "gt_big 第 $i 行插入失败: $rb" }
    }
    $script:passed++
    Write-Host "PASS [gt-big-insert-260-rows]"
    $f = Write-Case 'gtb-q1.json' '{"sql":"SELECT * FROM gt_big WHERE id = 1"}'
    Assert-Case 'gt-big-split-point-leaf1' (Post-Json '/sql' $f) '"rows":["1,v1"]'
    $f = Write-Case 'gtb-q130.json' '{"sql":"SELECT * FROM gt_big WHERE id = 130"}'
    Assert-Case 'gt-big-split-point-mid' (Post-Json '/sql' $f) '"rows":["130,v130"]'
    $f = Write-Case 'gtb-q260.json' '{"sql":"SELECT * FROM gt_big WHERE id = 260"}'
    Assert-Case 'gt-big-split-point-leaf2' (Post-Json '/sql' $f) '"rows":["260,v260"]'
    $f = Write-Case 'gtb-range.json' '{"sql":"SELECT * FROM gt_big WHERE id BETWEEN 100 AND 110"}'
    Assert-Case 'gt-big-split-range-11' (Post-Json '/sql' $f) '"count":11'
    $f = Write-Case 'gtb-order.json' '{"sql":"SELECT * FROM gt_big WHERE id BETWEEN 250 AND 260 ORDER BY id DESC LIMIT 3"}'
    Assert-Case 'gt-big-split-range-order-limit' (Post-Json '/sql' $f) '"rows":["260,v260","259,v259","258,v258"]'
    # 重建索引：通用表按主键列重建；无主键表报错；重建后点查/范围查仍正确
    Stop-Process -Id $proc.Id -Force
    Wait-Process -Id $proc.Id -Timeout 5 -ErrorAction SilentlyContinue
    $proc = $null
    # 子进程会向 stderr 输出恢复日志，PS7 下 2>&1 + Stop 会把 stderr 当成终止错误，临时放宽
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $idxOut = (& $exe $v63pdb index gt_big 2>&1 | Out-String)
    $idxNoPk = (& $exe $v63pdb index gt_nopk 2>&1 | Out-String)
    $ErrorActionPreference = $prevEap
    Assert-Case 'gt-index-rebuild-ok' $idxOut '索引已重建'
    Assert-Case 'gt-index-rebuild-requires-pk' $idxNoPk '没有 int 类型的主键列 id'
    Start-HealthyServe $v63pdb
    $f = Write-Case 'gtb-q130b.json' '{"sql":"SELECT * FROM gt_big WHERE id = 130"}'
    Assert-Case 'gt-index-rebuilt-point' (Post-Json '/sql' $f) '"rows":["130,v130"]'
    $f = Write-Case 'gtb-rangeb.json' '{"sql":"SELECT * FROM gt_big WHERE id BETWEEN 100 AND 110"}'
    Assert-Case 'gt-index-rebuilt-range' (Post-Json '/sql' $f) '"count":11'
    $f = Write-Case 'gt-q2b.json' '{"sql":"SELECT * FROM gt WHERE id = 2"}'
    Assert-Case 'gt-index-rebuild-other-table-untouched' (Post-Json '/sql' $f) '"rows":["2,bob,21,80.0"]'
    # DROP 通用表：数据页/索引树/元数据页回收，表不可再查
    $f = Write-Case 'gt-drop.json' '{"sql":"DROP TABLE gt"}'
    Assert-Case 'gt-drop' (Post-Json '/sql' $f) '已删除表 gt'
    $f = Write-Case 'gt-after-drop.json' '{"sql":"SELECT * FROM gt WHERE id = 1"}'
    Assert-Case 'gt-dropped-not-queryable' (Post-Json '/sql' $f) '"ok":0'

    # (14) v7.0 第 3 步：解析器列名延迟到执行期按表 schema 解析，通用表列投影 / 任意列 WHERE/LIKE /
    # 聚合 / GROUP BY / HAVING / 多列 ORDER BY / GraphQL 通用字段投影全部放开
    $f = Write-Case 'q3-create.json' '{"sql":"CREATE TABLE q3 (id int, name varchar(12), age int, score decimal(5,1), major varchar(8))"}'
    Assert-Case 'q3-create' (Post-Json '/sql' $f) '已创建表 q3'
    $q3Rows = @(
        '{"sql":"INSERT INTO q3 VALUES (1, ''alice'', 20, 90.5, ''m'')"}',
        '{"sql":"INSERT INTO q3 VALUES (2, ''bob'', 21, 80.0, ''m'')"}',
        '{"sql":"INSERT INTO q3 VALUES (3, ''carol'', 20, 75.5, ''g'')"}',
        '{"sql":"INSERT INTO q3 VALUES (4, ''dave'', 22, NULL, ''g'')"}',
        '{"sql":"INSERT INTO q3 VALUES (5, ''eve'', 21, 88.0, ''m'')"}'
    )
    $qi = 0
    foreach ($body in $q3Rows) {
        $qi++
        $f = Write-Case ("q3-ins-$qi.json") $body
        Assert-Case "q3-insert-$qi" (Post-Json '/sql' $f) '"ok":1'
    }
    # 列投影（含列顺序与 id 点查组合）
    $f = Write-Case 'q3-proj.json' '{"sql":"SELECT name, age FROM q3 ORDER BY id"}'
    $q3 = Post-Json '/sql' $f
    Assert-Case 'q3-projection-columns' $q3 '"columns":["name","age"]'
    Assert-Case 'q3-projection-rows' $q3 '"rows":["alice,20","bob,21","carol,20","dave,22","eve,21"]'
    $f = Write-Case 'q3-proj-point.json' '{"sql":"SELECT score, id FROM q3 WHERE id = 1"}'
    Assert-Case 'q3-projection-on-point-lookup' (Post-Json '/sql' $f) '"rows":["90.5,1"]'
    $f = Write-Case 'q3-proj-null.json' '{"sql":"SELECT name, score FROM q3 WHERE id = 4"}'
    Assert-Case 'q3-projection-null-field' (Post-Json '/sql' $f) '"rows":["dave,"]'
    # 任意列 WHERE / LIKE（整型、文本、decimal 数值比较，NULL 不匹配）
    $f = Write-Case 'q3-flt-age.json' '{"sql":"SELECT name FROM q3 WHERE age = 20 ORDER BY name DESC"}'
    $q3 = Post-Json '/sql' $f
    Assert-Case 'q3-filter-int-columns' $q3 '"columns":["name"]'
    Assert-Case 'q3-filter-int-rows' $q3 '"rows":["carol","alice"]'
    $f = Write-Case 'q3-flt-score-ge.json' '{"sql":"SELECT id FROM q3 WHERE score >= 80 ORDER BY id"}'
    Assert-Case 'q3-filter-decimal-ge' (Post-Json '/sql' $f) '"rows":["1","2","5"]'
    $f = Write-Case 'q3-flt-score-gt9.json' '{"sql":"SELECT id FROM q3 WHERE score > 9 ORDER BY id"}'
    Assert-Case 'q3-filter-decimal-numeric-not-lex' (Post-Json '/sql' $f) '"rows":["1","2","3","5"]'
    $f = Write-Case 'q3-flt-like-prefix.json' '{"sql":"SELECT id FROM q3 WHERE name LIKE ''a%''"}'
    Assert-Case 'q3-filter-like-prefix' (Post-Json '/sql' $f) '"rows":["1"]'
    $f = Write-Case 'q3-flt-like-under.json' '{"sql":"SELECT id FROM q3 WHERE name LIKE ''_ob''"}'
    Assert-Case 'q3-filter-like-underscore' (Post-Json '/sql' $f) '"rows":["2"]'
    $f = Write-Case 'q3-flt-text-gt.json' '{"sql":"SELECT id FROM q3 WHERE name > ''c'' ORDER BY id"}'
    Assert-Case 'q3-filter-text-gt' (Post-Json '/sql' $f) '"rows":["3","4","5"]'
    $f = Write-Case 'q3-flt-null.json' '{"sql":"SELECT COUNT(*) FROM q3 WHERE score > 0"}'
    Assert-Case 'q3-filter-null-excluded' (Post-Json '/sql' $f) '"rows":["4"]'
    $f = Write-Case 'q3-flt-and-like.json' '{"sql":"SELECT id FROM q3 WHERE age >= 20 AND name LIKE ''%e'' ORDER BY id"}'
    Assert-Case 'q3-filter-and-like' (Post-Json '/sql' $f) '"rows":["1","4","5"]'
    $f = Write-Case 'q3-flt-or.json' '{"sql":"SELECT id FROM q3 WHERE age = 22 OR name = ''bob'' ORDER BY id"}'
    Assert-Case 'q3-filter-or' (Post-Json '/sql' $f) '"rows":["2","4"]'
    $f = Write-Case 'q3-flt-range-and.json' '{"sql":"SELECT id FROM q3 WHERE id BETWEEN 1 AND 3 AND age = 20 ORDER BY id"}'
    Assert-Case 'q3-filter-range-and' (Post-Json '/sql' $f) '"rows":["1","3"]'
    # 延迟解析的类型校验
    $f = Write-Case 'q3-bad-where.json' '{"sql":"SELECT id FROM q3 WHERE bogus = 1"}'
    Assert-Case 'q3-where-unknown-column' (Post-Json '/sql' $f) '未知列 bogus'
    $f = Write-Case 'q3-bad-and.json' '{"sql":"SELECT id FROM q3 WHERE age = 20 AND bogus = 1"}'
    Assert-Case 'q3-and-unknown-column' (Post-Json '/sql' $f) '未知列 bogus'
    $f = Write-Case 'q3-like-int.json' '{"sql":"SELECT id FROM q3 WHERE age LIKE ''2%''"}'
    Assert-Case 'q3-like-on-int-rejected' (Post-Json '/sql' $f) 'LIKE 只支持文本列'
    $f = Write-Case 'q3-like-dec.json' '{"sql":"SELECT id FROM q3 WHERE score LIKE ''9%''"}'
    Assert-Case 'q3-like-on-decimal-rejected' (Post-Json '/sql' $f) 'LIKE 只支持文本列'
    $f = Write-Case 'q3-int-str.json' '{"sql":"SELECT id FROM q3 WHERE age = ''20''"}'
    Assert-Case 'q3-int-needs-numeric-literal' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'q3-sum-text.json' '{"sql":"SELECT SUM(name) FROM q3"}'
    Assert-Case 'q3-sum-text-rejected' (Post-Json '/sql' $f) 'SUM/AVG 只支持数值列'
    $f = Write-Case 'q3-bad-proj.json' '{"sql":"SELECT bogus FROM q3"}'
    Assert-Case 'q3-projection-unknown-column' (Post-Json '/sql' $f) '未知列 bogus'
    # 多列 ORDER BY（每列独立 ASC/DESC）
    $f = Write-Case 'q3-ord-multi.json' '{"sql":"SELECT id, age, score FROM q3 WHERE score > 0 ORDER BY age DESC, score ASC"}'
    Assert-Case 'q3-order-multi-mixed' (Post-Json '/sql' $f) '"rows":["2,21,80.0","5,21,88.0","3,20,75.5","1,20,90.5"]'
    $f = Write-Case 'q3-ord-multi3.json' '{"sql":"SELECT id, major, age FROM q3 ORDER BY major ASC, age DESC, id ASC"}'
    Assert-Case 'q3-order-three-columns' (Post-Json '/sql' $f) '"rows":["4,g,22","3,g,20","2,m,21","5,m,21","1,m,20"]'
    $f = Write-Case 'q3-ord-range.json' '{"sql":"SELECT id FROM q3 WHERE id BETWEEN 1 AND 4 ORDER BY age ASC, id DESC"}'
    Assert-Case 'q3-order-on-range-scan' (Post-Json '/sql' $f) '"rows":["3","1","2","4"]'
    $f = Write-Case 'q3-ord-bad.json' '{"sql":"SELECT id FROM q3 ORDER BY age ASC, bogus DESC"}'
    Assert-Case 'q3-order-unknown-second-column' (Post-Json '/sql' $f) '未知列 bogus'
    $f = Write-Case 'q3-ord-explain.json' '{"sql":"EXPLAIN SELECT id FROM q3 ORDER BY age DESC, name ASC"}'
    Assert-Case 'q3-order-multi-explain' (Post-Json '/sql' $f) 'ORDER BY age DESC, name ASC'
    # 聚合（NULL 不参与 COUNT(col)/SUM/AVG/MIN/MAX；decimal 按数值聚合）
    $f = Write-Case 'q3-agg.json' '{"sql":"SELECT COUNT(*), COUNT(score), AVG(age), SUM(score), MIN(score), MAX(score) FROM q3"}'
    $q3 = Post-Json '/sql' $f
    Assert-Case 'q3-agg-columns' $q3 '"columns":["COUNT(*)","COUNT(score)","AVG(age)","SUM(score)","MIN(score)","MAX(score)"]'
    Assert-Case 'q3-agg-values' $q3 '"rows":["5,4,20.80,334.00,75.5,90.5"]'
    $f = Write-Case 'q3-agg-text.json' '{"sql":"SELECT MIN(name), MAX(name) FROM q3"}'
    Assert-Case 'q3-agg-minmax-text' (Post-Json '/sql' $f) '"rows":["alice,eve"]'
    $f = Write-Case 'q3-agg-empty.json' '{"sql":"SELECT COUNT(*), SUM(score), AVG(score) FROM q3 WHERE name LIKE ''z%''"}'
    Assert-Case 'q3-agg-empty-set' (Post-Json '/sql' $f) '"rows":["0,,"]'
    $f = Write-Case 'q3-agg-having-text.json' '{"sql":"SELECT MIN(name), MAX(name) FROM q3 HAVING MAX(name) > ''c''"}'
    Assert-Case 'q3-agg-having-text' (Post-Json '/sql' $f) '"rows":["alice,eve"]'
    # GROUP BY / HAVING（通用表）
    $f = Write-Case 'q3-grp-count.json' '{"sql":"SELECT age, COUNT(*) FROM q3 GROUP BY age ORDER BY age"}'
    $q3 = Post-Json '/sql' $f
    Assert-Case 'q3-group-columns' $q3 '"columns":["age","COUNT(*)"]'
    Assert-Case 'q3-group-count' $q3 '"rows":["20,2","21,2","22,1"]'
    $f = Write-Case 'q3-grp-avg.json' '{"sql":"SELECT major, COUNT(*), AVG(score) FROM q3 GROUP BY major ORDER BY major"}'
    Assert-Case 'q3-group-avg-decimal-null' (Post-Json '/sql' $f) '"rows":["g,2,75.50","m,3,86.17"]'
    $f = Write-Case 'q3-grp-sum.json' '{"sql":"SELECT major, SUM(score) FROM q3 GROUP BY major ORDER BY major"}'
    Assert-Case 'q3-group-sum-decimal' (Post-Json '/sql' $f) '"rows":["g,75.50","m,258.50"]'
    $f = Write-Case 'q3-grp-having-count.json' '{"sql":"SELECT age, COUNT(*) FROM q3 GROUP BY age HAVING COUNT(*) >= 2 ORDER BY age DESC"}'
    Assert-Case 'q3-group-having-count' (Post-Json '/sql' $f) '"rows":["21,2","20,2"]'
    $f = Write-Case 'q3-grp-having-avg.json' '{"sql":"SELECT major, COUNT(*) FROM q3 GROUP BY major HAVING AVG(score) > 80"}'
    Assert-Case 'q3-group-having-avg-decimal' (Post-Json '/sql' $f) '"rows":["m,3"]'
    $f = Write-Case 'q3-grp-where.json' '{"sql":"SELECT major, COUNT(*) FROM q3 WHERE age = 20 GROUP BY major ORDER BY major"}'
    Assert-Case 'q3-group-where-filter' (Post-Json '/sql' $f) '"rows":["g,1","m,1"]'
    $f = Write-Case 'q3-grp-order-multi.json' '{"sql":"SELECT age, COUNT(*), AVG(score) FROM q3 GROUP BY age ORDER BY COUNT(*) DESC, age ASC"}'
    Assert-Case 'q3-group-order-multi' (Post-Json '/sql' $f) '"rows":["20,2,83.00","21,2,84.00","22,1,"]'
    $f = Write-Case 'q3-grp-order-sum.json' '{"sql":"SELECT major, COUNT(*), SUM(score) FROM q3 GROUP BY major ORDER BY SUM(score) DESC, major ASC"}'
    Assert-Case 'q3-group-order-agg-decimal' (Post-Json '/sql' $f) '"rows":["m,3,258.50","g,2,75.50"]'
    $f = Write-Case 'q3-grp-order-mixed.json' '{"sql":"SELECT age, COUNT(*) FROM q3 GROUP BY age ORDER BY COUNT(*) DESC, age DESC"}'
    Assert-Case 'q3-group-order-two-keys-desc' (Post-Json '/sql' $f) '"rows":["21,2","20,2","22,1"]'
    $f = Write-Case 'q3-grp-order-limit.json' '{"sql":"SELECT major, COUNT(*) FROM q3 GROUP BY major ORDER BY COUNT(*) DESC LIMIT 1"}'
    Assert-Case 'q3-group-order-before-limit' (Post-Json '/sql' $f) '"rows":["m,3"]'
    $f = Write-Case 'q3-having-nogroup.json' '{"sql":"SELECT AVG(score) FROM q3 HAVING AVG(score) > 80"}'
    Assert-Case 'q3-having-no-group-decimal' (Post-Json '/sql' $f) '"rows":["83.50"]'
    $f = Write-Case 'q3-grp-badcol.json' '{"sql":"SELECT name, COUNT(*) FROM q3 GROUP BY age"}'
    Assert-Case 'q3-group-non-key-column-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'q3-grp-badorder.json' '{"sql":"SELECT age, COUNT(*) FROM q3 GROUP BY age ORDER BY SUM(age)"}'
    Assert-Case 'q3-group-order-unselected-agg-rejected' (Post-Json '/sql' $f) '"ok":0'
    $f = Write-Case 'q3-distinct-order.json' '{"sql":"SELECT DISTINCT age FROM q3 ORDER BY age DESC LIMIT 2"}'
    Assert-Case 'q3-distinct-order-limit' (Post-Json '/sql' $f) '"rows":["22","21"]'
    # EXPLAIN 通用表（延迟解析后的列名/类型）
    $f = Write-Case 'q3-exp-filter.json' '{"sql":"EXPLAIN SELECT name FROM q3 WHERE age >= 20 ORDER BY age DESC, name ASC"}'
    $q3 = Post-Json '/sql' $f
    Assert-Case 'q3-explain-filter' $q3 'SCAN filter on age >= 20'
    Assert-Case 'q3-explain-project' $q3 'PROJECT name'
    Assert-Case 'q3-explain-order-multi' $q3 'ORDER BY age DESC, name ASC'
    $f = Write-Case 'q3-exp-group.json' '{"sql":"EXPLAIN SELECT age, COUNT(*) FROM q3 GROUP BY age HAVING COUNT(*) > 1 ORDER BY COUNT(*) DESC, age ASC"}'
    $q3 = Post-Json '/sql' $f
    Assert-Case 'q3-explain-group' $q3 'GROUP BY age'
    Assert-Case 'q3-explain-having' $q3 'HAVING COUNT(*) > 1'
    Assert-Case 'q3-explain-group-order' $q3 'ORDER BY COUNT(*) DESC, age ASC'
    $f = Write-Case 'q3-exp-decimal.json' '{"sql":"EXPLAIN SELECT id FROM q3 WHERE score > 80"}'
    Assert-Case 'q3-explain-decimal-filter' (Post-Json '/sql' $f) 'SCAN filter on score > 80'
    # 列名/列下标上限 11 -> 16：16 列通用表投影/过滤/聚合/GraphQL
    $f = Write-Case 'wide-create.json' '{"sql":"CREATE TABLE wide (c1 int, c2 int, c3 int, c4 int, c5 int, c6 int, c7 int, c8 int, c9 int, c10 int, c11 int, c12 int, c13 int, c14 int, c15 int, c16 varchar(4))"}'
    Assert-Case 'wide-create-16-columns' (Post-Json '/sql' $f) '已创建表 wide（16 列'
    $f = Write-Case 'wide-ins.json' '{"sql":"INSERT INTO wide VALUES (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,''x'')"}'
    Assert-Case 'wide-insert-16-values' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'wide-proj.json' '{"sql":"SELECT c16, c15, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12, c13, c14 FROM wide ORDER BY c15 DESC, c1 ASC"}'
    $q3 = Post-Json '/sql' $f
    Assert-Case 'wide-projection-16-columns' $q3 '"columns":["c16","c15","c1","c2","c3","c4","c5","c6","c7","c8","c9","c10","c11","c12","c13","c14"]'
    Assert-Case 'wide-projection-16-values' $q3 '"rows":["x,15,1,2,3,4,5,6,7,8,9,10,11,12,13,14"]'
    $f = Write-Case 'wide-filter.json' '{"sql":"SELECT c16 FROM wide WHERE c16 = ''x''"}'
    Assert-Case 'wide-filter-last-column' (Post-Json '/sql' $f) '"rows":["x"]'
    $f = Write-Case 'wide-agg.json' '{"sql":"SELECT COUNT(*), SUM(c15), MAX(c14) FROM wide"}'
    Assert-Case 'wide-aggregate-high-column' (Post-Json '/sql' $f) '"rows":["1,15,14"]'
    # 无主键通用表也能列投影/过滤
    $f = Write-Case 'gt-nopk-proj.json' '{"sql":"SELECT name, age FROM gt_nopk WHERE age = 1"}'
    Assert-Case 'gt-nopk-projection-filter' (Post-Json '/sql' $f) '"rows":["x,1"]'
    $f = Write-Case 'gt-nopk-like.json' '{"sql":"SELECT name FROM gt_nopk WHERE name LIKE ''x%''"}'
    Assert-Case 'gt-nopk-like' (Post-Json '/sql' $f) '"rows":["x"]'
    # GraphQL 通用表字段投影（解析期只收字段名，执行期按表 schema 校验并投影）
    $f = Write-Case 'gql-q3-all.json' '{"query":"{ q3 { id name score } }"}'
    $gq = Post-Json '/graphql' $f
    Assert-Case 'gql-generic-projection' $gq '"name":"alice"'
    Assert-Case 'gql-generic-decimal-string' $gq '"score":"90.5"'
    Assert-Case 'gql-generic-null-field' $gq '"score":null'
    $f = Write-Case 'gql-q3-id.json' '{"query":"{ q3(id: 3) { name score } }"}'
    Assert-Case 'gql-generic-point-projection' (Post-Json '/graphql' $f) '"name":"carol"'
    $f = Write-Case 'gql-q3-range.json' '{"query":"{ q3(minId: 4, maxId: 5) { id name } }"}'
    $gq = Post-Json '/graphql' $f
    Assert-Case 'gql-generic-range-first' $gq '"name":"dave"'
    Assert-Case 'gql-generic-range-last' $gq '"name":"eve"'
    $f = Write-Case 'gql-q3-first.json' '{"query":"{ q3(first: 2) { name age } }"}'
    Assert-Case 'gql-generic-first-limit' (Post-Json '/graphql' $f) '"age":21'
    $f = Write-Case 'gql-q3-typename.json' '{"query":"{ q3 { __typename id } }"}'
    Assert-Case 'gql-generic-typename' (Post-Json '/graphql' $f) '"__typename":"Row"'
    $f = Write-Case 'gql-wide16.json' '{"query":"{ wide { c1 c2 c3 c4 c5 c6 c7 c8 c9 c10 c11 c12 c13 c14 c15 c16 } }"}'
    $gq = Post-Json '/graphql' $f
    Assert-Case 'gql-wide-16-fields-first' $gq '"c1":1'
    Assert-Case 'gql-wide-16-fields-last' $gq '"c16":"x"'
    $f = Write-Case 'gql-q3-badfield.json' '{"query":"{ q3 { id bogus } }"}'
    Assert-Case 'gql-generic-unknown-field' (Post-Json '/graphql' $f) '未知字段 bogus'
    $f = Write-Case 'gql-students-badfield.json' '{"query":"{ students { id bogus } }"}'
    Assert-Case 'gql-student-unknown-field-deferred' (Post-Json '/graphql' $f) '未知字段 bogus'
    # (15) v7.0 第 4 步：通用表 UPDATE/DELETE 行级写 + 主键索引同步 + 空闲槽复用行级写 + GraphQL 通用表变更
    $f = Write-Case 'q4-upd-name.json' '{"sql":"UPDATE q3 SET name = ''alicia'' WHERE id = 1"}'
    Assert-Case 'q4-update-ok' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-upd-q1.json' '{"sql":"SELECT name, age, score FROM q3 WHERE id = 1"}'
    Assert-Case 'q4-update-visible' (Post-Json '/sql' $f) '"rows":["alicia,20,90.5"]'
    $f = Write-Case 'q4-upd-dec.json' '{"sql":"UPDATE q3 SET score = 95.5 WHERE id = 1"}'
    Assert-Case 'q4-update-decimal' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-upd-dec-q.json' '{"sql":"SELECT score FROM q3 WHERE id = 1"}'
    Assert-Case 'q4-update-decimal-value' (Post-Json '/sql' $f) '"rows":["95.5"]'
    $f = Write-Case 'q4-upd-null.json' '{"sql":"UPDATE q3 SET age = NULL WHERE id = 1"}'
    Assert-Case 'q4-update-set-null' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-upd-null-q.json' '{"sql":"SELECT age FROM q3 WHERE id = 1"}'
    Assert-Case 'q4-update-null-value' (Post-Json '/sql' $f) '"rows":[""]'
    $f = Write-Case 'q4-upd-missing.json' '{"sql":"UPDATE q3 SET name = ''x'' WHERE id = 99"}'
    Assert-Case 'q4-update-missing-row' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'q4-upd-bad-int.json' '{"sql":"UPDATE q3 SET age = ''abc'' WHERE id = 1"}'
    Assert-Case 'q4-update-int-type-check' (Post-Json '/sql' $f) '更新失败'
    $f = Write-Case 'q4-upd-bad-dec.json' '{"sql":"UPDATE q3 SET score = ''xx'' WHERE id = 1"}'
    Assert-Case 'q4-update-decimal-type-check' (Post-Json '/sql' $f) '更新失败'
    $f = Write-Case 'q4-upd-too-long.json' '{"sql":"UPDATE q3 SET name = ''123456789012345'' WHERE id = 1"}'
    Assert-Case 'q4-update-length-check' (Post-Json '/sql' $f) '更新失败'
    $f = Write-Case 'q4-upd-unknown.json' '{"sql":"UPDATE q3 SET bogus = 1 WHERE id = 1"}'
    Assert-Case 'q4-update-unknown-column' (Post-Json '/sql' $f) '更新失败'
    $f = Write-Case 'q4-upd-pk-dup.json' '{"sql":"UPDATE q3 SET id = 2 WHERE id = 1"}'
    Assert-Case 'q4-update-pk-duplicate-rejected' (Post-Json '/sql' $f) '更新失败'
    $f = Write-Case 'q4-upd-pk-dup-old.json' '{"sql":"SELECT id FROM q3 WHERE id = 1"}'
    Assert-Case 'q4-update-pk-dup-keeps-old' (Post-Json '/sql' $f) '"rows":["1"]'
    $f = Write-Case 'q4-upd-pk-neg.json' '{"sql":"UPDATE q3 SET id = -5 WHERE id = 1"}'
    Assert-Case 'q4-update-pk-nonpositive-rejected' (Post-Json '/sql' $f) '更新失败'
    $f = Write-Case 'q4-upd-pk.json' '{"sql":"UPDATE q3 SET id = 10 WHERE id = 1"}'
    Assert-Case 'q4-update-pk-change' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-upd-pk-old-gone.json' '{"sql":"SELECT id FROM q3 WHERE id = 1"}'
    Assert-Case 'q4-update-pk-old-key-gone' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'q4-upd-pk-new.json' '{"sql":"SELECT * FROM q3 WHERE id = 10"}'
    Assert-Case 'q4-update-pk-new-key-ok' (Post-Json '/sql' $f) '"rows":["10,alicia,,95.5,m"]'
    # DELETE（行级墓碑 + 空闲链 + 主键索引删除）
    $f = Write-Case 'q4-del.json' '{"sql":"DELETE FROM q3 WHERE id = 3"}'
    Assert-Case 'q4-delete-ok' (Post-Json '/sql' $f) '已删除 1 行'
    $f = Write-Case 'q4-del-gone.json' '{"sql":"SELECT * FROM q3 WHERE id = 3"}'
    Assert-Case 'q4-delete-point-gone' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'q4-del-again.json' '{"sql":"DELETE FROM q3 WHERE id = 3"}'
    Assert-Case 'q4-delete-again-missing' (Post-Json '/sql' $f) '未找到该 ID 的行（或已被删除）'
    $f = Write-Case 'q4-del-miss.json' '{"sql":"DELETE FROM q3 WHERE id = 99"}'
    Assert-Case 'q4-delete-missing-row' (Post-Json '/sql' $f) '未找到该 ID 的行（或已被删除）'
    $f = Write-Case 'q4-all-a.json' '{"sql":"SELECT id FROM q3 ORDER BY id"}'
    Assert-Case 'q4-remaining-after-delete' (Post-Json '/sql' $f) '"rows":["2","4","5","10"]'
    # 空闲槽复用走行级写
    $f = Write-Case 'q4-reuse.json' '{"sql":"INSERT INTO q3 VALUES (6, ''frank'', 23, 70.0, ''hist'')"}'
    Assert-Case 'q4-insert-reuses-free-slot' (Post-Json '/sql' $f) '复用空闲槽'
    $f = Write-Case 'q4-reuse-q.json' '{"sql":"SELECT * FROM q3 WHERE id = 6"}'
    Assert-Case 'q4-reused-row-visible' (Post-Json '/sql' $f) '"rows":["6,frank,23,70.0,hist"]'
    # 事务：更新（含改 id）/ 删除 / 复用插入 一起回滚，行与主键索引完整还原
    $f = Write-Case 'q4-t-begin.json' '{"sql":"BEGIN","session":"q4T"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'q4-t-upd.json' '{"sql":"UPDATE q3 SET name = ''tmp'' WHERE id = 2","session":"q4T"}'
    Assert-Case 'q4-txn-update' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-t-pk.json' '{"sql":"UPDATE q3 SET id = 20 WHERE id = 2","session":"q4T"}'
    Assert-Case 'q4-txn-update-pk' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-t-del.json' '{"sql":"DELETE FROM q3 WHERE id = 4","session":"q4T"}'
    Assert-Case 'q4-txn-delete' (Post-Json '/sql' $f) '已删除 1 行'
    $f = Write-Case 'q4-t-ins.json' '{"sql":"INSERT INTO q3 VALUES (7, ''ivy'', 26, 60.0, ''art'')","session":"q4T"}'
    Assert-Case 'q4-txn-insert-reuses-deleted-slot' (Post-Json '/sql' $f) '复用空闲槽'
    $f = Write-Case 'q4-t-q20.json' '{"sql":"SELECT name FROM q3 WHERE id = 20","session":"q4T"}'
    Assert-Case 'q4-txn-visible-new-pk' (Post-Json '/sql' $f) '"rows":["tmp"]'
    $f = Write-Case 'q4-t-rb.json' '{"sql":"ROLLBACK","session":"q4T"}'
    Assert-Case 'q4-txn-rollback' (Post-Json '/sql' $f) '已回滚'
    $f = Write-Case 'q4-rb-q2.json' '{"sql":"SELECT * FROM q3 WHERE id = 2"}'
    Assert-Case 'q4-rollback-restores-delete-and-reuse-row' (Post-Json '/sql' $f) '"rows":["2,bob,21,80.0,m"]'
    $f = Write-Case 'q4-rb-q20.json' '{"sql":"SELECT id FROM q3 WHERE id = 20"}'
    Assert-Case 'q4-rollback-removes-new-pk' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'q4-rb-q4.json' '{"sql":"SELECT id, name FROM q3 WHERE id = 4"}'
    Assert-Case 'q4-rollback-restores-deleted-row' (Post-Json '/sql' $f) '"rows":["4,dave"]'
    $f = Write-Case 'q4-rb-q7.json' '{"sql":"SELECT id FROM q3 WHERE id = 7"}'
    Assert-Case 'q4-rollback-removes-reused-row' (Post-Json '/sql' $f) '未找到该 ID 的行'
    $f = Write-Case 'q4-rb-q6.json' '{"sql":"SELECT id FROM q3 WHERE id = 6"}'
    Assert-Case 'q4-rollback-keeps-unrelated-row' (Post-Json '/sql' $f) '"rows":["6"]'
    # 保存点回滚
    $f = Write-Case 'q4-sp-begin.json' '{"sql":"BEGIN","session":"q4SP"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'q4-sp-u1.json' '{"sql":"UPDATE q3 SET name = ''bob2'' WHERE id = 2","session":"q4SP"}'
    Assert-Case 'q4-sp-update-1' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-sp-s.json' '{"sql":"SAVEPOINT sp1","session":"q4SP"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'q4-sp-u2.json' '{"sql":"UPDATE q3 SET score = 1.0 WHERE id = 2","session":"q4SP"}'
    Assert-Case 'q4-sp-update-2' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-sp-d.json' '{"sql":"DELETE FROM q3 WHERE id = 5","session":"q4SP"}'
    Assert-Case 'q4-sp-delete' (Post-Json '/sql' $f) '已删除 1 行'
    $f = Write-Case 'q4-sp-rb.json' '{"sql":"ROLLBACK TO sp1","session":"q4SP"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'q4-sp-q2.json' '{"sql":"SELECT name, score FROM q3 WHERE id = 2","session":"q4SP"}'
    Assert-Case 'q4-sp-rollback-keeps-before-savepoint' (Post-Json '/sql' $f) '"rows":["bob2,80.0"]'
    $f = Write-Case 'q4-sp-q5.json' '{"sql":"SELECT id FROM q3 WHERE id = 5","session":"q4SP"}'
    Assert-Case 'q4-sp-rollback-restores-deleted' (Post-Json '/sql' $f) '"rows":["5"]'
    $f = Write-Case 'q4-sp-commit.json' '{"sql":"COMMIT","session":"q4SP"}'
    Assert-Case 'q4-sp-commit' (Post-Json '/sql' $f) '已提交'
    $f = Write-Case 'q4-restore-bob.json' '{"sql":"UPDATE q3 SET name = ''bob'' WHERE id = 2"}'
    Post-Json '/sql' $f | Out-Null
    # GraphQL 通用表变更（insertStudent / updateStudent / deleteStudent + table 参数）
    $f = Write-Case 'gql-q4-ins.json' @'
{"query":"mutation { insertStudent(table: \"q3\", input: {id: 30, name: \"gina\", age: 24, score: 77.5, major: \"phy\"}) { __typename id name age score major } }"}
'@
    $gq = Post-Json '/graphql' $f
    Assert-Case 'gql-generic-insert' $gq '"id":30'
    Assert-Case 'gql-generic-insert-decimal-literal' $gq '"score":"77.5"'
    Assert-Case 'gql-generic-insert-typename' $gq '"__typename":"Row"'
    $f = Write-Case 'gql-q4-ins-opt.json' @'
{"query":"mutation { insertStudent(table: \"q3\", input: {id: 31, name: \"hank\", age: 25, major: \"chem\"}) { id name age score major } }"}
'@
    $gq = Post-Json '/graphql' $f
    Assert-Case 'gql-generic-insert-nullable-omitted' $gq '"score":null'
    $f = Write-Case 'gql-q4-ins-miss-id.json' @'
{"query":"mutation { insertStudent(table: \"q3\", input: {name: \"noid\", age: 20}) { id } }"}
'@
    Assert-Case 'gql-generic-insert-missing-not-null' (Post-Json '/graphql' $f) '缺少字段 id'
    $f = Write-Case 'gql-q4-ins-dup.json' @'
{"query":"mutation { insertStudent(table: \"q3\", input: {id: 30, name: \"x\", age: 1}) { id } }"}
'@
    Assert-Case 'gql-generic-insert-duplicate-pk' (Post-Json '/graphql' $f) '主键已存在: 30'
    $f = Write-Case 'gql-q4-ins-unknown.json' @'
{"query":"mutation { insertStudent(table: \"q3\", input: {id: 32, bogus: 1}) { id } }"}
'@
    Assert-Case 'gql-generic-insert-unknown-field' (Post-Json '/graphql' $f) '未知字段 bogus'
    $f = Write-Case 'gql-q4-upd.json' @'
{"query":"mutation { updateStudent(table: \"q3\", id: 30, score: 88.5, name: \"gina2\") { id name score age major } }"}
'@
    $gq = Post-Json '/graphql' $f
    Assert-Case 'gql-generic-update' $gq '"name":"gina2"'
    Assert-Case 'gql-generic-update-decimal' $gq '"score":"88.5"'
    $f = Write-Case 'gql-q4-upd-bad.json' @'
{"query":"mutation { updateStudent(table: \"q3\", id: 30, bogus: 1) { id } }"}
'@
    Assert-Case 'gql-generic-update-unknown-field' (Post-Json '/graphql' $f) '更新失败'
    $f = Write-Case 'gql-q4-upd-miss.json' @'
{"query":"mutation { updateStudent(table: \"q3\", id: 999, name: \"x\") { id } }"}
'@
    Assert-Case 'gql-generic-update-missing-row' (Post-Json '/graphql' $f) '未找到该 ID 的行'
    $f = Write-Case 'gql-q4-del.json' @'
{"query":"mutation { deleteStudent(table: \"q3\", id: 31) { id name score } }"}
'@
    $gq = Post-Json '/graphql' $f
    Assert-Case 'gql-generic-delete-echo' $gq '"name":"hank"'
    Assert-Case 'gql-generic-delete-echo-null' $gq '"score":null'
    $f = Write-Case 'gql-q4-del-gone.json' @'
{"query":"mutation { deleteStudent(table: \"q3\", id: 31) { id } }"}
'@
    Assert-Case 'gql-generic-delete-gone' (Post-Json '/graphql' $f) '未找到该 ID 的行（或已被删除）'
    $f = Write-Case 'gql-q4-point.json' @'
{"query":"{ q3(id: 30) { name score } }"}
'@
    Assert-Case 'gql-generic-after-mutations' (Post-Json '/graphql' $f) '"score":"88.5"'
    # NOT NULL 列：SQL UPDATE 置 NULL / GraphQL 插入缺字段拒绝；可空列置 NULL 允许
    $f = Write-Case 'q4-nn-create.json' '{"sql":"CREATE TABLE nn (id int, name varchar(8) NOT NULL, score decimal(4,1))"}'
    Assert-Case 'q4-nn-create' (Post-Json '/sql' $f) '已创建表 nn'
    $f = Write-Case 'q4-nn-ins.json' '{"sql":"INSERT INTO nn VALUES (1, ''a'', 9.5)"}'
    Assert-Case 'q4-nn-insert' (Post-Json '/sql' $f) '"ok":1'
    $f = Write-Case 'q4-nn-upd-null.json' '{"sql":"UPDATE nn SET name = NULL WHERE id = 1"}'
    Assert-Case 'q4-nn-update-not-null-rejected' (Post-Json '/sql' $f) '更新失败'
    $f = Write-Case 'q4-nn-upd-null2.json' '{"sql":"UPDATE nn SET score = NULL WHERE id = 1"}'
    Assert-Case 'q4-nn-update-nullable-null-ok' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-nn-gql-ins-bad.json' @'
{"query":"mutation { insertStudent(table: \"nn\", input: {id: 2, score: 5.5}) { id } }"}
'@
    Assert-Case 'gql-generic-insert-not-null-missing' (Post-Json '/graphql' $f) '缺少字段 name'
    $f = Write-Case 'q4-nn-gql-ins.json' @'
{"query":"mutation { insertStudent(table: \"nn\", input: {id: 2, name: \"b\", score: 5.5}) { id name score } }"}
'@
    $gq = Post-Json '/graphql' $f
    Assert-Case 'gql-generic-insert-not-null-ok' $gq '"score":"5.5"'
    $f = Write-Case 'q4-nn-drop.json' '{"sql":"DROP TABLE nn"}'
    Post-Json '/sql' $f | Out-Null
    # 无主键表点改/点删拒绝；无 id 列时依赖主键的访问路径报错
    $f = Write-Case 'q4-nopk-upd.json' '{"sql":"UPDATE gt_nopk SET name = ''y'' WHERE id = 1"}'
    Assert-Case 'q4-nopk-update-rejected' (Post-Json '/sql' $f) '更新失败'
    $f = Write-Case 'q4-nopk-del.json' '{"sql":"DELETE FROM gt_nopk WHERE id = 1"}'
    Assert-Case 'q4-nopk-delete-rejected' (Post-Json '/sql' $f) '删除失败'
    # 行级锁：同页不同行可并发改（不取页 X 锁），同一行 NOWAIT 立即失败
    $f = Write-Case 'q4-lock-begin.json' '{"sql":"BEGIN","session":"q4L"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'q4-lock-u1.json' '{"sql":"UPDATE q3 SET age = 99 WHERE id = 2","session":"q4L"}'
    Assert-Case 'q4-lock-hold-row2' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-lock-u-other.json' '{"sql":"UPDATE q3 SET major = ''phy'' WHERE id = 4 NOWAIT","session":"q4L2"}'
    Assert-Case 'q4-row-level-lock-allows-other-row-same-page' (Post-Json '/sql' $f) '已更新 1 行'
    $f = Write-Case 'q4-lock-u-same.json' '{"sql":"UPDATE q3 SET age = 98 WHERE id = 2 NOWAIT","session":"q4L2"}'
    Assert-Case 'q4-row-lock-nowait-denied' (Post-Json '/sql' $f) 'NOWAIT'
    $f = Write-Case 'q4-lock-rb.json' '{"sql":"ROLLBACK","session":"q4L"}'
    Assert-Case 'q4-lock-rollback' (Post-Json '/sql' $f) '已回滚'
    $f = Write-Case 'q4-lock-q2.json' '{"sql":"SELECT age FROM q3 WHERE id = 2"}'
    Assert-Case 'q4-lock-rollback-restores-row' (Post-Json '/sql' $f) '"rows":["21"]'
    $f = Write-Case 'q4-lock-q4.json' '{"sql":"SELECT major FROM q3 WHERE id = 4"}'
    Assert-Case 'q4-lock-other-row-committed' (Post-Json '/sql' $f) '"rows":["phy"]'
    $f = Write-Case 'q4-lock-restore.json' '{"sql":"UPDATE q3 SET major = ''g'' WHERE id = 4"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'q3-drop.json' '{"sql":"DROP TABLE q3"}'
    Post-Json '/sql' $f | Out-Null
    $f = Write-Case 'wide-drop.json' '{"sql":"DROP TABLE wide"}'
    Post-Json '/sql' $f | Out-Null

    Write-Host ""
    Write-Host "REGRESS PASS ($passed cases)"
}
catch {
    Write-Host ""
    Write-Host "REGRESS FAIL: $($_.Exception.Message)"
    if (Test-Path (Join-Path $tmp 'serve.err.log')) {
        Write-Host '--- serve stderr (tail) ---'
        Get-Content (Join-Path $tmp 'serve.err.log') -Tail 8
    }
    exit 1
}
finally {
    if ($proc -and -not $proc.HasExited) {
        Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
    }
    if (-not $KeepArtifacts -and (Test-Path $tmp)) {
        Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
    }
    else {
        Write-Host "artifacts kept: $tmp"
    }
    Pop-Location -ErrorAction SilentlyContinue
}
