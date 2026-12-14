@echo off
rem Builds tools\dlsssparetest\out\dlsssparetest.exe
setlocal
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -products * -property installationPath`) do set "V=%%i"
call "%V%\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist out mkdir out
cl /nologo /O2 /MT /EHsc /W3 /std:c++17 /Foout\ dlsssparetest.cpp /Fe:out\dlsssparetest.exe d3d12.lib dxgi.lib user32.lib advapi32.lib || exit /b 1
