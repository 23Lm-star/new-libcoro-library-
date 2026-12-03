@echo off
setlocal
set "ROOT=%~dp0.."
cmake --build "%ROOT%\build-bench" --config Release --parallel
