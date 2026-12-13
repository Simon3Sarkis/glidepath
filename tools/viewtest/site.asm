; the two calls as the RE Engine makes them: the same instructions after each, the second 0xA1 bytes after the first
; CopyViews(args*): +0 device +8 dest +10 uav desc +18 uav handle +20 source +28 srv desc +30 srv handle +38 readable pointer pair
.code
CopyViews PROC
  push rsi
  push rdi
  push r14
  sub rsp, 30h
  mov r14, rcx
  lea rsi, [r14+38h]
  mov rcx, [r14]
  mov rdx, [r14+8]
  xor r8d, r8d
  mov r9, [r14+10h]
  mov rax, [r14+18h]
  mov [rsp+20h], rax
  mov rax, [rcx]
first:
  db 0FFh, 90h, 98h, 0, 0, 0
  db 48h, 8Bh, 06h, 4Ch, 8Bh, 0C7h, 33h, 0D2h, 8Bh, 88h, 0, 0, 0, 0
  mov rcx, [r14]
  mov rdx, [r14+20h]
  mov r8, [r14+28h]
  mov r9, [r14+30h]
  mov rax, [rcx]
  db 0A1h - ($ - first) dup (90h)
  db 0FFh, 90h, 90h, 0, 0, 0
  db 48h, 8Bh, 06h, 44h, 8Bh, 80h, 0, 0, 0, 0, 48h, 8Bh, 46h, 10h
  add rsp, 30h
  pop r14
  pop rdi
  pop rsi
  ret
CopyViews ENDP
END
