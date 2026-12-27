@echo off
setlocal EnableExtensions EnableDelayedExpansion
set "PRESET=%~1"
if "%PRESET%"=="" set "PRESET=windows-vs2026"

rem The value of ProgramFiles(x86) contains a ')'.  Expanding it with %% at
rem parse time inside a parenthesized block confuses the cmd parser, so
rem hoist both copies here once and read them back with !...! below.
set "PF=%ProgramFiles%"
set "PF86=%ProgramFiles(x86)%"

rem Locate CMake in this order:
rem   1) the copy bundled with Visual Studio 2026 (vswhere discovery)
rem   2) known Visual Studio 18 install directories
rem   3) whatever "cmake" is on PATH
set "CMAKE_EXE="

set "VSWHERE=%PF86%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    set "VSINSTALL="
    "%VSWHERE%" -latest -version "[18.0,19.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > "%TEMP%\oldbox_vs.txt" 2>nul
    if exist "%TEMP%\oldbox_vs.txt" set /p VSINSTALL=<"%TEMP%\oldbox_vs.txt"
    del "%TEMP%\oldbox_vs.txt" >nul 2>nul
    if defined VSINSTALL (
        if exist "!VSINSTALL!\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" (
            set "CMAKE_EXE=!VSINSTALL!\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        )
    )
)

if not defined CMAKE_EXE (
    for %%E in (Community Professional Enterprise BuildTools) do (
        if not defined CMAKE_EXE if exist "!PF!\Microsoft Visual Studio\18\%%E\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" set "CMAKE_EXE=!PF!\Microsoft Visual Studio\18\%%E\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        if not defined CMAKE_EXE if exist "!PF86!\Microsoft Visual Studio\18\%%E\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" set "CMAKE_EXE=!PF86!\Microsoft Visual Studio\18\%%E\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    )
)

if not defined CMAKE_EXE (
    for /f "delims=" %%i in ('where cmake 2^>nul') do if not defined CMAKE_EXE set "CMAKE_EXE=%%i"
)

if not defined CMAKE_EXE (
    echo [error] CMake was not found.
    echo         Install Visual Studio 2026 with the "Desktop development with C++"
    echo         workload, or put cmake.exe on PATH.
    exit /b 1
)

set "CTEST_EXE="
for %%i in ("%CMAKE_EXE%") do if exist "%%~dpictest.exe" set "CTEST_EXE=%%~dpictest.exe"
if not defined CTEST_EXE set "CTEST_EXE=ctest"

echo Using CMake: %CMAKE_EXE%
"%CMAKE_EXE%" --version
if errorlevel 1 goto :fail

rem Fingerprint the toolchain this configure will use (VS instance, MSVC
rem toolset, Windows SDK, CMake version).  A Visual Studio update retires the
rem old MSVC/SDK versions, and a build tree configured with them then fails
rem with confusing MSBuild errors (MSB8020, MSB8036).  When the fingerprint
rem differs from the last configure, reconfigure with --fresh instead of
rem trusting the stale cache.
set "CMAKE_VER="
for /f "usebackq tokens=3" %%V in (`"!CMAKE_EXE!" --version 2^>nul`) do if not defined CMAKE_VER set "CMAKE_VER=%%V"

set "MSVC_TOOLSET="
if defined VSINSTALL for /f "delims=" %%D in ('dir /b /ad "!VSINSTALL!\VC\Tools\MSVC" 2^>nul') do set "MSVC_TOOLSET=%%D"

set "WINSDK_VER="
for /f "delims=" %%D in ('dir /b /ad "!PF86!\Windows Kits\10\Include" 2^>nul') do set "WINSDK_VER=%%D"

set "BINDIR=build\!PRESET:windows-=!"
set "VS_ENV=!VSINSTALL!;!MSVC_TOOLSET!;!WINSDK_VER!;!CMAKE_VER!"
set "ENVFILE=!BINDIR!\.oldbox-vsenv.txt"

set "VS_ENV_OLD="
if exist "!ENVFILE!" set /p VS_ENV_OLD=<"!ENVFILE!"
set "NEED_FRESH="
if defined VS_ENV_OLD if /i not "!VS_ENV_OLD!"=="!VS_ENV!" set "NEED_FRESH=1"
if not defined VS_ENV_OLD if exist "!BINDIR!\CMakeCache.txt" set "NEED_FRESH=1"

echo.
echo [1/3] Configure: %PRESET%
if defined NEED_FRESH (
    echo Visual Studio toolchain changed since the last configure:
    echo     was: !VS_ENV_OLD!
    echo     now: !VS_ENV!
    echo Discarding the stale configuration in !BINDIR! with --fresh...
    "%CMAKE_EXE%" --fresh --preset "%PRESET%"
    if errorlevel 1 (
        echo [note] --fresh is not supported by this CMake, retrying a plain configure...
        "%CMAKE_EXE%" --preset "%PRESET%"
        if errorlevel 1 goto :fail
    )
) else (
    "%CMAKE_EXE%" --preset "%PRESET%"
    if errorlevel 1 goto :fail
)
if not exist "!BINDIR!" md "!BINDIR!"
> "!ENVFILE!" echo !VS_ENV!

echo.
echo [2/3] Build: %PRESET%-release
"%CMAKE_EXE%" --build --preset "%PRESET%-release"
if errorlevel 1 goto :fail

echo.
echo [3/3] Build and run tests
"%CMAKE_EXE%" --build --preset "%PRESET%-release" --target oldbox_tests
if errorlevel 1 goto :fail
"%CTEST_EXE%" --preset "%PRESET%-release" --output-on-failure
if errorlevel 1 goto :fail

echo.
echo Build finished successfully.
echo Run: build\vs2026\Release\oldbox.exe --bios assets\bios\EP-ZXA.bin
exit /b 0

:fail
echo.
echo Build failed.
echo If this happened right after a Visual Studio update, reconfigure by hand:
echo     "%CMAKE_EXE%" --fresh --preset %PRESET%
echo or delete the build directory of the preset and run this script again.
exit /b 1
