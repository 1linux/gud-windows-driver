@echo off
rem Builds and runs the GudCore tests (needs only the VS C++ workload, no WDK, no admin rights)
setlocal
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -all -version [17.0^,18.0^) -products * -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set OUT=%TEMP%\GudTest
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /std:c++20 /EHsc /W4 /O2 /fsanitize=address /Zi /Fo"%OUT%\\" /Fd"%OUT%\\" /Fe"%OUT%\GudTest.exe" "%~dp0main.cpp" "%~dp0tunnel_test.cpp" "%~dp0..\GudUsbDisplay\GudCore.cpp" "%~dp0..\GudUsbDisplay\TunnelTransport.cpp" "%~dp0..\GudUsbDisplay\tunnel.cpp" || exit /b 1
"%OUT%\GudTest.exe"
