#ifndef FUJI_AVX2_ASM_H
#define FUJI_AVX2_ASM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Hand-written System V AMD64 x86-64 AVX2/BMI2 memory & TLB maintenance kernels.
 * - 100% aligned & unaligned safe on all inputs and edge sizes.
 * - Every kernel executes vzeroupper before returning to avoid AVX->SSE transition penalties.
 * - Large fills/copies (>= 256 KiB) align destination to 32 bytes and use non-temporal
 *   streaming stores (vmovntdq + sfence) to preserve L1/L2/L3 cache residency.
 */

/* Zero `count` uint64_t entries (4x32B = 128 B/iter; NT stores for >= 256 KiB). */
void fuji_avx2_tlb_flush_all_u64(uint64_t* entries, size_t count);

/* Branchless masked ASID invalidation across 4 entries/vector using vpand + vpcmpeqq + vpandn.
 * For every index i in [0, count) where (tags[i] & asid_mask) == asid_match:
 *   tags[i] = 0;
 *   if (vals != NULL) vals[i] = 0; */
void fuji_avx2_tlb_flush_asid(uint64_t* tags, uint64_t* vals, size_t count,
                              uint64_t asid_mask, uint64_t asid_match);

/* High-bandwidth 4x32B (128 B/iter) AVX2 memcpy with NT stores for >= 256 KiB bursts. */
void* fuji_avx2_memcpy(void* dst, const void* src, size_t n);

/* High-bandwidth 4x32B (128 B/iter) 32-bit word fill with NT stores for >= 256 KiB bursts. */
void* fuji_avx2_memset32(void* dst, uint32_t val, size_t count);

/* Strided 2D block copy (e.g. DMA / framebuffer / tile copy) using 128 B/iter AVX2 rows. */
void fuji_avx2_copy2d(void* dst, size_t dst_stride, const void* src, size_t src_stride,
                      size_t row_bytes, size_t rows);

/* Fast equality check using 4x32B vpcmpeqb + vpand + vpmovmskb. Returns 1 if equal, 0 otherwise. */
int fuji_avx2_memeq(const void* a, const void* b, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* FUJI_AVX2_ASM_H */
