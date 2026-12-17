@echo off
setlocal

rem ============================================================
rem  Build the Telegram target of the local tdesktop tree.
rem
rem  Usage:
rem    build-tdesktop.bat auto             Release, /m:2, /MP 4 -> 2 -> 1 ladder
rem    build-tdesktop.bat low              Release, /m:1, /MP2  (safest)
rem    build-tdesktop.bat                  Release, /m:4, default /MP
rem    build-tdesktop.bat Debug            Debug,   /m:4, default /MP
rem    build-tdesktop.bat Release 2 4      Release, /m:2, /MP4
rem
rem  WHY /MP MATTERS HERE
rem  Telegram.dir/Release/cmake_pch.pch is about 674 MB. With
rem  MultiProcessorCompilation the CL task runs one cl.exe per core and
rem  the PCH has to be committed for each of them. /m:N multiplies that
rem  by N projects. On a 32 GB box that runs the commit charge out:
rem      error C3859 / system code 1455 "pagefile is too small"
rem      error C1076 / internal heap limit reached
rem      cl : error D8040 / cannot create or talk to child process
rem
rem  The knob is the MSBuild PROPERTY CL_MPCount (not an environment
rem  variable - a CL=... env var is overridden by the command line, cl
rem  reports D9025 and the command line wins). Microsoft.Cl.Common.props
rem  has:
rem      <ProcessorNumber Condition="'$(CL_MPCount)' != ''">$(CL_MPCount)</ProcessorNumber>
rem  and Telegram.vcxproj never sets ProcessorNumber, so /p:CL_MPCount=N
rem  reaches the CL task as /MPN.
rem
rem  This does NOT touch the vcxproj, so the already-built objects stay
rem  valid and every retry resumes incrementally.
rem ============================================================

set "TDESKTOP=F:\Workspace\c++\tdesktop"
set "VCVARS=D:\Environment\VisualStudio\buildtools\VC\Auxiliary\Build\vcvars64.bat"
set "STRAWBERRY=D:\Environment\Strawberry\c\bin"

set "MODE=%~1"
set "CONFIG=%~1"
set "JOBS=%~2"
set "MPCOUNT=%~3"

set "AUTO=0"
set "MPLIST="

if /I "%MODE%"=="auto" (
    set "AUTO=1"
    set "CONFIG=Release"
    set "JOBS=2"
)
if /I "%MODE%"=="low" (
    set "CONFIG=Release"
    set "JOBS=1"
    set "MPCOUNT=2"
)
if "%CONFIG%"=="" set "CONFIG=Release"
if "%JOBS%"=="" set "JOBS=4"

if not defined SystemRoot set "SystemRoot=C:\Windows"
if not defined PATHEXT set "PATHEXT=.COM;.EXE;.BAT;.CMD"
set "SYS_PATH=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\Wbem"
set "FINDSTR=%SystemRoot%\System32\findstr.exe"
set "PSEXE=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"

rem  MSBuild builds a case-insensitive environment dictionary for the
rem  tool process and throws MSB6001 "An item with the same key has
rem  already been added" when both https_proxy and HTTPS_PROXY exist.
rem  That happens when this script is launched from a bash/CI shell.
rem  Dropping the lowercase copies is harmless for a local build.
set "https_proxy="
set "http_proxy="

rem  No PDB for non-Debug builds.  cmake\options_win.cmake passes /DEBUG
rem  for every non-Debug configuration, so every link rewrites a ~4 GB
rem  out\Release\Telegram.pdb.  link.exe applies the _LINK_ environment
rem  variable AFTER the command line, so /DEBUG:NONE wins over the
rem  /DEBUG the project asks for.  Verified: /DEBUG + _LINK_=/DEBUG:NONE
rem  produces no .pdb.  Debug builds keep their PDBs.
if /I not "%CONFIG%"=="Debug" set "_LINK_=/DEBUG:NONE"

if not exist "%TDESKTOP%\out\Telegram.sln" goto no_sln
if not exist "%VCVARS%" goto no_vcvars

set "CMAKE_EXE="
for %%C in (
    "%STRAWBERRY%\cmake.exe"
    "D:\Environment\VisualStudio\buildtools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    "%ProgramFiles%\CMake\bin\cmake.exe"
) do if not defined CMAKE_EXE if exist %%C set "CMAKE_EXE=%%~C"
if not defined CMAKE_EXE goto no_cmake

set "TOOL_PATH=%SYS_PATH%;%STRAWBERRY%;%TDESKTOP%\..\ThirdParty\msys64\ucrt64\bin"
set "PATH=%TOOL_PATH%;%PATH%"

echo [0/4] commit memory before build
if not exist "%PSEXE%" goto skip_mem
"%PSEXE%" -NoProfile -Command "$o=Get-CimInstance Win32_OperatingSystem; '    commit free MB = ' + [int]($o.FreeVirtualMemory/1MB) + '   limit MB = ' + [int]($o.TotalVirtualMemorySize/1MB)"
:skip_mem

echo [1/4] load vcvars64
call "%VCVARS%"
if errorlevel 1 goto no_vcvars
if not exist "%VCToolsInstallDir%bin\Hostx64\x64\cl.exe" goto no_vcvars
set "PATH=%VCToolsInstallDir%bin\Hostx64\x64;%TOOL_PATH%;%PATH%"

echo [2/4] cmake = %CMAKE_EXE%
"%CMAKE_EXE%" --version
cd /d "%TDESKTOP%\out"
if errorlevel 1 goto no_sln

if "%AUTO%"=="1" goto auto_ladder

echo [3/4] build Telegram ^(%CONFIG%, %JOBS% jobs, /MP=%MPCOUNT%^)
if "%MPCOUNT%"=="" (
    "%CMAKE_EXE%" --build . --config %CONFIG% --target Telegram -- /m:%JOBS%
) else (
    "%CMAKE_EXE%" --build . --config %CONFIG% --target Telegram -- /m:%JOBS% /p:CL_MPCount=%MPCOUNT%
)
if errorlevel 1 goto build_fail
goto build_ok

rem ------------------------------------------------------------
rem  auto: try /MP4, then /MP2, then /MP1. Objects already built
rem  are kept, so each retry resumes where the previous one died.
rem ------------------------------------------------------------
:auto_ladder
call :run_mp 4
if not errorlevel 1 goto build_ok
call :run_mp 2
if not errorlevel 1 goto build_ok
call :run_mp 1
if not errorlevel 1 goto build_ok
goto build_fail

:run_mp
set "MPC=%~1"
echo.
echo [3/4] attempt with /m:%JOBS% /p:CL_MPCount=%MPC%
echo       (if this one dies on C3859 / C1076 / D8040 the next attempt
echo        uses a lower /MP; built objects are kept)
echo.
"%CMAKE_EXE%" --build . --config %CONFIG% --target Telegram -- /m:%JOBS% /p:CL_MPCount=%MPC%
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" echo [retry] /MP%MPC% did not finish
exit /b %RC%

:build_ok
echo [4/4] done
echo ==== BUILD OK ====
if exist "%TDESKTOP%\out\%CONFIG%\Telegram.exe" (
    for %%F in ("%TDESKTOP%\out\%CONFIG%\Telegram.exe") do echo [ok] %%~fF  %%~zF bytes
) else (
    echo [warn] build succeeded but out\%CONFIG%\Telegram.exe was not found
)
if /I not "%CONFIG%"=="Debug" if exist "%TDESKTOP%\out\%CONFIG%\Telegram.pdb" (
    del /f /q "%TDESKTOP%\out\%CONFIG%\Telegram.pdb" 2>nul
    if not exist "%TDESKTOP%\out\%CONFIG%\Telegram.pdb" echo      removed stale Telegram.pdb
)
exit /b 0

:no_sln
echo [error] %TDESKTOP%\out\Telegram.sln not found - run configure first
exit /b 1
:no_vcvars
echo [error] vcvars64.bat failed or is missing
exit /b 1
:no_cmake
echo [error] cmake.exe not found in any known location
exit /b 1
:build_fail
echo [error] build failed, see output above
exit /b 1
