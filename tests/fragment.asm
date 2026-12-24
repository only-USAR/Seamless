; void runFragment(CpuState* state, const void* code)
;
; Loads all general purpose registers, YMM registers and the flags from *state,
; jumps to `code` and stores everything back when the code jumps to fragmentExit.
; Not reentrant, which is fine for a test program.

.data
hostStack   dq 0
statePtr    dq 0
codePtr     dq 0
savedRax    dq 0

.code

FLAGS_OFS   equ 128
YMM_OFS     equ 160

runFragment proc
    push rbx
    push rbp
    push rsi
    push rdi
    push r12
    push r13
    push r14
    push r15
    sub  rsp, 168
    vmovups xmmword ptr [rsp],      xmm6
    vmovups xmmword ptr [rsp+16],   xmm7
    vmovups xmmword ptr [rsp+32],   xmm8
    vmovups xmmword ptr [rsp+48],   xmm9
    vmovups xmmword ptr [rsp+64],   xmm10
    vmovups xmmword ptr [rsp+80],   xmm11
    vmovups xmmword ptr [rsp+96],   xmm12
    vmovups xmmword ptr [rsp+112],  xmm13
    vmovups xmmword ptr [rsp+128],  xmm14
    vmovups xmmword ptr [rsp+144],  xmm15
    mov  hostStack, rsp
    mov  statePtr, rcx
    mov  codePtr, rdx

    vmovups ymm0,  ymmword ptr [rcx+YMM_OFS]
    vmovups ymm1,  ymmword ptr [rcx+YMM_OFS+32]
    vmovups ymm2,  ymmword ptr [rcx+YMM_OFS+64]
    vmovups ymm3,  ymmword ptr [rcx+YMM_OFS+96]
    vmovups ymm4,  ymmword ptr [rcx+YMM_OFS+128]
    vmovups ymm5,  ymmword ptr [rcx+YMM_OFS+160]
    vmovups ymm6,  ymmword ptr [rcx+YMM_OFS+192]
    vmovups ymm7,  ymmword ptr [rcx+YMM_OFS+224]
    vmovups ymm8,  ymmword ptr [rcx+YMM_OFS+256]
    vmovups ymm9,  ymmword ptr [rcx+YMM_OFS+288]
    vmovups ymm10, ymmword ptr [rcx+YMM_OFS+320]
    vmovups ymm11, ymmword ptr [rcx+YMM_OFS+352]
    vmovups ymm12, ymmword ptr [rcx+YMM_OFS+384]
    vmovups ymm13, ymmword ptr [rcx+YMM_OFS+416]
    vmovups ymm14, ymmword ptr [rcx+YMM_OFS+448]
    vmovups ymm15, ymmword ptr [rcx+YMM_OFS+480]
    push qword ptr [rcx+FLAGS_OFS]
    popfq

    mov  rax, [rcx]
    mov  rdx, [rcx+2*8]
    mov  rbx, [rcx+3*8]
    mov  rsp, [rcx+4*8]
    mov  rbp, [rcx+5*8]
    mov  rsi, [rcx+6*8]
    mov  rdi, [rcx+7*8]
    mov  r8,  [rcx+8*8]
    mov  r9,  [rcx+9*8]
    mov  r10, [rcx+10*8]
    mov  r11, [rcx+11*8]
    mov  r12, [rcx+12*8]
    mov  r13, [rcx+13*8]
    mov  r14, [rcx+14*8]
    mov  r15, [rcx+15*8]
    mov  rcx, [rcx+8]
    jmp  codePtr
runFragment endp

fragmentExit proc
    mov  savedRax, rax
    mov  rax, statePtr
    mov  [rax+8],    rcx
    mov  [rax+2*8],  rdx
    mov  [rax+3*8],  rbx
    mov  [rax+4*8],  rsp
    mov  [rax+5*8],  rbp
    mov  [rax+6*8],  rsi
    mov  [rax+7*8],  rdi
    mov  [rax+8*8],  r8
    mov  [rax+9*8],  r9
    mov  [rax+10*8], r10
    mov  [rax+11*8], r11
    mov  [rax+12*8], r12
    mov  [rax+13*8], r13
    mov  [rax+14*8], r14
    mov  [rax+15*8], r15
    mov  rsp, hostStack
    pushfq
    pop  qword ptr [rax+FLAGS_OFS]
    cld
    mov  rcx, savedRax
    mov  [rax], rcx
    vmovups ymmword ptr [rax+YMM_OFS],     ymm0
    vmovups ymmword ptr [rax+YMM_OFS+32],  ymm1
    vmovups ymmword ptr [rax+YMM_OFS+64],  ymm2
    vmovups ymmword ptr [rax+YMM_OFS+96],  ymm3
    vmovups ymmword ptr [rax+YMM_OFS+128], ymm4
    vmovups ymmword ptr [rax+YMM_OFS+160], ymm5
    vmovups ymmword ptr [rax+YMM_OFS+192], ymm6
    vmovups ymmword ptr [rax+YMM_OFS+224], ymm7
    vmovups ymmword ptr [rax+YMM_OFS+256], ymm8
    vmovups ymmword ptr [rax+YMM_OFS+288], ymm9
    vmovups ymmword ptr [rax+YMM_OFS+320], ymm10
    vmovups ymmword ptr [rax+YMM_OFS+352], ymm11
    vmovups ymmword ptr [rax+YMM_OFS+384], ymm12
    vmovups ymmword ptr [rax+YMM_OFS+416], ymm13
    vmovups ymmword ptr [rax+YMM_OFS+448], ymm14
    vmovups ymmword ptr [rax+YMM_OFS+480], ymm15
    vzeroupper
    vmovups xmm6,  xmmword ptr [rsp]
    vmovups xmm7,  xmmword ptr [rsp+16]
    vmovups xmm8,  xmmword ptr [rsp+32]
    vmovups xmm9,  xmmword ptr [rsp+48]
    vmovups xmm10, xmmword ptr [rsp+64]
    vmovups xmm11, xmmword ptr [rsp+80]
    vmovups xmm12, xmmword ptr [rsp+96]
    vmovups xmm13, xmmword ptr [rsp+112]
    vmovups xmm14, xmmword ptr [rsp+128]
    vmovups xmm15, xmmword ptr [rsp+144]
    add  rsp, 168
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rdi
    pop  rsi
    pop  rbp
    pop  rbx
    ret
fragmentExit endp

end
