# SPDX-License-Identifier: MPL-2.0
cmake_minimum_required(VERSION 3.16)
project(vdecoder CXX)
set(CMAKE_CXX_STANDARD 17)
find_package(PkgConfig REQUIRED)
pkg_check_modules(AV REQUIRED IMPORTED_TARGET libavcodec libavutil libswscale)
find_package(Threads REQUIRED)
add_executable(vdecoder vdecoder.cpp)
target_link_libraries(vdecoder PkgConfig::AV Threads::Threads)
