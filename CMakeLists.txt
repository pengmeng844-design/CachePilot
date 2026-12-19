cmake_minimum_required(VERSION 3.20)
project(CachePilot VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
include(CTest)

option(CACHEPILOT_BUILD_HTTP "Build the HTTP simulation gateway and Conductor client" ON)
set(CACHEPILOT_SANITIZER "none" CACHE STRING "none, address-undefined, or thread")
set_property(CACHE CACHEPILOT_SANITIZER PROPERTY STRINGS none address-undefined thread)

add_library(cachepilot_options INTERFACE)
target_include_directories(cachepilot_options INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(cachepilot_options INTERFACE Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(cachepilot_options INTERFACE -Wall -Wextra -Wpedantic)
endif()

if(NOT CACHEPILOT_SANITIZER STREQUAL "none")
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "Requested sanitizer requires GCC or Clang")
    endif()
    if(CACHEPILOT_SANITIZER STREQUAL "address-undefined")
        set(instrumentation -fsanitize=address,undefined)
    elseif(CACHEPILOT_SANITIZER STREQUAL "thread")
        set(instrumentation -fsanitize=thread)
    else()
        message(FATAL_ERROR "Select exactly one of none, address-undefined or thread")
    endif()
    target_compile_options(cachepilot_options INTERFACE ${instrumentation}
        -g1 -fno-omit-frame-pointer -fno-optimize-sibling-calls)
    target_link_options(cachepilot_options INTERFACE ${instrumentation})
endif()

function(cachepilot_library target)
    add_library(${target} ${ARGN})
    target_link_libraries(${target} PUBLIC cachepilot_options)
endfunction()

cachepilot_library(cachepilot_prefix src/prefix/prefix_cache_index.cpp)
cachepilot_library(cachepilot_registry src/registry/node_registry.cpp)
cachepilot_library(cachepilot_metrics src/metrics/metrics_collector.cpp)
cachepilot_library(cachepilot_scheduler src/scheduler/scheduling_engine.cpp)
target_link_libraries(cachepilot_scheduler PUBLIC cachepilot_prefix cachepilot_registry cachepilot_metrics)
cachepilot_library(cachepilot_gateway src/gateway/cachepilot_router.cpp)
target_link_libraries(cachepilot_gateway PUBLIC cachepilot_scheduler)

add_executable(cachepilot_bench src/main.cpp)
target_link_libraries(cachepilot_bench PRIVATE cachepilot_gateway)

if(CACHEPILOT_BUILD_HTTP)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(HTTPLIB REQUIRED IMPORTED_TARGET cpp-httplib>=0.11.4)
    pkg_check_modules(CURLCLIENT REQUIRED IMPORTED_TARGET libcurl>=7.84.0)
    find_package(nlohmann_json REQUIRED)
    cachepilot_library(cachepilot_conductor
        src/conductor/conductor_cache_query.cpp
        src/conductor/http_transport.cpp
        src/conductor/query_codec.cpp
        src/conductor/response_codec.cpp)
    target_link_libraries(cachepilot_conductor PUBLIC cachepilot_prefix PRIVATE PkgConfig::CURLCLIENT)
    add_executable(cachepilot_http src/http_gateway.cpp)
    target_link_libraries(cachepilot_http PRIVATE cachepilot_gateway cachepilot_conductor
        PkgConfig::HTTPLIB nlohmann_json::nlohmann_json)
endif()

if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    include(GoogleTest)
    function(cachepilot_test target file)
        add_executable(${target} ${file})
        target_link_libraries(${target} PRIVATE ${ARGN} GTest::gtest_main)
        gtest_discover_tests(${target} DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 60
            PROPERTIES TIMEOUT 180)
    endfunction()

    cachepilot_test(prefix_cache_index_test tests/unit/prefix_cache_index_test.cpp cachepilot_prefix)
    cachepilot_test(node_registry_test tests/unit/node_registry_test.cpp cachepilot_registry)
    cachepilot_test(metrics_collector_test tests/unit/metrics_collector_test.cpp cachepilot_metrics)
    cachepilot_test(scheduling_engine_test tests/unit/scheduling_engine_test.cpp cachepilot_scheduler)
    cachepilot_test(cachepilot_router_test tests/integration/cachepilot_router_test.cpp cachepilot_gateway)
    cachepilot_test(stress_concurrency_test tests/unit/stress_concurrency_test.cpp cachepilot_gateway)
    cachepilot_test(boundary_test tests/unit/boundary_test.cpp cachepilot_gateway)
    add_test(NAME pending_cache_timing COMMAND cachepilot_bench --self-test)

    if(CACHEPILOT_BUILD_HTTP)
        find_package(Python3 3.9 COMPONENTS Interpreter REQUIRED)
        foreach(test_name IN ITEMS http_gateway_smoke conductor_gateway_smoke)
            add_test(NAME ${test_name}
                COMMAND ${Python3_EXECUTABLE} -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/${test_name}.py"
                $<TARGET_FILE:cachepilot_http>)
            set_tests_properties(${test_name} PROPERTIES TIMEOUT 90
                RESOURCE_LOCK cachepilot_gateway_port)
        endforeach()
    endif()
endif()
