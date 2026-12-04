#include "fuji_render.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t ref_div255_rounded(uint32_t x) {
    uint32_t t = x + 128u;
    return (t + (t >> 8)) >> 8;
}

static uint32_t ref_uyvy_to_rgb(const uint8_t* pair, int odd) {
    uint32_t u = pair[0], y0 = pair[1], v = pair[2], y1 = pair[3];
    if ((u | y0 | v | y1) == 0u ||
        (u == 0u && y0 == 0u && v == 0x80u && y1 == 0x80u) ||
        (u == 0x80u && y0 == 0x80u && v == 0u && y1 == 0u)) return 0u;
    int32_t y = (int32_t)(odd ? y1 : y0);
    int32_t d = (int32_t)u - 128;
    int32_t e = (int32_t)v - 128;
    int32_t r = (256 * y + 359 * e + 128) >> 8;
    int32_t g = (256 * y - 88 * d - 183 * e + 128) >> 8;
    int32_t b = (256 * y + 454 * d + 128) >> 8;
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static uint32_t ref_load_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t ref_ror32_8(uint32_t x) {
    return (x >> 8) | (x << 24);
}

static int test_fill_u32(void) {
    const int lengths[] = { 1, 3, 4, 15, 16, 31, 32, 63, 64, 127, 128, 131, 4096 };
    for (size_t k = 0; k < sizeof(lengths) / sizeof(lengths[0]); ++k) {
        int len = lengths[k];
        uint8_t* buf = (uint8_t*)calloc((size_t)len + 8, 1);
        const uint32_t pat = 0xff112233u;
        fuji_render_fill_u32(buf, len, pat);
        for (int i = 0; i < len; ++i) {
            uint8_t exp = (uint8_t)((pat >> ((i & 3) * 8)) & 0xffu);
            if (buf[i] != exp) {
                fprintf(stderr, "FAIL fill_u32 len=%d idx=%d got=0x%02x exp=0x%02x\n", len, i, buf[i], exp);
                free(buf);
                return 1;
            }
        }
        if (buf[len] != 0) {
            fprintf(stderr, "FAIL fill_u32 buffer overrun len=%d\n", len);
            free(buf);
            return 1;
        }
        free(buf);
    }
    return 0;
}

static int test_filtered_morton(void) {
    /* 1. Adjacent Morton texels are opaque red and transparent blue (2x magnification bilinear). */
    uint8_t texture[256] = {255, 0, 0, 255, 0, 255, 0, 0};
    uint8_t frame[16] = {0};
    const uint8_t expected[16] = {
        255, 0, 0, 255, 191, 0, 0, 255, 64, 0, 0, 255, 0, 0, 0, 0
    };
    fuji_render_blit_filtered_morton(texture, frame, 4, 8, 8, 1, 0, 1, 0, 4,
                                     0.25, 0.5, 0.5, 0.0, 0.0, 1.0);
    if (memcmp(frame, expected, sizeof(frame)) != 0) {
        fprintf(stderr, "FAIL filtered Morton edge or alpha mismatch\n");
        return 1;
    }

    /* 2. Out-of-range and NaN/Inf UV safety: must not UB/crash or mutate frame. */
    uint8_t guard_frame[64];
    memset(guard_frame, 0x5a, sizeof(guard_frame));
    uint8_t guard_ref[64];
    memcpy(guard_ref, guard_frame, sizeof(guard_ref));
    const double bad_coords[] = { -1e20, 1e20, -INFINITY, INFINITY, NAN };
    for (size_t i = 0; i < sizeof(bad_coords) / sizeof(bad_coords[0]); ++i) {
        double c = bad_coords[i];
        fuji_render_blit_filtered_morton(texture, guard_frame, 4, 8, 8, 1, 0, 4, 0, 4,
                                         c, 0.5, 0.5, 0.0, 0.0, 1.0);
        fuji_render_blit_filtered_morton(texture, guard_frame, 4, 8, 8, 1, 0, 4, 0, 4,
                                         0.5, c, 0.5, 0.0, 0.0, 1.0);
        fuji_render_blit_filtered_morton(texture, guard_frame, 4, 8, 8, 1, 0, 4, 0, 4,
                                         c, c, 2.33, 0.0, 0.0, 1.0);
        fuji_render_blit_filtered_morton(texture, guard_frame, 4, 8, 8, 1, 0, 4, 0, 4,
                                         c, 0.5, 0.5, 0.2, 0.2, 0.5);
    }
    if (memcmp(guard_frame, guard_ref, sizeof(guard_frame)) != 0) {
        fprintf(stderr, "FAIL filtered Morton out-of-range/NaN mutated destination frame\n");
        return 1;
    }

    /* 3. Heavy 0.43x horizontal minification on 1-px thin vertical white strokes over transparent blue. */
    const int mw = 24, mh = 8;
    uint8_t linear_min[24 * 8 * 4];
    uint8_t morton_min[24 * 8 * 4];
    for (int y = 0; y < mh; ++y) {
        for (int x = 0; x < mw; ++x) {
            uint8_t* p = linear_min + (y * mw + x) * 4;
            if (x % 3 == 1) {
                p[0] = 255; p[1] = 255; p[2] = 255; p[3] = 255; /* opaque white stroke */
            } else {
                p[0] = 0; p[1] = 255; p[2] = 0; p[3] = 0; /* transparent blue gap */
            }
        }
    }
    fuji_render_morton_tile_8x8(linear_min, morton_min, mw, mh, mw * 4);
    uint8_t min_frame[16 * 8 * 4];
    memset(min_frame, 0, sizeof(min_frame));
    const double du = 1.0 / 0.43;
    const int dst_w = 10; /* floor(24 * 0.43) = 10 */
    fuji_render_blit_filtered_morton(morton_min, min_frame, 16, mw, mh, mw / 8,
                                     0, mh, 0, dst_w, 0.5 * du, 0.5, du, 0.0, 0.0, 1.0);
    for (int x = 0; x < dst_w; ++x) {
        const uint8_t* p = min_frame + (3 * 16 + x) * 4;
        if (p[0] < 32 || p[1] != 255 || p[2] != 255 || p[3] != 255) {
            fprintf(stderr, "FAIL 0.43x minification col=%d got=[%u,%u,%u,%u]\n", x, p[0], p[1], p[2], p[3]);
            return 1;
        }
    }

    /* 4. OOBE language glyph 82x32 inside 96x32 Morton storage (padding cols 82..95 sentinel magenta). */
    const int lw = 82, lh = 32, lpitch = 96;
    uint8_t* lang_lin = (uint8_t*)calloc((size_t)(lpitch * lh * 4), 1);
    uint8_t* lang_morton = (uint8_t*)calloc((size_t)(lpitch * lh * 4), 1);
    uint8_t* lang_frame = (uint8_t*)calloc((size_t)(160 * 64 * 4), 1);
    for (int y = 0; y < lh; ++y) {
        for (int x = 0; x < lpitch; ++x) {
            uint8_t* p = lang_lin + (y * lpitch + x) * 4;
            if (x >= lw) {
                /* Magenta padding sentinel outside logical 82px width */
                p[0] = 255; p[1] = 255; p[2] = 0; p[3] = 255;
            } else if (x == 1 || x == 80) {
                /* Crisp white ink at leftmost/rightmost language glyph bounds x=1..80 */
                p[0] = 255; p[1] = 220; p[2] = 220; p[3] = 220;
            }
        }
    }
    fuji_render_morton_tile_8x8(lang_lin, lang_morton, lpitch, lh, lpitch * 4);
    const double sx = 1.5975609756;
    const double sy = 1.59375;
    fuji_render_blit_filtered_morton(lang_morton, lang_frame, 160, lw, lh, lpitch / 8,
                                     0, 51, 0, 131, 0.5 / sx, 0.5 / sy, 1.0 / sx, 0.0, 0.0, 1.0 / sy);
    for (int y = 0; y < 51; ++y) {
        for (int x = 0; x < 131; ++x) {
            const uint8_t* p = lang_frame + (y * 160 + x) * 4;
            if (p[0] > 0 && (p[1] != 220 || p[2] != 220 || p[3] != 220)) {
                fprintf(stderr, "FAIL OOBE 82x32 padding bleed at (%d,%d) got=[%u,%u,%u,%u]\n",
                        x, y, p[0], p[1], p[2], p[3]);
                free(lang_lin); free(lang_morton); free(lang_frame);
                return 1;
            }
        }
    }
    /* Verify right ink stroke near x=80*1.5976=128 rendered cleanly. */
    if (lang_frame[(25 * 160 + 128) * 4] < 200) {
        fprintf(stderr, "FAIL OOBE 82x32 right stroke missing alpha=%u\n", lang_frame[(25 * 160 + 128) * 4]);
        free(lang_lin); free(lang_morton); free(lang_frame);
        return 1;
    }
    free(lang_lin);
    free(lang_morton);
    free(lang_frame);
    return 0;
}

static int test_morton_tile(void) {
    const int w = 32, h = 24, stride = w * 4;
    uint8_t* src = (uint8_t*)malloc((size_t)(w * h * 4));
    uint8_t* dst = (uint8_t*)calloc((size_t)(w * h * 4), 1);
    uint8_t* ref = (uint8_t*)calloc((size_t)(w * h * 4), 1);
    for (int i = 0; i < w * h * 4; ++i) src[i] = (uint8_t)((i * 37 + 13) & 0xff);

    fuji_render_morton_tile_8x8(src, dst, w, h, stride);

    int off = 0;
    for (int top = 0; top < h; top += 8) {
        for (int left = 0; left < w; left += 8) {
            for (int m = 0; m < 64; ++m) {
                int mc = (m & 1) + ((m >> 1) & 2) + ((m >> 2) & 4);
                int mr = ((m >> 1) & 1) + ((m >> 2) & 2) + ((m >> 3) & 4);
                int s = (top + mr) * stride + ((left + mc) << 2);
                memcpy(ref + off, src + s, 4);
                off += 4;
            }
        }
    }
    if (memcmp(dst, ref, (size_t)(w * h * 4)) != 0) {
        fprintf(stderr, "FAIL morton_tile_8x8 mismatch\n");
        free(src); free(dst); free(ref);
        return 1;
    }
    free(src); free(dst); free(ref);
    return 0;
}

static int test_composite_1to1(void) {
    const int w = 130, h = 16; /* non-multiple of 8 to test SIMD + scalar tail */
    const int px = 10, py = 2, pw = 104, ph = 10, pstride = pw * 2;
    uint8_t* osd = (uint8_t*)malloc((size_t)(w * h * 4));
    uint8_t* pic = (uint8_t*)malloc((size_t)(pstride * ph));
    uint32_t* got = (uint32_t*)calloc((size_t)(w * h), sizeof(uint32_t));
    uint32_t* ref = (uint32_t*)calloc((size_t)(w * h), sizeof(uint32_t));

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int i = (y * w + x) * 4;
            uint8_t a = (x < 24) ? 255 : ((x < 48) ? 0 : (uint8_t)((x * 17 + y * 31) & 0xff));
            osd[i + 0] = a;
            osd[i + 1] = (uint8_t)((x * 3) & 0xff);
            osd[i + 2] = (uint8_t)((y * 15) & 0xff);
            osd[i + 3] = (uint8_t)((x ^ y) & 0xff);
        }
    }
    for (int y = 0; y < ph; ++y) {
        for (int x = 0; x < pw; x += 2) {
            int i = y * pstride + x * 2;
            if (x == 0 || (x == 16 && y == 3)) {
                /* BUG-09 all-zero UYVY macro-pixel test */
                pic[i] = pic[i + 1] = pic[i + 2] = pic[i + 3] = 0;
            } else if (x == 2 || (x == 18 && y == 4)) {
                /* BUG-A5-5 GFX100S 2.13 Milbeaut 0x80800000 ([00 00 80 80]) pillarbox black fill */
                pic[i] = 0x00; pic[i + 1] = 0x00; pic[i + 2] = 0x80; pic[i + 3] = 0x80;
            } else if (x == 4 || (x == 20 && y == 5)) {
                /* BUG-A5-5 GFX100S 2.13 Milbeaut 0x00008080 ([80 80 00 00]) pillarbox black fill */
                pic[i] = 0x80; pic[i + 1] = 0x80; pic[i + 2] = 0x00; pic[i + 3] = 0x00;
            } else {
                pic[i + 0] = (uint8_t)((x * 5 + 32) & 0xff);
                pic[i + 1] = (uint8_t)((y * 23 + x) & 0xff);
                pic[i + 2] = (uint8_t)((255 - x * 2) & 0xff);
                pic[i + 3] = (uint8_t)((y * 19 + x * 3) & 0xff);
            }
        }
    }

    const int alphas[] = { 255, 180, 1 };
    for (size_t ai = 0; ai < sizeof(alphas) / sizeof(alphas[0]); ++ai) {
        int pa = alphas[ai];
        fuji_render_composite_pic1_osd0(osd, 0, w * 4, pic, px, py, pw, ph, pstride, pa, 0, w, h, NULL, NULL, w, h, got);
        for (int row = 0; row < h; ++row) {
            int in_y = (row >= py && row < py + ph);
            for (int col = 0; col < w; ++col) {
                uint32_t argb = ref_ror32_8(ref_load_u32(osd + (row * w + col) * 4));
                uint32_t a = argb >> 24;
                uint32_t out;
                if (a == 255u) {
                    out = argb;
                } else {
                    uint32_t bg = 0xff000000u;
                    if (in_y && col >= px && col < px + pw) {
                        int lx = col - px;
                        uint32_t rgb = ref_uyvy_to_rgb(pic + (row - py) * pstride + (lx & ~1) * 2, lx & 1);
                        if (pa >= 255) {
                            bg = 0xff000000u | rgb;
                        } else {
                            uint32_t pr = ref_div255_rounded(((rgb >> 16) & 0xffu) * (uint32_t)pa);
                            uint32_t pg = ref_div255_rounded(((rgb >> 8) & 0xffu) * (uint32_t)pa);
                            uint32_t pb = ref_div255_rounded((rgb & 0xffu) * (uint32_t)pa);
                            bg = 0xff000000u | (pr << 16) | (pg << 8) | pb;
                        }
                    }
                    if (a == 0u) {
                        out = bg;
                    } else {
                        uint32_t inv = 255u - a;
                        uint32_t r = ref_div255_rounded(((argb >> 16) & 0xffu) * a + ((bg >> 16) & 0xffu) * inv);
                        uint32_t g = ref_div255_rounded(((argb >> 8) & 0xffu) * a + ((bg >> 8) & 0xffu) * inv);
                        uint32_t b = ref_div255_rounded((argb & 0xffu) * a + (bg & 0xffu) * inv);
                        out = 0xff000000u | (r << 16) | (g << 8) | b;
                    }
                }
                ref[row * w + col] = out;
                if (got[row * w + col] != out) {
                    fprintf(stderr, "FAIL composite pa=%d (%d,%d) got=0x%08x exp=0x%08x\n",
                            pa, col, row, got[row * w + col], out);
                    free(osd); free(pic); free(got); free(ref);
                    return 1;
                }
            }
        }
    }

    free(osd); free(pic); free(got); free(ref);
    return 0;
}

static int test_argb_to_pre(void) {
    uint32_t src[35], dst[35];
    for (int i = 0; i < 35; ++i) src[i] = 0xff000000u | (uint32_t)(i * 0x050301);
    int32_t all_op = fuji_render_argb_to_pre(src, dst, 35);
    if (all_op != 1 || memcmp(src, dst, sizeof(src)) != 0) {
        fprintf(stderr, "FAIL argb_to_pre opaque fastpath\n");
        return 1;
    }
    src[17] = 0x80ff8040u;
    all_op = fuji_render_argb_to_pre(src, dst, 35);
    uint32_t exp = (0x80u << 24) |
        (ref_div255_rounded(0xffu * 0x80u) << 16) |
        (ref_div255_rounded(0x80u * 0x80u) << 8) |
        ref_div255_rounded(0x40u * 0x80u);
    if (all_op != 0 || dst[17] != exp) {
        fprintf(stderr, "FAIL argb_to_pre translucent got=0x%08x exp=0x%08x all_op=%d\n", dst[17], exp, all_op);
        return 1;
    }
    return 0;
}

static int test_linear_gradient_v2(void) {
    const int w = 130, h = 40;
    uint8_t* frame = (uint8_t*)calloc((size_t)(w * h * 4), 1);
    uint32_t lut[128];
    for (int i = 0; i < 128; ++i) {
        uint32_t c = (uint32_t)(0x20 + i);
        lut[i] = 0xff000000u | (c << 16) | ((255u - c) << 8) | (c ^ 0x55u);
    }
    /* Diagonal gradient (m3 != 0) exercising AVX-512 / AVX2 double vector + gather path */
    fuji_render_fill_linear_gradient_rect_rgba(frame, w, h, 5, 4, 125, 36, 0.008, 0.01, -0.05, lut, 128, 1);
    for (int row = 4; row < 36; ++row) {
        double y_vg = (double)h - ((double)row + 0.5);
        double rbase = 0.01 * y_vg - 0.05;
        for (int col = 5; col < 125; ++col) {
            double t = 0.008 * ((double)col + 0.5) + rbase;
            if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
            int idx = (int)(t * 127.0 + 0.5);
            if (idx < 0) idx = 0; else if (idx > 127) idx = 127;
            uint32_t c = lut[idx];
            uint32_t exp = ((c >> 24) & 0xffu) | (((c >> 16) & 0xffu) << 8) | (((c >> 8) & 0xffu) << 16) | ((c & 0xffu) << 24);
            uint32_t got = ref_load_u32(frame + ((row * w + col) << 2));
            if (got != exp) {
                fprintf(stderr, "FAIL linear_gradient_v2 (%d,%d) got=0x%08x exp=0x%08x\n", col, row, got, exp);
                free(frame);
                return 1;
            }
        }
    }
    free(frame);
    return 0;
}

static int test_composite_planes_matrix_v2(void) {
    const int w = 68, h = 20;
    uint8_t* osd = (uint8_t*)calloc((size_t)(w * h * 4), 1);
    uint8_t* pic0 = (uint8_t*)malloc((size_t)(40 * 12 * 2));
    uint8_t* pic1 = (uint8_t*)malloc((size_t)(24 * 10 * 2));
    uint32_t* out = (uint32_t*)calloc((size_t)(w * h), sizeof(uint32_t));
    for (int i = 0; i < 40 * 12 * 2; i += 4) { pic0[i] = 0x80; pic0[i + 1] = 0x90; pic0[i + 2] = 0x80; pic0[i + 3] = 0x90; }
    for (int i = 0; i < 24 * 10 * 2; i += 4) { pic1[i] = 0x70; pic1[i + 1] = 0xc0; pic1[i + 2] = 0xa0; pic1[i + 3] = 0xc0; }
    /* Single opaque red OSD pixel at (1,1) */
    osd[(1 * w + 1) * 4 + 0] = 0xff; osd[(1 * w + 1) * 4 + 1] = 0x00; osd[(1 * w + 1) * 4 + 2] = 0x00; osd[(1 * w + 1) * 4 + 3] = 0xff;
    const int32_t mat[9] = { 1200, -100, 20, -40, 1100, -30, 10, -80, 1150 };
    const int32_t cfg[20] = {
        0, w * 4,
        4, 2, 40, 12, 80,
        36, 4, 24, 10, 48,
        180, 0, (int32_t)0xff212320u,
        w, h, w, h, 2
    };
    fuji_render_composite_planes_matrix(osd, pic0, pic1, NULL, NULL, mat, cfg, out);
    /* Verify non-black backdrop pixel (0,0) received matrix transform and differs from raw 0xFF212320 */
    if ((out[0] >> 24) != 0xffu || out[0] == 0xff212320u) {
        fprintf(stderr, "FAIL composite_planes_matrix_v2 backdrop=0x%08x\n", out[0]);
        free(osd); free(pic0); free(pic1); free(out);
        return 1;
    }
    /* Verify PIC0 pixel (10,5) and overlapping PIC0+PIC1 pixel (40,6) are non-zero and distinct */
    if (out[5 * w + 10] == out[0] || out[6 * w + 40] == out[5 * w + 10]) {
        fprintf(stderr, "FAIL composite_planes_matrix_v2 planes p0=0x%08x p01=0x%08x\n", out[5 * w + 10], out[6 * w + 40]);
        free(osd); free(pic0); free(pic1); free(out);
        return 1;
    }
    free(osd); free(pic0); free(pic1); free(out);
    return 0;
}

static int test_composite_lcdc_to_argb_pre(void) {
    /* Verify fuji_render_composite_lcdc_to_argb_pre is bit-identical to
     * fuji_render_composite_planes_matrix followed by fuji_render_argb_to_pre
     * across 1:1 & scaled, opaque & translucent backdrops, PIC0+PIC1+OSD0,
     * NULL OSD, non-multiple-of-16 widths, and color matrix modes 0/1/2. */
    const int32_t src_w = 99, src_h = 41;
    const int32_t osd_stride = src_w * 4;
    uint8_t* osd = (uint8_t*)calloc((size_t)(src_h * osd_stride), 1);
    for (int32_t y = 0; y < src_h; ++y) {
        for (int32_t x = 0; x < src_w; ++x) {
            uint8_t a = (x < 16) ? 0xffu : (x < 32) ? 0x00u : (uint8_t)((x * 17 + y * 11) & 0xffu);
            if (y == 1) a = 0x00u; /* full transparent OSD row */
            int32_t off = y * osd_stride + x * 4;
            osd[off + 0] = a;
            osd[off + 1] = (uint8_t)((x * 3) & 0xff);
            osd[off + 2] = (uint8_t)((y * 5) & 0xff);
            osd[off + 3] = (uint8_t)(((x ^ y) * 7) & 0xff);
        }
    }
    const int32_t p0_w = 40, p0_h = 20, p0_stride = p0_w * 2;
    uint8_t* pic0 = (uint8_t*)malloc((size_t)(p0_h * p0_stride));
    for (int32_t y = 0; y < p0_h; ++y) {
        for (int32_t x = 0; x < p0_w; x += 2) {
            int32_t off = y * p0_stride + x * 2;
            pic0[off + 0] = (uint8_t)(80 + (x & 31));
            pic0[off + 1] = (uint8_t)(40 + y * 4);
            pic0[off + 2] = (uint8_t)(176 - (x & 31));
            pic0[off + 3] = (uint8_t)(50 + y * 4);
        }
    }
    const int32_t p1_w = 32, p1_h = 16, p1_stride = p1_w * 2;
    uint8_t* pic1 = (uint8_t*)malloc((size_t)(p1_h * p1_stride));
    for (int32_t y = 0; y < p1_h; ++y) {
        for (int32_t x = 0; x < p1_w; x += 2) {
            int32_t off = y * p1_stride + x * 2;
            pic1[off + 0] = 0x58u;
            pic1[off + 1] = (uint8_t)(90 + x + y);
            pic1[off + 2] = 0xa8u;
            pic1[off + 3] = (uint8_t)(100 + x + y);
        }
    }
    const int32_t diag_mat[9] = { 1300, 0, 0, 0, 1200, 0, 0, 0, 1100 };
    const int32_t full_mat[9] = { 1190, -110, 32, -55, 1130, -45, 22, -135, 1210 };

    const struct {
        int32_t out_w, out_h, mmode, use_osd, p1_alpha;
        uint32_t backdrop;
        const int32_t* mat;
    } cases[] = {
        { src_w, src_h, 0, 1, 255, 0xff212320u, NULL },
        { src_w, src_h, 1, 1, 180, 0xff212320u, diag_mat },
        { src_w, src_h, 2, 1, 180, 0xff212320u, full_mat },
        { src_w, src_h, 0, 1, 180, 0x804080c0u, NULL },
        { src_w, src_h, 0, 0, 180, 0x804080c0u, NULL },
        { src_w, src_h, 0, 0, 0,   0x40ff8040u, NULL },
        { 73,    29,    2, 1, 180, 0xff102030u, full_mat },
        { 73,    29,    0, 1, 180, 0x804080c0u, NULL },
        { 73,    29,    0, 0, 0,   0x60204080u, NULL },
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        const int32_t ow = cases[c].out_w;
        const int32_t oh = cases[c].out_h;
        const int32_t n = ow * oh;
        int32_t* srows = (int32_t*)malloc((size_t)oh * sizeof(int32_t));
        int32_t* scols = (int32_t*)malloc((size_t)ow * sizeof(int32_t));
        for (int32_t r = 0; r < oh; ++r) srows[r] = ((2 * r + 1) * src_h) / (2 * oh);
        for (int32_t x = 0; x < ow; ++x) scols[x] = ((2 * x + 1) * src_w) / (2 * ow);

        const int32_t cfg[20] = {
            0, osd_stride,
            10, 4, p0_w, p0_h, p0_stride,
            34, 8, p1_w, p1_h, p1_stride,
            cases[c].p1_alpha, 0, (int32_t)cases[c].backdrop,
            src_w, src_h, ow, oh, cases[c].mmode
        };
        uint32_t* ref_argb = (uint32_t*)calloc((size_t)n, sizeof(uint32_t));
        uint32_t* ref_pre  = (uint32_t*)calloc((size_t)n, sizeof(uint32_t));
        uint32_t* got_pre  = (uint32_t*)calloc((size_t)n, sizeof(uint32_t));
        const uint8_t* osd_ptr = cases[c].use_osd ? osd : NULL;

        fuji_render_composite_planes_matrix(osd_ptr, pic0, pic1, srows, scols, cases[c].mat, cfg, ref_argb);
        int32_t exp_opaque = fuji_render_argb_to_pre(ref_argb, ref_pre, n);
        int32_t got_opaque = fuji_render_composite_lcdc_to_argb_pre(osd_ptr, pic0, pic1, srows, scols, cases[c].mat, cfg, got_pre);

        if (got_opaque != exp_opaque) {
            fprintf(stderr, "FAIL composite_lcdc_to_argb_pre case=%zu opaque got=%d exp=%d\n", c, got_opaque, exp_opaque);
            free(srows); free(scols); free(ref_argb); free(ref_pre); free(got_pre);
            free(osd); free(pic0); free(pic1);
            return 1;
        }
        for (int32_t i = 0; i < n; ++i) {
            if (got_pre[i] != ref_pre[i]) {
                fprintf(stderr, "FAIL composite_lcdc_to_argb_pre case=%zu idx=%d got=0x%08x exp=0x%08x\n",
                        c, i, got_pre[i], ref_pre[i]);
                free(srows); free(scols); free(ref_argb); free(ref_pre); free(got_pre);
                free(osd); free(pic0); free(pic1);
                return 1;
            }
        }
        free(srows); free(scols); free(ref_argb); free(ref_pre); free(got_pre);
    }
    free(osd); free(pic0); free(pic1);
    return 0;
}

static int test_isp_bayer_to_yuv_peaking_v2(void) {
    const int sw = 64, sh = 32, dw = 64, dh = 32, stride = dw * 2;
    uint8_t* raw = (uint8_t*)malloc((size_t)(sw * sh * 2));
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            /* Sharp vertical edge at x == 32 to trigger 5-tap HPF Focus Peaking */
            uint16_t v = (x < 32) ? 0x1000u : 0xF000u;
            int idx = (y * sw + x) * 2;
            raw[idx] = (uint8_t)(v & 0xffu);
            raw[idx + 1] = (uint8_t)(v >> 8);
        }
    }
    int32_t xmap[64];
    for (int x = 0; x < dw; ++x) xmap[x] = x;
    int32_t lut[4096];
    for (int i = 0; i < 4096; ++i) lut[i] = (i * 255) / 4095;
    int32_t hist[1024];
    uint8_t* uyvy = (uint8_t*)calloc((size_t)(dh * stride), 1);
    const int32_t cfg[19] = {
        sw, sh, 1, dw, dh, stride, 0, 0, 0, 0, dw, dh,
        1024, 1024, 1024, 8 /* peaking */, 10, 40,
        (76) | (0x55 << 8) | (0xFF << 16)
    };
    int32_t stamped = fuji_render_isp_bayer_to_yuv_peaking(raw, uyvy, NULL, xmap, NULL, lut, lut, lut, NULL, hist, cfg);
    int32_t hist_total = 0;
    for (int i = 0; i < 256; ++i) hist_total += hist[i];
    if (stamped <= 0 || hist_total != dw * dh) {
        fprintf(stderr, "FAIL isp_bayer_to_yuv_peaking_v2 stamped=%d hist_total=%d\n", stamped, hist_total);
        free(raw); free(uyvy);
        return 1;
    }
    free(raw); free(uyvy);
    return 0;
}

static int test_isp_bayer_border_cfa_parity(void) {
    /* BUG-V3-7-6: Uniform colored RGGB Bayer frame (R=3000, G=1800, B=600) must demosaic identically
     * on top/bottom/left/right border rows/columns as in the interior (no CFA parity inversion!). */
    const int sw = 32, sh = 16, dw = 32, dh = 16, stride = dw * 2;
    uint8_t* raw = (uint8_t*)malloc((size_t)(sw * sh * 2));
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            uint16_t v12 = ((y & 1) == 0 && (x & 1) == 0) ? 3000u
                         : ((y & 1) == 1 && (x & 1) == 1) ? 600u
                         : 1800u;
            uint16_t v16 = (uint16_t)(v12 << 4);
            int idx = (y * sw + x) * 2;
            raw[idx] = (uint8_t)(v16 & 0xffu);
            raw[idx + 1] = (uint8_t)(v16 >> 8);
        }
    }
    int32_t xmap[32];
    for (int x = 0; x < dw; ++x) xmap[x] = x;
    int32_t lut[4096];
    for (int i = 0; i < 4096; ++i) lut[i] = (i * 255) / 4095;
    uint8_t* uyvy = (uint8_t*)calloc((size_t)(dh * stride), 1);
    const int32_t cfg[19] = {
        sw, sh, 1, dw, dh, stride, 0, 0, 0, 0, dw, dh,
        1024, 1024, 1024, 0, 10, 0, 0
    };
    fuji_render_isp_bayer_to_yuv_peaking(raw, uyvy, NULL, xmap, NULL, lut, lut, lut, NULL, NULL, cfg);

    /* Interior reference macro-pixel at (x=10, y=8) */
    const uint8_t* ref = uyvy + 8 * stride + 10 * 2;
    const int check_coords[][2] = {
        {0, 0}, {sw - 2, 0}, {10, 0},
        {0, sh - 1}, {sw - 2, sh - 1}, {10, sh - 1},
        {0, 8}, {sw - 2, 8}
    };
    for (size_t i = 0; i < sizeof(check_coords) / sizeof(check_coords[0]); ++i) {
        int x = check_coords[i][0], y = check_coords[i][1];
        const uint8_t* p = uyvy + y * stride + x * 2;
        if (memcmp(p, ref, 4) != 0) {
            fprintf(stderr, "FAIL isp_bayer_border_cfa_parity (%d,%d) got=[%u,%u,%u,%u] exp=[%u,%u,%u,%u]\n",
                    x, y, p[0], p[1], p[2], p[3], ref[0], ref[1], ref[2], ref[3]);
            free(raw); free(uyvy);
            return 1;
        }
    }
    free(raw); free(uyvy);
    return 0;
}

static uint32_t ref_yyuv_to_rgb(const uint8_t* pair, int odd) {
    uint32_t y0 = pair[0], y1 = pair[1], u = pair[2], v = pair[3];
    if ((y0 | y1 | u | v) == 0u ||
        (y0 == 0x80u && y1 == 0x80u && u == 0u && v == 0u)) return 0u;
    int32_t y = (int32_t)(odd ? y1 : y0);
    int32_t d = (int32_t)u - 128;
    int32_t e = (int32_t)v - 128;
    int32_t r = (256 * y + 359 * e + 128) >> 8;
    int32_t g = (256 * y - 88 * d - 183 * e + 128) >> 8;
    int32_t b = (256 * y + 454 * d + 128) >> 8;
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static int test_composite_planes_yyuv422(void) {
    /* Verify FUJI_RENDER_CFG_FLAG_YYUV422 bit-exact parity across 1:1 & scaled SIMD/scalar paths,
     * including GFX100S 2.13 PIC1 film-strip sprocket 50%-blended words (0x7e7f3e41 -> neutral gray). */
    const int32_t src_w = 100, src_h = 20;
    const int32_t p0_x = 8, p0_y = 2, p0_w = 84, p0_h = 16, p0_stride = p0_w * 2;
    const int32_t p1_x = 12, p1_y = 4, p1_w = 72, p1_h = 12, p1_stride = p1_w * 2;
    uint8_t* osd = (uint8_t*)calloc((size_t)(src_w * src_h * 4), 1);
    uint8_t* pic0 = (uint8_t*)malloc((size_t)(p0_h * p0_stride));
    uint8_t* pic1 = (uint8_t*)malloc((size_t)(p1_h * p1_stride));
    for (int32_t y = 0; y < p0_h; ++y) {
        for (int32_t x = 0; x < p0_w; x += 2) {
            uint8_t* p = pic0 + y * p0_stride + x * 2;
            if (x == 0) {
                p[0] = 0x00; p[1] = 0x00; p[2] = 0x00; p[3] = 0x00; /* all-zero black */
            } else if (x == 2) {
                p[0] = 0x00; p[1] = 0x00; p[2] = 0x80; p[3] = 0x80; /* 0x80800000 native YYUV black */
            } else if (x == 4) {
                p[0] = 0x41; p[1] = 0x3e; p[2] = 0x7f; p[3] = 0x7e; /* 0x7e7f3e41 50%-blended film-strip gray */
            } else if (x == 6) {
                p[0] = 0x80; p[1] = 0x80; p[2] = 0x00; p[3] = 0x00; /* 0x00008080 legacy black sentinel */
            } else {
                p[0] = (uint8_t)((30 + x * 2 + y * 5) & 0xff);
                p[1] = (uint8_t)((40 + x * 2 + y * 3) & 0xff);
                p[2] = (uint8_t)((64 + (x & 63)) & 0xff);
                p[3] = (uint8_t)((192 - (x & 63)) & 0xff);
            }
        }
    }
    for (int32_t y = 0; y < p1_h; ++y) {
        for (int32_t x = 0; x < p1_w; x += 2) {
            uint8_t* p = pic1 + y * p1_stride + x * 2;
            p[0] = 0x41; p[1] = 0x3e; p[2] = 0x7f; p[3] = 0x7e; /* film-strip neutral dark gray */
        }
    }
    /* Transparent OSD everywhere except a few blended pixels */
    osd[(3 * src_w + 15) * 4 + 0] = 0x80; osd[(3 * src_w + 15) * 4 + 1] = 0xff;
    osd[(3 * src_w + 15) * 4 + 2] = 0x40; osd[(3 * src_w + 15) * 4 + 3] = 0x20;

    const int32_t sizes[][2] = { { src_w, src_h }, { 73, 15 } };
    for (size_t si = 0; si < 2; ++si) {
        int32_t ow = sizes[si][0], oh = sizes[si][1];
        int32_t* srows = (int32_t*)malloc((size_t)oh * sizeof(int32_t));
        int32_t* scols = (int32_t*)malloc((size_t)ow * sizeof(int32_t));
        for (int32_t r = 0; r < oh; ++r) srows[r] = ((2 * r + 1) * src_h) / (2 * oh);
        for (int32_t x = 0; x < ow; ++x) scols[x] = ((2 * x + 1) * src_w) / (2 * ow);
        const int32_t cfg[20] = {
            0, src_w * 4,
            p0_x, p0_y, p0_w, p0_h, p0_stride,
            p1_x, p1_y, p1_w, p1_h, p1_stride,
            255, 0, (int32_t)0xff000000u,
            src_w, src_h, ow, oh, 0 | FUJI_RENDER_CFG_FLAG_YYUV422
        };
        uint32_t* got = (uint32_t*)calloc((size_t)(ow * oh), sizeof(uint32_t));
        uint32_t* got_pre = (uint32_t*)calloc((size_t)(ow * oh), sizeof(uint32_t));
        fuji_render_composite_planes_matrix(osd, pic0, pic1, srows, scols, NULL, cfg, got);
        fuji_render_composite_lcdc_to_argb_pre(osd, pic0, pic1, srows, scols, NULL, cfg, got_pre);
        for (int32_t dr = 0; dr < oh; ++dr) {
            int32_t sr = (ow == src_w && oh == src_h) ? dr : srows[dr];
            for (int32_t dc = 0; dc < ow; ++dc) {
                int32_t sc = (ow == src_w && oh == src_h) ? dc : scols[dc];
                uint32_t bg = 0xff000000u;
                if (sr >= p1_y && sr < p1_y + p1_h && sc >= p1_x && sc < p1_x + p1_w) {
                    int lx = sc - p1_x;
                    bg = 0xff000000u | ref_yyuv_to_rgb(pic1 + (sr - p1_y) * p1_stride + (lx & ~1) * 2, lx & 1);
                } else if (sr >= p0_y && sr < p0_y + p0_h && sc >= p0_x && sc < p0_x + p0_w) {
                    int lx = sc - p0_x;
                    bg = 0xff000000u | ref_yyuv_to_rgb(pic0 + (sr - p0_y) * p0_stride + (lx & ~1) * 2, lx & 1);
                }
                uint32_t argb = ref_ror32_8(ref_load_u32(osd + (sr * src_w + sc) * 4));
                uint32_t a = argb >> 24;
                uint32_t exp = bg;
                if (a == 255u) exp = argb;
                else if (a != 0u) {
                    uint32_t inv = 255u - a;
                    uint32_t r = ref_div255_rounded(((argb >> 16) & 0xffu) * a + ((bg >> 16) & 0xffu) * inv);
                    uint32_t g = ref_div255_rounded(((argb >> 8) & 0xffu) * a + ((bg >> 8) & 0xffu) * inv);
                    uint32_t b = ref_div255_rounded((argb & 0xffu) * a + (bg & 0xffu) * inv);
                    exp = 0xff000000u | (r << 16) | (g << 8) | b;
                }
                if (got[dr * ow + dc] != exp || got_pre[dr * ow + dc] != exp) {
                    fprintf(stderr, "FAIL yyuv422 si=%zu (%d,%d) got=0x%08x pre=0x%08x exp=0x%08x\n",
                            si, dc, dr, got[dr * ow + dc], got_pre[dr * ow + dc], exp);
                    free(srows); free(scols); free(got); free(got_pre);
                    free(osd); free(pic0); free(pic1);
                    return 1;
                }
            }
        }
        /* Explicitly verify 0x7e7f3e41 film-strip pixel in 1:1 output is neutral dark gray (NOT olive green!) */
        if (si == 0) {
            uint32_t px = got[5 * ow + 14];
            int r = (int)((px >> 16) & 0xffu), g = (int)((px >> 8) & 0xffu), b = (int)(px & 0xffu);
            if (r < 55 || r > 70 || g < 55 || g > 70 || b < 55 || b > 70 || (g - r) > 5 || (g - b) > 5) {
                fprintf(stderr, "FAIL yyuv422 film-strip sprocket not neutral gray: RGB=(%d,%d,%d)\n", r, g, b);
                free(srows); free(scols); free(got); free(got_pre);
                free(osd); free(pic0); free(pic1);
                return 1;
            }
        }
        free(srows); free(scols); free(got); free(got_pre);
    }
    free(osd); free(pic0); free(pic1);
    return 0;
}

static int test_stroke_path_rgba(void) {
    const int32_t w = 64, h = 48;
    const size_t nbytes = (size_t)(w * h * 4);
    uint8_t* got = (uint8_t*)malloc(nbytes);
    uint8_t* ref = (uint8_t*)malloc(nbytes);
    const double x0[5] = { 5.0, 55.0, 55.0,  5.0, 22.0 };
    const double y0[5] = { 6.0,  6.0, 40.0, 40.0, 22.0 };
    const double x1[5] = { 55.0, 55.0,  5.0,  5.0, 22.0 };
    const double y1[5] = {  6.0, 40.0, 40.0,  6.0, 22.0 };
    const uint32_t colors[3] = { 0xff11cc88u, 0x8022aaeeu, 0x8022aaeeu };
    const int32_t src_overs[3] = { 1, 1, 0 };
    for (int tc = 0; tc < 3; ++tc) {
        for (size_t i = 0; i < nbytes; ++i) {
            uint8_t v = (uint8_t)((i * 37u + (unsigned)tc * 53u) & 0xffu);
            got[i] = v;
            ref[i] = v;
        }
        const double rx = 2.5, ry = 1.75;
        const int32_t cl = 3, ct = 4, cr = 60, cb = 44;
        fuji_render_stroke_path_rgba(got, w, x0, y0, x1, y1, 5, rx, ry, cl, ct, cr, cb, colors[tc], src_overs[tc]);

        /* Reference matching SolidCommandRects.StrokePath.paint exactly */
        uint8_t* cov = (uint8_t*)calloc((size_t)(w * h), 1);
        const double inv_rx = 1.0 / rx, inv_ry = 1.0 / ry;
        double min_x = x0[0], max_x = x0[0], min_y = y0[0], max_y = y0[0];
        for (int s = 0; s < 5; ++s) {
            if (x0[s] < min_x) min_x = x0[s];
            if (x0[s] > max_x) max_x = x0[s];
            if (x1[s] < min_x) min_x = x1[s];
            if (x1[s] > max_x) max_x = x1[s];
            if (y0[s] < min_y) min_y = y0[s];
            if (y0[s] > max_y) max_y = y0[s];
            if (y1[s] < min_y) min_y = y1[s];
            if (y1[s] > max_y) max_y = y1[s];
        }
        int32_t bl = (int32_t)floor(min_x - rx - 0.5); if (bl < cl) bl = cl; if (bl > cr) bl = cr;
        int32_t br = (int32_t)ceil(max_x + rx - 0.5);  if (br < cl) br = cl; if (br > cr) br = cr;
        int32_t bt = (int32_t)floor(min_y - ry - 0.5); if (bt < ct) bt = ct; if (bt > cb) bt = cb;
        int32_t bb = (int32_t)ceil(max_y + ry - 0.5);  if (bb < ct) bb = ct; if (bb > cb) bb = cb;
        for (int s = 0; s < 5; ++s) {
            double lox = x0[s] < x1[s] ? x0[s] : x1[s];
            double hix = x0[s] > x1[s] ? x0[s] : x1[s];
            double loy = y0[s] < y1[s] ? y0[s] : y1[s];
            double hiy = y0[s] > y1[s] ? y0[s] : y1[s];
            int32_t sl = (int32_t)floor(lox - rx - 0.5); if (sl < bl) sl = bl; if (sl > br) sl = br;
            int32_t sr = (int32_t)ceil(hix + rx - 0.5);  if (sr < bl) sr = bl; if (sr > br) sr = br;
            int32_t st = (int32_t)floor(loy - ry - 0.5); if (st < bt) st = bt; if (st > bb) st = bb;
            int32_t sb = (int32_t)ceil(hiy + ry - 0.5);  if (sb < bt) sb = bt; if (sb > bb) sb = bb;
            const double ax = x0[s] * inv_rx, ay = y0[s] * inv_ry;
            const double bx = x1[s] * inv_rx, by = y1[s] * inv_ry;
            const double dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
            for (int r = st; r < sb; ++r) {
                for (int c = sl; c < sr; ++c) {
                    if (cov[r * w + c]) continue;
                    const double px = (c + 0.5) * inv_rx, py = (r + 0.5) * inv_ry;
                    double t = (len2 <= 1e-18) ? 0.0 : ((px - ax) * dx + (py - ay) * dy) / len2;
                    if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
                    const double qx = ax + t * dx - px, qy = ay + t * dy - py;
                    if (qx * qx + qy * qy <= 1.0) cov[r * w + c] = 1;
                }
            }
        }
        const uint32_t alpha = (colors[tc] >> 24) & 0xffu;
        const uint32_t blue = (colors[tc] >> 16) & 0xffu;
        const uint32_t green = (colors[tc] >> 8) & 0xffu;
        const uint32_t red = colors[tc] & 0xffu;
        for (int r = ct; r < cb; ++r) {
            for (int c = cl; c < cr; ++c) {
                if (!cov[r * w + c]) continue;
                uint8_t* d = ref + (size_t)(r * w + c) * 4u;
                if (!src_overs[tc] || alpha == 255u) {
                    d[0] = (uint8_t)alpha; d[1] = (uint8_t)blue; d[2] = (uint8_t)green; d[3] = (uint8_t)red;
                } else {
                    uint32_t oa = d[0];
                    uint32_t covg = alpha * 255u + oa * (255u - alpha);
                    d[0] = (uint8_t)ref_div255_rounded(covg);
                    d[1] = (uint8_t)((blue * alpha * 255u + d[1] * oa * (255u - alpha) + covg / 2u) / covg);
                    d[2] = (uint8_t)((green * alpha * 255u + d[2] * oa * (255u - alpha) + covg / 2u) / covg);
                    d[3] = (uint8_t)((red * alpha * 255u + d[3] * oa * (255u - alpha) + covg / 2u) / covg);
                }
            }
        }
        free(cov);
        if (memcmp(got, ref, nbytes) != 0) {
            fprintf(stderr, "FAIL test_stroke_path_rgba tc=%d\n", tc);
            free(got); free(ref);
            return 1;
        }
    }
    free(got); free(ref);
    return 0;
}

static int test_movie_fastpath_and_nt_fill(void) {
    /* 1. Exhaustive full-row YYUV422 Movie/LiveView 1:1 fastpath (1024x32 + transparent/semi/opaque OSD + margin words) */
    const int32_t w = 1024, h = 32, p0_stride = 2560;
    uint8_t* osd = (uint8_t*)calloc((size_t)(w * h * 4), 1);
    uint8_t* pic0 = (uint8_t*)malloc((size_t)(h * p0_stride));
    uint32_t* got = (uint32_t*)calloc((size_t)(w * h), sizeof(uint32_t));
    if (!osd || !pic0 || !got) return 1;
    uint32_t rng = 0x13579bdfu;
    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; x += 2) {
            uint8_t* p = pic0 + (size_t)y * (size_t)p0_stride + (size_t)x * 2u;
            if (x == 0 && (y & 1) == 0) {
                p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 0;
            } else if (x == 2 && (y & 1) == 0) {
                p[0] = 0x80; p[1] = 0x80; p[2] = 0; p[3] = 0;
            } else if (x == 4 && (y & 1) == 0) {
                p[0] = 0; p[1] = 0; p[2] = 0x80; p[3] = 0x80;
            } else {
                rng = rng * 1664525u + 1013904223u;
                p[0] = (uint8_t)(rng >> 24);
                p[1] = (uint8_t)(rng >> 16);
                p[2] = (uint8_t)(rng >> 8);
                p[3] = (uint8_t)rng;
            }
        }
        /* Mix opaque block (x=32..63), semi-transparent block (x=96..111), and transparent rest */
        for (int32_t x = 32; x < 64; ++x) {
            uint8_t* o = osd + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            o[0] = 0xff; o[1] = (uint8_t)(x * 3); o[2] = (uint8_t)(y * 7); o[3] = 0xcc;
        }
        for (int32_t x = 96; x < 112; ++x) {
            uint8_t* o = osd + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            o[0] = 0x77; o[1] = 0x22; o[2] = 0x88; o[3] = 0xee;
        }
    }
    const int32_t cfg[20] = {
        0, w * 4,
        0, 0, w, h, p0_stride,
        0, 0, 0, 0, 0,
        0, 0, (int32_t)0xff000000u,
        w, h, w, h, 0 | FUJI_RENDER_CFG_FLAG_YYUV422
    };
    fuji_render_composite_planes_matrix(osd, pic0, NULL, NULL, NULL, NULL, cfg, got);
    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            uint32_t bg = 0xff000000u | ref_yyuv_to_rgb(pic0 + (size_t)y * (size_t)p0_stride + (size_t)(x & ~1) * 2u, x & 1);
            uint32_t argb = ref_ror32_8(ref_load_u32(osd + ((size_t)y * (size_t)w + (size_t)x) * 4u));
            uint32_t a = argb >> 24;
            uint32_t exp = bg;
            if (a == 255u) exp = argb;
            else if (a != 0u) {
                uint32_t inv = 255u - a;
                uint32_t r = ref_div255_rounded(((argb >> 16) & 0xffu) * a + ((bg >> 16) & 0xffu) * inv);
                uint32_t g = ref_div255_rounded(((argb >> 8) & 0xffu) * a + ((bg >> 8) & 0xffu) * inv);
                uint32_t b = ref_div255_rounded((argb & 0xffu) * a + (bg & 0xffu) * inv);
                exp = 0xff000000u | (r << 16) | (g << 8) | b;
            }
            if (got[(size_t)y * (size_t)w + (size_t)x] != exp) {
                fprintf(stderr, "FAIL test_movie_fastpath (%d,%d) got=0x%08x exp=0x%08x\n",
                        x, y, got[(size_t)y * (size_t)w + (size_t)x], exp);
                free(osd); free(pic0); free(got);
                return 1;
            }
        }
    }
    free(osd); free(pic0); free(got);

    /* 2. Large >= 512 KiB non-temporal fill_u32 (aligned + +4/+12 unaligned start + non-multiple tail) */
    const int32_t nbytes = 600007;
    uint8_t* fbuf = (uint8_t*)malloc((size_t)nbytes + 32u);
    if (!fbuf) return 1;
    const uint32_t pat = 0xa1b2c3d4u;
    for (int off = 0; off <= 12; off += 4) {
        memset(fbuf, 0x55, (size_t)nbytes + 32u);
        fuji_render_fill_u32(fbuf + off, nbytes, pat);
        for (int32_t i = 0; i < nbytes; ++i) {
            uint8_t exp = (uint8_t)((pat >> ((i & 3) * 8)) & 0xffu);
            if (fbuf[off + i] != exp) {
                fprintf(stderr, "FAIL test_nt_fill off=%d idx=%d got=0x%02x exp=0x%02x\n",
                        off, i, fbuf[off + i], exp);
                free(fbuf);
                return 1;
            }
        }
    }
    free(fbuf);
    return 0;
}

static int test_phase8_mt_pillarbox_and_stroke_stress(void) {
    /* 1. Full 1024x768 (triggers 4-thread pool) letterboxed + pillarboxed YYUV422 + sparse HUD OSD */
    const int32_t w = 1024, h = 768;
    const int32_t p1x = 128, p1y = 96, p1w = 768, p1h = 576, p1_stride = p1w * 2 + 64;
    uint8_t* osd = (uint8_t*)calloc((size_t)(w * h * 4), 1);
    uint8_t* pic1 = (uint8_t*)malloc((size_t)(p1h * p1_stride));
    uint32_t* got = (uint32_t*)calloc((size_t)(w * h), sizeof(uint32_t));
    if (!osd || !pic1 || !got) return 1;
    uint32_t rng = 0x2468ace1u;
    for (int32_t y = 0; y < p1h; ++y) {
        for (int32_t x = 0; x < p1w; x += 2) {
            uint8_t* p = pic1 + (size_t)y * (size_t)p1_stride + (size_t)x * 2u;
            rng = rng * 1664525u + 1013904223u;
            p[0] = (uint8_t)(rng >> 24); p[1] = (uint8_t)(rng >> 16);
            p[2] = (uint8_t)(rng >> 8);  p[3] = (uint8_t)rng;
        }
    }
    /* Paint HUD blocks in top bar, left/right margins, and active picture */
    for (int32_t y = 0; y < h; y += 64) {
        for (int32_t x = 16; x < 48; ++x) {
            uint8_t* o = osd + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            o[0] = 0xff; o[1] = 0x10; o[2] = 0x20; o[3] = 0xe0;
        }
        for (int32_t x = 200; x < 240; ++x) {
            uint8_t* o = osd + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            o[0] = 0x80; o[1] = 0x40; o[2] = 0x90; o[3] = 0xf0;
        }
        for (int32_t x = 920; x < 960; ++x) {
            uint8_t* o = osd + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            o[0] = 0x55; o[1] = 0xaa; o[2] = 0x33; o[3] = 0x77;
        }
    }
    const int32_t cfg[20] = {
        0, w * 4,
        0, 0, 0, 0, 0,
        p1x, p1y, p1w, p1h, p1_stride,
        255, 0, (int32_t)0xff123456u,
        w, h, w, h, 0 | FUJI_RENDER_CFG_FLAG_YYUV422
    };
    fuji_render_composite_planes_matrix(osd, NULL, pic1, NULL, NULL, NULL, cfg, got);
    for (int32_t y = 0; y < h; ++y) {
        const int in_y = (y >= p1y && y < p1y + p1h);
        for (int32_t x = 0; x < w; ++x) {
            uint32_t bg = 0xff123456u;
            if (in_y && x >= p1x && x < p1x + p1w) {
                int32_t lx = x - p1x;
                bg = 0xff000000u | ref_yyuv_to_rgb(pic1 + (size_t)(y - p1y) * (size_t)p1_stride + (size_t)(lx & ~1) * 2u, lx & 1);
            }
            uint32_t argb = ref_ror32_8(ref_load_u32(osd + ((size_t)y * (size_t)w + (size_t)x) * 4u));
            uint32_t a = argb >> 24;
            uint32_t exp = bg;
            if (a == 255u) exp = argb;
            else if (a != 0u) {
                uint32_t inv = 255u - a;
                uint32_t r = ref_div255_rounded(((argb >> 16) & 0xffu) * a + ((bg >> 16) & 0xffu) * inv);
                uint32_t g = ref_div255_rounded(((argb >> 8) & 0xffu) * a + ((bg >> 8) & 0xffu) * inv);
                uint32_t b = ref_div255_rounded((argb & 0xffu) * a + (bg & 0xffu) * inv);
                exp = 0xff000000u | (r << 16) | (g << 8) | b;
            }
            if (got[(size_t)y * (size_t)w + (size_t)x] != exp) {
                fprintf(stderr, "FAIL test_phase8_mt_pillarbox (%d,%d) got=0x%08x exp=0x%08x\n",
                        x, y, got[(size_t)y * (size_t)w + (size_t)x], exp);
                free(osd); free(pic1); free(got);
                return 1;
            }
        }
    }
    /* 1b. EVF 8-thread scaled 1024x768 -> 1600x1200 linear-compose + L1-stretch + duplicate-srow memcpy parity */
    const int32_t evf_w = 1600, evf_h = 1200;
    int32_t* srows = (int32_t*)malloc((size_t)evf_h * sizeof(int32_t));
    int32_t* scols = (int32_t*)malloc((size_t)evf_w * sizeof(int32_t));
    uint32_t* evf_got = (uint32_t*)calloc((size_t)evf_w * (size_t)evf_h, sizeof(uint32_t));
    if (!srows || !scols || !evf_got) {
        free(srows); free(scols); free(evf_got); free(osd); free(pic1); free(got);
        return 1;
    }
    for (int32_t r = 0; r < evf_h; ++r) srows[r] = (r * h) / evf_h;
    for (int32_t c = 0; c < evf_w; ++c) scols[c] = (c * w) / evf_w;
    const int32_t evf_cfg[20] = {
        0, w * 4,
        0, 0, 0, 0, 0,
        p1x, p1y, p1w, p1h, p1_stride,
        255, 0, (int32_t)0xff123456u,
        w, h, evf_w, evf_h, 0 | FUJI_RENDER_CFG_FLAG_YYUV422
    };
    fuji_render_composite_planes_matrix(osd, NULL, pic1, srows, scols, NULL, evf_cfg, evf_got);
    for (int32_t r = 0; r < evf_h; ++r) {
        const int32_t sr = srows[r];
        for (int32_t c = 0; c < evf_w; ++c) {
            const uint32_t exp = got[(size_t)sr * (size_t)w + (size_t)scols[c]];
            const uint32_t actual = evf_got[(size_t)r * (size_t)evf_w + (size_t)c];
            if (actual != exp) {
                fprintf(stderr, "FAIL test_phase8_evf_scaled (%d,%d) got=0x%08x exp=0x%08x\n", c, r, actual, exp);
                free(srows); free(scols); free(evf_got); free(osd); free(pic1); free(got);
                return 1;
            }
        }
    }
    free(srows); free(scols); free(evf_got);
    free(osd); free(pic1); free(got);

    /* 2. Large diagonal / horizontal / vertical / point stroke parity vs exact scalar reference */
    const int32_t sw = 256, sh = 256;
    const size_t snbytes = (size_t)sw * (size_t)sh * 4u;
    uint8_t* sgot = (uint8_t*)calloc(snbytes, 1);
    uint8_t* sref = (uint8_t*)calloc(snbytes, 1);
    uint8_t* scov = (uint8_t*)calloc((size_t)sw * (size_t)sh, 1);
    if (!sgot || !sref || !scov) return 1;
    const int32_t nseg = 12;
    const double sx0[12] = { 10.2, 240.7, 15.0, 200.5, 128.0, 50.3, 180.1, 20.0, 220.0, 5.5, 100.0, 60.2 };
    const double sy0[12] = { 12.4, 20.3, 128.0, 10.0, 128.0, 240.0, 60.5, 220.0, 220.0, 100.5, 5.0, 190.8 };
    const double sx1[12] = { 235.8, 18.2, 230.0, 200.5, 128.0, 210.7, 40.9, 230.0, 20.0, 250.5, 100.0, 195.4 };
    const double sy1[12] = { 242.1, 235.6, 128.0, 245.0, 128.0, 30.2, 215.3, 220.0, 40.0, 101.2, 250.0, 65.1 };
    const double rx = 4.25, ry = 3.75;
    const uint32_t scolor = 0xb83399eeu;
    for (int src_over = 0; src_over <= 1; ++src_over) {
        memset(sgot, 0x22, snbytes);
        memset(sref, 0x22, snbytes);
        memset(scov, 0, (size_t)sw * (size_t)sh);
        fuji_render_stroke_path_rgba(sgot, sw, sx0, sy0, sx1, sy1, nseg, rx, ry, 8, 8, 248, 248, scolor, src_over);
        const double inv_rx = 1.0 / rx, inv_ry = 1.0 / ry;
        for (int32_t s = 0; s < nseg; ++s) {
            const double ax = sx0[s] * inv_rx, ay = sy0[s] * inv_ry;
            const double bx = sx1[s] * inv_rx, by = sy1[s] * inv_ry;
            const double dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
            for (int32_t r = 8; r < 248; ++r) {
                const double py = ((double)r + 0.5) * inv_ry;
                for (int32_t c = 8; c < 248; ++c) {
                    const double px = ((double)c + 0.5) * inv_rx;
                    double t = 0.0;
                    if (len2 > 1e-18) {
                        t = ((px - ax) * dx + (py - ay) * dy) / len2;
                        if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
                    }
                    double qx = ax + t * dx - px, qy = ay + t * dy - py;
                    if (qx * qx + qy * qy <= 1.0) scov[r * sw + c] = 1;
                }
            }
        }
        const uint32_t a = (scolor >> 24) & 0xffu, b = (scolor >> 16) & 0xffu, g = (scolor >> 8) & 0xffu, red = scolor & 0xffu;
        for (int32_t r = 8; r < 248; ++r) {
            for (int32_t c = 8; c < 248; ++c) {
                if (!scov[r * sw + c]) continue;
                uint8_t* d = sref + ((size_t)r * (size_t)sw + (size_t)c) * 4u;
                if (!src_over) {
                    d[0] = (uint8_t)a; d[1] = (uint8_t)b; d[2] = (uint8_t)g; d[3] = (uint8_t)red;
                } else {
                    uint32_t oa = d[0], covg = a * 255u + oa * (255u - a);
                    d[0] = (uint8_t)ref_div255_rounded(covg);
                    d[1] = (uint8_t)((b * a * 255u + d[1] * oa * (255u - a) + covg / 2u) / covg);
                    d[2] = (uint8_t)((g * a * 255u + d[2] * oa * (255u - a) + covg / 2u) / covg);
                    d[3] = (uint8_t)((red * a * 255u + d[3] * oa * (255u - a) + covg / 2u) / covg);
                }
            }
        }
        if (memcmp(sgot, sref, snbytes) != 0) {
            fprintf(stderr, "FAIL test_phase8_stroke_stress src_over=%d\n", src_over);
            free(sgot); free(sref); free(scov);
            return 1;
        }
    }
    free(sgot); free(sref); free(scov);
    return 0;
}

static int test_iter8_uyvy_evf_and_divfree_blend(void) {
    /* 1. UYVY422 1:1 (1024x384, >=360 rows -> 8-thread AVX-512 32px fastpath) + EVF upscale (1600x480) */
    const int32_t w = 1024, h = 384, evf_w = 1600, evf_h = 480;
    const int32_t p1x = 128, p1y = 16, p1w = 768, p1h = 352, p1_stride = p1w * 2;
    uint8_t* osd = (uint8_t*)calloc((size_t)w * (size_t)h * 4u, 1);
    uint8_t* pic1 = (uint8_t*)malloc((size_t)p1h * (size_t)p1_stride);
    uint32_t* got1 = (uint32_t*)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    uint32_t* got_evf = (uint32_t*)calloc((size_t)evf_w * (size_t)evf_h, sizeof(uint32_t));
    int32_t* srows = (int32_t*)malloc((size_t)evf_h * sizeof(int32_t));
    int32_t* scols = (int32_t*)malloc((size_t)evf_w * sizeof(int32_t));
    if (!osd || !pic1 || !got1 || !got_evf || !srows || !scols) return 1;
    for (int32_t r = 0; r < p1h; ++r) {
        for (int32_t c = 0; c < p1w; c += 2) {
            uint8_t* p = pic1 + (size_t)r * (size_t)p1_stride + (size_t)c * 2u;
            if (c == 0) { p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 0; }
            else if (c == 2) { p[0] = 0; p[1] = 0; p[2] = 0x80; p[3] = 0x80; }
            else if (c == 4) { p[0] = 0x80; p[1] = 0x80; p[2] = 0; p[3] = 0; }
            else if (c == 6) { p[0] = 0x80; p[1] = 0; p[2] = 0x80; p[3] = 0; }
            else {
                p[0] = (uint8_t)((c * 3 + r * 5) & 0xff);
                p[1] = (uint8_t)((r * 7 + c) & 0xff);
                p[2] = (uint8_t)((255 - ((c + r * 3) & 0xff)) & 0xff);
                p[3] = (uint8_t)((c * 5 + r * 2 + 19) & 0xff);
            }
        }
    }
    /* Mix transparent, opaque, and translucent OSD pixels across 32px blocks */
    for (int32_t r = 10; r < 60; ++r) {
        for (int32_t c = 120; c < 300; ++c) {
            uint8_t* o = osd + ((size_t)r * (size_t)w + (size_t)c) * 4u;
            o[0] = (c < 180) ? 0xffu : 0x77u;
            o[1] = (uint8_t)(c & 0xff);
            o[2] = (uint8_t)(r & 0xff);
            o[3] = (uint8_t)((c + r) & 0xff);
        }
    }
    const int32_t cfg1[20] = {
        0, w * 4, 0, 0, 0, 0, 0,
        p1x, p1y, p1w, p1h, p1_stride,
        255, 0, (int32_t)0xff102030u,
        w, h, w, h, 0
    };
    fuji_render_composite_planes_matrix(osd, NULL, pic1, NULL, NULL, NULL, cfg1, got1);
    for (int32_t r = 0; r < h; ++r) {
        for (int32_t c = 0; c < w; ++c) {
            uint32_t bg = 0xff102030u;
            if (r >= p1y && r < p1y + p1h && c >= p1x && c < p1x + p1w) {
                int lx = c - p1x;
                bg = 0xff000000u | ref_uyvy_to_rgb(pic1 + (size_t)(r - p1y) * (size_t)p1_stride + (size_t)(lx & ~1) * 2u, lx & 1);
            }
            uint32_t argb = ref_ror32_8(ref_load_u32(osd + ((size_t)r * (size_t)w + (size_t)c) * 4u));
            uint32_t a = argb >> 24, exp = bg;
            if (a == 255u) exp = argb;
            else if (a != 0u) {
                uint32_t inv = 255u - a;
                uint32_t rr = ref_div255_rounded(((argb >> 16) & 0xffu) * a + ((bg >> 16) & 0xffu) * inv);
                uint32_t gg = ref_div255_rounded(((argb >> 8) & 0xffu) * a + ((bg >> 8) & 0xffu) * inv);
                uint32_t bb = ref_div255_rounded((argb & 0xffu) * a + (bg & 0xffu) * inv);
                exp = 0xff000000u | (rr << 16) | (gg << 8) | bb;
            }
            if (got1[(size_t)r * (size_t)w + (size_t)c] != exp) {
                fprintf(stderr, "FAIL iter8 uyvy 1:1 (%d,%d) got=0x%08x exp=0x%08x\n", c, r, got1[(size_t)r * (size_t)w + (size_t)c], exp);
                free(osd); free(pic1); free(got1); free(got_evf); free(srows); free(scols);
                return 1;
            }
        }
    }
    for (int32_t r = 0; r < evf_h; ++r) srows[r] = (r * h) / evf_h;
    for (int32_t c = 0; c < evf_w; ++c) scols[c] = (c * w) / evf_w;
    const int32_t cfg_evf[20] = {
        0, w * 4, 0, 0, 0, 0, 0,
        p1x, p1y, p1w, p1h, p1_stride,
        255, 0, (int32_t)0xff102030u,
        w, h, evf_w, evf_h, 0
    };
    fuji_render_composite_planes_matrix(osd, NULL, pic1, srows, scols, NULL, cfg_evf, got_evf);
    for (int32_t r = 0; r < evf_h; ++r) {
        const int32_t sr = srows[r];
        for (int32_t c = 0; c < evf_w; ++c) {
            uint32_t exp = got1[(size_t)sr * (size_t)w + (size_t)scols[c]];
            uint32_t act = got_evf[(size_t)r * (size_t)evf_w + (size_t)c];
            if (act != exp) {
                fprintf(stderr, "FAIL iter8 uyvy evf (%d,%d) got=0x%08x exp=0x%08x\n", c, r, act, exp);
                free(osd); free(pic1); free(got1); free(got_evf); free(srows); free(scols);
                return 1;
            }
        }
    }
    free(osd); free(pic1); free(got1); free(got_evf); free(srows); free(scols);

    /* 2. Exhaustive 0..255 old_alpha parity check for division-free polygon & stroke src_over blend */
    const int32_t bw = 256, bh = 16;
    uint8_t* pgot = (uint8_t*)malloc((size_t)bw * (size_t)bh * 4u);
    uint8_t* pref = (uint8_t*)malloc((size_t)bw * (size_t)bh * 4u);
    if (!pgot || !pref) return 1;
    const uint32_t alphas[4] = { 1u, 64u, 128u, 254u };
    const double px0[4] = { 0.0, 256.0, 256.0, 0.0 };
    const double py0[4] = { 0.0, 0.0, 16.0, 16.0 };
    const double px1[4] = { 256.0, 256.0, 0.0, 0.0 };
    const double py1[4] = { 0.0, 16.0, 16.0, 0.0 };
    for (int ai = 0; ai < 4; ++ai) {
        const uint32_t a = alphas[ai], b = 213u, g = 97u, red = 41u;
        const uint32_t col = (a << 24) | (b << 16) | (g << 8) | red;
        for (int32_t r = 0; r < bh; ++r) {
            for (int32_t c = 0; c < bw; ++c) {
                uint8_t* d = pgot + ((size_t)r * (size_t)bw + (size_t)c) * 4u;
                d[0] = (uint8_t)c;
                d[1] = (uint8_t)((c * 7 + r * 13) & 0xff);
                d[2] = (uint8_t)((255 - c + r * 17) & 0xff);
                d[3] = (uint8_t)((c * 3 + r * 29) & 0xff);
            }
        }
        memcpy(pref, pgot, (size_t)bw * (size_t)bh * 4u);
        fuji_render_fill_polygon_rgba(pgot, bw, px0, py0, px1, py1, 4, 0, bh, 0, bw, col, 1);
        for (int32_t r = 0; r < bh; ++r) {
            for (int32_t c = 0; c < bw; ++c) {
                uint8_t* d = pref + ((size_t)r * (size_t)bw + (size_t)c) * 4u;
                uint32_t oa = d[0];
                if (oa == 0u) {
                    d[0] = (uint8_t)a; d[1] = (uint8_t)b; d[2] = (uint8_t)g; d[3] = (uint8_t)red;
                } else {
                    uint32_t inv = 255u - a, ow = oa * inv, cov = a * 255u + ow, hc = cov >> 1;
                    d[0] = (uint8_t)ref_div255_rounded(cov);
                    d[1] = (uint8_t)((b * a * 255u + d[1] * ow + hc) / cov);
                    d[2] = (uint8_t)((g * a * 255u + d[2] * ow + hc) / cov);
                    d[3] = (uint8_t)((red * a * 255u + d[3] * ow + hc) / cov);
                }
            }
        }
        if (memcmp(pgot, pref, (size_t)bw * (size_t)bh * 4u) != 0) {
            fprintf(stderr, "FAIL iter8 divfree fill_polygon alpha=%u\n", a);
            free(pgot); free(pref);
            return 1;
        }
    }
    free(pgot); free(pref);
    return 0;
}

int main(void) {
    printf("[test_render_bridge] abi=%d simd=%d backend=%s\n",
           fuji_render_abi_version(), fuji_render_simd_level(), fuji_render_backend_name());
    if (fuji_render_abi_version() != FUJI_RENDER_ABI_VERSION) return 1;
    if (test_fill_u32() != 0) return 1;
    if (test_morton_tile() != 0) return 1;
    if (test_filtered_morton() != 0) return 1;
    if (test_composite_1to1() != 0) return 1;
    if (test_argb_to_pre() != 0) return 1;
    if (test_linear_gradient_v2() != 0) return 1;
    if (test_composite_planes_matrix_v2() != 0) return 1;
    if (test_composite_lcdc_to_argb_pre() != 0) return 1;
    if (test_composite_planes_yyuv422() != 0) return 1;
    if (test_movie_fastpath_and_nt_fill() != 0) return 1;
    if (test_isp_bayer_to_yuv_peaking_v2() != 0) return 1;
    if (test_isp_bayer_border_cfa_parity() != 0) return 1;
    if (test_stroke_path_rgba() != 0) return 1;
    if (test_phase8_mt_pillarbox_and_stroke_stress() != 0) return 1;
    if (test_iter8_uyvy_evf_and_divfree_blend() != 0) return 1;
    printf("[test_render_bridge] ALL PASS\n");
    return 0;
}
