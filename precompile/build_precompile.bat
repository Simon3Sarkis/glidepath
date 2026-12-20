@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0\.."
if not exist dist mkdir dist
if not exist dist\obj mkdir dist\obj
rem version information (Properties > Details), numbered from MOD_VERSION in glidepath.cpp
set "GPVER="
for /f tokens^=2^ delims^=^" %%v in ('findstr /c:"MOD_VERSION = " glidepath.cpp') do if not defined GPVER set "GPVER=%%v"
if not defined GPVER (echo MOD_VERSION not found in glidepath.cpp & exit /b 1)
rc /nologo /d GP_VER_NUM=%GPVER:.=,% /d "GP_VER_STR=\"%GPVER%\"" /fo dist\obj\precompile.res precompile\precompile.rc || exit /b 1
cl /nologo /O2 /MT /EHa /W3 /std:c++17 /I. /Fodist\obj\ /Fedist\glidepath-precompile.exe precompile\precompile.cpp precompile\shaderlib.cpp nvext.cpp d3d12.lib dxgi.lib shell32.lib dist\obj\precompile.res || exit /b 1
echo Built dist\glidepath-precompile.exe
