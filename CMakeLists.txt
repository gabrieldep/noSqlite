cmake_minimum_required(VERSION 3.16)
project(nosqlite C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

file(GLOB_RECURSE NOSQLITE_CORE_SOURCES CONFIGURE_DEPENDS src/*.c)

add_library(nosqlite_core STATIC ${NOSQLITE_CORE_SOURCES})
target_include_directories(nosqlite_core PUBLIC src)
target_compile_options(nosqlite_core PRIVATE -Wall -Wextra -Wpedantic)

# CLI command logic lives in its own library so it can be unit tested.
add_library(nosqlite_cli STATIC apps/cli/cli.c)
target_include_directories(nosqlite_cli PUBLIC apps/cli)
target_link_libraries(nosqlite_cli PUBLIC nosqlite_core)
target_compile_options(nosqlite_cli PRIVATE -Wall -Wextra -Wpedantic)

add_executable(nosqlite apps/cli/main.c)
target_link_libraries(nosqlite PRIVATE nosqlite_cli)
target_compile_options(nosqlite PRIVATE -Wall -Wextra -Wpedantic)

# Tests (Criterion). Enabled automatically when the library is found.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(CRITERION IMPORTED_TARGET criterion)
endif()

if(CRITERION_FOUND)
    enable_testing()
    file(GLOB_RECURSE NOSQLITE_TEST_SOURCES CONFIGURE_DEPENDS tests/*_test.c)
    foreach(test_source ${NOSQLITE_TEST_SOURCES})
        get_filename_component(test_name ${test_source} NAME_WE)
        add_executable(${test_name} ${test_source})
        target_link_libraries(${test_name} PRIVATE nosqlite_cli PkgConfig::CRITERION)
        # Tests write scratch files in the working directory: run each one
        # serially, from its own directory.
        add_test(NAME ${test_name} COMMAND ${test_name} --jobs 1
                 WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    endforeach()
else()
    message(STATUS "Criterion not found: tests are disabled")
endif()
