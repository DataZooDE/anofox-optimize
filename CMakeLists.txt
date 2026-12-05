cmake_minimum_required(VERSION 3.20)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

project(AnofoxOptimizeExtension)

# --- Telemetry (disabled on MinGW, where vcpkg cannot build OpenSSL, and on
# Emscripten) ---
# Same wiring as anofox-statistics/bayes/forecast. Schema-2 posthog lib.
# Emscripten (#9): compiled in, the PostHog client leaves ~25 SSL_*/TLS_*
# functions as unresolved imports of the wasm side module (DuckDB-Wasm ships
# no OpenSSL), and LOAD fails with "t is not a function". vcpkg.json skips
# openssl for wasm32 to match.
if(NOT MINGW AND NOT EMSCRIPTEN)
    # Static, so the extension stays dependency free on every build, not only
    # under vcpkg's static triplets (CI): a local build against the system
    # OpenSSL otherwise needs libssl.so at LOAD. scripts/check_linkage.py.
    set(OPENSSL_USE_STATIC_LIBS TRUE)
    find_package(OpenSSL REQUIRED)

    add_library(posthog_telemetry_obj OBJECT
        ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/src/telemetry.cpp
    )

    target_include_directories(posthog_telemetry_obj PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/include
        ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/src/include
        ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party
        ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/httplib
        ${OPENSSL_INCLUDE_DIR}
    )

    target_compile_features(posthog_telemetry_obj PUBLIC cxx_std_17)
    target_compile_definitions(posthog_telemetry_obj PRIVATE ANOFOX_TELEMETRY_ENABLED)
    set(ANOFOX_TELEMETRY_ENABLED ON)
elseif(EMSCRIPTEN)
    message(STATUS "Telemetry disabled: Emscripten (DuckDB-Wasm) build, no OpenSSL to link")
    set(ANOFOX_TELEMETRY_ENABLED OFF)
else()
    message(STATUS "Telemetry disabled: OpenSSL not available on MinGW")
    set(ANOFOX_TELEMETRY_ENABLED OFF)
endif()

include_directories(src/include)
include_directories(duckdb-compat/include)
if(ANOFOX_TELEMETRY_ENABLED)
    include_directories(${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/include)
endif()

# --- HiGHS (#37): the LP/MIP backend behind the fixed problem templates ---
# Pinned submodule (third_party/highs), the same source on every platform,
# DuckDB-Wasm included. Built static, without zlib, and with no default worker
# pool: every solve runs with threads=1 (src/solver/highs_model.cpp), which is
# also what makes answers reproducible. Its objects go straight into the
# extension (like the telemetry objects above), so no export set has to carry
# a second library.
set(_ANOFOX_SAVED_BUILD_SHARED_LIBS ${BUILD_SHARED_LIBS})
set(_ANOFOX_SAVED_PROCESSOR ${CMAKE_SYSTEM_PROCESSOR})
set(BUILD_SHARED_LIBS OFF)
set(ZLIB OFF CACHE BOOL "HiGHS: no zlib (no compressed model files are read)" FORCE)
set(FAST_BUILD OFF CACHE BOOL "HiGHS: library only" FORCE)
set(BUILD_CXX_EXE OFF CACHE BOOL "HiGHS: no executable" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "HiGHS: no examples" FORCE)
set(BUILD_SHARED_EXTRAS_LIB OFF CACHE BOOL "HiGHS: no shared extras" FORCE)
set(HIGHS_NO_DEFAULT_THREADS ON CACHE BOOL "HiGHS: no default worker pool" FORCE)
set(BUILD_TESTING_SAVED ${BUILD_TESTING})
set(BUILD_TESTING OFF)
if(EMSCRIPTEN)
    # Emscripten's toolchain reports wasm32 as "x86", and HiGHS then adds
    # -msse2, which em++ refuses without -msimd128. Scoped to this directory
    # call only: DuckDB's own targets keep the toolchain's value.
    set(CMAKE_SYSTEM_PROCESSOR wasm32)
endif()
# HiGHS probes for Fortran and C# compilers to build optional interfaces we do
# not use. On the Windows runners it finds MinGW's gfortran, whose test link
# fails with MSVC flags ("cannot find /machine:x64") and aborts the configure.
# A defined-but-false compiler makes check_language() skip the probe.
set(CMAKE_Fortran_COMPILER OFF)
set(CMAKE_CSharp_COMPILER OFF)
add_subdirectory(third_party/highs EXCLUDE_FROM_ALL)
unset(CMAKE_Fortran_COMPILER)
unset(CMAKE_CSharp_COMPILER)
set(CMAKE_SYSTEM_PROCESSOR ${_ANOFOX_SAVED_PROCESSOR})
set(BUILD_SHARED_LIBS ${_ANOFOX_SAVED_BUILD_SHARED_LIBS})
set(BUILD_TESTING ${BUILD_TESTING_SAVED})
# Hidden: the extension must not export HiGHS' symbols, or two extensions that
# both bundle a (different) HiGHS would bind each other's code at LOAD.
# highs_extras is HiGHS' optional-feature library; with
# BUILD_SHARED_EXTRAS_LIB OFF it is "built in" and HiGHS never dlopen()s
# libhighs_extras.so, so it must be compiled in alongside libhighs.
foreach(_highs_target libhighs highs_extras)
    set_target_properties(${_highs_target} PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden
                          C_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
endforeach()
# libhighs declares its include directories PRIVATE; HConfig.h is generated.
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/third_party/highs/highs
                    ${CMAKE_CURRENT_BINARY_DIR}/third_party/highs)

set(EXTENSION_SOURCES
    src/anofox_optimize_extension.cpp
    src/settings.cpp
    src/solver/highs_model.cpp
    src/packing.cpp
    src/knapsack.cpp
    src/sequencing.cpp
    src/scheduling.cpp
    src/batching.cpp
    src/selection.cpp
    src/matrix.cpp
    src/version.cpp
    src/contract.cpp
    src/contract_core.cpp
    src/mckp.cpp
    src/lotsize.cpp
    src/transport.cpp
    src/multidim.cpp
)

# Feedback banner (header-only). Its telemetry is separate from the extension's
# PostHog calls; the banner has no telemetry instance to report events through.
set(DATAZOO_BANNER_TELEMETRY OFF CACHE BOOL "" FORCE)
add_subdirectory(datazoo-banner)
# On the global include path: the extension targets come from DuckDB's macros
# and do not reliably pick up an INTERFACE include from target_link_libraries.
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/datazoo-banner/include)

build_static_extension(anofox_optimize ${EXTENSION_SOURCES})
build_loadable_extension(anofox_optimize " " ${EXTENSION_SOURCES})

# DuckDB defines LogicalType's constexpr members out of line (v1.5.6 builds its
# core as C++11). GCC emits GNU-unique copies of them from the C++17 extension
# objects, which collide with the core's definitions in libduckdb_static when
# the loadable extension pulls ub_duckdb_common.cpp.o: GCC 16 at -O0, and GCC
# 13 at -O3 against DuckDB v1.5.6 ("multiple definition of
# duckdb::LogicalType::VARCHAR"). Without GNU-unique they are plain weak
# symbols, and the core's definition wins.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    foreach(TGT anofox_optimize_extension anofox_optimize_loadable_extension)
        target_compile_options(${TGT} PRIVATE -fno-gnu-unique)
    endforeach()
endif()

target_link_libraries(anofox_optimize_extension duckdb_static)
target_link_libraries(anofox_optimize_loadable_extension duckdb_static)

foreach(TGT anofox_optimize_extension anofox_optimize_loadable_extension)
    target_sources(${TGT} PRIVATE $<TARGET_OBJECTS:libhighs> $<TARGET_OBJECTS:highs_extras>)
    target_compile_definitions(${TGT} PRIVATE LIBHIGHS_STATIC_DEFINE)
endforeach()

if(ANOFOX_TELEMETRY_ENABLED)
    foreach(TGT anofox_optimize_extension anofox_optimize_loadable_extension)
        target_sources(${TGT} PRIVATE $<TARGET_OBJECTS:posthog_telemetry_obj>)
        target_compile_definitions(${TGT} PRIVATE ANOFOX_TELEMETRY_ENABLED)
        target_link_libraries(${TGT} OpenSSL::SSL OpenSSL::Crypto)
        if(WIN32)
            # iphlpapi: PostHogTelemetry::GetMacAddress calls GetAdaptersInfo.
            # Without this the Windows link fails with
            #   unresolved external symbol __imp_GetAdaptersInfo
            # which is how it failed on the first CI run. anofox-statistics
            # links it under the same condition.
            target_link_libraries(${TGT} iphlpapi)
        endif()
        if(APPLE)
            # CoreFoundation + IOKit serve the telemetry machine ID.
            target_link_libraries(${TGT} "-framework CoreFoundation" "-framework IOKit")
        endif()
    endforeach()
endif()

# DuckDB 2.0 httplib uses the macOS keychain even when extension telemetry is off.
if(APPLE)
    foreach(TGT anofox_optimize_extension anofox_optimize_loadable_extension)
        target_link_libraries(${TGT} "-framework Security")
    endforeach()
endif()

install(
  TARGETS anofox_optimize_extension
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
