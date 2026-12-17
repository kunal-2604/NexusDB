cmake_minimum_required(VERSION 3.20)

set(CMAKE_USER_MAKE_RULES_OVERRIDE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/msvc_overrides.cmake")

project(
    nexus_db
    VERSION 0.1.0
    DESCRIPTION "NEXUS DB — AI-native, document-oriented NoSQL database"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(NEXUS_BUILD_TESTS "Build NEXUS DB C++ unit and integration tests" ON)
option(NEXUS_WARNINGS_AS_ERRORS "Treat compiler warnings as errors on NEXUS targets" OFF)

add_library(nexus_compiler_options INTERFACE)
target_compile_features(nexus_compiler_options INTERFACE cxx_std_20)

if(MSVC)
    target_compile_options(
        nexus_compiler_options
        INTERFACE
            /W4
            /permissive-
            /utf-8
            $<$<BOOL:${NEXUS_WARNINGS_AS_ERRORS}>:/WX>
    )
else()
    target_compile_options(
        nexus_compiler_options
        INTERFACE
            -Wall
            -Wextra
            -Wpedantic
            $<$<BOOL:${NEXUS_WARNINGS_AS_ERRORS}>:-Werror>
    )
endif()

if(NEXUS_BUILD_TESTS)
    include(CTest)
    enable_testing()
endif()

add_subdirectory(database-engine)
