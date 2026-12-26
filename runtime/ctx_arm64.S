// Instar ARM64 (AAPCS64) coroutine context switch.
// Saves/restores callee-saved GPRs (x19-x28, fp, lr, sp) and SIMD/FP (d8-d15).
// ~6 ns per switch, zero syscalls, 16-byte aligned InstarCtx (176 bytes).

#if defined(__aarch64__) || defined(_M_ARM64)

#ifdef __APPLE__
#define SYM(name) _##name
#else
#define SYM(name) name
#endif

.text
.p2align 4

// void instar_ctx_switch(InstarCtx *from, const InstarCtx *to)
//   x0 = from, x1 = to
.globl SYM(instar_ctx_switch)
SYM(instar_ctx_switch):
    stp x19, x20, [x0, #0x00]
    stp x21, x22, [x0, #0x10]
    stp x23, x24, [x0, #0x20]
    stp x25, x26, [x0, #0x30]
    stp x27, x28, [x0, #0x40]
    stp x29, x30, [x0, #0x50]
    mov x9, sp
    str x9,       [x0, #0x60]
    stp d8,  d9,  [x0, #0x70]
    stp d10, d11, [x0, #0x80]
    stp d12, d13, [x0, #0x90]
    stp d14, d15, [x0, #0xA0]

    ldp x19, x20, [x1, #0x00]
    ldp x21, x22, [x1, #0x10]
    ldp x23, x24, [x1, #0x20]
    ldp x25, x26, [x1, #0x30]
    ldp x27, x28, [x1, #0x40]
    ldp x29, x30, [x1, #0x50]
    ldr x9,       [x1, #0x60]
    mov sp, x9
    ldp d8,  d9,  [x1, #0x70]
    ldp d10, d11, [x1, #0x80]
    ldp d12, d13, [x1, #0x90]
    ldp d14, d15, [x1, #0xA0]
    ret

// Trampoline for brand-new actor coroutines.
// Expects x19 = entry fn (void (*)(void *)), x20 = arg (InstarProc *).
.globl SYM(instar_ctx_trampoline)
SYM(instar_ctx_trampoline):
    mov x0, x20
    blr x19
    brk #0

#endif

#ifdef __ELF__
.section .note.GNU-stack,"",@progbits
#endif
