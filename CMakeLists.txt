cmake_minimum_required(VERSION 3.16)
project(MiniDBMS VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(MSVC)
  add_compile_options(/W4 /permissive- /EHsc)
else()
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

# Link the C++ runtime statically on MinGW so the .exe files run without
# needing the MSYS2 DLLs on PATH.
if(MINGW)
  add_link_options(-static)
endif()

# ---------------------------------------------------------------------------
# Core engine library
# ---------------------------------------------------------------------------
add_library(minidb_core STATIC
  src/common/value.cpp
  src/common/paths.cpp
  src/storage/pager.cpp
  src/storage/record.cpp
  src/storage/heap_file.cpp
  src/storage/dir_lock.cpp
  src/index/btree.cpp
  src/txn/wal.cpp
  src/txn/transaction.cpp
  src/txn/lock_manager.cpp
  src/sql/ast.cpp
  src/sql/lexer.cpp
  src/sql/parser.cpp
  src/engine/catalog.cpp
  src/engine/executor.cpp
  src/engine/executor_join.cpp
  src/engine/advisor.cpp
  src/engine/data_io.cpp
  src/engine/expression.cpp
  src/engine/planner.cpp
  src/engine/optimizer.cpp
  src/engine/database.cpp
  src/engine/schema_ops.cpp
  src/engine/join.cpp
  src/engine/workspace.cpp
  src/engine/session.cpp
  src/engine/result_format.cpp
)
target_include_directories(minidb_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
find_package(Threads REQUIRED)
target_link_libraries(minidb_core PUBLIC Threads::Threads)

# ---------------------------------------------------------------------------
# Executables
# ---------------------------------------------------------------------------
add_executable(minidb src/cli/main.cpp)
target_link_libraries(minidb PRIVATE minidb_core)

add_executable(minidb_bench bench/benchmark.cpp)
target_link_libraries(minidb_bench PRIVATE minidb_core)

# ---------------------------------------------------------------------------
# Web interface (MiniDB Studio): local HTTP server + JSON API on the engine.
# The frontend lives in web/ and is served from disk.
# ---------------------------------------------------------------------------
add_library(minidb_web STATIC
  src/server/http.cpp
  src/server/json.cpp
  src/server/web_api.cpp
)
target_link_libraries(minidb_web PUBLIC minidb_core)
if(WIN32)
  target_link_libraries(minidb_web PUBLIC ws2_32)
endif()

add_executable(minidb_server src/server/server_main.cpp)
target_link_libraries(minidb_server PRIVATE minidb_web)

# ---------------------------------------------------------------------------
# Tests (run with: ctest --test-dir build --output-on-failure)
# ---------------------------------------------------------------------------
enable_testing()
foreach(test_name test_storage test_btree test_parser test_engine test_workspace test_join test_txn test_sql test_schema test_optimizer test_concurrency test_studio)
  add_executable(${test_name} tests/${test_name}.cpp)
  target_link_libraries(${test_name} PRIVATE minidb_core)
  add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

add_executable(test_server tests/test_server.cpp)
target_link_libraries(test_server PRIVATE minidb_web)
add_test(NAME test_server COMMAND test_server)
