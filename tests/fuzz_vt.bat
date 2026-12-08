@echo off
rem Builds build\tests\fuzz_vt.exe with AddressSanitizer and runs it.   fuzz_vt.bat [seconds]
setlocal
where cl >nul 2>nul || call "%~dp0..\tools\msvc\setup_x64.bat" >nul
if not exist "%~dp0..\build\tests" mkdir "%~dp0..\build\tests"
cl /nologo /O1 /Zi /fsanitize=address /std:c++20 /EHsc /W3 /MT /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS ^
   /Fo"%~dp0..\build\tests\\" /Fd"%~dp0..\build\tests\\" /Fe"%~dp0..\build\tests\fuzz_vt.exe" ^
   "%~dp0fuzz_vt.cpp" "%~dp0..\src\terminal.cpp" "%~dp0..\src\unicode.cpp" user32.lib >"%~dp0..\build\tests\fuzz_vt_build.txt"
if errorlevel 1 (
    type "%~dp0..\build\tests\fuzz_vt_build.txt"
    exit /b 1
)
"%~dp0..\build\tests\fuzz_vt.exe" %*
