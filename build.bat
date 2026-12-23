@echo off
rem Builds dist\winmm.dll (x64) - Glidepath - and the same file as
rem dist\version.dll (use whichever the game loads). Needs Visual Studio (or the
rem Build Tools) with the "Desktop development with C++" workload; run from
rem anywhere. Based on Ishimura Patch's build.bat.
rem
rem   build.bat       the DLL players get: dist\winmm.dll
rem   build.bat dev   the same code plus the tools for finding causes (GPU timer, driver call log, shader key probe,
rem                   frame pictures, input replay ...; diagstubs.cpp says which): dist\dev\winmm.dll. Its log says
rem                   "dev" in the first line. Never in a download: tools\release_check.py stops it.
setlocal
set "OUT=dist"
set "DIAG=diagstubs.cpp"
set "DEV="
if /i "%~1"=="dev" (
  set "OUT=dist\dev"
  set "DIAG=keyprobe.cpp gpudiag.cpp w3rt.cpp bench.cpp scachelog.cpp input.cpp functimer.cpp"
  set "DEV=/DGP_DEV"
)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist dist mkdir dist
if not exist %OUT%\obj mkdir %OUT%\obj
rem The build stamp in the log's first line: the commit built from, and
rem whether the working copy had uncommitted changes.
set "BUILD_ID=no git"
for /f %%h in ('git rev-parse --short HEAD 2^>nul') do set "BUILD_ID=%%h"
rem (git status also sees new files that were never committed, which git diff does not)
set "DIRTY="
for /f %%x in ('git status --porcelain 2^>nul') do set "DIRTY=1"
if defined DIRTY if not "%BUILD_ID%"=="no git" set "BUILD_ID=%BUILD_ID% + local changes"
> dist\build_id.h echo #define BUILD_ID "%BUILD_ID%"
rem the overlay's shaders (overlay.cpp), compiled into headers
fxc /nologo /T vs_5_0 /E VS /Vn g_overlayVS /Fh dist\overlay_vs.h overlay.hlsl >nul || exit /b 1
fxc /nologo /T ps_5_0 /E PS /Vn g_overlayPS /Fh dist\overlay_ps.h overlay.hlsl >nul || exit /b 1
rem version information (Properties > Details), numbered from MOD_VERSION in glidepath.cpp
set "GPVER="
for /f tokens^=2^ delims^=^" %%v in ('findstr /c:"MOD_VERSION = " glidepath.cpp') do if not defined GPVER set "GPVER=%%v"
if not defined GPVER (echo MOD_VERSION not found in glidepath.cpp & exit /b 1)
rc /nologo /d GP_VER_NUM=%GPVER:.=,% /d "GP_VER_STR=\"%GPVER%\"" /fo %OUT%\obj\glidepath.res glidepath.rc || exit /b 1
rem proxy_exports.h / glidepath.def come from tools\gen_proxy.py (committed)
rem /Z7, /DEBUG and /PDBALTPATH: names for crash addresses in glidepath.pdb (kept here, not shipped); the DLL itself only gets
rem the file name "glidepath.pdb". glidepath.def names the DLL inside (LIBRARY), whatever the game loads it as. /OPT and /INCREMENTAL keep the code as it is without them. /RELEASE fills in the checksum.
rem Never /guard:cf: Glidepath calls functions inside the game that it finds by searching, and a game built with that
rem protection would be closed by Windows at the first such call.
cl /nologo /MP8 /LD /O2 /Z7 /MT /EHsc /W3 /std:c++17 %DEV% /Idist /Fo%OUT%\obj\ /Fe%OUT%\winmm.dll ^
   glidepath.cpp ue5.cpp pso.cpp sampler.cpp uecon.cpp proxy.cpp pacing.cpp overlay.cpp readymsg.cpp prefetch.cpp safemode.cpp latency.cpp displaycache.cpp deviceio.cpp driverheap.cpp env.cpp mono.cpp levelstream.cpp asbatch.cpp excelog.cpp focuslog.cpp w3prox.cpp preload.cpp rtpso.cpp nvext.cpp sweeplog.cpp skylight.cpp skytimer.cpp dlssspare.cpp corepin.cpp rtkeep.cpp rtkeep4.cpp reflspread.cpp gcpurge.cpp allocinfo.cpp widgetlog.cpp rtnowait.cpp diagnose.cpp directviews.cpp uearchive.cpp vtindex.c %DIAG% ^
   third_party\minhook\src\hook.c third_party\minhook\src\buffer.c ^
   third_party\minhook\src\trampoline.c third_party\minhook\src\hde\hde64.c ^
   %OUT%\obj\glidepath.res /link /DEF:glidepath.def /MAP:%OUT%\winmm.map ^
   /DEBUG:FULL /OPT:REF /OPT:ICF /INCREMENTAL:NO /PDB:%OUT%\glidepath.pdb /PDBALTPATH:glidepath.pdb /RELEASE /IGNORE:4070 || exit /b 1
del /q %OUT%\winmm.exp %OUT%\winmm.lib %OUT%\glidepath.exp %OUT%\glidepath.lib 2>nul
copy /y %OUT%\winmm.dll %OUT%\version.dll >nul || exit /b 1
echo Built %OUT%\winmm.dll (and the same file as %OUT%\version.dll)
