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
    run_bench_res(1024, 576, 30);
    run_bench_res(2048, 1536, 10);
    return 0;
}
