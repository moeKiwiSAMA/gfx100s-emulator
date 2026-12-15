/*
 * fuji_isp_simd.h - Native multi-threaded AVX-512 / AVX2+FMA / SSE2 / Scalar
 * CPU ISP Demosaic (+ WB Gain + 3x3 CCM + 16x16x16 3D FilmSim LUT + Tone LUT
 * + UYVY422/YYUV422/NV16/NV12 + 5-tap HPF Focus Peaking + 256-bin YRGB
 * Histogram + AF Contrast) and Heavy Spatial Optical Filter Kernels
 * (Black Mist, UV Cheap/Ghost/Glare/Softness, Star Cross-Screen).
 *
 * Zero external runtime dependencies:
 * - Linux:   glibc + libpthread + libm
 * - Windows: KERNEL32.dll + msvcrt.dll ONLY (native Win32 threads/condvars)
 */

#ifndef FUJI_ISP_SIMD_H
#define FUJI_ISP_SIMD_H

#include <stdint.h>

#if defined(_WIN32) || defined(__CYGWIN__)
#define FUJI_ISP_SIMD_EXPORT __declspec(dllexport)
#else
#define FUJI_ISP_SIMD_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FUJI_ISP_SIMD_ABI_VERSION 1

#define FUJI_ISP_SIMD_SCALAR 0
#define FUJI_ISP_SIMD_SSE2   1
#define FUJI_ISP_SIMD_AVX2   2
#define FUJI_ISP_SIMD_AVX512 3

/* Bitmask values for cfg[15] (flags) in fuji_isp_demosaic_yuv_mt */
#define FUJI_ISP_FLAG_HAS_CCM     (1 << 0)
#define FUJI_ISP_FLAG_HAS_YUV_MAT (1 << 1)
#define FUJI_ISP_FLAG_MONO_MODE   (1 << 2)
#define FUJI_ISP_FLAG_PEAKING     (1 << 3)
#define FUJI_ISP_FLAG_HAS_LUT3D   (1 << 4)
#define FUJI_ISP_FLAG_YYUV422     (1 << 5)
#define FUJI_ISP_FLAG_AF_CONTRAST (1 << 6)
/* Optional 12-bit optical black level pedestal packed in cfg[15] bits [27:16] (0..4094).
 * When > 0 on 16-bit Bayer input, demosaiced 12-bit RGB is black-subtracted and white-normalized
 * to [0..4095] before WB gain, CCM, and 1D Tone LUT. Zero preserves bit-exact legacy behavior. */
#define FUJI_ISP_FLAG_BLACK_LEVEL_SHIFT 16
#define FUJI_ISP_FLAG_BLACK_LEVEL_MASK  0x0FFF0000

/* Returns FUJI_ISP_SIMD_ABI_VERSION (1). */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_simd_abi_version(void);

/* Returns active runtime SIMD tier (0=Scalar, 1=SSE2, 2=AVX2, 3=AVX-512). */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_simd_level(void);

/* Returns static NUL-terminated backend label (e.g. "avx512-mt", "avx2-mt", "sse2-mt", "scalar-mt"). */
FUJI_ISP_SIMD_EXPORT const char* fuji_isp_simd_backend_name(void);

/* Returns default worker thread count used when threads == 0. */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_simd_default_threads(void);

/* Returns 1 if runtime SSE4.1 SIMD tier is enabled (0 otherwise). */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_simd_has_sse41(void);

/*
 * Multi-threaded SIMD Bayer RGGB -> YUV ISP pipeline.
 *
 * cfg[0..19]:
 *   [0]  src_w            Bayer input width (>= 2)
 *   [1]  src_h            Bayer input height (>= 2)
 *   [2]  is_16bit         1 = 16-bit LE (>>4 to 12-bit), 0 = 8-bit
 *   [3]  dst_w            Output width (>= 2, even)
 *   [4]  dst_h            Output height (>= 1)
 *   [5]  stride           Row stride in bytes
 *   [6]  is_semi_planar   1 = NV16/NV12 (y_or_uyvy_dst + uv_dst), 0 = packed UYVY422/YYUV422
 *   [7]  is_nv12          1 = NV12 4:2:0 (when is_semi_planar=1), 0 = NV16 4:2:2
 *   [8]  off_x            Active destination X offset
 *   [9]  off_y            Active destination Y offset
 *   [10] fit_w            Active destination width
 *   [11] fit_h            Active destination height
 *   [12] gain_r           Q10 red gain (1024 = 1.0x)
 *   [13] gain_g           Q10 green gain (1024 = 1.0x)
 *   [14] gain_b           Q10 blue gain (1024 = 1.0x)
 *   [15] flags            Bitmask of FUJI_ISP_FLAG_*
 *   [16] yuv_shift        Right-shift for custom yuv_mat (typically 10)
 *   [17] peaking_thr      Effective 5-tap HPF peaking threshold
 *   [18] peaking_packed   hiY | (hiCb << 8) | (hiCr << 16)
 *   [19] threads          0 = auto, 1 = single-threaded, >1 = max threads
 *
 * lut3d_16 (optional, NULL if unused):
 *   16 * 16 * 16 * 3 float32 entries in [0.0f, 1.0f], Adobe .cube R-fastest order:
 *   index = ((b * 16 + g) * 16 + r) * 3 + channel (0=R, 1=G, 2=B).
 *   Applied with trilinear interpolation after 1D tone LUT, before YUV conversion & histogram.
 *
 * hist_yrgb (optional, NULL if unused):
 *   int32_t[1024] layout: Y[0..255], R[256..511], G[512..767], B[768..1023].
 *
 * out_af_contrast (optional, NULL if unused):
 *   Single-pass 2D luma gradient energy sum over interior active pixels.
 *
 * Returns >= 0 (number of stamped focus-peaking pixels) on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_demosaic_yuv_mt(
    const uint8_t* raw,
    uint8_t* y_or_uyvy_dst,
    uint8_t* uv_dst,
    const int32_t* src_x_map,
    const int32_t* ccm,
    const int32_t* lut_r,
    const int32_t* lut_g,
    const int32_t* lut_b,
    const float* lut3d_16,
    const int32_t* yuv_mat,
    int32_t* hist_yrgb,
    int64_t* out_af_contrast,
    const int32_t* cfg
);

/*
 * Spatial Optical Filter 1: Black Mist Diffusion (highlight extraction + 2-pass separable
 * box blur approximating Gaussian halation + additive bloom & shadow lift).
 * Operates in-place on planar linear float32 RGB buffers using caller-provided scratch buffers.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_black_mist_f32(
    float* red,
    float* green,
    float* blue,
    float* hi_r,
    float* hi_g,
    float* hi_b,
    float* tmp_r,
    float* tmp_g,
    float* tmp_b,
    int32_t width,
    int32_t height,
    float threshold,
    float strength,
    int32_t radius,
    int32_t threads
);

/*
 * Spatial Optical Filter 2: UV Protective Filter (micro-softness MTF blur + point-symmetric
 * internal double-reflection chromatic ghosting + veiling glare contrast washout + glass tint).
 * Operates in-place on planar linear float32 RGB buffers using caller-provided scratch buffers.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_uv_filter_f32(
    float* red,
    float* green,
    float* blue,
    float* scratch_r,
    float* scratch_g,
    float* scratch_b,
    float* aux_r,
    float* aux_g,
    float* aux_b,
    int32_t width,
    int32_t height,
    float softness,
    float ghost_intensity,
    float veiling_glare,
    float tint_r,
    float tint_g,
    float tint_b,
    int32_t has_tint,
    int32_t threads
);

/*
 * Spatial Optical Filter 3: Star Cross-Screen (4/6/8-point specular diffraction spikes).
 * Operates in-place on planar linear float32 RGB buffers using caller-provided acc buffers.
 * Returns >= 0 (count of specular hot pixels stamped) on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_star_filter_f32(
    float* red,
    float* green,
    float* blue,
    float* acc_r,
    float* acc_g,
    float* acc_b,
    int32_t width,
    int32_t height,
    int32_t points,
    float strength,
    float threshold,
    float length_frac,
    double angle_deg,
    int32_t threads
);

/*
 * Movie RESZ (0xFFF7E000, E008=0x131) YYUV422 [Y0,Y1,Cb,Cr] -> 10-bit packed Y0L2 tile packer.
 * Operates directly on guest RAM pointers (src already offset by cropY * src_stride).
 * 100% bit-exact match to ImageScalerE000.writeMovieTiles (both 1:1 AVX2/SSE2 and scaled paths).
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_pack_movie_tiles_yyuv422_to_y0l2(
    const uint8_t* src,
    uint8_t* dst,
    int32_t src_stride,
    int32_t dst_stride,
    int32_t crop_x,
    int32_t crop_w,
    int32_t crop_h,
    int32_t width,
    int32_t height,
    int32_t threads
);

/*
 * RECC_S (ReccMovieTiles) destination strip packer: packed 4:2:2 (YYUV422 or UYVY422) -> 10-bit
 * 2x2 Y0L2 layout with strip offset (`first_row`, `rows`, `output_rows`) and row clamping.
 * 100% bit-exact match to ReccMovieTiles.write (0-LSB across all widths/formats/strips).
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_pack_recc_movie_strip(
    const uint8_t* src,
    uint8_t* dst,
    int32_t src_w,
    int32_t src_h,
    int32_t src_stride,
    int32_t src_is_yyuv422,
    int32_t width,
    int32_t frame_height,
    int32_t first_row,
    int32_t rows,
    int32_t output_rows,
    int32_t dst_stride,
    int32_t threads
);

/*
 * Face/Eye-AF UniResz (0xFFF7F000) 1024x576 -> 640x360 rational-exact bilinear scaler
 * with inline Milbeaut black-margin word normalization (non-mutating on src).
 * 100% bit-exact match to normalizeMilbeautBlackMarginWords + ImageScalerF000.scaleFacePreview1024x576To640x360.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_scale_face_preview_1024x576_to_640x360(
    const uint8_t* src,
    int32_t src_stride,
    uint8_t* dst,
    int32_t yyuv422_out,
    int32_t threads
);

/*
 * Face Detection (0xFFF7C000) active letterbox detection + 4x4 integral table builder
 * directly over YYUV422 [Y0,Y1,Cb,Cr] guest RAM.
 * 100% bit-exact match to PixelFaceDetector.detectYyuv422 steps 1-2.
 * out_active_bounds[0]=activeTop, [1]=activeBot.
 * Returns 1 if active frame >= 48 rows (integral tables populated), 0 if blank/inactive, < 0 on error.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_face_integrals_yyuv422(
    const uint8_t* frame,
    int32_t frame_len,
    int32_t width,
    int32_t height,
    int32_t stride_bytes,
    const float* skin_norm_lut,
    const float* skin_high_lut,
    const float* luma_w_lut,
    double* out_int_y,
    double* out_int_y2,
    double* out_int_skin,
    int32_t* out_active_bounds
);

/*
 * Mali-V61 MVE Y0L2 (0x121) macroblock + 4x4 luma detail sampler over direct translated page pointers.
 * page_ptrs[i] holds host pointer (uintptr_t) to 4 KiB guest page i starting at (yPlaneVa & ~0xFFF).
 * Returns 0 on success, < 0 if any accessed page is NULL or arguments invalid.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_mve_sample_macroblocks_y0l2(
    const uint64_t* page_ptrs,
    int32_t page_count,
    int32_t va_base_off,
    int32_t width,
    int32_t height,
    int32_t stride,
    uint8_t* out_y,
    uint8_t* out_cb,
    uint8_t* out_cr,
    uint8_t* out_detail
);

/*
 * Mali-V61 H.264 (AVC Baseline CAVLC + I_PCM + P_Skip) slice encoder directly over Y0L2 page pointers.
 * 100% bit-exact match to MaliV61BitstreamEncoder.buildH264Slice + MvePcmTileSource + AvcReferenceFrame.
 *
 * cfg[0..11]:
 *   [0] width
 *   [1] height
 *   [2] idr_pic_id
 *   [3] frame_num
 *   [4] predictive         (1 = P-slice with prev_* ref, 0 = IDR)
 *   [5] target_bytes
 *   [6] constant_rate      (1 = CBR, 0 = VBR)
 *   [7] y0l2_page_count    (0 if PCM disabled)
 *   [8] y0l2_va_base_off   (yPlaneVa & 0xFFF)
 *   [9] y0l2_stride
 *   [10] cur_pcm_slab_cap  (bytes; 0 if no cur PCM tracking)
 *   [11] out_nal_cap       (bytes)
 *
 * Returns encoded NAL byte length (> 0) on success,
 *         -2 if out_nal_cap too small,
 *         -3 if cur_pcm_slab_cap too small,
 *         -1 on invalid arguments / unmapped Y0L2 page.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_mve_encode_h264_slice_y0l2(
    const int32_t* cfg,
    const uint8_t* mb_y,
    const uint8_t* mb_cb,
    const uint8_t* mb_cr,
    const uint8_t* luma4x4,
    const uint8_t* prev_y,
    const uint8_t* prev_cb,
    const uint8_t* prev_cr,
    const uint8_t* prev_detail,
    const uint8_t* prev_edges,
    const uint8_t* prev_chroma_edges,
    const int32_t* prev_pcm_offsets,
    const uint8_t* prev_pcm_slab,
    uint8_t* cur_edges,
    uint8_t* cur_chroma_edges,
    int32_t* cur_pcm_offsets,
    uint8_t* cur_pcm_slab,
    int32_t* out_cur_pcm_used,
    const uint64_t* y0l2_page_ptrs,
    uint8_t* out_nal
);

/*
 * Mali-V61 H.265 / HEVC (Main / Main 10 CABAC + I_PCM + Skip) slice encoder directly over Y0L2 page pointers.
 * 100% bit-exact (0-byte diff) match to MaliV61BitstreamEncoder.buildH265Picture + HevcIntraSlice + MvePcmTileSource.
 *
 * cfg[0..12]:
 *   [0]  width
 *   [1]  height
 *   [2]  picture_order_count
 *   [3]  bit_depth_10      (1 = 10-bit Main 10, 0 = 8-bit Main)
 *   [4]  predictive        (1 = TRAIL_R P-slice with prev_* ref, 0 = IDR_W_RADL)
 *   [5]  target_bytes
 *   [6]  constant_rate     (1 = CBR, 0 = VBR)
 *   [7]  pcm_enabled       (1 = SPS enabled PCM -> emit pcm_flag termination bin; 0 = disabled)
 *   [8]  y0l2_page_count   (0 if UNAVAILABLE_PCM / no Y0L2 reads; >0 if Y0L2 pages provided)
 *   [9]  y0l2_va_base_off  (yPlaneVa & 0xFFF)
 *   [10] y0l2_stride
 *   [11] cur_pcm_slab_cap  (in int16_t elements; 0 if no cur PCM tracking)
 *   [12] out_nal_cap       (in bytes)
 *
 * Returns encoded NAL byte length (> 0) on success,
 *         -2 if out_nal_cap too small,
 *         -3 if cur_pcm_slab_cap too small,
 *         -1 on invalid arguments / unmapped Y0L2 page.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_mve_encode_hevc_slice_y0l2(
    const int32_t* cfg,
    const uint8_t* mb_y,
    const uint8_t* mb_cb,
    const uint8_t* mb_cr,
    const uint8_t* fine_luma,
    const uint8_t* prev_y,
    const uint8_t* prev_cb,
    const uint8_t* prev_cr,
    const uint8_t* prev_fine,
    const int16_t* prev_borders,
    const int32_t* prev_pcm_offsets,
    const int16_t* prev_pcm_slab,
    int16_t* cur_borders,
    int32_t* cur_pcm_offsets,
    int16_t* cur_pcm_slab,
    int32_t* out_cur_pcm_used,
    const uint64_t* y0l2_page_ptrs,
    uint8_t* out_nal
);

/* Scatter-copy encoded bitstream bytes into pre-resolved contiguous guest physical RAM runs (thread-safe). */
FUJI_ISP_SIMD_EXPORT int32_t fuji_mve_write_runs(
    const uint8_t* src,
    int32_t len,
    const uint64_t* run_ptrs,
    const int32_t* run_lens,
    int32_t run_count
);

/*
 * RESZ (0xFFF7E000) packed YYUV422 [Y0,Y1,Cb,Cr] bilinear/decimated/nearest scaler with inline
 * non-mutating Milbeaut black-margin word normalization (0x00000000 / 0x00008080 -> 0x80800000).
 * Operates directly on guest RAM pointers (multi-threaded via internal worker pool).
 * mode: 0 = bilinear (+ optional step_x/step_y box decimation), 1 = nearest-neighbor fast path.
 * 100% bit-exact match to ImageScalerE000.performPixelDma.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_scale_yyuv422_bilinear_mt(
    const uint8_t* src,
    int64_t src_len,
    uint8_t* dst,
    int32_t src_stride,
    int32_t dst_stride,
    int32_t crop_x,
    int32_t crop_y,
    int32_t crop_w,
    int32_t crop_h,
    int32_t effective_crop_w,
    int32_t dst_w,
    int32_t dst_h,
    int32_t step_x,
    int32_t step_y,
    int32_t mode,
    int32_t threads
);

/*
 * Playback RESZ (0xFFF7E000, E008=0x103) 10-bit packed 2x2 Y0L2 -> packed 8-bit YYUV422 unpacker.
 * Operates directly on guest RAM pointers (src already offset by first_tile_row * src_stride).
 * 100% bit-exact match to ImageScalerE000.readMovieTiles (1:1 AVX2/SSE2 + scaled MT paths).
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_unpack_movie_tiles_y0l2_to_yyuv422(
    const uint8_t* src,
    uint8_t* dst,
    int32_t src_stride,
    int32_t dst_stride,
    int32_t first_tile_row,
    int32_t crop_x,
    int32_t crop_y,
    int32_t crop_w,
    int32_t crop_h,
    int32_t width,
    int32_t height,
    int32_t threads
);

/*
 * Strided 2D row copy preserving padding bytes [row_bytes .. stride) in dst.
 * Replaces height per-row JVM MemorySegment.copy calls in LiveViewDmaEngine.writeStrided2D.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_copy_strided_2d(
    const uint8_t* src,
    uint8_t* dst,
    int32_t row_bytes,
    int32_t stride,
    int32_t height
);

/*
 * Generalized strided 2D row copy with independent src/dst strides and optional 4:2:2 format
 * swizzle (`swizzle_mode`: 0=raw copy, 1=YYUV422->UYVY422, 2=UYVY422->YYUV422).
 * Preserves dst padding bytes [row_bytes .. dst_stride).
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_copy_strided_2d_ex(
    const uint8_t* src,
    int32_t src_stride,
    uint8_t* dst,
    int32_t dst_stride,
    int32_t row_bytes,
    int32_t height,
    int32_t swizzle_mode
);

/*
 * Mali-V61 MVE decoded planar YUV420 (8-bit or 10-bit little-endian) -> 10-bit packed 2x2 Y0L2
 * writer directly into translated 4 KiB guest RAM page pointers.
 * 100% bit-exact match to MaliV61VpuEngine.writeDecodedSurface (format 0x121).
 * Returns 0 on success, < 0 on invalid arguments or NULL page pointer.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_mve_pack_decoded_y0l2(
    const uint8_t* yuv,
    int32_t bit_depth,
    int32_t width,
    int32_t height,
    const uint64_t* dst_page_ptrs,
    int32_t dst_page_count,
    int32_t dst_va_base_off,
    int32_t dst_stride
);

/*
 * Movie RESZ (0xFFF7E000, E008=0x133) 10-bit packed 2x2 Y0L2 -> Y0L2 tile resampler.
 * Operates directly on guest RAM pointers (src already offset to sourceStart =
 * srcAddr + (crop_y / 2) * src_stride + (crop_x / 2) * 8).
 * Dispatches specialized AVX-512 / AVX2 / SSE2 / Scalar multi-threaded strip kernels
 * for 1:1 identity, 2:1 horizontal downscale, 1:1 horizontal vertical-scale, and general
 * arbitrary scaling with L1-resident horizontal tiling and optional NT stores.
 * 100% bit-exact (0-LSB) match to ImageScalerE000.scaleMovieTiles.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_scale_movie_tiles_y0l2_to_y0l2(
    const uint8_t* src,
    uint8_t* dst,
    int32_t src_stride,
    int32_t dst_stride,
    int32_t crop_x,
    int32_t crop_y,
    int32_t crop_w,
    int32_t crop_h,
    int32_t width,
    int32_t height,
    int32_t threads
);

/*
 * Multi-threaded AVX-512 / AVX2 vpmaddwd 16x16 Bayer AE grid reduction +
 * 4-bank privatized Bayer RGGB histogram + multi-band 13x9 CDAF contrast stats.
 *
 * ae_cfg[0..7]:
 *   [0] src_w      Bayer frame width (>= 2)
 *   [1] src_h      Bayer frame height (>= 2)
 *   [2] is_16bit   1 = 16-bit LE Bayer, 0 = 8-bit Bayer
 *   [3] active_x0  Active viewport X origin (even, >= 0)
 *   [4] active_y0  Active viewport Y origin (even, >= 0)
 *   [5] active_w   Active viewport width (even, >= 2)
 *   [6] active_h   Active viewport height (even, >= 2)
 *   [7] threads    0 = auto, 1 = single-threaded, >1 = max threads
 *
 * Output AE buffers (each length 256, 16x16 row-major):
 *   out_cell_sum_r, out_cell_sum_g1, out_cell_sum_g2, out_cell_sum_b (int64_t[256])
 *   out_cell_count (int32_t[256])
 *
 * Optional 4x256-bin Bayer RGGB histogram (NULL if unused):
 *   out_hist_rggb (int32_t[1024]: R[0..255], G1[256..511], G2[512..767], B[768..1023])
 *
 * Optional CDAF multi-band stats (pass af_cfg == NULL to skip CDAF):
 *   af_cfg[0..3]: [0]=af_rows, [1]=af_cols, [2]=af_step_px (2 or 4), [3]=ob_g
 *   af_rects[af_rows * af_cols * 4]: [py0, py1, px0, px1] per cell (row-major)
 *   out_af_max_g[af_rows * af_cols]   (int32_t)
 *   out_af_sum_g[af_rows * af_cols]   (int64_t)
 *   out_af_cnt_g[af_rows * af_cols]   (int32_t)
 *   out_af_edge[af_rows * af_cols]    (int64_t)
 *   out_af_bands[af_rows * af_cols*8] (int64_t)
 *
 * 100% bit-exact (0-LSB) match to IspStatsSramEngine.updateAeFromBayer + updateCdafFromBayer.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_bayer_ae_cdaf_hist_mt(
    const uint8_t* raw,
    const int32_t* ae_cfg,
    int64_t* out_cell_sum_r,
    int64_t* out_cell_sum_g1,
    int64_t* out_cell_sum_g2,
    int64_t* out_cell_sum_b,
    int32_t* out_cell_count,
    int32_t* out_hist_rggb,
    const int32_t* af_cfg,
    const int32_t* af_rects,
    int32_t* out_af_max_g,
    int64_t* out_af_sum_g,
    int32_t* out_af_cnt_g,
    int64_t* out_af_edge,
    int64_t* out_af_bands
);

/*
 * Single-pass AVX-512 / AVX2 / Scalar black-level-relative EV scaling for 16-bit LE Bayer samples:
 *   dst[i] = clamp(black + (((int64_t)(src[i] - black) * scale_q16 + 32768LL) >> 16), 0, max_adu)
 * 100% bit-exact (0-LSB) match to ExposureBayerScaler.copy for depth in 9..16 and ratio in [0, 256].
 * Supports in-place aliasing (src == dst) and arbitrary byte alignment.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_scale_bayer_u16_ev(
    const uint8_t* src,
    uint8_t* dst,
    int32_t sample_count,
    int32_t scale_q16,
    int32_t black,
    int32_t max_adu
);

/*
 * Multi-threaded AVX-512 / AVX2 / Scalar 102MP still Bayer strip upscaler writing directly into
 * guest RAM with non-temporal streaming stores (zero staging copy, zero L3 cache eviction).
 * Preserves dst padding bytes [dst_w*2 .. dst_stride).
 * 100% bit-exact (0-LSB) match to LiveViewDmaEngine.renderStillBayerStrip.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_upscale_bayer_strip_mt(
    const uint8_t* src,
    int32_t src_w,
    int32_t src_h,
    int32_t is_16bit,
    int32_t crop_x,
    int32_t crop_y,
    int32_t crop_w,
    int32_t crop_h,
    uint8_t* dst,
    int32_t dst_w,
    int32_t frame_h,
    int32_t first_row,
    int32_t rows,
    int32_t dst_stride,
    int32_t dst_bits,
    int32_t threads
);

/*
 * Multi-threaded AVX-512 / AVX2 / Scalar 102MP still UYVY422/YYUV422 strip upscaler writing
 * directly into guest RAM with non-temporal streaming stores (zero staging copy, zero L3 eviction).
 * Zero-pads [dst_w*2 .. dst_stride) on rows 0..dst_h-2 and writes exact dst_w*2 bytes on row dst_h-1.
 * 100% bit-exact (0-LSB) match to LiveViewDmaEngine.upscaleUyvyToDma.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_upscale_yyuv422_strip_mt(
    const uint8_t* src,
    int32_t src_w,
    int32_t src_h,
    int32_t src_stride,
    int32_t crop_off_x,
    int32_t crop_off_y,
    int32_t crop_w,
    int32_t crop_h,
    uint8_t* dst,
    int32_t dst_w,
    int32_t dst_h,
    int32_t dst_stride,
    int32_t first_row,
    int32_t frame_h,
    int32_t threads
);

/*
 * Multi-threaded AVX-512 / AVX2 / SSE4.1 / Scalar RETCH bilinear resampler operating directly on
 * guest RAM (both 10-bit packed 2x2 Y0L2 tiled and linear YYUV422 inputs -> linear YYUV422 output).
 * 100% bit-exact (0-LSB) match to RetchResampler.execute.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_retch_resample_mt(
    const uint8_t* src,
    uint8_t* dst,
    int32_t tiled,
    int32_t src_w,
    int32_t src_h,
    int32_t src_stride,
    int32_t dst_w,
    int32_t dst_h,
    int32_t dst_stride,
    int64_t origin_x,
    int64_t origin_y,
    int64_t step_x,
    int64_t step_y,
    int32_t threads
);

/*
 * Multi-threaded AVX-512 / AVX2+FMA / SSE4.1 / Scalar depth-aware circular disk bokeh convolution
 * for CpuOpticalPipeline (pass in_g == NULL for single-channel mode).
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_depth_bokeh_f32_mt(
    const float* in_r,
    const float* in_g,
    const float* in_b,
    const float* depth,
    const float* coc_map,
    const float* dist_lut,
    int32_t dist_lut_radius,
    int32_t width,
    int32_t height,
    float min_bokeh_radius,
    float* out_r,
    float* out_g,
    float* out_b,
    int32_t threads
);

/*
 * Multi-threaded optical warp pass (IBIS shift+roll, Brown-Conrady distortion, lateral CA,
 * bilinear sampling, cos4/mechanical/image-circle vignetting, and optional nearest depth warp).
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_warp_f32_mt(
    const float* src_r,
    const float* src_g,
    const float* src_b,
    const float* src_depth,
    int32_t src_w,
    int32_t src_h,
    float* out_r,
    float* out_g,
    float* out_b,
    float* out_depth,
    int32_t dst_w,
    int32_t dst_h,
    const double* params,
    int32_t flags,
    int32_t threads
);

/*
 * Multi-threaded AVX-512 / AVX2 / SSE4.1 / Scalar CMOS CFA mosaicking + physical shot/read noise
 * readout (bit-exact SplitMix64 + Box-Muller + Knuth Poisson + noiseless SIMD fastpath).
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_mosaic_readout_mt(
    const float* red,
    const float* green,
    const float* blue,
    uint8_t* dst,
    int32_t width,
    int32_t height,
    int32_t bayer_pattern,
    int32_t bytes_per_sample,
    int32_t max_code,
    int32_t enable_noise,
    uint64_t seed_frame_key,
    double rad_to_electrons,
    double full_well,
    double electron_to_adu,
    double read_noise_adu_scale,
    double black_level,
    int32_t threads
);

/*
 * Fused Face Detection (0xFFF7C000) Steps 1-3: letterbox detection + 4x4 integral tables (kept
 * completely native with zero 468 KB JVM copy) + full multi-scale upright & portrait +-90 deg
 * Haar candidate scan.
 * out_active_bounds[0]=activeTop, [1]=activeBot.
 * out_cand_geom[i*3 + 0..2] = (cx, cy, side).
 * out_cand_meta[i*2 + 0..1] = (scaleIdx, orientRollIdx).
 * out_cand_scores[i] = score.
 * Returns candidate count >= 0 on success (0 if blank/no faces), < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_face_detect_candidates_yyuv422(
    const uint8_t* frame,
    int32_t frame_len,
    int32_t width,
    int32_t height,
    int32_t stride_bytes,
    const float* skin_norm_lut,
    const float* skin_high_lut,
    const float* luma_w_lut,
    const int32_t* half_size_q7,
    int32_t scale_count,
    int32_t scale_enable_mask,
    int32_t* out_active_bounds,
    float* out_cand_geom,
    int32_t* out_cand_meta,
    double* out_cand_scores,
    int32_t max_candidates
);

/*
 * Wave 4: Shaped / Sparse Pupil-Mask Depth Bokeh (AVX-512 / AVX2+FMA / Scalar MT).
 * Supports both non-LoCA (is_loca=0: coc_map is pixel CoC) and fused LoCA (is_loca=1:
 * coc_map is baseCoC, per-channel radius = clamp(baseCoC * scale_{r,g,b}, 0, max_r)).
 * Flattened bin table: bin b in [0..num_bins-1] has tap_count=bin_counts[b] taps starting at
 * bin_starts[b] with integer radius bin_rads[b].
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_sparse_pupil_bokeh_f32_mt(
    const float* in_r,
    const float* in_g,
    const float* in_b,
    const float* depth,
    const float* coc_map,
    const int32_t* bin_starts,
    const int32_t* bin_counts,
    const int32_t* bin_rads,
    int32_t num_bins,
    const int32_t* tap_off,
    const int32_t* tap_dx,
    const int32_t* tap_dy,
    const float* tap_dist,
    const float* tap_w,
    int32_t width,
    int32_t height,
    float scale_r,
    float scale_g,
    float scale_b,
    float max_r,
    float min_bokeh_radius,
    float cats_eye_eff,
    int32_t is_loca,
    float* out_r,
    float* out_g,
    float* out_b,
    int32_t threads
);

/*
 * Wave 4: Continuous Shaped Depth Bokeh (polygonal blades, cat's-eye, radial rim/onion LUT,
 * and optional fused LoCA) with contiguous AVX-512 / AVX2+FMA / Scalar MT kernels.
 * poly_scale_lut and radial_lut may be NULL.
 * Returns 0 on success, < 0 on invalid arguments.
 */
FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_shaped_bokeh_f32_mt(
    const float* in_r,
    const float* in_g,
    const float* in_b,
    const float* depth,
    const float* coc_base,
    const float* dist_lut,
    int32_t dist_lut_radius,
    const float* poly_scale_lut,
    const float* radial_lut,
    int32_t radial_mod_steps,
    int32_t width,
    int32_t height,
    float scale_r,
    float scale_g,
    float scale_b,
    float max_r,
    float min_bokeh_radius,
    float cats_eye_eff,
    int32_t is_loca,
    float* out_r,
    float* out_g,
    float* out_b,
    int32_t threads
);

/* ========================================================================= */
/* Wave 6: Hand-Written x86-64 AVX2 GNU Assembly ISP / UniResz0 / Scanout    */
/* ========================================================================= */

/*
 * AVX2 ASM horizontal+vertical decimation for YYUV422 [Y0,Y1,Cb,Cr] rows
 * (UniResz0 102MP 11648x8736 -> 1024x768 preview; 16 macropixels/iter via vpgatherdd + vpavgb).
 */
FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_yyuv422_downscale_row(
    const uint8_t* src_row0,
    const uint8_t* src_row1,
    uint8_t* dst_row,
    int32_t dst_pairs,
    const int32_t* x_pair_off
);

/*
 * AVX2 ASM Q16.16 bilinear scaler for NV12 luma (Y) rows (16 pixels/iter via vpgatherdd + vpmaddubsw).
 * wy_q7 is in [0..128].
 */
FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_nv12_scale_y_row(
    const uint8_t* src_y0,
    const uint8_t* src_y1,
    uint8_t* dst_y,
    int32_t src_w,
    int32_t dst_w,
    int32_t wy_q7
);

/*
 * AVX2 ASM Q16.16 bilinear scaler for NV12 interleaved chroma (UV) rows (8 UV pairs = 16 px/iter).
 * wy_q7 is in [0..128].
 */
FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_nv12_scale_uv_row(
    const uint8_t* src_uv0,
    const uint8_t* src_uv1,
    uint8_t* dst_uv,
    int32_t src_uv_pairs,
    int32_t dst_uv_pairs,
    int32_t wy_q7
);

/*
 * AVX2 ASM unpacker for RECC_S / Mali-V61 10-bit 2x2 Y0L2 tiles -> NV12 (8 tiles = 32 px/iter).
 */
FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_y0l2_unpack_to_nv12(
    const uint8_t* src_y0l2,
    uint8_t* dst_y0,
    uint8_t* dst_y1,
    uint8_t* dst_uv,
    int32_t tile_count
);

/*
 * AVX2 ASM unpacker for IMX461 14-bit LE packed Bayer -> uint16_t [0..16383] (16 pixels/iter).
 */
FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_bayer14_unpack(
    const uint8_t* src_packed14,
    uint16_t* dst_u16,
    int32_t pixel_count
);

/*
 * AVX2 ASM integer Q6 fixed-point BT.601/BT.709 YYUV422 -> XRGB8888 (0xFFRRGGBB) scanout
 * (16 pixels/iter with saturating vpackuswb).
 */
FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_yyuv422_to_xrgb8888(
    const uint8_t* src_yyuv,
    uint32_t* dst_xrgb,
    int32_t pixel_count,
    int32_t bt709
);

/*
 * AVX2 ASM integer Q6 fixed-point BT.601/BT.709 NV12 -> XRGB8888 (0xFFRRGGBB) scanout
 * (16 pixels/iter with vpmovzxbw + vpshufb + saturating vpackuswb).
 */
FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_nv12_to_xrgb8888(
    const uint8_t* src_y,
    const uint8_t* src_uv,
    uint32_t* dst_xrgb,
    int32_t pixel_count,
    int32_t bt709
);

/* Multi-threaded frame wrappers dispatching to hand-written AVX2 ASM (with scalar fallback). */
FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_downscale_yyuv422_asm_mt(
    const uint8_t* src,
    int32_t src_w,
    int32_t src_h,
    int32_t src_stride,
    uint8_t* dst,
    int32_t dst_w,
    int32_t dst_h,
    int32_t dst_stride,
    int32_t threads
);

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_scale_nv12_mt(
    const uint8_t* src_y,
    const uint8_t* src_uv,
    int32_t src_w,
    int32_t src_h,
    int32_t src_y_stride,
    int32_t src_uv_stride,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    int32_t dst_w,
    int32_t dst_h,
    int32_t dst_y_stride,
    int32_t dst_uv_stride,
    int32_t threads
);

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_y0l2_to_nv12_mt(
    const uint8_t* src_y0l2,
    int32_t src_stride,
    uint8_t* dst_y,
    uint8_t* dst_uv,
    int32_t dst_y_stride,
    int32_t dst_uv_stride,
    int32_t width,
    int32_t height,
    int32_t threads
);

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_bayer14_unpack_mt(
    const uint8_t* src_packed14,
    uint16_t* dst_u16,
    int32_t pixel_count,
    int32_t threads
);

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_yyuv422_to_xrgb8888_mt(
    const uint8_t* src_yyuv,
    int32_t src_stride,
    uint32_t* dst_xrgb,
    int32_t dst_stride_px,
    int32_t width,
    int32_t height,
    int32_t bt709,
    int32_t threads
);

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_nv12_to_xrgb8888_mt(
    const uint8_t* src_y,
    const uint8_t* src_uv,
    int32_t src_y_stride,
    int32_t src_uv_stride,
    uint32_t* dst_xrgb,
    int32_t dst_stride_px,
    int32_t width,
    int32_t height,
    int32_t bt709,
    int32_t threads
);

#ifdef __cplusplus
}
#endif

#endif /* FUJI_ISP_SIMD_H */
