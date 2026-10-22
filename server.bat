@echo off
rem Starts MiniDB Studio (web interface) on http://127.0.0.1:8081/
rem and opens it in your browser. Uses the same "data" folder as run.bat
rem (close the run.bat shell first - only one program may use a folder).
rem Port 8081 is used because another program on this PC already uses 8080.
rem Extra arguments are passed on, e.g.:  server.bat --port 8090
cd /d "%~dp0"
if not exist "build\minidb_server.exe" (
    echo minidb_server.exe not found - run build.bat first.
    pause
    exit /b 1
)
"build\minidb_server.exe" --data data --web web --port 8081 --open %*
if errorlevel 1 pause
