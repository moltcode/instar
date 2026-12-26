// Instar x86_64 (System V ABI) coroutine context switch.
// Saves/restores rbx, rbp, r12-r15, rsp, rip (64 bytes).

#if defined(__x86_64__) && !defined(_WIN32)

#ifdef __APPLE__
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

.text
.p2align 4

// void instar_ctx_switch(InstarCtx *from, const InstarCtx *to)
//   rdi = from, rsi = to
.globl SYM(instar_ctx_switch)
SYM(instar_ctx_switch):
    movq %rbx, 0x00(%rdi)
    movq %rbp, 0x08(%rdi)
    movq %r12, 0x10(%rdi)
    movq %r13, 0x18(%rdi)
    movq %r14, 0x20(%rdi)
    movq %r15, 0x28(%rdi)
    leaq 8(%rsp), %rax
    movq %rax, 0x30(%rdi)
    movq (%rsp), %rax
    movq %rax, 0x38(%rdi)

    movq 0x00(%rsi), %rbx
    movq 0x08(%rsi), %rbp
    movq 0x10(%rsi), %r12
    movq 0x18(%rsi), %r13
    movq 0x20(%rsi), %r14
    movq 0x28(%rsi), %r15
    movq 0x30(%rsi), %rsp
    jmp *0x38(%rsi)

// Trampoline for brand-new actor coroutines.
// Expects r12 = entry fn (void (*)(void *)), r13 = arg (InstarProc *).
.globl SYM(instar_ctx_trampoline)
SYM(instar_ctx_trampoline):
    movq %r13, %rdi
    call *%r12
    ud2

#endif

#ifdef __ELF__
.section .note.GNU-stack,"",@progbits
#endif
