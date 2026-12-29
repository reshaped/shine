// The loader enters in P1. Poll Holly with interrupts masked.
.section .text.start,"ax"
.global _start
_start:
    mov.l   .Lsr,r0
    ldc     r0,sr
    mov.l   .Lstack,r15
    mov.l   .Lfpscr,r0
    lds     r0,fpscr
    mov.l   .Lbss,r1
    mov.l   .Lend,r2
    mov     #0,r0
.Lclear:
    cmp/hs  r2,r1
    bt      .Lready
    mov.l   r0,@r1
    bra     .Lclear
    add     #4,r1
.Lready:
    mov.l   .Lmain,r0
    jsr     @r0
    nop
.Lstop:
    bra     .Lstop
    nop
.align 2
.Lsr:    .long 0x400000f0
.Lstack: .long 0x8cffffe0
.Lfpscr: .long 0x00040000
.Lbss:   .long __bss_start
.Lend:   .long __bss_end
.Lmain:  .long _main
