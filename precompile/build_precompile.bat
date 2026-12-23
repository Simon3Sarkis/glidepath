@echo off
rem   build_precompile.bat       the shader preparer players get: dist\glidepath-precompile.exe
rem   build_precompile.bat dev   with the reader for a game's own shader files (shaderlib.cpp: --library, --rule-check), which
rem                              the Manager doesn't use yet: dist\dev\glidepath-precompile.exe. Never in a download.
setlocal
set "OUT=dist"
set "LIBSRC="
set "DEV="
if /i "%~1"=="dev" (
  set "OUT=dist\dev"
  set "LIBSRC=precompile\shaderlib.cpp"
  set "DEV=/DGP_DEV"
)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0\.."
if not exist dist mkdir dist
if not exist %OUT%\obj mkdir %OUT%\obj
rem version information (Properties > Details), numbered from MOD_VERSION in glidepath.cpp
set "GPVER="
for /f tokens^=2^ delims^=^" %%v in ('findstr /c:"MOD_VERSION = " glidepath.cpp') do if not defined GPVER set "GPVER=%%v"
if not defined GPVER (echo MOD_VERSION not found in glidepath.cpp & exit /b 1)
rc /nologo /d GP_VER_NUM=%GPVER:.=,% /d "GP_VER_STR=\"%GPVER%\"" /fo %OUT%\obj\precompile.res precompile\precompile.rc || exit /b 1
cl /nologo /MP4 /O2 /Z7 /MT /EHa /W3 /std:c++17 %DEV% /I. /Fo%OUT%\obj\ /Fe%OUT%\glidepath-precompile.exe precompile\precompile.cpp nvext.cpp %LIBSRC% ^
   d3d12.lib dxgi.lib shell32.lib %OUT%\obj\precompile.res /link /MANIFEST:EMBED /MANIFESTUAC:NO /MANIFESTINPUT:precompile\precompile.manifest ^
   /DEBUG:FULL /OPT:REF /OPT:ICF /INCREMENTAL:NO /PDB:%OUT%\glidepath-precompile.pdb /PDBALTPATH:glidepath-precompile.pdb /RELEASE || exit /b 1
echo Built %OUT%\glidepath-precompile.exe
