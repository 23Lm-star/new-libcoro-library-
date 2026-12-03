cmake_minimum_required(VERSION 3.10)
project(libcoro VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CORO_SOURCES
    src/Common.cpp
    src/Coroutine.cpp
    src/Diagnostics.cpp
    src/Error.cpp
    src/Event.cpp
    src/Hub.cpp
    src/Selector.cpp
    src/Socket.cpp
    src/Time.cpp
)
# 供同级 tests/ 独立工程复用，避免测试工程重复维护源码清单。
set(CORO_SOURCES "${CORO_SOURCES}" CACHE INTERNAL "libcoro product source list")

if(WIN32 AND MSVC)
    enable_language(ASM_MASM)
endif()

# Product library: never compiled with CORO_TESTING, so consumers that include
# the headers without CORO_TESTING always resolve the matching non-test symbols.
add_library(coro STATIC ${CORO_SOURCES})
# Test library: same sources with CORO_TESTING, matching test translation units.
add_library(coro_testing STATIC ${CORO_SOURCES})
target_compile_definitions(coro_testing PRIVATE CORO_TESTING)

function(coro_configure_target target)
    if(MSVC)
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
    endif()

    target_include_directories(${target} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    )

    target_compile_definitions(${target} PRIVATE CORO_STACK_SIZE=1048576)

    if(WIN32)
        target_compile_definitions(${target} PRIVATE _WIN32)
        target_link_libraries(${target} PUBLIC ws2_32)
        if(MSVC)
            if(CMAKE_SIZEOF_VOID_P EQUAL 8)
                target_sources(${target} PRIVATE src/Coroutine.Intel64.asm)
            else()
                set_source_files_properties(src/Coroutine.Intel32.s PROPERTIES LANGUAGE ASM_MASM)
                target_sources(${target} PRIVATE src/Coroutine.Intel32.s)
            endif()
        endif()
        if(CMAKE_BUILD_TYPE STREQUAL "Debug")
            target_compile_definitions(${target} PRIVATE _DEBUG)
        endif()
    endif()

    set_target_properties(${target} PROPERTIES
        POSITION_INDEPENDENT_CODE ON
    )
endfunction()

coro_configure_target(coro)
coro_configure_target(coro_testing)

# 开发期开关：把运行时违规升级为 terminate，便于本地/CI 快速暴露问题。
# 默认关闭，默认行为是「上报 + 按各检测点定义的恢复动作」，不终止进程。
option(CORO_VIOLATION_FATAL "Treat runtime protocol violations as fatal" OFF)
if(CORO_VIOLATION_FATAL)
    target_compile_definitions(coro PRIVATE CORO_VIOLATION_FATAL)
    target_compile_definitions(coro_testing PRIVATE CORO_VIOLATION_FATAL)
endif()

set_target_properties(coro PROPERTIES OUTPUT_NAME "coro")
set_target_properties(coro_testing PROPERTIES OUTPUT_NAME "coro_testing")

install(TARGETS coro
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
)

install(DIRECTORY include/
    DESTINATION include
    FILES_MATCHING PATTERN "*.hpp"
)

# ---------------------------------------------------------------------------
# 示例：非测试代码，随产品库一起构建。
# ---------------------------------------------------------------------------
if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR NOT DEFINED CMAKE_BUILD_TYPE OR CMAKE_CONFIGURATION_TYPES)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/example/basic.cpp")
        add_executable(example_basic example/basic.cpp)
        target_link_libraries(example_basic coro)
        if(MSVC)
            target_compile_options(example_basic PRIVATE /utf-8)
            if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 4)
                target_link_options(example_basic PRIVATE /SAFESEH:NO)
            endif()
        endif()
        install(TARGETS example_basic RUNTIME DESTINATION bin)
    endif()
endif()

# 测试与性能基准位于仓库根目录的 tests/ 独立工程，本文件不再定义任何测试目标。
