cmake_minimum_required(VERSION 3.20)
project({{name}} CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(greet src/greet.cpp)
target_include_directories(greet PUBLIC src)

add_executable({{name}} src/main.cpp)
target_link_libraries({{name}} PRIVATE greet)

enable_testing()
add_executable(tests tests/test_greet.cpp)
target_link_libraries(tests PRIVATE greet)
add_test(NAME greet COMMAND tests)
