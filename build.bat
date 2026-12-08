@echo off
rem Builds build\fastterm.exe with MSVC: cl from the PATH (a Visual Studio "x64 Native Tools" prompt)
rem or the portable MSVC in tools\msvc (see README).
setlocal
rem optional: output name (when fastterm.exe is running and locked)
set OUT=%~1
if "%OUT%"=="" set OUT=fastterm
where cl >nul 2>nul
if errorlevel 1 (
    if not exist "%~dp0tools\msvc\setup_x64.bat" (
        echo No MSVC found: open an "x64 Native Tools Command Prompt" or put a portable MSVC in tools\msvc ^(see README^).
        exit /b 1
    )
    call "%~dp0tools\msvc\setup_x64.bat"
)
if not exist "%~dp0build" mkdir "%~dp0build"
rc /nologo /fo "%~dp0build\fastterm.res" "%~dp0src\fastterm.rc"
cl /nologo /O2 /Zi /std:c++20 /EHsc /W3 /MT /guard:cf /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS ^
   /Fo"%~dp0build\\" /Fd"%~dp0build\\" /Fe"%~dp0build\%OUT%.exe" "%~dp0src\*.cpp" "%~dp0build\fastterm.res" ^
   /link /DEBUG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /GUARD:CF /CETCOMPAT ^
   user32.lib gdi32.lib shell32.lib d3d11.lib dxgi.lib d3dcompiler.lib ntdll.lib
exit /b %errorlevel%
