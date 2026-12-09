<#
    release.ps1 - 一键发版：改版本号 → 编译 → 打包 → 打印校验值
    ---------------------------------------------------------------
    用法（在 D:\chair-alarm\firmware 目录下）：
        .\release.ps1 0.2.4                 # 发 0.2.4
        .\release.ps1 0.2.4 -OutDir D:\fw    # 自定义输出目录
        .\release.ps1 0.2.4 -NoBuild         # 只打包，不重新编译

    产物：
        <OutDir>\chair_alarm_<版本>_<日期>.bin     ← 给后台/OTA 上传用
        <OutDir>\chair_alarm_<版本>_<日期>.zip     ← 微信/邮件传输用

    说明：
        - 只上传 .bin（应用镜像）；bootloader/partition-table 是首次 USB 烧录才用
        - 平台"版本号"必须和这里的版本号一致，且大于设备当前版本才会触发升级
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Version,

    [string]$OutDir = "$env:USERPROFILE\Desktop",

    [switch]$NoBuild
)

$ErrorActionPreference = 'Stop'
$ProjectDir = $PSScriptRoot
$IdfPath    = 'D:\ESP-IDF\v5.5.6\esp-idf'
$IdfTools   = 'D:\ESP-IDF\Espressif'

# ---------- 0. 参数校验 ----------
if ($Version -notmatch '^\d+\.\d+\.\d+$') {
    throw "版本号格式应为 x.y.z（例如 0.2.4），当前: $Version"
}

function Write-Step($msg) { Write-Host "`n=== $msg ===" -ForegroundColor Cyan }

# ---------- 1. 改版本号（board_config.h + version.txt） ----------
Write-Step "1/4 更新版本号 -> $Version"

function Update-TextFileUtf8NoBom {
    param([string]$Path, [string]$Pattern, [string]$Replacement)
    $text = [IO.File]::ReadAllText($Path, [Text.Encoding]::UTF8)
    if ($text -notmatch $Pattern) { throw "在 $Path 中找不到: $Pattern" }
    $new = [Text.RegularExpressions.Regex]::Replace($text, $Pattern, $Replacement, 1)
    if ($new -eq $text) { Write-Host "  未变化: $Path"; return }
    [IO.File]::WriteAllText($Path, $new, (New-Object Text.UTF8Encoding($false)))
    Write-Host "  已更新: $Path"
}

Update-TextFileUtf8NoBom `
    -Path (Join-Path $ProjectDir 'main\board\board_config.h') `
    -Pattern '#define\s+BOARD_FW_VERSION\s+"[^"]*"' `
    -Replacement "#define BOARD_FW_VERSION            `"$Version`""

Update-TextFileUtf8NoBom `
    -Path (Join-Path $ProjectDir 'version.txt') `
    -Pattern '^\s*[0-9]+\.[0-9]+\.[0-9]+\s*$' `
    -Replacement $Version

# ---------- 2. 编译 ----------
if (-not $NoBuild) {
    Write-Step "2/4 编译（idf.py --no-ccache build）"
    $env:IDF_PATH             = $IdfPath
    $env:IDF_TOOLS_PATH       = $IdfTools
    $env:IDF_TARGET           = 'esp32c3'
    $env:PYTHONUTF8           = '1'
    $env:PYTHONIOENCODING     = 'utf-8'
    chcp 65001 > $null
    [Console]::OutputEncoding = [Text.Encoding]::UTF8
    $errPrefOld = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { . (Join-Path $IdfPath 'export.ps1') *> $null } finally { $ErrorActionPreference = $errPrefOld }

    Push-Location $ProjectDir
    try {
        $log = Join-Path $env:TEMP 'chair_release_build.log'
        idf.py --no-ccache build *> $log
        if ($LASTEXITCODE -ne 0) {
            Get-Content $log | Select-String -Pattern 'error:' | Select-Object -First 20 | ForEach-Object { Write-Host $_ -ForegroundColor Red }
            throw "编译失败（exit=$LASTEXITCODE），完整日志: $log"
        }
        Get-Content $log | Select-String -Pattern 'warning:' | Select-Object -First 10 | ForEach-Object { Write-Host $_ -ForegroundColor Yellow }
        Write-Host "  编译成功" -ForegroundColor Green
    } finally { Pop-Location }
} else {
    Write-Step "2/4 跳过编译（-NoBuild）"
}

# ---------- 3. 拷出 bin + 打 zip ----------
Write-Step "3/4 打包"

$binSrc = Join-Path $ProjectDir 'build\chair_alarm.bin'
if (-not (Test-Path $binSrc)) { throw "找不到 $binSrc，先编译一次" }

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }

$date    = Get-Date -Format 'yyyyMMdd'
$base    = "chair_alarm_${Version}_$date"
$binDst  = Join-Path $OutDir "${base}.bin"
$zipDst  = Join-Path $OutDir "${base}.zip"

Copy-Item $binSrc $binDst -Force
Write-Host "  bin: $binDst"

try {
    if (Test-Path $zipDst) { Remove-Item $zipDst -Force }
    Compress-Archive -Path $binDst -DestinationPath $zipDst -CompressionLevel Optimal
    Write-Host "  zip: $zipDst"
} catch {
    Write-Warning "打包 zip 失败（不影响 bin）: $($_.Exception.Message)"
}

# ---------- 4. 校验值 ----------
Write-Step "4/4 校验"

$bin = Get-Item $binDst
$sha = (Get-FileHash $binDst -Algorithm SHA256).Hash.ToLower()

Write-Host ""
Write-Host "==============================================================" -ForegroundColor Green
Write-Host " 版本: $Version"
Write-Host " 文件: $($bin.FullName)"
Write-Host " 大小: $($bin.Length) 字节（$([math]::Round($bin.Length/1MB,2)) MB）"
Write-Host " SHA256: $sha"
Write-Host " 提示: 平台版本号填 $Version，上传 .bin 这一个文件即可"
Write-Host "==============================================================" -ForegroundColor Green
Write-Host ""
Write-Host " 版本号已写入源码，本次改动记得提交:" -ForegroundColor DarkGray
Write-Host "   main\board\board_config.h / version.txt" -ForegroundColor DarkGray
