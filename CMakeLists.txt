cmake_minimum_required(VERSION 3.16)
project(nosqlite C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(nosqlite
    apps/cli/main.c
    src/core/storage/page_manager.c
    src/core/memory/page_table/page_table.c
    src/core/memory/lru_node/lru_node.c
    src/core/memory/buffer_pool/buffer_pool.c
)

target_include_directories(nosqlite PRIVATE src)
target_compile_options(nosqlite PRIVATE -Wall -Wextra -Wpedantic)
