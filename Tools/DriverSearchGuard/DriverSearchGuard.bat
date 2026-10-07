@echo off
setlocal
rem ============================================================
rem  DriverSearchGuard（纯批处理版：不用编译，任何 Windows 直接能跑）
rem  运行期间禁止从 Windows Update 在线搜索驱动，按键后恢复原值。
rem  自动请求管理员权限。
rem ============================================================

rem ---- 自提权 ----
net session >nul 2>&1
if errorlevel 1 (
    echo 正在请求管理员权限...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)

set "KEY=HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\DriverSearching"
set "VAL=SearchOrderConfig"

rem ---- 读原值（键不存在时按默认 2）----
set "ORIG="
for /f "tokens=3" %%a in ('reg query "%KEY%" /v %VAL% 2^>nul ^| find /i "%VAL%"') do set "ORIG=%%a"
if not defined ORIG set "ORIG=2"

rem ---- 禁止联网搜索驱动 ----
reg add "%KEY%" /v %VAL% /t REG_DWORD /d 0 /f >nul 2>&1
if errorlevel 1 (
    echo [!] 写入失败，请确认已在管理员窗口运行
    pause
    exit /b 1
)
echo [OK] 已禁止联网搜索驱动   SearchOrderConfig: %ORIG% -^> 0
echo.
echo 按任意键恢复并退出...
pause >nul

rem ---- 恢复原值 ----
reg add "%KEY%" /v %VAL% /t REG_DWORD /d %ORIG% /f >nul 2>&1
if errorlevel 1 (
    echo [!] 恢复失败，请手动执行：
    echo     reg add "%KEY%" /v %VAL% /t REG_DWORD /d %ORIG% /f
) else (
    echo [OK] 已恢复 SearchOrderConfig = %ORIG%
)
pause
