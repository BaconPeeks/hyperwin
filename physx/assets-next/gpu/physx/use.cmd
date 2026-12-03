@echo off
rem Puts HyperWin's GPU PhysX stand-ins beside a 32-bit game, so its PhysX effects run on the phone's GPU:
rem our own CUDA runtime, nvcuda.dll and nvapi.dll (the DLLs in this folder). Only beside the game, never in
rem Windows' folders. PhysX itself stays the game's or the one you installed.
rem   use.cmd on|off <game.exe or its folder> ...
rem on   places all of them or none: a file of the game's with one of these names is never overwritten.
rem off  removes only files that are HyperWin's, by their version block.
rem Paths are only ever expanded quoted and outside ( ) blocks: game folders have spaces, ( ) and &.
setlocal EnableExtensions DisableDelayedExpansion
set "OURS=%~dp0"
set "MODE=%~1"
if /i "%MODE%"=="on" goto have_mode
if /i not "%MODE%"=="off" goto usage
:have_mode
if "%~2"=="" goto usage
set "FAILED=0"
shift
:each
if "%~1"=="" exit /b %FAILED%
set "DEST=%~dp1."
if exist "%~1\*" set "DEST=%~f1"
for %%d in ("%DEST%") do set "DEST=%%~fd"
if /i "%MODE%"=="on" call :on "%DEST%" "%~f1"
if /i "%MODE%"=="off" call :off "%DEST%"
if errorlevel 1 set "FAILED=1"
shift
goto each

rem %1 the folder, %2 what was sent
:on
rem 32-bit programs only (PE machine 0x14c); a folder must hold one. The path travels in a variable, so
rem nothing in it can end PowerShell's quoting.
set "T=%~2"
powershell -NoProfile -Command "$t=$env:T; if(Test-Path -LiteralPath $t -PathType Container){$f=Get-ChildItem -LiteralPath $t -Filter *.exe}else{$f=Get-Item -LiteralPath $t}; foreach($e in $f){try{$b=New-Object byte[] 4096;$s=$e.OpenRead();[void]$s.Read($b,0,4096);$s.Close(); if([BitConverter]::ToUInt16($b,[BitConverter]::ToInt32($b,60)+4) -eq 332){exit 0}}catch{}}; exit 1"
if errorlevel 1 goto not32
if not exist "%ProgramFiles(x86)%\NVIDIA Corporation\PhysX\Engine" goto nophysx
rem All or nothing: look at every name before writing any.
set "BLOCKED="
for %%f in ("%OURS%*.dll") do call :check "%~1\%%~nxf"
if defined BLOCKED goto blocked
set "BROKEN="
for %%f in ("%OURS%*.dll") do copy /y /b "%%~f" "%~1\%%~nxf" >nul 2>&1 || set "BROKEN=1"
if defined BROKEN goto unwritten
echo GPU PhysX effects are on for "%~1"
exit /b 0

:not32
echo "%T%" is not a 32-bit program. GPU PhysX is for 32-bit PhysX 2.x games.
echo Send the game's .exe or its folder, not a shortcut.
exit /b 1
:nophysx
echo GPU PhysX needs NVIDIA's PhysX System Software. Install it yourself, then run this again.
exit /b 1
:blocked
echo "%BLOCKED%" is not HyperWin's and stays as it is. Nothing was changed.
exit /b 1
:unwritten
call :off "%~1" >nul
echo Could not write into "%~1". Is the game running, or the folder read-only?
echo Nothing of the game's was changed. Run "GPU - PhysX effects off" if any of our files remain.
exit /b 1

:check
if not exist "%~1" exit /b 0
call :ours "%~1"
if errorlevel 1 set "BLOCKED=%~1"
exit /b 0

:off
set "LEFT="
for %%f in ("%OURS%*.dll") do call :remove "%~1\%%~nxf"
if defined LEFT goto left
echo GPU PhysX effects are off for "%~1"
echo Its log, if you need it: "%TEMP%\hwphysx.log"
exit /b 0
:left
echo Could not remove "%LEFT%". Close the game and run this again.
exit /b 1

:remove
if not exist "%~1" exit /b 0
call :ours "%~1"
if errorlevel 1 exit /b 0
del /f /q "%~1" >nul 2>&1
if exist "%~1" set "LEFT=%~1"
exit /b 0

rem Succeeds when the file's version block says HyperWin.
:ours
set "F=%~1"
powershell -NoProfile -Command "if ((Get-Item -LiteralPath $env:F).VersionInfo.CompanyName -eq 'HyperWin') { exit 0 } else { exit 1 }"
exit /b %errorlevel%

:usage
echo Usage: %~nx0 on^|off game.exe-or-folder ...
exit /b 1
