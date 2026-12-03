cmake_minimum_required(VERSION 3.20)
project(coro_tests VERSION 1.0 LANGUAGES CXX)

# 测试与性能评估独立工程：只依赖 libcoro 产品库，产品库不感知本工程。
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin/Debug")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin/Release")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/bin/RelWithDebInfo")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}/bin/MinSizeRel")

if(WIN32 AND MSVC)
    enable_language(ASM_MASM)
endif()

add_subdirectory(
    "${CMAKE_CURRENT_SOURCE_DIR}/../libcoro-master/libcoro"
    "${CMAKE_BINARY_DIR}/libcoro_lib"
    EXCLUDE_FROM_ALL
)

enable_testing()

# 公共编译选项：所有测试目标共用。
function(coro_apply_test_options target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /utf-8)
        if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 4)
            target_link_options(${target} PRIVATE /SAFESEH:NO)
        endif()
    endif()
endfunction()

add_subdirectory(third_party)
add_subdirectory(legacy)
add_subdirectory(cases)

option(CORO_BUILD_BENCH "Build performance benchmark executables" OFF)
if(CORO_BUILD_BENCH)
    add_subdirectory(bench)
endif()
