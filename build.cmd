@echo off
rem Usage: build.cmd [target] [builddir]
setlocal
set T=%1
if "%T%"=="" set T=all
set B=%2
if "%B%"=="" set B=build
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cmake -S "%~dp0." -B "%~dp0%B%" -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 1
cmake --build "%~dp0%B%" --target %T%
