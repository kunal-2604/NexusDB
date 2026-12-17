find_package(nlohmann_json 3.11.3 QUIET)

if(NOT nlohmann_json_FOUND)
    include(FetchContent)
    set(JSON_BuildTests OFF CACHE INTERNAL "")
    set(JSON_Install OFF CACHE INTERNAL "")

    FetchContent_Declare(
        nlohmann_json
        URL https://github.com/nlohmann/json/archive/refs/tags/v3.11.3.zip
    )
    FetchContent_MakeAvailable(nlohmann_json)
endif()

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

add_library(nexus_engine_core STATIC
    src/bplus_tree_index.cpp
    src/buffer_pool.cpp
    src/catalog_manager.cpp
    src/checksum.cpp
    src/collection.cpp
    src/database.cpp
    src/document.cpp
    src/document_id.cpp
    src/document_manager.cpp
    src/error.cpp
    src/file_header.cpp
    src/file_manager.cpp
    src/hash_index.cpp
    src/index_key.cpp
    src/page_allocator.cpp
    src/primary_index.cpp
    src/record_manager.cpp
    src/serializer.cpp
    src/slotted_page.cpp
)

target_link_libraries(
    nexus_engine_core
    PUBLIC
        nexus_engine_meta
        nlohmann_json::nlohmann_json
)

add_executable(nexus_db
    src/main.cpp
)

target_link_libraries(nexus_db PRIVATE nexus_engine_core)

add_executable(nexus_phase01_demo
    examples/phase01_logical_crud.cpp
)

target_link_libraries(nexus_phase01_demo PRIVATE nexus_engine_core)

add_executable(nexus_phase02_demo
    examples/phase02_slotted_page.cpp
)

target_link_libraries(nexus_phase02_demo PRIVATE nexus_engine_core)

add_executable(nexus_phase03_demo
    examples/phase03_persistent_storage.cpp
)

target_link_libraries(nexus_phase03_demo PRIVATE nexus_engine_core)

add_executable(nexus_phase04_demo
    examples/phase04_durable_crud.cpp
)

target_link_libraries(nexus_phase04_demo PRIVATE nexus_engine_core)

if(NEXUS_BUILD_TESTS AND BUILD_TESTING)
    add_subdirectory(tests)
endif()
