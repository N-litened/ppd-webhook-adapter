# The Linux build. Windows is built with ppd-webhook-adapter.sln; the WIN32
# branch below serves MinGW and cross-compiling.
#
#   cmake -B build && cmake --build build
#
# leaves in build/ the program and, beside it, what installs it as a systemd
# service (install.sh, uninstall.sh, the unit) and the example configuration.

cmake_minimum_required(VERSION 3.16)
project(ppd-webhook-adapter VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_executable(ppd-webhook-adapter ppd-webhook-adapter.cpp)

if(WIN32)
  target_compile_definitions(ppd-webhook-adapter PRIVATE UNICODE _UNICODE)
  target_link_libraries(ppd-webhook-adapter PRIVATE winhttp bcrypt)
  if(MINGW)
    target_link_options(ppd-webhook-adapter PRIVATE -municode -static)
  endif()
  set(service_files windows/install.cmd windows/start.cmd windows/stop.cmd windows/uninstall.cmd)
else()
  find_package(OpenSSL 3.0 REQUIRED)
  find_package(Threads REQUIRED)
  target_link_libraries(ppd-webhook-adapter PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
  set(service_files linux/install.sh linux/uninstall.sh linux/ppd-webhook-adapter.service)
endif()

if(MSVC)
  target_compile_options(ppd-webhook-adapter PRIVATE /W4 /utf-8 /bigobj)
else()
  target_compile_options(ppd-webhook-adapter PRIVATE -Wall -Wextra)
endif()

# What runs the program as a service goes beside it.
foreach(file ${service_files} ppd-webhook-adapter.example.toml)
  add_custom_command(TARGET ppd-webhook-adapter POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_CURRENT_SOURCE_DIR}/${file} $<TARGET_FILE_DIR:ppd-webhook-adapter>)
endforeach()

install(TARGETS ppd-webhook-adapter RUNTIME DESTINATION bin)
