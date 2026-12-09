@echo off
rem Regenerates docs\MiniDBMS_Advanced_Features_Guide.pdf from docs\guide\advanced_guide.html
rem using Chrome (or Edge) in headless mode. No other software needed.
setlocal
cd /d "%~dp0"
set "BROWSER=C:\Program Files\Google\Chrome\Application\chrome.exe"
if not exist "%BROWSER%" set "BROWSER=C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"
if not exist "%BROWSER%" (
    echo Chrome or Edge not found.
    exit /b 1
)
"%BROWSER%" --headless=new --disable-gpu --no-pdf-header-footer --user-data-dir="%TEMP%\minidb-pdf-profile" ^
    --print-to-pdf="%~dp0MiniDBMS_Advanced_Features_Guide.pdf" "file:///%~dp0guide/advanced_guide.html"
if errorlevel 1 exit /b 1
echo Created docs\MiniDBMS_Advanced_Features_Guide.pdf
