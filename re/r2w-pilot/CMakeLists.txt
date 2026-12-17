cmake_minimum_required(VERSION 3.15)
project(r2w_pilot LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(POLICY CMP0091)
  cmake_policy(SET CMP0091 NEW)
endif()
# Static CRT so the shipped exe needs no redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(r2w_pilot
  src/main.cpp
  src/presets.cpp
  src/line.cpp
  src/lap.cpp
  src/json.cpp
  src/fixture.cpp
  src/net.cpp
  src/ws.cpp
  src/cdp.cpp
  src/chrome.cpp
)

if(MSVC)
  # Mirror build.bat (plus CI's CXXFLAGS=/WX); /MT comes from the runtime above.
  target_compile_options(r2w_pilot PRIVATE
    /W4 /O2 /EHsc /utf-8 /D_CRT_SECURE_NO_WARNINGS /WX)
  target_link_libraries(r2w_pilot PRIVATE ws2_32)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(r2w_pilot PRIVATE Threads::Threads)
  target_compile_options(r2w_pilot PRIVATE -O2 -Wall -Wextra)
endif()
