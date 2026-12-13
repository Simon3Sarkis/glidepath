@echo off
rem Builds tools\viewtest\out\viewtest.exe and its stand-in mod d3d12.dll; run.sh runs it with and without the fix
setlocal
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -products * -property installationPath`) do set "V=%%i"
call "%V%\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist out mkdir out
ml64 /nologo /c /Foout\site.obj site.asm || exit /b 1
cl /nologo /O2 /MT /EHsc /W3 /std:c++17 /Foout\ viewtest.cpp out\site.obj /Fe:out\viewtest.exe || exit /b 1
cl /nologo /LD /O2 /MT /EHsc /W3 /std:c++17 /Foout\ moddev.cpp /Fe:out\d3d12.dll /link /EXPORT:D3D12CreateDevice=ModCreate || exit /b 1
