@echo off
rem Windows build: MSVC x64, static CRT (/MT), no runtime dependencies.
rem /utf-8 reads the UTF-8 sources (and keeps the usage banner's em dash) as
rem written; _CRT_SECURE_NO_WARNINGS silences C4996 for the stdio and getenv
rem calls the shared sources use on every platform.
rem CI passes CXXFLAGS=/WX to turn any warning into a build failure.
setlocal
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /std:c++17 /O2 /MT /EHsc /W4 /utf-8 /D_CRT_SECURE_NO_WARNINGS %CXXFLAGS% /Fe:build\r2w_pilot.exe ^
  src\main.cpp src\presets.cpp src\line.cpp src\lap.cpp src\json.cpp src\fixture.cpp ^
  src\net.cpp src\ws.cpp src\cdp.cpp src\chrome.cpp ws2_32.lib
if errorlevel 1 exit /b 1
echo built build\r2w_pilot.exe
