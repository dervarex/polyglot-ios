cmake_minimum_required(VERSION 3.20)
project({{name}} C)
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(greet src/greet.c)
target_include_directories(greet PUBLIC src)

add_executable({{name}} src/main.c)
target_link_libraries({{name}} PRIVATE greet)

enable_testing()
add_executable(tests tests/test_greet.c)
target_link_libraries(tests PRIVATE greet)
add_test(NAME greet COMMAND tests)
