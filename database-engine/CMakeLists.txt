add_library(nexus_engine_meta STATIC
    src/version.cpp
)

target_include_directories(
    nexus_engine_meta
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_link_libraries(nexus_engine_meta PUBLIC nexus_compiler_options)

target_compile_definitions(
    nexus_engine_meta
    PRIVATE
        NEXUS_ENGINE_VERSION_STRING="${PROJECT_VERSION}"
        NEXUS_ENGINE_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        NEXUS_ENGINE_VERSION_MINOR=${PROJECT_VERSION_MINOR}
        NEXUS_ENGINE_VERSION_PATCH=${PROJECT_VERSION_PATCH}
        NEXUS_BUILD_TYPE="$<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,default>"
)

add_executable(nexus_db
    src/main.cpp
)

target_link_libraries(nexus_db PRIVATE nexus_engine_meta)

if(NEXUS_BUILD_TESTS AND BUILD_TESTING)
    add_subdirectory(tests)
endif()
