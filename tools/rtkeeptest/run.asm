; Enters the game's material pipeline function in the middle (its check for a pipeline that can stand in, and its
; request) and leaves it right after. rcx = In*: +0 entry, +8 view info (rdi), +10h request (90h bytes), +18h default hit
; groups {2 pointers}, +20h default miss shader, +28h out: the pipeline (r13), +30h out: request as the function left it (30h)
PUBLIC RunSite, SiteExit
.data
savedRsp dq 0
inPtr dq 0
.code
RunSite PROC
    push rbx
    push rbp
    push rsi
    push rdi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 408h
    mov savedRsp, rsp
    mov inPtr, rcx
    lea rbp, [rsp+100h]
    mov rdx, rcx
    mov rsi, [rdx+10h]
    lea rdi, [rbp+40h]
    mov ecx, 90h
    rep movsb
    mov rax, [rdx+18h]
    mov r8, [rax]
    mov [rbp-40h], r8
    mov r8, [rax+8]
    mov [rbp-38h], r8
    mov r8, [rdx+20h]
    mov [rsp+40h], r8
    mov byte ptr [rbp+258h], 0
    xor r13d, r13d
    xor r14d, r14d
    mov rdi, [rdx+8]
    jmp qword ptr [rdx]
RunSite ENDP
SiteExit PROC
    mov rdx, inPtr
    mov [rdx+28h], r13
    movups xmm0, [rbp+40h]
    movups [rdx+30h], xmm0
    movups xmm0, [rbp+50h]
    movups [rdx+40h], xmm0
    movups xmm0, [rbp+60h]
    movups [rdx+50h], xmm0
    mov rsp, savedRsp
    add rsp, 408h
    pop r15
    pop r14
    pop r13
    pop r12
    pop rdi
    pop rsi
    pop rbp
    pop rbx
    ret
SiteExit ENDP
END
