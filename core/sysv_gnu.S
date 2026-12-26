# sysv_gnu.S — GNU as версия шима (mingw-w64 gcc / clang).
# Соглашения на входе (Win64): rcx=fn, rdx=a1, r8=a2, r9=a3, [rsp+0x28]=a4
# Целевое (SysV):              rdi=a1, rsi=a2, rdx=a3, rcx=a4
    .text

.globl sysv_call0
sysv_call0:
    mov   %rcx, %rax
    xor   %edi, %edi
    xor   %esi, %esi
    xor   %edx, %edx
    jmp   *%rax

.globl sysv_call1
sysv_call1:
    mov   %rcx, %rax
    mov   %rdx, %rdi
    xor   %esi, %esi
    xor   %edx, %edx
    jmp   *%rax

.globl sysv_call2
sysv_call2:
    mov   %rcx, %rax
    mov   %rdx, %rdi
    mov   %r8,  %rsi
    xor   %edx, %edx
    jmp   *%rax

.globl sysv_call3
sysv_call3:
    mov   %rcx, %rax
    mov   %rdx, %rdi
    mov   %r8,  %rsi
    mov   %r9,  %rdx
    xor   %ecx, %ecx
    jmp   *%rax

.globl sysv_call4
sysv_call4:
    sub   $0x28, %rsp
    mov   %rcx, %rax
    mov   %rdx, %rdi
    mov   %r8,  %rsi
    mov   %r9,  %rdx
    mov   0x50(%rsp), %rcx      # 5-й win-аргумент -> 4-й sysv
    call  *%rax
    add   $0x28, %rsp
    ret

.globl sysv_call0_i32
sysv_call0_i32:
    mov   %rcx, %rax
    xor   %edi, %edi
    xor   %esi, %esi
    xor   %edx, %edx
    jmp   *%rax

# float-возврат: значение остаётся в xmm0, shim его не трогает
.globl sysv_call1_f
sysv_call1_f:
    mov   %rcx, %rax
    mov   %rdx, %rdi
    xor   %esi, %esi
    xor   %edx, %edx
    jmp   *%rax

.globl sysv_call2_f
sysv_call2_f:
    mov   %rcx, %rax
    mov   %rdx, %rdi
    mov   %r8,  %rsi
    xor   %edx, %edx
    jmp   *%rax

# Vector3-возврат: xmm0={x,y}, xmm1={z} -> out[0]=xy, out[1]=z
.globl sysv_call1_v3
sysv_call1_v3:
    sub   $0x28, %rsp
    mov   %rcx, %rax          # fn
    mov   %rdx, %rdi          # this
    xor   %esi, %esi
    mov   %r8, 0x20(%rsp)     # out -> home slot
    call  *%rax
    movq  %xmm0, %rdx
    movq  %xmm1, %rcx
    mov   0x20(%rsp), %r8
    mov   %rdx, 0x00(%r8)
    mov   %rcx, 0x08(%r8)
    add   $0x28, %rsp
    ret

# ============================================================================
# Детур-заглушки: гостевой код (SysV) -> C++ хэндлер (Win64) -> trampoline.
# Trampoline-слоты заполняет hit_hooks.cpp после MH_CreateHook.
# На входе стек = ровно как у оригинальной функции (MinHook-переходник).
# ============================================================================
    .data
    .globl ghiz_trampoline, actn_trampoline, suij_trampoline
    .align 8
ghiz_trampoline:  .quad 0
actn_trampoline:  .quad 0
suij_trampoline:  .quad 0

    .text

# ake::ghiz(this=rdi, in HitRequest=rsi) -> ghiz_handler(rcx=this, rdx=hitreq)
    .globl ghiz_detour
ghiz_detour:
    sub   $0x58, %rsp           # entry rsp%16==8 -> 8+0x58=0x60 ≡ 0
    mov   %rdi, 0x28(%rsp)
    mov   %rsi, 0x30(%rsp)
    mov   %rdi, %rcx
    mov   %rsi, %rdx
    call  ghiz_handler
    mov   0x28(%rsp), %rdi
    mov   0x30(%rsp), %rsi
    add   $0x58, %rsp
    jmp   *ghiz_trampoline(%rip)

# hyi::actn(this=rdi, victim=sil, DamageData 20B на стеке @ [entry_rsp+8])
#   -> actn_handler(rcx=this, rdx=victim_zx, r8=struct_ptr)
    .globl actn_detour
actn_detour:
    sub   $0x48, %rsp           # 8+0x48=0x50 ≡ 0
    mov   %rdi, 0x28(%rsp)
    mov   %rsi, 0x30(%rsp)
    mov   %rdi, %rcx
    movzx %sil, %edx
    lea   0x50(%rsp), %r8       # 0x48+8 = исходный rsp+8 (struct на стеке гостя)
    call  actn_handler
    mov   0x28(%rsp), %rdi
    mov   0x30(%rsp), %rsi
    add   $0x48, %rsp
    jmp   *actn_trampoline(%rip)

# vfp::suij(this=rdi, List*=rsi, start={xmm0.xy,xmm1.z}, finish={xmm2.xy,xmm3.z},
#           WeaponId=dx)
#   -> suij_handler(rcx=this, rdx=list, r8d=weapon, r9=&float[6])
    .globl suij_detour
suij_detour:
    sub   $0xA8, %rsp           # 8+0xA8=0xB0 ≡ 0
    mov   %rdi, 0x20(%rsp)
    mov   %rsi, 0x28(%rsp)
    mov   %rdx, 0x30(%rsp)
    movups %xmm0, 0x40(%rsp)
    movups %xmm1, 0x50(%rsp)
    movups %xmm2, 0x60(%rsp)
    movups %xmm3, 0x70(%rsp)
    # compact: {sx,sy,sz,fx,fy,fz} по 0x80(%rsp)
    mov   0x40(%rsp), %rax      # sx,sy
    mov   %rax, 0x80(%rsp)
    mov   0x50(%rsp), %eax      # sz
    mov   %eax, 0x88(%rsp)
    mov   0x60(%rsp), %rax      # fx,fy
    mov   %rax, 0x8C(%rsp)
    mov   0x70(%rsp), %eax      # fz
    mov   %eax, 0x94(%rsp)
    movzx %dx, %r8d             # weapon — до перезаписи rdx
    mov   %rdi, %rcx
    mov   %rsi, %rdx
    lea   0x80(%rsp), %r9
    call  suij_handler
    mov   0x20(%rsp), %rdi
    mov   0x28(%rsp), %rsi
    mov   0x30(%rsp), %rdx
    movups 0x40(%rsp), %xmm0
    movups 0x50(%rsp), %xmm1
    movups 0x60(%rsp), %xmm2
    movups 0x70(%rsp), %xmm3
    add   $0xA8, %rsp
    jmp   *suij_trampoline(%rip)
