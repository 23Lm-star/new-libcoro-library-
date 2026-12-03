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
; 文件：Coroutine.Intel64.asm
; 平台：Windows x64（MASM 语法）
; 作用：实现协程上下文切换函数 coroSwapContext(from, to)。
;       它保存“当前协程(from)”的全部调用者保存寄存器与 SEH 段寄存器到
;       from 的栈，再把 to 之前保存的寄存器恢复出来，最后 ret 跳到 to。
;       压栈/弹栈顺序必须与 Coroutine.cpp 中 StackFrame 的布局严格一致！
;       Windows x64 调用约定：rcx = 第 1 个参数(from)，rdx = 第 2 个参数(to)。
;       注意：mov [coroCurrent], rdx 把 to 设为当前协程。
;       Windows x64 ABI 要求 XMM6-XMM15 为非易失寄存器，必须随上下文保存。
; =====================================================================


; Pointer to the current coroutine.  Used by Coroutine__resume() to set the
; 'caller' of the coroutine that is being resumed, and by Coroutine__yield() to
; switch from the current coroutine to the caller.

;.MODEL flat, C
;.STACK 100h

.DATA
EXTERN coroSetCurrent:PROC        ; 通过 C ABI 更新当前线程的协程指针

.CODE
coroSwapContext PROC ; (from, to)
    ; Resume the coroutine passed in as the first argument by saving the state
    ; of the current coroutine, and loading the other corountine's state.
    ; Then, 'return' to the caller of the other coroutine's yield() invocation.
    ;
    ; **** NOTE: If any of the 'push' instructions below change, then
    ; Coroutine.c must also be modified!!!
    ;
    ; 进入时栈与参数寄存器的布局（与 C++ 侧 coroSwapContext(from, to) 的形参顺序一致）：
    ;   rcx  from（当前正在运行的协程，即要保存上下文的一方）
    ;   rdx  to  （要切换过去的目标协程）
    ;   rsp+0  返回地址（call coroSwapContext 压入）
    ; 注：早期上游注释把 rcx/rdx 写反过，以本处与下方 mov [rcx+16]/[rdx+16] 的实际用法为准。
    push rcx                        ; 保存 from/to，setter 调用会占用参数寄存器
    push rdx
    sub rsp, 40                     ; 32 字节 home area + 16 字节对齐
    mov rcx, [rsp+40]               ; setter 参数为 to
    call coroSetCurrent
    add rsp, 40
    pop rdx
    pop rcx
    ; Set the 'current coroutine' equal to to through the TLS-aware C helper

    push rbp                        ; 保存通用寄存器（顺序与 StackFrame 对应）
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    push qword ptr gs:[0]           ; 保存 Windows x64 的 SEH 链/栈基址/栈界限
    push qword ptr gs:[8]
    push qword ptr gs:[16]
    ; Save structured exception handling chain

    sub rsp, 160                    ; 为 XMM6-XMM15 预留 10 个 16 字节槽位
    movdqu xmmword ptr [rsp+0],   xmm6
    movdqu xmmword ptr [rsp+16],  xmm7
    movdqu xmmword ptr [rsp+32],  xmm8
    movdqu xmmword ptr [rsp+48],  xmm9
    movdqu xmmword ptr [rsp+64],  xmm10
    movdqu xmmword ptr [rsp+80],  xmm11
    movdqu xmmword ptr [rsp+96],  xmm12
    movdqu xmmword ptr [rsp+112], xmm13
    movdqu xmmword ptr [rsp+128], xmm14
    movdqu xmmword ptr [rsp+144], xmm15

    mov [rcx+16], rsp ; Save the sp for 'from'   ; 把当前栈顶写回 from->stackPointer_（偏移 16）
    mov rsp, [rdx+16] ; Restore the sp for 'to'   ; 从 to->stackPointer_ 恢复栈顶（切换到 to 的栈）

    movdqu xmm6,  xmmword ptr [rsp+0]
    movdqu xmm7,  xmmword ptr [rsp+16]
    movdqu xmm8,  xmmword ptr [rsp+32]
    movdqu xmm9,  xmmword ptr [rsp+48]
    movdqu xmm10, xmmword ptr [rsp+64]
    movdqu xmm11, xmmword ptr [rsp+80]
    movdqu xmm12, xmmword ptr [rsp+96]
    movdqu xmm13, xmmword ptr [rsp+112]
    movdqu xmm14, xmmword ptr [rsp+128]
    movdqu xmm15, xmmword ptr [rsp+144]
    add rsp, 160

    pop qword ptr gs:[16]           ; 恢复 to 的 SEH 链/栈基址/栈界限
    pop qword ptr gs:[8]
    pop qword ptr gs:[0]
    ; Restore structured exception handling chain

    pop r15                         ; 恢复 to 之前保存的通用寄存器
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    pop rbp
    ret                             ; 返回——首次切换会跳到 coroStart，之后则回到上次 yield 处
coroSwapContext ENDP
END
