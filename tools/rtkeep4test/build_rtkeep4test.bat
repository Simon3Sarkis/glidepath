@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0\..\.."
if not exist dist\obj\rtkeep4test mkdir dist\obj\rtkeep4test
ml64 /nologo /c /Fodist\obj\rtkeep4test\run4.obj tools\rtkeep4test\run4.asm >nul || exit /b 1
cl /nologo /O2 /MT /EHsc /W3 /std:c++17 /Fodist\obj\rtkeep4test\ /Fedist\rtkeep4test.exe tools\rtkeep4test\rtkeep4test.cpp rtkeep4.cpp third_party\minhook\src\hook.c third_party\minhook\src\buffer.c third_party\minhook\src\trampoline.c third_party\minhook\src\hde\hde64.c dist\obj\rtkeep4test\run4.obj user32.lib || exit /b 1
echo Built dist\rtkeep4test.exe
