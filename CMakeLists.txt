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

add_executable(match_bench cpp/apps/match_bench.cpp)
target_link_libraries(match_bench PRIVATE lob)

add_executable(sim_probe cpp/apps/sim_probe.cpp)
target_link_libraries(sim_probe PRIVATE lob)

add_executable(fifo_check cpp/apps/fifo_check.cpp)
target_link_libraries(fifo_check PRIVATE lob)

add_executable(oms_demo cpp/apps/oms_demo.cpp)
target_link_libraries(oms_demo PRIVATE lob)

add_executable(exec_run cpp/apps/exec_run.cpp)
target_link_libraries(exec_run PRIVATE lob)

add_executable(ticker_stats cpp/apps/ticker_stats.cpp)
target_link_libraries(ticker_stats PRIVATE lob)

add_executable(itch_filter cpp/apps/itch_filter.cpp)
target_link_libraries(itch_filter PRIVATE lob)

add_executable(ofi_grid cpp/apps/ofi_grid.cpp)
target_link_libraries(ofi_grid PRIVATE lob)
add_executable(volume_curve cpp/apps/volume_curve.cpp)
target_link_libraries(volume_curve PRIVATE lob)

add_executable(ofi_trade cpp/apps/ofi_trade.cpp)
target_link_libraries(ofi_trade PRIVATE lob)

# ---- fuzzing ----
# Random-input drivers build everywhere (and run as tests). With
# -DLOB_FUZZ=ON and clang, the same targets also build as coverage-guided
# libFuzzer binaries (CI runs these on Linux; Apple clang lacks libFuzzer).
option(LOB_FUZZ "Build libFuzzer targets (clang only)" OFF)
foreach(t fuzz_parser fuzz_book fuzz_match)
  add_executable(${t}_random cpp/fuzz/${t}.cpp cpp/fuzz/random_driver.cpp)
  target_link_libraries(${t}_random PRIVATE lob)
  target_include_directories(${t}_random PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/cpp/tests)
  if(LOB_FUZZ)
    add_executable(${t} cpp/fuzz/${t}.cpp)
    target_link_libraries(${t} PRIVATE lob)
    target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/cpp/tests)
    target_compile_options(${t} PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(${t} PRIVATE -fsanitize=fuzzer,address,undefined)
  endif()
endforeach()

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
  foreach(t test_parser test_book test_match test_sim test_oms test_algo test_ofi test_ofi_strategy)
    add_executable(${t} cpp/tests/${t}.cpp)
    target_link_libraries(${t} PRIVATE lob GTest::gtest_main)
    # gtest headers trip some of our stricter warnings
    target_compile_options(${t} PRIVATE -Wno-conversion)
    gtest_discover_tests(${t})
  endforeach()
  # Short random-fuzz smoke runs on every test invocation (longer runs in CI).
  add_test(NAME fuzz_parser_random COMMAND fuzz_parser_random 20000 1 2048)
  add_test(NAME fuzz_book_random COMMAND fuzz_book_random 3000 1 3000)
  add_test(NAME fuzz_match_random COMMAND fuzz_match_random 20000 1 2000)
endif()
