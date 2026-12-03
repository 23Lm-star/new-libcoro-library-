# Copyright (c) 2010 Matt Fichman
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
# 
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
# 
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, APEXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

# =====================================================================
# 文件：Coroutine.Intel64.s
# 平台：OS X / Linux x64（AT&T 语法，System V AMD64 调用约定）
# 作用：实现协程上下文切换函数 coroSwapContext(from, to)。
#       保存 from 的通用寄存器到栈、写入 from->stackPointer_，
#       再从 to->stackPointer_ 恢复栈并弹出 to 的寄存器，最后 ret。
#       与 Windows 版相比，无需保存 SEH 段寄存器；coroCurrent 由 C++ 侧更新。
#       参数：rdi = from（第 1 参数），rsi = to（第 2 参数）。
# =====================================================================


# Pointer to the current coroutine.  Used by Coroutine__resume() to set the
# caller of the coroutine that is being resumed, and by Coroutine__yield() to
# switch from the current coroutine to the caller.


.section __TEXT,__text,regular,pure_instructions
.globl _coroSwapContext
.align 4, 0x90
_coroSwapContext: # (from, to)
    # Resume the coroutine passed in as the first argument by saving the state
    # of the current coroutine, and loading the other corountine's state.
    # Then, 'return' to the caller of the other coroutine's yield() invocation.
    #
    # **** NOTE: If any of the 'push' instructions below change, then
    # Coroutine.c must also be modified!!!
    #
    # On entry to this function, the stack looks like this:
    # rsi    to 
    # rdi    from
    pushq %rbp                      # 保存通用寄存器（顺序与 StackFrame 一致）
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, 16(%rdi) # Save the sp for 'from'   # 把当前栈顶写入 from->stackPointer_（偏移 16）
    movq 16(%rsi), %rsp # Restore the sp for 'to'  # 从 to->stackPointer_ 恢复栈顶（切到 to 的栈）
    popq %r15                       # 恢复 to 之前保存的通用寄存器
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    popq %rbp
    ret                             # 返回——首次切换跳到 coroStart，之后回到上次 yield 处
