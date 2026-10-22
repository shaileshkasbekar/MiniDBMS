@echo off
rem Builds MiniDBMS and runs all tests.
rem Usage: double-click, or run "build.bat" in a terminal.
setlocal
cd /d "%~dp0"

rem Use the MSYS2 MinGW-w64 toolchain (GCC 15 + CMake + Ninja).
if exist "C:\msys64\mingw64\bin\g++.exe" set "PATH=C:\msys64\mingw64\bin;%PATH%"

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
if errorlevel 1 goto :fail
cmake --build build
if errorlevel 1 goto :fail
ctest --test-dir build --output-on-failure
if errorlevel 1 goto :fail

echo.
echo Build and tests OK.  Start the database with:  run.bat
exit /b 0

:fail
echo.
echo BUILD OR TESTS FAILED - see the messages above.
exit /b 1
