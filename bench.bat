@echo off
rem Runs the performance benchmark.  Usage: bench.bat [rows] [lookups]
rem Example: bench.bat 100000 1000
cd /d "%~dp0"
if not exist "build\minidb_bench.exe" (
    echo minidb_bench.exe not found - run build.bat first.
    exit /b 1
)
if not exist "benchmark_results" mkdir benchmark_results
cd benchmark_results
"..\build\minidb_bench.exe" %*
