cmake_minimum_required(VERSION 3.20)
project(CachePilot VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

enable_testing()
find_package(GTest REQUIRED)

add_library(cachepilot_prefix
    src/prefix/prefix_cache_index.cpp
)
target_include_directories(cachepilot_prefix PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(cachepilot_prefix PRIVATE -Wall -Wextra -Wpedantic)

add_library(cachepilot_registry
    src/registry/node_registry.cpp
)
target_include_directories(cachepilot_registry PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(cachepilot_registry PRIVATE -Wall -Wextra -Wpedantic)

add_library(cachepilot_metrics
    src/metrics/metrics_collector.cpp
)
target_include_directories(cachepilot_metrics PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(cachepilot_metrics PRIVATE -Wall -Wextra -Wpedantic)

add_library(cachepilot_scheduler
    src/scheduler/scheduling_engine.cpp
)
target_include_directories(cachepilot_scheduler PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(cachepilot_scheduler PUBLIC
    cachepilot_prefix
    cachepilot_registry
    cachepilot_metrics
)
target_compile_options(cachepilot_scheduler PRIVATE -Wall -Wextra -Wpedantic)

add_library(cachepilot_gateway
    src/gateway/cachepilot_router.cpp
)
target_include_directories(cachepilot_gateway PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(cachepilot_gateway PUBLIC
    cachepilot_scheduler
)
target_compile_options(cachepilot_gateway PRIVATE -Wall -Wextra -Wpedantic)

add_executable(prefix_cache_index_test
    tests/unit/prefix_cache_index_test.cpp
)
target_link_libraries(prefix_cache_index_test PRIVATE
    cachepilot_prefix
    GTest::gtest_main
)

add_executable(node_registry_test
    tests/unit/node_registry_test.cpp
)
target_link_libraries(node_registry_test PRIVATE
    cachepilot_registry
    GTest::gtest_main
)

add_executable(metrics_collector_test
    tests/unit/metrics_collector_test.cpp
)
target_link_libraries(metrics_collector_test PRIVATE
    cachepilot_metrics
    GTest::gtest_main
)

add_executable(scheduling_engine_test
    tests/unit/scheduling_engine_test.cpp
)
target_link_libraries(scheduling_engine_test PRIVATE
    cachepilot_scheduler
    GTest::gtest_main
)

add_executable(cachepilot_router_test
    tests/integration/cachepilot_router_test.cpp
)
target_link_libraries(cachepilot_router_test PRIVATE
    cachepilot_gateway
    GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(prefix_cache_index_test)
gtest_discover_tests(node_registry_test)
gtest_discover_tests(metrics_collector_test)
gtest_discover_tests(scheduling_engine_test)
gtest_discover_tests(cachepilot_router_test)
add_executable(cachepilot_bench src/main.cpp)
target_link_libraries(cachepilot_bench PRIVATE cachepilot_gateway)
add_test(NAME pending_cache_timing COMMAND cachepilot_bench --self-test)
find_package(PkgConfig REQUIRED)
pkg_check_modules(HTTPLIB REQUIRED IMPORTED_TARGET cpp-httplib)
find_package(nlohmann_json REQUIRED)

add_executable(cachepilot_http src/http_gateway.cpp)
target_link_libraries(cachepilot_http PRIVATE
    cachepilot_gateway
    PkgConfig::HTTPLIB
    nlohmann_json::nlohmann_json
)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

add_test(
    NAME http_gateway_smoke
    COMMAND
        ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/http_gateway_smoke.py
        $<TARGET_FILE:cachepilot_http>
)