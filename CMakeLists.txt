# cmake_minimum_required(VERSION 3.16)

# project(redis_from_scratch
#     VERSION 0.1
#     LANGUAGES CXX
# )

# set(CMAKE_CXX_STANDARD 20)
# set(CMAKE_CXX_STANDARD_REQUIRED ON)
# set(CMAKE_CXX_EXTENSIONS OFF)

# add_executable(redis-server
#     src/main.cpp
#     src/protocol/resp.cpp
#     src/protocol/resp_protocol.cpp
# )

# target_include_directories(redis-server PRIVATE
#     ${PROJECT_SOURCE_DIR}/include
# )

# target_compile_options(redis-server PRIVATE
#     -Wall
#     -Wextra
#     -Wpedantic
# )

# add_executable(tcp_tests
#     tests/tcp_tests.cpp
# )

# target_compile_options(tcp_tests PRIVATE
#     -Wall
#     -Wextra
#     -Wpedantic
# )

# add_executable(array_parser_tests
#     tests/arrayParserTests.cpp
#     src/protocol/resp.cpp
# )

# target_include_directories(array_parser_tests PRIVATE
#     ${PROJECT_SOURCE_DIR}/include
# )

# target_compile_options(array_parser_tests PRIVATE
#     -Wall
#     -Wextra
#     -Wpedantic
# )

cmake_minimum_required(VERSION 3.16)

project(redis_from_scratch
    VERSION 0.1
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)


add_executable(redis-server
    src/main.cpp
    src/protocol/resp.cpp
    src/protocol/resp_protocol.cpp
    src/protocol/resp_serializer.cpp
    src/storage/keyspace.cpp
    src/commands/command_dispatcher.cpp
    src/commands/command_handler.cpp
)

target_include_directories(redis-server PRIVATE
    ${PROJECT_SOURCE_DIR}/include
)

target_compile_options(redis-server PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)


add_executable(tcp_tests
    tests/tcp_tests.cpp
)

target_compile_options(tcp_tests PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)



add_executable(array_parser_tests
    tests/arrayParserTests.cpp
    src/protocol/resp.cpp
)

target_include_directories(array_parser_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/include
)

target_compile_options(array_parser_tests PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)



add_executable(serializer_tests
    tests/serializerTests.cpp
    src/protocol/resp.cpp
    src/protocol/resp_serializer.cpp
)

target_include_directories(serializer_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/include
)

target_compile_options(serializer_tests PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

add_executable(keyspace_tests
    tests/keyspace_test.cpp
    src/storage/keyspace.cpp
)
target_include_directories(keyspace_tests PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_options(keyspace_tests PRIVATE -Wall -Wextra -Wpedantic)

add_executable(benchmark benchmarking/benchmark.cpp)
target_compile_options(benchmark PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_test(NAME parser_tests COMMAND array_parser_tests)
add_test(NAME serializer_tests COMMAND serializer_tests)
add_test(NAME keyspace_tests COMMAND keyspace_tests)
