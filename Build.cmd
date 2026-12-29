@echo off
setlocal
cd /d "%~dp0"
set "ITSCAN_MSBUILD="
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find MSBuild\Current\Bin\MSBuild.exe`) do set "ITSCAN_MSBUILD=%%i"
if not defined ITSCAN_MSBUILD (
    echo Install Visual Studio with Desktop development with C++.
    exit /b 1
)
"%ITSCAN_MSBUILD%" ITScanNative.sln /nologo /v:minimal /p:Configuration=Release /p:Platform=x64
exit /b %errorlevel%
