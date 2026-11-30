cmake_minimum_required(VERSION 3.24)
project(itch_lob LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LOB_SANITIZE "Build with AddressSanitizer + UBSan" OFF)
option(LOB_NATIVE "Tune for the build machine's CPU" ON)

add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wshadow)
if(LOB_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()
if(LOB_NATIVE AND CMAKE_BUILD_TYPE STREQUAL "Release")
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64" AND APPLE)
    add_compile_options(-mcpu=native)
  else()
    add_compile_options(-march=native)
  endif()
endif()

find_package(ZLIB REQUIRED)

add_library(lob INTERFACE)
target_include_directories(lob INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/cpp/include)
target_link_libraries(lob INTERFACE ZLIB::ZLIB)

add_executable(itch_stats cpp/apps/itch_stats.cpp)
target_link_libraries(itch_stats PRIVATE lob)

add_executable(itch_bench cpp/apps/itch_bench.cpp)
target_link_libraries(itch_bench PRIVATE lob)

add_executable(book_replay cpp/apps/book_replay.cpp)
target_link_libraries(book_replay PRIVATE lob)

add_executable(book_bench cpp/apps/book_bench.cpp)
target_link_libraries(book_bench PRIVATE lob)

add_executable(book_topn cpp/apps/book_topn.cpp)
target_link_libraries(book_topn PRIVATE lob)

# ---- tests ----
include(CTest)
if(BUILD_TESTING)
  include(FetchContent)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
  include(GoogleTest)
  foreach(t test_parser test_book)
    add_executable(${t} cpp/tests/${t}.cpp)
    target_link_libraries(${t} PRIVATE lob GTest::gtest_main)
    # gtest headers trip some of our stricter warnings
    target_compile_options(${t} PRIVATE -Wno-conversion)
    gtest_discover_tests(${t})
  endforeach()
endif()
