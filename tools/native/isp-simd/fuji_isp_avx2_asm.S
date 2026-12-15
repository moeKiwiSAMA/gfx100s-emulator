/*
 * fuji_isp_avx2_asm.S - Hand-written x86-64 System V AMD64 AVX2 GNU assembly
 * ISP, UniResz0 Scaler, Y0L2/Bayer14 Unpack, and LiveView XRGB8888 Scanout kernels.
 *
 * All kernels are:
 * - System V AMD64 ABI compliant (proper callee-saved preservation, zero red-zone hazards)
 * - Unaligned-safe (vmovdqu throughout, zero 32-byte alignment preconditions)
 * - Strictly bounds-safe (zero overread past source buffers)
 * - Clean AVX/SSE transition (vzeroupper before every ret)
 * - PIC/PIE-clean (RIP-relative .rodata addressing for shared library libfuji_isp_simd.so)
 * - Non-executable stack (.note.GNU-stack)
 */

.intel_syntax noprefix

.section .rodata
.p2align 5

/* Constant masks and shuffle tables (all 32-byte aligned) */
.Lconst_u16_mask_ffff:
    .long 0x0000FFFF, 0x0000FFFF, 0x0000FFFF, 0x0000FFFF
    .long 0x0000FFFF, 0x0000FFFF, 0x0000FFFF, 0x0000FFFF

.Lconst_u32_mask_ff:
    .long 0x000000FF, 0x000000FF, 0x000000FF, 0x000000FF
    .long 0x000000FF, 0x000000FF, 0x000000FF, 0x000000FF

.Lconst_u32_mask_3f:
    .long 0x0000003F, 0x0000003F, 0x0000003F, 0x0000003F
    .long 0x0000003F, 0x0000003F, 0x0000003F, 0x0000003F

.Lconst_u32_64:
    .long 64, 64, 64, 64, 64, 64, 64, 64

.Lconst_u16_32:
    .word 32, 32, 32, 32, 32, 32, 32, 32
    .word 32, 32, 32, 32, 32, 32, 32, 32

.Lconst_u16_64:
    .word 64, 64, 64, 64, 64, 64, 64, 64
    .word 64, 64, 64, 64, 64, 64, 64, 64

.Lconst_u16_128:
    .word 128, 128, 128, 128, 128, 128, 128, 128
    .word 128, 128, 128, 128, 128, 128, 128, 128

.Lconst_u8_ff:
    .byte 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
    .byte 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
    .byte 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
    .byte 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF

.Lconst_ramp_0_7:
    .long 0, 1, 2, 3, 4, 5, 6, 7

.Lconst_ramp_8_15:
    .long 8, 9, 10, 11, 12, 13, 14, 15

.Lconst_perm_0415:
    .long 0, 4, 1, 5, 0, 0, 0, 0

/* NV12 UV pair shuffle: [U0,V0,U1,V1] -> [U0,U1,V0,V1] per dword */
.Lshuf_uv_deinterleave:
    .byte 0, 2, 1, 3,  4, 6, 5, 7,  8, 10, 9, 11,  12, 14, 13, 15
    .byte 0, 2, 1, 3,  4, 6, 5, 7,  8, 10, 9, 11,  12, 14, 13, 15

/* Bayer14 16-pixel unpack:
 * Lane 0 holds src[0..15]  (g0 @ 0..6, g1 @ 7..13)
 * Lane 1 holds src[12..27] (g2 @ 2..8, g3 @ 9..15)
 */
.Lshuf_bayer14_g0_g2:
    /* Lane 0: p0..p3 from bytes 0..6 */
    .byte 0, 1, 0x80, 0x80,  1, 2, 3, 0x80,  3, 4, 5, 0x80,  5, 6, 0x80, 0x80
    /* Lane 1: p8..p11 from offsets 2..8 */
    .byte 2, 3, 0x80, 0x80,  3, 4, 5, 0x80,  5, 6, 7, 0x80,  7, 8, 0x80, 0x80

.Lshuf_bayer14_g1_g3:
    /* Lane 0: p4..p7 from bytes 7..13 */
    .byte 7, 8, 0x80, 0x80,  8, 9, 10, 0x80,  10, 11, 12, 0x80,  12, 13, 0x80, 0x80
    /* Lane 1: p12..p15 from offsets 9..15 */
    .byte 9, 10, 0x80, 0x80,  10, 11, 12, 0x80,  12, 13, 14, 0x80,  14, 15, 0x80, 0x80

.Lbayer14_shifts:
    .long 0, 6, 4, 2, 0, 6, 4, 2

.Lbayer14_mask_3fff:
    .long 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF, 0x3FFF

/* YYUV422 [Y0,Y1,Cb,Cr] -> 16-bit lane unpack shuffles */
.Lshuf_yyuv_y:
    .byte 0, 0x80, 1, 0x80, 4, 0x80, 5, 0x80,  8, 0x80, 9, 0x80, 12, 0x80, 13, 0x80
    .byte 0, 0x80, 1, 0x80, 4, 0x80, 5, 0x80,  8, 0x80, 9, 0x80, 12, 0x80, 13, 0x80

.Lshuf_yyuv_cb:
    .byte 2, 0x80, 2, 0x80, 6, 0x80, 6, 0x80,  10, 0x80, 10, 0x80, 14, 0x80, 14, 0x80
    .byte 2, 0x80, 2, 0x80, 6, 0x80, 6, 0x80,  10, 0x80, 10, 0x80, 14, 0x80, 14, 0x80

.Lshuf_yyuv_cr:
    .byte 3, 0x80, 3, 0x80, 7, 0x80, 7, 0x80,  11, 0x80, 11, 0x80, 15, 0x80, 15, 0x80
    .byte 3, 0x80, 3, 0x80, 7, 0x80, 7, 0x80,  11, 0x80, 11, 0x80, 15, 0x80, 15, 0x80

/* NV12 UV (16B duplicated into both 128-bit lanes) -> 16x int16 Cb / Cr */
.Lshuf_nv12_cb:
    .byte 0, 0x80, 0, 0x80, 2, 0x80, 2, 0x80,  4, 0x80, 4, 0x80, 6, 0x80, 6, 0x80
    .byte 8, 0x80, 8, 0x80, 10, 0x80, 10, 0x80, 12, 0x80, 12, 0x80, 14, 0x80, 14, 0x80

.Lshuf_nv12_cr:
    .byte 1, 0x80, 1, 0x80, 3, 0x80, 3, 0x80,  5, 0x80, 5, 0x80, 7, 0x80, 7, 0x80
    .byte 9, 0x80, 9, 0x80, 11, 0x80, 11, 0x80, 13, 0x80, 13, 0x80, 15, 0x80, 15, 0x80

/* BT.601 & BT.709 Q6 coefficients (int16 broadcast): [c_rv, c_gu, c_gv, c_bu] */
.Lbt601_rv:
    .word 90, 90, 90, 90, 90, 90, 90, 90, 90, 90, 90, 90, 90, 90, 90, 90
.Lbt601_gu:
    .word -22, -22, -22, -22, -22, -22, -22, -22, -22, -22, -22, -22, -22, -22, -22, -22
.Lbt601_gv:
    .word -46, -46, -46, -46, -46, -46, -46, -46, -46, -46, -46, -46, -46, -46, -46, -46
.Lbt601_bu:
    .word 113, 113, 113, 113, 113, 113, 113, 113, 113, 113, 113, 113, 113, 113, 113, 113

.Lbt709_rv:
    .word 101, 101, 101, 101, 101, 101, 101, 101, 101, 101, 101, 101, 101, 101, 101, 101
.Lbt709_gu:
    .word -12, -12, -12, -12, -12, -12, -12, -12, -12, -12, -12, -12, -12, -12, -12, -12
.Lbt709_gv:
    .word -30, -30, -30, -30, -30, -30, -30, -30, -30, -30, -30, -30, -30, -30, -30, -30
.Lbt709_bu:
    .word 119, 119, 119, 119, 119, 119, 119, 119, 119, 119, 119, 119, 119, 119, 119, 119

.section .text

/* ============================================================================
 * 1. fuji_isp_avx2_yyuv422_downscale_row
 *    void fuji_isp_avx2_yyuv422_downscale_row(
 *        const uint8_t* src_row0,   // rdi
 *        const uint8_t* src_row1,   // rsi
 *        uint8_t* dst_row,          // rdx
 *        int32_t dst_pairs,         // ecx
 *        const int32_t* x_pair_off  // r8
 *    );
 *    Processes 16 macropixels (32 pixels = 64B) per unrolled AVX2 iteration
 *    via hardware vpgatherdd + vpavgb (exact (a+b+1)>>1 vertical+horizontal
 *    decimation for UniResz0 102MP -> 1024x768 YYUV422 preview).
 * ============================================================================ */
.globl fuji_isp_avx2_yyuv422_downscale_row
.type fuji_isp_avx2_yyuv422_downscale_row, @function
.p2align 5
fuji_isp_avx2_yyuv422_downscale_row:
    test ecx, ecx
    jle .Lyyuv_ds_ret_early
    movsxd rcx, ecx
    xor r9, r9

    /* Unrolled 16-macropixel (32-pixel) AVX2 loop */
    lea r11, [rcx - 16]
    cmp r9, r11
    jg .Lyyuv_ds_loop8_check
.p2align 4
.Lyyuv_ds_loop16:
    vmovdqu ymm0, [r8 + r9*4]
    vmovdqu ymm4, [r8 + r9*4 + 32]
    vpcmpeqd ymm3, ymm3, ymm3
    vpgatherdd ymm1, [rdi + ymm0*1], ymm3
    vpcmpeqd ymm3, ymm3, ymm3
    vpgatherdd ymm2, [rsi + ymm0*1], ymm3
    vpavgb ymm1, ymm1, ymm2
    vmovdqu [rdx + r9*4], ymm1

    vpcmpeqd ymm3, ymm3, ymm3
    vpgatherdd ymm5, [rdi + ymm4*1], ymm3
    vpcmpeqd ymm3, ymm3, ymm3
    vpgatherdd ymm6, [rsi + ymm4*1], ymm3
    vpavgb ymm5, ymm5, ymm6
    vmovdqu [rdx + r9*4 + 32], ymm5

    add r9, 16
    cmp r9, r11
    jle .Lyyuv_ds_loop16

.Lyyuv_ds_loop8_check:
    lea r11, [rcx - 8]
    cmp r9, r11
    jg .Lyyuv_ds_tail_check
.Lyyuv_ds_loop8:
    vmovdqu ymm0, [r8 + r9*4]
    vpcmpeqd ymm3, ymm3, ymm3
    vpgatherdd ymm1, [rdi + ymm0*1], ymm3
    vpcmpeqd ymm3, ymm3, ymm3
    vpgatherdd ymm2, [rsi + ymm0*1], ymm3
    vpavgb ymm1, ymm1, ymm2
    vmovdqu [rdx + r9*4], ymm1
    add r9, 8
    cmp r9, r11
    jle .Lyyuv_ds_loop8

.Lyyuv_ds_tail_check:
    cmp r9, rcx
    jge .Lyyuv_ds_done
.Lyyuv_ds_tail:
    movsxd r10, dword ptr [r8 + r9*4]
    vmovd xmm1, dword ptr [rdi + r10]
    vmovd xmm2, dword ptr [rsi + r10]
    vpavgb xmm1, xmm1, xmm2
    vmovd dword ptr [rdx + r9*4], xmm1
    inc r9
    cmp r9, rcx
    jl .Lyyuv_ds_tail

.Lyyuv_ds_done:
    vzeroupper
.Lyyuv_ds_ret_early:
    ret
.size fuji_isp_avx2_yyuv422_downscale_row, .-fuji_isp_avx2_yyuv422_downscale_row

/* ============================================================================
 * 2. fuji_isp_avx2_nv12_scale_y_row
 *    void fuji_isp_avx2_nv12_scale_y_row(
 *        const uint8_t* src_y0,  // rdi
 *        const uint8_t* src_y1,  // rsi
 *        uint8_t* dst_y,         // rdx
 *        int32_t src_w,          // ecx
 *        int32_t dst_w,          // r8d
 *        int32_t wy_q7           // r9d (0..128)
 *    );
 *    AVX2 Q16.16 horizontal stepping + vpgatherdd + vpmaddubsw (Q6 horiz) +
 *    vpmullw (Q7 vert) bilinear scaler: 16 output Y pixels per iteration.
 * ============================================================================ */
.globl fuji_isp_avx2_nv12_scale_y_row
.type fuji_isp_avx2_nv12_scale_y_row, @function
.p2align 5
fuji_isp_avx2_nv12_scale_y_row:
    test ecx, ecx
    jle .Lnv12y_ret_early
    test r8d, r8d
    jle .Lnv12y_ret_early

    push rbx
    push r12
    push r13
    push r14

    mov r10, rdx            /* r10 = dst_y */
    mov r11d, ecx           /* r11d = src_w */
    mov r12d, r8d           /* r12d = dst_w */

    /* Clamp wy_q7 into [0, 128] */
    xor eax, eax
    cmp r9d, 0
    cmovl r9d, eax
    mov eax, 128
    cmp r9d, 128
    cmovg r9d, eax
    mov r13d, r9d           /* r13d = wy_q7 */

    /* Compute x_step = (dst_w > 1 && src_w > 1) ? (((src_w - 1) << 16) / (dst_w - 1)) : 0 */
    xor rbx, rbx
    cmp r12d, 1
    jle .Lnv12y_step_ready
    cmp r11d, 1
    jle .Lnv12y_step_ready
    lea eax, [r11d - 1]
    shl rax, 16
    lea ecx, [r12d - 1]
    xor edx, edx
    div rcx
    mov rbx, rax            /* rbx = x_step (Q16.16) */
.Lnv12y_step_ready:

    xor r14, r14            /* r14 = dx */
    xor r8, r8              /* r8 = cur_pos (Q16.16) */

    /* AVX2 gather loop requires src_w >= 4 and dst_w >= 16 */
    cmp r11d, 4
    jl .Lnv12y_tail_prep
    cmp r12d, 16
    jl .Lnv12y_tail_prep

    /* safe_pos_limit = (int64_t)(src_w - 3) << 16; guarantees x0+3 < src_w */
    lea eax, [r11d - 3]
    shl rax, 16             /* rax = safe_pos_limit */

    /* Precompute 15 * x_step in r9 */
    imul r9, rbx, 15

    /* Check if at least one 16-pixel chunk is safe */
    cmp r9, rax
    jge .Lnv12y_tail_prep

    /* Prepare AVX2 loop constants */
    vmovd xmm0, ebx
    vpbroadcastd ymm0, xmm0             /* ymm0 = x_step */
    vpmulld ymm14, ymm0, [rip + .Lconst_ramp_0_7]   /* pos_lo = [0..7]*x_step */
    vpmulld ymm15, ymm0, [rip + .Lconst_ramp_8_15]  /* pos_hi = [8..15]*x_step */
    vpslld ymm13, ymm0, 4               /* step16 = 16 * x_step */

    vmovdqa ymm12, [rip + .Lconst_u16_mask_ffff]
    vmovdqa ymm9,  [rip + .Lconst_u16_64]
    vmovdqa ymm8,  [rip + .Lconst_u16_32]
    vmovdqa ymm7,  [rip + .Lconst_u32_mask_3f]

    vmovd xmm1, r13d
    vpbroadcastw ymm11, xmm1            /* ymm11 = wy_q7 */
    mov ecx, 128
    sub ecx, r13d
    vmovd xmm1, ecx
    vpbroadcastw ymm10, xmm1            /* ymm10 = 128 - wy_q7 */

    lea ecx, [r12d - 16]                /* ecx = dst_w - 16 */

.p2align 4
.Lnv12y_loop16:
    /* Ensure cur_pos + 15*x_step < safe_pos_limit */
    lea rdx, [r8 + r9]
    cmp rdx, rax
    jge .Lnv12y_tail_prep

    vpsrld ymm0, ymm14, 16              /* x0[0..7] */
    vpsrld ymm1, ymm15, 16              /* x0[8..15] */

    /* Gather row 0 */
    vpcmpeqd ymm2, ymm2, ymm2
    vpgatherdd ymm3, [rdi + ymm0*1], ymm2
    vpcmpeqd ymm2, ymm2, ymm2
    vpgatherdd ymm4, [rdi + ymm1*1], ymm2
    vpand ymm3, ymm3, ymm12
    vpand ymm4, ymm4, ymm12
    vpackusdw ymm3, ymm3, ymm4          /* 16x [y00, y01] in packusdw lane order */

    /* Gather row 1 */
    vpcmpeqd ymm2, ymm2, ymm2
    vpgatherdd ymm5, [rsi + ymm0*1], ymm2
    vpcmpeqd ymm2, ymm2, ymm2
    vpgatherdd ymm6, [rsi + ymm1*1], ymm2
    vpand ymm5, ymm5, ymm12
    vpand ymm6, ymm6, ymm12
    vpackusdw ymm5, ymm5, ymm6          /* 16x [y10, y11] in packusdw lane order */

    /* Build 16x [64 - wx, wx] weights in matching packusdw lane order */
    vpsrld ymm0, ymm14, 10
    vpsrld ymm1, ymm15, 10
    vpand ymm0, ymm0, ymm7
    vpand ymm1, ymm1, ymm7
    vpackusdw ymm0, ymm0, ymm1          /* 16x wx (0..63) */
    vpsubw ymm1, ymm9, ymm0             /* 16x (64 - wx) */
    vpsllw ymm0, ymm0, 8
    vpor ymm0, ymm0, ymm1               /* 16x [64-wx, wx] signed bytes */

    /* Horizontal bilinear blend (Q6) */
    vpmaddubsw ymm3, ymm3, ymm0
    vpmaddubsw ymm5, ymm5, ymm0
    vpaddw ymm3, ymm3, ymm8
    vpaddw ymm5, ymm5, ymm8
    vpsrlw ymm3, ymm3, 6                /* h0 */
    vpsrlw ymm5, ymm5, 6                /* h1 */

    /* Vertical bilinear blend (Q7) */
    vpmullw ymm3, ymm3, ymm10
    vpmullw ymm5, ymm5, ymm11
    vpaddw ymm3, ymm3, ymm5
    vpaddw ymm3, ymm3, ymm9
    vpsrlw ymm3, ymm3, 7

    /* Pack & unscramble [0..3, 8..11 | 4..7, 12..15] -> [0..15] */
    vpackuswb ymm3, ymm3, ymm3
    vmovdqa ymm6, [rip + .Lconst_perm_0415]
    vpermd ymm3, ymm6, ymm3
    vmovdqu [r10 + r14], xmm3

    vpaddd ymm14, ymm14, ymm13
    vpaddd ymm15, ymm15, ymm13
    add r14, 16
    lea r8, [r8 + rbx*8]
    lea r8, [r8 + rbx*8]
    cmp r14d, ecx
    jle .Lnv12y_loop16

.Lnv12y_tail_prep:
    cmp r14d, r12d
    jge .Lnv12y_done
    lea r9d, [r11d - 1]                 /* r9d = src_w - 1 */
    mov ecx, 128
    sub ecx, r13d                       /* ecx = 128 - wy_q7 */

.Lnv12y_tail:
    mov rax, r8
    shr rax, 16                         /* x0 */
    cmp eax, r9d
    cmovg eax, r9d
    lea edx, [eax + 1]                  /* x1 = min(x0 + 1, src_w - 1) */
    cmp edx, r9d
    cmovg edx, r9d

    mov r11, r8
    shr r11, 10
    and r11d, 63                        /* wx */
    mov eax, eax
    movzx eax, byte ptr [rdi + rax]     /* y00 */
    movzx edx, byte ptr [rdi + rdx]     /* y01 */
    /* h0 = (y00 * (64 - wx) + y01 * wx + 32) >> 6 */
    sub edx, eax
    imul edx, r11d
    shl eax, 6
    add eax, edx
    add eax, 32
    sar eax, 6                          /* eax = h0 */

    /* Recompute x0, x1 for row 1 */
    push rax
    mov rax, r8
    shr rax, 16
    cmp eax, r9d
    cmovg eax, r9d
    lea edx, [eax + 1]
    cmp edx, r9d
    cmovg edx, r9d
    movzx eax, byte ptr [rsi + rax]     /* y10 */
    movzx edx, byte ptr [rsi + rdx]     /* y11 */
    sub edx, eax
    imul edx, r11d
    shl eax, 6
    add eax, edx
    add eax, 32
    sar eax, 6                          /* eax = h1 */
    pop rdx                             /* edx = h0 */

    imul edx, ecx                       /* h0 * (128 - wy) */
    imul eax, r13d                      /* h1 * wy */
    add eax, edx
    add eax, 64
    sar eax, 7
    mov byte ptr [r10 + r14], al

    add r8, rbx
    inc r14
    cmp r14d, r12d
    jl .Lnv12y_tail

.Lnv12y_done:
    vzeroupper
    pop r14
    pop r13
    pop r12
    pop rbx
.Lnv12y_ret_early:
    ret
.size fuji_isp_avx2_nv12_scale_y_row, .-fuji_isp_avx2_nv12_scale_y_row

/* ============================================================================
 * 3. fuji_isp_avx2_nv12_scale_uv_row
 *    void fuji_isp_avx2_nv12_scale_uv_row(
 *        const uint8_t* src_uv0, // rdi
 *        const uint8_t* src_uv1, // rsi
 *        uint8_t* dst_uv,        // rdx
 *        int32_t src_uv_pairs,   // ecx
 *        int32_t dst_uv_pairs,   // r8d
 *        int32_t wy_q7           // r9d (0..128)
 *    );
 *    Processes 8 UV pairs (16 bytes = 16 chroma-subsampled pixels) per AVX2
 *    iteration via scale-2 vpgatherdd + vpshufb + vpmaddubsw + vpmullw.
 * ============================================================================ */
.globl fuji_isp_avx2_nv12_scale_uv_row
.type fuji_isp_avx2_nv12_scale_uv_row, @function
.p2align 5
fuji_isp_avx2_nv12_scale_uv_row:
    test ecx, ecx
    jle .Lnv12uv_ret_early
    test r8d, r8d
    jle .Lnv12uv_ret_early

    push rbx
    push r12
    push r13
    push r14

    mov r10, rdx            /* r10 = dst_uv */
    mov r11d, ecx           /* r11d = src_uv_pairs */
    mov r12d, r8d           /* r12d = dst_uv_pairs */

    xor eax, eax
    cmp r9d, 0
    cmovl r9d, eax
    mov eax, 128
    cmp r9d, 128
    cmovg r9d, eax
    mov r13d, r9d           /* r13d = wy_q7 */

    xor rbx, rbx
    cmp r12d, 1
    jle .Lnv12uv_step_ready
    cmp r11d, 1
    jle .Lnv12uv_step_ready
    lea eax, [r11d - 1]
    shl rax, 16
    lea ecx, [r12d - 1]
    xor edx, edx
    div rcx
    mov rbx, rax            /* rbx = x_step */
.Lnv12uv_step_ready:

    xor r14, r14            /* r14 = dst pair idx */
    xor r8, r8              /* r8 = cur_pos */

    cmp r11d, 2
    jl .Lnv12uv_tail_prep
    cmp r12d, 8
    jl .Lnv12uv_tail_prep

    /* safe_pos_limit = (src_uv_pairs - 1) << 16 => x0 <= src_uv_pairs - 2 */
    lea eax, [r11d - 1]
    shl rax, 16
    imul r9, rbx, 7
    cmp r9, rax
    jge .Lnv12uv_tail_prep

    vmovd xmm0, ebx
    vpbroadcastd ymm0, xmm0
    vpmulld ymm14, ymm0, [rip + .Lconst_ramp_0_7]
    vpslld ymm13, ymm0, 3               /* step8 = 8 * x_step */

    vmovdqa ymm12, [rip + .Lshuf_uv_deinterleave]
    vmovdqa ymm9,  [rip + .Lconst_u16_64]
    vmovdqa ymm8,  [rip + .Lconst_u16_32]
    vmovdqa ymm7,  [rip + .Lconst_u32_mask_3f]
    vmovdqa ymm6,  [rip + .Lconst_u32_64]

    vmovd xmm1, r13d
    vpbroadcastw ymm11, xmm1            /* wy */
    mov ecx, 128
    sub ecx, r13d
    vmovd xmm1, ecx
    vpbroadcastw ymm10, xmm1            /* 128 - wy */

    lea ecx, [r12d - 8]

.p2align 4
.Lnv12uv_loop8:
    lea rdx, [r8 + r9]
    cmp rdx, rax
    jge .Lnv12uv_tail_prep

    vpsrld ymm0, ymm14, 16
    vpcmpeqd ymm2, ymm2, ymm2
    vpgatherdd ymm3, [rdi + ymm0*2], ymm2
    vpcmpeqd ymm2, ymm2, ymm2
    vpgatherdd ymm4, [rsi + ymm0*2], ymm2

    vpshufb ymm3, ymm3, ymm12           /* [U0,U1,V0,V1] */
    vpshufb ymm4, ymm4, ymm12

    /* Weights [64-wx, wx, 64-wx, wx] per dword */
    vpsrld ymm0, ymm14, 10
    vpand ymm0, ymm0, ymm7
    vpsubd ymm1, ymm6, ymm0             /* 64 - wx */
    vpslld ymm0, ymm0, 8                /* wx << 8 */
    vpor ymm0, ymm0, ymm1               /* [64-wx, wx, 0, 0] */
    vpslld ymm1, ymm0, 16
    vpor ymm0, ymm0, ymm1               /* [64-wx, wx, 64-wx, wx] */

    vpmaddubsw ymm3, ymm3, ymm0
    vpmaddubsw ymm4, ymm4, ymm0
    vpaddw ymm3, ymm3, ymm8
    vpaddw ymm4, ymm4, ymm8
    vpsrlw ymm3, ymm3, 6
    vpsrlw ymm4, ymm4, 6

    vpmullw ymm3, ymm3, ymm10
    vpmullw ymm4, ymm4, ymm11
    vpaddw ymm3, ymm3, ymm4
    vpaddw ymm3, ymm3, ymm9
    vpsrlw ymm3, ymm3, 7

    vpackuswb ymm3, ymm3, ymm3
    vpermq ymm3, ymm3, 0x08
    vmovdqu [r10 + r14*2], xmm3

    vpaddd ymm14, ymm14, ymm13
    add r14, 8
    lea r8, [r8 + rbx*8]
    cmp r14d, ecx
    jle .Lnv12uv_loop8

.Lnv12uv_tail_prep:
    cmp r14d, r12d
    jge .Lnv12uv_done
    lea r9d, [r11d - 1]                 /* max pair idx */
    mov ecx, 128
    sub ecx, r13d

.p2align 4
.Lnv12uv_tail_clean:
    /* Clean register-only scalar tail for UV pair r14 */
    mov rax, r8
    shr rax, 16
    cmp eax, r9d
    cmovg eax, r9d
    lea edx, [eax + 1]
    cmp edx, r9d
    cmovg edx, r9d
    shl eax, 1                          /* byte off 0 */
    shl edx, 1                          /* byte off 1 */
    mov r11, r8
    shr r11, 10
    and r11d, 63                        /* wx */

    /* Save byte offsets on stack */
    push rax
    push rdx

    /* U: row0 */
    movzx eax, byte ptr [rdi + rax]
    movzx edx, byte ptr [rdi + rdx]
    sub edx, eax
    imul edx, r11d
    shl eax, 6
    add eax, edx
    add eax, 32
    sar eax, 6
    imul eax, ecx                       /* hU0 * (128 - wy) */
    push rax

    /* U: row1 */
    mov rax, [rsp + 16]
    mov rdx, [rsp + 8]
    movzx eax, byte ptr [rsi + rax]
    movzx edx, byte ptr [rsi + rdx]
    sub edx, eax
    imul edx, r11d
    shl eax, 6
    add eax, edx
    add eax, 32
    sar eax, 6
    imul eax, r13d
    pop rdx
    add eax, edx
    add eax, 64
    sar eax, 7
    mov byte ptr [r10 + r14*2], al

    /* V: row0 */
    mov rax, [rsp + 8]
    mov rdx, [rsp]
    movzx eax, byte ptr [rdi + rax + 1]
    movzx edx, byte ptr [rdi + rdx + 1]
    sub edx, eax
    imul edx, r11d
    shl eax, 6
    add eax, edx
    add eax, 32
    sar eax, 6
    imul eax, ecx
    push rax

    /* V: row1 */
    mov rax, [rsp + 16]
    mov rdx, [rsp + 8]
    movzx eax, byte ptr [rsi + rax + 1]
    movzx edx, byte ptr [rsi + rdx + 1]
    sub edx, eax
    imul edx, r11d
    shl eax, 6
    add eax, edx
    add eax, 32
    sar eax, 6
    imul eax, r13d
    pop rdx
    add eax, edx
    add eax, 64
    sar eax, 7
    mov byte ptr [r10 + r14*2 + 1], al

    add rsp, 16

    add r8, rbx
    inc r14
    cmp r14d, r12d
    jl .Lnv12uv_tail_clean

.Lnv12uv_done:
    vzeroupper
    pop r14
    pop r13
    pop r12
    pop rbx
.Lnv12uv_ret_early:
    ret
.size fuji_isp_avx2_nv12_scale_uv_row, .-fuji_isp_avx2_nv12_scale_uv_row

/* ============================================================================
 * 4. fuji_isp_avx2_y0l2_unpack_to_nv12
 *    void fuji_isp_avx2_y0l2_unpack_to_nv12(
 *        const uint8_t* src_y0l2, // rdi (8B per 2x2 tile)
 *        uint8_t* dst_y0,         // rsi (even Y row)
 *        uint8_t* dst_y1,         // rdx (odd Y row)
 *        uint8_t* dst_uv,         // rcx (interleaved Cb,Cr row)
 *        int32_t tile_count       // r8d (width / 2)
 *    );
 *    Unpacks 8 Y0L2 tiles (16x2 = 32 pixels) per AVX2 iteration!
 * ============================================================================ */
.globl fuji_isp_avx2_y0l2_unpack_to_nv12
.type fuji_isp_avx2_y0l2_unpack_to_nv12, @function
.p2align 5
fuji_isp_avx2_y0l2_unpack_to_nv12:
    test r8d, r8d
    jle .Ly0l2_ret_early
    vmovdqa ymm15, [rip + .Lconst_u32_mask_ff]

    /* Unrolled 16-tile (32x2 = 64 px, 128B in -> 32B Y0, 32B Y1, 32B UV) loop */
    cmp r8d, 16
    jl .Ly0l2_loop8_check
.p2align 4
.Ly0l2_loop16:
    /* First 8 tiles -> xmm4 (Y0_lo), xmm6 (Y1_lo), xmm8 (UV_lo) */
    vmovdqu ymm0, [rdi]
    vmovdqu ymm1, [rdi + 32]
    vshufps ymm2, ymm0, ymm1, 0x88
    vshufps ymm3, ymm0, ymm1, 0xDD
    vpermq ymm2, ymm2, 0xD8
    vpermq ymm3, ymm3, 0xD8

    vpsrld ymm4, ymm2, 2
    vpand  ymm4, ymm4, ymm15
    vpsrld ymm5, ymm2, 22
    vpand  ymm5, ymm5, ymm15
    vpslld ymm5, ymm5, 8
    vpor   ymm4, ymm4, ymm5
    vpackusdw ymm4, ymm4, ymm4
    vpermq ymm4, ymm4, 0x08

    vpsrld ymm6, ymm3, 2
    vpand  ymm6, ymm6, ymm15
    vpsrld ymm7, ymm3, 22
    vpand  ymm7, ymm7, ymm15
    vpslld ymm7, ymm7, 8
    vpor   ymm6, ymm6, ymm7
    vpackusdw ymm6, ymm6, ymm6
    vpermq ymm6, ymm6, 0x08

    vpsrld ymm8, ymm2, 12
    vpand  ymm8, ymm8, ymm15
    vpsrld ymm9, ymm3, 12
    vpand  ymm9, ymm9, ymm15
    vpslld ymm9, ymm9, 8
    vpor   ymm8, ymm8, ymm9
    vpackusdw ymm8, ymm8, ymm8
    vpermq ymm8, ymm8, 0x08

    /* Next 8 tiles -> combine into 256-bit stores! */
    vmovdqu ymm0, [rdi + 64]
    vmovdqu ymm1, [rdi + 96]
    vshufps ymm2, ymm0, ymm1, 0x88
    vshufps ymm3, ymm0, ymm1, 0xDD
    vpermq ymm2, ymm2, 0xD8
    vpermq ymm3, ymm3, 0xD8

    vpsrld ymm10, ymm2, 2
    vpand  ymm10, ymm10, ymm15
    vpsrld ymm5, ymm2, 22
    vpand  ymm5, ymm5, ymm15
    vpslld ymm5, ymm5, 8
    vpor   ymm10, ymm10, ymm5
    vpackusdw ymm10, ymm10, ymm10
    vpermq ymm10, ymm10, 0x08
    vinserti128 ymm4, ymm4, xmm10, 1
    vmovdqu [rsi], ymm4

    vpsrld ymm11, ymm3, 2
    vpand  ymm11, ymm11, ymm15
    vpsrld ymm7, ymm3, 22
    vpand  ymm7, ymm7, ymm15
    vpslld ymm7, ymm7, 8
    vpor   ymm11, ymm11, ymm7
    vpackusdw ymm11, ymm11, ymm11
    vpermq ymm11, ymm11, 0x08
    vinserti128 ymm6, ymm6, xmm11, 1
    vmovdqu [rdx], ymm6

    vpsrld ymm12, ymm2, 12
    vpand  ymm12, ymm12, ymm15
    vpsrld ymm9, ymm3, 12
    vpand  ymm9, ymm9, ymm15
    vpslld ymm9, ymm9, 8
    vpor   ymm12, ymm12, ymm9
    vpackusdw ymm12, ymm12, ymm12
    vpermq ymm12, ymm12, 0x08
    vinserti128 ymm8, ymm8, xmm12, 1
    vmovdqu [rcx], ymm8

    add rdi, 128
    add rsi, 32
    add rdx, 32
    add rcx, 32
    sub r8d, 16
    cmp r8d, 16
    jge .Ly0l2_loop16

.Ly0l2_loop8_check:
    cmp r8d, 8
    jl .Ly0l2_tail_check
.p2align 4
.Ly0l2_loop8:
    vmovdqu ymm0, [rdi]
    vmovdqu ymm1, [rdi + 32]

    /* Deinterleave w0 (tiles 0..7) -> ymm2, w1 (tiles 0..7) -> ymm3 */
    vshufps ymm2, ymm0, ymm1, 0x88
    vshufps ymm3, ymm0, ymm1, 0xDD
    vpermq ymm2, ymm2, 0xD8
    vpermq ymm3, ymm3, 0xD8

    /* Even Y row: Y00 = (w0>>2)&0xFF, Y01 = (w0>>22)&0xFF */
    vpsrld ymm4, ymm2, 2
    vpand  ymm4, ymm4, ymm15
    vpsrld ymm5, ymm2, 22
    vpand  ymm5, ymm5, ymm15
    vpslld ymm5, ymm5, 8
    vpor   ymm4, ymm4, ymm5
    vpackusdw ymm4, ymm4, ymm4
    vpermq ymm4, ymm4, 0x08
    vmovdqu [rsi], xmm4

    /* Odd Y row: Y10 = (w1>>2)&0xFF, Y11 = (w1>>22)&0xFF */
    vpsrld ymm6, ymm3, 2
    vpand  ymm6, ymm6, ymm15
    vpsrld ymm7, ymm3, 22
    vpand  ymm7, ymm7, ymm15
    vpslld ymm7, ymm7, 8
    vpor   ymm6, ymm6, ymm7
    vpackusdw ymm6, ymm6, ymm6
    vpermq ymm6, ymm6, 0x08
    vmovdqu [rdx], xmm6

    /* UV row: Cb = (w0>>12)&0xFF, Cr = (w1>>12)&0xFF */
    vpsrld ymm8, ymm2, 12
    vpand  ymm8, ymm8, ymm15
    vpsrld ymm9, ymm3, 12
    vpand  ymm9, ymm9, ymm15
    vpslld ymm9, ymm9, 8
    vpor   ymm8, ymm8, ymm9
    vpackusdw ymm8, ymm8, ymm8
    vpermq ymm8, ymm8, 0x08
    vmovdqu [rcx], xmm8

    add rdi, 64
    add rsi, 16
    add rdx, 16
    add rcx, 16
    sub r8d, 8
    cmp r8d, 8
    jge .Ly0l2_loop8

.Ly0l2_tail_check:
    test r8d, r8d
    jle .Ly0l2_done
.Ly0l2_tail:
    mov eax, dword ptr [rdi]
    mov r9d, dword ptr [rdi + 4]

    mov r10d, eax
    shr r10d, 2
    mov byte ptr [rsi], r10b
    mov r10d, eax
    shr r10d, 22
    mov byte ptr [rsi + 1], r10b

    mov r10d, r9d
    shr r10d, 2
    mov byte ptr [rdx], r10b
    mov r10d, r9d
    shr r10d, 22
    mov byte ptr [rdx + 1], r10b

    shr eax, 12
    mov byte ptr [rcx], al
    shr r9d, 12
    mov byte ptr [rcx + 1], r9b

    add rdi, 8
    add rsi, 2
    add rdx, 2
    add rcx, 2
    dec r8d
    jnz .Ly0l2_tail

.Ly0l2_done:
    vzeroupper
.Ly0l2_ret_early:
    ret
.size fuji_isp_avx2_y0l2_unpack_to_nv12, .-fuji_isp_avx2_y0l2_unpack_to_nv12

/* ============================================================================
 * 5. fuji_isp_avx2_bayer14_unpack
 *    void fuji_isp_avx2_bayer14_unpack(
 *        const uint8_t* src_packed14, // rdi (14-bit LE packed: 7B per 4 px)
 *        uint16_t* dst_u16,           // rsi (unpacked 14-bit ADU in uint16_t)
 *        int32_t pixel_count          // edx
 *    );
 *    Unpacks 16 packed 14-bit IMX461 Bayer pixels (28B -> 32B) per AVX2 iter
 *    in 11 instructions with zero overread past the 28-byte block!
 * ============================================================================ */
.globl fuji_isp_avx2_bayer14_unpack
.type fuji_isp_avx2_bayer14_unpack, @function
.p2align 5
fuji_isp_avx2_bayer14_unpack:
    test edx, edx
    jle .Lbayer14_ret_early

    vmovdqa ymm12, [rip + .Lshuf_bayer14_g0_g2]
    vmovdqa ymm13, [rip + .Lshuf_bayer14_g1_g3]
    vmovdqa ymm14, [rip + .Lbayer14_shifts]
    vmovdqa ymm15, [rip + .Lbayer14_mask_3fff]

    cmp edx, 32
    jl .Lbayer14_loop16_check

    /* Use non-temporal streaming stores for large aligned frames (>= 65536 px) to eliminate DRAM RFO */
    cmp edx, 65536
    jl .Lbayer14_loop32
    test rsi, 31
    jnz .Lbayer14_loop32
.p2align 4
.Lbayer14_loop32_nt:
    vmovdqu xmm0, [rdi]
    vmovdqu xmm1, [rdi + 12]
    vinserti128 ymm0, ymm0, xmm1, 1
    vmovdqu xmm4, [rdi + 28]
    vmovdqu xmm5, [rdi + 40]
    vinserti128 ymm4, ymm4, xmm5, 1

    vpshufb ymm2, ymm0, ymm12
    vpshufb ymm3, ymm0, ymm13
    vpshufb ymm6, ymm4, ymm12
    vpshufb ymm7, ymm4, ymm13

    vpsrlvd ymm2, ymm2, ymm14
    vpsrlvd ymm3, ymm3, ymm14
    vpsrlvd ymm6, ymm6, ymm14
    vpsrlvd ymm7, ymm7, ymm14

    vpand ymm2, ymm2, ymm15
    vpand ymm3, ymm3, ymm15
    vpand ymm6, ymm6, ymm15
    vpand ymm7, ymm7, ymm15

    vpackusdw ymm2, ymm2, ymm3
    vpackusdw ymm6, ymm6, ymm7
    vmovntdq [rsi], ymm2
    vmovntdq [rsi + 32], ymm6

    add rdi, 56
    add rsi, 64
    sub edx, 32
    cmp edx, 32
    jge .Lbayer14_loop32_nt
    sfence
    jmp .Lbayer14_loop16_check

.p2align 4
.Lbayer14_loop32:
    vmovdqu xmm0, [rdi]
    vmovdqu xmm1, [rdi + 12]
    vinserti128 ymm0, ymm0, xmm1, 1
    vmovdqu xmm4, [rdi + 28]
    vmovdqu xmm5, [rdi + 40]
    vinserti128 ymm4, ymm4, xmm5, 1

    vpshufb ymm2, ymm0, ymm12
    vpshufb ymm3, ymm0, ymm13
    vpshufb ymm6, ymm4, ymm12
    vpshufb ymm7, ymm4, ymm13

    vpsrlvd ymm2, ymm2, ymm14
    vpsrlvd ymm3, ymm3, ymm14
    vpsrlvd ymm6, ymm6, ymm14
    vpsrlvd ymm7, ymm7, ymm14

    vpand ymm2, ymm2, ymm15
    vpand ymm3, ymm3, ymm15
    vpand ymm6, ymm6, ymm15
    vpand ymm7, ymm7, ymm15

    vpackusdw ymm2, ymm2, ymm3
    vpackusdw ymm6, ymm6, ymm7
    vmovdqu [rsi], ymm2
    vmovdqu [rsi + 32], ymm6

    add rdi, 56
    add rsi, 64
    sub edx, 32
    cmp edx, 32
    jge .Lbayer14_loop32

.Lbayer14_loop16_check:
    cmp edx, 16
    jl .Lbayer14_tail4_check
.p2align 4
.Lbayer14_loop16:
    vmovdqu xmm0, [rdi]                 /* bytes 0..15 */
    vmovdqu xmm1, [rdi + 12]            /* bytes 12..27 (zero overread!) */
    vinserti128 ymm0, ymm0, xmm1, 1
    vpshufb ymm2, ymm0, ymm12           /* [p0..p3 | p8..p11] */
    vpshufb ymm3, ymm0, ymm13           /* [p4..p7 | p12..p15] */
    vpsrlvd ymm2, ymm2, ymm14
    vpsrlvd ymm3, ymm3, ymm14
    vpand ymm2, ymm2, ymm15
    vpand ymm3, ymm3, ymm15
    vpackusdw ymm2, ymm2, ymm3          /* [p0..p7 | p8..p15] linear! */
    vmovdqu [rsi], ymm2

    add rdi, 28
    add rsi, 32
    sub edx, 16
    cmp edx, 16
    jge .Lbayer14_loop16

.Lbayer14_tail4_check:
    cmp edx, 4
    jl .Lbayer14_tail1_check
.Lbayer14_tail4:
    /* Unpack 4 pixels from 7 bytes */
    movzx eax, word ptr [rdi]
    and eax, 0x3FFF
    mov word ptr [rsi], ax

    mov eax, dword ptr [rdi + 1]
    shr eax, 6
    and eax, 0x3FFF
    mov word ptr [rsi + 2], ax

    mov eax, dword ptr [rdi + 3]
    shr eax, 4
    and eax, 0x3FFF
    mov word ptr [rsi + 4], ax

    movzx eax, word ptr [rdi + 5]
    shr eax, 2
    and eax, 0x3FFF
    mov word ptr [rsi + 6], ax

    add rdi, 7
    add rsi, 8
    sub edx, 4
    cmp edx, 4
    jge .Lbayer14_tail4

.Lbayer14_tail1_check:
    test edx, edx
    jle .Lbayer14_done
    /* Remaining 1..3 pixels from partial 7-byte group (bit offsets 0, 14, 28) */
    movzx eax, byte ptr [rdi]
    movzx ecx, byte ptr [rdi + 1]
    shl ecx, 8
    or eax, ecx
    and eax, 0x3FFF
    mov word ptr [rsi], ax
    dec edx
    jz .Lbayer14_done

    movzx eax, byte ptr [rdi + 1]
    shr eax, 6
    movzx ecx, byte ptr [rdi + 2]
    shl ecx, 2
    or eax, ecx
    movzx ecx, byte ptr [rdi + 3]
    shl ecx, 10
    or eax, ecx
    and eax, 0x3FFF
    mov word ptr [rsi + 2], ax
    dec edx
    jz .Lbayer14_done

    movzx eax, byte ptr [rdi + 3]
    shr eax, 4
    movzx ecx, byte ptr [rdi + 4]
    shl ecx, 4
    or eax, ecx
    movzx ecx, byte ptr [rdi + 5]
    shl ecx, 12
    or eax, ecx
    and eax, 0x3FFF
    mov word ptr [rsi + 4], ax

.Lbayer14_done:
    vzeroupper
.Lbayer14_ret_early:
    ret
.size fuji_isp_avx2_bayer14_unpack, .-fuji_isp_avx2_bayer14_unpack

/* ============================================================================
 * 6. fuji_isp_avx2_yyuv422_to_xrgb8888
 *    void fuji_isp_avx2_yyuv422_to_xrgb8888(
 *        const uint8_t* src_yyuv, // rdi ([Y0,Y1,Cb,Cr,...])
 *        uint32_t* dst_xrgb,      // rsi (0xFFRRGGBB LE = [B,G,R,0xFF])
 *        int32_t pixel_count,     // edx (even)
 *        int32_t bt709            // ecx (0=BT.601, 1=BT.709)
 *    );
 *    Vectorized Q6 integer fixed-point YUV->XRGB8888: 16 pixels per iteration
 *    with saturating vpackuswb (0-LSB exact across all 16.7M YCbCr triples).
 * ============================================================================ */
.globl fuji_isp_avx2_yyuv422_to_xrgb8888
.type fuji_isp_avx2_yyuv422_to_xrgb8888, @function
.p2align 5
fuji_isp_avx2_yyuv422_to_xrgb8888:
    test edx, edx
    jle .Lyyuv_rgb_ret_early

    test ecx, ecx
    jnz .Lyyuv_rgb_load709
    vmovdqa ymm12, [rip + .Lbt601_rv]
    vmovdqa ymm13, [rip + .Lbt601_gu]
    vmovdqa ymm14, [rip + .Lbt601_gv]
    vmovdqa ymm15, [rip + .Lbt601_bu]
    mov r8d, 90
    mov r9d, -22
    mov r10d, -46
    mov r11d, 113
    jmp .Lyyuv_rgb_ready
.Lyyuv_rgb_load709:
    vmovdqa ymm12, [rip + .Lbt709_rv]
    vmovdqa ymm13, [rip + .Lbt709_gu]
    vmovdqa ymm14, [rip + .Lbt709_gv]
    vmovdqa ymm15, [rip + .Lbt709_bu]
    mov r8d, 101
    mov r9d, -12
    mov r10d, -30
    mov r11d, 119
.Lyyuv_rgb_ready:
    vmovdqa ymm9,  [rip + .Lconst_u16_128]
    vmovdqa ymm10, [rip + .Lconst_u16_32]
    vmovdqa ymm11, [rip + .Lconst_u8_ff]

    cmp edx, 16
    jl .Lyyuv_rgb_tail_check
.p2align 4
.Lyyuv_rgb_loop16:
    vmovdqu ymm0, [rdi]                 /* 32B = 8 macropixels = 16 pixels */
    vpshufb ymm1, ymm0, [rip + .Lshuf_yyuv_y]
    vpshufb ymm2, ymm0, [rip + .Lshuf_yyuv_cb]
    vpshufb ymm3, ymm0, [rip + .Lshuf_yyuv_cr]

    vpsllw ymm1, ymm1, 6
    vpaddw ymm1, ymm1, ymm10            /* Y64 = (Y << 6) + 32 */
    vpsubw ymm2, ymm2, ymm9             /* d = Cb - 128 */
    vpsubw ymm3, ymm3, ymm9             /* e = Cr - 128 */

    /* R = (Y64 + e * c_rv) >> 6 */
    vpmullw ymm4, ymm3, ymm12
    vpaddw ymm4, ymm4, ymm1
    vpsraw ymm4, ymm4, 6

    /* G = (Y64 + d * c_gu + e * c_gv) >> 6 */
    vpmullw ymm5, ymm2, ymm13
    vpmullw ymm6, ymm3, ymm14
    vpaddw ymm5, ymm5, ymm6
    vpaddw ymm5, ymm5, ymm1
    vpsraw ymm5, ymm5, 6

    /* B = (Y64 + d * c_bu) >> 6 */
    vpmullw ymm6, ymm2, ymm15
    vpaddw ymm6, ymm6, ymm1
    vpsraw ymm6, ymm6, 6

    /* Saturate to u8 [0..255] & interleave [B, G, R, 0xFF] */
    vpackuswb ymm6, ymm6, ymm6          /* B0..7 | B8..15 */
    vpackuswb ymm5, ymm5, ymm5          /* G0..7 | G8..15 */
    vpackuswb ymm4, ymm4, ymm4          /* R0..7 | R8..15 */

    vpunpcklbw ymm7, ymm6, ymm5         /* [B,G] pairs */
    vpunpcklbw ymm8, ymm4, ymm11        /* [R,FF] pairs */
    vpunpcklwd ymm0, ymm7, ymm8         /* px[0..3] | px[8..11] */
    vpunpckhwd ymm1, ymm7, ymm8         /* px[4..7] | px[12..15] */
    vperm2i128 ymm2, ymm0, ymm1, 0x20   /* px[0..7] */
    vperm2i128 ymm3, ymm0, ymm1, 0x31   /* px[8..15] */

    vmovdqu [rsi], ymm2
    vmovdqu [rsi + 32], ymm3

    add rdi, 32
    add rsi, 64
    sub edx, 16
    cmp edx, 16
    jge .Lyyuv_rgb_loop16

.Lyyuv_rgb_tail_check:
    cmp edx, 2
    jl .Lyyuv_rgb_done
    push rbx
    push r12
    push r13
.Lyyuv_rgb_tail2:
    movzx eax, byte ptr [rdi + 2]       /* Cb */
    sub eax, 128                        /* d */
    movzx ecx, byte ptr [rdi + 3]       /* Cr */
    sub ecx, 128                        /* e */

    /* Precompute chroma deltas: r_d=e*r8d, g_d=d*r9d+e*r10d, b_d=d*r11d */
    mov ebx, ecx
    imul ebx, r8d                       /* r_d */
    mov r12d, eax
    imul r12d, r9d
    imul ecx, r10d
    add r12d, ecx                       /* g_d */
    mov r13d, eax
    imul r13d, r11d                     /* b_d */

    /* Pixel 0 (Y0) */
    movzx eax, byte ptr [rdi]
    shl eax, 6
    add eax, 32
    /* R */
    lea ecx, [eax + ebx]
    sar ecx, 6
    cmp ecx, 0
    jge 1f
    xor ecx, ecx
1:  cmp ecx, 255
    jle 2f
    mov ecx, 255
2:  shl ecx, 16
    or ecx, 0xFF000000
    /* G */
    push rcx
    lea ecx, [eax + r12d]
    sar ecx, 6
    cmp ecx, 0
    jge 3f
    xor ecx, ecx
3:  cmp ecx, 255
    jle 4f
    mov ecx, 255
4:  shl ecx, 8
    or [rsp], rcx
    /* B */
    lea ecx, [eax + r13d]
    sar ecx, 6
    cmp ecx, 0
    jge 5f
    xor ecx, ecx
5:  cmp ecx, 255
    jle 6f
    mov ecx, 255
6:  pop rax
    or eax, ecx
    mov dword ptr [rsi], eax

    /* Pixel 1 (Y1) */
    movzx eax, byte ptr [rdi + 1]
    shl eax, 6
    add eax, 32
    lea ecx, [eax + ebx]
    sar ecx, 6
    cmp ecx, 0
    jge 1f
    xor ecx, ecx
1:  cmp ecx, 255
    jle 2f
    mov ecx, 255
2:  shl ecx, 16
    or ecx, 0xFF000000
    push rcx
    lea ecx, [eax + r12d]
    sar ecx, 6
    cmp ecx, 0
    jge 3f
    xor ecx, ecx
3:  cmp ecx, 255
    jle 4f
    mov ecx, 255
4:  shl ecx, 8
    or [rsp], rcx
    lea ecx, [eax + r13d]
    sar ecx, 6
    cmp ecx, 0
    jge 5f
    xor ecx, ecx
5:  cmp ecx, 255
    jle 6f
    mov ecx, 255
6:  pop rax
    or eax, ecx
    mov dword ptr [rsi + 4], eax

    add rdi, 4
    add rsi, 8
    sub edx, 2
    cmp edx, 2
    jge .Lyyuv_rgb_tail2

    pop r13
    pop r12
    pop rbx

.Lyyuv_rgb_done:
    vzeroupper
.Lyyuv_rgb_ret_early:
    ret
.size fuji_isp_avx2_yyuv422_to_xrgb8888, .-fuji_isp_avx2_yyuv422_to_xrgb8888

/* ============================================================================
 * 7. fuji_isp_avx2_nv12_to_xrgb8888
 *    void fuji_isp_avx2_nv12_to_xrgb8888(
 *        const uint8_t* src_y,   // rdi (Y row)
 *        const uint8_t* src_uv,  // rsi (interleaved [Cb,Cr,...] row)
 *        uint32_t* dst_xrgb,     // rdx (0xFFRRGGBB LE = [B,G,R,0xFF])
 *        int32_t pixel_count,    // ecx
 *        int32_t bt709           // r8d (0=BT.601, 1=BT.709)
 *    );
 *    Vectorized Q6 integer fixed-point NV12->XRGB8888: 16 pixels per iteration
 *    with vpmovzxbw + vpshufb + saturating vpackuswb.
 * ============================================================================ */
.globl fuji_isp_avx2_nv12_to_xrgb8888
.type fuji_isp_avx2_nv12_to_xrgb8888, @function
.p2align 5
fuji_isp_avx2_nv12_to_xrgb8888:
    test ecx, ecx
    jle .Lnv12_rgb_ret_early

    test r8d, r8d
    jnz .Lnv12_rgb_load709
    vmovdqa ymm12, [rip + .Lbt601_rv]
    vmovdqa ymm13, [rip + .Lbt601_gu]
    vmovdqa ymm14, [rip + .Lbt601_gv]
    vmovdqa ymm15, [rip + .Lbt601_bu]
    mov r8d, 90
    mov r9d, -22
    mov r10d, -46
    mov r11d, 113
    jmp .Lnv12_rgb_ready
.Lnv12_rgb_load709:
    vmovdqa ymm12, [rip + .Lbt709_rv]
    vmovdqa ymm13, [rip + .Lbt709_gu]
    vmovdqa ymm14, [rip + .Lbt709_gv]
    vmovdqa ymm15, [rip + .Lbt709_bu]
    mov r8d, 101
    mov r9d, -12
    mov r10d, -30
    mov r11d, 119
.Lnv12_rgb_ready:
    vmovdqa ymm9,  [rip + .Lconst_u16_128]
    vmovdqa ymm10, [rip + .Lconst_u16_32]
    vmovdqa ymm11, [rip + .Lconst_u8_ff]

    cmp ecx, 16
    jl .Lnv12_rgb_tail_check
.p2align 4
.Lnv12_rgb_loop16:
    vpmovzxbw ymm1, [rdi]               /* 16x uint16 Y */
    vmovdqu xmm0, [rsi]                 /* 16B = 8x [Cb, Cr] */
    vinserti128 ymm0, ymm0, xmm0, 1     /* duplicate into both 128-bit lanes */
    vpshufb ymm2, ymm0, [rip + .Lshuf_nv12_cb]
    vpshufb ymm3, ymm0, [rip + .Lshuf_nv12_cr]

    vpsllw ymm1, ymm1, 6
    vpaddw ymm1, ymm1, ymm10            /* Y64 = (Y << 6) + 32 */
    vpsubw ymm2, ymm2, ymm9             /* d = Cb - 128 */
    vpsubw ymm3, ymm3, ymm9             /* e = Cr - 128 */

    vpmullw ymm4, ymm3, ymm12
    vpaddw ymm4, ymm4, ymm1
    vpsraw ymm4, ymm4, 6                /* R */

    vpmullw ymm5, ymm2, ymm13
    vpmullw ymm6, ymm3, ymm14
    vpaddw ymm5, ymm5, ymm6
    vpaddw ymm5, ymm5, ymm1
    vpsraw ymm5, ymm5, 6                /* G */

    vpmullw ymm6, ymm2, ymm15
    vpaddw ymm6, ymm6, ymm1
    vpsraw ymm6, ymm6, 6                /* B */

    vpackuswb ymm6, ymm6, ymm6
    vpackuswb ymm5, ymm5, ymm5
    vpackuswb ymm4, ymm4, ymm4

    vpunpcklbw ymm7, ymm6, ymm5
    vpunpcklbw ymm8, ymm4, ymm11
    vpunpcklwd ymm0, ymm7, ymm8
    vpunpckhwd ymm1, ymm7, ymm8
    vperm2i128 ymm2, ymm0, ymm1, 0x20
    vperm2i128 ymm3, ymm0, ymm1, 0x31

    vmovdqu [rdx], ymm2
    vmovdqu [rdx + 32], ymm3

    add rdi, 16
    add rsi, 16
    add rdx, 64
    sub ecx, 16
    cmp ecx, 16
    jge .Lnv12_rgb_loop16

.Lnv12_rgb_tail_check:
    test ecx, ecx
    jle .Lnv12_rgb_done
    push rbx
    push r12
    push r13
    push r14
    mov r14d, ecx                       /* remaining pixels */
    xor ebx, ebx                        /* pixel idx in tail */
.Lnv12_rgb_tail1:
    mov eax, ebx
    and eax, -2                         /* uv byte off = (i & ~1) */
    movzx r12d, byte ptr [rsi + rax]    /* Cb */
    sub r12d, 128                       /* d */
    movzx r13d, byte ptr [rsi + rax + 1] /* Cr */
    sub r13d, 128                       /* e */

    movzx eax, byte ptr [rdi + rbx]     /* Y */
    shl eax, 6
    add eax, 32

    /* R */
    mov ecx, r13d
    imul ecx, r8d
    add ecx, eax
    sar ecx, 6
    cmp ecx, 0
    jge 1f
    xor ecx, ecx
1:  cmp ecx, 255
    jle 2f
    mov ecx, 255
2:  shl ecx, 16
    or ecx, 0xFF000000
    push rcx

    /* G */
    mov ecx, r12d
    imul ecx, r9d
    push rax
    mov eax, r13d
    imul eax, r10d
    add ecx, eax
    pop rax
    add ecx, eax
    sar ecx, 6
    cmp ecx, 0
    jge 3f
    xor ecx, ecx
3:  cmp ecx, 255
    jle 4f
    mov ecx, 255
4:  shl ecx, 8
    or [rsp], rcx

    /* B */
    mov ecx, r12d
    imul ecx, r11d
    add ecx, eax
    sar ecx, 6
    cmp ecx, 0
    jge 5f
    xor ecx, ecx
5:  cmp ecx, 255
    jle 6f
    mov ecx, 255
6:  pop rax
    or eax, ecx
    mov dword ptr [rdx + rbx*4], eax

    inc ebx
    cmp ebx, r14d
    jl .Lnv12_rgb_tail1

    pop r14
    pop r13
    pop r12
    pop rbx

.Lnv12_rgb_done:
    vzeroupper
.Lnv12_rgb_ret_early:
    ret
.size fuji_isp_avx2_nv12_to_xrgb8888, .-fuji_isp_avx2_nv12_to_xrgb8888

.section .note.GNU-stack,"",@progbits
