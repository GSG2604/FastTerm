@echo off
rem Reflow test: builds tests\reflow_test.exe with terminal.cpp and runs it. No window, does not take the focus.
setlocal
where cl >nul 2>nul || call "%~dp0..\tools\msvc\setup_x64.bat" >nul
if not exist "%~dp0..\build\tests" mkdir "%~dp0..\build\tests"
cl /nologo /O2 /std:c++20 /EHsc /W3 /MT /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS ^
   /Fo"%~dp0..\build\tests\\" /Fe"%~dp0..\build\tests\reflow_test.exe" ^
   "%~dp0reflow_test.cpp" "%~dp0..\src\terminal.cpp" "%~dp0..\src\unicode.cpp" user32.lib >"%~dp0..\build\tests\reflow_build.txt"
if errorlevel 1 (
    type "%~dp0..\build\tests\reflow_build.txt"
    exit /b 1
)
"%~dp0..\build\tests\reflow_test.exe"