@echo off
setlocal
cd /d "%~dp0.."
set "src=%CD%\ITScanNative"
set "tests=%CD%\tests"
set "out=%src%\obj\BridgeTest"
if not exist "%out%\x86" mkdir "%out%\x86"
copy /y "%src%\bin\x64\Release\x86\ITScan32.exe" "%out%\x86\" >nul || exit /b 1
cd /d "%out%" || exit /b 1
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vc=%%i\VC\Auxiliary\Build\vcvarsall.bat"
setlocal
call "%vc%" x86 >nul || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /MT /I"%src%" /LD "%tests%\FakeDSM.cpp" user32.lib /Fe:x86\TWAINDSM.dll || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /MT /DNOMINMAX /I"%src%" "%tests%\BridgeTest.cpp" "%src%\Bridge.cpp" "%src%\Scan.cpp" user32.lib /Fe:x86\NativeTest.exe || exit /b 1
x86\NativeTest.exe direct || exit /b 1
endlocal
call "%vc%" x64 >nul || exit /b 1
cl /nologo /std:c++17 /utf-8 /EHsc /MT /DNOMINMAX /I"%src%" "%tests%\BridgeTest.cpp" "%src%\Bridge.cpp" "%src%\Scan.cpp" user32.lib || exit /b 1
BridgeTest.exe || exit /b 1
if not exist x64 mkdir x64
cl /nologo /std:c++17 /utf-8 /EHsc /MT /I"%src%" /LD "%tests%\FakeDSM.cpp" user32.lib /Fe:x64\TWAINDSM.dll || exit /b 1
copy /y BridgeTest.exe x64\NativeTest.exe >nul || exit /b 1
x64\NativeTest.exe direct
exit /b %errorlevel%
