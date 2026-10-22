@echo off
rem Starts the MiniDB shell. Data is stored in the "data" folder next to this file.
rem Extra arguments are passed on, e.g.:  run.bat -f examples\demo.sql
cd /d "%~dp0"
if not exist "build\minidb.exe" (
    echo minidb.exe not found - run build.bat first.
    exit /b 1
)
"build\minidb.exe" data %*
