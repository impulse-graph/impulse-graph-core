cmake_minimum_required(VERSION 3.16)
project(nanoimps VERSION 0.11.0 LANGUAGES C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(NANOIMPS_BUILD_TESTS "Build nanoimps unit tests" ON)
option(NANOIMPS_BUILD_EXAMPLES "Build nanoimps example programs" ON)
option(NANOIMPS_NO_MMAP "Disable OS mmap support (buffer-only mode)" OFF)
option(NANOIMPS_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

add_library(nanoimps STATIC nanoimps.c)
target_include_directories(nanoimps PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:include>
)

if(NANOIMPS_NO_MMAP)
    target_compile_definitions(nanoimps PUBLIC NANOIMPS_NO_MMAP)
endif()

if(MSVC)
    target_compile_options(nanoimps PRIVATE /W4 /WX)
else()
    target_compile_options(nanoimps PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
endif()

if(NANOIMPS_SANITIZE)
    if(MSVC)
        target_compile_options(nanoimps PUBLIC /fsanitize=address)
    else()
        target_compile_options(nanoimps PUBLIC -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g)
        target_link_options(nanoimps PUBLIC -fsanitize=address,undefined)
    endif()
endif()

if(NANOIMPS_BUILD_EXAMPLES AND NOT NANOIMPS_NO_MMAP)
    add_executable(nanoimps_dump_matrix examples/dump_matrix.c)
    target_link_libraries(nanoimps_dump_matrix PRIVATE nanoimps)
    if(NOT MSVC)
        target_compile_options(nanoimps_dump_matrix PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(NANOIMPS_BUILD_TESTS)
    enable_testing()
    add_executable(test_nanoimps tests/test_nanoimps.c)
    target_link_libraries(test_nanoimps PRIVATE nanoimps)
    if(NOT MSVC)
        target_compile_options(test_nanoimps PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME nanoimps_unit_tests COMMAND test_nanoimps)
endif()
