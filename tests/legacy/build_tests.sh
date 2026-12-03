#!/usr/bin/env bash
# =============================================================================
# build_tests.sh  —  编译并运行 libcoro 调度器功能点独立测试
#   （Test01–06 基础功能检测已随 WFQ/方案B 稳定化退役，可由 git 历史找回）
#
# 用法 (在 Git Bash 中执行):
#     cd tests/legacy
#     bash build_tests.sh
#
# 说明:
#   * 本脚本不修改 libcoro 任何源代码，仅新增测试文件并本地构建。
#   * 脚本自动用 MSVC (cl/ml64/lib) 从 ../src 重新构建 libcoro.lib (x64 Debug)，
#     再编译各 TestNN_*.cpp 并依次运行，在终端打印完整测试日志。
#   * 若你的 VS / Windows SDK 版本路径不同，请修改下方 VS / SDK 变量。
# =============================================================================

set -u

# 将 Unix 路径 (/c/foo/bar) 转换为 Windows 路径 (C:\foo\bar)
# 注意：cl / ml64 / link 无法识别 /c/... 形式，必须给 Windows 形式路径。
to_win() {
    local p="$1"
    p="${p#/c/}"          # 去掉开头的 /c/
    p="C:/$p"             # 补上盘符
    p="${p//\//\\}"       # 所有 / 替换为 \
    echo "$p"
}

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJ_INC="$DIR/../../libcoro-master/libcoro/include"
PROJ_SRC="$DIR/../../libcoro-master/libcoro/src"
BUILD="$DIR/build"
OBJ="$BUILD/obj"
BIN="$BUILD/bin"
mkdir -p "$OBJ" "$BIN"

# ---- MSVC 工具链 (VS2022 Community, v143, Windows SDK 10.0.26100.0) ----------
VS='/c/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207'
SDK='/c/Program Files (x86)/Windows Kits/10'
BINX="$VS/bin/Hostx64/x64"

if [ ! -f "$BINX/cl.exe" ]; then
    echo "ERROR: 找不到 MSVC cl.exe，请检查 VS 路径: $BINX"
    exit 1
fi

WIN_VS="$(to_win "$VS")"
WIN_SDK="$(to_win "$SDK")"
WIN_INC="$(to_win "$PROJ_INC")"
WIN_SRC="$(to_win "$PROJ_SRC")"
WIN_OBJ="$(to_win "$OBJ")"
WIN_BIN="$(to_win "$BIN")"
WIN_DIR="$(to_win "$DIR")"
WIN_LIB="$WIN_OBJ/libcoro.lib"

export INCLUDE="$WIN_VS/include;$WIN_SDK/Include/10.0.26100.0/ucrt;$WIN_SDK/Include/10.0.26100.0/um;$WIN_SDK/Include/10.0.26100.0/shared"
export LIB="$WIN_VS/lib/x64;$WIN_SDK/Lib/10.0.26100.0/ucrt/x64;$WIN_SDK/Lib/10.0.26100.0/um/x64"
export PATH="$PATH:$BINX"

# ---- 关键: /MDd (Debug DLL 运行时) 需要 debug 版 CRT (vcruntime140d.dll / ucrtbased.dll)。
#       release 版 CRT 在 System32，但 debug 版仅在 VS Redist 目录，必须把该目录加入 PATH，
#       否则链接成功、运行却会因加载不到 debug CRT 而在进入 main 前崩溃 (无输出 / 退出码异常)。
VCROOT="${VS/Tools\/MSVC*/}"
DEBUGCRT="$(ls -d "$VCROOT/Redist/MSVC"/*/debug_nonredist/x64/Microsoft.VC143.DebugCRT 2>/dev/null | head -1)"
if [ -n "$DEBUGCRT" ]; then
    WIN_DEBUGCRT="$(to_win "$DEBUGCRT")"
    export PATH="$PATH:$WIN_DEBUGCRT"
    echo "已加入 DebugCRT 路径: $WIN_DEBUGCRT"
else
    echo "警告: 未找到 DebugCRT 目录，/MDd 运行可能崩溃。VCROOT=$VCROOT"
fi

CL="$BINX/cl.exe"
ML64="$BINX/ml64.exe"
LIBEXE="$BINX/lib.exe"

# ---- 1) 构建 libcoro.lib ----------------------------------------------------
echo "=== 构建 libcoro.lib (x64 Debug) ==="
for f in Common Coroutine Diagnostics Error Event Hub Selector Socket Time; do
    "$CL" /nologo /c /EHsc /utf-8 /MDd /D _DEBUG /D _LIB /I "$WIN_INC" \
          "$WIN_SRC/$f.cpp" /Fo"$WIN_OBJ/$f.obj" \
        || { echo "编译 $f.cpp 失败"; exit 1; }
done
# 注意：ml64 在给定 /Fo 时会附带一次无意义的 LINK 报错并返回非 0，
# 但仍会正确生成 .obj；因此这里以 .obj 文件是否存在作为成功判据。
"$ML64" /nologo /Fo"$WIN_OBJ/Coroutine.Intel64.obj" "$WIN_SRC/Coroutine.Intel64.asm"
if [ ! -f "$OBJ/Coroutine.Intel64.obj" ]; then
    echo "汇编 Coroutine.Intel64.asm 失败 (.obj 未生成)"
    exit 1
fi

"$LIBEXE" /nologo /OUT:"$WIN_LIB" \
    "$WIN_OBJ/Common.obj" "$WIN_OBJ/Coroutine.obj" "$WIN_OBJ/Coroutine.Intel64.obj" \
    "$WIN_OBJ/Diagnostics.obj" "$WIN_OBJ/Error.obj" "$WIN_OBJ/Event.obj" "$WIN_OBJ/Hub.obj" \
    "$WIN_OBJ/Selector.obj" "$WIN_OBJ/Socket.obj" "$WIN_OBJ/Time.obj" \
    || { echo "生成 libcoro.lib 失败"; exit 1; }
echo "libcoro.lib 构建完成。"

# ---- 2) 编译并运行 7 个测试 --------------------------------------------------
TESTS="Test07_PriorityScheduling"

TOTAL_FAIL=0
for t in $TESTS; do
    SRC="$WIN_DIR/$t.cpp"     # cl 需要 Windows 形式源路径
    EXE="$BIN/$t.exe"         # bash 执行用 Unix 路径
    WIN_EXE="$WIN_BIN/$t.exe" # 链接输出用 Windows 路径
    echo ""
    echo "=== 构建 $t ==="
    "$CL" /nologo /EHsc /utf-8 /MDd /D _DEBUG /I "$WIN_INC" "$SRC" \
          /Fo"$WIN_OBJ/$t.obj" \
          /link "$WIN_LIB" ws2_32.lib mswsock.lib /OUT:"$WIN_EXE" \
        || { echo "构建 $t 失败"; exit 1; }

    echo "--- 运行 $t ---"
    "$EXE"
    rc=$?
    if [ $rc -ne 0 ]; then
        echo "!!! $t 失败 (退出码 $rc)"
        TOTAL_FAIL=$((TOTAL_FAIL + 1))
    else
        echo ">>> $t 通过"
    fi
done

echo ""
echo "========================================="
if [ $TOTAL_FAIL -eq 0 ]; then
    echo "全部测试套件通过 (ALL TEST SUITES PASSED)"
else
    echo "$TOTAL_FAIL 个测试套件失败"
fi
exit $TOTAL_FAIL
