@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0\.."
if not exist dist mkdir dist
if not exist dist\obj mkdir dist\obj
cl /nologo /O2 /MT /EHa /W3 /std:c++17 /I. /Fodist\obj\ /Fedist\glidepath-precompile.exe precompile\precompile.cpp precompile\shaderlib.cpp nvext.cpp d3d12.lib dxgi.lib shell32.lib || exit /b 1
echo Built dist\glidepath-precompile.exe
