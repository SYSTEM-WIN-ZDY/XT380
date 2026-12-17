// SPDX-License-Identifier: Apache-2.0
// First-party Linux ABI probe: interrupt a child that makes no system calls.
.section .text
.global _start
_start:
    movl $22, %eax                 // pipe
    leaq descriptors(%rip), %rdi
    syscall
    testq %rax, %rax
    jne failure
    movl $57, %eax                 // fork
    syscall
    testq %rax, %rax
    js failure
    jz child
    movq %rax, %r12
    movl $3, %eax
    movl descriptors+4(%rip), %edi
    syscall
    movl $0, %eax
    movl descriptors(%rip), %edi
    leaq received(%rip), %rsi
    movl $1, %edx
    syscall
    cmpq $1, %rax
    jne failure
    movl $35, %eax                 // Give the child time to enter its quiet loop.
    leaq delay(%rip), %rdi
    xorl %esi, %esi
    syscall
    movl $62, %eax
    movq %r12, %rdi
    movl $10, %esi                 // SIGUSR1
    syscall
    testq %rax, %rax
    jne failure
    movl $61, %eax                 // wait4
    movq %r12, %rdi
    leaq status(%rip), %rsi
    xorl %edx, %edx
    xorl %r10d, %r10d
    syscall
    cmpq %r12, %rax
    jne failure
    cmpl $0, status(%rip)
    jne failure
    movl $1, %eax
    movl $1, %edi
    leaq success_text(%rip), %rsi
    movl $success_size, %edx
    syscall
    xorl %edi, %edi
    jmp exit_process

child:
    movl $3, %eax
    movl descriptors(%rip), %edi
    syscall
    movl $13, %eax
    movl $10, %edi
    leaq action(%rip), %rsi
    xorl %edx, %edx
    movl $8, %r10d
    syscall
    testq %rax, %rax
    jne failure
    fninit
    fld1
    fldpi
    fldln2
    ldmxcsr rounding(%rip)
    pxor %xmm0, %xmm0
    pcmpeqb %xmm15, %xmm15
    fxsave64 before(%rip)
    movl $1, %eax
    movl descriptors+4(%rip), %edi
    leaq ready(%rip), %rsi
    movl $1, %edx
    syscall
    cmpq $1, %rax
    jne failure
    movl $3, %eax
    movl descriptors+4(%rip), %edi
    syscall
    movabsq $0x123456789abcdef0, %rcx
    movabsq $0x76543210fedcba98, %r11
    movabsq $0x246813579abcdef0, %r12
    movabsq $0x1122334455667788, %rax
quiet_loop:
    cmpb $0, received(%rip)
    je quiet_loop                 // No syscall, fault or voluntary yield here.
    movabsq $0x1122334455667788, %rdx
    cmpq %rdx, %rax
    jne failure
    movabsq $0x123456789abcdef0, %rdx
    cmpq %rdx, %rcx
    jne failure
    movabsq $0x76543210fedcba98, %rdx
    cmpq %rdx, %r11
    jne failure
    movabsq $0x246813579abcdef0, %rdx
    cmpq %rdx, %r12
    jne failure
    fxsave64 after(%rip)
    leaq before(%rip), %rsi
    leaq after(%rip), %rdi
    movl $416, %ecx                // Defined FXSAVE prefix, including XMM0-15.
    repe cmpsb
    jne failure
    xorl %edi, %edi
    jmp exit_process

signal_handler:
    movb $1, received(%rip)
    fninit
    pxor %xmm15, %xmm15
    pcmpeqb %xmm0, %xmm0
    ldmxcsr default_rounding(%rip)
    movl $1, %ecx
    movl $2, %r11d
    movl $3, %r12d
    movl $4, %eax
    ret
signal_restorer:
    movl $15, %eax
    syscall
    ud2
failure:
    movl $1, %edi
exit_process:
    movl $60, %eax
    syscall
    ud2

.section .rodata
.balign 8
action:
    .quad signal_handler
    .quad 0x04000004               // SA_RESTORER | SA_SIGINFO
    .quad signal_restorer
    .quad 0
delay:
    .quad 0, 50000000
rounding:
    .long 0x3f80
default_rounding:
    .long 0x1f80
ready:
    .byte 1
success_text:
    .ascii "PASS: asynchronous signal preserves GPR x87 MXCSR XMM0-15\n"
.set success_size, . - success_text
.section .bss
.balign 16
before:
    .zero 512
after:
    .zero 512
descriptors:
    .zero 8
status:
    .zero 4
received:
    .zero 1
.section .note.GNU-stack,"",@progbits
