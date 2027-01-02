@echo off
setlocal
cd /d "%~dp0"
set "LARECOMP_DATA_ROOT=%CD%"
set "LARECOMP_SAVE_DIR=%CD%\world-sessions\run-%RANDOM%-%RANDOM%-%RANDOM%"
set "LARECOMP_DISCORD=0"
set "LARECOMP_WORLD=1"
set "LARECOMP_WORLD_TILES=1"
set "LARECOMP_LAUNCHER_AUTOPLAY=1"
rem WorldSave only reads the template. The game receives a unique session copy.
set "TEMPLATE=%CD%\save"
if not exist "%TEMPLATE%\save_0\main" set "TEMPLATE=%CD%\saves"
if not exist "%TEMPLATE%\save_0\main" set "TEMPLATE=%CD%\camp-save"
"%CD%\worldsave\WorldSave.exe" "%TEMPLATE%" "%LARECOMP_SAVE_DIR%"
if errorlevel 1 (
    echo Could not prepare a randomized test save. The source save is unchanged.
    pause
    exit /b 1
)
start "" "%CD%\PokeLA-Victor.exe" extracted
