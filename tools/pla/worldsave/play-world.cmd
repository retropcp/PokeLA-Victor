@echo off
setlocal
cd /d "%~dp0"
set "LARECOMP_DATA_ROOT=%CD%"
set "LARECOMP_SAVE_DIR=%CD%\world-sessions\run-%RANDOM%-%RANDOM%-%RANDOM%"
set "LARECOMP_DISCORD=0"
set "LARECOMP_WORLD=1"
set "LARECOMP_LAUNCHER_AUTOPLAY=1"
"%CD%\worldsave\WorldSave.exe" "%CD%\camp-save" "%LARECOMP_SAVE_DIR%"
if errorlevel 1 (
    echo Could not prepare a randomized test save. The camp save is unchanged.
    pause
    exit /b 1
)
start "" "%CD%\PokeLA-Victor.exe" extracted
