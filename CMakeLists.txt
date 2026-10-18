cmake_minimum_required(VERSION 3.20)
project(city311 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_library(city311_warnings INTERFACE)
if(MSVC)
  target_compile_options(city311_warnings INTERFACE /W4)
else()
  target_compile_options(city311_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
endif()

add_library(city311 INTERFACE)
target_include_directories(city311 INTERFACE include)
target_link_libraries(city311 INTERFACE city311_warnings)

add_executable(csvcount src/csvcount.cpp)
target_link_libraries(csvcount PRIVATE city311)

add_executable(scan src/scan.cpp)
target_link_libraries(scan PRIVATE city311)

enable_testing()
add_executable(test_csv tests/test_csv.cpp)
target_link_libraries(test_csv PRIVATE city311)
add_test(NAME csv COMMAND test_csv)

add_executable(search311 src/search311.cpp)
target_link_libraries(search311 PRIVATE city311)
if(WIN32)
  target_link_libraries(search311 PRIVATE psapi)
endif()

find_package(Threads REQUIRED)
target_link_libraries(city311 INTERFACE Threads::Threads)

add_executable(test_parallel tests/test_parallel.cpp)
target_link_libraries(test_parallel PRIVATE city311)
add_test(NAME parallel COMMAND test_parallel)

add_executable(test_index tests/test_index.cpp)
target_link_libraries(test_index PRIVATE city311)
add_test(NAME index COMMAND test_index)

add_executable(test_analysis tests/test_analysis.cpp)
target_link_libraries(test_analysis PRIVATE city311)
add_test(NAME analysis COMMAND test_analysis)
