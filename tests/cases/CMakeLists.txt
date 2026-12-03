# 新测试统一使用 Catch2：每个 *.cpp 自动成为一个可执行目标。
# 新增测试只需把源文件放进本目录，并在 tests/matrix/cases.json 增加一条记录。
file(GLOB CORO_CASE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")

foreach(source ${CORO_CASE_SOURCES})
    get_filename_component(name "${source}" NAME_WE)
    add_executable(${name} "${source}")
    target_link_libraries(${name} PRIVATE coro_testing catch2_main)
    target_compile_definitions(${name} PRIVATE CORO_TESTING)
    coro_apply_test_options(${name})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES LABELS "catch2")
endforeach()
