; Enters The Medium's material pipeline function in the middle (its check for a pipeline that can stand in, and its
; request) and leaves it right after. rcx = In*: +0 entry, +8 view (kept at [rsp+38h]), +10h request (78h bytes, at rbp-30h),
; +18h the three default hit groups {pointers, at rbp+208h}, +20h command list, +28h out: the pipeline
PUBLIC RunSite4, SiteExit4
.data
savedRsp dq 0
inPtr dq 0
.code
RunSite4 PROC
    push rbx
    push rbp
    push rsi
    push rdi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 608h
    mov savedRsp, rsp
    mov inPtr, rcx
    lea rbp, [rsp+200h]
    mov rdx, rcx
    mov rsi, [rdx+10h]
    lea rdi, [rbp-30h]
    mov ecx, 78h
    rep movsb
    mov rax, [rdx+18h]
    mov r8, [rax]
    mov [rbp+208h], r8
    mov r8, [rax+8]
    mov [rbp+210h], r8
    mov r8, [rax+10h]
    mov [rbp+218h], r8
    mov r8, [rdx+8]
    mov [rsp+38h], r8
    mov r8, [rdx+20h]
    mov [rbp-78h], r8
    mov qword ptr [rsp+40h], 0
    mov r12, [rbp-18h]
    xor ebx, ebx
    jmp qword ptr [rdx]
RunSite4 ENDP
SiteExit4 PROC
    mov rdx, inPtr
    mov rax, [rsp+40h]
    mov [rdx+28h], rax
    mov rsp, savedRsp
    add rsp, 608h
    pop r15
    pop r14
    pop r13
    pop r12
    pop rdi
    pop rsi
    pop rbp
    pop rbx
    ret
SiteExit4 ENDP
END
