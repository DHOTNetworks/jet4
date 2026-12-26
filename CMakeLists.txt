cmake_minimum_required(VERSION 3.20)
project(jet4_engine VERSION 0.4.5 LANGUAGES CXX)

include(CTest)

# Optional sanitizer build (Phase 7): -DJET4_SANITIZE=address,undefined
set(JET4_SANITIZE "" CACHE STRING "Comma-separated sanitizers for jet4 targets (e.g. address,undefined)")
option(JET4_BUILD_FUZZ "Build the mutation fuzzer binary" ON)
option(JET4_BUILD_MAP "Build jet4_map (requires SQLite3; disable on Windows without it)" ON)
if(JET4_SANITIZE)
    add_compile_options(-fsanitize=${JET4_SANITIZE} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${JET4_SANITIZE})
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(jet4 STATIC
    src/header.cpp
    src/file.cpp
    src/usage_map.cpp
    src/tdef.cpp
    src/schema.cpp
    src/value.cpp
    src/datetime.cpp
    src/row.cpp
    src/table.cpp
    src/index.cpp
    src/index_maintain.cpp
    src/index_cursor.cpp
    src/lval.cpp
    src/index_key.cpp
    src/collation_data.cpp
    src/collation_tables.cpp
    src/row_encode.cpp
    src/validator.cpp
    src/allocator.cpp
    src/database.cpp
    src/ddl.cpp
    src/compact.cpp
    src/catalog_copy.cpp
    src/repair.cpp
)
target_include_directories(jet4 PUBLIC include)

add_executable(jet4_cli src/cli.cpp)
target_link_libraries(jet4_cli PRIVATE jet4)

add_executable(jet4_bench tests/bench.cpp)
target_link_libraries(jet4_bench PRIVATE jet4)

add_executable(jet4_uncorrupt tools/uncorrupt_bahi_khata.cpp)
target_link_libraries(jet4_uncorrupt PRIVATE jet4)

add_executable(jet4_compact tools/compact_db.cpp)
target_link_libraries(jet4_compact PRIVATE jet4)

add_executable(jet4_fix_header tools/fix_header.cpp)
target_link_libraries(jet4_fix_header PRIVATE jet4)

add_executable(jet4_test tests/test_page.cpp)
target_link_libraries(jet4_test PRIVATE jet4)

add_executable(jet4_test_tdef tests/test_tdef.cpp)
target_link_libraries(jet4_test_tdef PRIVATE jet4)

add_executable(jet4_test_index tests/test_index.cpp)
target_link_libraries(jet4_test_index PRIVATE jet4)
add_executable(jet4_test_validator tests/test_validator.cpp)
target_link_libraries(jet4_test_validator PRIVATE jet4)

add_executable(jet4_test_allocator tests/test_allocator.cpp)
target_link_libraries(jet4_test_allocator PRIVATE jet4)

add_executable(jet4_test_usage_map_promotion tests/test_usage_map_promotion.cpp)
target_link_libraries(jet4_test_usage_map_promotion PRIVATE jet4)

add_executable(jet4_test_createdb tests/test_createdb.cpp)
target_link_libraries(jet4_test_createdb PRIVATE jet4)

add_executable(jet4_test_scan tests/test_scan.cpp)
target_link_libraries(jet4_test_scan PRIVATE jet4)

add_executable(jet4_test_indexkeys tests/test_indexkeys.cpp)
target_link_libraries(jet4_test_indexkeys PRIVATE jet4)

add_executable(jet4_test_types tests/test_types.cpp)
target_link_libraries(jet4_test_types PRIVATE jet4)

add_executable(jet4_test_roundtrip tests/test_roundtrip.cpp)
target_link_libraries(jet4_test_roundtrip PRIVATE jet4)

add_executable(jet4_test_schema tests/test_schema.cpp)
target_link_libraries(jet4_test_schema PRIVATE jet4)

add_executable(jet4_test_ddl tests/test_ddl.cpp)
target_link_libraries(jet4_test_ddl PRIVATE jet4)

add_executable(jet4_test_indexseek tests/test_indexseek.cpp)
target_link_libraries(jet4_test_indexseek PRIVATE jet4)

add_executable(jet4_test_lval tests/test_lval.cpp)
target_link_libraries(jet4_test_lval PRIVATE jet4)

add_executable(jet4_test_write tests/test_write.cpp)
target_link_libraries(jet4_test_write PRIVATE jet4)

if(JET4_BUILD_FUZZ)
    add_executable(jet4_test_fuzz tests/test_fuzz.cpp)
    target_link_libraries(jet4_test_fuzz PRIVATE jet4)
endif()

add_executable(jet4_allocfile tools/allocfile.cpp)
target_link_libraries(jet4_allocfile PRIVATE jet4)

# Mapping-driven ERP (SQLite) <-> Bahi-Khata bridge.  This is the only target
# that links SQLite; the engine itself stays dependency-free.
if(JET4_BUILD_MAP)
find_package(SQLite3 QUIET)
if(SQLite3_FOUND)
    add_executable(jet4_map tools/jet4_map/main.cpp)
    target_link_libraries(jet4_map PRIVATE jet4 SQLite3::SQLite3)
else()
    find_path(JET4_SQLITE_INCLUDE sqlite3.h)
    find_library(JET4_SQLITE_LIB sqlite3)
    if(JET4_SQLITE_INCLUDE AND JET4_SQLITE_LIB)
        add_executable(jet4_map tools/jet4_map/main.cpp)
        target_include_directories(jet4_map PRIVATE ${JET4_SQLITE_INCLUDE})
        target_link_libraries(jet4_map PRIVATE jet4 ${JET4_SQLITE_LIB})
    else()
        message(WARNING "SQLite3 not found; jet4_map target disabled")
    endif()
endif()
endif() # JET4_BUILD_MAP

# ---------------------------------------------------------------------------
# Phase 0 harness: CTest targets for the engine tests and the Jackcess parity
# gate.  The parity test is skipped (not failed) when Java 17 is unavailable.
# ---------------------------------------------------------------------------
if(BUILD_TESTING)
    # Corpus seed: monorepo Bahi-Khata-Data/Data.001 when present, else the
    # bundled fixture (standalone repo). Data-dependent tests register only
    # when a seed file is available.
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../Bahi-Khata-Data/Data.001")
        set(JET4_DATA_001 "${CMAKE_CURRENT_SOURCE_DIR}/../Bahi-Khata-Data/Data.001")
    else()
        set(JET4_DATA_001 "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/seed001.mdb")
    endif()
    set(JET4_TEST_OUT "${CMAKE_CURRENT_BINARY_DIR}/parity/unit")
    file(MAKE_DIRECTORY "${JET4_TEST_OUT}")

    if(EXISTS "${JET4_DATA_001}")
    add_test(NAME jet4.page COMMAND jet4_test "${JET4_DATA_001}")
    add_test(NAME jet4.tdef COMMAND jet4_test_tdef "${JET4_DATA_001}")
    add_test(NAME jet4.index COMMAND jet4_test_index "${JET4_DATA_001}")
    add_test(NAME jet4.allocator COMMAND jet4_test_allocator "${JET4_DATA_001}")
    add_test(NAME jet4.usagemap_promotion COMMAND jet4_test_usage_map_promotion "${JET4_DATA_001}" "${JET4_TEST_OUT}/usage_map_promotion.mdb")
    add_test(NAME jet4.validator COMMAND jet4_test_validator "${JET4_DATA_001}")
    add_test(NAME jet4.createdb
             COMMAND jet4_test_createdb "${JET4_DATA_001}" "${JET4_TEST_OUT}/createdb.mdb")
    add_test(NAME jet4.scan
             COMMAND jet4_test_scan "${JET4_DATA_001}" "${JET4_TEST_OUT}")

    add_test(NAME jet4.types COMMAND jet4_test_types)
    add_test(NAME jet4.roundtrip
             COMMAND jet4_test_roundtrip "${JET4_DATA_001}" "${JET4_TEST_OUT}")
    endif()

    # Access-authored Jet4 index key ground truth (all Jet4 indexable types,
    # ascending and descending, legacy collation).
    set(JET4_INDEXCODES_V2000
        "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/jackcess/src/test/data/V2000/testIndexCodesV2000.mdb")
    if(NOT EXISTS "${JET4_INDEXCODES_V2000}")
        set(JET4_INDEXCODES_V2000
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/jackcess/src/test/data/V2000/testIndexCodesV2000.mdb")
    endif()
    if(EXISTS "${JET4_INDEXCODES_V2000}")
        add_test(NAME jet4.indexkeys
                 COMMAND jet4_test_indexkeys "${JET4_INDEXCODES_V2000}")
    endif()

    set(JET4_DATA_002 "${CMAKE_CURRENT_SOURCE_DIR}/../Bahi-Khata-Data/Data.002")
    set(JET4_EMPTY_TEMPLATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/jackcess/src/test/resources/emptyJet4.mdb")
    if(NOT EXISTS "${JET4_EMPTY_TEMPLATE}")
        set(JET4_EMPTY_TEMPLATE
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/jackcess/src/test/resources/emptyJet4.mdb")
    endif()
    if(EXISTS "${JET4_DATA_002}" AND EXISTS "${JET4_EMPTY_TEMPLATE}")
        add_test(NAME jet4.schema
                 COMMAND jet4_test_schema "${JET4_DATA_002}" "${JET4_EMPTY_TEMPLATE}"
                         "${JET4_TEST_OUT}")
        set_tests_properties(jet4.schema PROPERTIES TIMEOUT 900 LABELS "schema")
    endif()

    add_test(NAME jet4.parity
             COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_parity.sh")
    set_tests_properties(jet4.parity PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 1800
        LABELS "parity;oracle")

    add_test(NAME jet4.ddl
             COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ddl.sh")
    set_tests_properties(jet4.ddl PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 900
        LABELS "ddl;oracle")

    add_test(NAME jet4.indexseek
             COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_index.sh")
    set_tests_properties(jet4.indexseek PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 900
        LABELS "index;oracle")

    add_test(NAME jet4.lval
             COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_lval.sh")
    set_tests_properties(jet4.lval PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 900
        LABELS "lval;oracle")

    add_test(NAME jet4.write
             COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_write.sh")
    set_tests_properties(jet4.write PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 1200
        LABELS "write;oracle")

    add_test(NAME jet4.corrupt
             COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_corrupt.sh")
    set_tests_properties(jet4.corrupt PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 1200
        LABELS "corrupt;oracle")

    add_test(NAME jet4.ab
             COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ab.sh")
    set_tests_properties(jet4.ab PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 1200
        LABELS "ab;oracle")

    if(EXISTS "${JET4_DATA_002}")
        add_test(NAME jet4.perf
                 COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_perf.sh")
        set_tests_properties(jet4.perf PROPERTIES
            SKIP_RETURN_CODE 77
            TIMEOUT 1200
            LABELS "perf")
    endif()

    # jet4_test_fuzz is script-driven (tests/run_fuzz.sh, incl. the
    # ASan+UBSan build) rather than a CTest case: iteration counts there
    # are long-running smoke/fuzz campaigns, not unit assertions.
endif()

# Installation
include(GNUInstallDirs)
install(TARGETS jet4 ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/jet4 DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/cmake/jet4Config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/jet4 OPTIONAL)
