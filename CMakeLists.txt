cmake_minimum_required(VERSION 3.20)
project(libcoro_workspace LANGUAGES CXX)

# 工作区入口：只聚合 tests/ 独立工程。
# 产品库自身仍由 libcoro-master/libcoro/CMakeLists.txt 独立构建。
add_subdirectory(tests)
