// First-party Linux ABI probe. No libc, runtime, or third-party code is linked.
.section .text
.global _start
_start:
    movl $13, %eax                 // rt_sigaction(SIGSEGV, action, NULL, 8)
    movl $11, %edi
    leaq action(%rip), %rsi
    xorl %edx, %edx
    movl $8, %r10d
    syscall
    testq %rax, %rax
    jne failure

    movabsq $0x123456789abcdef0, %rcx
    movabsq $0x76543210fedcba98, %r11
    movabsq $0x246813579abcdef0, %r12
    pxor %xmm0, %xmm0
    pcmpeqb %xmm15, %xmm15
    xorl %eax, %eax                // ZF=1 and CF=0 must survive the handler.
fault_instruction:
    movq (%rax), %rax              // Three-byte implicit null fault.
resume_instruction:
    pushfq
    popq %r10
    testq %rax, %rax
    jne failure
    movabsq $0x123456789abcdef0, %rax
    cmpq %rax, %rcx
    jne failure
    movabsq $0x76543210fedcba98, %rax
    cmpq %rax, %r11
    jne failure
    movabsq $0x246813579abcdef0, %rax
    cmpq %rax, %r12
    jne failure
    andl $0x41, %r10d
    cmpl $0x40, %r10d
    jne failure
    pmovmskb %xmm15, %eax
    cmpl $0xffff, %eax
    jne failure
    movq %xmm0, %rax
    testq %rax, %rax
    jne failure
    movl $1, %eax
    movl $1, %edi
    leaq success_text(%rip), %rsi
    movl $success_size, %edx
    syscall
    xorl %edi, %edi
    jmp exit_process
failure:
    movl $1, %eax
    movl $1, %edi
    leaq failure_text(%rip), %rsi
    movl $failure_size, %edx
    syscall
    movl $1, %edi
exit_process:
    movl $60, %eax
    syscall
    ud2

signal_handler:
    // ucontext's mcontext starts at 40; RIP is the 17th greg (offset 128).
    leaq resume_instruction(%rip), %rax
    movq %rax, 168(%rdx)
    pxor %xmm15, %xmm15            // The kernel must restore the interrupted FPU image.
    movl $1, %ecx
    movl $2, %r11d
    ret
signal_restorer:
    movl $15, %eax                 // rt_sigreturn must restore arbitrary RCX/R11.
    syscall
    ud2

.section .rodata
.balign 8
action:
    .quad signal_handler
    .quad 0x04000004               // SA_RESTORER | SA_SIGINFO
    .quad signal_restorer
    .quad 0
success_text:
    .ascii "PASS: Linux signal restores RCX R11 R12 RAX flags XMM0 XMM15\n"
.set success_size, . - success_text
failure_text:
    .ascii "FAIL: Linux signal register roundtrip\n"
.set failure_size, . - failure_text
.section .note.GNU-stack,"",@progbits
