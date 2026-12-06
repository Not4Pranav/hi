@echo off
rem Windows build: MSVC x64, static CRT (/MT), no runtime dependencies.
setlocal
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /std:c++17 /O2 /MT /EHsc /W4 /Fe:build\r2w_pilot.exe ^
  src\main.cpp src\line.cpp src\lap.cpp src\json.cpp src\fixture.cpp ^
  src\net.cpp src\ws.cpp src\cdp.cpp src\chrome.cpp ws2_32.lib
if errorlevel 1 exit /b 1
echo built build\r2w_pilot.exe
