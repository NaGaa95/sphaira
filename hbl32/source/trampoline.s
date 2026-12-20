@ hbl32 -- the A32 counterparts of nx-hbloader's trampoline.s (see LICENSE.md).
@ Addresses are pc-relative words, resolved at link time (no relocations).
    .arm
    .syntax unified
    .fpu neon-fp-armv8

@ void nroEntrypointTrampoline(const ConfigEntry* entries, u32 handle, uintptr_t entrypoint)
@ r0 = entries, r1 = 0xFFFFFFFF: the homebrew ABI's NRO entry. Never returns:
@ when the NRO does, its result is saved and loadNro starts the next one.
    .section .text.nroEntrypointTrampoline, "ax", %progbits
    .align 2
    .global nroEntrypointTrampoline
    .type   nroEntrypointTrampoline, %function
nroEntrypointTrampoline:
    @ Reset the stack pointer (__stack_top: libnx's crt0 stores the initial sp there).
    ldr  r12, .Lstack_top0
.Lpc0:
    add  r12, pc, r12
    ldr  sp, [r12]

    @ Call the NRO.
    blx  r2

    @ Save its result.
    ldr  r1, .Llast_ret
.Lpc1:
    add  r1, pc, r1
    str  r0, [r1]

    @ Reset the stack pointer and load the next NRO.
    ldr  r12, .Lstack_top2
.Lpc2:
    add  r12, pc, r12
    ldr  sp, [r12]
    b    loadNro

    .align 2
.Lstack_top0: .word __stack_top - (.Lpc0 + 8)
.Llast_ret:   .word g_lastRet   - (.Lpc1 + 8)
.Lstack_top2: .word __stack_top - (.Lpc2 + 8)
    .size nroEntrypointTrampoline, . - nroEntrypointTrampoline

@ User exceptions reach the process entry (crt0) with r0 = type, r1 = context:
@ hand them to the loaded NRO's entry, whose crt0 dispatches them; with no NRO
@ loaded, give them back to the kernel. r0/r1 and r3-r12 (AArch32 Horizon does
@ not save r8-r12 in the exception context) are passed through untouched; r2 is
@ already clobbered by crt0's exception check and saved in the context.
    .section .text.__libnx_exception_entry, "ax", %progbits
    .align 2
    .global __libnx_exception_entry
    .type   __libnx_exception_entry, %function
__libnx_exception_entry:
    ldr  r2, .Lnro_addr
.Lpc3:
    add  r2, pc, r2
    ldr  r2, [r2]
    cmp  r2, #0
    bxne r2
    movw r0, #0xf801    @ KERNELRESULT(UnhandledUserInterrupt)
    svc  0x28           @ svcReturnFromException

    .align 2
.Lnro_addr: .word g_nroAddr - (.Lpc3 + 8)
    .size __libnx_exception_entry, . - __libnx_exception_entry
