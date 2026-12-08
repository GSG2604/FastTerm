@echo off
rem Parser speed on real frames (bench\make_frames.py makes them, with TermRender): builds build\tests\parse_bench.exe with
rem terminal.cpp and runs it. No window, does not take the focus.   parse_bench.bat [mode...]
setlocal
where cl >nul 2>nul || call "%~dp0..\tools\msvc\setup_x64.bat" >nul
if not exist "%~dp0..\build\tests" mkdir "%~dp0..\build\tests"
cl /nologo /O2 /std:c++20 /EHsc /W3 /MT /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS ^
   /Fo"%~dp0..\build\tests\\" /Fe"%~dp0..\build\tests\parse_bench.exe" ^
   "%~dp0parse_bench.cpp" "%~dp0..\src\terminal.cpp" "%~dp0..\src\unicode.cpp" user32.lib >"%~dp0..\build\tests\parse_bench_build.txt"
if errorlevel 1 (
    type "%~dp0..\build\tests\parse_bench_build.txt"
    exit /b 1
)
"%~dp0..\build\tests\parse_bench.exe" %*
