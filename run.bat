@echo off
setlocal EnableExtensions
cd /d "%~dp0"

rem ------------------------------------------------------------------
rem  OldBox test launcher: boots the original Award BIOS (EP-ZXA.bin)
rem  in a window.  Ctrl+F1 = HUD (console for floppy/CD swap and pause,
rem  profiler, fullscreen, screenshot without HUD, live scheduler clock).
rem ------------------------------------------------------------------

set "EXE=build\vs2026\Release\oldbox.exe"
if not exist "%EXE%" set "EXE=build\vs2022\Release\oldbox.exe"
if not exist "%EXE%" (
    echo [ERROR] %EXE% not found.
    echo         Build it first: run  build-windows.bat
    pause
    exit /b 1
)

set "BIOS=assets\bios\EP-ZXA.bin"
set "VGABIOS=assets\vga\S3Trio64_1_14-04.bin"
set "FLOPPY=assets\floppy\freedos1440.img"
set "GAMEFLOPPY=assets\floppy\freedos-games.img"
set "GAMEDISK=assets\floppy\Megafortress_3.5_Disk.IMA"
set "MEMTEST=assets\floppy\MEMTEST.IMG"
set "DD2FLOPPY=assets\floppy\dd2.img"
set "HDD=assets\hdd\oldbox-hdd-500mb.img"
if not defined WIN95ISO set "WIN95ISO=C:\Isos\Windows95OSR2.iso"
set "WIN95HDD=assets\hdd\win95-hdd.img"
set "WIN95MSFLOPPY=assets\floppy\msdos7-win95.img"
set "HDDBOOT=assets\floppy\hddboot.img"

echo ==============================================================
echo   OldBox - Award BIOS ^(EP-ZXA^) test launcher
echo ==============================================================
echo.
echo   [1] Boot BIOS, press Del yourself to enter Setup
echo   [2] Boot BIOS, Del is pressed automatically -^> Setup
echo   [3] Boot BIOS with the FreeDOS 1.44M floppy  (A: only)
echo   [4] Boot BIOS with 500 MB primary-master HDD
echo   [5] FreeDOS A: ^(EMS: JEMM386^) + Megafortress B: + 500 MB HDD C:
echo       ^(install/run a game: B:INSTALL, then C:\GAMES\...^)
echo   [6] Boot the Memtest86+ floppy
echo   [7] Headless smoke test 40 s, print text screen to console
echo   [8] Headless: auto-enter Setup and save setup.ppm
echo   [9] Boot Dangerous Dave 2 (FreeDOS + DD2 on one floppy)
echo   [11] Windows 95 OSR2 setup: MS-DOS 7 A: + MSCDEX, CD D:, HDD C:
echo   [12] Boot installed Windows 95 from HDD (chainloader floppy)
echo   [13] Boot installed Windows 95 from HDD (BIOS boot, no floppy,
echo        WORLD9 CD on D:; press F1 past the floppy-fail message)
echo   [14] OldBox game library (launcher: scans, DB, HDD/floppy targets)
echo.
set /p "CHOICE=Choice [1-9,11-14]: "

if "%CHOICE%"=="1" goto :win
if "%CHOICE%"=="2" goto :win_del
if "%CHOICE%"=="3" goto :win_floppy
if "%CHOICE%"=="4" goto :win_hdd
if "%CHOICE%"=="5" goto :win_game
if "%CHOICE%"=="6" goto :win_memtest
if "%CHOICE%"=="7" goto :headless
if "%CHOICE%"=="8" goto :headless_shot
if "%CHOICE%"=="9" goto :win_dd2
if "%CHOICE%"=="11" goto :win95ms
if "%CHOICE%"=="12" goto :win95boot
if "%CHOICE%"=="13" goto :win95hdd
if "%CHOICE%"=="14" goto :library
echo Unknown choice.
pause
exit /b 1

:win
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --hdd "%HDD%"
goto :eof

:win_del
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --hdd "%HDD%" --press-del
goto :eof

:win_floppy
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --floppy "%FLOPPY%" --hdd "%HDD%"
goto :eof

:win_hdd
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --hdd "%HDD%"
goto :eof

:win_game
echo.
echo   Boot order: A: = FreeDOS (HIMEMX, DOS=HIGH, JEMM386 EMS), B: = Megafortress 720K,
echo               C: = 500 MB HDD
echo   Install the game once:  B:  then  INSTALL  to install to C:.
echo   Run the installed game:  C:  then  CD \MEGA  then  MEGA.
echo   EMS-hungry games (The Elder Scrolls: Arena) run out of the box:
echo   C:  then  CD \GAMES\ARENA  then  A.  Arena needs an EMS driver and
echo   prints "Not enough EMS...." without one.
echo   Sound Blaster: port 220h, DMA 1. Match the IRQ to the game's setup.
echo   Installed MM5/XEEN expects IRQ 7; the emulator normally uses IRQ 5.
echo.
set "SBIRQ=5"
set /p "SBIRQ=Sound Blaster IRQ [5/7/9/10, Enter=5, MM5=7]: "
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --floppy "%GAMEFLOPPY%" --floppy-b "%GAMEDISK%" --hdd "%HDD%" --sb-irq "%SBIRQ%"
goto :eof

:win_memtest
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --floppy "%MEMTEST%"
goto :eof

:win_dd2
echo.
echo   Boots A: = FreeDOS + Dangerous Dave 2, AUTOEXEC starts DAVE2.EXE.
echo   Built from the correctly unpacked DAVE2_UNPACKED.EXE and the original
echo   data in C:\Work\dave2\re\ref\orig (not the holey C:\Games\DD2 copy).
echo.
if not exist "%DD2FLOPPY%" (
    echo [ERROR] %DD2FLOPPY% not found. Build it with:
    echo         python tools/make_dd2_floppy.py
    pause
    exit /b 1
)
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --floppy "%DD2FLOPPY%"
goto :eof

:headless
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --headless --seconds 40 --dump-text
goto :eof

:headless_shot
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --headless --seconds 45 --press-del --screenshot setup.ppm
if exist setup.ppm echo Screenshot saved: setup.ppm  ^(convert with ffmpeg -i setup.ppm setup.png^)
goto :eof

:win95ms
echo.
echo   Boot order: A: = MS-DOS 7 + HIMEM.SYS + QCDROM + MSCDEX
echo               C: = clean 500 MB HDD  (%WIN95HDD%)
echo               D: = Windows 95 OSR2 CD (%WIN95ISO%)
echo.
echo   At the A:\^> prompt type:  D:  then  SETUP
echo.
if not exist "%WIN95MSFLOPPY%" (
    echo [ERROR] %WIN95MSFLOPPY% not found. Build it with:
    echo         py -3 tools\make_msdos7_floppy.py
    pause
    exit /b 1
)
if not exist "%WIN95HDD%" (
    echo [ERROR] %WIN95HDD% not found. Build it with:
    echo         py -3 tools\make_win95_hdd.py
    pause
    exit /b 1
)
if not exist "%WIN95ISO%" (
    echo [ERROR] Windows 95 OSR2 ISO not found:
    echo         %WIN95ISO%
    pause
    exit /b 1
)
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --floppy "%WIN95MSFLOPPY%" --cdrom "%WIN95ISO%" --hdd "%WIN95HDD%"
goto :eof

:win95boot
echo.
echo   Boot order: A: = hddboot chainloader, C: = %WIN95HDD%
echo   The chainloader reads the HDD MBR via INT 13h and jumps to it.
echo.
if not exist "%HDDBOOT%" (
    echo [ERROR] %HDDBOOT% not found. Build it with:
    echo         python tools\make_hddboot_floppy.py
    pause
    exit /b 1
)
if not exist "%WIN95HDD%" (
    echo [ERROR] %WIN95HDD% not found. Build it with:
    echo         py -3 tools\make_win95_hdd.py
    pause
    exit /b 1
)
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --floppy "%HDDBOOT%" --hdd "%WIN95HDD%"
goto :eof

:win95hdd
rem WORLD9 CD: an image can be given through the WORLD9 variable, otherwise
rem look for the usual WORLD9 files in C:\Isos (.iso first, then the raw
rem .bin, finally the .cue sheet, whose FILE entry is resolved below).
if defined WORLD9 goto :w9_found
set "WORLD9=C:\Isos\WORLD9.iso"
if exist "%WORLD9%" goto :w9_found
set "WORLD9=C:\Isos\WORLD9.bin"
if exist "%WORLD9%" goto :w9_found
set "WORLD9=C:\Isos\WORLD9.cue"
:w9_found
set "CDARG="
if not exist "%WORLD9%" goto :w9_ready
if /i not "%WORLD9:~-4%"==".cue" goto :w9_have
for %%I in ("%WORLD9%") do set "CUEDIR=%%~dpI"
set "CUEBIN="
for /f "usebackq tokens=1,2 delims= " %%A in ("%WORLD9%") do (
    if /i "%%~A"=="FILE" if not defined CUEBIN set "CUEBIN=%%~B"
)
if not defined CUEBIN (
    echo [ERROR] No FILE entry found in "%WORLD9%".
    echo         Give the .iso/.bin image directly:
    echo         set "WORLD9=D:\path\WORLD9.iso"
    pause
    exit /b 1
)
set "WORLD9=%CUEDIR%%CUEBIN%"
:w9_have
set CDARG=--cdrom "%WORLD9%"
:w9_ready
echo.
echo   BIOS boots C: = %WIN95HDD% directly, no floppy attached.
echo   Press F1 past the "Floppy disk(s) fail" message if it appears.
echo   Windows 95 comes up in Normal mode.
echo.
if defined CDARG (
    echo   CD-ROM at the secondary master: D: = WORLD9  ^("%WORLD9%"^)
    echo   Windows 95 reads it with its own CDFS driver.
) else (
    echo   WORLD9 CD image not found: looked for WORLD9.iso/.bin/.cue in
    echo   C:\Isos, or set the WORLD9 variable.  Booting without a CD-ROM.
)
echo.
echo   To finish a session, shut Windows down first (Start, Shut Down...,
echo   "Shut down the computer?", Yes) and close the window after the screen
echo   goes dark.  If the window is closed while Windows is running, the
echo   next start reports that Windows was not shut down properly: press any
echo   key, in ScanDisk choose Delete (L) for lost clusters and then
echo   No Undo (S); Windows starts in Normal mode.  After such a repair the
echo   message shows once more (ScanDisk finds nothing that time).
echo.
echo   (The same install also boots from the MS-DOS 7 floppy of item 11:
echo    c: then win at the A:^> prompt.)
echo.
if not exist "%WIN95HDD%" (
    echo [ERROR] %WIN95HDD% not found. Build it with:
    echo         py -3 tools\make_win95_hdd.py
    pause
    exit /b 1
)
"%EXE%" --bios "%BIOS%" --vga-bios "%VGABIOS%" --hdd "%WIN95HDD%" %CDARG%
goto :eof

:library
rem No command-line options opens the SDL game library / launcher.
"%EXE%"
goto :eof
