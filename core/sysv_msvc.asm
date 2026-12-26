; sysv_msvc.asm — MASM x64 шим Win64 -> SysV (гостевые android x86_64 экспорты)
; Win64: rcx=fn, rdx=a1, r8=a2, r9=a3, [rsp+28h]=a4 -> SysV: rdi, rsi, rdx, rcx
.code

sysv_call0 PROC
    mov  rax, rcx
    xor  edi, edi
    xor  esi, esi
    xor  edx, edx
    jmp  rax
sysv_call0 ENDP

sysv_call0_i32 PROC
    mov  rax, rcx
    xor  edi, edi
    xor  esi, esi
    xor  edx, edx
    jmp  rax
sysv_call0_i32 ENDP

sysv_call1 PROC
    mov  rax, rcx
    mov  rdi, rdx
    xor  esi, esi
    xor  edx, edx
    jmp  rax
sysv_call1 ENDP

sysv_call1_f PROC
    mov  rax, rcx
    mov  rdi, rdx
    xor  esi, esi
    xor  edx, edx
    jmp  rax
sysv_call1_f ENDP

sysv_call2 PROC
    mov  rax, rcx
    mov  rdi, rdx
    mov  rsi, r8
    xor  edx, edx
    jmp  rax
sysv_call2 ENDP

sysv_call2_f PROC
    mov  rax, rcx
    mov  rdi, rdx
    mov  rsi, r8
    xor  edx, edx
    jmp  rax
sysv_call2_f ENDP

sysv_call3 PROC
    mov  rax, rcx
    mov  rdi, rdx
    mov  rsi, r8
    mov  rdx, r9
    xor  ecx, ecx
    jmp  rax
sysv_call3 ENDP

sysv_call4 PROC
    sub  rsp, 28h
    mov  rax, rcx
    mov  rdi, rdx
    mov  rsi, r8
    mov  rdx, r9
    mov  rcx, [rsp+50h]     ; 5-й win-аргумент (a4) со стека входа
    call rax
    add  rsp, 28h
    ret
sysv_call4 ENDP

; Vector3-возврат: {x,y} в xmm0, {z,pad} в xmm1 -> out16
sysv_call1_v3 PROC
    sub  rsp, 28h
    mov  rax, rcx             ; fn
    mov  rdi, rdx             ; this
    xor  esi, esi
    mov  [rsp+20h], r8        ; out -> home slot
    call rax
    movq rdx, xmm0
    movq rcx, xmm1
    mov  r8, [rsp+20h]
    mov  [r8], rdx
    mov  [r8+8], rcx
    add  rsp, 28h
    ret
sysv_call1_v3 ENDP

; ============================================================================
; Детур-заглушки: гостевой код (SysV) -> C++ хэндлер (Win64) -> trampoline.
; Trampoline-слоты заполняет hit_hooks.cpp после MH_CreateHook.
; ============================================================================
EXTERN ghiz_handler:PROC
EXTERN actn_handler:PROC
EXTERN suij_handler:PROC

PUBLIC ghiz_trampoline
PUBLIC actn_trampoline
PUBLIC suij_trampoline

.data
ALIGN 8
ghiz_trampoline DQ 0
actn_trampoline DQ 0
suij_trampoline DQ 0

.code

; ake::ghiz(this=rdi, in HitRequest=rsi) -> ghiz_handler(rcx=this, rdx=hitreq)
PUBLIC ghiz_detour
ghiz_detour PROC FRAME
    sub  rsp, 58h              ; entry rsp%16==8 -> 8+58h=60h ≡ 0
    .allocstack 58h
    .endprolog
    mov  [rsp+28h], rdi
    mov  [rsp+30h], rsi
    mov  rcx, rdi
    mov  rdx, rsi
    call ghiz_handler
    mov  rdi, [rsp+28h]
    mov  rsi, [rsp+30h]
    add  rsp, 58h
    jmp  qword ptr [ghiz_trampoline]
ghiz_detour ENDP

; hyi::actn(this=rdi, victim=sil, DamageData 20B на стеке @ [entry_rsp+8])
;   -> actn_handler(rcx=this, rdx=victim_zx, r8=struct_ptr)
PUBLIC actn_detour
actn_detour PROC FRAME
    sub  rsp, 48h              ; 8+48h=50h ≡ 0
    .allocstack 48h
    .endprolog
    mov  [rsp+28h], rdi
    mov  [rsp+30h], rsi
    mov  rcx, rdi
    movzx edx, sil
    lea  r8, [rsp+50h]         ; 48h+8 = исходный rsp+8 (struct на стеке гостя)
    call actn_handler
    mov  rdi, [rsp+28h]
    mov  rsi, [rsp+30h]
    add  rsp, 48h
    jmp  qword ptr [actn_trampoline]
actn_detour ENDP

; vfp::suij(this=rdi, List*=rsi, start={xmm0.xy,xmm1.z}, finish={xmm2.xy,xmm3.z},
;           WeaponId=dx)
;   -> suij_handler(rcx=this, rdx=list, r8d=weapon, r9=&float[6])
PUBLIC suij_detour
suij_detour PROC FRAME
    sub  rsp, 0A8h             ; 8+A8h=B0h ≡ 0
    .allocstack 0A8h
    .endprolog
    mov  [rsp+20h], rdi
    mov  [rsp+28h], rsi
    mov  [rsp+30h], rdx
    movups [rsp+40h], xmm0
    movups [rsp+50h], xmm1
    movups [rsp+60h], xmm2
    movups [rsp+70h], xmm3
    mov  rax, [rsp+40h]        ; sx,sy
    mov  [rsp+80h], rax
    mov  eax, [rsp+50h]        ; sz
    mov  [rsp+88h], eax
    mov  rax, [rsp+60h]        ; fx,fy
    mov  [rsp+8Ch], rax
    mov  eax, [rsp+70h]        ; fz
    mov  [rsp+94h], eax
    movzx r8d, dx              ; weapon — до перезаписи rdx
    mov  rcx, rdi
    mov  rdx, rsi
    lea  r9, [rsp+80h]
    call suij_handler
    mov  rdi, [rsp+20h]
    mov  rsi, [rsp+28h]
    mov  rdx, [rsp+30h]
    movups xmm0, [rsp+40h]
    movups xmm1, [rsp+50h]
    movups xmm2, [rsp+60h]
    movups xmm3, [rsp+70h]
    add  rsp, 0A8h
    jmp  qword ptr [suij_trampoline]
suij_detour ENDP

END
