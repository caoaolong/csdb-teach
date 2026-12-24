# csdb 旧数据文件迁移脚本（v3 / 早期 32B 页头 v4 -> 当前 40B 页头 v4）
# 用法：
#   powershell -ExecutionPolicy Bypass -File scripts\migrate-v3.ps1 -Src build\students-v3.csdb
#       （原位迁移，自动生成 <Src>.v3.bak 备份并重建主键索引）
#   powershell -ExecutionPolicy Bypass -File scripts\migrate-v3.ps1 -Src build\students-v3.csdb -Dst build\students.csdb
#       （输出到新文件，不修改源文件，并重建主键索引）
# 说明：
#   - v3 文件（CSDBD003）直接解码迁移为 students 表。
#   - 早期 32B 页头 v4 文件（CSDBD004 在偏移 32）没有二进制解码器，
#     脚本会尝试使用同名 CSV（students.csdb -> students.csv）重新 import。
param(
    [Parameter(Mandatory = $true)][string]$Src,
    [string]$Dst = ''
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$exe = Join-Path $root 'build\csdbm.exe'
if (-not (Test-Path -LiteralPath $exe)) {
    throw "找不到可执行文件: $exe，请先在项目根目录执行 make"
}
if (-not (Test-Path -LiteralPath $Src)) {
    throw "找不到源数据文件: $Src"
}

$srcFull = (Resolve-Path -LiteralPath $Src).Path
if ([string]::IsNullOrWhiteSpace($Dst)) {
    Write-Host "原位迁移: $srcFull"
    & $exe $srcFull migrate
    if ($LASTEXITCODE -ne 0) { throw "迁移失败（退出码 $LASTEXITCODE）" }
    & $exe $srcFull index
    if ($LASTEXITCODE -ne 0) { throw "重建索引失败（退出码 $LASTEXITCODE）" }
    Write-Host "完成: $srcFull（旧文件已备份为 $srcFull.v3.bak*）"
}
else {
    $dstFull = if ([IO.Path]::IsPathRooted($Dst)) { $Dst } else { Join-Path $root $Dst }
    if (Test-Path -LiteralPath $dstFull) {
        throw "目标文件已存在，请先删除或换一个输出路径: $dstFull"
    }
    $dstDir = Split-Path $dstFull -Parent
    if ($dstDir -and -not (Test-Path -LiteralPath $dstDir)) {
        New-Item -ItemType Directory -Path $dstDir -Force | Out-Null
    }
    Write-Host "迁移到新文件: $srcFull -> $dstFull"
    & $exe $srcFull migrate $dstFull
    if ($LASTEXITCODE -ne 0) { throw "迁移失败（退出码 $LASTEXITCODE）" }
    & $exe $dstFull index
    if ($LASTEXITCODE -ne 0) { throw "重建索引失败（退出码 $LASTEXITCODE）" }
    Write-Host "完成: $dstFull"
}