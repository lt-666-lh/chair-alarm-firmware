# 起坐报警器固件 - 一键构建/烧录脚本
#
# 用法：
#   .\build.ps1                    仅编译
#   .\build.ps1 -Flash             编译并烧录（端口自动识别）
#   .\build.ps1 -Flash -Port COM5  指定端口
#   .\build.ps1 -Monitor           编译、烧录并打开串口监视器（Ctrl+] 退出）
#   .\build.ps1 -KillStale         清掉卡住的 esptool（提示端口被占用时先跑这个）
#   .\build.ps1 -Probe             只打印识别到的串口，不编译不烧录
#
# 说明：本工程必须放在纯 ASCII 路径下构建（ESP-IDF 的 ldgen 在中文路径下
#       会因 riscv32-esp-elf-objdump-xespv2p2 包装器编码问题失败）。
#       实际目录：D:\chair-alarm\firmware
#
# 注意：本文件保存为 UTF-8 with BOM，Windows PowerShell 5.1 才能正确识别中文。
param(
    [switch]$Flash,
    [switch]$Monitor,
    [string]$Port,
    [int]$Baud = 460800,
    [switch]$KillStale,
    [switch]$Probe
)

$ErrorActionPreference = 'Stop'
chcp 65001 > $null

$env:IDF_PATH       = 'D:\ESP-IDF\v5.5.6\esp-idf'
$env:IDF_TOOLS_PATH = 'D:\ESP-IDF\Espressif'
$env:IDF_TARGET     = 'esp32c3'
$env:PYTHONUTF8     = '1'
$env:PYTHONIOENCODING = 'utf-8'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

Set-Location $PSScriptRoot

# ---------------------------------------------------------------- 端口相关工具

# 已知 USB 串口芯片：1A86=WCH CH340/CH343, 10C4=CP210x, 303A=ESP 原生 USB, 0403=FTDI
$script:UsbSerialVids = @('VID_1A86', 'VID_10C4', 'VID_303A', 'VID_0403')

function Get-StaleEsptool {
    Get-CimInstance Win32_Process -Filter "Name='python.exe'" -ErrorAction SilentlyContinue |
        Where-Object { $_.CommandLine -and $_.CommandLine -match 'esptool|idf_monitor' }
}

function Clear-StaleEsptool {
    $stale = @(Get-StaleEsptool)
    if ($stale.Count -eq 0) {
        Write-Host '没有卡住的 esptool / monitor 进程。' -ForegroundColor DarkGray
        return
    }
    foreach ($p in $stale) {
        try {
            Stop-Process -Id $p.ProcessId -Force -ErrorAction Stop
            Write-Host ('已结束 PID {0}' -f $p.ProcessId) -ForegroundColor Yellow
        } catch {
            Write-Host ('结束 PID {0} 失败：{1}' -f $p.ProcessId, $_.Exception.Message) -ForegroundColor Red
        }
    }
    Start-Sleep -Milliseconds 600
}

# 返回可用端口列表：Port / Desc / IsUsb
function Get-SerialPorts {
    $list = @()
    $ents = Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match '\((COM\d+)\)' }
    foreach ($e in $ents) {
        if ($e.Name -match '\((COM\d+)\)') {
            $name = $Matches[1]
            $devId = [string]$e.PNPDeviceID
            $isUsb = $false
            foreach ($vid in $script:UsbSerialVids) {
                if ($devId -match $vid) { $isUsb = $true; break }
            }
            # 蓝牙虚拟串口不算
            if ($devId -match '^BTHENUM') { $isUsb = $false }
            $list += [pscustomobject]@{
                Port  = $name
                Desc  = ($e.Name -replace '\s*\(COM\d+\)\s*$', '')
                IsUsb = $isUsb
            }
        }
    }
    return $list
}

function Resolve-Port {
    param([string]$Explicit)

    if ($Explicit) {
        if ($Explicit -notmatch '^COM\d+$') { throw "端口写法不对：$Explicit（应该像 COM7）" }
        return $Explicit
    }

    $ports = @(Get-SerialPorts)
    $usb = @($ports | Where-Object { $_.IsUsb })

    if ($ports.Count -eq 0) {
        throw '没有找到任何串口：检查 USB 线是不是只能充电的线，以及板子插的是不是 UART 那个口。'
    }
    if ($usb.Count -eq 0) {
        $names = ($ports | ForEach-Object { $_.Port + '(' + $_.Desc + ')' }) -join '、'
        throw "只找到这些串口：$names —— 都不是 USB 串口（CH343/CP210x）。请插板子的 UART 口，或检查 CH343 驱动。"
    }
    if ($usb.Count -gt 1) {
        $names = ($usb | ForEach-Object { $_.Port + '(' + $_.Desc + ')' }) -join '、'
        Write-Host "发现多个 USB 串口：$names，默认用第一个 $($usb[0].Port)；要换请加 -Port COMx。" -ForegroundColor Yellow
    }
    return $usb[0].Port
}

function Test-PortFree {
    param([string]$Name)
    try {
        $sp = New-Object System.IO.Ports.SerialPort $Name, 115200
        $sp.Open()
        $sp.Close()
        return $true
    } catch {
        return $false
    }
}

# ---------------------------------------------------------------------- 主流程

if ($Probe) {
    $all = @(Get-SerialPorts)
    if ($all.Count -eq 0) {
        Write-Host '没有找到任何串口。' -ForegroundColor Red
        exit 1
    }
    Write-Host '串口列表：' -ForegroundColor Cyan
    foreach ($x in $all) {
        $mark = '  '
        if ($x.IsUsb) { $mark = 'USB' }
        Write-Host ('  [{0}] {1,-6} {2}' -f $mark, $x.Port, $x.Desc)
    }
    try {
        $pick = Resolve-Port -Explicit $Port
        Write-Host "自动选择：$pick" -ForegroundColor Green
        if (Test-PortFree -Name $pick) { Write-Host '端口当前空闲，可以直接烧录。' -ForegroundColor Green }
        else { Write-Host '端口被占用（先 .\build.ps1 -KillStale 或关掉 monitor 终端）。' -ForegroundColor Yellow }
        exit 0
    } catch {
        Write-Host $_.Exception.Message -ForegroundColor Red
        exit 1
    }
}

. "$env:IDF_PATH\export.ps1" | Out-Null

if ($KillStale) {
    Clear-StaleEsptool
    Write-Host '完成。现在可以重新烧录了。' -ForegroundColor Green
    exit 0
}

if (-not ($Flash -or $Monitor)) {
    idf.py --no-ccache build
    exit $LASTEXITCODE
}

try {
    $dev = Resolve-Port -Explicit $Port
} catch {
    Write-Host $_.Exception.Message -ForegroundColor Red
    Write-Host '提示：先跑 .\build.ps1 -KillStale 清掉占着端口的残留进程。' -ForegroundColor DarkGray
    exit 1
}

Write-Host "使用端口：$dev" -ForegroundColor Cyan

if (-not (Test-PortFree -Name $dev)) {
    Write-Host "端口 $dev 被占用（常见原因：VS Code 的 Monitor 终端还没退）。正在清理残留进程……" -ForegroundColor Yellow
    Clear-StaleEsptool
    if (-not (Test-PortFree -Name $dev)) {
        Write-Host "端口 $dev 还是打不开：关掉 VS Code 里跑着 monitor 的终端（Ctrl+]），或拔插一次板子。" -ForegroundColor Red
        exit 1
    }
    Write-Host "端口 $dev 已释放。" -ForegroundColor Green
}

if ($Monitor) {
    idf.py --no-ccache -p $dev -b $Baud flash monitor
} else {
    idf.py --no-ccache -p $dev -b $Baud flash
}
exit $LASTEXITCODE
