#ifdef __sh__
#if !defined(__SH4_SINGLE_ONLY__) || !defined(__LITTLE_ENDIAN__)
#error "Build Shine and all that calls it with -ml -m4-single-only"
#endif

    .set      CORNER, 12          ! sizeof(ShineStreamCorner)

! void *shine_stream_send(runs, sq, shades)
!
! In the main loop, the registers for corner n still hold the corner
! two places back. STEP finishes that packet with x and the control
! word before transforming n in the same registers.
!
! For p, the corner just before n, STEP computes 1 / z and stores the
! UVs and shade. The branch delay slot after STEP stores y and 1 / z.
!
! pending counts earlier corners still to send. It is zero at the start
! of the list and after a header. Between consecutive corner runs,
! two packets remain unfinished.
!
! R4 points to n, R8 to the last corner of this run and R12 to the next
! run. STEP sets T if n is last. Otherwise the loop prefetches at R2,
! 32 bytes from the start of n.
!
! R10 points to shade zero. The sign-extended shade offset indexes that
! table and supplies bit 28 of the control word after the OR with R11.
! A negative offset ends the strip.
!
! FMOV moves pairs with FPSCR.SZ set. Each pair store backs R6 up by
! eight bytes. The next UVs lie 48 bytes from the packet start.
! Row 0 of XMTRX is (1, 0, 0, 0) so FTRV preserves the 1 in (1, x, y, z)
! for the next corner that uses these registers. FTRV keeps the multiplier
! busy for four cycles, so other work separates it from the next FMUL.
    .macro    STEP pending, n, n1, n2, n3, n_uv, n_shade, n_control, p2, p3, p_uv, p_shade, p_control
    cmp/eq    r4, r8
    mov.l     @r4+, \n_uv
    mov.w     @r4+, r1
    .if       \pending > 0
    or        r11, \p_control
    .endif
    mov.w     @r4+, r2
    .if       \pending == 2
    fmul      fr\n3, fr\n1
    .else
    fldi1     fr\n
    .endif
    mov.w     @r4+, r0
    .if       \pending > 0
    fmul      fr\p3, fr\p3
    .endif
    lds       r2, fpul
    mov       r4, r2              ! R4 is 10 bytes into n
    .if       \pending == 2
    fmov      dr\n, @-r6
    mov.l     \n_control, @r6
    .endif
    float     fpul, fr\n2
    .if       \pending == 2
    pref      @r6
    .endif
    .if       \pending > 0
    fsrra     fr\p3
    add       #48, r6
    .endif
    lds       r0, fpul
    add       #32 - 10, r2
    mov.w     @r4+, r0
    float     fpul, fr\n3
    lds       r1, fpul
    float     fpul, fr\n1
    .if       \pending > 0
    mov.l     \p_shade, @(8, r6)
    .endif
    mov       r0, \n_control
    mov.l     @(r0, r10), \n_shade
    .if       \pending > 0
    fmul      fr\p3, fr\p2
    mov.l     \p_uv, @r6
    .endif
    ftrv      xmtrx, fv\n
    .endm

    .macro    STEP_A pending
    STEP      \pending, 0, 1, 2, 3, r3, r5, r7, 6, 7, r9, r13, r14
    .endm
    .macro    STEP_B pending
    STEP      \pending, 4, 5, 6, 7, r9, r13, r14, 2, 3, r3, r5, r7
    .endm

! A header or the end of the list requires both pending packets first.
! For another corner run, branch to back with p and n still pending.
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

    ! R4 holds this run's first word. R12 points to its second word.
    ! R6 points to the next packet.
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
    ! This run needs at least two corners. Only the second comparison
    ! reaches a branch.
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
! FV4 holds the eye. FR8 supplies the threshold saved in FR12. A cluster
! passes when the dot product of its plane and FV4 exceeds that threshold.
! Planes alternate between FV0 and FV8 so the next plane can load while
! FIPR works on the current one. The label suffix names its vector.
!
! The low byte of d gives the corner count in R0. ADVANCE moves R6 past
! the previous cluster and converts the new count to bytes in R1.
    .macro    ADVANCE
    add       r1, r6
    mov       r0, r1
    shll      r1
    add       r0, r1
    shll2     r1                  ! CORNER * r0
    .endm

! BT/S uses T from DT to detect the last cluster. Its delay slot leaves
! the plane test in T on both paths, including the branch to last.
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

    ! With no run open, R7 points to a tentative start. Each hidden
    ! cluster leaves that slot free for the next one.
.Lhidden_0:
    ADVANCE
    mov.l     r6, @r7
    TEST      .Llast_hidden, 3, 8, 10, bt/s, .Lshown_8
.Lhidden_8:
    ADVANCE
    mov.l     r6, @r7
    TEST      .Llast_hidden, 11, 0, 2, bf/s, .Lhidden_0

    ! R7 points to the saved start of the open run.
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
! FIPR writes the dot product to FR3. FR9 holds the previous shade
! while the loop adds ambient from FR8. FV4 is (x, y, z, 0), so FR3
! can keep the previous result. Even the first product needs a finite
! value in FR3 because multiplying a NaN by zero still gives a NaN.
!
! PART converts the whole signed word before shifting the next 10-bit
! component to the top. Before float rounding, the low bits contribute
! less than 1/512 of a unit.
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
    fldi0     fr3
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
