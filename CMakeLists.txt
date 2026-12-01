cmake_minimum_required(VERSION 3.16)
project(rpi_touch_kiosk CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK REQUIRED IMPORTED_TARGET gtk4>=4.12 libadwaita-1>=1.4)

# HailoRT is optional: without it the NPU card says so and everything else works.
find_package(HailoRT QUIET)
option(WITH_HAILO "Link libhailort for the NPU card" ${HailoRT_FOUND})

add_executable(rpi-kiosk src/kiosk.cpp)
target_link_libraries(rpi-kiosk PRIVATE PkgConfig::GTK pthread)
target_compile_options(rpi-kiosk PRIVATE -Wall -Wextra)
if(WITH_HAILO)
  if(NOT HailoRT_FOUND)
    message(FATAL_ERROR "WITH_HAILO=ON but HailoRT was not found")
  endif()
  target_compile_definitions(rpi-kiosk PRIVATE HAVE_HAILO=1)
  target_link_libraries(rpi-kiosk PRIVATE HailoRT::libhailort)
  message(STATUS "NPU card: enabled (HailoRT found)")
else()
  message(STATUS "NPU card: disabled (HailoRT not found)")
endif()

# Standalone JSON stats helper for the Hailo device (handy for scripts / debugging).
if(WITH_HAILO)
  add_executable(hailo_stats hailo_stats/hailo_stats.cpp)
  target_link_libraries(hailo_stats PRIVATE HailoRT::libhailort)
  target_compile_options(hailo_stats PRIVATE -Wall -Wextra)
  install(TARGETS hailo_stats RUNTIME DESTINATION bin)
endif()

install(TARGETS rpi-kiosk RUNTIME DESTINATION bin)
