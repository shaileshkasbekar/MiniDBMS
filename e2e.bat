@echo off
rem Browser end-to-end test of MiniDB Studio (needs Node.js and Chrome or Edge).
rem Uses a temporary database; your "data" folder is not touched.
rem Screenshots are saved to build\e2e-screenshots\
cd /d "%~dp0"
if not exist "build\minidb_server.exe" (
    echo minidb_server.exe not found - run build.bat first.
    exit /b 1
)
node tests\e2e\browser_e2e.mjs %*
