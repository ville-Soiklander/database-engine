cmake_minimum_required(VERSION 3.16)
project(minidb LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

# Emit compile_commands.json into the build directory.
# WHY: clang-tidy needs the exact compiler invocation (include paths, standard,
# defines) for every translation unit in order to parse the code the same way
# the compiler does. Without this database the static analysis step cannot run.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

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

# --- GLFW: window/input library for the (later round's) ImGui-based GUI ---
# Examples/tests/docs are disabled to keep the build fast and to avoid
# pulling in targets this project never uses.
FetchContent_Declare(
    glfw
    GIT_REPOSITORY https://github.com/glfw/glfw.git
    GIT_TAG        3.4
)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(glfw)

# Vendored third-party source - not this project's own code, so it must not
# be held to this project's zero-warning bar (see add_compile_options above).
target_compile_options(glfw PRIVATE -w)

# --- Dear ImGui: immediate-mode GUI library for the (later round's) GUI ---
# ImGui ships no CMakeLists.txt of its own (plain source drop), so the
# library target is declared by hand here, compiling only the core files
# plus the GLFW + OpenGL2 backend (OpenGL2 needs no separate loader library
# like glad/gl3w - just the system opengl32 - keeping the dependency surface
# minimal). imgui_demo.cpp is intentionally excluded: not needed, only adds
# compile time.
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.5
)
FetchContent_MakeAvailable(imgui)

find_package(OpenGL REQUIRED)

add_library(imgui
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl2.cpp
    ${imgui_SOURCE_DIR}/misc/cpp/imgui_stdlib.cpp
)
target_include_directories(imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends ${imgui_SOURCE_DIR}/misc/cpp)
target_link_libraries(imgui PUBLIC glfw OpenGL::GL)

# Vendored third-party source - not this project's own code, so it must not
# be held to this project's zero-warning bar (see add_compile_options above).
target_compile_options(imgui PRIVATE -w)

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

# --- Vaihe 2 / Moduuli 5 (esisiirretty): TablePage on its own library ---
# WHY its own library rather than bundled into minidb_table: Catalog::create_table
# (below) must call TablePage::init() on a freshly allocated page so that every
# Catalog-created table is immediately ready for TableHeap row operations (see
# catalog.cpp). minidb_table already depends PUBLIC on minidb_catalog (for
# Schema, used by tuple.cpp), so minidb_catalog cannot also depend PUBLIC on
# minidb_table without a circular library dependency. table_page.cpp itself
# needs no Catalog/Schema knowledge (Tuple's Schema-free methods it calls -
# from_raw/get_length/get_data - are inline in tuple.hpp precisely so this
# library needs nothing beyond minidb_buffer), so it can sit below both.
add_library(minidb_page
    src/storage/table_page.cpp
)
target_include_directories(minidb_page PUBLIC src)
target_link_libraries(minidb_page PUBLIC minidb_buffer)

# --- Vaihe 1 / Moduuli 4: Catalog / Schema Manager (core) ---
add_library(minidb_catalog
    src/catalog/catalog.cpp
)
target_include_directories(minidb_catalog PUBLIC src)
target_link_libraries(minidb_catalog PUBLIC minidb_buffer minidb_index minidb_page)
target_link_libraries(minidb_catalog PRIVATE spdlog::spdlog)

add_executable(catalog_index_test
    tests/catalog/catalog_index_test.cpp
)
target_link_libraries(catalog_index_test PRIVATE minidb_catalog minidb_index GTest::gtest_main)

gtest_discover_tests(catalog_index_test)

# --- Vaihe 2 / Moduuli 5: Value + Tuple + Table Heap ---
add_library(minidb_table
    src/storage/value.cpp
    src/storage/tuple.cpp
    src/storage/table_heap.cpp
)
target_include_directories(minidb_table PUBLIC src)
target_link_libraries(minidb_table PUBLIC minidb_buffer minidb_catalog minidb_page)

# catalog_test moved here (after minidb_table) because this file's table-
# metadata-persistence tests build a real TableHeap to read rows back
# through a reloaded Catalog - minidb_table already links minidb_catalog
# PUBLIC, so both layers are available transitively, and CMake requires
# the referenced target to already exist earlier in this file's order.
add_executable(catalog_test
    tests/catalog/catalog_test.cpp
)
target_link_libraries(catalog_test PRIVATE minidb_table GTest::gtest_main)

gtest_discover_tests(catalog_test)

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

# --- Vaihe 4 / Moduuli 10: Transaction Manager & WAL ---
# WHY this block now sits BEFORE Module 9's: minidb_executor (below) needs to
# link minidb_concurrency so ExecutorContext can carry a live Transaction/
# LockManager/LogManager (Module 9-10 integration), and CMake resolves
# target_link_libraries() against targets that must already exist earlier in
# this same file's top-to-bottom script order.
find_package(Threads REQUIRED)

add_library(minidb_concurrency
    src/concurrency/log_manager.cpp
    src/concurrency/transaction.cpp
    src/concurrency/lock_manager.cpp
    src/concurrency/transaction_manager.cpp
    src/concurrency/recovery_manager.cpp
)
target_include_directories(minidb_concurrency PUBLIC src)
target_link_libraries(minidb_concurrency PUBLIC minidb_table)
target_link_libraries(minidb_concurrency PRIVATE Threads::Threads)
# WHY: recovery_manager.cpp logs redo/undo failures that are deliberately
# swallowed, so this target needs the logger. The other spdlog links above are
# PRIVATE, which means their include directories do not propagate here.
target_link_libraries(minidb_concurrency PRIVATE spdlog::spdlog)

add_executable(log_manager_transaction_test
    tests/concurrency/log_manager_and_transaction_test.cpp
)
target_link_libraries(log_manager_transaction_test PRIVATE minidb_concurrency GTest::gtest_main Threads::Threads)

add_executable(lock_manager_transaction_manager_test
    tests/concurrency/lock_manager_and_transaction_manager_test.cpp
)
target_link_libraries(lock_manager_transaction_manager_test PRIVATE minidb_concurrency GTest::gtest_main Threads::Threads)

gtest_discover_tests(log_manager_transaction_test)
gtest_discover_tests(lock_manager_transaction_manager_test)

# --- Vaihe 4 / Moduuli 9: Executor (Volcano Model) ---
# Links minidb_concurrency (in addition to minidb_planner + minidb_table) so
# that ExecutorContext (executor.hpp) can carry an optional Transaction*/
# LockManager*/LogManager* for this round's Executor-TransactionManager
# integration - see executor.hpp's WHY comment on ExecutorContext.
add_library(minidb_executor
    src/executor/expr_evaluator.cpp
    src/executor/seq_scan_executor.cpp
    src/executor/index_scan_executor.cpp
    src/executor/filter_executor.cpp
    src/executor/aggregate_executor.cpp
    src/executor/group_aggregate_executor.cpp
    src/executor/join_executor.cpp
    src/executor/projection_executor.cpp
    src/executor/sort_executor.cpp
    src/executor/limit_executor.cpp
    src/executor/insert_executor.cpp
    src/executor/update_executor.cpp
    src/executor/delete_executor.cpp
    src/executor/create_table_executor.cpp
    src/executor/create_index_executor.cpp
    src/executor/drop_table_executor.cpp
    src/executor/drop_index_executor.cpp
    src/executor/executor_engine.cpp
)
target_include_directories(minidb_executor PUBLIC src)
target_link_libraries(minidb_executor PUBLIC minidb_planner minidb_table minidb_concurrency)
# WHY: executor_engine.cpp logs the deliberately swallowed cleanup failure of an
# implicit transaction. minidb_concurrency links spdlog PRIVATE, so its include
# directories are not visible here and this target needs its own link.
target_link_libraries(minidb_executor PRIVATE spdlog::spdlog)

add_executable(query_executor_test
    tests/executor/expr_evaluator_and_query_executor_test.cpp
)
target_link_libraries(query_executor_test PRIVATE minidb_executor GTest::gtest_main)

add_executable(dml_ddl_executor_test
    tests/executor/dml_ddl_executor_and_engine_test.cpp
)
target_link_libraries(dml_ddl_executor_test PRIVATE minidb_executor GTest::gtest_main)

gtest_discover_tests(query_executor_test)
gtest_discover_tests(dml_ddl_executor_test)

# --- Executor <-> TransactionManager integration tests (Module 9-10) ---
add_executable(executor_transaction_integration_test
    tests/concurrency/executor_transaction_integration_test.cpp
)
target_link_libraries(executor_transaction_integration_test PRIVATE minidb_executor GTest::gtest_main Threads::Threads)

add_executable(explicit_transaction_test
    tests/concurrency/explicit_transaction_test.cpp
)
target_link_libraries(explicit_transaction_test PRIVATE minidb_executor GTest::gtest_main Threads::Threads)

add_executable(recovery_test
    tests/concurrency/recovery_test.cpp
)
target_link_libraries(recovery_test PRIVATE minidb_executor GTest::gtest_main Threads::Threads)

gtest_discover_tests(executor_transaction_integration_test)
gtest_discover_tests(explicit_transaction_test)
gtest_discover_tests(recovery_test)

# --- Vaihe 6 / Moduuli 11: REPL / CLI ---
add_library(minidb_shell
    src/shell/repl.cpp
)
target_include_directories(minidb_shell PUBLIC src)
target_link_libraries(minidb_shell PUBLIC minidb_executor minidb_concurrency)

add_executable(minidb src/main.cpp)
target_link_libraries(minidb PRIVATE minidb_shell)

add_executable(repl_logic_test
    tests/shell/repl_logic_test.cpp
)
target_link_libraries(repl_logic_test PRIVATE minidb_shell GTest::gtest_main)

gtest_discover_tests(repl_logic_test)

# --- GUI backend (Round 1): UI-framework-agnostic DbSession + demo script ---
# WHY this is a separate library from minidb_shell rather than folded into
# it: DbSession is REPL's sibling, not a refactor of it (see
# src/gui/db_session.hpp's file-level WHY) - it needs the same
# executor+concurrency stack minidb_shell already depends on, but must stay
# decoupled from REPL's stdin/stdout-specific code. No GUI executable target
# is added here - that is a later round's work, once actual ImGui/GLFW
# rendering code exists on top of this backend.
add_library(minidb_gui_backend
    src/gui/db_session.cpp
    src/gui/demo_script.cpp
)
target_include_directories(minidb_gui_backend PUBLIC src)
target_link_libraries(minidb_gui_backend PUBLIC minidb_executor minidb_concurrency)

add_executable(gui_backend_test
    tests/gui/db_session_test.cpp
    tests/gui/demo_script_test.cpp
)
target_link_libraries(gui_backend_test PRIVATE minidb_gui_backend GTest::gtest_main)
gtest_discover_tests(gui_backend_test)

# --- GUI application (Round 2): AppWindow (ImGui rendering) + entry point ---
# WHY no test executable here: rendering/window code is verified manually
# (see this round's manual verification steps) - minidb_gui_backend's own
# logic (DbSession, build_demo_script()) is already unit tested above via
# gui_backend_test, which is all of this target's behavior that is
# meaningfully unit-testable without a real display.
add_executable(minidb_gui
    src/gui/app_window.cpp
    src/gui/main_gui.cpp
)
target_link_libraries(minidb_gui PRIVATE minidb_gui_backend imgui)
