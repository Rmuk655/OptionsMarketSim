cmake_minimum_required(VERSION 3.16)
project(OptionsMarketSim CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O2")
option(OMS_SANITIZE "Build with AddressSanitizer + UBSan" OFF)

add_compile_options(-Wall -Wextra -Wpedantic)
if(OMS_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
endif()

include_directories(include)

add_library(oms_core STATIC src/pricing.cpp src/market.cpp src/analytics.cpp src/simulator.cpp)

add_executable(oms_sim src/main.cpp)
target_link_libraries(oms_sim oms_core)
add_executable(oms_tests tests/test_main.cpp)
target_link_libraries(oms_tests oms_core)
target_compile_definitions(oms_tests PRIVATE OMS_GOLDEN_DIR="${CMAKE_SOURCE_DIR}/tests/golden")
add_executable(oms_bench bench/bench.cpp)
string(TOUPPER "${CMAKE_BUILD_TYPE}" _bt)
target_compile_definitions(oms_bench PRIVATE
  "OMS_BUILD_FLAGS=\"${CMAKE_CXX_FLAGS_${_bt}} -std=c++17 -Wall -Wextra -Wpedantic\"")

enable_testing()
add_test(NAME unit COMMAND oms_tests)
