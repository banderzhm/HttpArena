cmake_minimum_required(VERSION 3.28)

project(cnetmod_httparena LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES ON)

set(CNETMOD_DEPENDENCY_MODE system CACHE STRING "" FORCE)
set(CNETMOD_ENABLE_ALL_PROTOCOLS OFF CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_HTTP ON CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_SSL ON CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_QUIC ON CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_BORINGSSL_QUIC ON CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_WEBSOCKET ON CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_GRPC ON CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_POSTGRESQL ON CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_REDIS ON CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_ORM OFF CACHE BOOL "" FORCE)
set(CNETMOD_ENABLE_YAML_CONFIGURATION OFF CACHE BOOL "" FORCE)
set(CNETMOD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CNETMOD_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(CNETMOD_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CNETMOD_BUILD_C_API OFF CACHE BOOL "" FORCE)
set(CNETMOD_BUILD_PYTHON_BINDINGS OFF CACHE BOOL "" FORCE)
set(CNETMOD_CPU_TARGET native CACHE STRING "" FORCE)
set(CNETMOD_ENABLE_THIN_LTO ON CACHE BOOL "" FORCE)

set(HTTPARENA_PGO_MODE "OFF" CACHE STRING "PGO mode: OFF, GENERATE, or USE")
set(HTTPARENA_PGO_PROFILE_PATH "" CACHE PATH "PGO profile directory (GENERATE) or merged .profdata file (USE)")

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    if(HTTPARENA_PGO_MODE STREQUAL "GENERATE")
        if(NOT HTTPARENA_PGO_PROFILE_PATH)
            message(FATAL_ERROR "HTTPARENA_PGO_PROFILE_PATH must be set for PGO GENERATE")
        endif()
        add_compile_options("-fprofile-generate=${HTTPARENA_PGO_PROFILE_PATH}")
        add_link_options("-fprofile-generate=${HTTPARENA_PGO_PROFILE_PATH}")
    elseif(HTTPARENA_PGO_MODE STREQUAL "USE")
        if(NOT HTTPARENA_PGO_PROFILE_PATH)
            message(FATAL_ERROR "HTTPARENA_PGO_PROFILE_PATH must be set for PGO USE")
        endif()
        add_compile_options(
            "-fprofile-use=${HTTPARENA_PGO_PROFILE_PATH}"
            "-Wno-profile-instr-out-of-date"
            "-Wno-profile-instr-unprofiled")
        add_link_options("-fprofile-use=${HTTPARENA_PGO_PROFILE_PATH}")
    endif()
endif()

set(CNETMOD_SOURCE_DIR "/src/cnetmod" CACHE PATH
    "Path to a cnetmod source checkout")
add_subdirectory("${CNETMOD_SOURCE_DIR}" cnetmod-build EXCLUDE_FROM_ALL)

set(HTTPARENA_SIMDJSON_SOURCE_DIR "/src/simdjson" CACHE PATH
    "Path to the pinned simdjson source checkout")
set(simdjson_singleheader "${HTTPARENA_SIMDJSON_SOURCE_DIR}/singleheader")
add_library(httparena_simdjson STATIC "${simdjson_singleheader}/simdjson.cpp")
set_target_properties(httparena_simdjson PROPERTIES CXX_SCAN_FOR_MODULES OFF)
target_include_directories(httparena_simdjson SYSTEM PUBLIC "${simdjson_singleheader}")

add_executable(cnetmod-httparena server.cpp)
target_link_libraries(cnetmod-httparena PRIVATE
    cnetmod::grpc cnetmod::postgresql cnetmod::redis cnetmod::websocket
    httparena_simdjson)
cnetmod_enable_mimalloc(cnetmod-httparena)

add_executable(cnetmod-httparena-h3
    "${CNETMOD_SOURCE_DIR}/testing/bench/arena_h3_server.cpp")
target_link_libraries(cnetmod-httparena-h3 PRIVATE cnetmod::http)
cnetmod_enable_mimalloc(cnetmod-httparena-h3)

if(HTTPARENA_PGO_MODE STREQUAL "GENERATE")
    add_executable(cnetmod-httparena-h3-pgo-client h3_pgo_client.cpp)
    target_link_libraries(cnetmod-httparena-h3-pgo-client PRIVATE cnetmod::http)
    cnetmod_enable_mimalloc(cnetmod-httparena-h3-pgo-client)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(httparena_simdjson PRIVATE
        -stdlib=libc++ -O3 -DNDEBUG -march=native
        -flto=thin)
    set(httparena_targets cnetmod-httparena cnetmod-httparena-h3)
    if(TARGET cnetmod-httparena-h3-pgo-client)
        list(APPEND httparena_targets cnetmod-httparena-h3-pgo-client)
    endif()
    foreach(target ${httparena_targets})
        target_compile_options(${target} PRIVATE
            -O3 -DNDEBUG -march=native
            -flto=thin)
        target_link_options(${target} PRIVATE -flto=thin)
    endforeach()
endif()
