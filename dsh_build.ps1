# 通过子进程运行 build.ps1，OS 级重定向到文件
$ErrorActionPreference = 'Continue'
$log = 'D:\chair-alarm\firmware\build_out.log'
$err = 'D:\chair-alarm\firmware\build_err.log'
Remove-Item $log, $err -ErrorAction SilentlyContinue
$args1 = @('-NoProfile','-ExecutionPolicy','Bypass','-File','D:\chair-alarm\firmware\build.ps1')
$p = Start-Process -FilePath 'powershell.exe' -ArgumentList $args1 -WorkingDirectory 'D:\chair-alarm\firmware' -RedirectStandardOutput $log -RedirectStandardError $err -NoNewWindow -PassThru
$p.WaitForExit()
Write-Host ('=== CHILD EXITCODE: ' + $p.ExitCode + ' ===')
