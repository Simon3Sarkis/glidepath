@echo off
rem Builds tools\duringtest\out\duringtest.exe
setlocal
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -products * -property installationPath`) do set "V=%%i"
call "%V%\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist out mkdir out
cl /nologo /O2 /MT /EHsc /W3 /std:c++17 /Foout\ duringtest.cpp /Fe:out\duringtest.exe d3d12.lib dxgi.lib d3dcompiler.lib user32.lib || exit /b 1
copy /y "%WindowsSdkVerBinPath%x64\dxcompiler.dll" out\ >nul
copy /y "%WindowsSdkVerBinPath%x64\dxil.dll" out\ >nul
