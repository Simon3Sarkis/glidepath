@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0\..\.."
if not exist dist\obj\uefiletest mkdir dist\obj\uefiletest
cl /nologo /O2 /MT /EHsc /W3 /std:c++17 /Fodist\obj\uefiletest\ /Fedist\uefiletest.exe tools\uefiletest\uefiletest.cpp ue5.cpp || exit /b 1
echo Built dist\uefiletest.exe
