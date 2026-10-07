@echo off
setlocal
cd /d "%~dp0"

call :findvc
if not defined VCVARS (
    echo [!] 没找到 Visual Studio 命令行环境。
    echo     请在 "x86 Native Tools Command Prompt" 里手动执行下面两条：
    echo         rc /nologo DriverSearchGuard.rc
    echo         cl /nologo /MT /O2 /EHsc /W3 /utf-8 /DUNICODE /D_UNICODE DriverSearchGuard.cpp DriverSearchGuard.res /link /SUBSYSTEM:WINDOWS,6.01
    pause
    exit /b 1
)
echo 使用: %VCVARS%
call "%VCVARS%" >nul

rc /nologo DriverSearchGuard.rc
if errorlevel 1 ( echo [!] rc 失败 & pause & exit /b 1 )

cl /nologo /MT /O2 /EHsc /W3 /utf-8 /DUNICODE /D_UNICODE DriverSearchGuard.cpp DriverSearchGuard.res ^
   /link /SUBSYSTEM:WINDOWS,6.01
if errorlevel 1 ( echo [!] 编译失败 & pause & exit /b 1 )

echo.
echo [OK] 已生成 DriverSearchGuard.exe
pause
exit /b 0

:findvc
set "VCVARS="
for %%a in (
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\Enterprise\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\Professional\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat"
) do (
  if not defined VCVARS if exist %%a set "VCVARS=%%~a"
)
exit /b 0
