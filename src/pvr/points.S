#ifdef __sh__
! The loops of points.c. They take floats in the registers that this calling
! convention has for them.
#if !defined(__SH4_SINGLE_ONLY__) || !defined(__LITTLE_ENDIAN__)
#error "Build Shine and all that calls it with -ml -m4-single-only"
#endif

! size_t shine_points_project(points, stride, shades, count, places, near_z)
!
! STEP works on three points at once:
!
!     n    is loaded and transformed
!     p    came before n. It is tested against near_z, and gets its 1 / z from
!          the square of its z
!     q    came before p. It is multiplied by its 1 / z, and written
!
! A point is transformed as (1, x, y, z), and FTRV writes its result over the
! point. Row 0 of XMTRX is set to (1, 0, 0, 0), so the first word is still 1
! when the next point loads into the same registers.
!
! R4 is where n is, and R8 is the stride less the 12 bytes that loading n moves
! R4 by. R6 is where p's shade is, R0 is q's shade, and R2 is where q's place
! goes. R7 counts the points left to load, and R1 the points that are too near.
! FR12 is near_z. R3 is what to prefetch. The PREF comes after all of STEP's
! loads and stores.
!
! MOVCA.L claims a cache line, so that writing to the line doesn't read it from
! memory first. A line has two places. In the loop, a step that writes the first
! of them claims the line: its has_q is CLAIMS. The steps after the loop can't
! tell a line's first place from its second, so the last line is claimed before
! the loop.
    .set      AHEAD, 64           ! bytes from a point to what is prefetched
    .set      CLAIMS, 2

    .macro    STEP has_n, has_p, has_q, n, n1, n2, n3, p3, q1, q2, q3, label
    .if       \has_n
    fmov.s    @r4+, fr\n1
    .endif
    .if       \has_q
    fmul      fr\q3, fr\q1
    .endif
    .if       \has_n
    fmov.s    @r4+, fr\n2
    .endif
    .if       \has_q
    fmul      fr\q3, fr\q2
    .endif
    .if       \has_n
    fmov.s    @r4+, fr\n3
    .endif
    .if       \has_p
    fcmp/gt   fr12, fr\p3
    .endif
    .if       \has_q == CLAIMS
    movca.l   r0, @r2
    .elseif   \has_q
    mov.l     r0, @r2
    .endif
    .if       \has_p
    fmul      fr\p3, fr\p3
    .endif
    .if       \has_n
    ftrv      xmtrx, fv\n
    .endif
    .if       \has_q
    add       #16, r2
    .endif
    .if       \has_n
    add       r8, r4
    .endif
    .if       \has_p
    mov.l     @r6+, r0
    .endif
    .if       \has_q
    fmov.s    fr\q3, @-r2
    .endif
    .if       \has_p
    bf        .Lnear_\label
    .endif
    .if       \has_q
    fmov.s    fr\q2, @-r2
    .endif
    .if       \has_p
    fsrra     fr\p3
.Ltested_\label:
    .endif
    .if       \has_q
    fmov.s    fr\q1, @-r2
    .endif
    .if       \has_n
    pref      @r3
    add       r5, r3
    dt        r7
    .endif
    .if       \has_q
    add       #12, r2
    .endif
    .endm

! Point p is too near. Count it, and negate its 1 / z. The branch to here skips
! two of STEP's instructions, so they are here too: one writes q's y, if there
! is a q, and the other is p's FSRRA.
    .macro    TOO_NEAR label, p3, q2=
.Lnear_\label:
    .ifnb     \q2
    fmov.s    fr\q2, @-r2
    .endif
    fsrra     fr\p3
    add       #1, r1
    bra       .Ltested_\label
    fneg      fr\p3
    .endm

    .section  .text.shine_points_project, "ax", %progbits
    .align    5
    ! A conditional branch reaches 256 bytes, so some of its targets are before
    ! the loop and some after.
    TOO_NEAR  1, 3
    TOO_NEAR  2, 7, 2
    TOO_NEAR  3, 11, 6
    TOO_NEAR  4, 3, 10
    TOO_NEAR  8, 3
.Lonly_one:
    STEP      0, 1, 0, , , , , 3, , , , 8
    bra       .Llast_0
    nop
.Lonly_two:
    bra       .Lends_4
    nop

    .globl    _shine_points_project
    .type     _shine_points_project, @function
_shine_points_project:
    mov.l     @r15, r2
    mov       r7, r0
    mov.l     r8, @-r15
    mov       r5, r8
    fmov.s    fr12, @-r15
    add       #-1, r0
    fmov      fr4, fr12
    shll2     r0
    frchg
    shll2     r0
    fldi1     fr0
    add       r2, r0              ! the last place
    fldi0     fr4
    add       #-12, r8
    fldi0     fr8
    mov       r4, r3
    fldi0     fr12
    add       #AHEAD, r3
    frchg
    movca.l   r0, @r0
    mov       #0, r1
    fldi1     fr0
    fldi1     fr4
    fldi1     fr8
    STEP      1, 0, 0, 0, 1, 2, 3
    bt        .Lonly_one
    STEP      1, 1, 0, 4, 5, 6, 7, 3, , , , 1
    bt        .Lonly_two

    ! Three sets of registers take turns, and a line has two places, so six
    ! steps make a round.
.Lproject:
    STEP      1, 1, CLAIMS, 8, 9, 10, 11, 7, 1, 2, 3, 2
    bt        .Lto_8
    STEP      1, 1, 1, 0, 1, 2, 3, 11, 5, 6, 7, 3
    bt        .Lto_0
    STEP      1, 1, CLAIMS, 4, 5, 6, 7, 3, 9, 10, 11, 4
    bt        .Lto_4
    STEP      1, 1, 1, 8, 9, 10, 11, 7, 1, 2, 3, 5
    bt        .Lto_8
    STEP      1, 1, CLAIMS, 0, 1, 2, 3, 11, 5, 6, 7, 6
    bt        .Lto_0
    STEP      1, 1, 1, 4, 5, 6, 7, 3, 9, 10, 11, 7
    bt        .Lto_4
    bra       .Lproject
    nop

    ! Every point is loaded. A label ends in the vector that holds the last one:
    ! 0, 4 or 8.
.Lto_4:
    bra       .Lends_4
    nop
.Lto_8:
    bra       .Lends_8
    nop
.Lto_0:
    bra       .Lends_0
    nop
    TOO_NEAR  5, 7, 2
    TOO_NEAR  6, 11, 6
    TOO_NEAR  7, 3, 10
.Lends_4:
    STEP      0, 1, 1, , , , , 7, 1, 2, 3, 9
    STEP      0, 0, 1, , , , , , 5, 6, 7
    bra       .Lprojected
    nop
.Lends_8:
    STEP      0, 1, 1, , , , , 11, 5, 6, 7, 10
    STEP      0, 0, 1, , , , , , 9, 10, 11
    bra       .Lprojected
    nop
.Lends_0:
    STEP      0, 1, 1, , , , , 3, 9, 10, 11, 11
.Llast_0:
    STEP      0, 0, 1, , , , , , 1, 2, 3
.Lprojected:
    mov       r1, r0
    fmov.s    @r15+, fr12
    rts
    mov.l     @r15+, r8
    TOO_NEAR  9, 7, 2
    TOO_NEAR  10, 11, 6
    TOO_NEAR  11, 3, 10
    .size     _shine_points_project, . - _shine_points_project

! void shine_points_light_vertices(normals, stride, shades, count, light, ambient)
!
! Let h be half of the normal's product with the light. A shade is
! ambient + h + |h|, which is ambient + 2 * max(0, h). NEXT works on up to three
! normals at once:
!
!     n    is loaded into FR0, FR1 and FR2
!     p    came before n. FIPR puts its h in FR3, and the FMOV in the delay slot
!          after NEXT copies it to FR9
!     q    came before p. NEXT starts with its h in FR3 and FR9. FR9 becomes its
!          shade, which is then written
!
! FR3 is also the last word of the vector that FIPR takes p from. It has q's h
! then, so the light's own last word, FR7, is 0. FR8 is the ambient.
!
! R0 is the stride. R5 is the stride less 12, and takes R4 from the end of p to
! n. R6 is where q's shade goes, and R7 counts the normals left to load. R3 is
! what to prefetch. The PREF comes after NEXT's loads and its store.
    .macro    NEXT has_p, has_q
    .if       \has_q
    fabs      fr9
    fadd      fr3, fr9
    .endif
    .if       \has_p
    fipr      fv4, fv0
    add       r5, r4
    .endif
    fmov.s    @r4+, fr0
    .if       \has_p
    add       r0, r3
    .endif
    .if       \has_q
    fadd      fr8, fr9
    .endif
    fmov.s    @r4+, fr1
    fmov.s    @r4+, fr2
    dt        r7
    .if       \has_q
    fmov.s    fr9, @r6
    add       #4, r6
    .endif
    pref      @r3
    .endm

    .section  .text.shine_points_light_vertices, "ax", %progbits
    .globl    _shine_points_light_vertices
    .type     _shine_points_light_vertices, @function
    .align    5
_shine_points_light_vertices:
    ! The light is on the stack. Halve it.
    mov       #0x3f, r3           ! 0.5
    mov       r5, r0
    shll8     r3
    add       #-12, r5
    shll16    r3
    fmov      fr4, fr8
    mov       r15, r1
    fmov.s    @r1+, fr4
    mov       r7, r2
    fmov.s    @r1+, fr5
    add       #7, r2
    fmov.s    @r1, fr6
    shlr2     r2
    lds       r3, fpul
    shlr      r2
    fsts      fpul, fr0
    mov       r6, r1
    fldi0     fr7
    fmul      fr0, fr4
    ! Claim every line of the shades.
.Lclaim:
    movca.l   r0, @r1
    dt        r2
    bf/s      .Lclaim
    add       #32, r1

    mov       r4, r3
    fmul      fr0, fr5
    add       #48, r3
    fldi0     fr3                 ! any finite number
    fmul      fr0, fr6
    NEXT      0, 0
    bt        .Lonly
    NEXT      1, 0
    bt/s      .Llast
    fmov      fr3, fr9
.Llight:
    NEXT      1, 1
    bf/s      .Llight
    fmov      fr3, fr9
.Llast:
    fabs      fr9
    fadd      fr3, fr9
    fipr      fv4, fv0
    fadd      fr8, fr9
    fmov.s    fr9, @r6
    add       #4, r6
.Llast_shade:
    fmov      fr3, fr9
    fabs      fr9
    fadd      fr3, fr9
    fadd      fr8, fr9
    rts
    fmov.s    fr9, @r6
.Lonly:
    bra       .Llast_shade
    fipr      fv4, fv0
    .size     _shine_points_light_vertices, . - _shine_points_light_vertices

! void *shine_points_send(runs, sq, places)
!
! CORNER loads corner n, and writes and sends p, the corner before it. FMOV
! moves pairs here (FPSCR.SZ is 1). A place is two pairs, (shade, x) and
! (y, 1 / z), and a corner is one, (uv, control). A packet is
!
!     control, x, y, 1 / z, uv, unused, shade, unused
!
! The pairs go in from its end to its start. (shade, x) goes in twice: at the
! end for the shade, and at the start for x. Then the control word goes over the
! shade at the start. The TA ignores the unused words, which get control and x.
!
! R5 starts at the end of p's packet, and the pairs move it down to the start.
! The ADD that follows CORNER moves it to the end of the next packet. R4 is
! where n is, and R8 is the last corner of the run. R3 is what to prefetch. The
! low half of the control word is an offset in bytes from R6, the first place,
! or from R7, that place's second pair.
    .macro    CORNER prefetches, n, n_yz, n_uv, n_control, p, p_yz, p_uv, p_control
    mov.l     @(4, r4), \n_control
    fmov      dr\p, @-r5
    cmp/eq    r4, r8
    fmov      dr\p_uv, @-r5
    exts.w    \n_control, r0
    fmov      dr\p_yz, @-r5
    fmov      @(r0, r6), dr\n
    .if       \prefetches
    add       #32, r3
    .endif
    fmov      @(r0, r7), dr\n_yz
    .if       \prefetches
    pref      @r3
    .endif
    fmov      dr\p, @-r5
    mov.l     \p_control, @r5
    fmov      @r4+, dr\n_uv
    pref      @r5
    .endm

! Two sets of registers take turns: A has FR0 to FR5 and R1, and B has FR6 to
! FR11 and R2. A line has four corners, so one CORNER in four prefetches.
    .macro    CORNER_A prefetches
    CORNER    \prefetches, 0, 2, 4, r1, 6, 8, 10, r2
    .endm
    .macro    CORNER_B prefetches
    CORNER    \prefetches, 6, 8, 10, r2, 0, 2, 4, r1
    .endm

! Write and send the last corner of a run, and go on to the next run.
    .macro    LAST p, p_yz, p_uv, p_control
    fmov      dr\p, @-r5
    fmov      dr\p_uv, @-r5
    fmov      dr\p_yz, @-r5
    fmov      dr\p, @-r5
    mov.l     \p_control, @r5
    pref      @r5
    bra       .Lrun
    add       #64, r5
    .endm

    .section  .text.shine_points_send, "ax", %progbits
    .globl    _shine_points_send
    .type     _shine_points_send, @function
    .align    5
_shine_points_send:
    mov.l     r8, @-r15
    mov       r6, r7
    mov.l     r9, @-r15
    mov       r4, r9
    fschg
    add       #8, r7
    add       #32, r5

.Lrun:
    mov.l     @r9+, r4
    mov.l     @r9+, r8
    mov       r4, r3
    tst       r8, r8
    bt/s      .Lno_corners
    add       #-8, r8
    mov.l     @(4, r4), r1
    cmp/eq    r4, r8
    exts.w    r1, r0
    fmov      @r4+, dr4
    fmov      @(r0, r6), dr0
    bt/s      .Lends_a
    fmov      @(r0, r7), dr2
.Lcorners:
    CORNER_B  1
    bt/s      .Lends_b
    add       #64, r5
    CORNER_A  0
    bt/s      .Lends_a
    add       #64, r5
    CORNER_B  0
    bt/s      .Lends_b
    add       #64, r5
    CORNER_A  0
    bf/s      .Lcorners
    add       #64, r5
.Lends_a:
    LAST      0, 2, 4, r1
.Lends_b:
    LAST      6, 8, 10, r2

.Lno_corners:
    tst       r4, r4
    bt        .Lsent
    fmov      @r4+, dr0
    fmov      @r4+, dr2
    fmov      @r4+, dr4
    fmov      @r4+, dr6
    fmov      dr6, @-r5
    fmov      dr4, @-r5
    fmov      dr2, @-r5
    fmov      dr0, @-r5
    pref      @r5
    bra       .Lrun
    add       #64, r5

.Lsent:
    fschg
    add       #-32, r5
    mov.l     @r15+, r9
    mov       r5, r0
    rts
    mov.l     @r15+, r8
    .size     _shine_points_send, . - _shine_points_send
#endif
