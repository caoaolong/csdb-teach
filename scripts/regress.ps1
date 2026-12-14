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
    if ($actual -notlike "*$expect*") {
        throw "FAIL [$name] 期望包含 [$expect]，实际: $actual"
    }
    $script:passed++
    Write-Host "PASS [$name]"
}

function Post-Json([string]$path, [string]$file) {
    return (curl.exe -s -X POST "http://127.0.0.1:$Port$path" -H "Content-Type: application/json" -d "@$file")
}

function Write-Case([string]$name, [string]$body) {
    $p = Join-Path $tmp $name
    Set-Content -Path $p -Value $body -Encoding Ascii
    return $p
}

try {
    New-Item -ItemType Directory -Path $tmp -Force | Out-Null

    # 构建后端并确认 fm/client 已构建（缺失则只编译已装依赖的工具）
    Push-Location $root
    make
    if ($LASTEXITCODE -ne 0) { throw 'make 构建失败' }
    Pop-Location
    foreach ($tool in 'csdb-fm', 'csdb-client') {
        $cli = Join-Path $root "tools\$tool\dist\cli.js"
        if (-not (Test-Path $cli)) {
            npm --prefix (Join-Path $root "tools\$tool") run build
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
        -RedirectStandardOutput $slog -RedirectStandardError $serr -PassThru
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

    # fm 只读复核（元数据 + 下探命中）
    $meta = node (Join-Path $root 'tools\csdb-fm\dist\cli.js') --meta $db | Out-String
    Assert-Case 'fm-meta' $meta 'CSDBD003'
    $lookup = node (Join-Path $root 'tools\csdb-fm\dist\cli.js') --lookup 2 $db | Out-String
    Assert-Case 'fm-lookup' $lookup 'id=2'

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
