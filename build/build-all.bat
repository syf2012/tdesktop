@echo off
setlocal EnableExtensions

rem ============================================================
rem  build-all.bat - the single entry point for this tdesktop tree
rem
rem  Modes:
rem    build-all.bat                 incremental Release build (auto /MP)
rem    build-all.bat check           diagnose the tree, build nothing
rem    build-all.bat build Release 2 4   explicit: /m:2 and /MP4
rem    build-all.bat configure       wipe out\ and re-run configure
rem    build-all.bat prepare         run the official prepare step (hours)
rem
rem  Why this script exists, and what it works around
rem  ---------------------------------------------------
rem  1. PATH.  After vcvars64.bat this console ends up with a stripped
rem     PATH on this machine - "cmake" and "findstr" both report
rem     "not recognized" even though findstr lives in System32. So
rem     System32, PATHEXT and the cmake location are all set from
rem     absolute paths, and PATH is rebuilt before AND after vcvars.
rem
rem  2. Proxy duplicates.  MSBuild builds a case-insensitive
rem     environment dictionary for the tool process and throws
rem     MSB6001 "An item with the same key has already been added"
rem     when both https_proxy and HTTPS_PROXY exist. Launching from
rem     a bash/CI shell does that; a plain cmd window does not.
rem     The lowercase copies are dropped below.
rem
rem  3. Commit charge.  Telegram.dir/Release/cmake_pch.pch is about
rem     644 MB. With MultiProcessorCompilation the CL task runs one
rem     cl.exe per core and every one of them commits the PCH, so
rem     on a 32 GB box the default /MP runs the commit charge out:
rem         error C3859 / system code 1455 "pagefile is too small"
rem         error C1076 / internal heap limit reached
rem         cl : error D8040 / cannot create child process
rem     The knob is the MSBuild PROPERTY CL_MPCount (NOT an env
rem     variable - CL=/MP2 loses to the command line and cl only
rem     warns D9025). Microsoft.Cl.Common.props maps it to
rem     ProcessorNumber, and Telegram.vcxproj never sets that, so
rem     /p:CL_MPCount=N reaches the CL task as /MPN. It does not
rem     touch the vcxproj, so built objects stay valid and every
rem     retry resumes incrementally.
rem
rem  4. Blind retries waste time.  A ladder that lowers /MP on any
rem     failure re-runs a genuine compile error three times. The
rem     ladder below stops as soon as an attempt produced no new
rem     objects - that is a code error, not a memory problem.
rem
rem  5. Generator.  cmake\run_cmake.py appends "-A x64 -T v143"
rem     whenever no -G is given, and this machine's default
rem     generator is Ninja, which rejects -A. configure mode sets
rem     CMAKE_GENERATOR and wipes out\ (the cache will not switch
rem     generator by itself). Never pass -G explicitly: run_cmake.py
rem     then eats the bare "x64" argument.
rem ============================================================

set "TDESKTOP=F:\Workspace\c++\tdesktop"
set "BUILD_ROOT=F:\Workspace\c++"
set "VCVARS=D:\Environment\VisualStudio\buildtools\VC\Auxiliary\Build\vcvars64.bat"
set "STRAWBERRY=D:\Environment\Strawberry\c\bin"
set "OUT=%TDESKTOP%\out"
set "OBJDIR=%OUT%\Telegram\Telegram.dir\Release"
set "EXE=%OUT%\Release\Telegram.exe"

set "MODE=%~1"
if "%MODE%"=="" set "MODE=build"
set "CONFIG=%~2"
if "%CONFIG%"=="" set "CONFIG=Release"
set "JOBS=%~3"
if "%JOBS%"=="" set "JOBS=2"
set "MPCOUNT=%~4"

rem ---- environment hardening (see note 1 and 2 in the header) ----
if not defined SystemRoot set "SystemRoot=C:\Windows"
if not defined PATHEXT set "PATHEXT=.COM;.EXE;.BAT;.CMD"
rem configure.py refuses to run without COMSPEC, and a stripped shell drops it.
if not defined ComSpec set "ComSpec=%SystemRoot%\System32\cmd.exe"
set "SYS_PATH=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\Wbem"
set "FIND=%SystemRoot%\System32\find.exe"
set "FINDSTR=%SystemRoot%\System32\findstr.exe"
set "PSEXE=%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe"
set "https_proxy="
set "http_proxy="

rem  No PDB for non-Debug builds.  cmake\options_win.cmake passes /DEBUG
rem  for every non-Debug configuration, so every link rewrites a ~4 GB
rem  out\Release\Telegram.pdb.  link.exe applies the _LINK_ environment
rem  variable AFTER the command line, so /DEBUG:NONE wins over the
rem  /DEBUG the project asks for.  Verified: /DEBUG + _LINK_=/DEBUG:NONE
rem  produces no .pdb.  Debug builds keep their PDBs.
if /I not "%CONFIG%"=="Debug" set "_LINK_=/DEBUG:NONE"

set "CMAKE_EXE="
for %%C in (
    "%STRAWBERRY%\cmake.exe"
    "D:\Environment\VisualStudio\buildtools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    "%ProgramFiles%\CMake\bin\cmake.exe"
) do if not defined CMAKE_EXE if exist %%C set "CMAKE_EXE=%%~C"

set "PYEXE="
for %%P in (
    "C:\Users\syf20\.workbuddy-ai\binaries\python\versions\3.13.12\python.exe"
    "D:\Environment\Python\Python313\python.exe"
) do if not defined PYEXE if exist %%P set "PYEXE=%%~P"

if /I "%MODE%"=="check" goto do_check
if /I "%MODE%"=="build" goto do_build
if /I "%MODE%"=="configure" goto do_configure
if /I "%MODE%"=="prepare" goto do_prepare
goto usage

rem ============================================================
rem  check - read only, nothing is built
rem ============================================================
:do_check
echo ==== environment ====
echo   tdesktop      %TDESKTOP%
echo   build root    %BUILD_ROOT%
if exist "%TDESKTOP%\Telegram\CMakeLists.txt" (echo   source tree   OK) else (echo   source tree   MISSING)
if exist "%VCVARS%" (echo   vcvars64      OK) else (echo   vcvars64      MISSING)
if defined CMAKE_EXE (echo   cmake         %CMAKE_EXE%) else (echo   cmake         MISSING)
if exist "%OUT%\Telegram.sln" (echo   out\          configured) else (echo   out\          NOT configured - run: build-all.bat configure)

echo.
echo ==== prepared dependencies ====
call :count_keys "%BUILD_ROOT%\Libraries\win64\cache_keys" LIBKEYS
call :count_keys "%BUILD_ROOT%\ThirdParty\cache_keys" TPKEYS
echo   Libraries keys %LIBKEYS% / 30
echo   ThirdParty keys %TPKEYS% / 6
if exist "%BUILD_ROOT%\Libraries\win64\command.bat" echo   WARNING command.bat still present - prepare did not finish
if exist "%BUILD_ROOT%\Libraries\win64\Qt-6.11.2\lib\Qt6BundledLibpng.lib" (echo   Qt6BundledLibpng OK) else (echo   Qt6BundledLibpng MISSING - Qt was configured with system png)

echo.
echo ==== local patches this tree needs ====
call :has_text "%TDESKTOP%\Telegram\SourceFiles\platform\win\wallet_protection_win.cpp" "TD_WALLET_WINDOW_OWNED_HELLO" WALLET_OK
if "%WALLET_OK%"=="1" (echo   wallet SDK switch      applied) else (echo   wallet SDK switch      MISSING - run: python patch-wallet-sdk.py)
call :has_text "%TDESKTOP%\cmake\external\cmark_gfm\CMakeLists.txt" "utf-8" CMARK_OK
if "%CMARK_OK%"=="1" (echo   cmark-gfm /utf-8       applied) else (echo   cmark-gfm /utf-8       MISSING - CP936 build will fail with C2220)
if exist "%BUILD_ROOT%\Libraries\win64\patches\qtbase_6.11.2\0081-escape-plus-in-syncqt-regex.patch" (echo   qt syncqt regex patch  present) else (echo   qt syncqt regex patch  MISSING - Qt rebuild will fail on "c++" in the path)

echo.
echo ==== progress ====
call :count_obj
echo   objects on disk %OBJ_COUNT%
if defined PYEXE (
    "%PYEXE%" "%~dp0build-progress.py"
) else (
    echo   run build-progress.py for the exact remaining count
)
if exist "%EXE%" (
    for %%F in ("%EXE%") do echo   exe           %%~zF bytes  %%~tF
) else (
    echo   exe           not built yet
)
exit /b 0

rem ============================================================
rem  build - the normal entry point
rem ============================================================
:do_build
call :prepare_env
if errorlevel 1 goto fail_env
if not exist "%OUT%\Telegram.sln" goto no_sln

echo.
echo [1/3] commit memory
call :print_mem
echo [2/3] objects before
call :count_obj
set "OBJ_BEFORE=%OBJ_COUNT%"
echo       %OBJ_BEFORE%
cd /d "%OUT%"
if errorlevel 1 goto no_sln

if not "%MPCOUNT%"=="" goto single_run

rem ---- ladder: /MP4 -> /MP2 -> /MP1, stop early on a code error ----
call :run_mp 4
if not errorlevel 1 goto build_done
call :check_progress
if "%PROGRESSED%"=="0" goto stop_code_error
call :run_mp 2
if not errorlevel 1 goto build_done
call :check_progress
if "%PROGRESSED%"=="0" goto stop_code_error
call :run_mp 1
if not errorlevel 1 goto build_done
goto stop_build_error

:single_run
call :run_mp %MPCOUNT%
if not errorlevel 1 goto build_done
goto stop_build_error

:build_done
echo.
echo [3/3] result
call :count_obj
echo       objects now %OBJ_COUNT%  ^(was %OBJ_BEFORE%^)
if not exist "%EXE%" goto no_exe
for %%F in ("%EXE%") do echo [ok] %%~fF
for %%F in ("%EXE%") do echo      %%~zF bytes   %%~tF
if /I not "%CONFIG%"=="Debug" if exist "%OUT%\%CONFIG%\Telegram.pdb" (
    del /f /q "%OUT%\%CONFIG%\Telegram.pdb" 2>nul
    if not exist "%OUT%\%CONFIG%\Telegram.pdb" echo      removed stale Telegram.pdb
)
echo ==== BUILD OK ====
exit /b 0

rem ============================================================
rem  configure - wipe out\ and let the official script regenerate it
rem ============================================================
:do_configure
call :prepare_env
if errorlevel 1 goto fail_env

set "API_ID="
set "API_HASH="
if exist "%OUT%\CMakeCache.txt" for /f "tokens=2 delims==" %%A in ('"%FINDSTR%" /b /c:"TDESKTOP_API_ID:" "%OUT%\CMakeCache.txt"') do set "API_ID=%%A"
if exist "%OUT%\CMakeCache.txt" for /f "tokens=2 delims==" %%A in ('"%FINDSTR%" /b /c:"TDESKTOP_API_HASH:" "%OUT%\CMakeCache.txt"') do set "API_HASH=%%A"
if not defined API_ID set "API_ID=%TDESKTOP_API_ID%"
if not defined API_HASH set "API_HASH=%TDESKTOP_API_HASH%"
if not defined API_ID goto no_api
if not defined API_HASH goto no_api

echo [1/3] credentials
echo       api id   %API_ID%
echo       api hash %API_HASH%
echo [2/3] removing %OUT%
if exist "%OUT%" rmdir /s /q "%OUT%"
if exist "%OUT%" goto wipe_failed
echo [3/3] configure with the Visual Studio generator
set "CMAKE_GENERATOR=Visual Studio 17 2022"
cd /d "%TDESKTOP%\Telegram"
if errorlevel 1 goto no_sln
call configure.bat x64 -D TDESKTOP_API_ID=%API_ID% -D TDESKTOP_API_HASH=%API_HASH%
if errorlevel 1 goto configure_failed
if not exist "%OUT%\Telegram.sln" goto configure_failed
echo ==== CONFIGURE OK ====
echo next: build-all.bat build
exit /b 0

rem ============================================================
rem  prepare - official dependency step, takes hours
rem ============================================================
:do_prepare
echo [prepare] this downloads and builds every third party dependency.
echo [prepare] it takes hours and needs the ghfast.top git mirror to be
echo [prepare] configured, plus the ATL component in VS Build Tools.
echo [prepare] success has no "All done" line - the test is
echo [prepare]   %BUILD_ROOT%\Libraries\win64\cache_keys  (30 files)
echo [prepare]   %BUILD_ROOT%\ThirdParty\cache_keys      (6 files)
echo [prepare]   and no command.bat left behind
echo.
set "CMAKE_GENERATOR=Visual Studio 17 2022"
cd /d "%TDESKTOP%\Telegram\build\prepare"
if errorlevel 1 goto fail_env
call win.bat
echo [prepare] finished with code %ERRORLEVEL%
exit /b %ERRORLEVEL%

rem ============================================================
rem  helpers
rem ============================================================
:prepare_env
if not exist "%VCVARS%" goto fail_env
if not defined CMAKE_EXE goto fail_env
if not exist "%TDESKTOP%\Telegram\CMakeLists.txt" goto fail_env
set "TOOL_PATH=%SYS_PATH%;%STRAWBERRY%;%BUILD_ROOT%\ThirdParty\msys64\ucrt64\bin"
set "PATH=%TOOL_PATH%;%PATH%"
echo [env] cmake = %CMAKE_EXE%
"%CMAKE_EXE%" --version | "%FINDSTR%" /b /c:"cmake version"
call "%VCVARS%"
if errorlevel 1 goto fail_env
if not exist "%VCToolsInstallDir%bin\Hostx64\x64\cl.exe" goto fail_env
set "PATH=%VCToolsInstallDir%bin\Hostx64\x64;%TOOL_PATH%;%PATH%"
rem configure.bat calls a bare "python", and prepare.py needs it too.
if defined PYEXE for %%D in ("%PYEXE%") do set "PATH=%%~dpD;%PATH%"
echo [env] cl    = %VCToolsInstallDir%bin\Hostx64\x64\cl.exe
exit /b 0

:run_mp
set "MPC=%~1"
echo.
echo [3/3] build %CONFIG% with /m:%JOBS% /p:CL_MPCount=%MPC%
echo       start    %DATE% %TIME%
"%CMAKE_EXE%" --build . --config %CONFIG% --target Telegram -- /m:%JOBS% /p:CL_MPCount=%MPC%
set "RC=%ERRORLEVEL%"
echo       end      %DATE% %TIME%   rc=%RC%
exit /b %RC%

:check_progress
set "PROGRESSED=0"
set "PREV=%OBJ_BEFORE%"
call :count_obj
set "OBJ_BEFORE=%OBJ_COUNT%"
if not "%OBJ_COUNT%"=="%PREV%" set "PROGRESSED=1"
exit /b 0

:count_obj
set "OBJ_COUNT=0"
if exist "%OBJDIR%" for /f %%N in ('dir /b /s "%OBJDIR%\*.obj" 2^>nul') do set /a OBJ_COUNT+=1
exit /b 0

:count_keys
set "KEYCOUNT=0"
if exist "%~1" for /f %%N in ('dir /b "%~1" 2^>nul') do set /a KEYCOUNT+=1
set "%~2=%KEYCOUNT%"
exit /b 0

:has_text
set "%~3=0"
if not exist "%~1" exit /b 0
"%FINDSTR%" /c:"%~2" "%~1" >nul 2>&1
if not errorlevel 1 set "%~3=1"
exit /b 0

:print_mem
if not exist "%PSEXE%" exit /b 0
"%PSEXE%" -NoProfile -Command "$o=Get-CimInstance Win32_OperatingSystem; '      commit free MB = ' + [int]($o.FreeVirtualMemory/1MB) + '   limit MB = ' + [int]($o.TotalVirtualMemorySize/1MB)"
exit /b 0

rem ============================================================
rem  errors
rem ============================================================
:usage
echo build-all.bat [build^|check^|configure^|prepare] [config] [jobs] [mpcount]
echo.
echo   build-all.bat                 incremental Release build, auto /MP ladder
echo   build-all.bat check           diagnose the tree, build nothing
echo   build-all.bat build Release 2 4   explicit /m:2 and /MP4
echo   build-all.bat configure       wipe out\ and re-run configure
echo   build-all.bat prepare         official dependency step (hours)
exit /b 1

:fail_env
echo [error] environment is not ready - run: build-all.bat check
exit /b 1
:no_sln
echo [error] %OUT%\Telegram.sln not found - run: build-all.bat configure
exit /b 1
:no_exe
echo [warn] build reported success but %EXE% is missing
exit /b 1
:no_api
echo [error] no TDESKTOP_API_ID / TDESKTOP_API_HASH found.
echo         either keep an existing out\CMakeCache.txt, or set them:
echo             set TDESKTOP_API_ID=123456
echo             set TDESKTOP_API_HASH=abcdef...
exit /b 1
:wipe_failed
echo [error] could not remove %OUT% - close Visual Studio and any running Telegram.exe
exit /b 1
:configure_failed
echo [error] configure failed, see output above
exit /b 1
:stop_code_error
echo.
echo [error] the build failed and produced NO new objects.
echo         That is a compile or link error, not a memory problem -
echo         lowering /MP again would only waste time. Look for
echo         "error C" / "error LNK" in the output above.
exit /b 1
:stop_build_error
echo.
echo [error] build failed even at /MP1.
echo         If the output above shows C3859 / C1076 / D8040 / code 1455
echo         the machine is out of commit charge: close other apps, or
echo         rerun with  build-all.bat build Release 1 1
exit /b 1
