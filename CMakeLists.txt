cmake_minimum_required(VERSION 3.16)
project(minidb LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

include_directories(src)

enable_testing()

# GoogleTest haetaan build-aikana pinnattuun tagiin (ei vaadi
# järjestelmäasennusta).
include(FetchContent)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

# --- spdlog: file-based warning/error logger ---
FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG        v1.14.1
)
FetchContent_MakeAvailable(spdlog)

# Moduulikohtaiset kirjasto- ja testitargetit lisätään tähän sitä
# mukaa kun moduulit valmistuvat.

# --- Vaihe 1 / Moduuli 1: common-tyypit + Disk Manager ---
add_library(minidb_storage
    src/storage/disk_manager.cpp
)
target_include_directories(minidb_storage PUBLIC src)
target_link_libraries(minidb_storage PRIVATE spdlog::spdlog)

add_executable(disk_manager_test
    tests/storage/disk_manager_test.cpp
)
target_link_libraries(disk_manager_test PRIVATE minidb_storage GTest::gtest_main)

include(GoogleTest)
gtest_discover_tests(disk_manager_test)

# --- Vaihe 1 / Moduuli 2: LRU Replacer + Buffer Pool Manager ---
add_library(minidb_buffer
    src/buffer/lru_replacer.cpp
    src/buffer/buffer_pool_manager.cpp
)
target_include_directories(minidb_buffer PUBLIC src)
target_link_libraries(minidb_buffer PUBLIC minidb_storage)
target_link_libraries(minidb_buffer PRIVATE spdlog::spdlog)

add_executable(lru_replacer_test
    tests/buffer/lru_replacer_test.cpp
)
target_link_libraries(lru_replacer_test PRIVATE minidb_buffer GTest::gtest_main)

add_executable(buffer_pool_manager_test
    tests/buffer/buffer_pool_manager_test.cpp
)
target_link_libraries(buffer_pool_manager_test PRIVATE minidb_buffer GTest::gtest_main)

gtest_discover_tests(lru_replacer_test)
gtest_discover_tests(buffer_pool_manager_test)

# --- Vaihe 1 / Moduuli 3: B+Tree Index ---
add_library(minidb_index
    src/index/b_plus_tree_internal_page.cpp
    src/index/b_plus_tree_leaf_page.cpp
    src/index/b_plus_tree.cpp
    src/index/b_plus_tree_remove.cpp
)
target_include_directories(minidb_index PUBLIC src)
target_link_libraries(minidb_index PUBLIC minidb_buffer)
target_link_libraries(minidb_index PRIVATE spdlog::spdlog)

add_executable(b_plus_tree_internal_page_test
    tests/index/b_plus_tree_internal_page_test.cpp
)
target_link_libraries(b_plus_tree_internal_page_test PRIVATE minidb_index GTest::gtest_main)

add_executable(b_plus_tree_leaf_page_test
    tests/index/b_plus_tree_leaf_page_test.cpp
)
target_link_libraries(b_plus_tree_leaf_page_test PRIVATE minidb_index GTest::gtest_main)

add_executable(b_plus_tree_test
    tests/index/b_plus_tree_test.cpp
)
target_link_libraries(b_plus_tree_test PRIVATE minidb_index GTest::gtest_main)

gtest_discover_tests(b_plus_tree_internal_page_test)
gtest_discover_tests(b_plus_tree_leaf_page_test)
gtest_discover_tests(b_plus_tree_test)

# --- Vaihe 1 / Moduuli 4: Catalog / Schema Manager (core) ---
add_library(minidb_catalog
    src/catalog/catalog.cpp
)
target_include_directories(minidb_catalog PUBLIC src)
target_link_libraries(minidb_catalog PUBLIC minidb_buffer minidb_index)
target_link_libraries(minidb_catalog PRIVATE spdlog::spdlog)

add_executable(catalog_test
    tests/catalog/catalog_test.cpp
)
target_link_libraries(catalog_test PRIVATE minidb_catalog GTest::gtest_main)

add_executable(catalog_index_test
    tests/catalog/catalog_index_test.cpp
)
target_link_libraries(catalog_index_test PRIVATE minidb_catalog minidb_index GTest::gtest_main)

gtest_discover_tests(catalog_test)
gtest_discover_tests(catalog_index_test)

# --- Vaihe 2 / Moduuli 5: Value + Tuple + Table Heap ---
add_library(minidb_table
    src/storage/value.cpp
    src/storage/tuple.cpp
    src/storage/table_page.cpp
    src/storage/table_heap.cpp
)
target_include_directories(minidb_table PUBLIC src)
target_link_libraries(minidb_table PUBLIC minidb_buffer minidb_catalog)

add_executable(value_tuple_test
    tests/storage/value_tuple_test.cpp
)
target_link_libraries(value_tuple_test PRIVATE minidb_table GTest::gtest_main)

add_executable(table_page_test
    tests/storage/table_page_test.cpp
)
target_link_libraries(table_page_test PRIVATE minidb_table GTest::gtest_main)

add_executable(table_heap_test
    tests/storage/table_heap_test.cpp
)
target_link_libraries(table_heap_test PRIVATE minidb_table GTest::gtest_main)

gtest_discover_tests(value_tuple_test)
gtest_discover_tests(table_page_test)
gtest_discover_tests(table_heap_test)

# --- Vaihe 3 / Moduuli 6: SQL Tokenizer ---
# --- Vaihe 3 / Moduuli 7: SQL Parser (AST) ---
add_library(minidb_parser
    src/parser/tokenizer.cpp
    src/parser/parser.cpp
)
target_include_directories(minidb_parser PUBLIC src)
target_link_libraries(minidb_parser PUBLIC minidb_table)

add_executable(tokenizer_test
    tests/parser/tokenizer_test.cpp
)
target_link_libraries(tokenizer_test PRIVATE minidb_parser GTest::gtest_main)

add_executable(parser_test
    tests/parser/parser_test.cpp
)
target_link_libraries(parser_test PRIVATE minidb_parser GTest::gtest_main)

gtest_discover_tests(tokenizer_test)
gtest_discover_tests(parser_test)

# --- Vaihe 3 / Moduuli 8: Query Planner & Optimizer ---
add_library(minidb_planner
    src/planner/planner.cpp
    src/planner/optimizer.cpp
)
target_include_directories(minidb_planner PUBLIC src)
target_link_libraries(minidb_planner PUBLIC minidb_parser minidb_catalog)

add_executable(planner_test
    tests/planner/planner_test.cpp
)
target_link_libraries(planner_test PRIVATE minidb_planner GTest::gtest_main)

add_executable(optimizer_test
    tests/planner/optimizer_test.cpp
)
target_link_libraries(optimizer_test PRIVATE minidb_planner GTest::gtest_main)

gtest_discover_tests(planner_test)
gtest_discover_tests(optimizer_test)
