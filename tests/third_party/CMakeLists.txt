# Catch2 v3 amalgamated：随仓库内置，保证离线可构建。
add_library(catch2_main STATIC catch2/catch_amalgamated.cpp)
target_include_directories(catch2_main PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/catch2")
if(MSVC)
    target_compile_options(catch2_main PRIVATE /utf-8)
endif()
