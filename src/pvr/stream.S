#ifdef __sh__
! The loops of stream.c. They take floats in the registers that this calling
! convention has for them.
#if !defined(__SH4_SINGLE_ONLY__) || !defined(__LITTLE_ENDIAN__)
#error "Build Shine and all that calls it with -ml -m4-single-only"
#endif

    .set      CORNER, 12          ! sizeof(ShineStreamCorner)

! void *shine_stream_send(runs, sq, shades)
!
! STEP loads corner n and transforms it. While n's results come, it works on the
! two corners before n:
!
!     p, just before n     Its 1/z is worked out, and R11 is ORed into its
!                          control word. Its UVs and shade are written. Its y
!                          and 1/z are written right after STEP.
!     the one before p     Its x and control word are written, and it is sent.
!                          It had the registers that n now loads.
!
! started is how many corners came before n, up to 2. It is below 2 only for a
! list's first two.
!
! R4 is the corner to load, R8 is the last corner of the same run, and R12 is the
! next run. STEP sets T if n is the last, and leaves the address 32 bytes past n
! in R2. What follows STEP prefetches there, unless the run is over. R6 is in the
! packet being written. The pairs go in from the top down, and then R6 moves up
! to the next packet's UVs. R10 is shade 0. R11 is the control word of a corner
! that doesn't end its strip.
!
! A corner is transformed as (1, x, y, z). Row 0 of XMTRX is set to (1, 0, 0, 0),
! so the 1 is still there when the next corner loads into the same registers.
!
! FMOV moves pairs here (FPSCR.SZ is 1). FTRV keeps the multiplier busy for four
! cycles, so other work comes between it and the next FMUL.
    .macro    STEP started, n, n1, n2, n3, n_uv, n_shade, n_control, p, p1, p2, p3, p_uv, p_shade, p_control
    cmp/eq    r4, r8
    mov.l     @r4+, \n_uv
    mov.w     @r4+, r1
    .if       \started > 0
    or        r11, \p_control
    .endif
    mov.w     @r4+, r2
    .if       \started == 2
    fmul      fr\n3, fr\n1
    .else
    fldi1     fr\n
    .endif
    mov.w     @r4+, r0
    .if       \started > 0
    fmul      fr\p3, fr\p3
    .endif
    lds       r2, fpul
    mov       r4, r2              ! R4 is 10 bytes into n
    .if       \started == 2
    fmov      dr\n, @-r6
    mov.l     \n_control, @r6
    .endif
    float     fpul, fr\n2
    .if       \started == 2
    pref      @r6
    .endif
    .if       \started > 0
    fsrra     fr\p3
    add       #48, r6
    .endif
    lds       r0, fpul
    add       #32 - 10, r2
    mov.w     @r4+, r0
    float     fpul, fr\n3
    lds       r1, fpul
    float     fpul, fr\n1
    .if       \started > 0
    mov.l     \p_shade, @(8, r6)
    .endif
    mov       r0, \n_control
    mov.l     @(r0, r10), \n_shade
    .if       \started > 0
    fmul      fr\p3, fr\p2
    mov.l     \p_uv, @r6
    .endif
    ftrv      xmtrx, fv\n
    .endm

    .macro    STEP_A started
    STEP      \started, 0, 1, 2, 3, r3, r5, r7, 4, 5, 6, 7, r9, r13, r14
    .endm
    .macro    STEP_B started
    STEP      \started, 4, 5, 6, 7, r9, r13, r14, 0, 1, 2, 3, r3, r5, r7
    .endm

! Corner n was the last of its run. If the next run has corners, go on in the
! loop at back. If it is a header or the list's end, finish p and n first.
    .macro    NEXT_RUN back, n, n1, n2, n3, n_uv, n_shade, n_control, p, p1, p3, p_control
    mov.l     @r12+, r4
    mov.l     @r12+, r8
    tst       r8, r8
    bf/s      \back
    add       #-CORNER, r8
    fmul      fr\p3, fr\p1
    or        r11, \n_control
    fmul      fr\n3, fr\n3
    fmov      dr\p, @-r6
    mov.l     \p_control, @r6
    fsrra     fr\n3
    pref      @r6
    add       #48, r6
    mov.l     \n_uv, @r6
    fmul      fr\n3, fr\n2
    mov.l     \n_shade, @(8, r6)
    fmul      fr\n3, fr\n1
    fmov      dr\n2, @-r6
    fmov      dr\n, @-r6
    mov.l     \n_control, @r6
    pref      @r6
    bra       .Lno_corners
    add       #32, r6
    .endm

    .section  .text.shine_stream_send, "ax", %progbits
    .globl    _shine_stream_send
    .type     _shine_stream_send, @function
    .align    5
_shine_stream_send:
    mov.l     r8, @-r15
    mov.l     r9, @-r15
    mov.l     r10, @-r15
    mov.l     r11, @-r15
    mov.l     r12, @-r15
    mov.l     r13, @-r15
    mov.l     r14, @-r15
    mov       r4, r12
    mov       r6, r10
    mov       r5, r6
    mov       #-32, r11
    shll8     r11
    shll16    r11
    frchg
    fldi1     fr0
    fldi0     fr4
    fldi0     fr8
    fldi0     fr12
    frchg
    fschg
    mov.l     @r12+, r4

    ! R4 is a run's first word, already loaded, and R12 points to its second. R6
    ! points to the next packet.
.Lnext:
    mov.l     @r12+, r8
    tst       r8, r8
    bf/s      .Lstart
    add       #-CORNER, r8
.Lno_corners:
    tst       r4, r4
    bf/s      .Lheader
    add       #32, r6

    fschg
    mov       r6, r0
    mov.l     @r15+, r14
    mov.l     @r15+, r13
    mov.l     @r15+, r12
    mov.l     @r15+, r11
    mov.l     @r15+, r10
    mov.l     @r15+, r9
    mov.l     @r15+, r8
    rts
    add       #-32, r0

.Lheader:
    fmov      @r4+, dr0
    fmov      @r4+, dr2
    fmov      @r4+, dr4
    fmov      @r4+, dr6
    mov.l     @r12+, r4
    fmov      dr6, @-r6
    fmov      dr4, @-r6
    fmov      dr2, @-r6
    fmov      dr0, @-r6
    pref      @r6
    bra       .Lnext
    add       #32, r6

.Lstart:
    STEP_A    0
    pref      @r2
    add       #-32, r6
    STEP_B    1
    bt/s      .Lrun_ends_b
    fmov      dr2, @-r6
    pref      @r2
.Lloop:
    STEP_A    2
    bt/s      .Lrun_ends_a
    fmov      dr6, @-r6
    pref      @r2
.Lloop_b:
    STEP_B    2
    bt/s      .Lrun_ends_b
    fmov      dr2, @-r6
    bra       .Lloop
    pref      @r2
.Lrun_ends_b:
    NEXT_RUN  .Lloop, 4, 5, 6, 7, r9, r13, r14, 0, 1, 3, r7
.Lrun_ends_a:
    NEXT_RUN  .Lloop_b, 0, 1, 2, 3, r3, r5, r7, 4, 5, 7, r14
    .size     _shine_stream_send, . - _shine_stream_send

! ShineStreamRun *shine_stream_clusters(planes, clusters, corners, runs,
!                                       eye_x, eye_y, eye_z, eye_w,
!                                       above)
!
! FV4 is the eye, and a cluster shows if its plane's product with FV4 is above
! FR12. Planes load into FV0 and FV8 by turns, so that the next one loads while
! this one's product comes. R6 is the first corner of the cluster under test,
! and R1 is that cluster's size in bytes. R0 is how many corners the next
! cluster has. A label ends in the vector that holds the plane under test, 0 or
! 8. FMOV moves pairs here too.

! Move R6 and R1 on to the next cluster.
    .macro    ADVANCE
    add       r1, r6
    mov       r0, r1
    shll      r1
    add       r0, r1
    shll2     r1                  ! CORNER * r0
    .endm

! Test the cluster whose product is in c, and set T if it shows. For the last
! cluster, go to last. For any other, load the next plane into n and branch to
! target by T.
    .macro    TEST last, c, n, n2, branch, target
    dt        r5
    bt/s      \last
    fcmp/gt   fr12, fr\c
    mov.l     @(12, r4), r0
    fmov      @r4+, dr\n
    fmov      @r4+, dr\n2
    extu.b    r0, r0
    \branch   \target
    fipr      fv4, fv\n
    .endm

    .section  .text.shine_stream_clusters, "ax", %progbits
    .globl    _shine_stream_clusters
    .type     _shine_stream_clusters, @function
    .align    5
_shine_stream_clusters:
    fmov.s    fr12, @-r15
    fmov      fr8, fr12
    fschg
    mov.l     @(12, r4), r0
    fmov      @r4+, dr0
    fmov      @r4+, dr2
    extu.b    r0, r0
    fipr      fv4, fv0
    bra       .Lhidden_0
    mov       #0, r1

    ! No run is open. Write each cluster's first corner to the list all the same.
    ! If the cluster shows, that opens a run. If not, the next one's goes over it.
.Lhidden_0:
    ADVANCE
    mov.l     r6, @r7
    TEST      .Llast_hidden, 3, 8, 10, bt/s, .Lshown_8
.Lhidden_8:
    ADVANCE
    mov.l     r6, @r7
    TEST      .Llast_hidden, 11, 0, 2, bf/s, .Lhidden_0

    ! A run is open.
.Lshown_0:
    ADVANCE
    TEST      .Llast_shown, 3, 8, 10, bf/s, .Lclose_8
.Lshown_8:
    ADVANCE
    TEST      .Llast_shown, 11, 0, 2, bt/s, .Lshown_0

    mov.l     r6, @(4, r7)
    bra       .Lhidden_0
    add       #8, r7
.Lclose_8:
    mov.l     r6, @(4, r7)
    bra       .Lhidden_8
    add       #8, r7

.Llast_hidden:
    bf        .Lclosed
.Llast_shown:
    bf        .Lclose
    add       r1, r6
.Lclose:
    mov.l     r6, @(4, r7)
    add       #8, r7
.Lclosed:
    fschg
    mov       r7, r0
    rts
    fmov.s    @r15+, fr12
    .size     _shine_stream_clusters, . - _shine_stream_clusters

! void shine_stream_light_doubled(normals, shades, count, x, y, z, zero, ambient)
!
! While a normal's product comes in FR3, the shade of the one before it is
! finished in FR9. FR8 is the ambient. FV4 is (x, y, z, zero), and the zero
! keeps what is left in FR3 out of the next product.

! Take the part of a normal that is at the top of R0, and move the next one up.
! The parts below it are converted too, and add less than 1 step of 512.
    .macro    PART n
    lds       r0, fpul
    shll8     r0
    float     fpul, fr\n
    shll2     r0
    .endm

    .section  .text.shine_stream_light_doubled, "ax", %progbits
    .globl    _shine_stream_light_doubled
    .type     _shine_stream_light_doubled, @function
    .align    5
_shine_stream_light_doubled:
    mov.l     @r4+, r0
    dt        r6
    fldi0     fr3                 ! any finite number
    add       #-4, r5
    PART      0
    PART      1
    lds       r0, fpul
    float     fpul, fr2
    bt/s      .Llast
    fipr      fv4, fv0
    mov.l     @r4+, r0
    dt        r6
    PART      0
    PART      1
    lds       r0, fpul
    fmov      fr3, fr9
    float     fpul, fr2
    fabs      fr9
    fadd      fr3, fr9
    bt/s      .Llast_two
    fipr      fv4, fv0
.Llight:
    mov.l     @r4+, r0
    fadd      fr8, fr9
    PART      0
    PART      1
    lds       r0, fpul
    add       #4, r5
    float     fpul, fr2
    fmov.s    fr9, @r5
    dt        r6
    fmov      fr3, fr9
    fabs      fr9
    fadd      fr3, fr9
    bf/s      .Llight
    fipr      fv4, fv0
.Llast_two:
    fadd      fr8, fr9
    add       #4, r5
    fmov.s    fr9, @r5
.Llast:
    fmov      fr3, fr9
    fabs      fr9
    fadd      fr3, fr9
    add       #4, r5
    fadd      fr8, fr9
    rts
    fmov.s    fr9, @r5
    .size     _shine_stream_light_doubled, . - _shine_stream_light_doubled
#endif
