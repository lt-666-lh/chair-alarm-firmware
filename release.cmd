@echo off
rem release.cmd - 一键发版（绕过 PowerShell 执行策略限制）
rem 用法：release.cmd 0.2.4
setlocal
set "PS1=%~dp0release.ps1"
powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1%" %*
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" echo [失败] 退出码 %RC%
endlocal & exit /b %RC%
