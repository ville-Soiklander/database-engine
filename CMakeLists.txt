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

# Moduulikohtaiset kirjasto- ja testitargetit lisätään tähän sitä
# mukaa kun moduulit valmistuvat.

# --- Vaihe 1 / Moduuli 1: common-tyypit + Disk Manager ---
add_library(minidb_storage
    src/storage/disk_manager.cpp
)
target_include_directories(minidb_storage PUBLIC src)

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
