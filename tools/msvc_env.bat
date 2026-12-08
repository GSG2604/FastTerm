@echo off
rem Puts MSVC (cl, rc, link) on the PATH of the calling script. Call it, do not run it in a new cmd.
rem Order: already on the PATH, the portable MSVC in tools\msvc, an installed Visual Studio (vswhere).
where cl >nul 2>nul && exit /b 0
if exist "%~dp0msvc\setup_x64.bat" (
    call "%~dp0msvc\setup_x64.bat" >nul
    exit /b 0
)
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" (
            call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul
            exit /b 0
        )
    )
)
echo No MSVC found: install Visual Studio (C++ workload) or put a portable MSVC in tools\msvc (see README).
exit /b 1
