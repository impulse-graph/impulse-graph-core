cmake_minimum_required(VERSION 3.16)
project(nanoimps VERSION 0.12.0 LANGUAGES C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(CMAKE_PROJECT_NAME STREQUAL PROJECT_NAME)
    set(NANOIMPS_IS_TOP_LEVEL ON)
else()
    set(NANOIMPS_IS_TOP_LEVEL OFF)
endif()

option(NANOIMPS_BUILD_TESTS "Build nanoimps unit tests" ${NANOIMPS_IS_TOP_LEVEL})
option(NANOIMPS_BUILD_EXAMPLES "Build nanoimps example programs" ${NANOIMPS_IS_TOP_LEVEL})
option(NANOIMPS_NO_MMAP "Disable OS mmap support (buffer-only mode)" OFF)
option(NANOIMPS_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(NANOIMPS_INSTALL "Generate install targets (CMake package config & pkg-config)" ${NANOIMPS_IS_TOP_LEVEL})

add_library(nanoimps nanoimps.c)
add_library(nanoimps::nanoimps ALIAS nanoimps)

target_include_directories(nanoimps PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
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
    target_link_libraries(nanoimps_dump_matrix PRIVATE nanoimps::nanoimps)
    if(NOT MSVC)
        target_compile_options(nanoimps_dump_matrix PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(NANOIMPS_BUILD_TESTS)
    enable_testing()
    add_executable(test_nanoimps tests/test_nanoimps.c)
    target_link_libraries(test_nanoimps PRIVATE nanoimps::nanoimps)
    if(NOT MSVC)
        target_compile_options(test_nanoimps PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME nanoimps_unit_tests COMMAND test_nanoimps)
endif()

if(NANOIMPS_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    install(TARGETS nanoimps
        EXPORT nanoimpsTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
    install(FILES nanoimps.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

    install(EXPORT nanoimpsTargets
        FILE nanoimpsTargets.cmake
        NAMESPACE nanoimps::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nanoimps
    )

    configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/nanoimpsConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/nanoimpsConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nanoimps
    )
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/nanoimpsConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
    )
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/nanoimpsConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/nanoimpsConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/nanoimps
    )

    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/nanoimps.pc.in
        ${CMAKE_CURRENT_BINARY_DIR}/nanoimps.pc
        @ONLY
    )
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/nanoimps.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
    )
endif()
