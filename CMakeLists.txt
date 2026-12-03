cmake_minimum_required(VERSION 3.24)

project(Stratum VERSION 0.4.0 DESCRIPTION "A columnar analytical engine built from first principles" LANGUAGES CXX)

option(STRATUM_BUILD_TESTS "Build GoogleTest and CLI integration tests" OFF)
option(STRATUM_BUILD_BENCHMARKS "Build Google Benchmark workloads" OFF)
option(STRATUM_BUILD_EXAMPLES "Build the C++ loading example" OFF)
option(STRATUM_BUILD_DOCS "Enable the Doxygen API documentation target" OFF)
option(STRATUM_WARNINGS_AS_ERRORS "Treat Stratum compiler warnings as errors" OFF)
option(STRATUM_CLANG_TIDY "Run clang-tidy on the engine and CLI during compilation" OFF)
set(STRATUM_SANITIZER "none" CACHE STRING "Sanitizer for Stratum targets (none, address, undefined)")
set_property(CACHE STRATUM_SANITIZER PROPERTY STRINGS none address undefined)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT STRATUM_SANITIZER MATCHES "^(none|address|undefined)$")
    message(FATAL_ERROR "STRATUM_SANITIZER must be none, address, or undefined")
endif()
if(NOT STRATUM_SANITIZER STREQUAL "none" AND (MSVC OR NOT CMAKE_CXX_COMPILER_ID MATCHES "^(AppleClang|Clang|GNU)$"))
    message(FATAL_ERROR "The sanitizer presets require a GNU-style Clang or GCC toolchain")
endif()
if(STRATUM_CLANG_TIDY)
    find_program(STRATUM_CLANG_TIDY_PROGRAM NAMES clang-tidy REQUIRED)
endif()

function(stratum_configure_target target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "^(AppleClang|Clang|GNU)$")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
    endif()
    if(STRATUM_WARNINGS_AS_ERRORS)
        set_property(TARGET ${target} PROPERTY COMPILE_WARNING_AS_ERROR ON)
    endif()
    if(NOT STRATUM_SANITIZER STREQUAL "none")
        target_compile_options(${target} PRIVATE -fsanitize=${STRATUM_SANITIZER} -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=${STRATUM_SANITIZER})
        if(STRATUM_SANITIZER STREQUAL "undefined")
            target_compile_options(${target} PRIVATE -fno-sanitize-recover=undefined)
        endif()
    endif()
endfunction()

include(GNUInstallDirs)
find_package(Threads REQUIRED)
configure_file(cmake/version.hpp.in generated/version.hpp @ONLY)

add_library(stratum_engine STATIC
    src/core/database.cpp
    src/core/engine.cpp
    src/db/catalog.cpp
    src/io/csv.cpp
    src/io/numeric.cpp
    src/io/vector_text.cpp
    src/sql/expression.cpp
    src/sql/parser.cpp
    src/sql/select.cpp
    src/sql/spill.cpp
    src/sql/vector_ops.cpp
    src/sql/window.cpp
    src/storage/builder.cpp
    src/storage/column.cpp
    src/storage/files.cpp
    src/storage/segments.cpp
    src/storage/schema.cpp
    src/storage/snapshot.cpp
    src/storage/table.cpp
    src/storage/vector.cpp
    src/storage/vector_index.cpp
)
add_library(stratum::engine ALIAS stratum_engine)
target_link_libraries(stratum_engine PRIVATE Threads::Threads)
set_target_properties(stratum_engine PROPERTIES EXPORT_NAME engine)
target_compile_features(stratum_engine PUBLIC cxx_std_20)
target_include_directories(stratum_engine PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
stratum_configure_target(stratum_engine)

add_executable(stratum app/main.cpp app/database_cli.cpp)
target_link_libraries(stratum PRIVATE stratum::engine)
stratum_configure_target(stratum)

if(STRATUM_CLANG_TIDY)
    set_target_properties(stratum_engine stratum PROPERTIES CXX_CLANG_TIDY "${STRATUM_CLANG_TIDY_PROGRAM}")
endif()

if(STRATUM_BUILD_EXAMPLES)
    add_executable(stratum_load_csv examples/load_csv.cpp)
    target_link_libraries(stratum_load_csv PRIVATE stratum::engine)
    stratum_configure_target(stratum_load_csv)
endif()

include(FetchContent)
if(STRATUM_BUILD_TESTS)
    enable_testing()
    if(MSVC)
        set(gtest_force_shared_crt ON CACHE BOOL "Use the same CRT as Stratum")
    endif()
    FetchContent_Declare(googletest
        URL https://codeload.github.com/google/googletest/tar.gz/refs/tags/v1.15.2
        URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE
    )
    set(INSTALL_GTEST OFF CACHE BOOL "Keep dev dependencies out of the Stratum install")
    set(BUILD_GMOCK OFF CACHE BOOL "Only GoogleTest is needed")
    FetchContent_MakeAvailable(googletest)

    add_executable(stratum_tests tests/unit/storage_test.cpp tests/unit/csv_test.cpp
        tests/integration/engine_test.cpp tests/integration/database_test.cpp)
    target_link_libraries(stratum_tests PRIVATE stratum::engine GTest::gtest_main)
    target_include_directories(stratum_tests PRIVATE src tests)
    target_compile_definitions(stratum_tests PRIVATE
        STRATUM_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
        STRATUM_DATASET_DIR="${CMAKE_CURRENT_SOURCE_DIR}/datasets")
    stratum_configure_target(stratum_tests)

    include(GoogleTest)
    gtest_discover_tests(stratum_tests DISCOVERY_MODE PRE_TEST)
    add_test(NAME Cli.Workflows COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:stratum>"
        "-DDATASET_DIR=${CMAKE_CURRENT_SOURCE_DIR}/datasets"
        "-DFIXTURES_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/cli_test.cmake")
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME Workbench.Http COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/workbench_test.py"
            "$<TARGET_FILE:stratum>" "${CMAKE_CURRENT_SOURCE_DIR}/workbench/server.py")
        set_tests_properties(Workbench.Http PROPERTIES TIMEOUT 35 SKIP_RETURN_CODE 77)
        add_test(NAME Storage.CrashRecovery COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/crash_recovery.py" "$<TARGET_FILE:stratum>")
        set_tests_properties(Storage.CrashRecovery PROPERTIES TIMEOUT 40 SKIP_RETURN_CODE 77)
    endif()
endif()

if(STRATUM_BUILD_BENCHMARKS)
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "Disable upstream benchmark tests")
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "Keep dev dependencies out of the Stratum install")
    FetchContent_Declare(googlebenchmark
        URL https://codeload.github.com/google/benchmark/tar.gz/refs/tags/v1.9.1
        URL_HASH SHA256=32131c08ee31eeff2c8968d7e874f3cb648034377dfc32a4c377fa8796d84981
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE
    )
    FetchContent_MakeAvailable(googlebenchmark)
    add_executable(stratum_bench benchmarks/stratum_bench.cpp)
    target_link_libraries(stratum_bench PRIVATE stratum::engine benchmark::benchmark)
    stratum_configure_target(stratum_bench)
endif()

if(STRATUM_BUILD_DOCS)
    find_package(Doxygen REQUIRED)
    set(DOXYGEN_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/docs")
    set(DOXYGEN_STRIP_FROM_PATH "${CMAKE_CURRENT_SOURCE_DIR}/include")
    doxygen_add_docs(stratum_docs "${CMAKE_CURRENT_SOURCE_DIR}/include" COMMENT "Generate Stratum API documentation")
endif()

include(CMakePackageConfigHelpers)
set(stratum_package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/Stratum")
configure_package_config_file(cmake/StratumConfig.cmake.in StratumConfig.cmake
    INSTALL_DESTINATION "${stratum_package_dir}")
write_basic_package_version_file(StratumConfigVersion.cmake
    COMPATIBILITY SameMinorVersion)
install(TARGETS stratum_engine EXPORT StratumTargets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(TARGETS stratum RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(DIRECTORY include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/stratum")
install(EXPORT StratumTargets NAMESPACE stratum:: DESTINATION "${stratum_package_dir}")
install(FILES "${PROJECT_BINARY_DIR}/StratumConfig.cmake" "${PROJECT_BINARY_DIR}/StratumConfigVersion.cmake"
    DESTINATION "${stratum_package_dir}")

install(FILES workbench/server.py workbench/index.html workbench/app.css workbench/app.js
    workbench/favicon.png workbench/sample-sales.csv
    DESTINATION "${CMAKE_INSTALL_DATADIR}/stratum/workbench")
