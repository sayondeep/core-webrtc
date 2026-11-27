cmake_minimum_required(VERSION 3.16)
project(webrtc_from_scratch CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)   # helps the IDE jump around the code

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)            # debug symbols: step through every byte in lldb
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

# The stack: one static library that grows step by step.
add_library(wr STATIC
  # Step 1 — UDP + event loop
  src/core/socket.cpp
  src/core/loop.cpp
  # Step 3 — STUN message parsing
  src/stun/message.cpp
)
target_include_directories(wr PUBLIC src)

# Runnable programs, one per step.
add_executable(udp_echo apps/udp_echo.cpp)     # Step 1
target_link_libraries(udp_echo wr)

add_executable(stun_probe apps/stun_probe.cpp) # Step 2, 3
target_link_libraries(stun_probe wr)

add_executable(stun_server apps/stun_server.cpp) # Step 4
target_link_libraries(stun_server wr)
