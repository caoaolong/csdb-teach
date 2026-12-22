# csdb-jdbc smoke test: build csdbm, import a small DB, start serve, run JDBC smoke.
# Usage: powershell -ExecutionPolicy Bypass -File scripts\jdbc-smoke.ps1 [-Port 18130] [-KeepArtifacts]
param(
    [int]$Port = 18130,
    [switch]$KeepArtifacts
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$exe = Join-Path $root 'build\csdbm.exe'
$jdbcRoot = Join-Path $root 'tools\csdb-jdbc'
$classes = Join-Path $jdbcRoot 'target\smoke-classes'
$tmp = Join-Path $root ("build\jdbc-smoke-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
$proc = $null

try {
    New-Item -ItemType Directory -Path $tmp -Force | Out-Null

    Push-Location $root
    make | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'make failed' }
    Pop-Location

    $csv = Join-Path $tmp 'small.csv'
    Set-Content -Path $csv -Encoding Ascii -Value @(
        'id,student_no,name,gender,age,major,grade,course,score,email,phone',
        '1,S001,aaa,1,20,m,g,c,90,e1@x.com,13800000001'
    )
    $db = Join-Path $tmp 'small.csdb'
    & $exe $csv import $db | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'import failed' }

    if (Test-Path $classes) { Remove-Item -Recurse -Force $classes }
    New-Item -ItemType Directory -Path $classes -Force | Out-Null
    Copy-Item -Recurse -Force (Join-Path $jdbcRoot 'src\main\resources\META-INF') $classes

    $mainSources = Get-ChildItem (Join-Path $jdbcRoot 'src\main\java') -Recurse -Filter *.java |
        ForEach-Object FullName
    javac -encoding UTF-8 -d $classes $mainSources
    if ($LASTEXITCODE -ne 0) { throw 'JDBC main compilation failed' }

    $smokeSource = Join-Path $jdbcRoot 'src\test\java\edu\csdb\jdbc\JdbcSmoke.java'
    javac -encoding UTF-8 -cp $classes -d $classes $smokeSource
    if ($LASTEXITCODE -ne 0) { throw 'JDBC smoke compilation failed' }
    $concurrentSource = Join-Path $jdbcRoot 'src\test\java\edu\csdb\jdbc\JdbcConcurrentSmoke.java'
    javac -encoding UTF-8 -cp $classes -d $classes $concurrentSource
    if ($LASTEXITCODE -ne 0) { throw 'JDBC concurrent smoke compilation failed' }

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
    if (-not $healthy) { throw "server not ready, log: $serr" }

    java -cp $classes edu.csdb.jdbc.JdbcSmoke "http://127.0.0.1:$Port"
    if ($LASTEXITCODE -ne 0) { throw 'JDBC smoke failed' }
    java -cp $classes edu.csdb.jdbc.JdbcConcurrentSmoke "http://127.0.0.1:$Port"
    if ($LASTEXITCODE -ne 0) { throw 'JDBC concurrent smoke failed' }
}
finally {
    if ($proc -ne $null -and -not $proc.HasExited) {
        Stop-Process -Id $proc.Id -Force
    }
    if (-not $KeepArtifacts -and (Test-Path $tmp)) {
        Remove-Item -Recurse -Force $tmp
    }
}
