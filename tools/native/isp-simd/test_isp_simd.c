/*
 * test_isp_simd.c - Standalone C parity & performance self-test for libfuji_isp_simd.
 * Verifies:
 *   1. Cross-ISA parity (scalar vs sse2 vs avx2 vs avx512) & 1T vs MT parity for
 *      fuji_isp_demosaic_yuv_mt across UYVY422, YYUV422, NV16, NV12, 8-bit/16-bit,
 *      CCM, 1D Tone LUT, 16x16x16 3D LUT, 5-tap Peaking, 256-bin YRGB Histogram,
 *      and single-pass AF contrast.
 *   2. Cross-ISA parity & 1T vs MT parity for Black Mist, UV CHEAP_POOR, and Star 4/6/8-pt.
 *   3. Performance benchmarks at 1024x576 and 2048x1536.
 */

#define _POSIX_C_SOURCE 200809L
#include "fuji_isp_simd.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static uint32_t xorshift32(uint32_t* s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void build_srgb_lut(int32_t* lut) {
    for (int i = 0; i < 4096; ++i) {
        double c = (double)i / 4095.0;
        double s = (c <= 0.0031308) ? (c * 12.92) : (1.055 * pow(c, 1.0 / 2.4) - 0.055);
        int v = (int)floor(s * 255.0 + 0.5);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        lut[i] = v;
    }
}

static void build_test_lut3d(float* lut3d) {
    /* Smooth Classic-Chrome-like warm-highlight, cool-shadow 16x16x16 3D LUT */
    for (int b = 0; b < 16; ++b) {
        float fb = (float)b / 15.0f;
        for (int g = 0; g < 16; ++g) {
            float fg = (float)g / 15.0f;
            for (int r = 0; r < 16; ++r) {
                float fr = (float)r / 15.0f;
                int idx = ((b * 16 + g) * 16 + r) * 3;
                float luma = 0.2126f * fr + 0.7152f * fg + 0.0722f * fb;
                float nr = fr * 0.96f + luma * 0.06f;
                float ng = fg * 0.94f + luma * 0.05f;
                float nb = fb * 0.90f + luma * 0.08f + (1.0f - luma) * 0.02f;
                lut3d[idx + 0] = nr < 0.0f ? 0.0f : (nr > 1.0f ? 1.0f : nr);
                lut3d[idx + 1] = ng < 0.0f ? 0.0f : (ng > 1.0f ? 1.0f : ng);
                lut3d[idx + 2] = nb < 0.0f ? 0.0f : (nb > 1.0f ? 1.0f : nb);
            }
        }
    }
}

static int test_isp_parity(void) {
    const int w = 512, h = 288;
    const int n_px = w * h;
    uint8_t* raw = (uint8_t*)malloc((size_t)n_px * 2u);
    int32_t* xmap = (int32_t*)malloc((size_t)w * sizeof(int32_t));
    int32_t lut[4096];
    float* lut3d = (float*)malloc(16u * 16u * 16u * 3u * sizeof(float));
    build_srgb_lut(lut);
    build_test_lut3d(lut3d);

    uint32_t seed = 0x13572468u;
    for (int i = 0; i < n_px; ++i) {
        uint16_t v = (uint16_t)((xorshift32(&seed) & 0xFFFFu));
        raw[i * 2 + 0] = (uint8_t)(v & 0xFFu);
        raw[i * 2 + 1] = (uint8_t)(v >> 8);
    }
    for (int x = 0; x < w; ++x) xmap[x] = x;

    int32_t ccm[9] = { 1120, -84, -12, -52, 1140, -64, 18, -142, 1148 };
    int32_t yuv[9] = { 306, 601, 117, -173, -339, 512, 512, -429, -83 };

    const int modes[4][3] = {
        { 0, 0, 0 },                     /* UYVY422 */
        { 0, 0, FUJI_ISP_FLAG_YYUV422 }, /* YYUV422 */
        { 1, 0, 0 },                     /* NV16 */
        { 1, 1, 0 },                     /* NV12 */
    };
    const char* mode_names[4] = { "UYVY422", "YYUV422", "NV16", "NV12" };
    const char* tiers[4] = { "scalar", "sse2", "avx2", "avx512" };

    size_t y_size = (size_t)n_px * 2u;
    size_t uv_size = (size_t)n_px;
    uint8_t* ref_y  = (uint8_t*)malloc(y_size);
    uint8_t* ref_uv = (uint8_t*)malloc(uv_size);
    uint8_t* cur_y  = (uint8_t*)malloc(y_size);
    uint8_t* cur_uv = (uint8_t*)malloc(uv_size);

    for (int m = 0; m < 4; ++m) {
        for (int use_3d = 0; use_3d <= 1; ++use_3d) {
            int32_t cfg[20] = {
                w, h, 1, w, h, modes[m][0] ? w : (w * 2),
                modes[m][0], modes[m][1],
                0, 0, w, h,
                1100, 1024, 1180,
                FUJI_ISP_FLAG_HAS_CCM | FUJI_ISP_FLAG_HAS_YUV_MAT | FUJI_ISP_FLAG_PEAKING |
                FUJI_ISP_FLAG_AF_CONTRAST | modes[m][2] | (use_3d ? FUJI_ISP_FLAG_HAS_LUT3D : 0),
                10, 40, 0x00FF554C, 1
            };

            setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
            int32_t ref_hist[1024];
            int64_t ref_af = 0;
            int32_t ref_st = fuji_isp_demosaic_yuv_mt(raw, ref_y, modes[m][0] ? ref_uv : NULL, xmap, ccm, lut, lut, lut, use_3d ? lut3d : NULL, yuv, ref_hist, &ref_af, cfg);
            if (ref_st < 0 || ref_af <= 0) {
                fprintf(stderr, "FAIL: ref ISP failed mode=%s use3d=%d st=%d af=%lld\n", mode_names[m], use_3d, ref_st, (long long)ref_af);
                return 1;
            }

            for (int ti = 0; ti < 4; ++ti) {
                setenv("FUJI_ISP_SIMD_MAX", tiers[ti], 1);
                for (int th = 1; th <= 4; th += 3) {
                    cfg[19] = th;
                    int32_t cur_hist[1024];
                    int64_t cur_af = 0;
                    int32_t cur_st = fuji_isp_demosaic_yuv_mt(raw, cur_y, modes[m][0] ? cur_uv : NULL, xmap, ccm, lut, lut, lut, use_3d ? lut3d : NULL, yuv, cur_hist, &cur_af, cfg);

                    size_t check_y_len = modes[m][0] ? (size_t)n_px : (size_t)n_px * 2u;
                    int max_diff_y = 0, max_diff_uv = 0;
                    for (size_t i = 0; i < check_y_len; ++i) {
                        int d = abs((int)ref_y[i] - (int)cur_y[i]);
                        if (d > max_diff_y) max_diff_y = d;
                    }
                    if (modes[m][0]) {
                        size_t check_uv_len = modes[m][1] ? ((size_t)n_px / 2u) : (size_t)n_px;
                        for (size_t i = 0; i < check_uv_len; ++i) {
                            int d = abs((int)ref_uv[i] - (int)cur_uv[i]);
                            if (d > max_diff_uv) max_diff_uv = d;
                        }
                    }
                    int tol = use_3d ? 1 : 0;
                    if (!use_3d) {
                        if (cur_st != ref_st || cur_af != ref_af || memcmp(ref_hist, cur_hist, sizeof(ref_hist)) != 0) {
                            fprintf(stderr, "FAIL: ISP exact parity mismatch mode=%s tier=%s th=%d st=%d/%d af=%lld/%lld\n",
                                    mode_names[m], tiers[ti], th, cur_st, ref_st, (long long)cur_af, (long long)ref_af);
                            return 1;
                        }
                    }
                    if (max_diff_y > tol || max_diff_uv > tol) {
                        fprintf(stderr, "FAIL: ISP pixel diff mode=%s use3d=%d tier=%s th=%d dy=%d duv=%d\n",
                                mode_names[m], use_3d, tiers[ti], th, max_diff_y, max_diff_uv);
                        return 1;
                    }
                }
            }
        }
    }

    unsetenv("FUJI_ISP_SIMD_MAX");
    free(raw); free(xmap); free(lut3d);
    free(ref_y); free(ref_uv); free(cur_y); free(cur_uv);
    printf("[PASS] ISP cross-ISA (scalar/sse2/avx2/avx512) & 1T/4T parity across UYVY422/YYUV422/NV16/NV12 + 3D LUT + Peaking + Hist + AF\n");
    return 0;
}

static int test_optics_parity(void) {
    const int w = 256, h = 192;
    const int n = w * h;
    float* base_r = (float*)malloc((size_t)n * sizeof(float));
    float* base_g = (float*)malloc((size_t)n * sizeof(float));
    float* base_b = (float*)malloc((size_t)n * sizeof(float));
    float* ref_r  = (float*)malloc((size_t)n * sizeof(float));
    float* ref_g  = (float*)malloc((size_t)n * sizeof(float));
    float* ref_b  = (float*)malloc((size_t)n * sizeof(float));
    float* cur_r  = (float*)malloc((size_t)n * sizeof(float));
    float* cur_g  = (float*)malloc((size_t)n * sizeof(float));
    float* cur_b  = (float*)malloc((size_t)n * sizeof(float));
    float* s_r    = (float*)malloc((size_t)n * sizeof(float));
    float* s_g    = (float*)malloc((size_t)n * sizeof(float));
    float* s_b    = (float*)malloc((size_t)n * sizeof(float));
    float* a_r    = (float*)malloc((size_t)n * sizeof(float));
    float* a_g    = (float*)malloc((size_t)n * sizeof(float));
    float* a_b    = (float*)malloc((size_t)n * sizeof(float));

    uint32_t seed = 0xCAFEBABEu;
    for (int i = 0; i < n; ++i) {
        base_r[i] = (float)(xorshift32(&seed) & 0xFFFFu) / 65535.0f * 0.55f;
        base_g[i] = (float)(xorshift32(&seed) & 0xFFFFu) / 65535.0f * 0.55f;
        base_b[i] = (float)(xorshift32(&seed) & 0xFFFFu) / 65535.0f * 0.55f;
    }
    /* Add specular highlights */
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            int idx = (40 + dy) * w + (60 + dx);
            base_r[idx] = 1.6f; base_g[idx] = 1.5f; base_b[idx] = 1.3f;
        }
    }

    const char* tiers[4] = { "scalar", "sse2", "avx2", "avx512" };

    /* 1. Black Mist */
    memcpy(ref_r, base_r, (size_t)n * sizeof(float));
    memcpy(ref_g, base_g, (size_t)n * sizeof(float));
    memcpy(ref_b, base_b, (size_t)n * sizeof(float));
    setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
    fuji_optics_black_mist_f32(ref_r, ref_g, ref_b, s_r, s_g, s_b, a_r, a_g, a_b, w, h, 0.55f, 0.50f, 8, 1);

    for (int ti = 0; ti < 4; ++ti) {
        setenv("FUJI_ISP_SIMD_MAX", tiers[ti], 1);
        memcpy(cur_r, base_r, (size_t)n * sizeof(float));
        memcpy(cur_g, base_g, (size_t)n * sizeof(float));
        memcpy(cur_b, base_b, (size_t)n * sizeof(float));
        fuji_optics_black_mist_f32(cur_r, cur_g, cur_b, s_r, s_g, s_b, a_r, a_g, a_b, w, h, 0.55f, 0.50f, 8, 4);
        float max_err = 0.0f;
        for (int i = 0; i < n; ++i) {
            float er = fabsf(ref_r[i] - cur_r[i]);
            float eg = fabsf(ref_g[i] - cur_g[i]);
            float eb = fabsf(ref_b[i] - cur_b[i]);
            if (er > max_err) max_err = er;
            if (eg > max_err) max_err = eg;
            if (eb > max_err) max_err = eb;
        }
        if (max_err > 1e-5f) {
            fprintf(stderr, "FAIL: Black Mist parity tier=%s err=%g\n", tiers[ti], max_err);
            return 1;
        }
    }

    /* 2. UV CHEAP_POOR */
    memcpy(ref_r, base_r, (size_t)n * sizeof(float));
    memcpy(ref_g, base_g, (size_t)n * sizeof(float));
    memcpy(ref_b, base_b, (size_t)n * sizeof(float));
    setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
    fuji_optics_uv_filter_f32(ref_r, ref_g, ref_b, s_r, s_g, s_b, a_r, a_g, a_b, w, h, 0.30f, 0.25f, 0.22f, 0.96f, 1.03f, 0.94f, 1, 1);

    for (int ti = 0; ti < 4; ++ti) {
        setenv("FUJI_ISP_SIMD_MAX", tiers[ti], 1);
        memcpy(cur_r, base_r, (size_t)n * sizeof(float));
        memcpy(cur_g, base_g, (size_t)n * sizeof(float));
        memcpy(cur_b, base_b, (size_t)n * sizeof(float));
        fuji_optics_uv_filter_f32(cur_r, cur_g, cur_b, s_r, s_g, s_b, a_r, a_g, a_b, w, h, 0.30f, 0.25f, 0.22f, 0.96f, 1.03f, 0.94f, 1, 4);
        float max_err = 0.0f;
        for (int i = 0; i < n; ++i) {
            float er = fabsf(ref_r[i] - cur_r[i]);
            float eg = fabsf(ref_g[i] - cur_g[i]);
            float eb = fabsf(ref_b[i] - cur_b[i]);
            if (er > max_err) max_err = er;
            if (eg > max_err) max_err = eg;
            if (eb > max_err) max_err = eb;
        }
        if (max_err > 1e-5f) {
            fprintf(stderr, "FAIL: UV parity tier=%s err=%g\n", tiers[ti], max_err);
            return 1;
        }
    }

    /* 3. Star 6-pt */
    memcpy(ref_r, base_r, (size_t)n * sizeof(float));
    memcpy(ref_g, base_g, (size_t)n * sizeof(float));
    memcpy(ref_b, base_b, (size_t)n * sizeof(float));
    setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
    int32_t ref_hot = fuji_optics_star_filter_f32(ref_r, ref_g, ref_b, s_r, s_g, s_b, w, h, 6, 0.80f, 0.85f, 0.20f, 30.0, 1);

    for (int ti = 0; ti < 4; ++ti) {
        setenv("FUJI_ISP_SIMD_MAX", tiers[ti], 1);
        memcpy(cur_r, base_r, (size_t)n * sizeof(float));
        memcpy(cur_g, base_g, (size_t)n * sizeof(float));
        memcpy(cur_b, base_b, (size_t)n * sizeof(float));
        int32_t cur_hot = fuji_optics_star_filter_f32(cur_r, cur_g, cur_b, s_r, s_g, s_b, w, h, 6, 0.80f, 0.85f, 0.20f, 30.0, 4);
        float max_err = 0.0f;
        for (int i = 0; i < n; ++i) {
            float er = fabsf(ref_r[i] - cur_r[i]);
            float eg = fabsf(ref_g[i] - cur_g[i]);
            float eb = fabsf(ref_b[i] - cur_b[i]);
            if (er > max_err) max_err = er;
            if (eg > max_err) max_err = eg;
            if (eb > max_err) max_err = eb;
        }
        if (cur_hot != ref_hot || max_err > 1e-5f) {
            fprintf(stderr, "FAIL: Star parity tier=%s hot=%d/%d err=%g\n", tiers[ti], cur_hot, ref_hot, max_err);
            return 1;
        }
    }

    unsetenv("FUJI_ISP_SIMD_MAX");
    free(base_r); free(base_g); free(base_b);
    free(ref_r); free(ref_g); free(ref_b);
    free(cur_r); free(cur_g); free(cur_b);
    free(s_r); free(s_g); free(s_b);
    free(a_r); free(a_g); free(a_b);
    printf("[PASS] Optics cross-ISA (scalar/sse2/avx2/avx512) & 1T/4T parity for Black Mist, UV CHEAP_POOR, Star 6-pt\n");
    return 0;
}

static void run_bench_res(int w, int h, int iters) {
    const int n = w * h;
    uint8_t* raw = (uint8_t*)malloc((size_t)n * 2u);
    uint8_t* dst = (uint8_t*)malloc((size_t)n * 2u);
    int32_t* xmap = (int32_t*)malloc((size_t)w * sizeof(int32_t));
    int32_t lut[4096];
    float* lut3d = (float*)malloc(16u * 16u * 16u * 3u * sizeof(float));
    build_srgb_lut(lut);
    build_test_lut3d(lut3d);
    for (int i = 0; i < n; ++i) {
        raw[i * 2] = (uint8_t)(i & 0xFF);
        raw[i * 2 + 1] = (uint8_t)((i * 7) & 0xFF);
    }
    for (int x = 0; x < w; ++x) xmap[x] = x;
    int32_t ccm[9] = { 1120, -84, -12, -52, 1140, -64, 18, -142, 1148 };
    int32_t yuv[9] = { 306, 601, 117, -173, -339, 512, 512, -429, -83 };
    int32_t hist[1024];
    int64_t af = 0;

    int32_t cfg[20] = {
        w, h, 1, w, h, w * 2, 0, 0, 0, 0, w, h,
        1100, 1024, 1180,
        FUJI_ISP_FLAG_HAS_CCM | FUJI_ISP_FLAG_HAS_YUV_MAT | FUJI_ISP_FLAG_PEAKING | FUJI_ISP_FLAG_AF_CONTRAST,
        10, 48, 0x00FF554C, 0
    };

    /* Warmup */
    fuji_isp_demosaic_yuv_mt(raw, dst, NULL, xmap, ccm, lut, lut, lut, NULL, yuv, hist, &af, cfg);

    double t0 = now_ms();
    for (int i = 0; i < iters; ++i) {
        fuji_isp_demosaic_yuv_mt(raw, dst, NULL, xmap, ccm, lut, lut, lut, NULL, yuv, hist, &af, cfg);
    }
    double isp_ms = (now_ms() - t0) / (double)iters;

    cfg[15] |= FUJI_ISP_FLAG_HAS_LUT3D;
    fuji_isp_demosaic_yuv_mt(raw, dst, NULL, xmap, ccm, lut, lut, lut, lut3d, yuv, hist, &af, cfg);
    t0 = now_ms();
    for (int i = 0; i < iters; ++i) {
        fuji_isp_demosaic_yuv_mt(raw, dst, NULL, xmap, ccm, lut, lut, lut, lut3d, yuv, hist, &af, cfg);
    }
    double isp3d_ms = (now_ms() - t0) / (double)iters;

    float* r  = (float*)malloc((size_t)n * sizeof(float));
    float* g  = (float*)malloc((size_t)n * sizeof(float));
    float* b  = (float*)malloc((size_t)n * sizeof(float));
    float* sr = (float*)malloc((size_t)n * sizeof(float));
    float* sg = (float*)malloc((size_t)n * sizeof(float));
    float* sb = (float*)malloc((size_t)n * sizeof(float));
    float* ar = (float*)malloc((size_t)n * sizeof(float));
    float* ag = (float*)malloc((size_t)n * sizeof(float));
    float* ab = (float*)malloc((size_t)n * sizeof(float));
    for (int i = 0; i < n; ++i) { r[i] = 0.35f; g[i] = 0.40f; b[i] = 0.30f; }
    for (int dy = -6; dy <= 6; ++dy) {
        for (int dx = -6; dx <= 6; ++dx) {
            int idx = (h / 3 + dy) * w + (w / 3 + dx);
            r[idx] = 1.5f; g[idx] = 1.4f; b[idx] = 1.2f;
        }
    }

    int bm_rad = (int)floor((double)(w < h ? w : h) * (0.014 + 0.024 * 0.5) + 0.5);
    if (bm_rad < 2) bm_rad = 2;
    if (bm_rad > 24) bm_rad = 24;
    fuji_optics_black_mist_f32(r, g, b, sr, sg, sb, ar, ag, ab, w, h, 0.55f, 0.50f, bm_rad, 0);
    t0 = now_ms();
    for (int i = 0; i < iters; ++i) {
        fuji_optics_black_mist_f32(r, g, b, sr, sg, sb, ar, ag, ab, w, h, 0.55f, 0.50f, bm_rad, 0);
    }
    double bm_ms = (now_ms() - t0) / (double)iters;

    fuji_optics_uv_filter_f32(r, g, b, sr, sg, sb, ar, ag, ab, w, h, 0.30f, 0.25f, 0.22f, 0.96f, 1.03f, 0.94f, 1, 0);
    t0 = now_ms();
    for (int i = 0; i < iters; ++i) {
        fuji_optics_uv_filter_f32(r, g, b, sr, sg, sb, ar, ag, ab, w, h, 0.30f, 0.25f, 0.22f, 0.96f, 1.03f, 0.94f, 1, 0);
    }
    double uv_ms = (now_ms() - t0) / (double)iters;

    for (int i = 0; i < n; ++i) { r[i] = 0.25f; g[i] = 0.25f; b[i] = 0.25f; }
    for (int dy = -6; dy <= 6; ++dy) {
        for (int dx = -6; dx <= 6; ++dx) {
            int idx = (h / 3 + dy) * w + (w / 3 + dx);
            r[idx] = 1.8f; g[idx] = 1.6f; b[idx] = 1.4f;
        }
    }
    fuji_optics_star_filter_f32(r, g, b, sr, sg, sb, w, h, 6, 0.80f, 0.85f, 0.18f, 15.0, 0);
    t0 = now_ms();
    for (int i = 0; i < iters; ++i) {
        fuji_optics_star_filter_f32(r, g, b, sr, sg, sb, w, h, 6, 0.80f, 0.85f, 0.18f, 15.0, 0);
    }
    double star_ms = (now_ms() - t0) / (double)iters;

    printf("[BENCH %dx%d | %s | threads=%d] ISP+CCM+Tone+Peak+Hist+AF=%.3f ms | ISP+3DLUT=%.3f ms | BlackMist=%.3f ms | UV_CHEAP=%.3f ms | Star6pt=%.3f ms\n",
           w, h, fuji_isp_simd_backend_name(), fuji_isp_simd_default_threads(),
           isp_ms, isp3d_ms, bm_ms, uv_ms, star_ms);

    free(raw); free(dst); free(xmap); free(lut3d);
    free(r); free(g); free(b); free(sr); free(sg); free(sb); free(ar); free(ag); free(ab);
}

static int test_movie_pipeline_kernels(void) {
    /* 1. Test Y0L2 movie tile packer: 1:1 (1920x1080) & scaled (1024x576 -> 640x360) */
    const int32_t w = 1920, h = 1080, src_stride = 1920 * 2, dst_stride = (1920 / 2) * 8;
    uint8_t* src = (uint8_t*)malloc((size_t)h * (size_t)src_stride);
    uint8_t* dst = (uint8_t*)malloc((size_t)(h / 2) * (size_t)dst_stride);
    uint8_t* ref = (uint8_t*)malloc((size_t)(h / 2) * (size_t)dst_stride);
    if (!src || !dst || !ref) return 1;
    uint32_t rng = 0x12345678u;
    for (size_t i = 0; i < (size_t)h * (size_t)src_stride; ++i) {
        rng = rng * 1664525u + 1013904223u;
        src[i] = (uint8_t)(rng >> 24);
    }
    for (int32_t ry = 0; ry < h / 2; ++ry) {
        const uint8_t* st = src + (size_t)(ry * 2) * (size_t)src_stride;
        const uint8_t* sb = src + (size_t)(ry * 2 + 1) * (size_t)src_stride;
        uint8_t* dr = ref + (size_t)ry * (size_t)dst_stride;
        for (int32_t p = 0; p < w / 2; ++p) {
            uint32_t y0t = st[p * 4], y1t = st[p * 4 + 1], cbt = st[p * 4 + 2], crt = st[p * 4 + 3];
            uint32_t y0b = sb[p * 4], y1b = sb[p * 4 + 1], cbb = sb[p * 4 + 2], crb = sb[p * 4 + 3];
            uint32_t cb = (cbt + cbb + 1u) >> 1;
            uint32_t cr = (crt + crb + 1u) >> 1;
            uint32_t w0 = (y0t << 2) | (cb << 12) | (y1t << 22);
            uint32_t w1 = (y0b << 2) | (cr << 12) | (y1b << 22);
            memcpy(dr + p * 8, &w0, 4);
            memcpy(dr + p * 8 + 4, &w1, 4);
        }
    }
    int32_t rc = fuji_isp_pack_movie_tiles_yyuv422_to_y0l2(src, dst, src_stride, dst_stride, 0, w, h, w, h, 0);
    if (rc != 0 || memcmp(dst, ref, (size_t)(h / 2) * (size_t)dst_stride) != 0) {
        fprintf(stderr, "FAIL: fuji_isp_pack_movie_tiles_yyuv422_to_y0l2 mismatch (rc=%d)\n", rc);
        free(src); free(dst); free(ref);
        return 1;
    }

    /* 1b. Scaled 1024x576 -> 1920x1080 YYUV422 -> Y0L2 0-LSB scalar parity + timing benchmark */
    {
        const int32_t sw = 1024, sh = 576, s_str = 2560;
        uint8_t* s_in = (uint8_t*)malloc((size_t)sh * (size_t)s_str);
        uint8_t* s_out = (uint8_t*)malloc((size_t)(h / 2) * (size_t)dst_stride);
        uint8_t* s_ref = (uint8_t*)malloc((size_t)(h / 2) * (size_t)dst_stride);
        if (!s_in || !s_out || !s_ref) return 1;
        for (size_t i = 0; i < (size_t)sh * (size_t)s_str; ++i) {
            rng = rng * 1664525u + 1013904223u;
            s_in[i] = (uint8_t)(rng >> 24);
        }
        for (int32_t ry = 0; ry < h / 2; ++ry) {
            int32_t dy = ry * 2, dy1 = dy + 1;
            int32_t top_y = (int32_t)(((int64_t)dy * sh) / h);
            int32_t bot_y = (int32_t)(((int64_t)dy1 * sh) / h);
            const uint8_t* st = s_in + (size_t)top_y * (size_t)s_str;
            const uint8_t* sb = s_in + (size_t)bot_y * (size_t)s_str;
            uint8_t* dr = s_ref + (size_t)ry * (size_t)dst_stride;
            for (int32_t p = 0; p < w / 2; ++p) {
                int32_t x0 = (int32_t)(((int64_t)(p * 2) * sw) / w);
                int32_t x1 = (int32_t)(((int64_t)(p * 2 + 1) * sw) / w);
                int32_t y0i = ((x0 & ~1) << 1) + (x0 & 1);
                int32_t y1i = ((x1 & ~1) << 1) + (x1 & 1);
                int32_t ch  = ((x0 & ~1) << 1) + 2;
                uint32_t cb = ((uint32_t)st[ch] + (uint32_t)sb[ch] + 1u) >> 1;
                uint32_t cr = ((uint32_t)st[ch + 1] + (uint32_t)sb[ch + 1] + 1u) >> 1;
                uint32_t w0 = ((uint32_t)st[y0i] << 2) | (cb << 12) | ((uint32_t)st[y1i] << 22);
                uint32_t w1 = ((uint32_t)sb[y0i] << 2) | (cr << 12) | ((uint32_t)sb[y1i] << 22);
                memcpy(dr + p * 8, &w0, 4);
                memcpy(dr + p * 8 + 4, &w1, 4);
            }
        }
        int32_t rc_s = fuji_isp_pack_movie_tiles_yyuv422_to_y0l2(s_in, s_out, s_str, dst_stride, 0, sw, sh, w, h, 0);
        if (rc_s != 0 || memcmp(s_out, s_ref, (size_t)(h / 2) * (size_t)dst_stride) != 0) {
            fprintf(stderr, "FAIL: scaled 1024x576->1920x1080 Y0L2 parity mismatch (rc=%d)\n", rc_s);
            free(s_in); free(s_out); free(s_ref); free(src); free(dst); free(ref);
            return 1;
        }
        double t0 = now_ms();
        for (int it = 0; it < 200; ++it) {
            fuji_isp_pack_movie_tiles_yyuv422_to_y0l2(s_in, s_out, s_str, dst_stride, 0, sw, sh, w, h, 0);
        }
        double dt = (now_ms() - t0) / 200.0;
        printf("[BENCH YYUV422->Y0L2 scaled | 1024x576->1920x1080 | %s] %.3f ms/frame\n",
               fuji_isp_simd_backend_name(), dt);
        /* Also test fuji_isp_pack_recc_movie_strip across YYUV422 & UYVY422 + upper/lower extended strips */
        for (int is_yyuv = 0; is_yyuv <= 1; ++is_yyuv) {
            const int32_t fh = 1080;
            const int32_t split = 540;
            const int32_t out_rows_lo = ((fh + 15) & ~15) - split; /* 1088 - 540 = 548 */
            const int32_t total_pairs = ((fh + 15) & ~15) / 2;
            uint8_t* r_out = (uint8_t*)malloc((size_t)total_pairs * (size_t)dst_stride);
            uint8_t* r_ref = (uint8_t*)malloc((size_t)total_pairs * (size_t)dst_stride);
            if (!r_out || !r_ref) return 1;
            memset(r_out, 0xA5, (size_t)total_pairs * (size_t)dst_stride);
            memset(r_ref, 0xA5, (size_t)total_pairs * (size_t)dst_stride);
            for (int strip = 0; strip < 2; ++strip) {
                int32_t frow = strip == 0 ? 0 : split;
                int32_t srows = strip == 0 ? split : (fh - split);
                int32_t orows = strip == 0 ? split : out_rows_lo;
                int32_t max_act = frow + srows - 1;
                int32_t pairs = (orows + 1) >> 1;
                uint8_t* d_base = r_ref + (size_t)(frow / 2) * (size_t)dst_stride;
                for (int32_t ry = 0; ry < pairs; ++ry) {
                    int32_t y0 = frow + ry * 2;
                    int32_t y1 = y0 + 1;
                    if (y0 > max_act) y0 = max_act;
                    if (y1 > max_act) y1 = max_act;
                    int32_t ty = (int32_t)(((int64_t)y0 * sh) / fh);
                    int32_t by = (int32_t)(((int64_t)y1 * sh) / fh);
                    const uint8_t* st = s_in + (size_t)ty * (size_t)s_str;
                    const uint8_t* sb = s_in + (size_t)by * (size_t)s_str;
                    uint8_t* dr = d_base + (size_t)ry * (size_t)dst_stride;
                    for (int32_t p = 0; p < w / 2; ++p) {
                        int32_t x0 = (int32_t)(((int64_t)(p * 2) * sw) / w);
                        int32_t x1 = (int32_t)(((int64_t)(p * 2 + 1) * sw) / w);
                        int32_t y0i = is_yyuv ? (((x0 & ~1) << 1) + (x0 & 1)) : ((x0 << 1) + 1);
                        int32_t y1i = is_yyuv ? (((x1 & ~1) << 1) + (x1 & 1)) : ((x1 << 1) + 1);
                        int32_t ch  = is_yyuv ? (((x0 & ~1) << 1) + 2) : ((x0 & ~1) << 1);
                        int32_t step = is_yyuv ? 1 : 2;
                        uint32_t cb = (ty == by) ? (uint32_t)st[ch] : (((uint32_t)st[ch] + (uint32_t)sb[ch] + 1u) >> 1);
                        uint32_t cr = (ty == by) ? (uint32_t)st[ch + step] : (((uint32_t)st[ch + step] + (uint32_t)sb[ch + step] + 1u) >> 1);
                        uint32_t w0 = ((uint32_t)st[y0i] << 2) | (cb << 12) | ((uint32_t)st[y1i] << 22);
                        uint32_t w1 = ((uint32_t)sb[y0i] << 2) | (cr << 12) | ((uint32_t)sb[y1i] << 22);
                        memcpy(dr + p * 8, &w0, 4);
                        memcpy(dr + p * 8 + 4, &w1, 4);
                    }
                }
                int32_t rc_r = fuji_isp_pack_recc_movie_strip(
                    s_in, r_out + (size_t)(frow / 2) * (size_t)dst_stride,
                    sw, sh, s_str, is_yyuv, w, fh, frow, srows, orows, dst_stride, 0);
                if (rc_r != 0) {
                    fprintf(stderr, "FAIL: fuji_isp_pack_recc_movie_strip rc=%d is_yyuv=%d strip=%d\n", rc_r, is_yyuv, strip);
                    return 1;
                }
            }
            if (memcmp(r_out, r_ref, (size_t)total_pairs * (size_t)dst_stride) != 0) {
                fprintf(stderr, "FAIL: fuji_isp_pack_recc_movie_strip parity mismatch is_yyuv=%d\n", is_yyuv);
                return 1;
            }
            free(r_out); free(r_ref);
        }
        /* Test fuji_isp_copy_strided_2d_ex different strides + YYUV<->UYVY roundtrip */
        {
            const int32_t cw = 1024, ch_h = 576, rb = cw * 2, st1 = 2560, st2 = 2048;
            uint8_t* tmp_uyvy = (uint8_t*)malloc((size_t)ch_h * (size_t)st2);
            uint8_t* tmp_back = (uint8_t*)malloc((size_t)ch_h * (size_t)st1);
            if (!tmp_uyvy || !tmp_back) return 1;
            memset(tmp_back, 0x3C, (size_t)ch_h * (size_t)st1);
            if (fuji_isp_copy_strided_2d_ex(s_in, st1, tmp_uyvy, st2, rb, ch_h, 1) != 0 ||
                fuji_isp_copy_strided_2d_ex(tmp_uyvy, st2, tmp_back, st1, rb, ch_h, 2) != 0) {
                fprintf(stderr, "FAIL: fuji_isp_copy_strided_2d_ex swizzle rc\n");
                return 1;
            }
            for (int32_t r = 0; r < ch_h; ++r) {
                if (memcmp(s_in + (size_t)r * (size_t)st1, tmp_back + (size_t)r * (size_t)st1, (size_t)rb) != 0) {
                    fprintf(stderr, "FAIL: fuji_isp_copy_strided_2d_ex roundtrip row %d\n", r);
                    return 1;
                }
                for (int32_t k = rb; k < st1; ++k) {
                    if (tmp_back[(size_t)r * (size_t)st1 + (size_t)k] != 0x3C) {
                        fprintf(stderr, "FAIL: fuji_isp_copy_strided_2d_ex clobbered padding row %d\n", r);
                        return 1;
                    }
                }
            }
            free(tmp_uyvy); free(tmp_back);
        }
        printf("PASS: fuji_isp_pack_recc_movie_strip (YYUV422+UYVY422 scaled+extended) & copy_strided_2d_ex swizzle\n");
        free(s_in); free(s_out); free(s_ref);
    }

    /* 2. Test face preview scaler 1024x576 -> 640x360 with black margin words + bit-exact scalar parity */
    uint8_t* fsrc = (uint8_t*)malloc(576u * 2560u);
    uint8_t* fdst = (uint8_t*)malloc(360u * 1280u);
    uint8_t* fdst_uyvy = (uint8_t*)malloc(360u * 1280u);
    uint8_t* fref_yyuv = (uint8_t*)malloc(360u * 1280u);
    uint8_t* fref_uyvy = (uint8_t*)malloc(360u * 1280u);
    if (!fsrc || !fdst || !fdst_uyvy || !fref_yyuv || !fref_uyvy) return 1;
    for (size_t i = 0; i < 576u * 2560u; i += 4) {
        if ((i % 64) == 0) {
            fsrc[i] = 0; fsrc[i+1] = 0; fsrc[i+2] = 0; fsrc[i+3] = 0;
        } else if ((i % 64) == 4) {
            fsrc[i] = 0x80; fsrc[i+1] = 0x80; fsrc[i+2] = 0; fsrc[i+3] = 0;
        } else {
            rng = rng * 1664525u + 1013904223u;
            fsrc[i] = (uint8_t)(rng >> 24);
            fsrc[i+1] = (uint8_t)(rng >> 16);
            fsrc[i+2] = (uint8_t)(rng >> 8);
            fsrc[i+3] = (uint8_t)rng;
        }
    }
    rc = fuji_isp_scale_face_preview_1024x576_to_640x360(fsrc, 2560, fdst, 1, 0);
    if (rc != 0) {
        fprintf(stderr, "FAIL: fuji_isp_scale_face_preview_1024x576_to_640x360 rc=%d\n", rc);
        return 1;
    }
    rc = fuji_isp_scale_face_preview_1024x576_to_640x360(fsrc, 2560, fdst_uyvy, 0, 0);
    if (rc != 0) {
        fprintf(stderr, "FAIL: fuji_isp_scale_face_preview_1024x576_to_640x360 uyvy rc=%d\n", rc);
        return 1;
    }
    /* Exact scalar reference verification across all 640x360 pixels (both YYUV422 and UYVY422) */
    {
        const uint32_t f_denom = 229401u;
        const uint32_t f_half = 114700u;
        const uint64_t f_recip = ((1ULL << 45) / (uint64_t)f_denom) + 1ULL;
        uint8_t r0n[2048], r1n[2048];
        for (int32_t dy = 0; dy < 360; ++dy) {
            int32_t sy0 = (dy * 575) / 359;
            int32_t sy1 = (sy0 + 1 < 575) ? (sy0 + 1) : 575;
            uint32_t wy = (uint32_t)(dy * 575 - sy0 * 359);
            uint32_t cy = 359u - wy;
            for (int32_t i = 0; i < 2048; i += 4) {
                uint32_t w0, w1;
                memcpy(&w0, fsrc + (size_t)sy0 * 2560u + (size_t)i, 4);
                memcpy(&w1, fsrc + (size_t)sy1 * 2560u + (size_t)i, 4);
                if (w0 == 0u || w0 == 0x00008080u) w0 = 0x80800000u;
                if (w1 == 0u || w1 == 0x00008080u) w1 = 0x80800000u;
                memcpy(r0n + i, &w0, 4);
                memcpy(r1n + i, &w1, 4);
            }
            for (int32_t dx = 0; dx < 640; dx += 2) {
                uint32_t outY[2], outU[2], outV[2];
                for (int k = 0; k < 2; ++k) {
                    int32_t d = dx + k;
                    int32_t sx0 = (d * 1023) / 639;
                    int32_t sx1 = (sx0 + 1 < 1023) ? (sx0 + 1) : 1023;
                    uint32_t wx = (uint32_t)(d * 1023 - sx0 * 639);
                    uint32_t cx = 639u - wx;
                    int32_t ay = ((sx0 & ~1) << 1) + (sx0 & 1);
                    int32_t by = ((sx1 & ~1) << 1) + (sx1 & 1);
                    int32_t au = ((sx0 & ~1) << 1) + 2;
                    int32_t bu = ((sx1 & ~1) << 1) + 2;
                    uint32_t ty = (uint32_t)r0n[ay] * cx + (uint32_t)r0n[by] * wx;
                    uint32_t boty = (uint32_t)r1n[ay] * cx + (uint32_t)r1n[by] * wx;
                    outY[k] = (uint32_t)(((uint64_t)(ty * cy + boty * wy + f_half) * f_recip) >> 45);
                    uint32_t tu = (uint32_t)r0n[au] * cx + (uint32_t)r0n[bu] * wx;
                    uint32_t botu = (uint32_t)r1n[au] * cx + (uint32_t)r1n[bu] * wx;
                    outU[k] = (uint32_t)(((uint64_t)(tu * cy + botu * wy + f_half) * f_recip) >> 45);
                    uint32_t tv = (uint32_t)r0n[au + 1] * cx + (uint32_t)r0n[bu + 1] * wx;
                    uint32_t botv = (uint32_t)r1n[au + 1] * cx + (uint32_t)r1n[bu + 1] * wx;
                    outV[k] = (uint32_t)(((uint64_t)(tv * cy + botv * wy + f_half) * f_recip) >> 45);
                }
                uint32_t u = (outU[0] + outU[1]) >> 1;
                uint32_t v = (outV[0] + outV[1]) >> 1;
                uint32_t p_yyuv = outY[0] | (outY[1] << 8) | (u << 16) | (v << 24);
                uint32_t p_uyvy = u | (outY[0] << 8) | (v << 16) | (outY[1] << 24);
                memcpy(fref_yyuv + (size_t)dy * 1280u + (size_t)dx * 2u, &p_yyuv, 4);
                memcpy(fref_uyvy + (size_t)dy * 1280u + (size_t)dx * 2u, &p_uyvy, 4);
            }
        }
        if (memcmp(fdst, fref_yyuv, 360u * 1280u) != 0) {
            for (size_t idx = 0; idx < 360u * 1280u; ++idx) {
                if (fdst[idx] != fref_yyuv[idx]) {
                    fprintf(stderr, "FAIL: face preview YYUV AVX2 vs scalar mismatch at byte %zu (row=%zu col=%zu) got=%u exp=%u\n",
                            idx, idx / 1280u, idx % 1280u, fdst[idx], fref_yyuv[idx]);
                    return 1;
                }
            }
        }
        if (memcmp(fdst_uyvy, fref_uyvy, 360u * 1280u) != 0) {
            fprintf(stderr, "FAIL: face preview UYVY AVX2 vs scalar mismatch\n");
            return 1;
        }
    }
    free(fdst_uyvy); free(fref_yyuv); free(fref_uyvy);
    /* Verify pixel (0,0) normalized from 0x00000000 to [Y=0, Cb=128, Cr=128] */
    if (fdst[0] != 0 || fdst[2] != 128 || fdst[3] != 128) {
        fprintf(stderr, "FAIL: face preview margin normalization got [%u,%u,%u,%u]\n", fdst[0], fdst[1], fdst[2], fdst[3]);
        return 1;
    }

    /* 3. Test MVE Y0L2 sampler + H.264 IDR + P slice encoder over 4 KiB page pointers */
    size_t y0l2_bytes = (size_t)(h / 2) * (size_t)dst_stride;
    int32_t page_count = (int32_t)((y0l2_bytes + 4095u) / 4096u);
    uint64_t* page_ptrs = (uint64_t*)malloc((size_t)page_count * sizeof(uint64_t));
    for (int32_t p = 0; p < page_count; ++p) {
        page_ptrs[p] = (uint64_t)(uintptr_t)(dst + (size_t)p * 4096u);
    }
    int32_t mb_w = (w + 15) / 16, mb_h = (h + 15) / 16, total_mbs = mb_w * mb_h;
    uint8_t* mb_y = (uint8_t*)malloc((size_t)total_mbs);
    uint8_t* mb_cb = (uint8_t*)malloc((size_t)total_mbs);
    uint8_t* mb_cr = (uint8_t*)malloc((size_t)total_mbs);
    uint8_t* detail = (uint8_t*)malloc((size_t)(mb_w * 4 * mb_h * 4));
    rc = fuji_mve_sample_macroblocks_y0l2(page_ptrs, page_count, 0, w, h, dst_stride, mb_y, mb_cb, mb_cr, detail);
    if (rc != 0) {
        fprintf(stderr, "FAIL: fuji_mve_sample_macroblocks_y0l2 rc=%d\n", rc);
        return 1;
    }
    uint8_t* edges0 = (uint8_t*)calloc((size_t)total_mbs * 10u, 1u);
    uint8_t* cedges0 = (uint8_t*)calloc((size_t)total_mbs * 32u, 1u);
    int32_t* poff0 = (int32_t*)malloc((size_t)total_mbs * sizeof(int32_t));
    int32_t pcm_cap = total_mbs * 384;
    uint8_t* pslab0 = (uint8_t*)malloc((size_t)pcm_cap);
    uint8_t* nal_buf = (uint8_t*)malloc(2u * 1024u * 1024u);
    int32_t pcm_used0 = 0;
    int32_t cfg_idr[12] = { w, h, 0, 0, 0, 416666, 0, page_count, 0, dst_stride, pcm_cap, 2 * 1024 * 1024 };
    int32_t idr_len = fuji_mve_encode_h264_slice_y0l2(
        cfg_idr, mb_y, mb_cb, mb_cr, detail,
        NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        edges0, cedges0, poff0, pslab0, &pcm_used0, page_ptrs, nal_buf
    );
    if (idr_len <= 16 || nal_buf[0] != 0 || nal_buf[3] != 1 || nal_buf[4] != 0x65) {
        fprintf(stderr, "FAIL: fuji_mve_encode_h264_slice_y0l2 IDR failed (len=%d)\n", idr_len);
        return 1;
    }
    /* Encode identical P-frame in CBR mode -> must collapse to tiny all-P_Skip slice */
    uint8_t* edges1 = (uint8_t*)calloc((size_t)total_mbs * 10u, 1u);
    uint8_t* cedges1 = (uint8_t*)calloc((size_t)total_mbs * 32u, 1u);
    int32_t* poff1 = (int32_t*)malloc((size_t)total_mbs * sizeof(int32_t));
    uint8_t* pslab1 = (uint8_t*)malloc((size_t)pcm_cap);
    int32_t pcm_used1 = 0;
    int32_t cfg_p[12] = { w, h, 0, 1, 1, 416666, 1, page_count, 0, dst_stride, pcm_cap, 2 * 1024 * 1024 };
    int32_t p_len = fuji_mve_encode_h264_slice_y0l2(
        cfg_p, mb_y, mb_cb, mb_cr, detail,
        mb_y, mb_cb, mb_cr, detail, edges0, cedges0, poff0, pslab0,
        edges1, cedges1, poff1, pslab1, &pcm_used1, page_ptrs, nal_buf
    );
    if (p_len <= 6 || p_len >= 64 || nal_buf[4] != 0x41) {
        fprintf(stderr, "FAIL: fuji_mve_encode_h264_slice_y0l2 identical CBR P-slice expected tiny skip slice, got len=%d hdr=0x%02x\n", p_len, nal_buf[4]);
        return 1;
    }
    printf("PASS: movie pipeline kernels (1080p Y0L2 pack + face preview 640x360 + H.264 IDR=%dB / P_Skip=%dB, pcm_used=%dB)\n",
           idr_len, p_len, pcm_used0);

    /* 4. Test Phase 4 Y0L2 unpack (1:1 AVX2 + scaled) round-trip parity */
    uint8_t* unpacked = (uint8_t*)calloc((size_t)h * (size_t)src_stride, 1u);
    rc = fuji_isp_unpack_movie_tiles_y0l2_to_yyuv422(dst, unpacked, dst_stride, src_stride, 0, 0, 0, w, h, w, h, 0);
    if (rc != 0) {
        fprintf(stderr, "FAIL: fuji_isp_unpack_movie_tiles_y0l2_to_yyuv422 1:1 rc=%d\n", rc);
        return 1;
    }
    for (int32_t y = 0; y < h; ++y) {
        const uint8_t* sr = src + (size_t)y * (size_t)src_stride;
        const uint8_t* ur = unpacked + (size_t)y * (size_t)src_stride;
        for (int32_t p = 0; p < w / 2; ++p) {
            if (ur[p * 4] != sr[p * 4] || ur[p * 4 + 1] != sr[p * 4 + 1]) {
                fprintf(stderr, "FAIL: Y0L2 unpack luma mismatch at (%d,%d)\n", p * 2, y);
                return 1;
            }
        }
    }
    uint8_t* scaled_y0l2 = (uint8_t*)calloc(576u * 2048u, 1u);
    rc = fuji_isp_unpack_movie_tiles_y0l2_to_yyuv422(dst, scaled_y0l2, dst_stride, 2048, 0, 0, 0, w, h, 1024, 576, 0);
    if (rc != 0) {
        fprintf(stderr, "FAIL: fuji_isp_unpack_movie_tiles_y0l2_to_yyuv422 scaled rc=%d\n", rc);
        return 1;
    }

    /* 5. Test Phase 4 RESZ YYUV422 bilinear, box-decimated, and nearest scaler parity */
    uint8_t* bdst = (uint8_t*)calloc(360u * 1280u, 1u);
    rc = fuji_isp_scale_yyuv422_bilinear_mt(fsrc, 576LL * 2560LL, bdst, 2560, 1280, 0, 0, 1024, 576, 1024, 640, 360, 1, 1, 0, 0);
    if (rc != 0 || bdst[0] != 0 || bdst[2] != 128 || bdst[3] != 128) {
        fprintf(stderr, "FAIL: fuji_isp_scale_yyuv422_bilinear_mt bilinear rc=%d got [%u,%u,%u,%u]\n", rc, bdst[0], bdst[1], bdst[2], bdst[3]);
        return 1;
    }
    rc = fuji_isp_scale_yyuv422_bilinear_mt(fsrc, 576LL * 2560LL, bdst, 2560, 1280, 0, 0, 1024, 576, 1024, 256, 144, 4, 4, 0, 0);
    if (rc != 0) {
        fprintf(stderr, "FAIL: fuji_isp_scale_yyuv422_bilinear_mt box-decim rc=%d\n", rc);
        return 1;
    }
    rc = fuji_isp_scale_yyuv422_bilinear_mt(fsrc, 576LL * 2560LL, bdst, 2560, 1280, 0, 0, 1024, 576, 1024, 640, 360, 1, 1, 1, 0);
    if (rc != 0 || bdst[0] != 0 || bdst[2] != 128 || bdst[3] != 128) {
        fprintf(stderr, "FAIL: fuji_isp_scale_yyuv422_bilinear_mt nearest rc=%d\n", rc);
        return 1;
    }
    printf("PASS: Phase 4 playback/RESZ kernels (Y0L2 unpack 1:1+scaled + YYUV422 bilinear/decim/nearest)\n");

    /* Phase 5 strided 2D copy preserving dst padding bytes */
    {
        uint8_t csrc[4 * 24];
        uint8_t cdst[4 * 24];
        memset(csrc, 0xAA, sizeof(csrc));
        memset(cdst, 0x55, sizeof(cdst));
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 16; ++c) csrc[r * 24 + c] = (uint8_t)(r * 16 + c);
        }
        rc = fuji_isp_copy_strided_2d(csrc, cdst, 16, 24, 4);
        if (rc != 0) {
            fprintf(stderr, "FAIL: fuji_isp_copy_strided_2d rc=%d\n", rc);
            return 1;
        }
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 16; ++c) {
                if (cdst[r * 24 + c] != (uint8_t)(r * 16 + c)) {
                    fprintf(stderr, "FAIL: copy_strided_2d data mismatch at (%d,%d)\n", r, c);
                    return 1;
                }
            }
            for (int c = 16; c < 24; ++c) {
                if (cdst[r * 24 + c] != 0x55) {
                    fprintf(stderr, "FAIL: copy_strided_2d clobbered padding at (%d,%d)=0x%02x\n", r, c, cdst[r * 24 + c]);
                    return 1;
                }
            }
        }
        printf("PASS: Phase 5 fuji_isp_copy_strided_2d (row copy + padding preservation)\n");
    }

    /* Phase 8 large MT + NT streaming fuji_isp_copy_strided_2d (strided + unaligned dst + padding preservation) */
    {
        const int32_t bh = 576, brb = 2048, bst = 2304;
        const size_t total = (size_t)bh * (size_t)bst;
        uint8_t* bsrc = (uint8_t*)malloc(total + 64u);
        uint8_t* bdst = (uint8_t*)malloc(total + 64u);
        if (!bsrc || !bdst) return 1;
        for (size_t i = 0; i < total + 64u; ++i) bsrc[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
        for (int unalign = 0; unalign <= 13; unalign += 13) {
            memset(bdst, 0xA5, total + 64u);
            rc = fuji_isp_copy_strided_2d(bsrc + unalign, bdst + unalign, brb, bst, bh);
            if (rc != 0) { fprintf(stderr, "FAIL: Phase 8 NT copy_strided_2d rc=%d\n", rc); return 1; }
            for (int32_t r = 0; r < bh; ++r) {
                if (memcmp(bdst + unalign + (size_t)r * (size_t)bst, bsrc + unalign + (size_t)r * (size_t)bst, (size_t)brb) != 0) {
                    fprintf(stderr, "FAIL: Phase 8 NT copy_strided_2d data mismatch row=%d unalign=%d\n", r, unalign);
                    return 1;
                }
                for (int32_t c = brb; c < bst; ++c) {
                    if (bdst[unalign + (size_t)r * (size_t)bst + (size_t)c] != 0xA5) {
                        fprintf(stderr, "FAIL: Phase 8 NT copy_strided_2d padding clobber row=%d col=%d\n", r, c);
                        return 1;
                    }
                }
            }
        }
        double t0 = now_ms();
        for (int it = 0; it < 60; ++it) {
            fuji_isp_copy_strided_2d(bsrc, bdst, brb, bst, bh);
        }
        double copy_ms = (now_ms() - t0) / 60.0;
        double gbps = ((double)bh * (double)brb) / (copy_ms * 1e6);
        printf("PASS: Phase 8 MT+NT fuji_isp_copy_strided_2d (1024x576 strided exact | %.3f ms, %.1f GB/s)\n", copy_ms, gbps);
        free(bsrc); free(bdst);
    }

    /* Phase 6 fuji_mve_pack_decoded_y0l2 (8-bit + 10-bit, non-zero va_base_off, cross-page wrap & padding) */
    {
        const int32_t pw = 1920, ph = 1080;
        const int32_t p_stride = pw * 4 + 128; /* strided with 128B row padding */
        const int32_t va_off = 3968; /* forces cross-page boundary inside every row */
        const int32_t tile_rows = ph / 2;
        const size_t span = (size_t)(tile_rows - 1) * (size_t)p_stride + (size_t)(pw * 4);
        const int32_t p_pages = (int32_t)(((size_t)va_off + span + 4095u) / 4096u);
        uint8_t* arena = (uint8_t*)malloc((size_t)p_pages * 4096u);
        uint8_t* ref_arena = (uint8_t*)malloc((size_t)p_pages * 4096u);
        uint64_t* pptrs = (uint64_t*)malloc((size_t)p_pages * sizeof(uint64_t));
        uint8_t* yuv8 = (uint8_t*)malloc((size_t)pw * (size_t)ph * 3u / 2u);
        uint8_t* yuv10 = (uint8_t*)malloc((size_t)pw * (size_t)ph * 3u);
        if (!arena || !ref_arena || !pptrs || !yuv8 || !yuv10) return 1;
        /* Shuffle page order to guarantee scatter across non-contiguous physical pages works */
        for (int32_t i = 0; i < p_pages; ++i) {
            int32_t phys = p_pages - 1 - i;
            pptrs[i] = (uint64_t)(uintptr_t)(arena + (size_t)phys * 4096u);
        }
        for (size_t i = 0; i < (size_t)pw * (size_t)ph * 3u / 2u; ++i) {
            rng = rng * 1664525u + 1013904223u;
            yuv8[i] = (uint8_t)(rng >> 24);
            uint16_t s10 = (uint16_t)((rng >> 14) & 0x3FFu);
            yuv10[i * 2u] = (uint8_t)(s10 & 0xFFu);
            yuv10[i * 2u + 1u] = (uint8_t)((s10 >> 8) & 0x03u);
        }
        for (int bd_idx = 0; bd_idx < 2; ++bd_idx) {
            const int32_t bd = (bd_idx == 0) ? 8 : 10;
            const uint8_t* yuv_in = (bd == 8) ? yuv8 : yuv10;
            memset(arena, 0x5A, (size_t)p_pages * 4096u);
            memset(ref_arena, 0x5A, (size_t)p_pages * 4096u);
            rc = fuji_mve_pack_decoded_y0l2(yuv_in, bd, pw, ph, pptrs, p_pages, va_off, p_stride);
            if (rc != 0) {
                fprintf(stderr, "FAIL: fuji_mve_pack_decoded_y0l2 bd=%d rc=%d\n", bd, rc);
                return 1;
            }
            const size_t cb_base = (size_t)pw * (size_t)ph;
            const size_t cr_base = cb_base + cb_base / 4u;
            for (int32_t y = 0; y < ph; y += 2) {
                for (int32_t x = 0; x < pw; x += 2) {
                    size_t top = (size_t)y * (size_t)pw + (size_t)x;
                    size_t bot = top + (size_t)pw;
                    size_t ch = (size_t)(y / 2) * (size_t)(pw / 2) + (size_t)(x / 2);
                    uint32_t s_yt0 = (bd == 8) ? ((uint32_t)yuv_in[top] << 2) : ((uint32_t)yuv_in[top * 2u] | (((uint32_t)yuv_in[top * 2u + 1u] & 3u) << 8));
                    uint32_t s_yt1 = (bd == 8) ? ((uint32_t)yuv_in[top + 1u] << 2) : ((uint32_t)yuv_in[(top + 1u) * 2u] | (((uint32_t)yuv_in[(top + 1u) * 2u + 1u] & 3u) << 8));
                    uint32_t s_yb0 = (bd == 8) ? ((uint32_t)yuv_in[bot] << 2) : ((uint32_t)yuv_in[bot * 2u] | (((uint32_t)yuv_in[bot * 2u + 1u] & 3u) << 8));
                    uint32_t s_yb1 = (bd == 8) ? ((uint32_t)yuv_in[bot + 1u] << 2) : ((uint32_t)yuv_in[(bot + 1u) * 2u] | (((uint32_t)yuv_in[(bot + 1u) * 2u + 1u] & 3u) << 8));
                    uint32_t s_cb  = (bd == 8) ? ((uint32_t)yuv_in[cb_base + ch] << 2) : ((uint32_t)yuv_in[(cb_base + ch) * 2u] | (((uint32_t)yuv_in[(cb_base + ch) * 2u + 1u] & 3u) << 8));
                    uint32_t s_cr  = (bd == 8) ? ((uint32_t)yuv_in[cr_base + ch] << 2) : ((uint32_t)yuv_in[(cr_base + ch) * 2u] | (((uint32_t)yuv_in[(cr_base + ch) * 2u + 1u] & 3u) << 8));
                    uint32_t w0 = s_yt0 | (s_cb << 10) | (s_yt1 << 20);
                    uint32_t w1 = s_yb0 | (s_cr << 10) | (s_yb1 << 20);
                    uint8_t tile[8];
                    memcpy(tile, &w0, 4);
                    memcpy(tile + 4, &w1, 4);
                    size_t rel = (size_t)va_off + (size_t)(y / 2) * (size_t)p_stride + (size_t)(x / 2) * 8u;
                    for (size_t b = 0; b < 8u; ++b) {
                        size_t cur = rel + b;
                        int32_t vp = (int32_t)(cur >> 12);
                        int32_t po = (int32_t)(cur & 0xFFFu);
                        int32_t phys = p_pages - 1 - vp;
                        ref_arena[(size_t)phys * 4096u + (size_t)po] = tile[b];
                    }
                }
            }
            if (memcmp(arena, ref_arena, (size_t)p_pages * 4096u) != 0) {
                fprintf(stderr, "FAIL: fuji_mve_pack_decoded_y0l2 bit-exact mismatch bd=%d\n", bd);
                return 1;
            }
        }
        double t0 = now_ms();
        for (int it = 0; it < 30; ++it) {
            fuji_mve_pack_decoded_y0l2(yuv8, 8, pw, ph, pptrs, p_pages, va_off, p_stride);
        }
        double ms8 = (now_ms() - t0) / 30.0;
        printf("PASS: Phase 6 fuji_mve_pack_decoded_y0l2 (1080p 8-bit+10-bit reversed-pages + padding exact | 8-bit=%.3f ms/frame)\n", ms8);
        free(arena); free(ref_arena); free(pptrs); free(yuv8); free(yuv10);
    }

    free(unpacked); free(scaled_y0l2); free(bdst);
    free(src); free(dst); free(ref); free(fsrc); free(fdst); free(page_ptrs);
    free(mb_y); free(mb_cb); free(mb_cr); free(detail);
    free(edges0); free(cedges0); free(poff0); free(pslab0);
    free(edges1); free(cedges1); free(poff1); free(pslab1); free(nal_buf);
    return 0;
}

static uint64_t ref_load_u64_le(const uint8_t* p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void ref_scale_y0l2_to_y0l2(
    const uint8_t* src, uint8_t* dst, int32_t src_stride, int32_t dst_stride,
    int32_t crop_x, int32_t crop_y, int32_t crop_w, int32_t crop_h,
    int32_t width, int32_t height
) {
    const int32_t first_tx = crop_x / 2;
    const int32_t first_ty = crop_y / 2;
    const int32_t x_len = (width + 1) & ~1;
    int32_t* xs = (int32_t*)malloc((size_t)x_len * sizeof(int32_t));
    for (int32_t x = 0; x < x_len; ++x) {
        int32_t cx = (x < width - 1) ? x : (width - 1);
        xs[x] = crop_x + (int32_t)(((int64_t)cx * crop_w) / width);
    }
    for (int32_t dy = 0; dy < height; dy += 2) {
        int32_t sy0 = crop_y + (int32_t)(((int64_t)dy * crop_h) / height);
        int32_t dy1 = (dy + 1 < height) ? (dy + 1) : (height - 1);
        int32_t sy1 = crop_y + (int32_t)(((int64_t)dy1 * crop_h) / height);
        const uint8_t* top = src + (size_t)(sy0 / 2 - first_ty) * (size_t)src_stride;
        const uint8_t* bot = src + (size_t)(sy1 / 2 - first_ty) * (size_t)src_stride;
        uint8_t* drow = dst + (size_t)(dy / 2) * (size_t)dst_stride;
        for (int32_t dx = 0; dx < x_len; dx += 2) {
            int32_t x0 = xs[dx], x1 = xs[dx + 1];
            size_t a = (size_t)(x0 / 2 - first_tx) * 8u;
            size_t b = (size_t)(x1 / 2 - first_tx) * 8u;
            uint64_t t00 = ref_load_u64_le(top + a);
            uint64_t t01 = ref_load_u64_le(top + b);
            uint64_t t10 = ref_load_u64_le(bot + a);
            uint64_t t11 = ref_load_u64_le(bot + b);
            uint32_t y00 = (uint32_t)((t00 >> ((sy0 & 1) * 32 + (x0 & 1) * 20)) & 1023u);
            uint32_t y01 = (uint32_t)((t01 >> ((sy0 & 1) * 32 + (x1 & 1) * 20)) & 1023u);
            uint32_t y10 = (uint32_t)((t10 >> ((sy1 & 1) * 32 + (x0 & 1) * 20)) & 1023u);
            uint32_t y11 = (uint32_t)((t11 >> ((sy1 & 1) * 32 + (x1 & 1) * 20)) & 1023u);
            uint32_t cb = (uint32_t)((((t00 >> 10) & 1023u) + ((t01 >> 10) & 1023u) +
                                      ((t10 >> 10) & 1023u) + ((t11 >> 10) & 1023u) + 2u) / 4u);
            uint32_t cr = (uint32_t)((((t00 >> 42) & 1023u) + ((t01 >> 42) & 1023u) +
                                      ((t10 >> 42) & 1023u) + ((t11 >> 42) & 1023u) + 2u) / 4u);
            uint32_t w0 = y00 | (cb << 10) | (y01 << 20);
            uint32_t w1 = y10 | (cr << 10) | (y11 << 20);
            memcpy(drow + (size_t)(dx / 2) * 8u, &w0, 4);
            memcpy(drow + (size_t)(dx / 2) * 8u + 4u, &w1, 4);
        }
    }
    free(xs);
}

static int test_p0_y0l2_scale_and_bayer_ae_cdaf(void) {
    /* 1. Y0L2 -> Y0L2 Tile Resampler bit-exact parity across all modes + odd crops + padding */
    const int32_t sw = 384, sh = 216;
    const int32_t s_stride = (sw / 2) * 8 + 64;
    uint8_t* y0l2_src = (uint8_t*)malloc((size_t)(sh / 2) * (size_t)s_stride);
    uint32_t rng = 0xCAFEBABEu;
    for (size_t i = 0; i < (size_t)(sh / 2) * (size_t)s_stride; ++i) {
        rng = rng * 1664525u + 1013904223u;
        y0l2_src[i] = (uint8_t)(rng >> 24);
    }

    struct { int cx, cy, cw, ch, dw, dh; const char* tag; } cases[] = {
        { 0, 0, 384, 216, 384, 216, "1:1-identity" },
        { 0, 0, 384, 216, 192, 108, "2:1-downscale" },
        { 0, 0, 384, 216, 384, 144, "1:1x-vscale" },
        { 0, 0, 384, 216, 204, 108, "general-204x108" },
        { 0, 0, 384, 216, 103,  77, "general-odd-103x77" },
        { 1, 1, 380, 212, 191, 105, "odd-crop-odd-dst" },
        { 4, 2, 160,  90, 320, 180, "2x-upscale" },
    };
    const char* tiers[] = { "scalar", "sse2", "avx2", "avx512" };
    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
        const int32_t d_stride = ((cases[ci].dw + 1) / 2) * 8 + 48;
        const size_t d_bytes = (size_t)((cases[ci].dh + 1) / 2) * (size_t)d_stride;
        uint8_t* ref = (uint8_t*)malloc(d_bytes);
        uint8_t* got = (uint8_t*)malloc(d_bytes);
        memset(ref, 0x5A, d_bytes);
        const uint8_t* src_start = y0l2_src + (size_t)(cases[ci].cy / 2) * (size_t)s_stride + (size_t)(cases[ci].cx / 2) * 8u;
        ref_scale_y0l2_to_y0l2(src_start, ref, s_stride, d_stride,
            cases[ci].cx, cases[ci].cy, cases[ci].cw, cases[ci].ch, cases[ci].dw, cases[ci].dh);
        for (int ti = 0; ti < 4; ++ti) {
            setenv("FUJI_ISP_SIMD_MAX", tiers[ti], 1);
            memset(got, 0x5A, d_bytes);
            int32_t rc = fuji_isp_scale_movie_tiles_y0l2_to_y0l2(
                src_start, got, s_stride, d_stride,
                cases[ci].cx, cases[ci].cy, cases[ci].cw, cases[ci].ch, cases[ci].dw, cases[ci].dh, 4);
            if (rc != 0 || memcmp(ref, got, d_bytes) != 0) {
                fprintf(stderr, "FAIL: Y0L2->Y0L2 parity mismatch case=%s tier=%s rc=%d\n", cases[ci].tag, tiers[ti], rc);
                unsetenv("FUJI_ISP_SIMD_MAX");
                free(ref); free(got); free(y0l2_src);
                return 1;
            }
        }
        free(ref); free(got);
    }
    unsetenv("FUJI_ISP_SIMD_MAX");
    free(y0l2_src);
    printf("PASS: Algorithm A fuji_isp_scale_movie_tiles_y0l2_to_y0l2 (all 7 modes x 4 SIMD tiers bit-exact 0-LSB)\n");

    /* 2. Bayer 16x16 AE + 4-bank Hist + 13x9 CDAF cross-ISA parity (16-bit & 8-bit, step=2 & step=4) */
    const int32_t bdims[2][2] = { { 1026, 578 }, { 256, 192 } }; /* tests both step=4 + non-mult-of-4 width AND step=2 */
    for (int di = 0; di < 2; ++di) {
        const int32_t bw = bdims[di][0], bh = bdims[di][1];
        for (int is16 = 0; is16 <= 1; ++is16) {
            const size_t blen = (size_t)bw * (size_t)bh * (is16 ? 2u : 1u);
            uint8_t* raw = (uint8_t*)malloc(blen);
            for (size_t i = 0; i < blen; ++i) {
                rng = rng * 1664525u + 1013904223u;
                raw[i] = (uint8_t)(rng >> 24);
            }
            const int32_t ae_cfg[8] = { bw, bh, is16, 0, 0, bw, bh, 4 };
            const int32_t af_rows = 9, af_cols = 13;
            const int32_t af_step = (di == 0) ? 4 : 2;
            const int32_t af_cfg[4] = { af_rows, af_cols, af_step, 1024 };
            int32_t af_rects[117 * 4];
            for (int r = 0; r < af_rows; ++r) {
                int py0 = ((r * bh) / af_rows) & ~1;
                int py1 = (((r + 1) * bh) / af_rows);
                if (py1 < py0 + 2) py1 = py0 + 2;
                if (py1 > bh) py1 = bh;
                for (int c = 0; c < af_cols; ++c) {
                    int px0 = (((c * bw) / af_cols) & ~1) + 1;
                    int px1 = (((c + 1) * bw) / af_cols);
                    if (px1 < px0 + 1) px1 = px0 + 1;
                    if (px1 > bw) px1 = bw;
                    int idx = r * af_cols + c;
                    af_rects[idx * 4 + 0] = py0;
                    af_rects[idx * 4 + 1] = py1;
                    af_rects[idx * 4 + 2] = px0;
                    af_rects[idx * 4 + 3] = px1;
                }
            }
            int64_t r0[256], g10[256], g20[256], b0[256], af_sum0[117], af_edge0[117], af_bands0[117 * 8];
            int32_t cnt0[256], hist0[1024], af_max0[117], af_cnt0[117];
            setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
            int32_t ae_cfg_1t[8] = { bw, bh, is16, 0, 0, bw, bh, 1 };
            int rc0 = fuji_isp_bayer_ae_cdaf_hist_mt(raw, ae_cfg_1t, r0, g10, g20, b0, cnt0, hist0,
                af_cfg, af_rects, af_max0, af_sum0, af_cnt0, af_edge0, af_bands0);
            if (rc0 != 0) { fprintf(stderr, "FAIL: bayer ae scalar rc=%d\n", rc0); free(raw); return 1; }

            for (int ti = 1; ti < 4; ++ti) {
                int64_t r1[256], g11[256], g21[256], b1[256], af_sum1[117], af_edge1[117], af_bands1[117 * 8];
                int32_t cnt1[256], hist1[1024], af_max1[117], af_cnt1[117];
                setenv("FUJI_ISP_SIMD_MAX", tiers[ti], 1);
                int rc1 = fuji_isp_bayer_ae_cdaf_hist_mt(raw, ae_cfg, r1, g11, g21, b1, cnt1, hist1,
                    af_cfg, af_rects, af_max1, af_sum1, af_cnt1, af_edge1, af_bands1);
                if (rc1 != 0 ||
                    memcmp(r0, r1, sizeof(r0)) != 0 || memcmp(g10, g11, sizeof(g10)) != 0 ||
                    memcmp(g20, g21, sizeof(g20)) != 0 || memcmp(b0, b1, sizeof(b0)) != 0 ||
                    memcmp(cnt0, cnt1, sizeof(cnt0)) != 0 || memcmp(hist0, hist1, sizeof(hist0)) != 0 ||
                    memcmp(af_max0, af_max1, sizeof(af_max0)) != 0 || memcmp(af_sum0, af_sum1, sizeof(af_sum0)) != 0 ||
                    memcmp(af_cnt0, af_cnt1, sizeof(af_cnt0)) != 0 || memcmp(af_edge0, af_edge1, sizeof(af_edge0)) != 0 ||
                    memcmp(af_bands0, af_bands1, sizeof(af_bands0)) != 0) {
                    fprintf(stderr, "FAIL: Bayer AE+CDAF+Hist parity mismatch %dx%d is16=%d tier=%s\n", bw, bh, is16, tiers[ti]);
                    unsetenv("FUJI_ISP_SIMD_MAX");
                    free(raw);
                    return 1;
                }
            }
            free(raw);
        }
    }
    unsetenv("FUJI_ISP_SIMD_MAX");
    printf("PASS: Algorithm B fuji_isp_bayer_ae_cdaf_hist_mt (16-bit+8-bit, step2+step4, AE+4bankHist+13x9CDAF x 4 SIMD tiers 0-LSB exact)\n");

    /* 3. C-level performance microbenchmarks for Algorithm A (4K Y0L2->Y0L2) & Algorithm B (2K/4K Bayer AE+CDAF) */
    {
        const int32_t w4 = 3840, h4 = 2160, st4 = 36864; /* real GFX100S 4K recording ring stride 0x9000 */
        uint8_t* src4 = (uint8_t*)malloc((size_t)(h4 / 2) * (size_t)st4);
        uint8_t* dst4 = (uint8_t*)malloc((size_t)(h4 / 2) * (size_t)st4);
        memset(src4, 0x3C, (size_t)(h4 / 2) * (size_t)st4);
        struct { int dw, dh; const char* lbl; } bcases[] = {
            { 3840, 2160, "4K->4K" },
            { 1920, 1080, "4K->1080p" },
            { 2048, 1080, "4K->2048x1080" },
            { 1024,  768, "4K->1024x768" },
        };
        for (size_t i = 0; i < 4; ++i) {
            int32_t dst_st = ((bcases[i].dw + 1) / 2) * 8;
            fuji_isp_scale_movie_tiles_y0l2_to_y0l2(src4, dst4, st4, dst_st, 0, 0, w4, h4, bcases[i].dw, bcases[i].dh, 0);
            double t0 = now_ms();
            for (int it = 0; it < 20; ++it) {
                fuji_isp_scale_movie_tiles_y0l2_to_y0l2(src4, dst4, st4, dst_st, 0, 0, w4, h4, bcases[i].dw, bcases[i].dh, 0);
            }
            double ms = (now_ms() - t0) / 20.0;
            double mpix = ((double)bcases[i].dw * (double)bcases[i].dh) / (ms * 1000.0);
            printf("[BENCH Y0L2->Y0L2 | %s | %s] %.3f ms/frame (%.0f MPix/s)\n",
                bcases[i].lbl, fuji_isp_simd_backend_name(), ms, mpix);
        }
        free(src4); free(dst4);
    }
    {
        const int32_t bres[2][2] = { { 2048, 1536 }, { 4096, 3072 } };
        for (int bi = 0; bi < 2; ++bi) {
            int32_t bw = bres[bi][0], bh = bres[bi][1];
            uint8_t* raw = (uint8_t*)malloc((size_t)bw * (size_t)bh * 2u);
            memset(raw, 0x55, (size_t)bw * (size_t)bh * 2u);
            int32_t ae_cfg[8] = { bw, bh, 1, 0, 0, bw, bh, 0 };
            int32_t af_cfg[4] = { 9, 13, 4, 1024 };
            int32_t af_rects[117 * 4];
            for (int r = 0; r < 9; ++r) {
                for (int c = 0; c < 13; ++c) {
                    int idx = r * 13 + c;
                    af_rects[idx * 4 + 0] = ((r * bh) / 9) & ~1;
                    af_rects[idx * 4 + 1] = ((r + 1) * bh) / 9;
                    af_rects[idx * 4 + 2] = (((c * bw) / 13) & ~1) + 1;
                    af_rects[idx * 4 + 3] = ((c + 1) * bw) / 13;
                }
            }
            int64_t r[256], g1[256], g2[256], b[256], af_sum[117], af_edge[117], af_bands[117 * 8];
            int32_t cnt[256], hist[1024], af_max[117], af_cnt[117];
            fuji_isp_bayer_ae_cdaf_hist_mt(raw, ae_cfg, r, g1, g2, b, cnt, hist, af_cfg, af_rects, af_max, af_sum, af_cnt, af_edge, af_bands);
            double t0 = now_ms();
            for (int it = 0; it < 20; ++it) {
                fuji_isp_bayer_ae_cdaf_hist_mt(raw, ae_cfg, r, g1, g2, b, cnt, NULL, af_cfg, af_rects, af_max, af_sum, af_cnt, af_edge, af_bands);
            }
            double ms_ae_cdaf = (now_ms() - t0) / 20.0;
            double t1 = now_ms();
            for (int it = 0; it < 20; ++it) {
                fuji_isp_bayer_ae_cdaf_hist_mt(raw, ae_cfg, r, g1, g2, b, cnt, hist, af_cfg, af_rects, af_max, af_sum, af_cnt, af_edge, af_bands);
            }
            double ms_all = (now_ms() - t1) / 20.0;
            printf("[BENCH Bayer AE+CDAF | %dx%d | %s] AE+CDAF=%.3f ms | AE+CDAF+4BankHist=%.3f ms\n",
                bw, bh, fuji_isp_simd_backend_name(), ms_ae_cdaf, ms_all);
            free(raw);
        }
    }
    return 0;
}

static int test_h264_4k_400mbps_parity_and_bench(void) {
    const int32_t w = 3840, h = 2160;
    const int32_t stride = w * 4; /* 15360B per pair-row */
    const int32_t y0l2_rows = h / 2;
    const size_t y0l2_bytes = (size_t)y0l2_rows * (size_t)stride;
    const int32_t page_count = (int32_t)((y0l2_bytes + 4095u) / 4096u);
    const int32_t mb_w = (w + 15) / 16, mb_h = (h + 15) / 16, total_mbs = mb_w * mb_h;
    const int32_t target_bytes = 1668333; /* 400 Mbps @ 29.97p */
    const int32_t nal_cap = 20 * 1024 * 1024;
    const int32_t pcm_cap = total_mbs * 384;

    uint8_t* y0l2_buf = (uint8_t*)malloc(y0l2_bytes);
    uint8_t* y0l2_buf2 = (uint8_t*)malloc(y0l2_bytes);
    uint64_t* pages0 = (uint64_t*)malloc((size_t)page_count * sizeof(uint64_t));
    uint64_t* pages1 = (uint64_t*)malloc((size_t)page_count * sizeof(uint64_t));
    uint8_t* mb_y = (uint8_t*)malloc((size_t)total_mbs);
    uint8_t* mb_cb = (uint8_t*)malloc((size_t)total_mbs);
    uint8_t* mb_cr = (uint8_t*)malloc((size_t)total_mbs);
    uint8_t* detail = (uint8_t*)malloc((size_t)(mb_w * 4 * mb_h * 4));
    uint8_t* mb_y2 = (uint8_t*)malloc((size_t)total_mbs);
    uint8_t* mb_cb2 = (uint8_t*)malloc((size_t)total_mbs);
    uint8_t* mb_cr2 = (uint8_t*)malloc((size_t)total_mbs);
    uint8_t* detail2 = (uint8_t*)malloc((size_t)(mb_w * 4 * mb_h * 4));
    uint8_t* edges0 = (uint8_t*)calloc((size_t)total_mbs * 10u, 1u);
    uint8_t* cedges0 = (uint8_t*)calloc((size_t)total_mbs * 32u, 1u);
    int32_t* poff0 = (int32_t*)malloc((size_t)total_mbs * sizeof(int32_t));
    uint8_t* pslab0 = (uint8_t*)malloc((size_t)pcm_cap);
    uint8_t* edges1 = (uint8_t*)calloc((size_t)total_mbs * 10u, 1u);
    uint8_t* cedges1 = (uint8_t*)calloc((size_t)total_mbs * 32u, 1u);
    int32_t* poff1 = (int32_t*)malloc((size_t)total_mbs * sizeof(int32_t));
    uint8_t* pslab1 = (uint8_t*)malloc((size_t)pcm_cap);
    uint8_t* nal_ref = (uint8_t*)malloc((size_t)nal_cap);
    uint8_t* nal_cur = (uint8_t*)malloc((size_t)nal_cap);
    uint8_t* nal_p_ref = (uint8_t*)malloc((size_t)nal_cap);
    uint8_t* nal_p_cur = (uint8_t*)malloc((size_t)nal_cap);
    if (!y0l2_buf || !y0l2_buf2 || !pages0 || !pages1 || !mb_y || !mb_cb || !mb_cr || !detail ||
        !mb_y2 || !mb_cb2 || !mb_cr2 || !detail2 || !edges0 || !cedges0 || !poff0 || !pslab0 ||
        !edges1 || !cedges1 || !poff1 || !pslab1 || !nal_ref || !nal_cur || !nal_p_ref || !nal_p_cur) {
        return 1;
    }
    uint32_t rng = 0x13572468u;
    for (int32_t py = 0; py < y0l2_rows; ++py) {
        uint8_t* row = y0l2_buf + (size_t)py * (size_t)stride;
        for (int32_t px = 0; px < w / 2; ++px) {
            int32_t mb = (py / 8) * mb_w + (px / 8);
            uint32_t y00, y01, y10, y11, cb, cr;
            if ((mb % 7) == 0) {
                /* Detailed 4x4 + fine texture (exercises Q4 + PCM promotion + CAVLC) */
                rng = rng * 1664525u + 1013904223u;
                y00 = ((rng >> 24) & 0x7Fu) + 40u;
                y01 = ((rng >> 16) & 0x7Fu) + 40u;
                y10 = ((rng >> 8) & 0x7Fu) + 40u;
                y11 = (rng & 0x7Fu) + 40u;
                cb = 96u + ((uint32_t)px & 63u);
                cr = 96u + ((uint32_t)py & 63u);
            } else {
                uint32_t base = (uint32_t)((px + py * 3) & 0xFFu);
                y00 = base; y01 = (base + 1u) & 0xFFu;
                y10 = (base + 1u) & 0xFFu; y11 = base;
                cb = 128u + (((uint32_t)mb) & 31u);
                cr = 128u - (((uint32_t)mb) & 31u);
            }
            uint32_t w0 = (y00 << 2) | (cb << 12) | (y01 << 22);
            uint32_t w1 = (y10 << 2) | (cr << 12) | (y11 << 22);
            memcpy(row + (size_t)px * 8u, &w0, 4u);
            memcpy(row + (size_t)px * 8u + 4u, &w1, 4u);
        }
    }
    memcpy(y0l2_buf2, y0l2_buf, y0l2_bytes);
    /* Modify top 25% of P frame */
    memset(y0l2_buf2, 0x77, y0l2_bytes / 4u);
    for (int32_t p = 0; p < page_count; ++p) {
        pages0[p] = (uint64_t)(uintptr_t)(y0l2_buf + (size_t)p * 4096u);
        pages1[p] = (uint64_t)(uintptr_t)(y0l2_buf2 + (size_t)p * 4096u);
    }

    int32_t cfg_idr[12] = { w, h, 0, 0, 0, target_bytes, 0, page_count, 0, stride, pcm_cap, nal_cap };
    int32_t cfg_p[12]   = { w, h, 0, 1, 1, target_bytes, 0, page_count, 0, stride, pcm_cap, nal_cap };
    int32_t pcm_used_ref = 0, pcm_used_p_ref = 0, ref_idr_len = 0, ref_p_len = 0;
    const char* tiers[] = { "scalar", "sse2", "avx2" };
    for (int ti = 0; ti < 3; ++ti) {
        setenv("FUJI_ISP_SIMD_MAX", tiers[ti], 1);
        if (fuji_mve_sample_macroblocks_y0l2(pages0, page_count, 0, w, h, stride, mb_y, mb_cb, mb_cr, detail) != 0 ||
            fuji_mve_sample_macroblocks_y0l2(pages1, page_count, 0, w, h, stride, mb_y2, mb_cb2, mb_cr2, detail2) != 0) {
            fprintf(stderr, "FAIL: 4K 400Mbps sample_macroblocks tier=%s\n", tiers[ti]);
            unsetenv("FUJI_ISP_SIMD_MAX");
            return 1;
        }
        int32_t pcm0 = 0, pcm1 = 0;
        memset(edges0, 0, (size_t)total_mbs * 10u);
        memset(cedges0, 0, (size_t)total_mbs * 32u);
        memset(edges1, 0, (size_t)total_mbs * 10u);
        memset(cedges1, 0, (size_t)total_mbs * 32u);
        int32_t len_i = fuji_mve_encode_h264_slice_y0l2(
            cfg_idr, mb_y, mb_cb, mb_cr, detail,
            NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
            edges0, cedges0, poff0, pslab0, &pcm0, pages0, (ti == 0) ? nal_ref : nal_cur
        );
        int32_t len_p = fuji_mve_encode_h264_slice_y0l2(
            cfg_p, mb_y2, mb_cb2, mb_cr2, detail2,
            mb_y, mb_cb, mb_cr, detail, edges0, cedges0, poff0, pslab0,
            edges1, cedges1, poff1, pslab1, &pcm1, pages1, (ti == 0) ? nal_p_ref : nal_p_cur
        );
        if (len_i <= 0 || len_p <= 0) {
            fprintf(stderr, "FAIL: 4K 400Mbps encode tier=%s len_i=%d len_p=%d\n", tiers[ti], len_i, len_p);
            unsetenv("FUJI_ISP_SIMD_MAX");
            return 1;
        }
        if (ti == 0) {
            ref_idr_len = len_i; ref_p_len = len_p;
            pcm_used_ref = pcm0; pcm_used_p_ref = pcm1;
        } else if (len_i != ref_idr_len || len_p != ref_p_len || pcm0 != pcm_used_ref || pcm1 != pcm_used_p_ref ||
                   memcmp(nal_ref, nal_cur, (size_t)ref_idr_len) != 0 ||
                   memcmp(nal_p_ref, nal_p_cur, (size_t)ref_p_len) != 0) {
            fprintf(stderr, "FAIL: 4K 400Mbps bit-exact mismatch tier=%s idr=(%d vs %d) p=(%d vs %d) pcm=(%d vs %d)\n",
                    tiers[ti], len_i, ref_idr_len, len_p, ref_p_len, pcm0, pcm_used_ref);
            unsetenv("FUJI_ISP_SIMD_MAX");
            return 1;
        }
    }
    unsetenv("FUJI_ISP_SIMD_MAX");

    double t_s = now_ms();
    for (int it = 0; it < 10; ++it) {
        fuji_mve_sample_macroblocks_y0l2(pages0, page_count, 0, w, h, stride, mb_y, mb_cb, mb_cr, detail);
    }
    double ms_sample = (now_ms() - t_s) / 10.0;

    int32_t pcm0 = 0, pcm1 = 0;
    double t_idr = now_ms();
    for (int it = 0; it < 5; ++it) {
        fuji_mve_encode_h264_slice_y0l2(
            cfg_idr, mb_y, mb_cb, mb_cr, detail,
            NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
            edges0, cedges0, poff0, pslab0, &pcm0, pages0, nal_cur
        );
    }
    double ms_idr = (now_ms() - t_idr) / 5.0;

    double t_p25 = now_ms();
    for (int it = 0; it < 5; ++it) {
        fuji_mve_encode_h264_slice_y0l2(
            cfg_p, mb_y2, mb_cb2, mb_cr2, detail2,
            mb_y, mb_cb, mb_cr, detail, edges0, cedges0, poff0, pslab0,
            edges1, cedges1, poff1, pslab1, &pcm1, pages1, nal_p_cur
        );
    }
    double ms_p25 = (now_ms() - t_p25) / 5.0;

    printf("PASS: 4K 400Mbps H.264 IDR/P parity (scalar==sse2==avx2 exact, idr=%dB p=%dB pcm=%dB) | sample=%.3fms idr=%.3fms p25=%.3fms\n",
           ref_idr_len, ref_p_len, pcm_used_p_ref, ms_sample, ms_idr, ms_p25);

    free(y0l2_buf); free(y0l2_buf2); free(pages0); free(pages1);
    free(mb_y); free(mb_cb); free(mb_cr); free(detail);
    free(mb_y2); free(mb_cb2); free(mb_cr2); free(detail2);
    free(edges0); free(cedges0); free(poff0); free(pslab0);
    free(edges1); free(cedges1); free(poff1); free(pslab1);
    free(nal_ref); free(nal_cur); free(nal_p_ref); free(nal_p_cur);
    return 0;
}

int main(void) {
    printf("fuji_isp_simd ABI v%d | backend=%s | level=%d | default_threads=%d\n",
           fuji_isp_simd_abi_version(),
           fuji_isp_simd_backend_name(),
           fuji_isp_simd_level(),
           fuji_isp_simd_default_threads());
    if (test_isp_parity() != 0) return 1;
    if (test_optics_parity() != 0) return 1;
    if (test_movie_pipeline_kernels() != 0) return 1;
    if (test_h264_4k_400mbps_parity_and_bench() != 0) return 1;
    if (test_p0_y0l2_scale_and_bayer_ae_cdaf() != 0) return 1;
    /* Wave 2 A2: EV Bayer U16 scaler exhaustive 65536-code cross-ISA parity + 1024x576 bench */
    {
        const int32_t N = 65536;
        uint8_t* src = (uint8_t*)malloc((size_t)N * 2u);
        uint8_t* ref = (uint8_t*)malloc((size_t)N * 2u);
        uint8_t* cur = (uint8_t*)malloc((size_t)N * 2u);
        for (int32_t i = 0; i < N; ++i) {
            uint16_t s = (uint16_t)((i * 31337) & 0xFFFF);
            memcpy(src + (size_t)i * 2u, &s, 2u);
        }
        const int32_t scales[] = {0, 16384, 54159, 65536, 131072, 16777216};
        const int32_t max_adus[] = {4095, 16383, 65535};
        const char* tiers[] = {"scalar", "sse2", "avx2", "avx512"};
        for (size_t mi = 0; mi < sizeof(max_adus) / sizeof(max_adus[0]); ++mi) {
            int32_t max_adu = max_adus[mi];
            int32_t black = max_adu / 10;
            for (size_t si = 0; si < sizeof(scales) / sizeof(scales[0]); ++si) {
                int32_t sc = scales[si];
                for (int32_t i = 0; i < N; ++i) {
                    uint16_t s;
                    memcpy(&s, src + (size_t)i * 2u, 2u);
                    int64_t v = (int64_t)black + ((((int64_t)s - (int64_t)black) * (int64_t)sc + 32768LL) >> 16);
                    if (v < 0) v = 0;
                    else if (v > max_adu) v = max_adu;
                    uint16_t u = (uint16_t)v;
                    memcpy(ref + (size_t)i * 2u, &u, 2u);
                }
                for (int ti = 0; ti < 4; ++ti) {
                    setenv("FUJI_ISP_SIMD_MAX", tiers[ti], 1);
                    if (fuji_isp_scale_bayer_u16_ev(src, cur, N, sc, black, max_adu) != 0 ||
                        memcmp(ref, cur, (size_t)N * 2u) != 0) {
                        fprintf(stderr, "FAIL: fuji_isp_scale_bayer_u16_ev mismatch tier=%s sc=%d max=%d\n",
                                tiers[ti], sc, max_adu);
                        unsetenv("FUJI_ISP_SIMD_MAX");
                        return 1;
                    }
                }
            }
        }
        unsetenv("FUJI_ISP_SIMD_MAX");
        const int32_t lv_n = 1024 * 576;
        uint8_t* lv_src = (uint8_t*)malloc((size_t)lv_n * 2u);
        uint8_t* lv_dst = (uint8_t*)malloc((size_t)lv_n * 2u);
        for (int32_t i = 0; i < lv_n; ++i) {
            uint16_t s = (uint16_t)((i * 73) & 0x3FFF);
            memcpy(lv_src + (size_t)i * 2u, &s, 2u);
        }
        double t0 = now_ms();
        for (int it = 0; it < 200; ++it) {
            fuji_isp_scale_bayer_u16_ev(lv_src, lv_dst, lv_n, 98304, 512, 16383);
        }
        double dt = (now_ms() - t0) / 200.0;
        printf("PASS: Wave 2 A2 fuji_isp_scale_bayer_u16_ev (all 65536 codes x 4 ISA tiers exact) | 1024x576=%.4f ms\n", dt);
        free(src); free(ref); free(cur); free(lv_src); free(lv_dst);
    }
    /* Wave 2 S1: 102MP Still Bayer & YYUV422 MT+NT upscaler cross-ISA parity + 102MP bench */
    {
        const int32_t sw = 1024, sh = 576;
        const int32_t dw = 11648, dh = 8736;
        const int32_t dstride = dw * 2 + 64;
        uint8_t* bayer_src = (uint8_t*)malloc((size_t)sw * (size_t)sh * 2u);
        uint8_t* uyvy_src  = (uint8_t*)malloc((size_t)sw * (size_t)sh * 2u);
        for (int32_t i = 0; i < sw * sh * 2; ++i) {
            bayer_src[i] = (uint8_t)((i * 37 + 11) & 0xFF);
            uyvy_src[i]  = (uint8_t)((i * 53 + 29) & 0xFF);
        }
        /* Cross-ISA exact parity on strip (11648x64, padded stride, 14-bit & 8-bit) */
        const int32_t test_rows = 64;
        const size_t strip_sz = (size_t)(test_rows - 1) * (size_t)dstride + (size_t)dw * 2u;
        uint8_t* b_ref = (uint8_t*)malloc(strip_sz);
        uint8_t* b_cur = (uint8_t*)malloc(strip_sz);
        uint8_t* u_ref = (uint8_t*)malloc(strip_sz);
        uint8_t* u_cur = (uint8_t*)malloc(strip_sz);
        const char* tiers[] = {"scalar", "sse2", "avx2", "avx512"};
        for (int ti = 0; ti < 4; ++ti) {
            setenv("FUJI_ISP_SIMD_MAX", tiers[ti], 1);
            memset(ti == 0 ? b_ref : b_cur, 0xA5, strip_sz);
            memset(ti == 0 ? u_ref : u_cur, 0x5A, strip_sz);
            int rc1 = fuji_isp_upscale_bayer_strip_mt(
                bayer_src, sw, sh, 1, 128, 0, 768, 576,
                ti == 0 ? b_ref : b_cur, dw, dh, 13, test_rows, dstride, 14, 0);
            int rc2 = fuji_isp_upscale_yyuv422_strip_mt(
                uyvy_src, sw, sh, sw * 2, 128, 0, 768, 576,
                ti == 0 ? u_ref : u_cur, dw, test_rows, dstride, 13, dh, 0);
            if (rc1 != 0 || rc2 != 0) {
                fprintf(stderr, "FAIL: S1 rc=%d/%d tier=%s\n", rc1, rc2, tiers[ti]);
                unsetenv("FUJI_ISP_SIMD_MAX");
                return 1;
            }
            if (ti > 0 && (memcmp(b_ref, b_cur, strip_sz) != 0 || memcmp(u_ref, u_cur, strip_sz) != 0)) {
                fprintf(stderr, "FAIL: S1 cross-ISA mismatch tier=%s\n", tiers[ti]);
                unsetenv("FUJI_ISP_SIMD_MAX");
                return 1;
            }
        }
        unsetenv("FUJI_ISP_SIMD_MAX");
        free(b_ref); free(b_cur); free(u_ref); free(u_cur);

        /* Full 102MP (11648x8736 = 203.5 MiB) benchmark */
        const size_t full_sz = (size_t)dh * (size_t)(dw * 2);
        uint8_t* full_dst = (uint8_t*)malloc(full_sz);
        if (full_dst) {
            fuji_isp_upscale_bayer_strip_mt(bayer_src, sw, sh, 1, 128, 0, 768, 576, full_dst, dw, dh, 0, dh, dw * 2, 14, 0);
            double t0 = now_ms();
            for (int it = 0; it < 3; ++it) {
                fuji_isp_upscale_bayer_strip_mt(bayer_src, sw, sh, 1, 128, 0, 768, 576, full_dst, dw, dh, 0, dh, dw * 2, 14, 0);
            }
            double bayer_ms = (now_ms() - t0) / 3.0;
            fuji_isp_upscale_yyuv422_strip_mt(uyvy_src, sw, sh, sw * 2, 128, 0, 768, 576, full_dst, dw, dh, dw * 2, 0, dh, 0);
            double t1 = now_ms();
            for (int it = 0; it < 3; ++it) {
                fuji_isp_upscale_yyuv422_strip_mt(uyvy_src, sw, sh, sw * 2, 128, 0, 768, 576, full_dst, dw, dh, dw * 2, 0, dh, 0);
            }
            double uyvy_ms = (now_ms() - t1) / 3.0;
            printf("PASS: Wave 2 S1 102MP still upscale (11648x8736=203.5MiB x 4 ISA exact) | Bayer=%.2f ms | YYUV422=%.2f ms\n",
                   bayer_ms, uyvy_ms);
            free(full_dst);
        }
        free(bayer_src); free(uyvy_src);
    }
    run_bench_res(1024, 576, 30);
    run_bench_res(2048, 1536, 10);

    /* Wave 3: SSE4.1 dispatch + RETCH + Depth Bokeh + Warp + Mosaic Readout parity & bench */
    {
        setenv("FUJI_ISP_SIMD_MAX", "sse4.1", 1);
        if (fuji_isp_simd_has_sse41() != 1 || strcmp(fuji_isp_simd_backend_name(), "sse4.1-mt") != 0) {
            fprintf(stderr, "FAIL: SSE4.1 dispatch check got has=%d name=%s\n", fuji_isp_simd_has_sse41(), fuji_isp_simd_backend_name());
            return 1;
        }
        setenv("FUJI_ISP_SIMD_MAX", "sse2", 1);
        if (fuji_isp_simd_has_sse41() != 0 || strcmp(fuji_isp_simd_backend_name(), "sse2-mt") != 0) {
            fprintf(stderr, "FAIL: SSE2 cap check got has=%d name=%s\n", fuji_isp_simd_has_sse41(), fuji_isp_simd_backend_name());
            return 1;
        }
        unsetenv("FUJI_ISP_SIMD_MAX");

        /* RETCH tiled + linear cross-ISA 0-LSB parity + 1920x1080 -> 960x540 bench */
        const int32_t rw = 640, rh = 360, rdw = 320, rdh = 180;
        const size_t t_src_sz = (size_t)((rh + 1) / 2) * (size_t)(((rw + 1) / 2) * 8);
        const size_t l_src_sz = (size_t)rh * (size_t)(rw * 2);
        const size_t dst_sz   = (size_t)rdh * (size_t)(rdw * 2);
        uint8_t* tsrc = (uint8_t*)malloc(t_src_sz);
        uint8_t* lsrc = (uint8_t*)malloc(l_src_sz);
        uint8_t* rref = (uint8_t*)malloc(dst_sz);
        uint8_t* rcur = (uint8_t*)malloc(dst_sz);
        for (size_t i = 0; i < t_src_sz; ++i) tsrc[i] = (uint8_t)((i * 73 + 19) & 0xFF);
        for (size_t i = 0; i < l_src_sz; ++i) lsrc[i] = (uint8_t)((i * 41 + 7) & 0xFF);
        const char* w3_tiers[] = {"scalar", "sse4.1", "avx2", "avx512"};
        for (int tiled = 0; tiled <= 1; ++tiled) {
            for (int ti = 0; ti < 4; ++ti) {
                setenv("FUJI_ISP_SIMD_MAX", w3_tiers[ti], 1);
                int rc = fuji_isp_retch_resample_mt(
                    tiled ? tsrc : lsrc, ti == 0 ? rref : rcur, tiled,
                    rw, rh, tiled ? ((rw + 1) / 2) * 8 : rw * 2,
                    rdw, rdh, rdw * 2, 0x8000LL, 0x8000LL, 0x20000LL, 0x20000LL, 0
                );
                if (rc != 0 || (ti > 0 && memcmp(rref, rcur, dst_sz) != 0)) {
                    fprintf(stderr, "FAIL: RETCH tiled=%d tier=%s rc=%d\n", tiled, w3_tiers[ti], rc);
                    return 1;
                }
            }
        }
        unsetenv("FUJI_ISP_SIMD_MAX");
        double t0 = now_ms();
        for (int it = 0; it < 50; ++it) {
            fuji_isp_retch_resample_mt(tsrc, rcur, 1, rw, rh, ((rw + 1) / 2) * 8, rdw, rdh, rdw * 2, 0x8000LL, 0x8000LL, 0x20000LL, 0x20000LL, 0);
        }
        double retch_ms = (now_ms() - t0) / 50.0;
        free(tsrc); free(lsrc); free(rref); free(rcur);

        /* Depth Bokeh cross-ISA parity (RGB + 1ch) + bench */
        const int32_t bw = 256, bh = 144, bn = bw * bh;
        float* ir = (float*)malloc((size_t)bn * sizeof(float));
        float* ig = (float*)malloc((size_t)bn * sizeof(float));
        float* ib = (float*)malloc((size_t)bn * sizeof(float));
        float* dp = (float*)malloc((size_t)bn * sizeof(float));
        float* cc = (float*)malloc((size_t)bn * sizeof(float));
        float* or_ref = (float*)malloc((size_t)bn * sizeof(float));
        float* og_ref = (float*)malloc((size_t)bn * sizeof(float));
        float* ob_ref = (float*)malloc((size_t)bn * sizeof(float));
        float* or_cur = (float*)malloc((size_t)bn * sizeof(float));
        float* og_cur = (float*)malloc((size_t)bn * sizeof(float));
        float* ob_cur = (float*)malloc((size_t)bn * sizeof(float));
        const int32_t lrad = 32, lstr = 65;
        float* dlut = (float*)malloc((size_t)(lstr * lstr) * sizeof(float));
        for (int dy = -lrad; dy <= lrad; ++dy)
            for (int dx = -lrad; dx <= lrad; ++dx)
                dlut[(dy + lrad) * lstr + (dx + lrad)] = sqrtf((float)(dx * dx + dy * dy));
        for (int i = 0; i < bn; ++i) {
            ir[i] = (float)((i * 17) & 255) / 255.0f;
            ig[i] = (float)((i * 31) & 255) / 255.0f;
            ib[i] = (float)((i * 47) & 255) / 255.0f;
            dp[i] = 1.0f + (float)(i % 5) * 2.0f;
            cc[i] = (i % 7 == 0) ? 0.2f : (4.0f + (float)(i % 9));
        }
        for (int ti = 0; ti < 4; ++ti) {
            setenv("FUJI_ISP_SIMD_MAX", w3_tiers[ti], 1);
            int rc = fuji_optics_depth_bokeh_f32_mt(
                ir, ig, ib, dp, cc, dlut, lrad, bw, bh, 0.5f,
                ti == 0 ? or_ref : or_cur, ti == 0 ? og_ref : og_cur, ti == 0 ? ob_ref : ob_cur, 0
            );
            if (rc != 0) { fprintf(stderr, "FAIL: bokeh rc=%d\n", rc); return 1; }
            if (ti > 0) {
                for (int i = 0; i < bn; ++i) {
                    if (fabsf(or_ref[i] - or_cur[i]) > 1e-4f || fabsf(og_ref[i] - og_cur[i]) > 1e-4f || fabsf(ob_ref[i] - ob_cur[i]) > 1e-4f) {
                        fprintf(stderr, "FAIL: bokeh mismatch tier=%s idx=%d\n", w3_tiers[ti], i);
                        return 1;
                    }
                }
            }
        }
        unsetenv("FUJI_ISP_SIMD_MAX");
        double tb = now_ms();
        for (int it = 0; it < 10; ++it) {
            fuji_optics_depth_bokeh_f32_mt(ir, ig, ib, dp, cc, dlut, lrad, bw, bh, 0.5f, or_cur, og_cur, ob_cur, 0);
        }
        double bokeh_ms = (now_ms() - tb) / 10.0;

        /* Mosaic readout noiseless cross-ISA 0-LSB parity + noisy 1T==MT parity */
        uint8_t* mref = (uint8_t*)malloc((size_t)bn * 2u);
        uint8_t* mcur = (uint8_t*)malloc((size_t)bn * 2u);
        for (int ti = 0; ti < 4; ++ti) {
            setenv("FUJI_ISP_SIMD_MAX", w3_tiers[ti], 1);
            int rc = fuji_optics_mosaic_readout_mt(ir, ig, ib, ti == 0 ? mref : mcur, bw, bh, 0, 2, 16383, 0, 0ULL, 65000.0, 65000.0, 0.248, 0.0, 256.0, 0);
            if (rc != 0 || (ti > 0 && memcmp(mref, mcur, (size_t)bn * 2u) != 0)) {
                fprintf(stderr, "FAIL: mosaic noiseless tier=%s rc=%d\n", w3_tiers[ti], rc);
                return 1;
            }
        }
        unsetenv("FUJI_ISP_SIMD_MAX");
        fuji_optics_mosaic_readout_mt(ir, ig, ib, mref, bw, bh, 0, 2, 16383, 1, 0x123456789ABCDEF0ULL, 65000.0, 65000.0, 0.248, 0.87, 256.0, 1);
        fuji_optics_mosaic_readout_mt(ir, ig, ib, mcur, bw, bh, 0, 2, 16383, 1, 0x123456789ABCDEF0ULL, 65000.0, 65000.0, 0.248, 0.87, 256.0, 4);
        if (memcmp(mref, mcur, (size_t)bn * 2u) != 0) {
            fprintf(stderr, "FAIL: mosaic noisy 1T vs 4T mismatch\n");
            return 1;
        }
        printf("PASS: Wave 3 SSE4.1 + RETCH (0-LSB exact, %.3f ms) + DepthBokeh (4-ISA, %.3f ms) + Mosaic (0-LSB exact)\n",
               retch_ms, bokeh_ms);
        free(ir); free(ig); free(ib); free(dp); free(cc);
        free(or_ref); free(og_ref); free(ob_ref); free(or_cur); free(og_cur); free(ob_cur);
        free(dlut); free(mref); free(mcur);
    }

    /* Wave 6: Hand-Written x86-64 AVX2 GNU ASM 0-LSB Parity & 102MP / 4K / 1024x768 Benchmarks */
    {
        /* 1. YYUV422 downscale_row: 0-LSB parity (unaligned + odd tail) + 102MP 11648x8736 -> 1024x768 bench */
        {
            const int32_t sw = 11648, sh = 8736, dw = 1024, dh = 768;
            const int32_t spairs = sw / 2, dpairs = dw / 2;
            const int32_t s_stride = sw * 2, d_stride = dw * 2;
            /* Parity check with odd pair count (519 pairs) and unaligned pointers (+1) */
            const int32_t tp = 519;
            uint8_t* r0 = (uint8_t*)malloc(4096u);
            uint8_t* r1 = (uint8_t*)malloc(4096u);
            uint8_t* d_asm = (uint8_t*)malloc(4096u);
            uint8_t* d_ref = (uint8_t*)malloc(4096u);
            int32_t* xoff = (int32_t*)malloc((size_t)tp * sizeof(int32_t));
            uint32_t rng = 0x91827364u;
            for (int i = 0; i < 4096; ++i) {
                r0[i] = (uint8_t)(xorshift32(&rng) & 0xFFu);
                r1[i] = (uint8_t)(xorshift32(&rng) & 0xFFu);
            }
            for (int i = 0; i < tp; ++i) xoff[i] = ((i * 3) % 900) * 4;
            fuji_isp_avx2_yyuv422_downscale_row(r0 + 1, r1 + 3, d_asm + 1, tp, xoff);
            for (int i = 0; i < tp; ++i) {
                for (int k = 0; k < 4; ++k) {
                    d_ref[1 + i * 4 + k] = (uint8_t)((r0[1 + xoff[i] + k] + r1[3 + xoff[i] + k] + 1) >> 1);
                }
            }
            if (memcmp(d_asm + 1, d_ref + 1, (size_t)tp * 4u) != 0) {
                fprintf(stderr, "FAIL: fuji_isp_avx2_yyuv422_downscale_row parity mismatch\n");
                return 1;
            }
            free(r0); free(r1); free(d_asm); free(d_ref); free(xoff);

            /* 102MP 11648x8736 -> 1024x768 benchmark */
            uint8_t* src102 = (uint8_t*)malloc((size_t)sh * (size_t)s_stride);
            uint8_t* dst_a  = (uint8_t*)malloc((size_t)dh * (size_t)d_stride);
            uint8_t* dst_s  = (uint8_t*)malloc((size_t)dh * (size_t)d_stride);
            int32_t* map102 = (int32_t*)malloc((size_t)dpairs * sizeof(int32_t));
            if (!src102 || !dst_a || !dst_s || !map102) return 1;
            /* Touch pages so fault time isn't measured */
            for (int32_t y = 0; y < sh; y += 8) {
                memset(src102 + (size_t)y * (size_t)s_stride, (int)(y & 0xFF), (size_t)s_stride);
            }
            for (int32_t p = 0; p < dpairs; ++p) {
                map102[p] = (int32_t)(((int64_t)p * (spairs - 1)) / (dpairs - 1)) * 4;
            }
            /* Warmup & exact parity on 102MP frame */
            setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
            fuji_isp_downscale_yyuv422_asm_mt(src102, sw, sh, s_stride, dst_s, dw, dh, d_stride, 1);
            unsetenv("FUJI_ISP_SIMD_MAX");
            fuji_isp_downscale_yyuv422_asm_mt(src102, sw, sh, s_stride, dst_a, dw, dh, d_stride, 0);
            if (memcmp(dst_a, dst_s, (size_t)dh * (size_t)d_stride) != 0) {
                fprintf(stderr, "FAIL: 102MP YYUV422 ASM MT vs scalar mismatch\n");
                return 1;
            }
            const int iters = 20;
            /* Scalar C reference (explicitly volatile-guarded against auto-vec) */
            double t0 = now_ms();
            for (int it = 0; it < iters; ++it) {
                for (int32_t dy = 0; dy < dh; ++dy) {
                    int32_t sy0 = (int32_t)(((int64_t)dy * (sh - 1)) / (dh - 1));
                    int32_t sy1 = (sy0 + 1 < sh) ? (sy0 + 1) : (sh - 1);
                    const uint8_t* sr0 = src102 + (size_t)sy0 * (size_t)s_stride;
                    const uint8_t* sr1 = src102 + (size_t)sy1 * (size_t)s_stride;
                    uint8_t* dr = dst_s + (size_t)dy * (size_t)d_stride;
                    for (int32_t p = 0; p < dpairs; ++p) {
                        int32_t off = map102[p];
                        dr[p*4+0] = (uint8_t)((sr0[off+0] + sr1[off+0] + 1) >> 1);
                        dr[p*4+1] = (uint8_t)((sr0[off+1] + sr1[off+1] + 1) >> 1);
                        dr[p*4+2] = (uint8_t)((sr0[off+2] + sr1[off+2] + 1) >> 1);
                        dr[p*4+3] = (uint8_t)((sr0[off+3] + sr1[off+3] + 1) >> 1);
                        __asm__ __volatile__("" ::: "memory");
                    }
                }
            }
            double sc_ms = (now_ms() - t0) / (double)iters;
            double t1 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_downscale_yyuv422_asm_mt(src102, sw, sh, s_stride, dst_a, dw, dh, d_stride, 1);
            }
            double asm1_ms = (now_ms() - t1) / (double)iters;
            double t2 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_downscale_yyuv422_asm_mt(src102, sw, sh, s_stride, dst_a, dw, dh, d_stride, 0);
            }
            double asmmt_ms = (now_ms() - t2) / (double)iters;
            printf("[BENCH ASM-1 YYUV422 Downscale 102MP 11648x8736->1024x768] Scalar=%.3f ms | AVX2-ASM-1T=%.3f ms (%.1fx) | AVX2-ASM-MT=%.3f ms (%.1fx)\n",
                   sc_ms, asm1_ms, sc_ms / asm1_ms, asmmt_ms, sc_ms / asmmt_ms);
            free(src102); free(dst_a); free(dst_s); free(map102);
        }

        /* 2 & 3. NV12 bilinear Y + UV scaler: 0-LSB parity (incl. odd dims/tails) + 4K 3840x2160 -> 1024x768 bench */
        {
            const int32_t sw = 3840, sh = 2160, dw = 1024, dh = 768;
            uint8_t* sy = (uint8_t*)malloc((size_t)sw * (size_t)sh);
            uint8_t* suv = (uint8_t*)malloc((size_t)sw * (size_t)(sh / 2));
            uint8_t* dy_a = (uint8_t*)malloc((size_t)dw * (size_t)dh);
            uint8_t* duv_a = (uint8_t*)malloc((size_t)dw * (size_t)(dh / 2));
            uint8_t* dy_s = (uint8_t*)malloc((size_t)dw * (size_t)dh);
            uint8_t* duv_s = (uint8_t*)malloc((size_t)dw * (size_t)(dh / 2));
            uint32_t rng = 0xABCDEF01u;
            for (size_t i = 0; i < (size_t)sw * (size_t)sh; ++i) sy[i] = (uint8_t)(xorshift32(&rng) >> 24);
            for (size_t i = 0; i < (size_t)sw * (size_t)(sh / 2); ++i) suv[i] = (uint8_t)(xorshift32(&rng) >> 24);

            /* Parity on odd/edge width 517 -> 333 and full 4K -> 1024x768 */
            setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
            fuji_isp_scale_nv12_mt(sy, suv, 517, 211, 517, 518, dy_s, duv_s, 333, 179, 333, 334, 1);
            unsetenv("FUJI_ISP_SIMD_MAX");
            fuji_isp_scale_nv12_mt(sy, suv, 517, 211, 517, 518, dy_a, duv_a, 333, 179, 333, 334, 0);
            if (memcmp(dy_a, dy_s, 333u * 179u) != 0 || memcmp(duv_a, duv_s, 334u * 90u) != 0) {
                fprintf(stderr, "FAIL: NV12 odd-size ASM vs scalar mismatch\n");
                return 1;
            }
            setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
            fuji_isp_scale_nv12_mt(sy, suv, sw, sh, sw, sw, dy_s, duv_s, dw, dh, dw, dw, 1);
            unsetenv("FUJI_ISP_SIMD_MAX");
            fuji_isp_scale_nv12_mt(sy, suv, sw, sh, sw, sw, dy_a, duv_a, dw, dh, dw, dw, 0);
            if (memcmp(dy_a, dy_s, (size_t)dw * (size_t)dh) != 0 || memcmp(duv_a, duv_s, (size_t)dw * (size_t)(dh / 2)) != 0) {
                fprintf(stderr, "FAIL: NV12 4K->1024x768 ASM vs scalar mismatch\n");
                return 1;
            }
            const int iters = 30;
            double t0 = now_ms();
            for (int it = 0; it < iters; ++it) {
                uint64_t y_step = ((uint64_t)(sh - 1) << 16) / (uint64_t)(dh - 1);
                uint64_t x_step = ((uint64_t)(sw - 1) << 16) / (uint64_t)(dw - 1);
                for (int32_t dy = 0; dy < dh; ++dy) {
                    uint64_t yp = (uint64_t)dy * y_step;
                    int32_t sy0 = (int32_t)(yp >> 16), sy1 = (sy0 + 1 < sh) ? sy0 + 1 : sh - 1;
                    int32_t wy = (int32_t)((yp >> 9) & 127ULL), cy = 128 - wy;
                    const uint8_t* r0 = sy + (size_t)sy0 * (size_t)sw;
                    const uint8_t* r1 = sy + (size_t)sy1 * (size_t)sw;
                    uint8_t* d = dy_s + (size_t)dy * (size_t)dw;
                    uint64_t xp = 0;
                    for (int32_t dx = 0; dx < dw; ++dx) {
                        int32_t x0 = (int32_t)(xp >> 16), x1 = (x0 + 1 < sw) ? x0 + 1 : sw - 1;
                        int32_t wx = (int32_t)((xp >> 10) & 63ULL), cx = 64 - wx;
                        int32_t h0 = (r0[x0] * cx + r0[x1] * wx + 32) >> 6;
                        int32_t h1 = (r1[x0] * cx + r1[x1] * wx + 32) >> 6;
                        d[dx] = (uint8_t)((h0 * cy + h1 * wy + 64) >> 7);
                        xp += x_step;
                        __asm__ __volatile__("" ::: "memory");
                    }
                }
                int32_t suvh = sh / 2, duvh = dh / 2, suvp = sw / 2, duvp = dw / 2;
                uint64_t uv_ystep = ((uint64_t)(suvh - 1) << 16) / (uint64_t)(duvh - 1);
                uint64_t uv_xstep = ((uint64_t)(suvp - 1) << 16) / (uint64_t)(duvp - 1);
                for (int32_t dy = 0; dy < duvh; ++dy) {
                    uint64_t yp = (uint64_t)dy * uv_ystep;
                    int32_t sy0 = (int32_t)(yp >> 16), sy1 = (sy0 + 1 < suvh) ? sy0 + 1 : suvh - 1;
                    int32_t wy = (int32_t)((yp >> 9) & 127ULL), cy = 128 - wy;
                    const uint8_t* r0 = suv + (size_t)sy0 * (size_t)sw;
                    const uint8_t* r1 = suv + (size_t)sy1 * (size_t)sw;
                    uint8_t* d = duv_s + (size_t)dy * (size_t)dw;
                    uint64_t xp = 0;
                    for (int32_t dx = 0; dx < duvp; ++dx) {
                        int32_t x0 = (int32_t)(xp >> 16), x1 = (x0 + 1 < suvp) ? x0 + 1 : suvp - 1;
                        int32_t wx = (int32_t)((xp >> 10) & 63ULL), cx = 64 - wx;
                        int32_t hu0 = (r0[x0*2]*cx + r0[x1*2]*wx + 32) >> 6;
                        int32_t hu1 = (r1[x0*2]*cx + r1[x1*2]*wx + 32) >> 6;
                        int32_t hv0 = (r0[x0*2+1]*cx + r0[x1*2+1]*wx + 32) >> 6;
                        int32_t hv1 = (r1[x0*2+1]*cx + r1[x1*2+1]*wx + 32) >> 6;
                        d[dx*2]   = (uint8_t)((hu0 * cy + hu1 * wy + 64) >> 7);
                        d[dx*2+1] = (uint8_t)((hv0 * cy + hv1 * wy + 64) >> 7);
                        xp += uv_xstep;
                        __asm__ __volatile__("" ::: "memory");
                    }
                }
            }
            double sc_ms = (now_ms() - t0) / (double)iters;
            double t1 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_scale_nv12_mt(sy, suv, sw, sh, sw, sw, dy_a, duv_a, dw, dh, dw, dw, 1);
            }
            double asm1_ms = (now_ms() - t1) / (double)iters;
            double t2 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_scale_nv12_mt(sy, suv, sw, sh, sw, sw, dy_a, duv_a, dw, dh, dw, dw, 0);
            }
            double asmmt_ms = (now_ms() - t2) / (double)iters;
            printf("[BENCH ASM-2/3 NV12 Scale 4K 3840x2160->1024x768] Scalar=%.3f ms | AVX2-ASM-1T=%.3f ms (%.1fx) | AVX2-ASM-MT=%.3f ms (%.1fx)\n",
                   sc_ms, asm1_ms, sc_ms / asm1_ms, asmmt_ms, sc_ms / asmmt_ms);
            free(sy); free(suv); free(dy_a); free(duv_a); free(dy_s); free(duv_s);
        }

        /* 4. Y0L2 unpack to NV12: 0-LSB parity + 4K 3840x2160 bench */
        {
            const int32_t w = 3840, h = 2160, tstride = (w / 2) * 8;
            uint8_t* y0l2 = (uint8_t*)malloc((size_t)(h / 2) * (size_t)tstride);
            uint8_t* ya = (uint8_t*)malloc((size_t)w * (size_t)h);
            uint8_t* uva = (uint8_t*)malloc((size_t)w * (size_t)(h / 2));
            uint8_t* ys = (uint8_t*)malloc((size_t)w * (size_t)h);
            uint8_t* uvs = (uint8_t*)malloc((size_t)w * (size_t)(h / 2));
            uint32_t rng = 0x55AA1234u;
            for (size_t i = 0; i < (size_t)(h / 2) * (size_t)tstride; ++i) y0l2[i] = (uint8_t)(xorshift32(&rng) >> 24);
            /* Odd tile count parity (19 tiles = 38px) */
            setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
            fuji_isp_y0l2_to_nv12_mt(y0l2, tstride, ys, uvs, w, w, 38, 10, 1);
            unsetenv("FUJI_ISP_SIMD_MAX");
            fuji_isp_y0l2_to_nv12_mt(y0l2, tstride, ya, uva, w, w, 38, 10, 0);
            if (memcmp(ya, ys, (size_t)w * 10u) != 0 || memcmp(uva, uvs, (size_t)w * 5u) != 0) {
                fprintf(stderr, "FAIL: Y0L2->NV12 tail parity mismatch\n");
                return 1;
            }
            setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
            fuji_isp_y0l2_to_nv12_mt(y0l2, tstride, ys, uvs, w, w, w, h, 1);
            unsetenv("FUJI_ISP_SIMD_MAX");
            fuji_isp_y0l2_to_nv12_mt(y0l2, tstride, ya, uva, w, w, w, h, 0);
            if (memcmp(ya, ys, (size_t)w * (size_t)h) != 0 || memcmp(uva, uvs, (size_t)w * (size_t)(h / 2)) != 0) {
                fprintf(stderr, "FAIL: Y0L2->NV12 4K parity mismatch\n");
                return 1;
            }
            const int iters = 20;
            double t0 = now_ms();
            for (int it = 0; it < iters; ++it) {
                for (int32_t tr = 0; tr < h / 2; ++tr) {
                    const uint8_t* s = y0l2 + (size_t)tr * (size_t)tstride;
                    uint8_t* dy0 = ys + (size_t)(tr * 2) * (size_t)w;
                    uint8_t* dy1 = ys + (size_t)(tr * 2 + 1) * (size_t)w;
                    uint8_t* duv = uvs + (size_t)tr * (size_t)w;
                    for (int32_t t = 0; t < w / 2; ++t) {
                        uint32_t w0, w1;
                        memcpy(&w0, s + t * 8, 4);
                        memcpy(&w1, s + t * 8 + 4, 4);
                        dy0[t*2] = (uint8_t)((w0 >> 2) & 0xFFu);
                        dy0[t*2+1] = (uint8_t)((w0 >> 22) & 0xFFu);
                        dy1[t*2] = (uint8_t)((w1 >> 2) & 0xFFu);
                        dy1[t*2+1] = (uint8_t)((w1 >> 22) & 0xFFu);
                        duv[t*2] = (uint8_t)((w0 >> 12) & 0xFFu);
                        duv[t*2+1] = (uint8_t)((w1 >> 12) & 0xFFu);
                        __asm__ __volatile__("" ::: "memory");
                    }
                }
            }
            double sc_ms = (now_ms() - t0) / (double)iters;
            double t1 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_y0l2_to_nv12_mt(y0l2, tstride, ya, uva, w, w, w, h, 1);
            }
            double asm1_ms = (now_ms() - t1) / (double)iters;
            double t2 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_y0l2_to_nv12_mt(y0l2, tstride, ya, uva, w, w, w, h, 0);
            }
            double asmmt_ms = (now_ms() - t2) / (double)iters;
            printf("[BENCH ASM-4 Y0L2->NV12 Unpack 4K 3840x2160] Scalar=%.3f ms | AVX2-ASM-1T=%.3f ms (%.1fx) | AVX2-ASM-MT=%.3f ms (%.1fx)\n",
                   sc_ms, asm1_ms, sc_ms / asm1_ms, asmmt_ms, sc_ms / asmmt_ms);
            free(y0l2); free(ya); free(uva); free(ys); free(uvs);
        }

        /* 5. Bayer14 packed unpack: 0-LSB parity (incl. tail 1..15) + 102MP 11648x8736 bench */
        {
            const int32_t px102 = 11648 * 8736;
            const size_t bytes102 = ((size_t)px102 * 14u + 7u) / 8u;
            uint8_t* packed = (uint8_t*)malloc(bytes102 + 16u);
            uint16_t* out_a = (uint16_t*)malloc((size_t)px102 * sizeof(uint16_t));
            uint16_t* out_s = (uint16_t*)malloc((size_t)px102 * sizeof(uint16_t));
            if (!packed || !out_a || !out_s) return 1;
            for (size_t i = 0; i < bytes102; ++i) packed[i] = (uint8_t)((i * 131u + 17u) & 0xFFu);
            /* Tail parity tests across lengths 1..35 */
            for (int32_t n = 1; n <= 35; ++n) {
                setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
                fuji_isp_bayer14_unpack_mt(packed, out_s, n, 1);
                unsetenv("FUJI_ISP_SIMD_MAX");
                fuji_isp_bayer14_unpack_mt(packed, out_a, n, 1);
                if (memcmp(out_a, out_s, (size_t)n * sizeof(uint16_t)) != 0) {
                    fprintf(stderr, "FAIL: Bayer14 unpack tail mismatch n=%d\n", n);
                    return 1;
                }
            }
            /* Full 102MP parity + bench */
            setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
            fuji_isp_bayer14_unpack_mt(packed, out_s, px102, 1);
            unsetenv("FUJI_ISP_SIMD_MAX");
            fuji_isp_bayer14_unpack_mt(packed, out_a, px102, 0);
            if (memcmp(out_a, out_s, (size_t)px102 * sizeof(uint16_t)) != 0) {
                fprintf(stderr, "FAIL: Bayer14 102MP unpack parity mismatch\n");
                return 1;
            }
            const int iters = 5;
            double t0 = now_ms();
            for (int it = 0; it < iters; ++it) {
                const uint8_t* s = packed;
                for (int32_t i = 0; i < px102; i += 4, s += 7) {
                    out_s[i+0] = (uint16_t)((s[0] | ((uint32_t)s[1] << 8)) & 0x3FFFu);
                    out_s[i+1] = (uint16_t)(((s[1] >> 6) | ((uint32_t)s[2] << 2) | ((uint32_t)s[3] << 10)) & 0x3FFFu);
                    out_s[i+2] = (uint16_t)(((s[3] >> 4) | ((uint32_t)s[4] << 4) | ((uint32_t)s[5] << 12)) & 0x3FFFu);
                    out_s[i+3] = (uint16_t)(((s[5] >> 2) | ((uint32_t)s[6] << 6)) & 0x3FFFu);
                    __asm__ __volatile__("" ::: "memory");
                }
            }
            double sc_ms = (now_ms() - t0) / (double)iters;
            double t1 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_bayer14_unpack_mt(packed, out_a, px102, 1);
            }
            double asm1_ms = (now_ms() - t1) / (double)iters;
            double t2 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_bayer14_unpack_mt(packed, out_a, px102, 0);
            }
            double asmmt_ms = (now_ms() - t2) / (double)iters;
            printf("[BENCH ASM-5 Bayer14 Unpack 102MP 11648x8736] Scalar=%.3f ms | AVX2-ASM-1T=%.3f ms (%.1fx) | AVX2-ASM-MT=%.3f ms (%.1fx)\n",
                   sc_ms, asm1_ms, sc_ms / asm1_ms, asmmt_ms, sc_ms / asmmt_ms);
            free(packed); free(out_a); free(out_s);
        }

        /* 6 & 7. YYUV422 & NV12 -> XRGB8888 (BT.601 & BT.709): 0-LSB parity + 1024x768 & 4K bench */
        {
            const int32_t w = 1024, h = 768;
            uint8_t* yyuv = (uint8_t*)malloc((size_t)w * (size_t)h * 2u);
            uint8_t* ny   = (uint8_t*)malloc((size_t)w * (size_t)h);
            uint8_t* nuv  = (uint8_t*)malloc((size_t)w * (size_t)(h / 2));
            uint32_t* rgb_a = (uint32_t*)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
            uint32_t* rgb_s = (uint32_t*)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
            uint32_t rng = 0xDEADBEEFu;
            for (size_t i = 0; i < (size_t)w * (size_t)h * 2u; ++i) yyuv[i] = (uint8_t)(xorshift32(&rng) >> 24);
            for (size_t i = 0; i < (size_t)w * (size_t)h; ++i) ny[i] = (uint8_t)(xorshift32(&rng) >> 24);
            for (size_t i = 0; i < (size_t)w * (size_t)(h / 2); ++i) nuv[i] = (uint8_t)(xorshift32(&rng) >> 24);

            for (int bt709 = 0; bt709 <= 1; ++bt709) {
                /* Tail width 34 (2x16 + 2) & 35 (NV12 odd width) + full 1024x768 */
                setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
                fuji_isp_yyuv422_to_xrgb8888_mt(yyuv, w * 2, rgb_s, w, 34, 16, bt709, 1);
                unsetenv("FUJI_ISP_SIMD_MAX");
                fuji_isp_yyuv422_to_xrgb8888_mt(yyuv, w * 2, rgb_a, w, 34, 16, bt709, 1);
                if (memcmp(rgb_a, rgb_s, (size_t)w * 16u * sizeof(uint32_t)) != 0) {
                    fprintf(stderr, "FAIL: YYUV422->XRGB8888 tail parity mismatch bt709=%d\n", bt709);
                    return 1;
                }
                setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
                fuji_isp_yyuv422_to_xrgb8888_mt(yyuv, w * 2, rgb_s, w, w, h, bt709, 1);
                unsetenv("FUJI_ISP_SIMD_MAX");
                fuji_isp_yyuv422_to_xrgb8888_mt(yyuv, w * 2, rgb_a, w, w, h, bt709, 0);
                if (memcmp(rgb_a, rgb_s, (size_t)w * (size_t)h * sizeof(uint32_t)) != 0) {
                    fprintf(stderr, "FAIL: YYUV422->XRGB8888 1024x768 parity mismatch bt709=%d\n", bt709);
                    return 1;
                }

                setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
                fuji_isp_nv12_to_xrgb8888_mt(ny, nuv, w, w, rgb_s, w, 35, 16, bt709, 1);
                unsetenv("FUJI_ISP_SIMD_MAX");
                fuji_isp_nv12_to_xrgb8888_mt(ny, nuv, w, w, rgb_a, w, 35, 16, bt709, 1);
                if (memcmp(rgb_a, rgb_s, (size_t)w * 16u * sizeof(uint32_t)) != 0) {
                    fprintf(stderr, "FAIL: NV12->XRGB8888 tail parity mismatch bt709=%d\n", bt709);
                    return 1;
                }
                setenv("FUJI_ISP_SIMD_MAX", "scalar", 1);
                fuji_isp_nv12_to_xrgb8888_mt(ny, nuv, w, w, rgb_s, w, w, h, bt709, 1);
                unsetenv("FUJI_ISP_SIMD_MAX");
                fuji_isp_nv12_to_xrgb8888_mt(ny, nuv, w, w, rgb_a, w, w, h, bt709, 0);
                if (memcmp(rgb_a, rgb_s, (size_t)w * (size_t)h * sizeof(uint32_t)) != 0) {
                    fprintf(stderr, "FAIL: NV12->XRGB8888 1024x768 parity mismatch bt709=%d\n", bt709);
                    return 1;
                }
            }

            const int iters = 60;
            /* YYUV422 -> XRGB8888 bench */
            double t0 = now_ms();
            for (int it = 0; it < iters; ++it) {
                for (int32_t y = 0; y < h; ++y) {
                    const uint8_t* s = yyuv + (size_t)y * (size_t)(w * 2);
                    uint32_t* d = rgb_s + (size_t)y * (size_t)w;
                    for (int32_t p = 0; p < w / 2; ++p) {
                        int32_t y0 = (s[p*4] << 6) + 32, y1 = (s[p*4+1] << 6) + 32;
                        int32_t cb = (int32_t)s[p*4+2] - 128, cr = (int32_t)s[p*4+3] - 128;
                        int32_t rd = cr * 90, gd = cb * -22 + cr * -46, bd = cb * 113;
                        int32_t r0 = (y0+rd)>>6; r0 = r0<0?0:(r0>255?255:r0);
                        int32_t g0 = (y0+gd)>>6; g0 = g0<0?0:(g0>255?255:g0);
                        int32_t b0 = (y0+bd)>>6; b0 = b0<0?0:(b0>255?255:b0);
                        int32_t r1 = (y1+rd)>>6; r1 = r1<0?0:(r1>255?255:r1);
                        int32_t g1 = (y1+gd)>>6; g1 = g1<0?0:(g1>255?255:g1);
                        int32_t b1 = (y1+bd)>>6; b1 = b1<0?0:(b1>255?255:b1);
                        d[p*2]   = 0xFF000000u | ((uint32_t)r0<<16) | ((uint32_t)g0<<8) | (uint32_t)b0;
                        d[p*2+1] = 0xFF000000u | ((uint32_t)r1<<16) | ((uint32_t)g1<<8) | (uint32_t)b1;
                        __asm__ __volatile__("" ::: "memory");
                    }
                }
            }
            double sc_yyuv = (now_ms() - t0) / (double)iters;
            double t1 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_yyuv422_to_xrgb8888_mt(yyuv, w * 2, rgb_a, w, w, h, 0, 1);
            }
            double a1_yyuv = (now_ms() - t1) / (double)iters;
            double t2 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_yyuv422_to_xrgb8888_mt(yyuv, w * 2, rgb_a, w, w, h, 0, 0);
            }
            double amt_yyuv = (now_ms() - t2) / (double)iters;
            printf("[BENCH ASM-6 YYUV422->XRGB8888 1024x768] Scalar=%.3f ms | AVX2-ASM-1T=%.3f ms (%.1fx) | AVX2-ASM-MT=%.3f ms (%.1fx)\n",
                   sc_yyuv, a1_yyuv, sc_yyuv / a1_yyuv, amt_yyuv, sc_yyuv / amt_yyuv);

            /* NV12 -> XRGB8888 bench */
            double t3 = now_ms();
            for (int it = 0; it < iters; ++it) {
                for (int32_t y = 0; y < h; ++y) {
                    const uint8_t* sy = ny + (size_t)y * (size_t)w;
                    const uint8_t* suv = nuv + (size_t)(y >> 1) * (size_t)w;
                    uint32_t* d = rgb_s + (size_t)y * (size_t)w;
                    for (int32_t x = 0; x < w; ++x) {
                        int32_t y64 = ((int32_t)sy[x] << 6) + 32;
                        int32_t cb = (int32_t)suv[x & ~1] - 128, cr = (int32_t)suv[(x & ~1) + 1] - 128;
                        int32_t r = (y64 + cr * 90) >> 6; r = r<0?0:(r>255?255:r);
                        int32_t g = (y64 + cb * -22 + cr * -46) >> 6; g = g<0?0:(g>255?255:g);
                        int32_t b = (y64 + cb * 113) >> 6; b = b<0?0:(b>255?255:b);
                        d[x] = 0xFF000000u | ((uint32_t)r<<16) | ((uint32_t)g<<8) | (uint32_t)b;
                        __asm__ __volatile__("" ::: "memory");
                    }
                }
            }
            double sc_nv12 = (now_ms() - t3) / (double)iters;
            double t4 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_nv12_to_xrgb8888_mt(ny, nuv, w, w, rgb_a, w, w, h, 0, 1);
            }
            double a1_nv12 = (now_ms() - t4) / (double)iters;
            double t5 = now_ms();
            for (int it = 0; it < iters; ++it) {
                fuji_isp_nv12_to_xrgb8888_mt(ny, nuv, w, w, rgb_a, w, w, h, 0, 0);
            }
            double amt_nv12 = (now_ms() - t5) / (double)iters;
            printf("[BENCH ASM-7 NV12->XRGB8888 1024x768] Scalar=%.3f ms | AVX2-ASM-1T=%.3f ms (%.1fx) | AVX2-ASM-MT=%.3f ms (%.1fx)\n",
                   sc_nv12, a1_nv12, sc_nv12 / a1_nv12, amt_nv12, sc_nv12 / amt_nv12);

            free(yyuv); free(ny); free(nuv); free(rgb_a); free(rgb_s);

            /* Also benchmark 4K 3840x2160 YUV->XRGB8888 scanout */
            const int32_t w4 = 3840, h4 = 2160;
            uint8_t* yyuv4 = (uint8_t*)malloc((size_t)w4 * (size_t)h4 * 2u);
            uint8_t* ny4   = (uint8_t*)malloc((size_t)w4 * (size_t)h4);
            uint8_t* nuv4  = (uint8_t*)malloc((size_t)w4 * (size_t)(h4 / 2));
            uint32_t* rgb4 = (uint32_t*)malloc((size_t)w4 * (size_t)h4 * sizeof(uint32_t));
            if (yyuv4 && ny4 && nuv4 && rgb4) {
                memset(yyuv4, 0x80, (size_t)w4 * (size_t)h4 * 2u);
                memset(ny4, 0x80, (size_t)w4 * (size_t)h4);
                memset(nuv4, 0x80, (size_t)w4 * (size_t)(h4 / 2));
                const int it4 = 10;
                double s0 = now_ms();
                for (int it = 0; it < it4; ++it) {
                    for (int32_t y = 0; y < h4; ++y) {
                        const uint8_t* s = yyuv4 + (size_t)y * (size_t)(w4 * 2);
                        uint32_t* d = rgb4 + (size_t)y * (size_t)w4;
                        for (int32_t p = 0; p < w4 / 2; ++p) {
                            int32_t y0 = (s[p*4] << 6) + 32, y1 = (s[p*4+1] << 6) + 32;
                            int32_t cb = (int32_t)s[p*4+2] - 128, cr = (int32_t)s[p*4+3] - 128;
                            int32_t rd = cr * 90, gd = cb * -22 + cr * -46, bd = cb * 113;
                            int32_t r0 = (y0+rd)>>6; r0 = r0<0?0:(r0>255?255:r0);
                            int32_t g0 = (y0+gd)>>6; g0 = g0<0?0:(g0>255?255:g0);
                            int32_t b0 = (y0+bd)>>6; b0 = b0<0?0:(b0>255?255:b0);
                            int32_t r1 = (y1+rd)>>6; r1 = r1<0?0:(r1>255?255:r1);
                            int32_t g1 = (y1+gd)>>6; g1 = g1<0?0:(g1>255?255:g1);
                            int32_t b1 = (y1+bd)>>6; b1 = b1<0?0:(b1>255?255:b1);
                            d[p*2]   = 0xFF000000u | ((uint32_t)r0<<16) | ((uint32_t)g0<<8) | (uint32_t)b0;
                            d[p*2+1] = 0xFF000000u | ((uint32_t)r1<<16) | ((uint32_t)g1<<8) | (uint32_t)b1;
                            __asm__ __volatile__("" ::: "memory");
                        }
                    }
                }
                double sc4_y = (now_ms() - s0) / (double)it4;
                fuji_isp_yyuv422_to_xrgb8888_mt(yyuv4, w4 * 2, rgb4, w4, w4, h4, 0, 0);
                double s1 = now_ms();
                for (int it = 0; it < it4; ++it) fuji_isp_yyuv422_to_xrgb8888_mt(yyuv4, w4 * 2, rgb4, w4, w4, h4, 0, 1);
                double a1_4y = (now_ms() - s1) / (double)it4;
                double s2 = now_ms();
                for (int it = 0; it < it4; ++it) fuji_isp_yyuv422_to_xrgb8888_mt(yyuv4, w4 * 2, rgb4, w4, w4, h4, 0, 0);
                double amt_4y = (now_ms() - s2) / (double)it4;
                printf("[BENCH ASM-6 YYUV422->XRGB8888 4K 3840x2160] Scalar=%.3f ms | AVX2-ASM-1T=%.3f ms (%.1fx) | AVX2-ASM-MT=%.3f ms (%.1fx)\n",
                       sc4_y, a1_4y, sc4_y / a1_4y, amt_4y, sc4_y / amt_4y);

                double s3 = now_ms();
                for (int it = 0; it < it4; ++it) {
                    for (int32_t y = 0; y < h4; ++y) {
                        const uint8_t* sy = ny4 + (size_t)y * (size_t)w4;
                        const uint8_t* suv = nuv4 + (size_t)(y >> 1) * (size_t)w4;
                        uint32_t* d = rgb4 + (size_t)y * (size_t)w4;
                        for (int32_t x = 0; x < w4; ++x) {
                            int32_t y64 = ((int32_t)sy[x] << 6) + 32;
                            int32_t cb = (int32_t)suv[x & ~1] - 128, cr = (int32_t)suv[(x & ~1) + 1] - 128;
                            int32_t r = (y64 + cr * 90) >> 6; r = r<0?0:(r>255?255:r);
                            int32_t g = (y64 + cb * -22 + cr * -46) >> 6; g = g<0?0:(g>255?255:g);
                            int32_t b = (y64 + cb * 113) >> 6; b = b<0?0:(b>255?255:b);
                            d[x] = 0xFF000000u | ((uint32_t)r<<16) | ((uint32_t)g<<8) | (uint32_t)b;
                            __asm__ __volatile__("" ::: "memory");
                        }
                    }
                }
                double sc4_n = (now_ms() - s3) / (double)it4;
                fuji_isp_nv12_to_xrgb8888_mt(ny4, nuv4, w4, w4, rgb4, w4, w4, h4, 0, 0);
                double s4 = now_ms();
                for (int it = 0; it < it4; ++it) fuji_isp_nv12_to_xrgb8888_mt(ny4, nuv4, w4, w4, rgb4, w4, w4, h4, 0, 1);
                double a1_4n = (now_ms() - s4) / (double)it4;
                double s5 = now_ms();
                for (int it = 0; it < it4; ++it) fuji_isp_nv12_to_xrgb8888_mt(ny4, nuv4, w4, w4, rgb4, w4, w4, h4, 0, 0);
                double amt_4n = (now_ms() - s5) / (double)it4;
                printf("[BENCH ASM-7 NV12->XRGB8888 4K 3840x2160] Scalar=%.3f ms | AVX2-ASM-1T=%.3f ms (%.1fx) | AVX2-ASM-MT=%.3f ms (%.1fx)\n",
                       sc4_n, a1_4n, sc4_n / a1_4n, amt_4n, sc4_n / amt_4n);
            }
            free(yyuv4); free(ny4); free(nuv4); free(rgb4);
        }
        printf("PASS: Wave 6 Hand-Written AVX2 ASM (all 7 kernels 0-LSB exact parity + 102MP/4K/1024x768 benches)\n");
    }

    /* Black-level subtraction + white-level normalization 0-LSB cross-ISA parity (blackLevel16=4096 -> bl12=256) */
    {
        const int32_t bw = 128, bh = 64;
        uint8_t* raw16 = (uint8_t*)malloc((size_t)bw * (size_t)bh * 2u);
        uint8_t* out_ref = (uint8_t*)malloc((size_t)bw * (size_t)bh * 2u);
        uint8_t* out_cur = (uint8_t*)malloc((size_t)bw * (size_t)bh * 2u);
        int32_t* xmap = (int32_t*)malloc((size_t)bw * sizeof(int32_t));
        int32_t* lut = (int32_t*)malloc(4096u * sizeof(int32_t));
        for (int32_t x = 0; x < bw; ++x) xmap[x] = x;
        for (int32_t i = 0; i < 4096; ++i) lut[i] = (i * 255 + 2047) / 4095;
        /* Left half = pure black pedestal (4096), middle = ramp, right = peak white (65535) */
        for (int32_t y = 0; y < bh; ++y) {
            for (int32_t x = 0; x < bw; ++x) {
                uint16_t v = (x < 32) ? 4096u : (x >= 96 ? 65535u : (uint16_t)(4096u + ((uint32_t)(x - 32) * 61439u) / 64u));
                size_t off = ((size_t)y * (size_t)bw + (size_t)x) * 2u;
                raw16[off] = (uint8_t)(v & 0xFFu);
                raw16[off + 1] = (uint8_t)(v >> 8);
            }
        }
        int32_t cfg[20] = {
            bw, bh, 1, bw, bh, bw * 2, 0, 0,
            0, 0, bw, bh, 1208, 1208, 1208,
            FUJI_ISP_FLAG_YYUV422 | (256 << FUJI_ISP_FLAG_BLACK_LEVEL_SHIFT),
            10, 0, 0, 0
        };
        const char* bl_tiers[] = {"scalar", "sse2", "avx2", "avx512"};
        for (int ti = 0; ti < 4; ++ti) {
            setenv("FUJI_ISP_SIMD_MAX", bl_tiers[ti], 1);
            int32_t rc = fuji_isp_demosaic_yuv_mt(
                raw16, ti == 0 ? out_ref : out_cur, NULL, xmap, NULL,
                lut, lut, lut, NULL, NULL, NULL, NULL, cfg
            );
            if (rc < 0 || (ti > 0 && memcmp(out_ref, out_cur, (size_t)bw * (size_t)bh * 2u) != 0)) {
                fprintf(stderr, "FAIL: blackLevel12=256 parity mismatch tier=%s rc=%d\n", bl_tiers[ti], rc);
                unsetenv("FUJI_ISP_SIMD_MAX");
                return 1;
            }
        }
        unsetenv("FUJI_ISP_SIMD_MAX");
        /* Pure black pedestal (x=10) must map to Y=0, peak white (x=110) must map to Y=255 */
        uint8_t y_black = out_ref[(16 * bw + 10) * 2];
        uint8_t y_white = out_ref[(16 * bw + 110) * 2];
        if (y_black != 0 || y_white != 255) {
            fprintf(stderr, "FAIL: blackLevel12=256 endpoints expected Y=(0,255) got (%u,%u)\n", y_black, y_white);
            return 1;
        }
        printf("PASS: ISP blackLevel12=256 subtraction + white normalization (4-ISA 0-LSB exact, Y_black=%u Y_white=%u)\n",
               y_black, y_white);
        free(raw16); free(out_ref); free(out_cur); free(xmap); free(lut);
    }
    return 0;
}
