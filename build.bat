@echo off
rem Builds the patch and its tests. Needs Visual Studio 2022 or newer (any edition)
rem with "Desktop development with C++". CMake is part of it.
rem Options for CMake can be added, for example: build.bat -DBUILD_TESTS=OFF
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo Visual Studio with "Desktop development with C++" was not found.
    goto failed
)
set "CMAKE=%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if not exist "%CMAKE%" set "CMAKE=cmake"

"%CMAKE%" -S . -B build -A x64 %* || goto failed
"%CMAKE%" --build build --config Release --parallel -- -nologo -verbosity:minimal || goto failed
"%CMAKE%" --install build --config Release --prefix build\package || goto failed
echo.
echo Done. Copy the contents of build\package into the folder of the game.
pause
exit /b 0

:failed
echo.
echo The build failed.
pause
exit /b 1
