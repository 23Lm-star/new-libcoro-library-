@echo off
setlocal
set "ROOT=%~dp0.."
cmake -S "%ROOT%" -B "%ROOT%\build-bench" -G "Visual Studio 17 2022" -A x64 -DCORO_BUILD_BENCH=ON
