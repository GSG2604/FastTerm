@echo off
rem Builds build\fastterm.exe with MSVC (see tools\msvc_env.bat for where it is looked for).
rem   build.bat [name]           name: output exe name (when fastterm.exe is running and locked)
rem   FASTTERM_VERSION=0.1.0     version written into the exe (default 0.0.0-dev)
setlocal
set OUT=%~1
if "%OUT%"=="" set OUT=fastterm
call "%~dp0tools\msvc_env.bat" || exit /b 1
if not exist "%~dp0build" mkdir "%~dp0build"

rem version resource: build\version.h from FASTTERM_VERSION (major.minor.patch[-suffix])
set V=%FASTTERM_VERSION%
if "%V%"=="" set V=0.0.0-dev
set MA=0& set MI=0& set PA=0
for /f "tokens=1-3 delims=.-" %%a in ("%V%") do (set MA=%%a& set MI=%%b& set PA=%%c)
> "%~dp0build\version.h" (
    echo #define VER_MAJOR %MA%
    echo #define VER_MINOR %MI%
    echo #define VER_PATCH %PA%
    echo #define VER_STR "%V%"
)

rc /nologo /i "%~dp0build" /fo "%~dp0build\fastterm.res" "%~dp0src\fastterm.rc" || exit /b 1
rem /PDBALTPATH: only the .pdb file name goes into the exe, not the build folder's full path
cl /nologo /O2 /Zi /std:c++20 /EHsc /W3 /MT /guard:cf /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS ^
   /Fo"%~dp0build\\" /Fd"%~dp0build\\" /Fe"%~dp0build\%OUT%.exe" "%~dp0src\*.cpp" "%~dp0build\fastterm.res" ^
   /link /DEBUG /PDBALTPATH:%%_PDB%% /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /GUARD:CF /CETCOMPAT ^
   user32.lib gdi32.lib shell32.lib d3d11.lib dxgi.lib d3dcompiler.lib ntdll.lib
exit /b %errorlevel%
