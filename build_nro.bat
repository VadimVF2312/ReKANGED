@echo off
setlocal DisableDelayedExpansion
rem Builds rekanged.nro, the Nintendo Switch port, from your own game: starts scripts\build_nro.sh in devkitPro's shell.
rem   build_nro.bat                 uses assets\default.xbe
rem   build_nro.bat --iso game.iso  takes default.xbe out of the disc image (or drop the .iso on this file)
rem   build_nro.bat --help          all options
title True Crime: Streets of LA - NRO build

rem devkitPro's own variable is usually its shell's path, /opt/devkitpro, which Windows cannot open
set "DKP="
if defined DEVKITPRO if exist "%DEVKITPRO%\msys2\usr\bin\bash.exe" set "DKP=%DEVKITPRO%"
if not defined DKP for %%d in (C D E F) do if not defined DKP if exist "%%d:\devkitPro\msys2\usr\bin\bash.exe" set "DKP=%%d:\devkitPro"
if not defined DKP (
    echo.
    echo   devkitPro was not found. Install it with Switch development ticked:
    echo     https://devkitpro.org/wiki/Getting_Started
    echo   If it is in an unusual folder, set DEVKITPRO to that folder first.
    set "RC=1"
    goto :end
)

rem a file dropped on this .bat comes as its only argument
set "DROP="
if /i "%~x1"==".iso" set "DROP=--iso"
if /i "%~x1"==".xbe" set "DROP=--xbe"
set "MSYSTEM=MSYS"
"%DKP%\msys2\usr\bin\bash.exe" --noprofile --norc "%~dp0scripts\build_nro.sh" %DROP% %*
set "RC=%ERRORLEVEL%"

:end
rem started by a double click or a drop: keep the window open. No prompts with options or on CI.
if defined CI exit /b %RC%
if not "%~1"=="" if not defined DROP exit /b %RC%
echo.
pause
exit /b %RC%
