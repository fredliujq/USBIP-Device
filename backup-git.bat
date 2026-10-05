@echo off
REM ============================================================
REM  QVDevice —— git 仓库备份（打包成单个 bundle 文件）
REM
REM  用法：双击运行，或在命令行执行 backup-git.bat
REM
REM  修改下面的 BACKUP_DIR 可换备份位置。建议指向移动硬盘 / 网盘目录 ——
REM  放在同一个物理盘上不算真正的备份。
REM
REM  bundle 是自包含的单文件，含全部提交历史，不依赖原路径。
REM  恢复：git clone "<bundle文件>" <目标目录>
REM ============================================================
setlocal

set BACKUP_DIR=D:\Backup

REM 切到本脚本所在目录（即项目工作区根目录）
cd /d "%~dp0"

REM 时间戳走 PowerShell：中文系统的 %date% 会带星期几，直接切字符串容易出错
for /f "usebackq delims=" %%i in (`powershell -NoProfile -Command "Get-Date -Format yyyyMMdd_HHmm"`) do set TS=%%i
if not defined TS (
    echo [错误] 无法获取时间戳
    goto :fail
)

if not exist "%BACKUP_DIR%" mkdir "%BACKUP_DIR%"
if not exist "%BACKUP_DIR%" (
    echo [错误] 无法创建备份目录: %BACKUP_DIR%
    goto :fail
)

REM 备份文件名 = 当前目录名 + 日期时间（目录名取本脚本所在目录的末级名）
set "DIRPATH=%~dp0"
if "%DIRPATH:~-1%"=="\" set "DIRPATH=%DIRPATH:~0,-1%"
for %%I in ("%DIRPATH%") do set "REPONAME=%%~nxI"
set "OUTFILE=%BACKUP_DIR%\%REPONAME%-%TS%.bundle"

echo.
echo   仓库    : %CD%
echo   备份到  : %OUTFILE%
echo.

git bundle create "%OUTFILE%" --all
if errorlevel 1 goto :fail

echo.
echo   校验:
git bundle verify "%OUTFILE%"
if errorlevel 1 goto :fail

echo.
echo [完成] %OUTFILE%
echo.
echo   恢复方法:
echo     git clone "%OUTFILE%" 目标目录
echo.
goto :end

:fail
echo.
echo [失败] 备份未完成，请检查上面的错误信息

:end
echo.
pause
