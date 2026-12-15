/*
 * fuji_avx2_asm.S — Hand-written System V AMD64 x86-64 AVX2/BMI2 kernels
 * for Fuji GFX100S Dynarmic ARMv7-A Bridge.
 *
 * ABI: System V AMD64 (rdi, rsi, rdx, rcx, r8, r9; return in rax; callee-saved: rbx, rbp, r12-r15)
 * Invariants:
 *   - 100% aligned & unaligned safe for every buffer & length (including 0, 1..31, odd lengths).
 *   - Every function executes `vzeroupper` before `ret` whenever any YMM register is touched.
 *   - Non-temporal `vmovntdq` paths strictly align the destination to 32 bytes first and finish
 *     with `sfence` before returning.
 */

#if defined(__x86_64__) && !defined(_WIN32)

.intel_syntax noprefix
.text

/* ============================================================================
 * 1. void fuji_avx2_tlb_flush_all_u64(uint64_t* entries [rdi], size_t count [rsi])
 *    4x unrolled 256-bit vpxor + vmovdqu (128 B/iter), switching to 32B-aligned
 *    non-temporal vmovntdq + sfence for >= 256 KiB arrays.
 * ============================================================================ */
.globl fuji_avx2_tlb_flush_all_u64
.type fuji_avx2_tlb_flush_all_u64, @function
.p2align 4
fuji_avx2_tlb_flush_all_u64:
    test    rsi, rsi
    jz      .Lflush_done_novex
    vpxor   ymm0, ymm0, ymm0
    shl     rsi, 3                      /* rsi = total bytes = count * 8 */
    cmp     rsi, 8388608                /* >= 8 MiB -> NT streaming store path (preserves L2/L3 for <=4 MiB) */
    jae     .Lflush_nt_entry
    cmp     rsi, 128
    jb      .Lflush_tail

.p2align 4
.Lflush_loop128:
    vmovdqu YMMWORD PTR [rdi], ymm0
    vmovdqu YMMWORD PTR [rdi + 32], ymm0
    vmovdqu YMMWORD PTR [rdi + 64], ymm0
    vmovdqu YMMWORD PTR [rdi + 96], ymm0
    add     rdi, 128
    sub     rsi, 128
    cmp     rsi, 128
    jae     .Lflush_loop128

.Lflush_tail:
    cmp     rsi, 32
    jb      .Lflush_lt32
.p2align 4
.Lflush_loop32:
    vmovdqu YMMWORD PTR [rdi], ymm0
    add     rdi, 32
    sub     rsi, 32
    cmp     rsi, 32
    jae     .Lflush_loop32

.Lflush_lt32:
    cmp     rsi, 16
    jb      .Lflush_lt16
    vmovdqu XMMWORD PTR [rdi], xmm0
    add     rdi, 16
    sub     rsi, 16
.Lflush_lt16:
    test    rsi, rsi
    jz      .Lflush_ret
    mov     QWORD PTR [rdi], 0
.Lflush_ret:
    vzeroupper
.Lflush_done_novex:
    ret

.p2align 4
.Lflush_nt_entry:
    /* Align rdi up to 32-byte boundary for vmovntdq (guaranteed >= 256 KiB). */
    mov     rax, rdi
    and     rax, 31
    jz      .Lflush_nt_aligned
    vmovdqu YMMWORD PTR [rdi], ymm0
    mov     rdx, 32
    sub     rdx, rax                    /* rdx = bytes to next 32B boundary (1..31) */
    add     rdi, rdx
    sub     rsi, rdx

.Lflush_nt_aligned:
.p2align 4
.Lflush_nt_loop128:
    vmovntdq YMMWORD PTR [rdi], ymm0
    vmovntdq YMMWORD PTR [rdi + 32], ymm0
    vmovntdq YMMWORD PTR [rdi + 64], ymm0
    vmovntdq YMMWORD PTR [rdi + 96], ymm0
    add     rdi, 128
    sub     rsi, 128
    cmp     rsi, 128
    jae     .Lflush_nt_loop128

    cmp     rsi, 32
    jb      .Lflush_nt_tail
.p2align 4
.Lflush_nt_loop32:
    vmovntdq YMMWORD PTR [rdi], ymm0
    add     rdi, 32
    sub     rsi, 32
    cmp     rsi, 32
    jae     .Lflush_nt_loop32

.Lflush_nt_tail:
    sfence
    test    rsi, rsi
    jz      .Lflush_ret
    /* rsi is 1..31 bytes remaining; overlap-write final 32B unaligned safely. */
    vmovdqu YMMWORD PTR [rdi + rsi - 32], ymm0
    vzeroupper
    ret
.size fuji_avx2_tlb_flush_all_u64, .-fuji_avx2_tlb_flush_all_u64


/* ============================================================================
 * 2. void fuji_avx2_tlb_flush_asid(uint64_t* tags [rdi], uint64_t* vals [rsi],
 *                                  size_t count [rdx], uint64_t asid_mask [rcx],
 *                                  uint64_t asid_match [r8])
 *    Branchless 256-bit vpand + vpcmpeqq + vpandn across 4 entries/vector (2x unrolled).
 * ============================================================================ */
.globl fuji_avx2_tlb_flush_asid
.type fuji_avx2_tlb_flush_asid, @function
.p2align 4
fuji_avx2_tlb_flush_asid:
    test    rdx, rdx
    jz      .Lasid_done_novex

    vmovq       xmm0, rcx
    vpbroadcastq ymm0, xmm0             /* ymm0 = asid_mask x 4 */
    vmovq       xmm1, r8
    vpbroadcastq ymm1, xmm1             /* ymm1 = asid_match x 4 */

    test    rsi, rsi
    jz      .Lasid_tags_only

    /* ---- Tags + Vals path ---- */
    cmp     rdx, 8
    jb      .Lasid_both_vec4
.p2align 4
.Lasid_both_loop8:
    vmovdqu  ymm2, YMMWORD PTR [rdi]
    vmovdqu  ymm3, YMMWORD PTR [rdi + 32]
    vpand    ymm4, ymm2, ymm0
    vpand    ymm5, ymm3, ymm0
    vpcmpeqq ymm4, ymm4, ymm1           /* lane mask = all-1s if matching */
    vpcmpeqq ymm5, ymm5, ymm1
    vpandn   ymm2, ymm4, ymm2           /* clear matching tag lanes */
    vpandn   ymm3, ymm5, ymm3
    vmovdqu  YMMWORD PTR [rdi], ymm2
    vmovdqu  YMMWORD PTR [rdi + 32], ymm3

    vmovdqu  ymm6, YMMWORD PTR [rsi]
    vmovdqu  ymm7, YMMWORD PTR [rsi + 32]
    vpandn   ymm6, ymm4, ymm6           /* clear matching val lanes */
    vpandn   ymm7, ymm5, ymm7
    vmovdqu  YMMWORD PTR [rsi], ymm6
    vmovdqu  YMMWORD PTR [rsi + 32], ymm7

    add     rdi, 64
    add     rsi, 64
    sub     rdx, 8
    cmp     rdx, 8
    jae     .Lasid_both_loop8

.Lasid_both_vec4:
    cmp     rdx, 4
    jb      .Lasid_both_scalar
    vmovdqu  ymm2, YMMWORD PTR [rdi]
    vpand    ymm4, ymm2, ymm0
    vpcmpeqq ymm4, ymm4, ymm1
    vpandn   ymm2, ymm4, ymm2
    vmovdqu  YMMWORD PTR [rdi], ymm2
    vmovdqu  ymm6, YMMWORD PTR [rsi]
    vpandn   ymm6, ymm4, ymm6
    vmovdqu  YMMWORD PTR [rsi], ymm6
    add     rdi, 32
    add     rsi, 32
    sub     rdx, 4

.Lasid_both_scalar:
    test    rdx, rdx
    jz      .Lasid_ret
.p2align 4
.Lasid_both_scalar_loop:
    mov     rax, QWORD PTR [rdi]
    mov     r9, rax
    and     r9, rcx
    cmp     r9, r8
    jne     .Lasid_both_scalar_next
    mov     QWORD PTR [rdi], 0
    mov     QWORD PTR [rsi], 0
.Lasid_both_scalar_next:
    add     rdi, 8
    add     rsi, 8
    dec     rdx
    jnz     .Lasid_both_scalar_loop
    vzeroupper
    ret

    /* ---- Tags-only path (vals == NULL) ---- */
.p2align 4
.Lasid_tags_only:
    cmp     rdx, 16
    jb      .Lasid_tags_vec4
.p2align 4
.Lasid_tags_loop16:
    vmovdqu  ymm2, YMMWORD PTR [rdi]
    vmovdqu  ymm3, YMMWORD PTR [rdi + 32]
    vmovdqu  ymm6, YMMWORD PTR [rdi + 64]
    vmovdqu  ymm7, YMMWORD PTR [rdi + 96]

    vpand    ymm4, ymm2, ymm0
    vpand    ymm5, ymm3, ymm0
    vpand    ymm8, ymm6, ymm0
    vpand    ymm9, ymm7, ymm0

    vpcmpeqq ymm4, ymm4, ymm1
    vpcmpeqq ymm5, ymm5, ymm1
    vpcmpeqq ymm8, ymm8, ymm1
    vpcmpeqq ymm9, ymm9, ymm1

    vpandn   ymm2, ymm4, ymm2
    vpandn   ymm3, ymm5, ymm3
    vpandn   ymm6, ymm8, ymm6
    vpandn   ymm7, ymm9, ymm7

    vmovdqu  YMMWORD PTR [rdi], ymm2
    vmovdqu  YMMWORD PTR [rdi + 32], ymm3
    vmovdqu  YMMWORD PTR [rdi + 64], ymm6
    vmovdqu  YMMWORD PTR [rdi + 96], ymm7

    add     rdi, 128
    sub     rdx, 16
    cmp     rdx, 16
    jae     .Lasid_tags_loop16

.Lasid_tags_vec4:
    cmp     rdx, 4
    jb      .Lasid_tags_scalar
.p2align 4
.Lasid_tags_loop4:
    vmovdqu  ymm2, YMMWORD PTR [rdi]
    vpand    ymm4, ymm2, ymm0
    vpcmpeqq ymm4, ymm4, ymm1
    vpandn   ymm2, ymm4, ymm2
    vmovdqu  YMMWORD PTR [rdi], ymm2
    add     rdi, 32
    sub     rdx, 4
    cmp     rdx, 4
    jae     .Lasid_tags_loop4

.Lasid_tags_scalar:
    test    rdx, rdx
    jz      .Lasid_ret
.p2align 4
.Lasid_tags_scalar_loop:
    mov     rax, QWORD PTR [rdi]
    mov     r9, rax
    and     r9, rcx
    cmp     r9, r8
    jne     .Lasid_tags_scalar_next
    mov     QWORD PTR [rdi], 0
.Lasid_tags_scalar_next:
    add     rdi, 8
    dec     rdx
    jnz     .Lasid_tags_scalar_loop

.Lasid_ret:
    vzeroupper
.Lasid_done_novex:
    ret
.size fuji_avx2_tlb_flush_asid, .-fuji_avx2_tlb_flush_asid


/* ============================================================================
 * 3. void* fuji_avx2_memcpy(void* dst [rdi], const void* src [rsi], size_t n [rdx])
 *    4x32B (128 B/iter) vmovdqu + 32B-aligned NT stores for >= 256 KiB + branchless tail.
 * ============================================================================ */
.globl fuji_avx2_memcpy
.type fuji_avx2_memcpy, @function
.p2align 4
fuji_avx2_memcpy:
    mov     rax, rdi                    /* return dst */
    test    rdx, rdx
    jz      .Lmcpy_done_novex
    cmp     rdi, rsi
    je      .Lmcpy_done_novex

    cmp     rdx, 32
    jb      .Lmcpy_small
    cmp     rdx, 128
    jb      .Lmcpy_med
    cmp     rdx, 8388608                /* >= 8 MiB -> NT store streaming path */
    jae     .Lmcpy_nt_entry

.p2align 4
.Lmcpy_loop128:
    vmovdqu ymm0, YMMWORD PTR [rsi]
    vmovdqu ymm1, YMMWORD PTR [rsi + 32]
    vmovdqu ymm2, YMMWORD PTR [rsi + 64]
    vmovdqu ymm3, YMMWORD PTR [rsi + 96]
    vmovdqu YMMWORD PTR [rdi], ymm0
    vmovdqu YMMWORD PTR [rdi + 32], ymm1
    vmovdqu YMMWORD PTR [rdi + 64], ymm2
    vmovdqu YMMWORD PTR [rdi + 96], ymm3
    add     rsi, 128
    add     rdi, 128
    sub     rdx, 128
    cmp     rdx, 128
    jae     .Lmcpy_loop128

.Lmcpy_med:
    cmp     rdx, 32
    jb      .Lmcpy_tail_overlap32
.p2align 4
.Lmcpy_loop32:
    vmovdqu ymm0, YMMWORD PTR [rsi]
    vmovdqu YMMWORD PTR [rdi], ymm0
    add     rsi, 32
    add     rdi, 32
    sub     rdx, 32
    cmp     rdx, 32
    jae     .Lmcpy_loop32

.Lmcpy_tail_overlap32:
    test    rdx, rdx
    jz      .Lmcpy_ret
    /* Total length was >= 32, so [ptr + rdx - 32] is strictly in-bounds. */
    vmovdqu ymm0, YMMWORD PTR [rsi + rdx - 32]
    vmovdqu YMMWORD PTR [rdi + rdx - 32], ymm0
.Lmcpy_ret:
    vzeroupper
.Lmcpy_done_novex:
    ret

.p2align 4
.Lmcpy_nt_entry:
    /* Align dst to 32 bytes using an overlapping unaligned 32B copy. */
    mov     rcx, rdi
    and     rcx, 31
    jz      .Lmcpy_nt_aligned
    vmovdqu ymm0, YMMWORD PTR [rsi]
    vmovdqu YMMWORD PTR [rdi], ymm0
    mov     r8, 32
    sub     r8, rcx
    add     rdi, r8
    add     rsi, r8
    sub     rdx, r8

.Lmcpy_nt_aligned:
.p2align 4
.Lmcpy_nt_loop128:
    vmovdqu  ymm0, YMMWORD PTR [rsi]
    vmovdqu  ymm1, YMMWORD PTR [rsi + 32]
    vmovdqu  ymm2, YMMWORD PTR [rsi + 64]
    vmovdqu  ymm3, YMMWORD PTR [rsi + 96]
    vmovntdq YMMWORD PTR [rdi], ymm0
    vmovntdq YMMWORD PTR [rdi + 32], ymm1
    vmovntdq YMMWORD PTR [rdi + 64], ymm2
    vmovntdq YMMWORD PTR [rdi + 96], ymm3
    add     rsi, 128
    add     rdi, 128
    sub     rdx, 128
    cmp     rdx, 128
    jae     .Lmcpy_nt_loop128

    cmp     rdx, 32
    jb      .Lmcpy_nt_tail
.p2align 4
.Lmcpy_nt_loop32:
    vmovdqu  ymm0, YMMWORD PTR [rsi]
    vmovntdq YMMWORD PTR [rdi], ymm0
    add     rsi, 32
    add     rdi, 32
    sub     rdx, 32
    cmp     rdx, 32
    jae     .Lmcpy_nt_loop32

.Lmcpy_nt_tail:
    sfence
    test    rdx, rdx
    jz      .Lmcpy_ret
    vmovdqu ymm0, YMMWORD PTR [rsi + rdx - 32]
    vmovdqu YMMWORD PTR [rdi + rdx - 32], ymm0
    vzeroupper
    ret

.p2align 4
.Lmcpy_small:
    /* 1 <= rdx <= 31: no YMM touched so no vzeroupper needed! */
    cmp     rdx, 16
    jb      .Lmcpy_lt16
    movdqu  xmm0, XMMWORD PTR [rsi]
    movdqu  xmm1, XMMWORD PTR [rsi + rdx - 16]
    movdqu  XMMWORD PTR [rdi], xmm0
    movdqu  XMMWORD PTR [rdi + rdx - 16], xmm1
    ret
.Lmcpy_lt16:
    cmp     rdx, 8
    jb      .Lmcpy_lt8
    mov     rcx, QWORD PTR [rsi]
    mov     r8,  QWORD PTR [rsi + rdx - 8]
    mov     QWORD PTR [rdi], rcx
    mov     QWORD PTR [rdi + rdx - 8], r8
    ret
.Lmcpy_lt8:
    cmp     rdx, 4
    jb      .Lmcpy_lt4
    mov     ecx, DWORD PTR [rsi]
    mov     r8d, DWORD PTR [rsi + rdx - 4]
    mov     DWORD PTR [rdi], ecx
    mov     DWORD PTR [rdi + rdx - 4], r8d
    ret
.Lmcpy_lt4:
    cmp     rdx, 2
    jb      .Lmcpy_b1
    movzx   ecx, WORD PTR [rsi]
    movzx   r8d, WORD PTR [rsi + rdx - 2]
    mov     WORD PTR [rdi], cx
    mov     WORD PTR [rdi + rdx - 2], r8w
    ret
.Lmcpy_b1:
    movzx   ecx, BYTE PTR [rsi]
    mov     BYTE PTR [rdi], cl
    ret
.size fuji_avx2_memcpy, .-fuji_avx2_memcpy


/* ============================================================================
 * 4. void* fuji_avx2_memset32(void* dst [rdi], uint32_t val [esi], size_t count [rdx])
 *    4x32B (128 B/iter) broadcast fill + NT stores when >= 256 KiB and 4B-aligned.
 * ============================================================================ */
.globl fuji_avx2_memset32
.type fuji_avx2_memset32, @function
.p2align 4
fuji_avx2_memset32:
    mov     rax, rdi                    /* return dst */
    test    rdx, rdx
    jz      .Lmset_done_novex

    vmovd        xmm0, esi
    vpbroadcastd ymm0, xmm0             /* ymm0 = val x 8 */
    shl     rdx, 2                      /* rdx = bytes = count * 4 */

    cmp     rdx, 8388608
    jb      .Lmset_wb
    /* Only use aligned-32B NT path when dst is 4B-aligned so phase of 32-bit val is exact! */
    test    rdi, 3
    jnz     .Lmset_wb

    mov     rcx, rdi
    and     rcx, 31
    jz      .Lmset_nt_aligned
    vmovdqu YMMWORD PTR [rdi], ymm0
    mov     r8, 32
    sub     r8, rcx                     /* multiple of 4 in [4..28] */
    add     rdi, r8
    sub     rdx, r8

.Lmset_nt_aligned:
.p2align 4
.Lmset_nt_loop128:
    vmovntdq YMMWORD PTR [rdi], ymm0
    vmovntdq YMMWORD PTR [rdi + 32], ymm0
    vmovntdq YMMWORD PTR [rdi + 64], ymm0
    vmovntdq YMMWORD PTR [rdi + 96], ymm0
    add     rdi, 128
    sub     rdx, 128
    cmp     rdx, 128
    jae     .Lmset_nt_loop128

    cmp     rdx, 32
    jb      .Lmset_nt_tail
.p2align 4
.Lmset_nt_loop32:
    vmovntdq YMMWORD PTR [rdi], ymm0
    add     rdi, 32
    sub     rdx, 32
    cmp     rdx, 32
    jae     .Lmset_nt_loop32

.Lmset_nt_tail:
    sfence
    jmp     .Lmset_tail_lt32

.Lmset_wb:
    cmp     rdx, 128
    jb      .Lmset_tail32
.p2align 4
.Lmset_loop128:
    vmovdqu YMMWORD PTR [rdi], ymm0
    vmovdqu YMMWORD PTR [rdi + 32], ymm0
    vmovdqu YMMWORD PTR [rdi + 64], ymm0
    vmovdqu YMMWORD PTR [rdi + 96], ymm0
    add     rdi, 128
    sub     rdx, 128
    cmp     rdx, 128
    jae     .Lmset_loop128

.Lmset_tail32:
    cmp     rdx, 32
    jb      .Lmset_tail_lt32
.p2align 4
.Lmset_loop32:
    vmovdqu YMMWORD PTR [rdi], ymm0
    add     rdi, 32
    sub     rdx, 32
    cmp     rdx, 32
    jae     .Lmset_loop32

.Lmset_tail_lt32:
    cmp     rdx, 16
    jb      .Lmset_tail_lt16
    vmovdqu XMMWORD PTR [rdi], xmm0
    add     rdi, 16
    sub     rdx, 16
.Lmset_tail_lt16:
    cmp     rdx, 8
    jb      .Lmset_tail_lt8
    vmovq   QWORD PTR [rdi], xmm0
    add     rdi, 8
    sub     rdx, 8
.Lmset_tail_lt8:
    test    rdx, rdx
    jz      .Lmset_ret
    mov     DWORD PTR [rdi], esi
.Lmset_ret:
    vzeroupper
.Lmset_done_novex:
    ret
.size fuji_avx2_memset32, .-fuji_avx2_memset32


/* ============================================================================
 * 5. void fuji_avx2_copy2d(void* dst [rdi], size_t dst_stride [rsi],
 *                          const void* src [rdx], size_t src_stride [rcx],
 *                          size_t row_bytes [r8], size_t rows [r9])
 *    Contiguous fastpath tail-calls fuji_avx2_memcpy; strided rows copy 128 B/iter.
 * ============================================================================ */
.globl fuji_avx2_copy2d
.type fuji_avx2_copy2d, @function
.p2align 4
fuji_avx2_copy2d:
    test    r9, r9
    jz      .Lc2d_done_novex
    test    r8, r8
    jz      .Lc2d_done_novex

    /* Fastpath: if dst_stride == row_bytes && src_stride == row_bytes, single flat memcpy! */
    cmp     rsi, r8
    jne     .Lc2d_strided
    cmp     rcx, r8
    jne     .Lc2d_strided
    mov     rax, r8
    imul    rax, r9                     /* total_bytes = row_bytes * rows */
    mov     rsi, rdx                    /* arg2 = src */
    mov     rdx, rax                    /* arg3 = total_bytes */
    jmp     fuji_avx2_memcpy

.Lc2d_strided:
    /* rdi = row_dst, rsi = dst_stride, rdx = row_src, rcx = src_stride, r8 = row_bytes, r9 = rows */
    cmp     r8, 32
    jb      .Lc2d_small_row_loop

.p2align 4
.Lc2d_row_loop:
    mov     r10, rdi                    /* cur_dst */
    mov     r11, rdx                    /* cur_src */
    mov     rax, r8                     /* rem */

    cmp     rax, 128
    jb      .Lc2d_row_32
.p2align 4
.Lc2d_row_128:
    vmovdqu ymm0, YMMWORD PTR [r11]
    vmovdqu ymm1, YMMWORD PTR [r11 + 32]
    vmovdqu ymm2, YMMWORD PTR [r11 + 64]
    vmovdqu ymm3, YMMWORD PTR [r11 + 96]
    vmovdqu YMMWORD PTR [r10], ymm0
    vmovdqu YMMWORD PTR [r10 + 32], ymm1
    vmovdqu YMMWORD PTR [r10 + 64], ymm2
    vmovdqu YMMWORD PTR [r10 + 96], ymm3
    add     r11, 128
    add     r10, 128
    sub     rax, 128
    cmp     rax, 128
    jae     .Lc2d_row_128

.Lc2d_row_32:
    cmp     rax, 32
    jb      .Lc2d_row_tail32
.p2align 4
.Lc2d_row_loop32:
    vmovdqu ymm0, YMMWORD PTR [r11]
    vmovdqu YMMWORD PTR [r10], ymm0
    add     r11, 32
    add     r10, 32
    sub     rax, 32
    cmp     rax, 32
    jae     .Lc2d_row_loop32

.Lc2d_row_tail32:
    test    rax, rax
    jz      .Lc2d_row_next
    vmovdqu ymm0, YMMWORD PTR [r11 + rax - 32]
    vmovdqu YMMWORD PTR [r10 + rax - 32], ymm0

.Lc2d_row_next:
    add     rdi, rsi
    add     rdx, rcx
    dec     r9
    jnz     .Lc2d_row_loop
    vzeroupper
.Lc2d_done_novex:
    ret

.p2align 4
.Lc2d_small_row_loop:
    /* 1 <= row_bytes <= 31: no YMM touched */
    cmp     r8, 16
    jb      .Lc2d_sm_lt16
.p2align 4
.Lc2d_sm_16:
    movdqu  xmm0, XMMWORD PTR [rdx]
    movdqu  xmm1, XMMWORD PTR [rdx + r8 - 16]
    movdqu  XMMWORD PTR [rdi], xmm0
    movdqu  XMMWORD PTR [rdi + r8 - 16], xmm1
    add     rdi, rsi
    add     rdx, rcx
    dec     r9
    jnz     .Lc2d_sm_16
    ret
.Lc2d_sm_lt16:
    cmp     r8, 8
    jb      .Lc2d_sm_lt8
.p2align 4
.Lc2d_sm_8:
    mov     r10, QWORD PTR [rdx]
    mov     r11, QWORD PTR [rdx + r8 - 8]
    mov     QWORD PTR [rdi], r10
    mov     QWORD PTR [rdi + r8 - 8], r11
    add     rdi, rsi
    add     rdx, rcx
    dec     r9
    jnz     .Lc2d_sm_8
    ret
.Lc2d_sm_lt8:
    cmp     r8, 4
    jb      .Lc2d_sm_lt4
.p2align 4
.Lc2d_sm_4:
    mov     r10d, DWORD PTR [rdx]
    mov     r11d, DWORD PTR [rdx + r8 - 4]
    mov     DWORD PTR [rdi], r10d
    mov     DWORD PTR [rdi + r8 - 4], r11d
    add     rdi, rsi
    add     rdx, rcx
    dec     r9
    jnz     .Lc2d_sm_4
    ret
.Lc2d_sm_lt4:
    cmp     r8, 2
    jb      .Lc2d_sm_1
.p2align 4
.Lc2d_sm_2:
    movzx   r10d, WORD PTR [rdx]
    movzx   r11d, WORD PTR [rdx + r8 - 2]
    mov     WORD PTR [rdi], r10w
    mov     WORD PTR [rdi + r8 - 2], r11w
    add     rdi, rsi
    add     rdx, rcx
    dec     r9
    jnz     .Lc2d_sm_2
    ret
.p2align 4
.Lc2d_sm_1:
    movzx   r10d, BYTE PTR [rdx]
    mov     BYTE PTR [rdi], r10b
    add     rdi, rsi
    add     rdx, rcx
    dec     r9
    jnz     .Lc2d_sm_1
    ret
.size fuji_avx2_copy2d, .-fuji_avx2_copy2d


/* ============================================================================
 * 6. int fuji_avx2_memeq(const void* a [rdi], const void* b [rsi], size_t n [rdx])
 *    Fast dirty-page / backing comparison using 4x32B vpcmpeqb + vpand + vpmovmskb.
 *    Returns 1 if equal, 0 if any byte differs.
 * ============================================================================ */
.globl fuji_avx2_memeq
.type fuji_avx2_memeq, @function
.p2align 4
fuji_avx2_memeq:
    test    rdx, rdx
    jz      .Lmeq_true_novex
    cmp     rdi, rsi
    je      .Lmeq_true_novex

    cmp     rdx, 32
    jb      .Lmeq_small
    cmp     rdx, 128
    jb      .Lmeq_loop32

.p2align 4
.Lmeq_loop128:
    vmovdqu  ymm0, YMMWORD PTR [rdi]
    vpcmpeqb ymm0, ymm0, YMMWORD PTR [rsi]
    vmovdqu  ymm1, YMMWORD PTR [rdi + 32]
    vpcmpeqb ymm1, ymm1, YMMWORD PTR [rsi + 32]
    vmovdqu  ymm2, YMMWORD PTR [rdi + 64]
    vpcmpeqb ymm2, ymm2, YMMWORD PTR [rsi + 64]
    vmovdqu  ymm3, YMMWORD PTR [rdi + 96]
    vpcmpeqb ymm3, ymm3, YMMWORD PTR [rsi + 96]

    vpand    ymm0, ymm0, ymm1
    vpand    ymm2, ymm2, ymm3
    vpand    ymm0, ymm0, ymm2
    vpmovmskb eax, ymm0
    cmp     eax, -1
    jne     .Lmeq_false_vex

    add     rdi, 128
    add     rsi, 128
    sub     rdx, 128
    cmp     rdx, 128
    jae     .Lmeq_loop128

    cmp     rdx, 32
    jb      .Lmeq_tail_overlap32

.p2align 4
.Lmeq_loop32:
    vmovdqu  ymm0, YMMWORD PTR [rdi]
    vpcmpeqb ymm0, ymm0, YMMWORD PTR [rsi]
    vpmovmskb eax, ymm0
    cmp     eax, -1
    jne     .Lmeq_false_vex
    add     rdi, 32
    add     rsi, 32
    sub     rdx, 32
    cmp     rdx, 32
    jae     .Lmeq_loop32

.Lmeq_tail_overlap32:
    test    rdx, rdx
    jz      .Lmeq_true_vex
    vmovdqu  ymm0, YMMWORD PTR [rdi + rdx - 32]
    vpcmpeqb ymm0, ymm0, YMMWORD PTR [rsi + rdx - 32]
    vpmovmskb eax, ymm0
    cmp     eax, -1
    jne     .Lmeq_false_vex
.Lmeq_true_vex:
    mov     eax, 1
    vzeroupper
    ret
.Lmeq_false_vex:
    xor     eax, eax
    vzeroupper
    ret

.p2align 4
.Lmeq_small:
    /* 1 <= rdx <= 31: no YMM touched */
    cmp     rdx, 16
    jb      .Lmeq_lt16
    movdqu  xmm0, XMMWORD PTR [rdi]
    movdqu  xmm1, XMMWORD PTR [rsi]
    pcmpeqb xmm0, xmm1
    movdqu  xmm2, XMMWORD PTR [rdi + rdx - 16]
    movdqu  xmm3, XMMWORD PTR [rsi + rdx - 16]
    pcmpeqb xmm2, xmm3
    pand    xmm0, xmm2
    pmovmskb eax, xmm0
    cmp     eax, 0xFFFF
    sete    al
    movzx   eax, al
    ret
.Lmeq_lt16:
    cmp     rdx, 8
    jb      .Lmeq_lt8
    mov     rax, QWORD PTR [rdi]
    xor     rax, QWORD PTR [rsi]
    mov     rcx, QWORD PTR [rdi + rdx - 8]
    xor     rcx, QWORD PTR [rsi + rdx - 8]
    or      rax, rcx
    sete    al
    movzx   eax, al
    ret
.Lmeq_lt8:
    cmp     rdx, 4
    jb      .Lmeq_lt4
    mov     eax, DWORD PTR [rdi]
    xor     eax, DWORD PTR [rsi]
    mov     ecx, DWORD PTR [rdi + rdx - 4]
    xor     ecx, DWORD PTR [rsi + rdx - 4]
    or      eax, ecx
    sete    al
    movzx   eax, al
    ret
.Lmeq_lt4:
    cmp     rdx, 2
    jb      .Lmeq_b1
    movzx   eax, WORD PTR [rdi]
    movzx   ecx, WORD PTR [rsi]
    xor     eax, ecx
    movzx   r8d, WORD PTR [rdi + rdx - 2]
    movzx   r9d, WORD PTR [rsi + rdx - 2]
    xor     r8d, r9d
    or      eax, r8d
    sete    al
    movzx   eax, al
    ret
.Lmeq_b1:
    movzx   eax, BYTE PTR [rdi]
    cmp     al, BYTE PTR [rsi]
    sete    al
    movzx   eax, al
    ret
.Lmeq_true_novex:
    mov     eax, 1
    ret
.size fuji_avx2_memeq, .-fuji_avx2_memeq

.section .note.GNU-stack,"",@progbits

#endif /* __x86_64__ && !_WIN32 */
