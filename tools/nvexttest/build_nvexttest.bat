@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0\..\.."
if not exist dist\obj\nvexttest mkdir dist\obj\nvexttest
cl /nologo /O2 /MT /EHsc /W3 /std:c++17 /I. /Fodist\obj\nvexttest\ /Fedist\nvexttest.exe tools\nvexttest\nvexttest.cpp pso.cpp rtpso.cpp nvext.cpp uearchive.cpp vtindex.c third_party\minhook\src\hook.c third_party\minhook\src\buffer.c third_party\minhook\src\trampoline.c third_party\minhook\src\hde\hde64.c d3d12.lib dxgi.lib dxguid.lib user32.lib advapi32.lib || exit /b 1
copy /y "%WindowsSdkVerBinPath%x64\dxcompiler.dll" dist\obj\nvexttest\ >nul
copy /y "%WindowsSdkVerBinPath%x64\dxil.dll" dist\obj\nvexttest\ >nul
echo Built dist\nvexttest.exe
