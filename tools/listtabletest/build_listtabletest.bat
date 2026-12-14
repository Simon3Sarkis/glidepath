@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0\..\.."
if not exist dist\obj\listtabletest mkdir dist\obj\listtabletest
cl /nologo /O2 /MT /EHsc /W3 /std:c++17 /Fodist\obj\listtabletest\ /Fedist\listtabletest.exe tools\listtabletest\listtabletest.cpp || exit /b 1
cl /nologo /O2 /MT /EHsc /W3 /std:c++17 /DSYSTEM_D3D12 /Fodist\obj\listtabletest\ /Fedist\listtabletest_sys.exe tools\listtabletest\listtabletest.cpp || exit /b 1
echo Built dist\listtabletest.exe
