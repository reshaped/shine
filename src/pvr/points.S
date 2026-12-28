#ifdef __sh__
#if !defined(__SH4_SINGLE_ONLY__) || !defined(__LITTLE_ENDIAN__)
#error "Build Shine and all that calls it with -ml -m4-single-only"
#endif

! size_t shine_points_project(points, stride, shades, count, places, near_z)
!
! On entry, @r15 holds places and FR4 holds near_z.
!
! STEP works on three successive points. It loads and transforms n while
! it tests the preceding point p. If p is past near_z, FSRRA estimates
! 1 / z from z squared. Otherwise TOO_NEAR supplies -1.
! For q, the point before p, STEP scales x and y and stores the place.
!
! FTRV overwrites the registers holding (1, x, y, z). Row 0 of XMTRX
! is (1, 0, 0, 0) so the next point can reuse the 1.
!
! At the start of STEP, R4 points to n and R3 to the prefetch address.
! The three loads advance R4 by 12 bytes, so R8 holds stride - 12.
! R6 points to p's shade. R0 holds q's shade and R2 points to q's place.
! R7 counts points left to load. R1 counts points too near. FR12 holds near_z.
!
! Two places share a cache line. The loop uses MOVCA.L on the first
! (has_q is CLAIMS) to avoid reading the line before writing it.
! The final steps can start on either half of a line, so the prologue
! claims the last line in advance.
    .set      AHEAD, 64           ! prefetch offset in bytes from n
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

! Negating the reciprocal could give -0 if z squared overflowed.
! Clipping needs a value below zero. The branch here also skipped the
! store of q's y when q is present.
    .macro    TOO_NEAR label, p3, q2=
.Lnear_\label:
    .ifnb     \q2
    fmov.s    fr\q2, @-r2
    .endif
    fldi1     fr\p3
    add       #1, r1
    bra       .Ltested_\label
    fneg      fr\p3
    .endm

    .section  .text.shine_points_project, "ax", %progbits
    .align    5
    ! Split the rejection paths around the loop to keep each BF in range.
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

    ! Three register sets and two places per cache line repeat every six steps.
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

    ! The exit suffix names the last point's vector (FV0, FV4 or FV8).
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

! void *shine_points_send(runs, sq, places)
!
! CORNER loads n while it sends the preceding corner p. FMOV moves pairs
! with FPSCR.SZ set. A place holds (shade, x) and (y, 1 / z). A corner
! holds (uv, control). The TA takes the eight words in this order.
!
!     control, x, y, 1 / z, uv, unused, shade, unused
!
! Each store of (shade, x) supplies one word the TA uses. The first
! supplies shade at word 6. The second supplies x at word 1, then the
! control word replaces shade at word 0. With 16-bit UVs and no offset
! color, the TA ignores words 5 and 7.
!
! R5 starts just past p's packet. The pair stores move it back to the
! start. Adding 64 bytes puts it just past the next packet.
! R4 points to n and R8 to the last corner of the run. Each input
! prefetch advances R3 by one cache line. R6 and R7 point to the two
! pairs of place zero. The low half of control is a signed byte offset
! from each base, so a corner can use a point from an earlier mesh.
    .macro    CORNER prefetch_corners, n, n_yz, n_uv, n_control, p, p_yz, p_uv, p_control
    mov.l     @(4, r4), \n_control
    fmov      dr\p, @-r5
    cmp/eq    r4, r8
    fmov      dr\p_uv, @-r5
    exts.w    \n_control, r0
    fmov      dr\p_yz, @-r5
    fmov      @(r0, r6), dr\n
    .if       \prefetch_corners
    add       #32, r3
    .endif
    fmov      @(r0, r7), dr\n_yz
    .if       \prefetch_corners
    pref      @r3
    .endif
    fmov      dr\p, @-r5
    mov.l     \p_control, @r5
    fmov      @r4+, dr\n_uv
    pref      @r5
    .endm

! Set A uses FR0 through FR5 and R1. Set B uses FR6 through FR11 and R2.
! Four corners fit in a cache line, so one step in four issues an input PREF.
    .macro    CORNER_A prefetch_corners
    CORNER    \prefetch_corners, 0, 2, 4, r1, 6, 8, 10, r2
    .endm
    .macro    CORNER_B prefetch_corners
    CORNER    \prefetch_corners, 6, 8, 10, r2, 0, 2, 4, r1
    .endm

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
