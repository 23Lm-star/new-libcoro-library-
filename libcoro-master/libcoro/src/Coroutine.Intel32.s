; Copyright (c) 2010 Matt Fichman
;
; Permission is hereby granted, free of charge, to any person obtaining a copy
; of this software and associated documentation files (the "Software"), to deal
; in the Software without restriction, including without limitation the rights
; to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
; copies of the Software, and to permit persons to whom the Software is
; furnished to do so, subject to the following conditions:
; 
; The above copyright notice and this permission notice shall be included in
; all copies or substantial portions of the Software.
; 
; THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, APEXPRESS OR
; IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
; FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
; AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
; LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
; OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
; SOFTWARE.

; =====================================================================
; 文件：Coroutine.Intel32.s
; 平台：Windows x86（MASM 语法，32 位 cdecl 调用约定）
; 作用：实现协程上下文切换函数 coroSwapContext(from, to)。
;       参数通过栈传递：[esp+4]=from，[esp+8]=to。
;       保存 from 的通用寄存器与 fs 段（SEH），写入 from->stackPointer_（偏移 8），
;       再从 to->stackPointer_ 恢复栈并弹出 to 的寄存器，最后 ret。
;       注意：coroCurrent 在此处被设为 to（eax）。
; =====================================================================


; Pointer to the current coroutine.  Used by Coroutine__resume() to set the
; 'caller' of the coroutine that is being resumed, and by Coroutine__yield() to
; switch from the current coroutine to the caller.

.MODEL flat, C
.STACK 100h

.DATA
EXTERN coroCurrent:DWORD          ; 引用 Coroutine.cpp 中的线程局部变量 coroCurrent（32 位指针）

.CODE
coroSwapContext PROC ; (from, to)
    ; Resume the coroutine passed in as the first argument by saving the state
    ; of the current coroutine, and loading the other corountine's state.
    ; Then, 'return' to the caller of the other coroutine's yield() invocation.
    ;
    ; **** NOTE: If any of the 'push' instructions below change, then
    ; Coroutine.c must also be modified!!!
    ;
    ; On entry to this function, the stack looks like this;
    ; rsp+8  to
    ; rsp+4  from
    ; rsp+0  return address
    mov eax, [esp+8] ; Load 'to'           ; eax = to
    mov ecx, [esp+4] ; Load 'from'         ; ecx = from
    mov [coroCurrent], eax
    ; Set the 'current coroutine' equal to ARG1

    push ebp                        ; 保存通用寄存器（顺序与 StackFrame 对应）
    push eax
    push ebx
    push ecx
    push edx
    push esi
    push edi

    assume fs:nothing
    push dword ptr fs:[0]           ; 保存 Windows x86 的 SEH 链/栈基址/栈界限
    push dword ptr fs:[4]
    push dword ptr fs:[8]
    assume fs:error
    ; Save structured exception handling chain

    mov [ecx+8], esp ; Save the sp for 'from'  ; 把当前栈顶写入 from->stackPointer_（偏移 8）
    mov esp, [eax+8] ; Restore the sp for 'to'  ; 从 to->stackPointer_ 恢复栈顶（切到 to 的栈）

    assume fs:nothing
    pop dword ptr fs:[8]            ; 恢复 to 的 SEH 链/栈基址/栈界限
    pop dword ptr fs:[4]
    pop dword ptr fs:[0]
    assume fs:error
    ; Restore structured exception handling chain

    pop edi                         ; 恢复 to 之前保存的通用寄存器
    pop esi
    pop edx
    pop ecx
    pop ebx
    pop eax
    pop ebp
    ret                             ; 返回——首次切换跳到 coroStart，之后回到上次 yield 处
coroSwapContext ENDP
END
