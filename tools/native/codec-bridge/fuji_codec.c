/*
 * fuji_codec.c — High-speed native codec bridge for Fujifilm GFX100S emulator.
 *
 * License: MIT (100% permissive; optional dynamic libjpeg-turbo / libjpeg v80 via
 *          dlopen/LoadLibraryA is BSD-3-Clause / IJG / zlib — zero GPL/LGPL).
 *
 * Components:
 *   1. Multi-threaded C Fujifilm LSRAW Bayer 2x2 gradient-adaptive Golomb-Rice strip
 *      encoder & decoder (bit-for-bit identical to LsrawCodecEngine.kt, 0-byte diff).
 *      Uses POSIX pthreads on Linux and native Win32 _beginthreadex on Win64
 *      (zero external DLL dependencies beyond KERNEL32.dll + msvcrt.dll).
 *   2. Dynamic zero-dependency native JPEG YUV422 / BGR24 codec using host
 *      libjpeg-turbo (libjpeg.so.8 v80, libjpeg.so.62 v62 streaming raw YUV422 FDCT
 *      & direct JCS_YCbCr IDCT 1/2/4/8 downscaling, or libturbojpeg.so.0 / turbojpeg.dll).
 */

#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#endif

#include "fuji_codec.h"

#include <limits.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  #include <process.h>
#else
  #include <dlfcn.h>
  #include <pthread.h>
  #include <unistd.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
  #include <immintrin.h>
#endif

/* ============================================================================
 * 1. Platform CPU / SIMD / Threading Helpers
 * ============================================================================ */

static int32_t detect_cpu_cores(void) {
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int32_t n = (int32_t)si.dwNumberOfProcessors;
    return n > 0 ? n : 1;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int32_t)n : 1;
#endif
}

static int32_t detect_simd_caps(void) {
    int32_t caps = 0;
#if defined(__SSE2__) || defined(_M_X64)
    caps |= FUJI_CODEC_CAP_SIMD_SSE2;
#endif
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2")) {
        caps |= FUJI_CODEC_CAP_SIMD_AVX2;
    }
#endif
    return caps;
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint16_t read_u16_be(const uint8_t* p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t read_u32_be(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void write_u16_be(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFu);
}

static inline void write_u32_be(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

/* ============================================================================
 * 2. Dynamic libjpeg.so.8 (v80), libjpeg.so.62 (v62) & libturbojpeg Loader
 * ============================================================================ */

/* Standard libjpeg v80 (JPEG_LIB_VERSION == 80) and v62 (JPEG_LIB_VERSION == 62) ABI declarations */
#define FJ_JPEG_LIB_VERSION    80
#define FJ_JPEG_LIB_VERSION_62 62
#define FJ_DCTSIZE          8
#define FJ_DCTSIZE2         64
#define FJ_NUM_QUANT_TBLS   4
#define FJ_NUM_HUFF_TBLS    4
#define FJ_NUM_ARITH_TBLS   16
#define FJ_MAX_COMPS_SCAN   4
#define FJ_JMSG_STR_MAX     80

typedef unsigned char fj_JSAMPLE;
typedef unsigned int  fj_JDIMENSION;
typedef int           fj_boolean;
typedef fj_JSAMPLE*   fj_JSAMPROW;
typedef fj_JSAMPROW*  fj_JSAMPARRAY;
typedef fj_JSAMPARRAY* fj_JSAMPIMAGE;

typedef enum {
    FJ_JCS_UNKNOWN = 0,
    FJ_JCS_GRAYSCALE = 1,
    FJ_JCS_RGB = 2,
    FJ_JCS_YCbCr = 3,
    FJ_JCS_CMYK = 4,
    FJ_JCS_YCCK = 5,
    FJ_JCS_EXT_RGB = 6,
    FJ_JCS_EXT_RGBX = 7,
    FJ_JCS_EXT_BGR = 8
} fj_J_COLOR_SPACE;

typedef enum { FJ_JDCT_ISLOW = 0, FJ_JDCT_IFAST = 1, FJ_JDCT_FLOAT = 2 } fj_J_DCT_METHOD;
typedef enum { FJ_JDITHER_NONE = 0, FJ_JDITHER_ORDERED = 1, FJ_JDITHER_FS = 2 } fj_J_DITHER_MODE;

struct fj_jpeg_common_struct {
    struct fj_jpeg_error_mgr* err;
    void* mem;
    void* progress;
    void* client_data;
    fj_boolean is_decompressor;
    int global_state;
};

typedef struct fj_jpeg_common_struct* fj_j_common_ptr;
struct fj_jpeg_compress_struct;
typedef struct fj_jpeg_compress_struct* fj_j_compress_ptr;
struct fj_jpeg_decompress_struct;
typedef struct fj_jpeg_decompress_struct* fj_j_decompress_ptr;

struct fj_jpeg_error_mgr {
    void (*error_exit)(fj_j_common_ptr cinfo);
    void (*emit_message)(fj_j_common_ptr cinfo, int msg_level);
    void (*output_message)(fj_j_common_ptr cinfo);
    void (*format_message)(fj_j_common_ptr cinfo, char* buffer);
    void (*reset_error_mgr)(fj_j_common_ptr cinfo);
    int msg_code;
    union {
        int i[8];
        char s[FJ_JMSG_STR_MAX];
    } msg_parm;
    int trace_level;
    long num_warnings;
    const char* const* jpeg_message_table;
    int last_jpeg_message;
    const char* const* addon_message_table;
    int first_addon_message;
    int last_addon_message;
};

typedef struct {
    uint16_t quantval[FJ_DCTSIZE2];
    fj_boolean sent_table;
} fj_JQUANT_TBL;

typedef struct {
    uint8_t bits[17];
    uint8_t huffval[256];
    fj_boolean sent_table;
} fj_JHUFF_TBL;

typedef struct {
    int component_id;
    int component_index;
    int h_samp_factor;
    int v_samp_factor;
    int quant_tbl_no;
    int dc_tbl_no;
    int ac_tbl_no;
    fj_JDIMENSION width_in_blocks;
    fj_JDIMENSION height_in_blocks;
    int DCT_h_scaled_size;
    int DCT_v_scaled_size;
    fj_JDIMENSION downsampled_width;
    fj_JDIMENSION downsampled_height;
    fj_boolean component_needed;
    int MCU_width;
    int MCU_height;
    int MCU_blocks;
    int MCU_sample_width;
    int last_col_width;
    int last_row_height;
    fj_JQUANT_TBL* quant_table;
    void* dct_table;
} fj_jpeg_component_info;

typedef struct {
    int comps_in_scan;
    int component_index[FJ_MAX_COMPS_SCAN];
    int Ss, Se;
    int Ah, Al;
} fj_jpeg_scan_info;

struct fj_jpeg_compress_struct {
    struct fj_jpeg_error_mgr* err;
    void* mem;
    void* progress;
    void* client_data;
    fj_boolean is_decompressor;
    int global_state;

    void* dest;
    fj_JDIMENSION image_width;
    fj_JDIMENSION image_height;
    int input_components;
    fj_J_COLOR_SPACE in_color_space;
    double input_gamma;

    unsigned int scale_num, scale_denom;
    fj_JDIMENSION jpeg_width;
    fj_JDIMENSION jpeg_height;

    int data_precision;
    int num_components;
    fj_J_COLOR_SPACE jpeg_color_space;
    fj_jpeg_component_info* comp_info;
    fj_JQUANT_TBL* quant_tbl_ptrs[FJ_NUM_QUANT_TBLS];
    int q_scale_factor[FJ_NUM_QUANT_TBLS];
    fj_JHUFF_TBL* dc_huff_tbl_ptrs[FJ_NUM_HUFF_TBLS];
    fj_JHUFF_TBL* ac_huff_tbl_ptrs[FJ_NUM_HUFF_TBLS];
    uint8_t arith_dc_L[FJ_NUM_ARITH_TBLS];
    uint8_t arith_dc_U[FJ_NUM_ARITH_TBLS];
    uint8_t arith_ac_K[FJ_NUM_ARITH_TBLS];
    int num_scans;
    const fj_jpeg_scan_info* scan_info;
    fj_boolean raw_data_in;
    fj_boolean arith_code;
    fj_boolean optimize_coding;
    fj_boolean CCIR601_sampling;
    fj_boolean do_fancy_downsampling;
    int smoothing_factor;
    fj_J_DCT_METHOD dct_method;
    unsigned int restart_interval;
    int restart_in_rows;
    fj_boolean write_JFIF_header;
    uint8_t JFIF_major_version;
    uint8_t JFIF_minor_version;
    uint8_t density_unit;
    uint16_t X_density;
    uint16_t Y_density;
    fj_boolean write_Adobe_marker;
    fj_JDIMENSION next_scanline;
    fj_boolean progressive_mode;
    int max_h_samp_factor;
    int max_v_samp_factor;
    int min_DCT_h_scaled_size;
    int min_DCT_v_scaled_size;
    fj_JDIMENSION total_iMCU_rows;
    int comps_in_scan;
    fj_jpeg_component_info* cur_comp_info[FJ_MAX_COMPS_SCAN];
    fj_JDIMENSION MCUs_per_row;
    fj_JDIMENSION MCU_rows_in_scan;
    int blocks_in_MCU;
    int MCU_membership[10];
    int Ss, Se, Ah, Al;
    int block_size;
    const int* natural_order;
    int lim_Se;
    void* master;
    void* main;
    void* prep;
    void* coef;
    void* marker;
    void* cconvert;
    void* downsample;
    void* fdct;
    void* entropy;
    fj_jpeg_scan_info* script_space;
    int script_space_size;
};

struct fj_jpeg_decompress_struct {
    struct fj_jpeg_error_mgr* err;
    void* mem;
    void* progress;
    void* client_data;
    fj_boolean is_decompressor;
    int global_state;

    void* src;
    fj_JDIMENSION image_width;
    fj_JDIMENSION image_height;
    int num_components;
    fj_J_COLOR_SPACE jpeg_color_space;
    fj_J_COLOR_SPACE out_color_space;
    unsigned int scale_num, scale_denom;
    double output_gamma;
    fj_boolean buffered_image;
    fj_boolean raw_data_out;
    fj_J_DCT_METHOD dct_method;
    fj_boolean do_fancy_upsampling;
    fj_boolean do_block_smoothing;
    fj_boolean quantize_colors;
    fj_J_DITHER_MODE dither_mode;
    fj_boolean two_pass_quantize;
    int desired_number_of_colors;
    fj_boolean enable_1pass_quant;
    fj_boolean enable_external_quant;
    fj_boolean enable_2pass_quant;
    fj_JDIMENSION output_width;
    fj_JDIMENSION output_height;
    int out_color_components;
    int output_components;
    int rec_outbuf_height;
    int actual_number_of_colors;
    fj_JSAMPARRAY colormap;
    fj_JDIMENSION output_scanline;
    int input_scan_number;
    fj_JDIMENSION input_iMCU_row;
    int output_scan_number;
    fj_JDIMENSION output_iMCU_row;
    int (*coef_bits)[FJ_DCTSIZE2];
    fj_JQUANT_TBL* quant_tbl_ptrs[FJ_NUM_QUANT_TBLS];
    fj_JHUFF_TBL* dc_huff_tbl_ptrs[FJ_NUM_HUFF_TBLS];
    fj_JHUFF_TBL* ac_huff_tbl_ptrs[FJ_NUM_HUFF_TBLS];
    int data_precision;
    fj_jpeg_component_info* comp_info;
    fj_boolean is_baseline;
    fj_boolean progressive_mode;
    fj_boolean arith_code;
    uint8_t arith_dc_L[FJ_NUM_ARITH_TBLS];
    uint8_t arith_dc_U[FJ_NUM_ARITH_TBLS];
    uint8_t arith_ac_K[FJ_NUM_ARITH_TBLS];
    unsigned int restart_interval;
    fj_boolean saw_JFIF_marker;
    uint8_t JFIF_major_version;
    uint8_t JFIF_minor_version;
    uint8_t density_unit;
    uint16_t X_density;
    uint16_t Y_density;
    fj_boolean saw_Adobe_marker;
    uint8_t Adobe_transform;
    fj_boolean CCIR601_sampling;
    void* marker_list;
    int max_h_samp_factor;
    int max_v_samp_factor;
    int min_DCT_h_scaled_size;
    int min_DCT_v_scaled_size;
    fj_JDIMENSION total_iMCU_rows;
    fj_JSAMPLE* sample_range_limit;
    int comps_in_scan;
    fj_jpeg_component_info* cur_comp_info[FJ_MAX_COMPS_SCAN];
    fj_JDIMENSION MCUs_per_row;
    fj_JDIMENSION MCU_rows_in_scan;
    int blocks_in_MCU;
    int MCU_membership[10];
    int Ss, Se, Ah, Al;
    int block_size;
    const int* natural_order;
    int lim_Se;
    int unread_marker;
    void* master;
    void* main;
    void* coef;
    void* post;
    void* inputctl;
    void* marker;
    void* entropy;
    void* idct;
    void* upsample;
    void* cconvert;
    void* cquantize;
};

/* Standard libjpeg v62 (JPEG_LIB_VERSION == 62, IJG 6b / Fedora/RHEL/Arch/openSUSE libjpeg.so.62) */
typedef struct {
    int component_id;
    int component_index;
    int h_samp_factor;
    int v_samp_factor;
    int quant_tbl_no;
    int dc_tbl_no;
    int ac_tbl_no;
    fj_JDIMENSION width_in_blocks;
    fj_JDIMENSION height_in_blocks;
    int DCT_scaled_size;
    fj_JDIMENSION downsampled_width;
    fj_JDIMENSION downsampled_height;
    fj_boolean component_needed;
    int MCU_width;
    int MCU_height;
    int MCU_blocks;
    int MCU_sample_width;
    int last_col_width;
    int last_row_height;
    fj_JQUANT_TBL* quant_table;
    void* dct_table;
} fj62_jpeg_component_info;

struct fj62_jpeg_compress_struct {
    struct fj_jpeg_error_mgr* err;
    void* mem;
    void* progress;
    void* client_data;
    fj_boolean is_decompressor;
    int global_state;

    void* dest;
    fj_JDIMENSION image_width;
    fj_JDIMENSION image_height;
    int input_components;
    fj_J_COLOR_SPACE in_color_space;
    double input_gamma;

    int data_precision;
    int num_components;
    fj_J_COLOR_SPACE jpeg_color_space;
    fj62_jpeg_component_info* comp_info;
    fj_JQUANT_TBL* quant_tbl_ptrs[FJ_NUM_QUANT_TBLS];
    fj_JHUFF_TBL* dc_huff_tbl_ptrs[FJ_NUM_HUFF_TBLS];
    fj_JHUFF_TBL* ac_huff_tbl_ptrs[FJ_NUM_HUFF_TBLS];
    uint8_t arith_dc_L[FJ_NUM_ARITH_TBLS];
    uint8_t arith_dc_U[FJ_NUM_ARITH_TBLS];
    uint8_t arith_ac_K[FJ_NUM_ARITH_TBLS];
    int num_scans;
    const fj_jpeg_scan_info* scan_info;
    fj_boolean raw_data_in;
    fj_boolean arith_code;
    fj_boolean optimize_coding;
    fj_boolean CCIR601_sampling;
    int smoothing_factor;
    fj_J_DCT_METHOD dct_method;
    unsigned int restart_interval;
    int restart_in_rows;
    fj_boolean write_JFIF_header;
    uint8_t JFIF_major_version;
    uint8_t JFIF_minor_version;
    uint8_t density_unit;
    uint16_t X_density;
    uint16_t Y_density;
    fj_boolean write_Adobe_marker;
    fj_JDIMENSION next_scanline;
    fj_boolean progressive_mode;
    int max_h_samp_factor;
    int max_v_samp_factor;
    fj_JDIMENSION total_iMCU_rows;
    int comps_in_scan;
    fj62_jpeg_component_info* cur_comp_info[FJ_MAX_COMPS_SCAN];
    fj_JDIMENSION MCUs_per_row;
    fj_JDIMENSION MCU_rows_in_scan;
    int blocks_in_MCU;
    int MCU_membership[10];
    int Ss, Se, Ah, Al;
    void* master;
    void* main;
    void* prep;
    void* coef;
    void* marker;
    void* cconvert;
    void* downsample;
    void* fdct;
    void* entropy;
    fj_jpeg_scan_info* script_space;
    int script_space_size;
};

struct fj62_jpeg_decompress_struct {
    struct fj_jpeg_error_mgr* err;
    void* mem;
    void* progress;
    void* client_data;
    fj_boolean is_decompressor;
    int global_state;

    void* src;
    fj_JDIMENSION image_width;
    fj_JDIMENSION image_height;
    int num_components;
    fj_J_COLOR_SPACE jpeg_color_space;
    fj_J_COLOR_SPACE out_color_space;
    unsigned int scale_num, scale_denom;
    double output_gamma;
    fj_boolean buffered_image;
    fj_boolean raw_data_out;
    fj_J_DCT_METHOD dct_method;
    fj_boolean do_fancy_upsampling;
    fj_boolean do_block_smoothing;
    fj_boolean quantize_colors;
    fj_J_DITHER_MODE dither_mode;
    fj_boolean two_pass_quantize;
    int desired_number_of_colors;
    fj_boolean enable_1pass_quant;
    fj_boolean enable_external_quant;
    fj_boolean enable_2pass_quant;
    fj_JDIMENSION output_width;
    fj_JDIMENSION output_height;
    int out_color_components;
    int output_components;
    int rec_outbuf_height;
    int actual_number_of_colors;
    fj_JSAMPARRAY colormap;
    fj_JDIMENSION output_scanline;
    int input_scan_number;
    fj_JDIMENSION input_iMCU_row;
    int output_scan_number;
    fj_JDIMENSION output_iMCU_row;
    int (*coef_bits)[FJ_DCTSIZE2];
    fj_JQUANT_TBL* quant_tbl_ptrs[FJ_NUM_QUANT_TBLS];
    fj_JHUFF_TBL* dc_huff_tbl_ptrs[FJ_NUM_HUFF_TBLS];
    fj_JHUFF_TBL* ac_huff_tbl_ptrs[FJ_NUM_HUFF_TBLS];
    int data_precision;
    fj62_jpeg_component_info* comp_info;
    fj_boolean progressive_mode;
    fj_boolean arith_code;
    uint8_t arith_dc_L[FJ_NUM_ARITH_TBLS];
    uint8_t arith_dc_U[FJ_NUM_ARITH_TBLS];
    uint8_t arith_ac_K[FJ_NUM_ARITH_TBLS];
    unsigned int restart_interval;
    fj_boolean saw_JFIF_marker;
    uint8_t JFIF_major_version;
    uint8_t JFIF_minor_version;
    uint8_t density_unit;
    uint16_t X_density;
    uint16_t Y_density;
    fj_boolean saw_Adobe_marker;
    uint8_t Adobe_transform;
    fj_boolean CCIR601_sampling;
    void* marker_list;
    int max_h_samp_factor;
    int max_v_samp_factor;
    int min_DCT_scaled_size;
    fj_JDIMENSION total_iMCU_rows;
    fj_JSAMPLE* sample_range_limit;
    int comps_in_scan;
    fj62_jpeg_component_info* cur_comp_info[FJ_MAX_COMPS_SCAN];
    fj_JDIMENSION MCUs_per_row;
    fj_JDIMENSION MCU_rows_in_scan;
    int blocks_in_MCU;
    int MCU_membership[10];
    int Ss, Se, Ah, Al;
    int unread_marker;
    void* master;
    void* main;
    void* coef;
    void* post;
    void* inputctl;
    void* marker;
    void* entropy;
    void* idct;
    void* upsample;
    void* cconvert;
    void* cquantize;
};

/* TurboJPEG C API types (opaque handle, ABI-stable across Linux & Windows) */
typedef void* tjhandle;
enum {
    FJ_TJSAMP_444 = 0,
    FJ_TJSAMP_422 = 1,
    FJ_TJSAMP_420 = 2,
    FJ_TJSAMP_GRAY = 3
};
enum {
    FJ_TJPF_RGB = 0,
    FJ_TJPF_BGR = 1,
    FJ_TJPF_GRAY = 6
};

typedef struct {
    int has_libjpeg8;
    int has_libjpeg62;
    int has_turbojpeg;
    int has_avx2_bmi2;
    int has_avx512_bw_vl;
    int32_t simd_caps;
    int32_t cpu_cores;
    char backend_name[128];

    /* libjpeg v80 / v62 function pointers (struct pointer passed as void* for clean ABI dispatch) */
    struct fj_jpeg_error_mgr* (*std_error)(struct fj_jpeg_error_mgr*);
    void (*create_compress)(void*, int, size_t);
    void (*destroy_compress)(void*);
    void (*mem_dest)(void*, unsigned char**, unsigned long*);
    void (*set_defaults)(void*);
    void (*set_quality)(void*, int, fj_boolean);
    void (*start_compress)(void*, fj_boolean);
    fj_JDIMENSION (*write_raw_data)(void*, fj_JSAMPIMAGE, fj_JDIMENSION);
    fj_JDIMENSION (*write_scanlines)(void*, fj_JSAMPARRAY, fj_JDIMENSION);
    void (*finish_compress)(void*);

    void (*create_decompress)(void*, int, size_t);
    void (*destroy_decompress)(void*);
    void (*mem_src)(void*, const unsigned char*, unsigned long);
    int  (*read_header)(void*, fj_boolean);
    fj_boolean (*start_decompress)(void*);
    fj_JDIMENSION (*read_scanlines)(void*, fj_JSAMPARRAY, fj_JDIMENSION);
    fj_JDIMENSION (*read_raw_data)(void*, fj_JSAMPIMAGE, fj_JDIMENSION);
    fj_boolean (*finish_decompress)(void*);

    /* TurboJPEG function pointers (optional, preferred on Windows when turbojpeg.dll present) */
    tjhandle (*tj_init_compress)(void);
    tjhandle (*tj_init_decompress)(void);
    int (*tj_destroy)(tjhandle);
    void (*tj_free)(unsigned char*);
    int (*tj_compress2)(tjhandle, const unsigned char*, int, int, int, int,
                        unsigned char**, unsigned long*, int, int, int);
    int (*tj_compress_from_yuv_planes)(tjhandle, const unsigned char**, int, const int*, int, int,
                                       unsigned char**, unsigned long*, int, int);
    int (*tj_decompress_header3)(tjhandle, const unsigned char*, unsigned long,
                                 int*, int*, int*, int*);
    int (*tj_decompress2)(tjhandle, const unsigned char*, unsigned long,
                          unsigned char*, int, int, int, int, int);
    int (*tj_decompress_to_yuv_planes)(tjhandle, const unsigned char*, unsigned long,
                                       unsigned char**, int, int*, int, int);
} fuji_codec_runtime_t;

static fuji_codec_runtime_t g_rt;

struct fj_err_ctx {
    struct fj_jpeg_error_mgr pub;
    jmp_buf env;
};

static void fj_jpeg_error_exit(fj_j_common_ptr cinfo) {
    struct fj_err_ctx* ctx = (struct fj_err_ctx*)cinfo->err;
    longjmp(ctx->env, 1);
}

static void fj_jpeg_emit_message(fj_j_common_ptr cinfo, int msg_level) {
    (void)cinfo;
    (void)msg_level;
}

static void* load_sym(void* lib, const char* name) {
#if defined(_WIN32)
    return (void*)(uintptr_t)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

static void* open_dyn_lib(const char* name) {
#if defined(_WIN32)
    return (void*)LoadLibraryA(name);
#else
    return dlopen(name, RTLD_LAZY | RTLD_LOCAL);
#endif
}

static void close_dyn_lib(void* lib) {
    if (!lib) return;
#if defined(_WIN32)
    FreeLibrary((HMODULE)lib);
#else
    dlclose(lib);
#endif
}

static void clear_libjpeg_syms(void) {
    g_rt.std_error = NULL;
    g_rt.create_compress = NULL;
    g_rt.destroy_compress = NULL;
    g_rt.mem_dest = NULL;
    g_rt.set_defaults = NULL;
    g_rt.set_quality = NULL;
    g_rt.start_compress = NULL;
    g_rt.write_raw_data = NULL;
    g_rt.write_scanlines = NULL;
    g_rt.finish_compress = NULL;
    g_rt.create_decompress = NULL;
    g_rt.destroy_decompress = NULL;
    g_rt.mem_src = NULL;
    g_rt.read_header = NULL;
    g_rt.start_decompress = NULL;
    g_rt.read_scanlines = NULL;
    g_rt.read_raw_data = NULL;
    g_rt.finish_decompress = NULL;
}

static int try_load_libjpeg_abi(const char* libname, int want_version) {
    if (!libname || !libname[0]) return 0;
    void* h = open_dyn_lib(libname);
    if (!h) return 0;

    g_rt.std_error          = (struct fj_jpeg_error_mgr* (*)(struct fj_jpeg_error_mgr*))load_sym(h, "jpeg_std_error");
    g_rt.create_compress    = (void (*)(void*, int, size_t))load_sym(h, "jpeg_CreateCompress");
    g_rt.destroy_compress   = (void (*)(void*))load_sym(h, "jpeg_destroy_compress");
    g_rt.mem_dest           = (void (*)(void*, unsigned char**, unsigned long*))load_sym(h, "jpeg_mem_dest");
    g_rt.set_defaults       = (void (*)(void*))load_sym(h, "jpeg_set_defaults");
    g_rt.set_quality        = (void (*)(void*, int, fj_boolean))load_sym(h, "jpeg_set_quality");
    g_rt.start_compress     = (void (*)(void*, fj_boolean))load_sym(h, "jpeg_start_compress");
    g_rt.write_raw_data     = (fj_JDIMENSION (*)(void*, fj_JSAMPIMAGE, fj_JDIMENSION))load_sym(h, "jpeg_write_raw_data");
    g_rt.write_scanlines    = (fj_JDIMENSION (*)(void*, fj_JSAMPARRAY, fj_JDIMENSION))load_sym(h, "jpeg_write_scanlines");
    g_rt.finish_compress    = (void (*)(void*))load_sym(h, "jpeg_finish_compress");

    g_rt.create_decompress  = (void (*)(void*, int, size_t))load_sym(h, "jpeg_CreateDecompress");
    g_rt.destroy_decompress = (void (*)(void*))load_sym(h, "jpeg_destroy_decompress");
    g_rt.mem_src            = (void (*)(void*, const unsigned char*, unsigned long))load_sym(h, "jpeg_mem_src");
    g_rt.read_header        = (int (*)(void*, fj_boolean))load_sym(h, "jpeg_read_header");
    g_rt.start_decompress   = (fj_boolean (*)(void*))load_sym(h, "jpeg_start_decompress");
    g_rt.read_scanlines     = (fj_JDIMENSION (*)(void*, fj_JSAMPARRAY, fj_JDIMENSION))load_sym(h, "jpeg_read_scanlines");
    g_rt.read_raw_data      = (fj_JDIMENSION (*)(void*, fj_JSAMPIMAGE, fj_JDIMENSION))load_sym(h, "jpeg_read_raw_data");
    g_rt.finish_decompress  = (fj_boolean (*)(void*))load_sym(h, "jpeg_finish_decompress");

    if (!g_rt.std_error || !g_rt.create_compress || !g_rt.destroy_compress || !g_rt.mem_dest ||
        !g_rt.set_defaults || !g_rt.set_quality || !g_rt.start_compress || !g_rt.write_raw_data ||
        !g_rt.write_scanlines || !g_rt.finish_compress || !g_rt.create_decompress ||
        !g_rt.destroy_decompress || !g_rt.mem_src || !g_rt.read_header || !g_rt.start_decompress ||
        !g_rt.read_scanlines || !g_rt.finish_decompress) {
        clear_libjpeg_syms();
        close_dyn_lib(h);
        return 0;
    }

    /* Validate ABI version & struct sizes live using setjmp error recovery */
    struct fj_err_ctx jerr;
    if (want_version == FJ_JPEG_LIB_VERSION) {
        struct fj_jpeg_compress_struct cinfo;
        struct fj_jpeg_decompress_struct dinfo;
        memset(&cinfo, 0, sizeof(cinfo));
        memset(&dinfo, 0, sizeof(dinfo));

        cinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;
        if (setjmp(jerr.env) != 0) {
            clear_libjpeg_syms();
            close_dyn_lib(h);
            return 0;
        }
        g_rt.create_compress(&cinfo, FJ_JPEG_LIB_VERSION, sizeof(cinfo));
        g_rt.destroy_compress(&cinfo);

        dinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;
        if (setjmp(jerr.env) != 0) {
            clear_libjpeg_syms();
            close_dyn_lib(h);
            return 0;
        }
        g_rt.create_decompress(&dinfo, FJ_JPEG_LIB_VERSION, sizeof(dinfo));
        g_rt.destroy_decompress(&dinfo);

        g_rt.has_libjpeg8 = 1;
        return 1;
    } else if (want_version == FJ_JPEG_LIB_VERSION_62) {
        struct fj62_jpeg_compress_struct cinfo;
        struct fj62_jpeg_decompress_struct dinfo;
        memset(&cinfo, 0, sizeof(cinfo));
        memset(&dinfo, 0, sizeof(dinfo));

        cinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;
        if (setjmp(jerr.env) != 0) {
            clear_libjpeg_syms();
            close_dyn_lib(h);
            return 0;
        }
        g_rt.create_compress(&cinfo, FJ_JPEG_LIB_VERSION_62, sizeof(cinfo));
        g_rt.destroy_compress(&cinfo);

        dinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;
        if (setjmp(jerr.env) != 0) {
            clear_libjpeg_syms();
            close_dyn_lib(h);
            return 0;
        }
        g_rt.create_decompress(&dinfo, FJ_JPEG_LIB_VERSION_62, sizeof(dinfo));
        g_rt.destroy_decompress(&dinfo);

        g_rt.has_libjpeg62 = 1;
        return 1;
    }

    clear_libjpeg_syms();
    close_dyn_lib(h);
    return 0;
}

static int try_load_libjpeg_any(const char* libname) {
    if (try_load_libjpeg_abi(libname, FJ_JPEG_LIB_VERSION)) return 1;
    if (try_load_libjpeg_abi(libname, FJ_JPEG_LIB_VERSION_62)) return 1;
    return 0;
}

static int try_load_turbojpeg(const char* libname) {
    if (!libname || !libname[0]) return 0;
    void* h = open_dyn_lib(libname);
    if (!h) return 0;

    g_rt.tj_init_compress   = (tjhandle (*)(void))load_sym(h, "tjInitCompress");
    g_rt.tj_init_decompress = (tjhandle (*)(void))load_sym(h, "tjInitDecompress");
    g_rt.tj_destroy         = (int (*)(tjhandle))load_sym(h, "tjDestroy");
    g_rt.tj_free            = (void (*)(unsigned char*))load_sym(h, "tjFree");
    g_rt.tj_compress2       = (int (*)(tjhandle, const unsigned char*, int, int, int, int,
                                       unsigned char**, unsigned long*, int, int, int))load_sym(h, "tjCompress2");
    g_rt.tj_compress_from_yuv_planes = (int (*)(tjhandle, const unsigned char**, int, const int*, int, int,
                                                unsigned char**, unsigned long*, int, int))load_sym(h, "tjCompressFromYUVPlanes");
    g_rt.tj_decompress_header3 = (int (*)(tjhandle, const unsigned char*, unsigned long,
                                          int*, int*, int*, int*))load_sym(h, "tjDecompressHeader3");
    g_rt.tj_decompress2     = (int (*)(tjhandle, const unsigned char*, unsigned long,
                                       unsigned char*, int, int, int, int, int))load_sym(h, "tjDecompress2");
    g_rt.tj_decompress_to_yuv_planes = (int (*)(tjhandle, const unsigned char*, unsigned long,
                                                unsigned char**, int, int*, int, int))load_sym(h, "tjDecompressToYUVPlanes");

    if (!g_rt.tj_init_compress || !g_rt.tj_init_decompress || !g_rt.tj_destroy || !g_rt.tj_free ||
        !g_rt.tj_compress2 || !g_rt.tj_compress_from_yuv_planes ||
        !g_rt.tj_decompress_header3 || !g_rt.tj_decompress2) {
        g_rt.tj_init_compress = NULL;
        g_rt.tj_init_decompress = NULL;
        g_rt.tj_destroy = NULL;
        g_rt.tj_free = NULL;
        g_rt.tj_compress2 = NULL;
        g_rt.tj_compress_from_yuv_planes = NULL;
        g_rt.tj_decompress_header3 = NULL;
        g_rt.tj_decompress2 = NULL;
        g_rt.tj_decompress_to_yuv_planes = NULL;
        close_dyn_lib(h);
        return 0;
    }
    g_rt.has_turbojpeg = 1;
    return 1;
}

static int get_module_dir(char* out, size_t cap) {
    if (!out || cap < 2) return 0;
    out[0] = '\0';
#if defined(_WIN32)
    HMODULE mod = NULL;
    if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCSTR)(uintptr_t)&fuji_codec_abi_version,
            &mod)) {
        return 0;
    }
    DWORD len = GetModuleFileNameA(mod, out, (DWORD)cap);
    if (len == 0 || len >= cap) return 0;
    char* slash = strrchr(out, '\\');
    char* fslash = strrchr(out, '/');
    if (fslash && (!slash || fslash > slash)) slash = fslash;
    if (!slash) return 0;
    *slash = '\0';
    return 1;
#else
    Dl_info info;
    if (!dladdr((const void*)(uintptr_t)&fuji_codec_abi_version, &info) || !info.dli_fname) {
        return 0;
    }
    size_t n = strlen(info.dli_fname);
    if (n == 0 || n >= cap) return 0;
    memcpy(out, info.dli_fname, n + 1);
    char* slash = strrchr(out, '/');
    if (!slash) return 0;
    if (slash == out) {
        out[1] = '\0';
    } else {
        *slash = '\0';
    }
    return 1;
#endif
}

static int join_path(char* dst, size_t cap, const char* dir, const char* name) {
    size_t dlen = strlen(dir);
    size_t nlen = strlen(name);
    if (dlen + 1 + nlen + 1 > cap) return 0;
    memcpy(dst, dir, dlen);
#if defined(_WIN32)
    dst[dlen] = '\\';
#else
    dst[dlen] = '/';
#endif
    memcpy(dst + dlen + 1, name, nlen + 1);
    return 1;
}

static void init_runtime_impl(void) {
    memset(&g_rt, 0, sizeof(g_rt));
    g_rt.cpu_cores = detect_cpu_cores();
    g_rt.simd_caps = detect_simd_caps();
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2")) {
        g_rt.has_avx2_bmi2 = 1;
    }
    if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
        __builtin_cpu_supports("avx512vl") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2")) {
        g_rt.has_avx512_bw_vl = 1;
    }
#endif

    const char* no_ext = getenv("FUJI_CODEC_NO_EXT_JPEG");
    if (!no_ext || no_ext[0] != '1') {
    /* 1. Explicit user/runtime override via FUJI_JPEG_LIBRARY */
    const char* env_jpeg = getenv("FUJI_JPEG_LIBRARY");
    if (env_jpeg && env_jpeg[0]) {
        if (!try_load_libjpeg_any(env_jpeg)) {
            try_load_turbojpeg(env_jpeg);
        }
    }

    /* 2. Optional bundled JPEG library in the same directory as libfuji_codec */
    char mod_dir[1024];
    char path_buf[1280];
    if (!g_rt.has_libjpeg8 && !g_rt.has_libjpeg62 && !g_rt.has_turbojpeg &&
        get_module_dir(mod_dir, sizeof(mod_dir))) {
#if defined(_WIN32)
        if (join_path(path_buf, sizeof(path_buf), mod_dir, "turbojpeg.dll")) {
            try_load_turbojpeg(path_buf);
        }
        if (!g_rt.has_turbojpeg && join_path(path_buf, sizeof(path_buf), mod_dir, "libjpeg-8.dll")) {
            try_load_libjpeg_abi(path_buf, FJ_JPEG_LIB_VERSION);
        }
        if (!g_rt.has_turbojpeg && !g_rt.has_libjpeg8 && join_path(path_buf, sizeof(path_buf), mod_dir, "libjpeg-62.dll")) {
            try_load_libjpeg_abi(path_buf, FJ_JPEG_LIB_VERSION_62);
        }
#else
        if (join_path(path_buf, sizeof(path_buf), mod_dir, "libjpeg.so.8")) {
            try_load_libjpeg_abi(path_buf, FJ_JPEG_LIB_VERSION);
        }
        if (!g_rt.has_libjpeg8 && join_path(path_buf, sizeof(path_buf), mod_dir, "libjpeg.so.62")) {
            try_load_libjpeg_abi(path_buf, FJ_JPEG_LIB_VERSION_62);
        }
        if (!g_rt.has_libjpeg8 && !g_rt.has_libjpeg62 && join_path(path_buf, sizeof(path_buf), mod_dir, "libturbojpeg.so.0")) {
            try_load_turbojpeg(path_buf);
        }
#endif
    }

    /* 3. System dynamic library search across Ubuntu/Debian (v80), Fedora/RHEL/Arch/openSUSE (v62), and TurboJPEG */
#if defined(_WIN32)
    if (!g_rt.has_turbojpeg && !g_rt.has_libjpeg8 && !g_rt.has_libjpeg62) {
        try_load_turbojpeg("turbojpeg.dll");
    }
    if (!g_rt.has_turbojpeg && !g_rt.has_libjpeg8 && !g_rt.has_libjpeg62) {
        try_load_libjpeg_abi("libjpeg-8.dll", FJ_JPEG_LIB_VERSION);
    }
    if (!g_rt.has_turbojpeg && !g_rt.has_libjpeg8 && !g_rt.has_libjpeg62) {
        try_load_libjpeg_abi("libjpeg-62.dll", FJ_JPEG_LIB_VERSION_62);
    }
#else
    if (!g_rt.has_libjpeg8 && !g_rt.has_libjpeg62) {
        static const char* const kLibjpeg8Candidates[] = {
            "libjpeg.so.8",
            "/usr/lib/x86_64-linux-gnu/libjpeg.so.8",
            "/usr/lib64/libjpeg.so.8",
            "/usr/lib/libjpeg.so.8",
            "libjpeg.so",
            NULL
        };
        for (int i = 0; kLibjpeg8Candidates[i] != NULL; ++i) {
            if (try_load_libjpeg_abi(kLibjpeg8Candidates[i], FJ_JPEG_LIB_VERSION)) break;
        }
    }
    if (!g_rt.has_libjpeg8 && !g_rt.has_libjpeg62) {
        static const char* const kLibjpeg62Candidates[] = {
            "libjpeg.so.62",
            "/usr/lib64/libjpeg.so.62",
            "/usr/lib/x86_64-linux-gnu/libjpeg.so.62",
            "/usr/lib/libjpeg.so.62",
            "libjpeg.so",
            NULL
        };
        for (int i = 0; kLibjpeg62Candidates[i] != NULL; ++i) {
            if (try_load_libjpeg_abi(kLibjpeg62Candidates[i], FJ_JPEG_LIB_VERSION_62)) break;
        }
    }
    if (!g_rt.has_turbojpeg) {
        static const char* const kTurboCandidates[] = {
            "libturbojpeg.so.0",
            "libturbojpeg.so",
            "/usr/lib64/libturbojpeg.so.0",
            "/usr/lib/x86_64-linux-gnu/libturbojpeg.so.0",
            "/usr/lib/libturbojpeg.so.0",
            NULL
        };
        for (int i = 0; kTurboCandidates[i] != NULL; ++i) {
            if (try_load_turbojpeg(kTurboCandidates[i])) break;
        }
    }
#endif
    } /* !FUJI_CODEC_NO_EXT_JPEG */

    const char* simd = (g_rt.simd_caps & FUJI_CODEC_CAP_SIMD_AVX2) ? "avx2" :
                       (g_rt.simd_caps & FUJI_CODEC_CAP_SIMD_SSE2) ? "sse2" : "scalar";
    const char* jtag = g_rt.has_libjpeg8  ? "libjpeg8-yuv422"  :
                       g_rt.has_libjpeg62 ? "libjpeg62-yuv422" :
                       g_rt.has_turbojpeg ? "turbojpeg"        : "builtin-jpeg";

    /* Format backend_name without stdio overhead */
    size_t pos = 0;
    const char* parts[5] = { "native-mt-", simd, "+", jtag, NULL };
    for (int i = 0; parts[i] != NULL; ++i) {
        size_t len = strlen(parts[i]);
        if (pos + len < sizeof(g_rt.backend_name) - 1) {
            memcpy(g_rt.backend_name + pos, parts[i], len);
            pos += len;
        }
    }
    g_rt.backend_name[pos] = '\0';
}

#if defined(_WIN32)
static INIT_ONCE g_init_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK win_init_once_cb(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    init_runtime_impl();
    return TRUE;
}
static void ensure_runtime_init(void) {
    InitOnceExecuteOnce(&g_init_once, win_init_once_cb, NULL, NULL);
}
#else
static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;
static void ensure_runtime_init(void) {
    pthread_once(&g_init_once, init_runtime_impl);
}
#endif

FUJI_CODEC_EXPORT int32_t fuji_codec_abi_version(void) {
    return FUJI_CODEC_ABI_VERSION;
}

FUJI_CODEC_EXPORT int32_t fuji_codec_capabilities(void) {
    ensure_runtime_init();
    int32_t caps = FUJI_CODEC_CAP_LSRAW_MT | FUJI_CODEC_CAP_JPEG_BUILTIN | g_rt.simd_caps;
    if (g_rt.has_turbojpeg) caps |= FUJI_CODEC_CAP_JPEG_TURBO;
    if (g_rt.has_libjpeg8)  caps |= FUJI_CODEC_CAP_JPEG_LIBJPEG8;
    if (g_rt.has_libjpeg62) caps |= FUJI_CODEC_CAP_JPEG_LIBJPEG62;
    return caps;
}

FUJI_CODEC_EXPORT int32_t fuji_codec_default_threads(void) {
    ensure_runtime_init();
    int32_t n = g_rt.cpu_cores;
    if (n < 1) n = 1;
    if (n > 16) n = 16;
    return n;
}

FUJI_CODEC_EXPORT const char* fuji_codec_backend_name(void) {
    ensure_runtime_init();
    return g_rt.backend_name;
}

FUJI_CODEC_EXPORT void fuji_codec_free(void* ptr) {
    if (ptr) free(ptr);
}

/* ============================================================================
 * 3. Multi-Threaded Fujifilm LSRAW Bayer Strip Codec (Bit-Exact!)
 * ============================================================================ */

#define LSRAW_BLOCK_LINES       6
#define LSRAW_ESCAPE_LIMIT      31
#define LSRAW_RAW_TYPE_BAYER    0
#define LSRAW_LEGACY_RAW_TYPE   16
#define LSRAW_MAX_THREADS       16

static inline int32_t lsraw_header_bytes(int32_t blocks_x) {
    int32_t m = blocks_x - 1;
    if (m < 0) m = 0;
    return (((m >> 2) + 2) << 4);
}

static inline int64_t lsraw_align_output_size(
    int64_t raw_size, int32_t blocks_x, int32_t blocks_y, int32_t lossy_compressed
) {
    int64_t hdr_bytes = (int64_t)lsraw_header_bytes(blocks_x);
    if (!lossy_compressed) {
        /* Real GFX100S lossless Bayer streams keep every strip (0..15) strictly 16-byte aligned
         * with zero extra tail padding stuffed into the last strip (verified byte-for-byte
         * against real GFX100S DSCF4081.RAF). */
        int64_t min_req = (raw_size > hdr_bytes + 16LL) ? raw_size : (hdr_bytes + 16LL);
        int64_t delta = min_req - hdr_bytes;
        int64_t aligned_delta = (delta + 15LL) & ~15LL;
        return hdr_bytes + aligned_delta;
    }
    int32_t by_m1 = (blocks_y - 1 > 0) ? (blocks_y - 1) : 0;
    int64_t base_offset = hdr_bytes + (int64_t)((by_m1 >> 4) + 1) * ((int64_t)blocks_x << 4);
    int64_t min_req = (raw_size > base_offset + 256LL) ? raw_size : (base_offset + 256LL);
    int64_t delta = min_req - base_offset;
    int64_t aligned_delta = (delta + 255LL) & ~255LL;
    return base_offset + aligned_delta;
}

static inline int32_t lsraw_median_predict(int32_t a, int32_t b, int32_t c) {
    int32_t mn = (a < b) ? a : b;
    int32_t mx = (a > b) ? a : b;
    if (c >= mx) return mn;
    if (c <= mn) return mx;
    return a + b - c;
}

static inline int32_t lsraw_bit_diff(int32_t a, int32_t n) {
    if (n >= a) return 0;
#if defined(__GNUC__) || defined(__clang__)
    int32_t k = __builtin_clz((unsigned int)n) - __builtin_clz((unsigned int)a);
    if ((n << k) < a) k++;
    return (k > 15) ? 15 : k;
#else
    int32_t k = 0;
    int32_t scaled = n;
    while (scaled < a && k < 15) {
        scaled <<= 1;
        k++;
    }
    return k;
#endif
}

typedef struct {
    uint8_t* data;
    size_t   len;
    size_t   cap;
    int      oom;
} lsraw_strip_buf_t;

static int lsraw_strip_buf_reserve(lsraw_strip_buf_t* sb, size_t extra) {
    if (sb->len + extra <= sb->cap) return 1;
    size_t next_cap = sb->cap ? sb->cap * 2 : 65536;
    while (next_cap < sb->len + extra) {
        if (next_cap > (size_t)INT32_MAX / 2) {
            sb->oom = 1;
            return 0;
        }
        next_cap *= 2;
    }
    uint8_t* p = (uint8_t*)realloc(sb->data, next_cap);
    if (!p) {
        sb->oom = 1;
        return 0;
    }
    sb->data = p;
    sb->cap = next_cap;
    return 1;
}

typedef struct {
    const uint8_t* src_raw_le16;
    int32_t src_stride_bytes;
    int32_t active_width;
    int32_t active_height;
    int32_t blocks_x;
    int32_t blocks_y;
    int32_t strip_pixels;
    int32_t raw_bits;
    int32_t lossy_compressed;
    lsraw_strip_buf_t* strips; /* array of length blocks_x */
    int32_t num_threads;
} lsraw_enc_job_t;

typedef struct {
    const lsraw_enc_job_t* job;
    int32_t thread_idx;
} lsraw_enc_worker_arg_t;

/* Fuji Bayer strips share adaptive residual statistics between the two CFA
 * colors of a physical row. Statistics are independent per strip, parity and
 * row modulo three. Prediction uses the two preceding lines of that color. */
typedef struct {
    int sum;
    int count;
} lsraw_context_t;

typedef struct {
    lsraw_strip_buf_t *output;
    const uint8_t *input;
    size_t input_size;
    size_t position;
    uint64_t bits;
    int available;
    int failed;
} lsraw_bits_t;

static inline void lsraw_put_bits(lsraw_bits_t *io, int count, uint32_t value) {
    io->bits = (io->bits << count) | value;
    io->available += count;
    while (io->available >= 8) {
        io->available -= 8;
        io->output->data[io->output->len++] = (uint8_t)(io->bits >> io->available);
    }
}

static inline uint32_t lsraw_get_bits(lsraw_bits_t *io, int count) {
    while (io->available < count) {
        if (io->position == io->input_size) {
            io->failed = 1;
            return 0;
        }
        io->bits = (io->bits << 8) | io->input[io->position++];
        io->available += 8;
    }
    io->available -= count;
    return (uint32_t)(io->bits >> io->available) & ((1u << count) - 1u);
}

static inline int lsraw_gradient_bin(int diff) {
    int magnitude = diff < 0 ? -diff : diff;
    int bin = (magnitude > 0) + (magnitude >= 18) + (magnitude >= 67) + (magnitude >= 276);
    return diff < 0 ? -bin : bin;
}

typedef struct {
    uint8_t* ptr;
    uint64_t bits;
    int      avail;
} lsraw_enc_bw_t;

static inline void lsraw_bw_flush32(lsraw_enc_bw_t* bw) {
    if (bw->avail >= 32) {
        bw->avail -= 32;
        uint32_t w = (uint32_t)(bw->bits >> bw->avail);
        w = ((w & 0x000000FFu) << 24) | ((w & 0x0000FF00u) << 8) |
            ((w & 0x00FF0000u) >> 8)  | ((w & 0xFF000000u) >> 24);
        memcpy(bw->ptr, &w, 4);
        bw->ptr += 4;
    }
}

static inline void lsraw_bw_put(lsraw_enc_bw_t* bw, int count, uint32_t value) {
    if (count == 0) return;
    if (bw->avail + count > 64) {
        lsraw_bw_flush32(bw);
        if (bw->avail + count > 64) {
            while (bw->avail >= 8) {
                bw->avail -= 8;
                *bw->ptr++ = (uint8_t)(bw->bits >> bw->avail);
            }
        }
    }
    bw->bits = (bw->bits << count) | (uint64_t)value;
    bw->avail += count;
    lsraw_bw_flush32(bw);
}

static inline void lsraw_bw_put_unary_and_rem(
    lsraw_enc_bw_t* bw, uint32_t quotient, int k, uint32_t code, int escape, int depth
) {
    if (__builtin_expect(quotient < (uint32_t)escape, 1)) {
        int total = (int)quotient + 1 + k;
        if (__builtin_expect(total <= 32, 1)) {
            uint32_t rem = k ? (code & ((1u << k) - 1u)) : 0u;
            uint32_t combined = (1u << k) | rem;
            bw->bits = (bw->bits << total) | (uint64_t)combined;
            bw->avail += total;
            lsraw_bw_flush32(bw);
        } else {
            int q1 = (int)quotient + 1;
            if (q1 > 32) {
                lsraw_bw_put(bw, q1 - 32, 0u);
                lsraw_bw_put(bw, 32, 1u);
            } else {
                lsraw_bw_put(bw, q1, 1u);
            }
            if (k) lsraw_bw_put(bw, k, code & ((1u << k) - 1u));
        }
    } else {
        int e1 = escape + 1;
        if (e1 > 32) {
            lsraw_bw_put(bw, e1 - 32, 0u);
            lsraw_bw_put(bw, 32, 1u);
        } else {
            lsraw_bw_put(bw, e1, 1u);
        }
        lsraw_bw_put(bw, depth, code - 1u);
    }
}

static inline void lsraw_enc_sample_even(
    lsraw_enc_bw_t* bw, int depth, int escape, int half_range, int mask, int x,
    uint16_t* current, const uint16_t* previous, const uint16_t* older,
    lsraw_context_t* contexts, int value
) {
    int center = previous[x], left = previous[x - 1], right = previous[x + 1], up = older[x];
    int dl = left - center; if (dl < 0) dl = -dl;
    int dr = right - center; if (dr < 0) dr = -dr;
    int du = up - center; if (du < 0) du = -du;
    int sides = (dl > du && dl > dr) ? (up + right) : ((dr > dl && dr > du) ? (up + left) : (left + right));
    int prediction = (2 * center + sides) >> 2;
    int gradient = 9 * lsraw_gradient_bin(center - up) + lsraw_gradient_bin(left - center);
    int gabs = gradient < 0 ? -gradient : gradient;
    lsraw_context_t* ctx = &contexts[gabs];
    int k = lsraw_bit_diff(ctx->sum, ctx->count);
    int directed = gradient < 0 ? (prediction - value) : (value - prediction);
    int residual = ((directed + half_range) & mask) - half_range;
    uint32_t code = residual < 0 ? (uint32_t)(-2 * residual - 1) : (uint32_t)(2 * residual);
    lsraw_bw_put_unary_and_rem(bw, code >> k, k, code, escape, depth);
    int rabs = residual < 0 ? -residual : residual;
    ctx->sum += rabs;
    if (ctx->count == 64) { ctx->sum >>= 1; ctx->count = 32; }
    ++ctx->count;
    current[x] = (uint16_t)value;
}

static inline void lsraw_enc_sample_odd(
    lsraw_enc_bw_t* bw, int depth, int escape, int half_range, int mask, int x,
    uint16_t* current, const uint16_t* previous,
    lsraw_context_t* contexts, int value
) {
    int center = previous[x], left = previous[x - 1], right = previous[x + 1];
    int cur_l = current[x - 1];
    int sides = cur_l + current[x + 1];
    int prediction = ((center > left && center > right) || (center < left && center < right))
        ? ((sides + 2 * center) >> 2) : (sides >> 1);
    int gradient = 9 * lsraw_gradient_bin(center - left) + lsraw_gradient_bin(left - cur_l);
    int gabs = gradient < 0 ? -gradient : gradient;
    lsraw_context_t* ctx = &contexts[gabs];
    int k = lsraw_bit_diff(ctx->sum, ctx->count);
    int directed = gradient < 0 ? (prediction - value) : (value - prediction);
    int residual = ((directed + half_range) & mask) - half_range;
    uint32_t code = residual < 0 ? (uint32_t)(-2 * residual - 1) : (uint32_t)(2 * residual);
    lsraw_bw_put_unary_and_rem(bw, code >> k, k, code, escape, depth);
    int rabs = residual < 0 ? -residual : residual;
    ctx->sum += rabs;
    if (ctx->count == 64) { ctx->sum >>= 1; ctx->count = 32; }
    ++ctx->count;
    current[x] = (uint16_t)value;
}

static int lsraw_encode_bayer_strip(
    lsraw_strip_buf_t* sb, int depth, int lossy,
    int strip_width, int strip_index, int bands, int width, int height, int stride,
    const uint8_t* source
) {
    const int n = strip_width / 2;
    if (strip_width < 4 || (strip_width % 4) != 0) return 0;
    const int total_rows = bands * 6;
    const int pitch = n + 2;
    uint16_t* storage = (uint16_t*)calloc((size_t)9 * (size_t)pitch + (size_t)strip_width, sizeof(uint16_t));
    if (!storage) return 0;
    uint16_t* lines[3][3];
    for (int c = 0; c < 3; ++c)
        for (int r = 0; r < 3; ++r) lines[c][r] = storage + (3 * c + r) * pitch + 1;
    uint16_t* row_in = storage + 9 * pitch;

    lsraw_context_t contexts[2][3][41];
    const int init_sum = (1 << depth) / 64;
    for (int p = 0; p < 2; ++p)
        for (int r = 0; r < 3; ++r)
            for (int i = 0; i < 41; ++i) contexts[p][r][i] = (lsraw_context_t){init_sum, 1};

    /* Pre-reserve estimated output capacity once to eliminate realloc churn */
    size_t est_cap = (size_t)strip_width * (size_t)total_rows + (size_t)strip_width * 8 + 256;
    if (!lsraw_strip_buf_reserve(sb, est_cap)) { free(storage); return 0; }

    const int mask = ((1 << depth) - 1) & (lossy ? ~3 : ~0);
    const int escape = 3 * depth - 1;
    const int half_range = 1 << (depth - 1);
    const int code_mask = (1 << depth) - 1;
    const int x_base = strip_index * strip_width;
    const int valid_in_strip = (x_base < width) ? ((width - x_base < strip_width) ? (width - x_base) : strip_width) : 0;

    lsraw_enc_bw_t bw = { sb->data + sb->len, 0ULL, 0 };
    int y_mod3 = 0;
    for (int y = 0; y < total_rows; ++y) {
        sb->len = (size_t)(bw.ptr - sb->data);
        if (__builtin_expect(sb->len + (size_t)strip_width * 8 + 64 > sb->cap, 0)) {
            if (!lsraw_strip_buf_reserve(sb, (size_t)strip_width * 8 + 64)) {
                free(storage);
                return 0;
            }
            bw.ptr = sb->data + sb->len;
        }
        const int first_color = y & 1;
        uint16_t** l0 = lines[first_color];
        uint16_t** l1 = lines[first_color + 1];
        l0[2][-1] = l0[1][0];
        l0[2][n]  = l0[1][n - 1];
        l1[2][-1] = l1[1][0];
        l1[2][n]  = l1[1][n - 1];

        if (source && y < height) {
            const uint8_t* src_row = source + (size_t)y * (size_t)stride;
            if (valid_in_strip == strip_width) {
                const uint16_t* sp = (const uint16_t*)(src_row + (size_t)x_base * 2u);
                for (int i = 0; i < strip_width; ++i) {
                    row_in[i] = (uint16_t)(sp[i] & mask);
                }
            } else {
                for (int i = 0; i < strip_width; ++i) {
                    int pixel = x_base + i;
                    int p = i & 1;
                    int v = 0;
                    if (pixel < width) {
                        v = (src_row[2 * pixel] | (src_row[2 * pixel + 1] << 8)) & mask;
                    } else if (width - x_base >= 2) {
                        int sx = width - 2 + p;
                        v = (src_row[2 * sx] | (src_row[2 * sx + 1] << 8)) & mask;
                    }
                    row_in[i] = (uint16_t)v;
                }
            }
        } else {
            memset(row_in, 0, (size_t)strip_width * sizeof(uint16_t));
        }

        lsraw_context_t* ctx_even = contexts[0][y_mod3];
        lsraw_context_t* ctx_odd  = contexts[1][y_mod3];
        uint16_t *c0 = l0[2], *p0 = l0[1], *o0 = l0[0];
        uint16_t *c1 = l1[2], *p1 = l1[1], *o1 = l1[0];

        /* Lead-in: t = 0, 2, 4, 6 (only even x = t is in-bounds) */
        const int lead_end = (n < 8) ? n : 8;
        for (int t = 0; t < lead_end; t += 2) {
            lsraw_enc_sample_even(&bw, depth, escape, half_range, code_mask, t, c0, p0, o0, ctx_even, row_in[t * 2]);
            lsraw_enc_sample_even(&bw, depth, escape, half_range, code_mask, t, c1, p1, o1, ctx_even, row_in[t * 2 + 1]);
        }
        /* Steady-state interior: t = 8 .. n-2 (both even x = t and odd x = t - 7 are in-bounds!) */
        for (int t = 8; t < n; t += 2) {
            lsraw_enc_sample_even(&bw, depth, escape, half_range, code_mask, t, c0, p0, o0, ctx_even, row_in[t * 2]);
            lsraw_enc_sample_even(&bw, depth, escape, half_range, code_mask, t, c1, p1, o1, ctx_even, row_in[t * 2 + 1]);
            int xo = t - 7;
            lsraw_enc_sample_odd(&bw, depth, escape, half_range, code_mask, xo, c0, p0, ctx_odd, row_in[xo * 2]);
            lsraw_enc_sample_odd(&bw, depth, escape, half_range, code_mask, xo, c1, p1, ctx_odd, row_in[xo * 2 + 1]);
        }
        /* Tail: odd samples x = t - 7 for t in [max(8, n) .. n + 6] (and t = 8..n+6 when n < 8) */
        int tail_t = (n > 8) ? n : 8;
        if (tail_t & 1) ++tail_t;
        for (int t = tail_t; t < n + 8; t += 2) {
            int xo = t - 7;
            if (xo >= 0 && xo < n) {
                lsraw_enc_sample_odd(&bw, depth, escape, half_range, code_mask, xo, c0, p0, ctx_odd, row_in[xo * 2]);
                lsraw_enc_sample_odd(&bw, depth, escape, half_range, code_mask, xo, c1, p1, ctx_odd, row_in[xo * 2 + 1]);
            }
        }

        uint16_t* s0 = l0[0]; l0[0] = l0[1]; l0[1] = l0[2]; l0[2] = s0;
        uint16_t* s1 = l1[0]; l1[0] = l1[1]; l1[1] = l1[2]; l1[2] = s1;
        if (++y_mod3 == 3) y_mod3 = 0;
    }

    while (bw.avail >= 8) {
        bw.avail -= 8;
        *bw.ptr++ = (uint8_t)(bw.bits >> bw.avail);
    }
    if (bw.avail > 0) {
        *bw.ptr++ = (uint8_t)(bw.bits << (8 - bw.avail));
    }
    sb->len = (size_t)(bw.ptr - sb->data);
    while (sb->len & 15u) sb->data[sb->len++] = 0u;
    free(storage);
    return 1;
}

typedef struct {
    const uint8_t* ptr;
    const uint8_t* end;
    uint64_t       bits;
    int            avail;
    int            failed;
} lsraw_dec_br_t;

static inline void lsraw_br_refill(lsraw_dec_br_t* br) {
    if (__builtin_expect(br->avail <= 32 && br->ptr + 4 <= br->end, 1)) {
        uint32_t w;
        memcpy(&w, br->ptr, 4);
        br->ptr += 4;
        w = ((w & 0x000000FFu) << 24) | ((w & 0x0000FF00u) << 8) |
            ((w & 0x00FF0000u) >> 8)  | ((w & 0xFF000000u) >> 24);
        br->bits = (br->bits << 32) | (uint64_t)w;
        br->avail += 32;
    } else {
        while (br->avail <= 56 && br->ptr < br->end) {
            br->bits = (br->bits << 8) | (uint64_t)(*br->ptr++);
            br->avail += 8;
        }
    }
}

static inline uint32_t lsraw_br_get(lsraw_dec_br_t* br, int count) {
    if (count == 0) return 0u;
    if (__builtin_expect(br->avail < count, 0)) {
        lsraw_br_refill(br);
        if (__builtin_expect(br->avail < count, 0)) {
            br->failed = 1;
            return 0u;
        }
    }
    br->avail -= count;
    return (uint32_t)(br->bits >> br->avail) & ((1u << count) - 1u);
}

static inline uint32_t lsraw_br_read_code(lsraw_dec_br_t* br, int k, int escape, int depth) {
    int zeros = 0;
    for (;;) {
        if (__builtin_expect(br->avail < 32, 0)) lsraw_br_refill(br);
        if (__builtin_expect(br->avail == 0, 0)) {
            br->failed = 1;
            return 0u;
        }
        uint64_t aligned = br->bits << (64 - br->avail);
        if (__builtin_expect(aligned != 0ULL, 1)) {
#if defined(__GNUC__) || defined(__clang__)
            int lz = __builtin_clzll(aligned);
#else
            int lz = 0;
            while ((aligned & (1ULL << 63)) == 0ULL) { aligned <<= 1; ++lz; }
#endif
            zeros += lz;
            if (__builtin_expect(zeros > escape, 0)) {
                br->failed = 1;
                return 0u;
            }
            br->avail -= (lz + 1);
            break;
        }
        zeros += br->avail;
        br->avail = 0;
        if (zeros > escape) {
            br->failed = 1;
            return 0u;
        }
    }
    if (__builtin_expect(zeros < escape, 1)) {
        return ((uint32_t)zeros << k) | lsraw_br_get(br, k);
    }
    return lsraw_br_get(br, depth) + 1u;
}

static inline int lsraw_dec_sample_even(
    lsraw_dec_br_t* br, int depth, int escape, int mask, int x,
    uint16_t* current, const uint16_t* previous, const uint16_t* older,
    lsraw_context_t* contexts
) {
    int center = previous[x], left = previous[x - 1], right = previous[x + 1], up = older[x];
    int dl = left - center; if (dl < 0) dl = -dl;
    int dr = right - center; if (dr < 0) dr = -dr;
    int du = up - center; if (du < 0) du = -du;
    int sides = (dl > du && dl > dr) ? (up + right) : ((dr > dl && dr > du) ? (up + left) : (left + right));
    int prediction = (2 * center + sides) >> 2;
    int gradient = 9 * lsraw_gradient_bin(center - up) + lsraw_gradient_bin(left - center);
    int gabs = gradient < 0 ? -gradient : gradient;
    lsraw_context_t* ctx = &contexts[gabs];
    int k = lsraw_bit_diff(ctx->sum, ctx->count);
    uint32_t code = lsraw_br_read_code(br, k, escape, depth);
    if (__builtin_expect(br->failed || code > (uint32_t)mask, 0)) { br->failed = 1; return 0; }
    int residual = (code & 1u) ? -(int)(code >> 1) - 1 : (int)(code >> 1);
    int value = (prediction + (gradient < 0 ? -residual : residual)) & mask;
    int rabs = residual < 0 ? -residual : residual;
    ctx->sum += rabs;
    if (ctx->count == 64) { ctx->sum >>= 1; ctx->count = 32; }
    ++ctx->count;
    current[x] = (uint16_t)value;
    return value;
}

static inline int lsraw_dec_sample_odd(
    lsraw_dec_br_t* br, int depth, int escape, int mask, int x,
    uint16_t* current, const uint16_t* previous,
    lsraw_context_t* contexts
) {
    int center = previous[x], left = previous[x - 1], right = previous[x + 1];
    int cur_l = current[x - 1];
    int sides = cur_l + current[x + 1];
    int prediction = ((center > left && center > right) || (center < left && center < right))
        ? ((sides + 2 * center) >> 2) : (sides >> 1);
    int gradient = 9 * lsraw_gradient_bin(center - left) + lsraw_gradient_bin(left - cur_l);
    int gabs = gradient < 0 ? -gradient : gradient;
    lsraw_context_t* ctx = &contexts[gabs];
    int k = lsraw_bit_diff(ctx->sum, ctx->count);
    uint32_t code = lsraw_br_read_code(br, k, escape, depth);
    if (__builtin_expect(br->failed || code > (uint32_t)mask, 0)) { br->failed = 1; return 0; }
    int residual = (code & 1u) ? -(int)(code >> 1) - 1 : (int)(code >> 1);
    int value = (prediction + (gradient < 0 ? -residual : residual)) & mask;
    int rabs = residual < 0 ? -residual : residual;
    ctx->sum += rabs;
    if (ctx->count == 64) { ctx->sum >>= 1; ctx->count = 32; }
    ++ctx->count;
    current[x] = (uint16_t)value;
    return value;
}

static int lsraw_decode_bayer_strip(
    const uint8_t* input, size_t input_size, int depth,
    int strip_width, int strip_index, int bands, int width, int height, int stride,
    uint8_t* destination
) {
    const int n = strip_width / 2;
    if (strip_width < 4 || (strip_width % 4) != 0) return 0;
    const int total_rows = bands * 6;
    const int pitch = n + 2;
    uint16_t* storage = (uint16_t*)calloc((size_t)9 * (size_t)pitch + (size_t)strip_width, sizeof(uint16_t));
    if (!storage) return 0;
    uint16_t* lines[3][3];
    for (int c = 0; c < 3; ++c)
        for (int r = 0; r < 3; ++r) lines[c][r] = storage + (3 * c + r) * pitch + 1;
    uint16_t* row_out = storage + 9 * pitch;

    lsraw_context_t contexts[2][3][41];
    const int init_sum = (1 << depth) / 64;
    for (int p = 0; p < 2; ++p)
        for (int r = 0; r < 3; ++r)
            for (int i = 0; i < 41; ++i) contexts[p][r][i] = (lsraw_context_t){init_sum, 1};

    const int escape = 3 * depth - 1;
    const int mask = (1 << depth) - 1;
    const int x_base = strip_index * strip_width;
    const int copy_pixels = (x_base < width) ? ((width - x_base < strip_width) ? (width - x_base) : strip_width) : 0;

    lsraw_dec_br_t br = { input, input + input_size, 0ULL, 0, 0 };
    lsraw_br_refill(&br);
    int y_mod3 = 0;
    for (int y = 0; y < total_rows && !br.failed; ++y) {
        const int first_color = y & 1;
        uint16_t** l0 = lines[first_color];
        uint16_t** l1 = lines[first_color + 1];
        l0[2][-1] = l0[1][0];
        l0[2][n]  = l0[1][n - 1];
        l1[2][-1] = l1[1][0];
        l1[2][n]  = l1[1][n - 1];

        lsraw_context_t* ctx_even = contexts[0][y_mod3];
        lsraw_context_t* ctx_odd  = contexts[1][y_mod3];
        uint16_t *c0 = l0[2], *p0 = l0[1], *o0 = l0[0];
        uint16_t *c1 = l1[2], *p1 = l1[1], *o1 = l1[0];

        const int lead_end = (n < 8) ? n : 8;
        for (int t = 0; t < lead_end; t += 2) {
            row_out[t * 2]     = (uint16_t)lsraw_dec_sample_even(&br, depth, escape, mask, t, c0, p0, o0, ctx_even);
            row_out[t * 2 + 1] = (uint16_t)lsraw_dec_sample_even(&br, depth, escape, mask, t, c1, p1, o1, ctx_even);
        }
        for (int t = 8; t < n; t += 2) {
            row_out[t * 2]     = (uint16_t)lsraw_dec_sample_even(&br, depth, escape, mask, t, c0, p0, o0, ctx_even);
            row_out[t * 2 + 1] = (uint16_t)lsraw_dec_sample_even(&br, depth, escape, mask, t, c1, p1, o1, ctx_even);
            int xo = t - 7;
            row_out[xo * 2]     = (uint16_t)lsraw_dec_sample_odd(&br, depth, escape, mask, xo, c0, p0, ctx_odd);
            row_out[xo * 2 + 1] = (uint16_t)lsraw_dec_sample_odd(&br, depth, escape, mask, xo, c1, p1, ctx_odd);
        }
        int tail_t = (n > 8) ? n : 8;
        if (tail_t & 1) ++tail_t;
        for (int t = tail_t; t < n + 8; t += 2) {
            int xo = t - 7;
            if (xo >= 0 && xo < n) {
                row_out[xo * 2]     = (uint16_t)lsraw_dec_sample_odd(&br, depth, escape, mask, xo, c0, p0, ctx_odd);
                row_out[xo * 2 + 1] = (uint16_t)lsraw_dec_sample_odd(&br, depth, escape, mask, xo, c1, p1, ctx_odd);
            }
        }

        if (destination && y < height && copy_pixels > 0 && !br.failed) {
            memcpy(destination + (size_t)y * (size_t)stride + (size_t)x_base * 2u,
                   row_out, (size_t)copy_pixels * sizeof(uint16_t));
        }
        uint16_t* s0 = l0[0]; l0[0] = l0[1]; l0[1] = l0[2]; l0[2] = s0;
        uint16_t* s1 = l1[0]; l1[0] = l1[1]; l1[1] = l1[2]; l1[2] = s1;
        if (++y_mod3 == 3) y_mod3 = 0;
    }

    free(storage);
    return !br.failed;
}

typedef void (*fj_pool_fn_t)(void* ctx, int32_t tid);
static void fj_jpeg_pool_run_locked(int32_t n_threads, fj_pool_fn_t fn, void* ctx);

static void lsraw_encode_one_strip(const lsraw_enc_job_t* job, int32_t strip_idx) {
    if (!lsraw_encode_bayer_strip(&job->strips[strip_idx], job->raw_bits, job->lossy_compressed, job->strip_pixels,
            strip_idx, job->blocks_y, job->active_width, job->active_height, job->src_stride_bytes,
            job->src_raw_le16)) job->strips[strip_idx].oom = 1;
}

static void lsraw_enc_pool_task(void* ctx, int32_t tid) {
    const lsraw_enc_job_t* job = (const lsraw_enc_job_t*)ctx;
    for (int32_t s = tid; s < job->blocks_x; s += job->num_threads) {
        lsraw_encode_one_strip(job, s);
    }
}

FUJI_CODEC_EXPORT int32_t fuji_lsraw_encode_bayer(
    const uint8_t* src_raw_le16,
    int32_t src_stride_bytes,
    int32_t active_width,
    int32_t active_height,
    int32_t blocks_x,
    int32_t blocks_y,
    int32_t strip_pixels,
    int32_t raw_bits,
    int32_t lossy_compressed,
    int32_t max_cap_bytes,
    int32_t max_threads,
    uint8_t* dst_stream,
    int32_t dst_capacity,
    int32_t* out_required_bytes
) {
    if (!src_raw_le16 || !dst_stream || active_width <= 0 || active_height <= 0 ||
        blocks_x <= 0 || blocks_x > 255 || blocks_y <= 0 || blocks_y > 65535 ||
        strip_pixels < 4 || strip_pixels % 4 || active_width > 65535 || active_height > 65535 ||
        (int64_t)strip_pixels * blocks_x > 65535 || (int64_t)strip_pixels * blocks_x < active_width ||
        (int64_t)blocks_y * 6 < active_height || src_stride_bytes < active_width * 2 || (raw_bits != 12 && raw_bits != 14 && raw_bits != 16) ||
        dst_capacity <= 0) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }

    ensure_runtime_init();

    int32_t n_threads = (max_threads > 0) ? max_threads : fuji_codec_default_threads();
    if (n_threads > LSRAW_MAX_THREADS) n_threads = LSRAW_MAX_THREADS;
    if (n_threads > blocks_x) n_threads = blocks_x;
    /* Avoid thread spawn overhead on tiny test frames */
    if ((int64_t)active_width * (int64_t)active_height < 65536LL) {
        n_threads = 1;
    }

    lsraw_strip_buf_t* strips = (lsraw_strip_buf_t*)calloc((size_t)blocks_x, sizeof(lsraw_strip_buf_t));
    if (!strips) return FUJI_CODEC_ERR_CODEC;

    lsraw_enc_job_t job;
    job.src_raw_le16     = src_raw_le16;
    job.src_stride_bytes = src_stride_bytes;
    job.active_width     = active_width;
    job.active_height    = active_height;
    job.blocks_x         = blocks_x;
    job.blocks_y         = blocks_y;
    job.strip_pixels     = strip_pixels;
    job.raw_bits         = raw_bits;
    job.lossy_compressed = lossy_compressed ? 1 : 0;
    job.strips           = strips;
    job.num_threads      = n_threads;

    if (n_threads <= 1) {
        for (int32_t s = 0; s < blocks_x; ++s) {
            lsraw_encode_one_strip(&job, s);
        }
    } else {
        fj_jpeg_pool_run_locked(n_threads, lsraw_enc_pool_task, &job);
    }

    int32_t hdr_bytes = lsraw_header_bytes(blocks_x);
    int32_t data_start = hdr_bytes + (lossy_compressed ? ((blocks_y + 15) & ~15) * blocks_x : 0);
    int64_t total_payload = data_start;
    int any_oom = 0;
    for (int32_t s = 0; s < blocks_x; ++s) {
        if (strips[s].oom) any_oom = 1;
        total_payload += (int64_t)strips[s].len;
    }

    if (any_oom || total_payload > (int64_t)INT32_MAX - 512) {
        for (int32_t s = 0; s < blocks_x; ++s) free(strips[s].data);
        free(strips);
        return FUJI_CODEC_ERR_CODEC;
    }

    int64_t target_total = lsraw_align_output_size(
        total_payload, blocks_x, blocks_y, lossy_compressed ? 1 : 0
    );
    if (target_total <= 0 || target_total > (int64_t)INT32_MAX) {
        for (int32_t s = 0; s < blocks_x; ++s) free(strips[s].data);
        free(strips);
        return FUJI_CODEC_ERR_CODEC;
    }
    int32_t final_size = (int32_t)target_total;
    if (out_required_bytes) *out_required_bytes = final_size;

    if (final_size > dst_capacity || (max_cap_bytes > 0 && final_size > max_cap_bytes)) {
        for (int32_t s = 0; s < blocks_x; ++s) free(strips[s].data);
        free(strips);
        return FUJI_CODEC_ERR_OVERFLOW;
    }

    /* Assemble container header + strip table + concatenated strips */
    memset(dst_stream, 0, (size_t)data_start);
    dst_stream[0] = (uint8_t)'I';
    dst_stream[1] = (uint8_t)'S';
    dst_stream[2] = (uint8_t)(lossy_compressed ? 0 : 1);
    dst_stream[3] = (uint8_t)LSRAW_RAW_TYPE_BAYER;
    dst_stream[4] = (uint8_t)raw_bits;
    write_u16_be(dst_stream + 5, (uint16_t)active_height);
    write_u16_be(dst_stream + 7, (uint16_t)(blocks_x * strip_pixels));
    write_u16_be(dst_stream + 9, (uint16_t)active_width);
    write_u16_be(dst_stream + 11, (uint16_t)strip_pixels);
    dst_stream[13] = (uint8_t)blocks_x;
    write_u16_be(dst_stream + 14, (uint16_t)blocks_y);

    int32_t cursor = data_start;
    for (int32_t s = 0; s < blocks_x; ++s) {
        int32_t slen = (int32_t)strips[s].len;
        int32_t reported_len = (lossy_compressed && s == blocks_x - 1) ? (final_size - cursor) : slen;
        write_u32_be(dst_stream + 16 + s * 4, (uint32_t)reported_len);
        memcpy(dst_stream + cursor, strips[s].data, (size_t)slen);
        cursor += slen;
        free(strips[s].data);
    }
    free(strips);

    if (final_size > cursor) {
        memset(dst_stream + cursor, 0, (size_t)(final_size - cursor));
    }
    return final_size;
}

/* ---- LSRAW Multi-Threaded Strip Decoder ---- */

typedef struct {
    const uint8_t* src_stream;
    const int32_t* strip_offsets;
    const int32_t* strip_lengths;
    uint8_t* dst_raw_le16;
    int32_t dst_stride_bytes;
    int32_t active_width;
    int32_t active_height;
    int32_t blocks_x;
    int32_t blocks_y;
    int32_t strip_pixels;
    int32_t raw_bits;
    int32_t lossy_compressed;
    int32_t num_threads;
    uint8_t strip_errors[256];
} lsraw_dec_job_t;

typedef struct {
    lsraw_dec_job_t* job;
    int32_t thread_idx;
} lsraw_dec_worker_arg_t;

static void lsraw_decode_legacy_strip(lsraw_dec_job_t* job, int32_t strip_idx) {
    const int32_t strip_pixels = job->strip_pixels;
    const int32_t blocks_y     = job->blocks_y;
    const int32_t active_w     = job->active_width;
    const int32_t active_h     = job->active_height;
    const int32_t dst_stride   = job->dst_stride_bytes;
    const int32_t raw_bits     = job->raw_bits;
    const int32_t q_shift      = job->lossy_compressed ? 2 : 0;
    const int32_t eff_bits     = (raw_bits - q_shift > 10) ? (raw_bits - q_shift) : 10;
    const int32_t eff_range    = 1 << eff_bits;
    const int32_t half_range   = eff_range >> 1;
    const int32_t eff_mask     = eff_range - 1;
    const int32_t grad_shift   = (eff_bits - 12 > 0) ? (eff_bits - 12) : 0;
    const int32_t x_base       = strip_idx * strip_pixels;
    int32_t strip_active_w     = active_w - x_base;
    if (strip_active_w < 0) strip_active_w = 0;
    if (strip_active_w > strip_pixels) strip_active_w = strip_pixels;

    const uint8_t* p   = job->src_stream + job->strip_offsets[strip_idx];
    const uint8_t* end = p + job->strip_lengths[strip_idx];

    int32_t* block = (int32_t*)malloc((size_t)(LSRAW_BLOCK_LINES + 2) * (size_t)strip_pixels * sizeof(int32_t));
    if (!block) {
        job->strip_errors[strip_idx] = 1;
        return;
    }
    int32_t* prev_rows = block + (size_t)LSRAW_BLOCK_LINES * (size_t)strip_pixels;
    memset(prev_rows, 0, (size_t)2u * (size_t)strip_pixels * sizeof(int32_t));

    int32_t grad_n[16];
    int32_t grad_a[16];
    int32_t init_a = (eff_range + 32) >> 6;
    if (init_a < 4) init_a = 4;
    for (int i = 0; i < 16; ++i) {
        grad_n[i] = 1;
        grad_a[i] = init_a;
    }

    uint64_t bit_buf = 0;
    int bit_cnt = 0;

    for (int32_t by = 0; by < blocks_y; ++by) {
        int32_t y_base = by * LSRAW_BLOCK_LINES;

        for (int32_t r = 0; r < LSRAW_BLOCK_LINES; ++r) {
            int32_t* cur_row = block + (size_t)r * (size_t)strip_pixels;
            const int32_t has_prev2 = (by > 0) || (r >= 2);
            const int32_t* prev2 = (r >= 2)
                ? (block + (size_t)(r - 2) * (size_t)strip_pixels)
                : (has_prev2 ? (prev_rows + (size_t)r * (size_t)strip_pixels) : NULL);
            const int32_t row_color_base = (r & 1) << 1;

            for (int32_t x = 0; x < strip_pixels; ++x) {
                /* Refill bit_buf to >= 48 bits whenever bytes remain (max pixel code is 48 bits!) */
                if (bit_cnt < 48) {
                    if (p + 8 <= end) {
                        while (bit_cnt <= 56) {
                            bit_buf |= ((uint64_t)(*p++)) << (56 - bit_cnt);
                            bit_cnt += 8;
                        }
                    } else {
                        while (bit_cnt <= 56 && p < end) {
                            bit_buf |= ((uint64_t)(*p++)) << (56 - bit_cnt);
                            bit_cnt += 8;
                        }
                    }
                }

                int32_t color_idx = row_color_base | (x & 1);
                int32_t left = (x >= 2) ? cur_row[x - 2] : (prev2 ? prev2[x] : 0);
                int32_t top  = prev2 ? prev2[x] : left;
                int32_t top_left = (prev2 && x >= 2) ? prev2[x - 2] : top;
                int32_t pred = lsraw_median_predict(left, top, top_left);

                int32_t d1 = left - top_left;
                if (d1 < 0) d1 = -d1;
                int32_t d2 = top - top_left;
                if (d2 < 0) d2 = -d2;
                int32_t g = (d1 + d2) >> grad_shift;
                int32_t bucket = (g < 4) ? 0 : (g < 16) ? 1 : (g < 64) ? 2 : 3;
                int32_t ctx = (color_idx << 2) | bucket;

                int32_t k = lsraw_bit_diff(grad_a[ctx], grad_n[ctx]);

                int32_t q;
                if (bit_buf == 0ULL) {
                    q = LSRAW_ESCAPE_LIMIT;
                } else {
#if defined(__GNUC__) || defined(__clang__)
                    q = __builtin_clzll(bit_buf);
#else
                    q = 0;
                    uint64_t tmp = bit_buf;
                    while (q < LSRAW_ESCAPE_LIMIT && (tmp & (1ULL << 63)) == 0ULL) {
                        tmp <<= 1;
                        q++;
                    }
#endif
                }

                int32_t cur;
                int32_t diff;
                if (q >= LSRAW_ESCAPE_LIMIT) {
                    bit_buf <<= 32;
                    bit_cnt -= 32;
                    if (bit_cnt < 0) bit_cnt = 0;
                    if (bit_cnt < eff_bits) {
                        while (bit_cnt <= 56 && p < end) {
                            bit_buf |= ((uint64_t)(*p++)) << (56 - bit_cnt);
                            bit_cnt += 8;
                        }
                    }
                    cur = (int32_t)(bit_buf >> (64 - eff_bits));
                    bit_buf <<= eff_bits;
                    bit_cnt -= eff_bits;
                    if (bit_cnt < 0) bit_cnt = 0;
                    diff = (cur - pred) & eff_mask;
                    if (diff >= half_range) diff -= eff_range;
                } else {
                    int shift1 = q + 1;
                    bit_buf <<= shift1;
                    bit_cnt -= shift1;
                    if (bit_cnt < 0) bit_cnt = 0;
                    int32_t rem = 0;
                    if (k > 0) {
                        if (bit_cnt < k) {
                            while (bit_cnt <= 56 && p < end) {
                                bit_buf |= ((uint64_t)(*p++)) << (56 - bit_cnt);
                                bit_cnt += 8;
                            }
                        }
                        rem = (int32_t)(bit_buf >> (64 - k));
                        bit_buf <<= k;
                        bit_cnt -= k;
                        if (bit_cnt < 0) bit_cnt = 0;
                    }
                    int32_t mapped = (q << k) | rem;
                    diff = ((mapped & 1) == 0) ? (mapped >> 1) : -((mapped + 1) >> 1);
                    cur = (pred + diff) & eff_mask;
                }

                cur_row[x] = cur;

                int32_t abs_diff = (diff < 0) ? -diff : diff;
                int32_t na = grad_a[ctx] + abs_diff;
                int32_t nn = grad_n[ctx] + 1;
                if (nn >= 0x40) {
                    na >>= 1;
                    nn >>= 1;
                }
                grad_a[ctx] = na;
                grad_n[ctx] = nn;
            }

            /* Write decoded active pixels of this row directly to dst_raw_le16 (disjoint x range per strip!) */
            int32_t y = y_base + r;
            if (y < active_h && strip_active_w > 0) {
                uint8_t* dst_row = job->dst_raw_le16 + (size_t)y * (size_t)dst_stride + (size_t)x_base * 2u;
                if (q_shift == 0) {
                    for (int32_t x = 0; x < strip_active_w; ++x) {
                        int32_t v = cur_row[x];
                        dst_row[x * 2]     = (uint8_t)(v & 0xFF);
                        dst_row[x * 2 + 1] = (uint8_t)((v >> 8) & 0xFF);
                    }
                } else {
                    for (int32_t x = 0; x < strip_active_w; ++x) {
                        int32_t v = cur_row[x] << q_shift;
                        dst_row[x * 2]     = (uint8_t)(v & 0xFF);
                        dst_row[x * 2 + 1] = (uint8_t)((v >> 8) & 0xFF);
                    }
                }
                /* Zero right-hand stride padding past active_w on the rightmost strip */
                if (x_base + strip_active_w == active_w && dst_stride > active_w * 2) {
                    memset(
                        job->dst_raw_le16 + (size_t)y * (size_t)dst_stride + (size_t)active_w * 2u,
                        0,
                        (size_t)(dst_stride - active_w * 2)
                    );
                }
            }
        }
        memcpy(prev_rows, block + (size_t)4u * (size_t)strip_pixels, (size_t)2u * (size_t)strip_pixels * sizeof(int32_t));
    }

    free(block);
}

static void lsraw_decode_one_strip(lsraw_dec_job_t* job, int32_t strip_idx) {
    if (job->src_stream[3] == LSRAW_LEGACY_RAW_TYPE) {
        lsraw_decode_legacy_strip(job, strip_idx);
        return;
    }
    if (!lsraw_decode_bayer_strip(
            job->src_stream + job->strip_offsets[strip_idx],
            (size_t)job->strip_lengths[strip_idx],
            job->raw_bits, job->strip_pixels, strip_idx, job->blocks_y,
            job->active_width, job->active_height, job->dst_stride_bytes,
            job->dst_raw_le16)) {
        job->strip_errors[strip_idx] = 1;
    }
}

static void lsraw_dec_pool_task(void* ctx, int32_t tid) {
    lsraw_dec_job_t* job = (lsraw_dec_job_t*)ctx;
    for (int32_t s = tid; s < job->blocks_x; s += job->num_threads) {
        lsraw_decode_one_strip(job, s);
    }
}

FUJI_CODEC_EXPORT int32_t fuji_lsraw_decode_bayer(
    const uint8_t* src_stream,
    int32_t src_stream_len,
    int32_t dst_stride_bytes,
    int32_t max_threads,
    uint8_t* dst_raw_le16,
    int32_t dst_capacity,
    int32_t* out_meta
) {
    if (!src_stream || !dst_raw_le16 || src_stream_len < 32 || dst_capacity <= 0) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }
    if (src_stream[0] != (uint8_t)'I' || src_stream[1] != (uint8_t)'S') {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }

    int32_t version       = (int32_t)src_stream[2];
    int32_t raw_type      = (int32_t)src_stream[3];
    int32_t raw_bits      = (int32_t)src_stream[4];
    int32_t active_height = (int32_t)read_u16_be(src_stream + 5);
    int32_t active_width  = (int32_t)read_u16_be(src_stream + 9);
    int32_t strip_pixels  = (int32_t)read_u16_be(src_stream + 11);
    int32_t blocks_x      = (int32_t)src_stream[13];
    int32_t blocks_y      = (int32_t)read_u16_be(src_stream + 14);

    int is_legacy = raw_type == LSRAW_LEGACY_RAW_TYPE && (version == 1 || version == 2);
    int is_bayer = raw_type == LSRAW_RAW_TYPE_BAYER && (version == 0 || version == 1);
    if ((is_bayer && (strip_pixels < 4 || strip_pixels % 4)) ||
        (int64_t)strip_pixels * blocks_x < active_width || (int64_t)blocks_y * 6 < active_height ||
        (!is_legacy && !is_bayer) ||
        (raw_bits != 12 && raw_bits != 14 && raw_bits != 16) ||
        active_width <= 0 || active_height <= 0 || blocks_x <= 0 || blocks_y <= 0 || strip_pixels <= 0) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }

    int32_t eff_stride = (dst_stride_bytes > 0) ? dst_stride_bytes : (active_width * 2);
    if (eff_stride < active_width * 2) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }

    int32_t hdr_bytes = lsraw_header_bytes(blocks_x);
    if (hdr_bytes > src_stream_len || 16 + blocks_x * 4 > src_stream_len) {
        return FUJI_CODEC_ERR_OVERFLOW;
    }

    int64_t required_dst = (int64_t)eff_stride * (int64_t)active_height;
    if (required_dst <= 0 || required_dst > (int64_t)dst_capacity) {
        return FUJI_CODEC_ERR_OVERFLOW;
    }

    int32_t strip_offsets[256];
    int32_t strip_lengths[256];
    int64_t cursor = hdr_bytes;
    if (is_bayer && version == 0) {
        int64_t qtable_bytes = (int64_t)((blocks_y + 15) & ~15) * blocks_x;
        if (cursor + qtable_bytes > src_stream_len) return FUJI_CODEC_ERR_OVERFLOW;
        for (int i = 0; i < blocks_x; ++i) {
            for (int y = 0; y < blocks_y; ++y) {
                if (src_stream[cursor + i * ((blocks_y + 15) & ~15) + y] != 0)
                    return FUJI_CODEC_ERR_CODEC;
            }
        }
        cursor += qtable_bytes;
    }
    for (int32_t s = 0; s < blocks_x; ++s) {
        uint32_t slen = read_u32_be(src_stream + 16 + s * 4);
        if (slen == 0 || cursor + (int64_t)slen > (int64_t)src_stream_len) {
            return FUJI_CODEC_ERR_OVERFLOW;
        }
        strip_offsets[s] = (int32_t)cursor;
        strip_lengths[s] = (int32_t)slen;
        cursor += (int64_t)slen;
    }

    ensure_runtime_init();

    int32_t n_threads = (max_threads > 0) ? max_threads : fuji_codec_default_threads();
    if (n_threads > LSRAW_MAX_THREADS) n_threads = LSRAW_MAX_THREADS;
    if (n_threads > blocks_x) n_threads = blocks_x;
    if ((int64_t)active_width * (int64_t)active_height < 65536LL) {
        n_threads = 1;
    }

    lsraw_dec_job_t job;
    job.src_stream       = src_stream;
    job.strip_offsets    = strip_offsets;
    job.strip_lengths    = strip_lengths;
    job.dst_raw_le16     = dst_raw_le16;
    job.dst_stride_bytes = eff_stride;
    job.active_width     = active_width;
    job.active_height    = active_height;
    job.blocks_x         = blocks_x;
    job.blocks_y         = blocks_y;
    job.strip_pixels     = strip_pixels;
    job.raw_bits         = raw_bits;
    job.lossy_compressed = version != 1;
    job.num_threads      = n_threads;
    memset(job.strip_errors, 0, sizeof(job.strip_errors));

    if (n_threads <= 1) {
        for (int32_t s = 0; s < blocks_x; ++s) {
            lsraw_decode_one_strip(&job, s);
        }
    } else {
        fj_jpeg_pool_run_locked(n_threads, lsraw_dec_pool_task, &job);
    }

    for (int32_t s = 0; s < blocks_x; ++s) {
        if (job.strip_errors[s]) return FUJI_CODEC_ERR_CODEC;
    }

    if (out_meta) {
        out_meta[0] = active_width;
        out_meta[1] = active_height;
        out_meta[2] = raw_bits;
        out_meta[3] = version == 1 ? 1 : 2;
        out_meta[4] = blocks_x;
    }
    return (int32_t)required_dst;
}

/* ============================================================================
 * 4. Native Fast JPEG YUV422 & BGR24 Codec (libjpeg-turbo v80 / TurboJPEG)
 * ============================================================================ */

static int compute_decode_geometry(
    int32_t src_w, int32_t src_h, int32_t is_420,
    int32_t downscale_shift, int32_t crop_enabled,
    int32_t crop_x0, int32_t crop_x1, int32_t crop_y0, int32_t crop_y1,
    int32_t* out_raw_x0, int32_t* out_raw_y0, int32_t* out_scale_factor,
    int32_t* out_w, int32_t* out_h, int32_t* out_aligned_w, int32_t* out_aligned_h,
    int32_t* out_stride, int64_t* out_total_bytes
) {
    int32_t scale_factor = 1 << (downscale_shift & 3);
    int32_t rx0, rx1, ry0, ry1;
    if (crop_enabled) {
        if (crop_x0 < 0 || crop_x1 < crop_x0 || crop_x1 >= src_w ||
            crop_y0 < 0 || crop_y1 < crop_y0 || crop_y1 >= src_h) {
            return 0;
        }
        rx0 = crop_x0;
        rx1 = crop_x1;
        ry0 = crop_y0;
        ry1 = crop_y1;
    } else {
        rx0 = 0;
        rx1 = src_w - 1;
        ry0 = 0;
        ry1 = src_h - 1;
    }

    int32_t crop_w = rx1 - rx0 + 1;
    int32_t crop_h = ry1 - ry0 + 1;
    if (crop_w < 1 || crop_h < 1) return 0;

    int32_t ow = (crop_w + scale_factor - 1) / scale_factor;
    int32_t oh = (crop_h + scale_factor - 1) / scale_factor;
    if (ow < 1) ow = 1;
    if (oh < 1) oh = 1;

    int32_t aligned_w = (ow + 15) & ~15;
    int32_t v_align = is_420 ? 16 : 8;
    int32_t aligned_h = (oh + v_align - 1) & ~(v_align - 1);
    int32_t stride = aligned_w * 2;
    int64_t total = (int64_t)stride * (int64_t)aligned_h;

    if (out_raw_x0) *out_raw_x0 = rx0;
    if (out_raw_y0) *out_raw_y0 = ry0;
    if (out_scale_factor) *out_scale_factor = scale_factor;
    if (out_w) *out_w = ow;
    if (out_h) *out_h = oh;
    if (out_aligned_w) *out_aligned_w = aligned_w;
    if (out_aligned_h) *out_aligned_h = aligned_h;
    if (out_stride) *out_stride = stride;
    if (out_total_bytes) *out_total_bytes = total;
    return 1;
}

static inline void fill_neutral_422_span(uint8_t* dst, int32_t pixel_pairs, int is_yyuv) {
    if (is_yyuv) {
        /* Neutral Milbeaut YYUV422 black: [0x00, 0x00, 0x80, 0x80] (0x80800000 LE) */
        for (int32_t i = 0; i < pixel_pairs; ++i) {
            dst[i * 4 + 0] = 0x00;
            dst[i * 4 + 1] = 0x00;
            dst[i * 4 + 2] = 0x80;
            dst[i * 4 + 3] = 0x80;
        }
    } else {
        /* Neutral UYVY black: [0x80, 0x00, 0x80, 0x00] */
        for (int32_t i = 0; i < pixel_pairs; ++i) {
            dst[i * 4 + 0] = 0x80;
            dst[i * 4 + 1] = 0x00;
            dst[i * 4 + 2] = 0x80;
            dst[i * 4 + 3] = 0x00;
        }
    }
}

/* Unpack one row of packed 4:2:2 (UYVY422 or Milbeaut YYUV422) into planar Y, Cb, Cr with black-fill sanitization */
static void unpack_422_row_to_planar422(
    const uint8_t* src_row, int32_t width, int is_yyuv,
    uint8_t* y_dst, uint8_t* cb_dst, uint8_t* cr_dst,
    int32_t y_stride, int32_t c_stride
) {
    int32_t pairs = width >> 1;
    int32_t p = 0;
    if (is_yyuv) {
#if defined(__SSE2__) || defined(_M_X64)
        const __m128i v_zero = _mm_setzero_si128();
        const __m128i v_alt_black = _mm_set1_epi32(0x00008080); /* [80 80 00 00] LE */
        const __m128i v_neutral = _mm_set1_epi32((int)0x80800000u); /* [00 00 80 80] LE */
        const __m128i v_mask16 = _mm_set1_epi32(0x0000FFFF);
        const __m128i v_mask8 = _mm_set1_epi16(0x00FF);
        for (; p + 8 <= pairs; p += 8) {
            __m128i in0 = _mm_loadu_si128((const __m128i*)(src_row + (size_t)p * 4u));
            __m128i in1 = _mm_loadu_si128((const __m128i*)(src_row + (size_t)(p + 4) * 4u));
            __m128i b0 = _mm_or_si128(_mm_cmpeq_epi32(in0, v_zero), _mm_cmpeq_epi32(in0, v_alt_black));
            __m128i b1 = _mm_or_si128(_mm_cmpeq_epi32(in1, v_zero), _mm_cmpeq_epi32(in1, v_alt_black));
            in0 = _mm_or_si128(_mm_andnot_si128(b0, in0), _mm_and_si128(b0, v_neutral));
            in1 = _mm_or_si128(_mm_andnot_si128(b1, in1), _mm_and_si128(b1, v_neutral));
            /* Low 16 bits of each u32 = [y0, y1]; high 16 bits = [u, v] */
            __m128i y_lo = _mm_and_si128(in0, v_mask16);
            __m128i y_hi = _mm_and_si128(in1, v_mask16);
            /* Pack 8x 16-bit [y0,y1] lanes using 32->16 pack via shuffle/packus? Use signed shift to avoid saturation! */
            __m128i y01 = _mm_packs_epi32(_mm_srai_epi32(_mm_slli_epi32(y_lo, 16), 16),
                                          _mm_srai_epi32(_mm_slli_epi32(y_hi, 16), 16));
            _mm_storeu_si128((__m128i*)(y_dst + (size_t)p * 2u), y01);

            __m128i uv0 = _mm_srli_epi32(in0, 16);
            __m128i uv1 = _mm_srli_epi32(in1, 16);
            __m128i uv = _mm_packs_epi32(_mm_srai_epi32(_mm_slli_epi32(uv0, 16), 16),
                                         _mm_srai_epi32(_mm_slli_epi32(uv1, 16), 16));
            __m128i cb16 = _mm_and_si128(uv, v_mask8);
            __m128i cr16 = _mm_srli_epi16(uv, 8);
            __m128i cb8 = _mm_packus_epi16(cb16, cb16);
            __m128i cr8 = _mm_packus_epi16(cr16, cr16);
            _mm_storel_epi64((__m128i*)(cb_dst + p), cb8);
            _mm_storel_epi64((__m128i*)(cr_dst + p), cr8);
        }
#endif
        for (; p < pairs; ++p) {
            uint8_t y0 = src_row[p * 4 + 0];
            uint8_t y1 = src_row[p * 4 + 1];
            uint8_t u  = src_row[p * 4 + 2];
            uint8_t v  = src_row[p * 4 + 3];
            /* Unwritten zero DRAM (0x00000000) & alternate-endian black ([80 80 00 00]) -> neutral black.
             * Native Milbeaut black 0x80800000 ([00 00 80 80]) is already y0=0, y1=0, u=0x80, v=0x80. */
            if ((y0 == 0 && y1 == 0 && u == 0 && v == 0) ||
                (y0 == 0x80 && y1 == 0x80 && u == 0 && v == 0)) {
                y0 = 0; y1 = 0; u = 0x80; v = 0x80;
            }
            y_dst[p * 2]     = y0;
            y_dst[p * 2 + 1] = y1;
            cb_dst[p]        = u;
            cr_dst[p]        = v;
        }
        if (width & 1) {
            int32_t q = pairs;
            uint8_t y0 = src_row[q * 4 + 0];
            uint8_t u  = src_row[q * 4 + 2];
            uint8_t v  = src_row[q * 4 + 3];
            if ((y0 == 0 && u == 0 && v == 0) || (y0 == 0x80 && u == 0 && v == 0)) {
                y0 = 0; u = 0x80; v = 0x80;
            }
            y_dst[width - 1] = y0;
            cb_dst[q] = u;
            cr_dst[q] = v;
            pairs++;
        }
    } else {
        for (; p < pairs; ++p) {
            uint8_t u  = src_row[p * 4 + 0];
            uint8_t y0 = src_row[p * 4 + 1];
            uint8_t v  = src_row[p * 4 + 2];
            uint8_t y1 = src_row[p * 4 + 3];

            /* Sanitize Milbeaut unwritten zero DRAM (0x00000000) & Playback black words ([00 00 80 80], [80 80 00 00]) */
            if ((u == 0 && y0 == 0 && v == 0 && y1 == 0) ||
                (u == 0 && y0 == 0 && v == 0x80 && y1 == 0x80) ||
                (u == 0x80 && y0 == 0x80 && v == 0 && y1 == 0)) {
                u = 0x80; y0 = 0; v = 0x80; y1 = 0;
            }
            y_dst[p * 2]     = y0;
            y_dst[p * 2 + 1] = y1;
            cb_dst[p]        = u;
            cr_dst[p]        = v;
        }
        if (width & 1) {
            int32_t q = pairs;
            uint8_t u  = src_row[q * 4 + 0];
            uint8_t y0 = src_row[q * 4 + 1];
            uint8_t v  = src_row[q * 4 + 2];
            if (u == 0 && y0 == 0 && v == 0) {
                u = 0x80; y0 = 0; v = 0x80;
            }
            y_dst[width - 1] = y0;
            cb_dst[q] = u;
            cr_dst[q] = v;
            pairs++;
        }
    }
    /* Edge-replicate to MCU-aligned planar stride */
    uint8_t last_y  = (width > 0) ? y_dst[width - 1] : 0;
    uint8_t last_cb = (pairs > 0) ? cb_dst[pairs - 1] : 128;
    uint8_t last_cr = (pairs > 0) ? cr_dst[pairs - 1] : 128;
    for (int32_t x = width; x < y_stride; ++x) y_dst[x] = last_y;
    for (int32_t x = pairs; x < c_stride; ++x) {
        cb_dst[x] = last_cb;
        cr_dst[x] = last_cr;
    }
}

static inline void store_422_pair(uint8_t* dst4, uint8_t y0, uint8_t y1, uint8_t u, uint8_t v, int is_yyuv) {
    if (is_yyuv) {
        dst4[0] = y0;
        dst4[1] = y1;
        dst4[2] = u;
        dst4[3] = v;
    } else {
        dst4[0] = u;
        dst4[1] = y0;
        dst4[2] = v;
        dst4[3] = y1;
    }
}

static inline void rgb_pair_to_422(
    int32_t r0, int32_t g0, int32_t b0,
    int32_t r1, int32_t g1, int32_t b1,
    uint8_t* dst4, int is_yyuv
) {
    int32_t y0 = clamp_i32((77 * r0 + 150 * g0 + 29 * b0 + 128) >> 8, 0, 255);
    int32_t y1 = clamp_i32((77 * r1 + 150 * g1 + 29 * b1 + 128) >> 8, 0, 255);
    int32_t r_avg = (r0 + r1) >> 1;
    int32_t g_avg = (g0 + g1) >> 1;
    int32_t b_avg = (b0 + b1) >> 1;
    int32_t u = clamp_i32(((-43 * r_avg - 85 * g_avg + 128 * b_avg + 128) >> 8) + 128, 0, 255);
    int32_t v = clamp_i32(((128 * r_avg - 107 * g_avg - 21 * b_avg + 128) >> 8) + 128, 0, 255);
    store_422_pair(dst4, (uint8_t)y0, (uint8_t)y1, (uint8_t)u, (uint8_t)v, is_yyuv);
}

#if defined(__x86_64__) || defined(_M_X64)
__attribute__((target("avx2")))
static void pack_ycbcr_row_step1_avx2(
    const uint8_t* s, int32_t pairs, uint8_t* d, int is_yyuv
) {
    /* Shuffle masks for 2 pairs (12 bytes: [y0,cb0,cr0, y1,cb1,cr1, y2,cb2,cr2, y3,cb3,cr3]) per 128-bit lane */
    const __m256i shuf_y   = _mm256_setr_epi8(
        0, 3, 6, 9, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        0, 3, 6, 9, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    );
    const __m256i shuf_uv0 = _mm256_setr_epi8(
        1, 2, 7, 8, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        1, 2, 7, 8, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    );
    const __m256i shuf_uv1 = _mm256_setr_epi8(
        4, 5, 10, 11, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        4, 5, 10, 11, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    );
    int32_t p = 0;
    /* Keep 4-byte read safety margin for _mm_loadu_si128(s + 12) */
    for (; p + 5 <= pairs; p += 4) {
        __m128i lo = _mm_loadu_si128((const __m128i*)s);
        __m128i hi = _mm_loadu_si128((const __m128i*)(s + 12));
        __m256i v = _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);
        __m256i yv = _mm256_shuffle_epi8(v, shuf_y);
        __m256i uv0 = _mm256_shuffle_epi8(v, shuf_uv0);
        __m256i uv1 = _mm256_shuffle_epi8(v, shuf_uv1);
        __m256i uv = _mm256_avg_epu8(uv0, uv1);
        __m256i packed = is_yyuv
            ? _mm256_unpacklo_epi16(yv, uv)
            : _mm256_unpacklo_epi8(uv, yv);
        __m128i out_lo = _mm256_castsi256_si128(packed);
        __m128i out_hi = _mm256_extracti128_si256(packed, 1);
        _mm_storel_epi64((__m128i*)d, out_lo);
        _mm_storel_epi64((__m128i*)(d + 8), out_hi);
        s += 24;
        d += 16;
    }
    for (; p < pairs; ++p) {
        uint8_t y0  = s[0], cb0 = s[1], cr0 = s[2];
        uint8_t y1  = s[3], cb1 = s[4], cr1 = s[5];
        uint8_t u = (uint8_t)(((int32_t)cb0 + (int32_t)cb1 + 1) >> 1);
        uint8_t v = (uint8_t)(((int32_t)cr0 + (int32_t)cr1 + 1) >> 1);
        store_422_pair(d, y0, y1, u, v, is_yyuv);
        s += 6;
        d += 4;
    }
}

__attribute__((target("avx2")))
static void pack_yuv_planes_row_avx2(
    const uint8_t* yp, const uint8_t* cbp, const uint8_t* crp,
    int32_t pairs, uint8_t* d, int is_yyuv
) {
    int32_t p = 0;
    for (; p + 16 <= pairs; p += 16) {
        __m256i y = _mm256_loadu_si256((const __m256i*)yp);
        __m128i u = _mm_loadu_si128((const __m128i*)cbp);
        __m128i v = _mm_loadu_si128((const __m128i*)crp);
        __m128i uv_lo = _mm_unpacklo_epi8(u, v);
        __m128i uv_hi = _mm_unpackhi_epi8(u, v);
        __m256i uv = _mm256_inserti128_si256(_mm256_castsi128_si256(uv_lo), uv_hi, 1);
        __m256i p0 = is_yyuv ? _mm256_unpacklo_epi16(y, uv) : _mm256_unpacklo_epi8(uv, y);
        __m256i p1 = is_yyuv ? _mm256_unpackhi_epi16(y, uv) : _mm256_unpackhi_epi8(uv, y);
        __m256i o0 = _mm256_permute2x128_si256(p0, p1, 0x20);
        __m256i o1 = _mm256_permute2x128_si256(p0, p1, 0x31);
        _mm256_storeu_si256((__m256i*)d, o0);
        _mm256_storeu_si256((__m256i*)(d + 32), o1);
        yp += 32; cbp += 16; crp += 16; d += 64;
    }
    for (; p + 8 <= pairs; p += 8) {
        __m128i y = _mm_loadu_si128((const __m128i*)yp);
        __m128i u = _mm_loadl_epi64((const __m128i*)cbp);
        __m128i v = _mm_loadl_epi64((const __m128i*)crp);
        __m128i uv = _mm_unpacklo_epi8(u, v);
        __m128i o0 = is_yyuv ? _mm_unpacklo_epi16(y, uv) : _mm_unpacklo_epi8(uv, y);
        __m128i o1 = is_yyuv ? _mm_unpackhi_epi16(y, uv) : _mm_unpackhi_epi8(uv, y);
        _mm_storeu_si128((__m128i*)d, o0);
        _mm_storeu_si128((__m128i*)(d + 16), o1);
        yp += 16; cbp += 8; crp += 8; d += 32;
    }
    for (; p < pairs; ++p) {
        store_422_pair(d, yp[0], yp[1], cbp[0], crp[0], is_yyuv);
        yp += 2; cbp += 1; crp += 1; d += 4;
    }
}

static void pack_yuv_planes_row_sse2(
    const uint8_t* yp, const uint8_t* cbp, const uint8_t* crp,
    int32_t pairs, uint8_t* d, int is_yyuv
) {
    int32_t p = 0;
    for (; p + 8 <= pairs; p += 8) {
        __m128i y = _mm_loadu_si128((const __m128i*)yp);
        __m128i u = _mm_loadl_epi64((const __m128i*)cbp);
        __m128i v = _mm_loadl_epi64((const __m128i*)crp);
        __m128i uv = _mm_unpacklo_epi8(u, v);
        __m128i o0 = is_yyuv ? _mm_unpacklo_epi16(y, uv) : _mm_unpacklo_epi8(uv, y);
        __m128i o1 = is_yyuv ? _mm_unpackhi_epi16(y, uv) : _mm_unpackhi_epi8(uv, y);
        _mm_storeu_si128((__m128i*)d, o0);
        _mm_storeu_si128((__m128i*)(d + 16), o1);
        yp += 16; cbp += 8; crp += 8; d += 32;
    }
    for (; p < pairs; ++p) {
        store_422_pair(d, yp[0], yp[1], cbp[0], crp[0], is_yyuv);
        yp += 2; cbp += 1; crp += 1; d += 4;
    }
}
#endif

static void pack_yuv_planes_row_to_422(
    const uint8_t* y_row, const uint8_t* cb_row, const uint8_t* cr_row,
    int32_t x_start, int32_t out_w, int32_t aligned_w,
    uint8_t* dst_row, int is_yyuv
) {
    int32_t pairs = out_w >> 1;
    const uint8_t* yp = y_row + x_start;
    const uint8_t* cbp = cb_row + (x_start >> 1);
    const uint8_t* crp = cr_row + (x_start >> 1);
#if defined(__x86_64__) || defined(_M_X64)
    if (g_rt.simd_caps & FUJI_CODEC_CAP_SIMD_AVX2) {
        pack_yuv_planes_row_avx2(yp, cbp, crp, pairs, dst_row, is_yyuv);
    } else {
        pack_yuv_planes_row_sse2(yp, cbp, crp, pairs, dst_row, is_yyuv);
    }
#else
    uint8_t* d = dst_row;
    for (int32_t p = 0; p < pairs; ++p) {
        store_422_pair(d, yp[0], yp[1], cbp[0], crp[0], is_yyuv);
        yp += 2; cbp += 1; crp += 1; d += 4;
    }
#endif
    if (out_w & 1) {
        int32_t lx = x_start + out_w - 1;
        store_422_pair(dst_row + pairs * 4, y_row[lx], 0, cb_row[lx >> 1], cr_row[lx >> 1], is_yyuv);
        pairs++;
    }
    if (aligned_w > pairs * 2) {
        fill_neutral_422_span(dst_row + pairs * 4, (aligned_w - pairs * 2) >> 1, is_yyuv);
    }
}

static void pack_ycbcr_scanline_to_422(
    const uint8_t* src_ycc, int32_t src_w,
    int32_t x_start, int32_t x_step, int32_t out_w, int32_t aligned_w,
    uint8_t* dst_row, int is_yyuv
) {
    if (x_step == 1 && x_start >= 0 && x_start + out_w <= src_w) {
        int32_t pairs = out_w >> 1;
        const uint8_t* s = src_ycc + (size_t)x_start * 3u;
        uint8_t* d = dst_row;
#if defined(__x86_64__) || defined(_M_X64)
        if (g_rt.simd_caps & FUJI_CODEC_CAP_SIMD_AVX2) {
            pack_ycbcr_row_step1_avx2(s, pairs, d, is_yyuv);
            d += (size_t)pairs * 4u;
        } else
#endif
        {
            for (int32_t p = 0; p < pairs; ++p) {
                uint8_t y0  = s[0], cb0 = s[1], cr0 = s[2];
                uint8_t y1  = s[3], cb1 = s[4], cr1 = s[5];
                uint8_t u = (uint8_t)(((int32_t)cb0 + (int32_t)cb1 + 1) >> 1);
                uint8_t v = (uint8_t)(((int32_t)cr0 + (int32_t)cr1 + 1) >> 1);
                store_422_pair(d, y0, y1, u, v, is_yyuv);
                s += 6;
                d += 4;
            }
        }
        if (out_w & 1) {
            int32_t idx = (x_start + out_w - 1) * 3;
            store_422_pair(d, src_ycc[idx + 0], 0, src_ycc[idx + 1], src_ycc[idx + 2], is_yyuv);
            pairs++;
        }
        if (aligned_w > pairs * 2) {
            fill_neutral_422_span(dst_row + pairs * 4, (aligned_w - pairs * 2) >> 1, is_yyuv);
        }
        return;
    }

    int32_t pairs = out_w >> 1;
    uint8_t* d = dst_row;
    for (int32_t p = 0; p < pairs; ++p) {
        int32_t sx0 = clamp_i32(x_start + (p * 2) * x_step, 0, src_w - 1) * 3;
        int32_t sx1 = clamp_i32(x_start + (p * 2 + 1) * x_step, 0, src_w - 1) * 3;
        uint8_t u = (uint8_t)(((int32_t)src_ycc[sx0 + 1] + (int32_t)src_ycc[sx1 + 1] + 1) >> 1);
        uint8_t v = (uint8_t)(((int32_t)src_ycc[sx0 + 2] + (int32_t)src_ycc[sx1 + 2] + 1) >> 1);
        store_422_pair(d, src_ycc[sx0], src_ycc[sx1], u, v, is_yyuv);
        d += 4;
    }
    if (out_w & 1) {
        int32_t sx = clamp_i32(x_start + (out_w - 1) * x_step, 0, src_w - 1) * 3;
        store_422_pair(d, src_ycc[sx], 0, src_ycc[sx + 1], src_ycc[sx + 2], is_yyuv);
        pairs++;
    }
    if (aligned_w > pairs * 2) {
        fill_neutral_422_span(dst_row + pairs * 4, (aligned_w - pairs * 2) >> 1, is_yyuv);
    }
}

static void pack_gray_scanline_to_422(
    const uint8_t* src_gray, int32_t src_w,
    int32_t x_start, int32_t x_step, int32_t out_w, int32_t aligned_w,
    uint8_t* dst_row, int is_yyuv
) {
    int32_t pairs = out_w >> 1;
    uint8_t* d = dst_row;
    for (int32_t p = 0; p < pairs; ++p) {
        int32_t sx0 = clamp_i32(x_start + (p * 2) * x_step, 0, src_w - 1);
        int32_t sx1 = clamp_i32(x_start + (p * 2 + 1) * x_step, 0, src_w - 1);
        store_422_pair(d, src_gray[sx0], src_gray[sx1], 0x80, 0x80, is_yyuv);
        d += 4;
    }
    if (out_w & 1) {
        int32_t sx = clamp_i32(x_start + (out_w - 1) * x_step, 0, src_w - 1);
        store_422_pair(d, src_gray[sx], 0, 0x80, 0x80, is_yyuv);
        pairs++;
    }
    if (aligned_w > pairs * 2) {
        fill_neutral_422_span(dst_row + pairs * 4, (aligned_w - pairs * 2) >> 1, is_yyuv);
    }
}

static void pack_rgb_scanline_to_422(
    const uint8_t* src_rgb, int32_t src_w,
    int32_t x_start, int32_t x_step, int32_t out_w, int32_t aligned_w,
    uint8_t* dst_row, int is_yyuv
) {
    int32_t pairs = out_w >> 1;
    uint8_t* d = dst_row;
    for (int32_t p = 0; p < pairs; ++p) {
        int32_t sx0 = clamp_i32(x_start + (p * 2) * x_step, 0, src_w - 1) * 3;
        int32_t sx1 = clamp_i32(x_start + (p * 2 + 1) * x_step, 0, src_w - 1) * 3;
        rgb_pair_to_422(
            src_rgb[sx0], src_rgb[sx0 + 1], src_rgb[sx0 + 2],
            src_rgb[sx1], src_rgb[sx1 + 1], src_rgb[sx1 + 2],
            d, is_yyuv
        );
        d += 4;
    }
    if (out_w & 1) {
        int32_t sx = clamp_i32(x_start + (out_w - 1) * x_step, 0, src_w - 1) * 3;
        rgb_pair_to_422(
            src_rgb[sx], src_rgb[sx + 1], src_rgb[sx + 2],
            src_rgb[sx], src_rgb[sx + 1], src_rgb[sx + 2],
            d, is_yyuv
        );
        if (is_yyuv) d[1] = 0; else d[3] = 0;
        pairs++;
    }
    if (aligned_w > pairs * 2) {
        fill_neutral_422_span(dst_row + pairs * 4, (aligned_w - pairs * 2) >> 1, is_yyuv);
    }
}

FUJI_CODEC_EXPORT int32_t fuji_jpeg_probe_header(
    const uint8_t* src_jpeg,
    int32_t src_jpeg_len,
    int32_t downscale_shift,
    int32_t crop_enabled,
    int32_t crop_x0,
    int32_t crop_x1,
    int32_t crop_y0,
    int32_t crop_y1,
    int32_t* out_meta
) {
    if (!src_jpeg || src_jpeg_len < 4 || !out_meta) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }
    ensure_runtime_init();

    int32_t src_w = 0, src_h = 0, is_420 = 0;

    if (g_rt.has_libjpeg8) {
        struct fj_jpeg_decompress_struct dinfo;
        struct fj_err_ctx jerr;
        memset(&dinfo, 0, sizeof(dinfo));
        dinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;

        if (setjmp(jerr.env) != 0) {
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_CODEC;
        }
        g_rt.create_decompress(&dinfo, FJ_JPEG_LIB_VERSION, sizeof(dinfo));
        g_rt.mem_src(&dinfo, src_jpeg, (unsigned long)src_jpeg_len);
        if (g_rt.read_header(&dinfo, 1) != 1) {
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_CODEC;
        }
        src_w = (int32_t)dinfo.image_width;
        src_h = (int32_t)dinfo.image_height;
        is_420 = (dinfo.num_components >= 3 && dinfo.comp_info != NULL &&
                  dinfo.comp_info[0].v_samp_factor > dinfo.comp_info[1].v_samp_factor) ? 1 : 0;
        g_rt.destroy_decompress(&dinfo);
    } else if (g_rt.has_libjpeg62) {
        struct fj62_jpeg_decompress_struct dinfo;
        struct fj_err_ctx jerr;
        memset(&dinfo, 0, sizeof(dinfo));
        dinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;

        if (setjmp(jerr.env) != 0) {
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_CODEC;
        }
        g_rt.create_decompress(&dinfo, FJ_JPEG_LIB_VERSION_62, sizeof(dinfo));
        g_rt.mem_src(&dinfo, src_jpeg, (unsigned long)src_jpeg_len);
        if (g_rt.read_header(&dinfo, 1) != 1) {
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_CODEC;
        }
        src_w = (int32_t)dinfo.image_width;
        src_h = (int32_t)dinfo.image_height;
        is_420 = (dinfo.num_components >= 3 && dinfo.comp_info != NULL &&
                  dinfo.comp_info[0].v_samp_factor > dinfo.comp_info[1].v_samp_factor) ? 1 : 0;
        g_rt.destroy_decompress(&dinfo);
    } else if (g_rt.has_turbojpeg) {
        tjhandle tj = g_rt.tj_init_decompress();
        if (!tj) return FUJI_CODEC_ERR_CODEC;
        int w = 0, h = 0, subsamp = 0, colorspace = 0;
        int rc = g_rt.tj_decompress_header3(tj, src_jpeg, (unsigned long)src_jpeg_len, &w, &h, &subsamp, &colorspace);
        g_rt.tj_destroy(tj);
        if (rc != 0 || w <= 0 || h <= 0) return FUJI_CODEC_ERR_CODEC;
        src_w = w;
        src_h = h;
        is_420 = (subsamp == FJ_TJSAMP_420) ? 1 : 0;
    } else {
        return FUJI_CODEC_ERR_NO_BACKEND;
    }

    if (src_w <= 0 || src_h <= 0) return FUJI_CODEC_ERR_CODEC;

    int32_t out_w, out_h, stride;
    int64_t total_bytes;
    if (!compute_decode_geometry(
        src_w, src_h, is_420, downscale_shift, crop_enabled, crop_x0, crop_x1, crop_y0, crop_y1,
        NULL, NULL, NULL, &out_w, &out_h, NULL, NULL, &stride, &total_bytes
    )) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }
    if (total_bytes <= 0 || total_bytes > (int64_t)INT32_MAX) {
        return FUJI_CODEC_ERR_OVERFLOW;
    }

    out_meta[0] = src_w;
    out_meta[1] = src_h;
    out_meta[2] = out_w;
    out_meta[3] = out_h;
    out_meta[4] = stride;
    out_meta[5] = (int32_t)total_bytes;
    out_meta[6] = is_420;
    return 0;
}

static int32_t jpeg_decode_to_422_single_libjpeg8(
    const uint8_t* src_jpeg,
    int32_t src_jpeg_len,
    int32_t downscale_shift,
    int32_t crop_enabled,
    int32_t crop_x0,
    int32_t crop_x1,
    int32_t crop_y0,
    int32_t crop_y1,
    uint8_t* dst_422,
    int32_t dst_capacity,
    int32_t* out_meta,
    int is_yyuv
);

typedef struct {
    const uint8_t* src_jpeg;
    int32_t sos_end;
    int32_t sof0_pos;
    int32_t src_w;
    int32_t src_h;
    int32_t rows_per_iv;
    int32_t num_ivs;
    int32_t scale_factor;
    int32_t downscale_shift;
    int32_t stride;
    int32_t is_yyuv;
    int32_t n_threads;
    const int32_t* iv_starts;
    const int32_t* iv_ends;
    uint8_t* dst_422;
    int32_t dst_capacity;
    int32_t errors[LSRAW_MAX_THREADS];
} fj_dri_dec_job_t;

static void fj_dri_dec_worker(void* ctx, int32_t tid) {
    fj_dri_dec_job_t* job = (fj_dri_dec_job_t*)ctx;
    int32_t iv0 = (int32_t)(((int64_t)tid * job->num_ivs) / job->n_threads);
    int32_t iv1 = (int32_t)(((int64_t)(tid + 1) * job->num_ivs) / job->n_threads);
    if (iv0 >= iv1) return;

    int32_t y_src_start = iv0 * job->rows_per_iv;
    int32_t y_src_end = iv1 * job->rows_per_iv;
    if (y_src_end > job->src_h) y_src_end = job->src_h;
    int32_t chunk_src_h = y_src_end - y_src_start;
    if (chunk_src_h <= 0) return;

    int32_t scan_start = job->iv_starts[iv0];
    int32_t scan_end = job->iv_ends[iv1 - 1];
    int32_t scan_len = scan_end - scan_start;
    if (scan_len <= 0) { job->errors[tid] = 1; return; }

    size_t chunk_len = (size_t)job->sos_end + (size_t)scan_len + 2u;
    uint8_t* chunk_buf = (uint8_t*)malloc(chunk_len);
    if (!chunk_buf) { job->errors[tid] = 1; return; }

    memcpy(chunk_buf, job->src_jpeg, (size_t)job->sos_end);
    /* Patch SOF0 height to exact chunk_src_h */
    chunk_buf[job->sof0_pos + 5] = (uint8_t)((chunk_src_h >> 8) & 0xFF);
    chunk_buf[job->sof0_pos + 6] = (uint8_t)(chunk_src_h & 0xFF);

    memcpy(chunk_buf + job->sos_end, job->src_jpeg + scan_start, (size_t)scan_len);
    /* Renumber internal RST markers inside this chunk starting at RST0 (0xFFD0) */
    for (int32_t k = iv0; k < iv1 - 1; ++k) {
        int32_t rel = job->iv_ends[k] - scan_start;
        if (rel >= 0 && rel + 1 < scan_len && chunk_buf[job->sos_end + rel] == 0xFFu) {
            chunk_buf[job->sos_end + rel + 1] = (uint8_t)(0xD0u + ((uint32_t)(k - iv0) & 7u));
        }
    }
    chunk_buf[job->sos_end + scan_len]     = 0xFFu;
    chunk_buf[job->sos_end + scan_len + 1] = 0xD9u;

    int32_t dst_y0 = y_src_start / job->scale_factor;
    size_t dst_off = (size_t)dst_y0 * (size_t)job->stride;
    int32_t rc = jpeg_decode_to_422_single_libjpeg8(
        chunk_buf, (int32_t)chunk_len, job->downscale_shift,
        0, 0, 0, 0, 0,
        job->dst_422 + dst_off, (int32_t)((size_t)job->dst_capacity - dst_off),
        NULL, job->is_yyuv
    );
    free(chunk_buf);
    if (rc < 0) job->errors[tid] = 1;
}

static int32_t try_jpeg_decode_dri_mt(
    const uint8_t* src_jpeg,
    int32_t src_jpeg_len,
    int32_t downscale_shift,
    uint8_t* dst_422,
    int32_t dst_capacity,
    int32_t* out_meta,
    int is_yyuv
) {
    if (!g_rt.has_libjpeg8 || src_jpeg_len < 64 || src_jpeg[0] != 0xFFu || src_jpeg[1] != 0xD8u) {
        return 0;
    }
    int32_t n_threads = fuji_codec_default_threads();
    if (n_threads < 2) return 0;
    if (n_threads > LSRAW_MAX_THREADS) n_threads = LSRAW_MAX_THREADS;

    int32_t sof0_pos = -1, dri_val = 0, sos_end = -1;
    int32_t src_w = 0, src_h = 0, h0 = 0, v0 = 0, is_420 = 0;
    int32_t pos = 2;
    while (pos + 4 <= src_jpeg_len) {
        if (src_jpeg[pos] != 0xFFu) return 0;
        while (pos < src_jpeg_len && src_jpeg[pos] == 0xFFu) pos++;
        if (pos >= src_jpeg_len) return 0;
        uint8_t m = src_jpeg[pos++];
        if (m == 0xD9u) return 0;
        if (m == 0x01u || (m >= 0xD0u && m <= 0xD8u)) continue;
        if (pos + 2 > src_jpeg_len) return 0;
        int32_t seg_len = ((int32_t)src_jpeg[pos] << 8) | (int32_t)src_jpeg[pos + 1];
        if (seg_len < 2 || pos + seg_len > src_jpeg_len) return 0;
        if (m == 0xC0u) {
            if (sof0_pos >= 0 || seg_len < 17) return 0;
            if (src_jpeg[pos + 2] != 8u || src_jpeg[pos + 7] != 3u) return 0;
            src_h = ((int32_t)src_jpeg[pos + 3] << 8) | (int32_t)src_jpeg[pos + 4];
            src_w = ((int32_t)src_jpeg[pos + 5] << 8) | (int32_t)src_jpeg[pos + 6];
            int32_t samp0 = src_jpeg[pos + 9];
            int32_t samp1 = src_jpeg[pos + 12];
            int32_t samp2 = src_jpeg[pos + 15];
            h0 = samp0 >> 4; v0 = samp0 & 0xF;
            if (h0 != 2 || (v0 != 1 && v0 != 2) || samp1 != 0x11 || samp2 != 0x11) return 0;
            is_420 = (v0 == 2) ? 1 : 0;
            sof0_pos = pos - 2;
        } else if (m == 0xC1u || m == 0xC2u || m == 0xC3u || m == 0xC9u || m == 0xCAu) {
            return 0; /* non-baseline */
        } else if (m == 0xDDu) {
            if (seg_len != 4) return 0;
            dri_val = ((int32_t)src_jpeg[pos + 2] << 8) | (int32_t)src_jpeg[pos + 3];
        } else if (m == 0xDAu) {
            sos_end = pos + seg_len;
            break;
        }
        pos += seg_len;
    }

    if (sof0_pos < 0 || dri_val <= 0 || sos_end < 0 || src_w <= 0 || src_h <= 0) return 0;
    if ((int64_t)src_w * (int64_t)src_h < 262144LL) return 0;

    int32_t rx0, ry0, scale_factor, out_w, out_h, aligned_w, aligned_h, stride;
    int64_t total_bytes;
    if (!compute_decode_geometry(
            src_w, src_h, is_420, downscale_shift, 0, 0, 0, 0, 0,
            &rx0, &ry0, &scale_factor, &out_w, &out_h, &aligned_w, &aligned_h, &stride, &total_bytes)) {
        return 0;
    }
    if (out_meta) {
        out_meta[0] = out_w; out_meta[1] = out_h; out_meta[2] = stride;
        out_meta[3] = (total_bytes <= (int64_t)INT32_MAX) ? (int32_t)total_bytes : INT32_MAX;
        out_meta[4] = is_420;
    }
    if (total_bytes <= 0 || total_bytes > (int64_t)dst_capacity) return FUJI_CODEC_ERR_OVERFLOW;

    int32_t mcu_w = h0 * 8;
    int32_t mcu_h = v0 * 8;
    int32_t mcu_cols = (src_w + mcu_w - 1) / mcu_w;
    if (mcu_cols <= 0 || (dri_val % mcu_cols) != 0) return 0;
    int32_t rows_per_iv = (dri_val / mcu_cols) * mcu_h;
    if (rows_per_iv <= 0 || (rows_per_iv % scale_factor) != 0) return 0;
    int32_t expected_ivs = (src_h + rows_per_iv - 1) / rows_per_iv;
    if (expected_ivs < 2 || expected_ivs > 2048) return 0;

    int32_t iv_starts[2048], iv_ends[2048];
    int32_t cur_iv = 0;
    iv_starts[0] = sos_end;
    const uint8_t* p = src_jpeg + sos_end;
    const uint8_t* end = src_jpeg + src_jpeg_len;
    int found_eoi = 0;
    while (p < end) {
        const uint8_t* ff = (const uint8_t*)memchr(p, 0xFF, (size_t)(end - p));
        if (!ff || ff + 1 >= end) break;
        uint8_t next = ff[1];
        if (next == 0x00u) {
            p = ff + 2;
            continue;
        }
        if (next >= 0xD0u && next <= 0xD7u) {
            if ((int32_t)(next - 0xD0u) != (cur_iv & 7) || cur_iv + 1 >= expected_ivs) return 0;
            iv_ends[cur_iv] = (int32_t)(ff - src_jpeg);
            cur_iv++;
            iv_starts[cur_iv] = (int32_t)(ff + 2 - src_jpeg);
            p = ff + 2;
            continue;
        }
        if (next == 0xD9u) {
            iv_ends[cur_iv] = (int32_t)(ff - src_jpeg);
            found_eoi = 1;
            break;
        }
        if (next == 0xFFu) {
            p = ff + 1;
            continue;
        }
        return 0;
    }
    if (!found_eoi || cur_iv + 1 != expected_ivs) return 0;

    if (n_threads > expected_ivs) n_threads = expected_ivs;
    fj_dri_dec_job_t job;
    memset(&job, 0, sizeof(job));
    job.src_jpeg = src_jpeg;
    job.sos_end = sos_end;
    job.sof0_pos = sof0_pos;
    job.src_w = src_w;
    job.src_h = src_h;
    job.rows_per_iv = rows_per_iv;
    job.num_ivs = expected_ivs;
    job.scale_factor = scale_factor;
    job.downscale_shift = downscale_shift;
    job.stride = stride;
    job.is_yyuv = is_yyuv;
    job.n_threads = n_threads;
    job.iv_starts = iv_starts;
    job.iv_ends = iv_ends;
    job.dst_422 = dst_422;
    job.dst_capacity = dst_capacity;

    fj_jpeg_pool_run_locked(n_threads, fj_dri_dec_worker, &job);
    for (int32_t t = 0; t < n_threads; ++t) {
        if (job.errors[t]) return 0; /* fall back safely to single-threaded libjpeg8 */
    }
    for (int32_t y = out_h; y < aligned_h; ++y) {
        fill_neutral_422_span(dst_422 + (size_t)y * (size_t)stride, aligned_w >> 1, is_yyuv);
    }
    return (int32_t)total_bytes;
}

static int32_t jpeg_decode_to_422_single_libjpeg8(
    const uint8_t* src_jpeg,
    int32_t src_jpeg_len,
    int32_t downscale_shift,
    int32_t crop_enabled,
    int32_t crop_x0,
    int32_t crop_x1,
    int32_t crop_y0,
    int32_t crop_y1,
    uint8_t* dst_422,
    int32_t dst_capacity,
    int32_t* out_meta,
    int is_yyuv
) {
    struct fj_jpeg_decompress_struct dinfo;
    struct fj_err_ctx jerr;
    uint8_t* volatile scanline = NULL;
    memset(&dinfo, 0, sizeof(dinfo));
    dinfo.err = g_rt.std_error(&jerr.pub);
    jerr.pub.error_exit = fj_jpeg_error_exit;
    jerr.pub.emit_message = fj_jpeg_emit_message;

    if (setjmp(jerr.env) != 0) {
        free(scanline);
        g_rt.destroy_decompress(&dinfo);
        return FUJI_CODEC_ERR_CODEC;
    }

    g_rt.create_decompress(&dinfo, FJ_JPEG_LIB_VERSION, sizeof(dinfo));
    g_rt.mem_src(&dinfo, src_jpeg, (unsigned long)src_jpeg_len);
    if (g_rt.read_header(&dinfo, 1) != 1) {
        g_rt.destroy_decompress(&dinfo);
        return FUJI_CODEC_ERR_CODEC;
    }

    int32_t src_w = (int32_t)dinfo.image_width;
    int32_t src_h = (int32_t)dinfo.image_height;
    int32_t is_420 = (dinfo.num_components >= 3 && dinfo.comp_info != NULL &&
                      dinfo.comp_info[0].v_samp_factor > dinfo.comp_info[1].v_samp_factor) ? 1 : 0;

    int32_t rx0, ry0, scale_factor, out_w, out_h, aligned_w, aligned_h, stride;
    int64_t total_bytes;
    if (!compute_decode_geometry(
        src_w, src_h, is_420, downscale_shift, crop_enabled, crop_x0, crop_x1, crop_y0, crop_y1,
        &rx0, &ry0, &scale_factor, &out_w, &out_h, &aligned_w, &aligned_h, &stride, &total_bytes
    )) {
        g_rt.destroy_decompress(&dinfo);
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }

    if (out_meta) {
        out_meta[0] = out_w;
        out_meta[1] = out_h;
        out_meta[2] = stride;
        out_meta[3] = (total_bytes <= (int64_t)INT32_MAX) ? (int32_t)total_bytes : INT32_MAX;
        out_meta[4] = is_420;
    }
    if (total_bytes <= 0 || total_bytes > (int64_t)dst_capacity) {
        g_rt.destroy_decompress(&dinfo);
        return FUJI_CODEC_ERR_OVERFLOW;
    }

    int mode = 0;
    if (dinfo.jpeg_color_space == FJ_JCS_YCbCr) {
        dinfo.out_color_space = FJ_JCS_YCbCr;
        mode = 0;
    } else if (dinfo.jpeg_color_space == FJ_JCS_GRAYSCALE) {
        dinfo.out_color_space = FJ_JCS_GRAYSCALE;
        mode = 1;
    } else {
        dinfo.out_color_space = FJ_JCS_RGB;
        mode = 2;
    }
    dinfo.dct_method = FJ_JDCT_ISLOW;
    dinfo.do_fancy_upsampling = 0;

    int32_t x_start = rx0;
    int32_t y_start = ry0;
    int32_t step    = scale_factor;
    if (scale_factor > 1 && (!crop_enabled || ((rx0 % scale_factor) == 0 && (ry0 % scale_factor) == 0))) {
        dinfo.scale_num   = 1;
        dinfo.scale_denom = (unsigned int)scale_factor;
        x_start = rx0 / scale_factor;
        y_start = ry0 / scale_factor;
        step    = 1;
    }

    int use_raw_planar = 0;
    if (g_rt.read_raw_data && mode == 0 && scale_factor == 1 && (rx0 & 1) == 0 &&
        dinfo.num_components == 3 && dinfo.comp_info != NULL &&
        dinfo.comp_info[0].h_samp_factor == 2 &&
        (dinfo.comp_info[0].v_samp_factor == 1 || dinfo.comp_info[0].v_samp_factor == 2) &&
        dinfo.comp_info[1].h_samp_factor == 1 && dinfo.comp_info[1].v_samp_factor == 1 &&
        dinfo.comp_info[2].h_samp_factor == 1 && dinfo.comp_info[2].v_samp_factor == 1) {
        dinfo.raw_data_out = 1;
        use_raw_planar = 1;
    }

    g_rt.start_decompress(&dinfo);

    int32_t dec_w = (int32_t)dinfo.output_width;
    int32_t dec_h = (int32_t)dinfo.output_height;
    int32_t comps = dinfo.output_components;

    int32_t target_y = 0;
    if (use_raw_planar) {
        int32_t v0 = dinfo.comp_info[0].v_samp_factor;
        int32_t imcu_h = v0 * 8;
        size_t y_buf_w = (size_t)((dec_w + 15) & ~15);
        size_t c_buf_w = (size_t)((((dec_w + 1) >> 1) + 7) & ~7);
        size_t y_plane_sz = y_buf_w * (size_t)imcu_h;
        size_t c_plane_sz = c_buf_w * 8u;
        scanline = (uint8_t*)malloc(y_plane_sz + 2u * c_plane_sz);
        if (!scanline) {
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_CODEC;
        }
        fj_JSAMPROW y_rows[16], cb_rows[8], cr_rows[8];
        uint8_t* cb_base = scanline + y_plane_sz;
        uint8_t* cr_base = cb_base + c_plane_sz;
        for (int32_t i = 0; i < imcu_h; ++i) y_rows[i] = scanline + (size_t)i * y_buf_w;
        for (int32_t i = 0; i < 8; ++i) {
            cb_rows[i] = cb_base + (size_t)i * c_buf_w;
            cr_rows[i] = cr_base + (size_t)i * c_buf_w;
        }
        fj_JSAMPARRAY planes[3] = { y_rows, cb_rows, cr_rows };
        while ((int32_t)dinfo.output_scanline < dec_h && target_y < out_h) {
            int32_t cur_base_y = (int32_t)dinfo.output_scanline;
            fj_JDIMENSION got = g_rt.read_raw_data(&dinfo, planes, (fj_JDIMENSION)imcu_h);
            if (got == 0) break;
            int32_t valid = (int32_t)got;
            if (cur_base_y + valid > dec_h) valid = dec_h - cur_base_y;
            for (int32_t bi = 0; bi < valid && target_y < out_h; ++bi) {
                int32_t cur_y = cur_base_y + bi;
                if (cur_y >= ry0) {
                    int32_t cy = (v0 == 2) ? (bi >> 1) : bi;
                    uint8_t* dst_row = dst_422 + (size_t)target_y * (size_t)stride;
                    pack_yuv_planes_row_to_422(y_rows[bi], cb_rows[cy], cr_rows[cy], rx0, out_w, aligned_w, dst_row, is_yyuv);
                    target_y++;
                }
            }
        }
    } else {
        const int32_t batch_cap = 16;
        size_t row_bytes = (size_t)dec_w * (size_t)comps;
        scanline = (uint8_t*)malloc(row_bytes * (size_t)batch_cap);
        if (!scanline) {
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_CODEC;
        }
        fj_JSAMPROW row_ptrs[16];
        for (int32_t i = 0; i < batch_cap; ++i) {
            row_ptrs[i] = scanline + (size_t)i * row_bytes;
        }

        int32_t next_src_y = y_start;
        while ((int32_t)dinfo.output_scanline < dec_h && target_y < out_h) {
            int32_t cur_base_y = (int32_t)dinfo.output_scanline;
            int32_t want = dec_h - cur_base_y;
            if (want > batch_cap) want = batch_cap;
            fj_JDIMENSION got = g_rt.read_scanlines(&dinfo, row_ptrs, (fj_JDIMENSION)want);
            if (got == 0) break;
            for (int32_t bi = 0; bi < (int32_t)got && target_y < out_h; ++bi) {
                int32_t cur_y = cur_base_y + bi;
                const uint8_t* line = row_ptrs[bi];
                while (target_y < out_h && cur_y == next_src_y) {
                    uint8_t* dst_row = dst_422 + (size_t)target_y * (size_t)stride;
                    if (mode == 0) {
                        pack_ycbcr_scanline_to_422(line, dec_w, x_start, step, out_w, aligned_w, dst_row, is_yyuv);
                    } else if (mode == 1) {
                        pack_gray_scanline_to_422(line, dec_w, x_start, step, out_w, aligned_w, dst_row, is_yyuv);
                    } else {
                        pack_rgb_scanline_to_422(line, dec_w, x_start, step, out_w, aligned_w, dst_row, is_yyuv);
                    }
                    target_y++;
                    next_src_y = y_start + target_y * step;
                    if (next_src_y >= dec_h) next_src_y = dec_h - 1;
                }
            }
        }
    }

    if ((int32_t)dinfo.output_scanline >= dec_h) {
        g_rt.finish_decompress(&dinfo);
    }
    g_rt.destroy_decompress(&dinfo);
    free(scanline);

    if (target_y < out_h) {
        return FUJI_CODEC_ERR_CODEC;
    }

    for (int32_t y = out_h; y < aligned_h; ++y) {
        fill_neutral_422_span(dst_422 + (size_t)y * (size_t)stride, aligned_w >> 1, is_yyuv);
    }

    return (int32_t)total_bytes;
}

static int32_t jpeg_decode_to_422(
    const uint8_t* src_jpeg,
    int32_t src_jpeg_len,
    int32_t downscale_shift,
    int32_t crop_enabled,
    int32_t crop_x0,
    int32_t crop_x1,
    int32_t crop_y0,
    int32_t crop_y1,
    uint8_t* dst_422,
    int32_t dst_capacity,
    int32_t* out_meta,
    int is_yyuv
) {
    if (!src_jpeg || src_jpeg_len < 4 || !dst_422 || dst_capacity <= 0) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }
    ensure_runtime_init();

    if (g_rt.has_libjpeg8) {
        if (!crop_enabled) {
            int32_t mt_rc = try_jpeg_decode_dri_mt(
                src_jpeg, src_jpeg_len, downscale_shift, dst_422, dst_capacity, out_meta, is_yyuv
            );
            if (mt_rc != 0) return mt_rc;
        }
        return jpeg_decode_to_422_single_libjpeg8(
            src_jpeg, src_jpeg_len, downscale_shift, crop_enabled,
            crop_x0, crop_x1, crop_y0, crop_y1, dst_422, dst_capacity, out_meta, is_yyuv
        );
    }

    if (g_rt.has_libjpeg62) {
        struct fj62_jpeg_decompress_struct dinfo;
        struct fj_err_ctx jerr;
        uint8_t* volatile scanline = NULL;
        memset(&dinfo, 0, sizeof(dinfo));
        dinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;

        if (setjmp(jerr.env) != 0) {
            free(scanline);
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_CODEC;
        }

        g_rt.create_decompress(&dinfo, FJ_JPEG_LIB_VERSION_62, sizeof(dinfo));
        g_rt.mem_src(&dinfo, src_jpeg, (unsigned long)src_jpeg_len);
        if (g_rt.read_header(&dinfo, 1) != 1) {
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_CODEC;
        }

        int32_t src_w = (int32_t)dinfo.image_width;
        int32_t src_h = (int32_t)dinfo.image_height;
        int32_t is_420 = (dinfo.num_components >= 3 && dinfo.comp_info != NULL &&
                          dinfo.comp_info[0].v_samp_factor > dinfo.comp_info[1].v_samp_factor) ? 1 : 0;

        int32_t rx0, ry0, scale_factor, out_w, out_h, aligned_w, aligned_h, stride;
        int64_t total_bytes;
        if (!compute_decode_geometry(
            src_w, src_h, is_420, downscale_shift, crop_enabled, crop_x0, crop_x1, crop_y0, crop_y1,
            &rx0, &ry0, &scale_factor, &out_w, &out_h, &aligned_w, &aligned_h, &stride, &total_bytes
        )) {
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_INVALID_ARGS;
        }

        if (out_meta) {
            out_meta[0] = out_w;
            out_meta[1] = out_h;
            out_meta[2] = stride;
            out_meta[3] = (total_bytes <= (int64_t)INT32_MAX) ? (int32_t)total_bytes : INT32_MAX;
            out_meta[4] = is_420;
        }
        if (total_bytes <= 0 || total_bytes > (int64_t)dst_capacity) {
            g_rt.destroy_decompress(&dinfo);
            return FUJI_CODEC_ERR_OVERFLOW;
        }

        int mode = 0;
        if (dinfo.jpeg_color_space == FJ_JCS_YCbCr) {
            dinfo.out_color_space = FJ_JCS_YCbCr;
            mode = 0;
        } else if (dinfo.jpeg_color_space == FJ_JCS_GRAYSCALE) {
            dinfo.out_color_space = FJ_JCS_GRAYSCALE;
            mode = 1;
        } else {
            dinfo.out_color_space = FJ_JCS_RGB;
            mode = 2;
        }
        dinfo.dct_method = FJ_JDCT_ISLOW;
        dinfo.do_fancy_upsampling = 0;

        int32_t x_start = rx0;
        int32_t y_start = ry0;
        int32_t step    = scale_factor;
        if (scale_factor > 1 && (!crop_enabled || ((rx0 % scale_factor) == 0 && (ry0 % scale_factor) == 0))) {
            dinfo.scale_num   = 1;
            dinfo.scale_denom = (unsigned int)scale_factor;
            x_start = rx0 / scale_factor;
            y_start = ry0 / scale_factor;
            step    = 1;
        }

        /* Use raw_data_out = TRUE planar fastpath for 1:1 4:2:2 / 4:2:0 YCbCr (zero chroma upsampling/interleave!) */
        int use_raw_planar = 0;
        if (g_rt.read_raw_data && mode == 0 && scale_factor == 1 && (rx0 & 1) == 0 &&
            dinfo.num_components == 3 && dinfo.comp_info != NULL &&
            dinfo.comp_info[0].h_samp_factor == 2 &&
            (dinfo.comp_info[0].v_samp_factor == 1 || dinfo.comp_info[0].v_samp_factor == 2) &&
            dinfo.comp_info[1].h_samp_factor == 1 && dinfo.comp_info[1].v_samp_factor == 1 &&
            dinfo.comp_info[2].h_samp_factor == 1 && dinfo.comp_info[2].v_samp_factor == 1) {
            dinfo.raw_data_out = 1;
            use_raw_planar = 1;
        }

        g_rt.start_decompress(&dinfo);

        int32_t dec_w = (int32_t)dinfo.output_width;
        int32_t dec_h = (int32_t)dinfo.output_height;
        int32_t comps = dinfo.output_components;

        int32_t target_y = 0;
        if (use_raw_planar) {
            int32_t v0 = dinfo.comp_info[0].v_samp_factor;
            int32_t imcu_h = v0 * 8;
            size_t y_buf_w = (size_t)((dec_w + 15) & ~15);
            size_t c_buf_w = (size_t)((((dec_w + 1) >> 1) + 7) & ~7);
            size_t y_plane_sz = y_buf_w * (size_t)imcu_h;
            size_t c_plane_sz = c_buf_w * 8u;
            scanline = (uint8_t*)malloc(y_plane_sz + 2u * c_plane_sz);
            if (!scanline) {
                g_rt.destroy_decompress(&dinfo);
                return FUJI_CODEC_ERR_CODEC;
            }
            fj_JSAMPROW y_rows[16], cb_rows[8], cr_rows[8];
            uint8_t* cb_base = scanline + y_plane_sz;
            uint8_t* cr_base = cb_base + c_plane_sz;
            for (int32_t i = 0; i < imcu_h; ++i) y_rows[i] = scanline + (size_t)i * y_buf_w;
            for (int32_t i = 0; i < 8; ++i) {
                cb_rows[i] = cb_base + (size_t)i * c_buf_w;
                cr_rows[i] = cr_base + (size_t)i * c_buf_w;
            }
            fj_JSAMPARRAY planes[3] = { y_rows, cb_rows, cr_rows };
            while ((int32_t)dinfo.output_scanline < dec_h && target_y < out_h) {
                int32_t cur_base_y = (int32_t)dinfo.output_scanline;
                fj_JDIMENSION got = g_rt.read_raw_data(&dinfo, planes, (fj_JDIMENSION)imcu_h);
                if (got == 0) break;
                int32_t valid = (int32_t)got;
                if (cur_base_y + valid > dec_h) valid = dec_h - cur_base_y;
                for (int32_t bi = 0; bi < valid && target_y < out_h; ++bi) {
                    int32_t cur_y = cur_base_y + bi;
                    if (cur_y >= ry0) {
                        int32_t cy = (v0 == 2) ? (bi >> 1) : bi;
                        uint8_t* dst_row = dst_422 + (size_t)target_y * (size_t)stride;
                        pack_yuv_planes_row_to_422(y_rows[bi], cb_rows[cy], cr_rows[cy], rx0, out_w, aligned_w, dst_row, is_yyuv);
                        target_y++;
                    }
                }
            }
        } else {
            const int32_t batch_cap = 16;
            size_t row_bytes = (size_t)dec_w * (size_t)comps;
            scanline = (uint8_t*)malloc(row_bytes * (size_t)batch_cap);
            if (!scanline) {
                g_rt.destroy_decompress(&dinfo);
                return FUJI_CODEC_ERR_CODEC;
            }
            fj_JSAMPROW row_ptrs[16];
            for (int32_t i = 0; i < batch_cap; ++i) {
                row_ptrs[i] = scanline + (size_t)i * row_bytes;
            }

            int32_t next_src_y = y_start;
            while ((int32_t)dinfo.output_scanline < dec_h && target_y < out_h) {
                int32_t cur_base_y = (int32_t)dinfo.output_scanline;
                int32_t want = dec_h - cur_base_y;
                if (want > batch_cap) want = batch_cap;
                fj_JDIMENSION got = g_rt.read_scanlines(&dinfo, row_ptrs, (fj_JDIMENSION)want);
                if (got == 0) break;
                for (int32_t bi = 0; bi < (int32_t)got && target_y < out_h; ++bi) {
                    int32_t cur_y = cur_base_y + bi;
                    const uint8_t* line = row_ptrs[bi];
                    while (target_y < out_h && cur_y == next_src_y) {
                        uint8_t* dst_row = dst_422 + (size_t)target_y * (size_t)stride;
                        if (mode == 0) {
                            pack_ycbcr_scanline_to_422(line, dec_w, x_start, step, out_w, aligned_w, dst_row, is_yyuv);
                        } else if (mode == 1) {
                            pack_gray_scanline_to_422(line, dec_w, x_start, step, out_w, aligned_w, dst_row, is_yyuv);
                        } else {
                            pack_rgb_scanline_to_422(line, dec_w, x_start, step, out_w, aligned_w, dst_row, is_yyuv);
                        }
                        target_y++;
                        next_src_y = y_start + target_y * step;
                        if (next_src_y >= dec_h) next_src_y = dec_h - 1;
                    }
                }
            }
        }

        if ((int32_t)dinfo.output_scanline >= dec_h) {
            g_rt.finish_decompress(&dinfo);
        }
        g_rt.destroy_decompress(&dinfo);
        free(scanline);

        if (target_y < out_h) {
            return FUJI_CODEC_ERR_CODEC;
        }

        for (int32_t y = out_h; y < aligned_h; ++y) {
            fill_neutral_422_span(dst_422 + (size_t)y * (size_t)stride, aligned_w >> 1, is_yyuv);
        }

        return (int32_t)total_bytes;
    }

    if (g_rt.has_turbojpeg) {
        tjhandle tj = g_rt.tj_init_decompress();
        if (!tj) return FUJI_CODEC_ERR_CODEC;
        int w = 0, h = 0, subsamp = 0, colorspace = 0;
        if (g_rt.tj_decompress_header3(tj, src_jpeg, (unsigned long)src_jpeg_len, &w, &h, &subsamp, &colorspace) != 0 ||
            w <= 0 || h <= 0) {
            g_rt.tj_destroy(tj);
            return FUJI_CODEC_ERR_CODEC;
        }
        int32_t is_420 = (subsamp == FJ_TJSAMP_420) ? 1 : 0;
        int32_t rx0, ry0, scale_factor, out_w, out_h, aligned_w, aligned_h, stride;
        int64_t total_bytes;
        if (!compute_decode_geometry(
            w, h, is_420, downscale_shift, crop_enabled, crop_x0, crop_x1, crop_y0, crop_y1,
            &rx0, &ry0, &scale_factor, &out_w, &out_h, &aligned_w, &aligned_h, &stride, &total_bytes
        )) {
            g_rt.tj_destroy(tj);
            return FUJI_CODEC_ERR_INVALID_ARGS;
        }
        if (out_meta) {
            out_meta[0] = out_w;
            out_meta[1] = out_h;
            out_meta[2] = stride;
            out_meta[3] = (total_bytes <= (int64_t)INT32_MAX) ? (int32_t)total_bytes : INT32_MAX;
            out_meta[4] = is_420;
        }
        if (total_bytes <= 0 || total_bytes > (int64_t)dst_capacity) {
            g_rt.tj_destroy(tj);
            return FUJI_CODEC_ERR_OVERFLOW;
        }

        int is_gray = (subsamp == FJ_TJSAMP_GRAY);
        if (!is_gray && g_rt.tj_decompress_to_yuv_planes &&
            (subsamp == FJ_TJSAMP_422 || subsamp == FJ_TJSAMP_420)) {
            int32_t cw = (w + 1) >> 1;
            int32_t ch = (subsamp == FJ_TJSAMP_420) ? ((h + 1) >> 1) : h;
            size_t y_sz = (size_t)w * (size_t)h;
            size_t c_sz = (size_t)cw * (size_t)ch;
            uint8_t* yuv = (uint8_t*)malloc(y_sz + 2u * c_sz);
            if (!yuv) {
                g_rt.tj_destroy(tj);
                return FUJI_CODEC_ERR_CODEC;
            }
            unsigned char* planes[3] = { yuv, yuv + y_sz, yuv + y_sz + c_sz };
            int strides[3] = { w, cw, cw };
            int rc = g_rt.tj_decompress_to_yuv_planes(
                tj, src_jpeg, (unsigned long)src_jpeg_len, planes, w, strides, h, 0
            );
            g_rt.tj_destroy(tj);
            if (rc != 0) {
                free(yuv);
                return FUJI_CODEC_ERR_CODEC;
            }
            for (int32_t y = 0; y < out_h; ++y) {
                int32_t sy = clamp_i32(ry0 + y * scale_factor, 0, h - 1);
                int32_t cy = (subsamp == FJ_TJSAMP_420) ? (sy >> 1) : sy;
                const uint8_t* y_row  = planes[0] + (size_t)sy * (size_t)w;
                const uint8_t* cb_row = planes[1] + (size_t)cy * (size_t)cw;
                const uint8_t* cr_row = planes[2] + (size_t)cy * (size_t)cw;
                uint8_t* dst_row = dst_422 + (size_t)y * (size_t)stride;
                if (scale_factor == 1 && (rx0 & 1) == 0) {
                    pack_yuv_planes_row_to_422(y_row, cb_row, cr_row, rx0, out_w, aligned_w, dst_row, is_yyuv);
                } else {
                    int32_t pairs = out_w >> 1;
                    uint8_t* d = dst_row;
                    for (int32_t p = 0; p < pairs; ++p) {
                        int32_t sx0 = clamp_i32(rx0 + (p * 2) * scale_factor, 0, w - 1);
                        int32_t sx1 = clamp_i32(rx0 + (p * 2 + 1) * scale_factor, 0, w - 1);
                        uint8_t u = (uint8_t)(((int32_t)cb_row[sx0 >> 1] + (int32_t)cb_row[sx1 >> 1] + 1) >> 1);
                        uint8_t v = (uint8_t)(((int32_t)cr_row[sx0 >> 1] + (int32_t)cr_row[sx1 >> 1] + 1) >> 1);
                        store_422_pair(d, y_row[sx0], y_row[sx1], u, v, is_yyuv);
                        d += 4;
                    }
                    if (out_w & 1) {
                        int32_t sx = clamp_i32(rx0 + (out_w - 1) * scale_factor, 0, w - 1);
                        store_422_pair(d, y_row[sx], 0, cb_row[sx >> 1], cr_row[sx >> 1], is_yyuv);
                        pairs++;
                    }
                    if (aligned_w > pairs * 2) {
                        fill_neutral_422_span(dst_row + pairs * 4, (aligned_w - pairs * 2) >> 1, is_yyuv);
                    }
                }
            }
            for (int32_t y = out_h; y < aligned_h; ++y) {
                fill_neutral_422_span(dst_422 + (size_t)y * (size_t)stride, aligned_w >> 1, is_yyuv);
            }
            free(yuv);
            return (int32_t)total_bytes;
        }

        int pf = is_gray ? FJ_TJPF_GRAY : FJ_TJPF_RGB;
        int bpp = is_gray ? 1 : 3;
        uint8_t* rgb = (uint8_t*)malloc((size_t)w * (size_t)h * (size_t)bpp);
        if (!rgb) {
            g_rt.tj_destroy(tj);
            return FUJI_CODEC_ERR_CODEC;
        }
        int rc = g_rt.tj_decompress2(tj, src_jpeg, (unsigned long)src_jpeg_len, rgb, w, w * bpp, h, pf, 0);
        g_rt.tj_destroy(tj);
        if (rc != 0) {
            free(rgb);
            return FUJI_CODEC_ERR_CODEC;
        }

        for (int32_t y = 0; y < out_h; ++y) {
            int32_t sy = clamp_i32(ry0 + y * scale_factor, 0, h - 1);
            const uint8_t* src_row = rgb + (size_t)sy * (size_t)w * (size_t)bpp;
            uint8_t* dst_row = dst_422 + (size_t)y * (size_t)stride;
            if (is_gray) {
                pack_gray_scanline_to_422(src_row, w, rx0, scale_factor, out_w, aligned_w, dst_row, is_yyuv);
            } else {
                pack_rgb_scanline_to_422(src_row, w, rx0, scale_factor, out_w, aligned_w, dst_row, is_yyuv);
            }
        }
        for (int32_t y = out_h; y < aligned_h; ++y) {
            fill_neutral_422_span(dst_422 + (size_t)y * (size_t)stride, aligned_w >> 1, is_yyuv);
        }
        free(rgb);
        return (int32_t)total_bytes;
    }

    return FUJI_CODEC_ERR_NO_BACKEND;
}

FUJI_CODEC_EXPORT int32_t fuji_jpeg_decode_to_uyvy(
    const uint8_t* src_jpeg,
    int32_t src_jpeg_len,
    int32_t downscale_shift,
    int32_t crop_enabled,
    int32_t crop_x0,
    int32_t crop_x1,
    int32_t crop_y0,
    int32_t crop_y1,
    uint8_t* dst_uyvy,
    int32_t dst_capacity,
    int32_t* out_meta
) {
    return jpeg_decode_to_422(
        src_jpeg, src_jpeg_len, downscale_shift,
        crop_enabled, crop_x0, crop_x1, crop_y0, crop_y1,
        dst_uyvy, dst_capacity, out_meta, 0
    );
}

FUJI_CODEC_EXPORT int32_t fuji_jpeg_decode_to_yyuv(
    const uint8_t* src_jpeg,
    int32_t src_jpeg_len,
    int32_t downscale_shift,
    int32_t crop_enabled,
    int32_t crop_x0,
    int32_t crop_x1,
    int32_t crop_y0,
    int32_t crop_y1,
    uint8_t* dst_yyuv,
    int32_t dst_capacity,
    int32_t* out_meta
) {
    return jpeg_decode_to_422(
        src_jpeg, src_jpeg_len, downscale_shift,
        crop_enabled, crop_x0, crop_x1, crop_y0, crop_y1,
        dst_yyuv, dst_capacity, out_meta, 1
    );
}

/* ============================================================================
 * 5. Built-In Zero-Dependency Pure-C Baseline YCbCr 4:2:2 JPEG Encoder (MIT)
 *    - ISO 10918-1 Annex K quant/Huffman tables + SIMD LLM 8x8 integer FDCT
 *    - L1-fused MCU pipeline (JPEGenc) + SIMD bitmask Huffman-SIMD (IEEE TCE 2024)
 *    - Persistent worker pool + DRI restart-interval strips + parallel stitch
 * ============================================================================ */

static const uint8_t kJpegZigZag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

static const uint8_t kStdLumaQuant[64] = {
    16, 11, 10, 16, 24, 40, 51, 61,
    12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56,
    14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68,109,103, 77,
    24, 35, 55, 64, 81,104,113, 92,
    49, 64, 78, 87,103,121,120,101,
    72, 92, 95, 98,112,100,103, 99
};

static const uint8_t kStdChromaQuant[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99
};

static const uint8_t kDcLumaBits[16] = { 0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0 };
static const uint8_t kDcLumaVals[12] = { 0,1,2,3,4,5,6,7,8,9,10,11 };
static const uint8_t kDcChromaBits[16] = { 0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0 };
static const uint8_t kDcChromaVals[12] = { 0,1,2,3,4,5,6,7,8,9,10,11 };

static const uint8_t kAcLumaBits[16] = { 0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,125 };
static const uint8_t kAcLumaVals[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
    0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

static const uint8_t kAcChromaBits[16] = { 0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,119 };
static const uint8_t kAcChromaVals[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
    0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
    0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
    0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

/* Transposed ZigZag indices for Pass1(col)->Transpose->Pass2(row) output layout:
 * DCT(u, v) is stored at row v, col u (index v*8 + u), eliminating a second 8x8 transpose. */
static const int16_t kJpegZigZagT[64] = {
     0,  8,  1,  2,  9, 16, 24, 17,
    10,  3,  4, 11, 18, 25, 32, 40,
    33, 26, 19, 12,  5,  6, 13, 20,
    27, 34, 41, 48, 56, 49, 42, 35,
    28, 21, 14,  7, 15, 22, 29, 36,
    43, 50, 57, 58, 51, 44, 37, 30,
    23, 31, 38, 45, 52, 59, 60, 53,
    46, 39, 47, 54, 61, 62, 55, 63
};

static const uint32_t kFjCatMask[16] = {
    0u, 1u, 3u, 7u, 15u, 31u, 63u, 127u,
    255u, 511u, 1023u, 2047u, 4095u, 8191u, 16383u, 32767u
};

static inline int32_t fj_pack_i16_pair(int16_t lo, int16_t hi) {
    return (int32_t)(((uint32_t)(uint16_t)hi << 16) | (uint32_t)(uint16_t)lo);
}

/*
 * Prepacked single-table Huffman + category LUT (1 KB, L1-resident):
 *   packed[sym] = ((uint32_t)(huff_len + cat) << 26) | ((uint32_t)huff_code << cat)
 * where cat = (sym & 0x0F). Max total bit width is 16 + 10 = 26 bits (fits in bits 0..25),
 * and total bit length (1..26) fits in bits 26..31.
 */
typedef struct {
    uint32_t packed[256];
} fj_huff_lut_t;

typedef struct {
    uint8_t* data;
    size_t   len;
    size_t   cap;
    int      oom;
    uint64_t bit_buf; /* Left-aligned pending bits in MSBs [63 .. 64-bit_cnt], lower bits 0 */
    int      bit_cnt; /* Pending bit count in [0..7] */
} fj_bitwriter_t;

static void fj_huff_build(fj_huff_lut_t* lut, const uint8_t bits[16], const uint8_t* vals) {
    memset(lut, 0, sizeof(*lut));
    uint32_t code = 0;
    int idx = 0;
    for (int blen = 1; blen <= 16; ++blen) {
        int count = bits[blen - 1];
        for (int i = 0; i < count; ++i) {
            uint8_t sym = vals[idx++];
            int cat = sym & 0x0F;
            lut->packed[sym] = ((uint32_t)(blen + cat) << 26) | (code << cat);
            code++;
        }
        code <<= 1;
    }
}

static int fj_bw_reserve(fj_bitwriter_t* bw, size_t extra) {
    if (bw->oom) return 0;
    if (bw->len + extra <= bw->cap) return 1;
    size_t new_cap = bw->cap ? bw->cap * 2u : 65536u;
    while (new_cap < bw->len + extra) new_cap *= 2u;
    uint8_t* p = (uint8_t*)realloc(bw->data, new_cap);
    if (!p) {
        bw->oom = 1;
        return 0;
    }
    bw->data = p;
    bw->cap = new_cap;
    return 1;
}

static inline void fj_bw_flush_rst(fj_bitwriter_t* bw, int emit_rst, int rst_idx) {
    if (bw->len + 16u > bw->cap && !fj_bw_reserve(bw, 4096u)) return;
    if (bw->bit_cnt > 0) {
        int pad = 8 - bw->bit_cnt;
        uint8_t b = (uint8_t)((bw->bit_buf >> 56) | ((1u << pad) - 1u));
        bw->data[bw->len++] = b;
        if (b == 0xFFu) bw->data[bw->len++] = 0x00u;
    }
    bw->bit_buf = 0;
    bw->bit_cnt = 0;
    if (emit_rst) {
        bw->data[bw->len++] = 0xFFu;
        bw->data[bw->len++] = (uint8_t)(0xD0u + (rst_idx & 7));
    }
}

static inline uint32_t fj_clz32(uint32_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_clz(x);
#else
    uint32_t n = 0;
    while ((x & 0x80000000u) == 0u) { x <<= 1; n++; }
    return n;
#endif
}

static inline int fj_ctz64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctzll(x);
#else
    int n = 0;
    while ((x & 1ULL) == 0ULL) { x >>= 1; n++; }
    return n;
#endif
}

static inline uint64_t fj_bswap64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap64(x);
#else
    return ((x & 0x00000000000000FFULL) << 56) | ((x & 0x000000000000FF00ULL) << 40) |
           ((x & 0x0000000000FF0000ULL) << 24) | ((x & 0x00000000FF000000ULL) <<  8) |
           ((x & 0x000000FF00000000ULL) >>  8) | ((x & 0x0000FF0000000000ULL) >> 24) |
           ((x & 0x00FF000000000000ULL) >> 40) | ((x & 0xFF00000000000000ULL) >> 56);
#endif
}

/*
 * ============================================================================
 * Frontier P1 JPEG SIMD Entropy Coder & Deferred Byte-Stuffing
 *
 * Reference:
 *   Y. Yu, Z. Zhao, S.-J. Lin, and W. Li, "Accelerating Huffman Encoding Using
 *   512-Bit SIMD Instructions" (Huffman-SIMD), IEEE Transactions on Consumer
 *   Electronics, vol. 70, no. 1, pp. 554-563, Jan. 2024.
 *   DOI: 10.1109/TCE.2023.3347229
 *
 * Core algorithmic ideas & GFX100S adaptation:
 *   1. SIMD 64-bit Non-Zero AC Bitmask: extracts a 64-bit mask of non-zero
 *      quantized AC coefficients in ZigZag order (AVX-512BW vpermi2w +
 *      vpcmpneqw, or AVX2/SSE2 pcmpeqw + packsswb + pmovmskb), eliminating
 *      all branches and iterations over zero coefficients.
 *   2. BMI1 BLSR Sparse Traversal: iterates solely over set bits using
 *      ctzll(mask) and mask &= mask - 1 (1-cycle dependency) instead of
 *      variable right-shifts, exposing out-of-order ILP across AC symbols.
 *   3. Prepacked 1 KB Single-Lookup Huffman LUT + 2x-Unrolled Branchless
 *      64-Bit Bitwriter: packs (huff_len + cat, huff_code << cat) into one
 *      uint32_t per symbol, accumulates up to two 26-bit AC symbols (<= 59
 *      bits total with 0..7 pending bits) before one unconditional bswap64
 *      overlapping 8-byte store with zero flush branches.
 *   4. Deferred Per-MCU SIMD 0xFF Byte-Stuffing: writes raw Huffman bytes
 *      in-place directly into the output stream and scans each MCU (~40 B,
 *      L1-hot) via AVX-512BW / AVX2 / SSE2 pcmpeqb. When no 0xFF byte occurs
 *      (~85-90% of MCUs), zero copies or byte-level branches are executed.
 * ============================================================================
 */

#define FJ_EMIT_BRANCHLESS(bits_val, nbits_val) do { \
    int _nb = (nbits_val); \
    bbuf |= ((uint64_t)(bits_val)) << (64 - bcnt - _nb); \
    bcnt += _nb; \
    uint64_t _be = fj_bswap64(bbuf); \
    memcpy(dst, &_be, 8); \
    int _bytes = bcnt >> 3; \
    dst += _bytes; \
    bbuf <<= (_bytes << 3); \
    bcnt &= 7; \
} while (0)

#define FJ_FLUSH_PENDING_BRANCHLESS() do { \
    uint64_t _be = fj_bswap64(bbuf); \
    memcpy(dst, &_be, 8); \
    int _bytes = bcnt >> 3; \
    dst += _bytes; \
    bbuf <<= (_bytes << 3); \
    bcnt &= 7; \
} while (0)

static inline uint8_t* fj_stuff_ff_slow(uint8_t* start, size_t n) {
    uint8_t tmp[1024];
    uint8_t* heap_tmp = NULL;
    uint8_t* src = tmp;
    if (n <= sizeof(tmp)) {
        memcpy(tmp, start, n);
    } else {
        heap_tmp = (uint8_t*)malloc(n);
        if (!heap_tmp) return start + n;
        memcpy(heap_tmp, start, n);
        src = heap_tmp;
    }
    uint8_t* out = start;
    for (size_t k = 0; k < n; ++k) {
        uint8_t b = src[k];
        *out++ = b;
        if (b == 0xFFu) *out++ = 0x00u;
    }
    if (heap_tmp) free(heap_tmp);
    return out;
}

static inline uint8_t* fj_stuff_ff_inplace_sse2(uint8_t* start, uint8_t* end) {
    size_t n = (size_t)(end - start);
#if defined(__SSE2__) || defined(_M_X64)
    const __m128i v_ff = _mm_set1_epi8((char)0xFF);
    size_t i = 0;
    uint32_t any_ff = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128((const __m128i*)(start + i));
        any_ff |= (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v, v_ff));
    }
    if (i < n) {
        __m128i v = _mm_loadu_si128((const __m128i*)(start + i));
        uint32_t m = (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v, v_ff));
        m &= (1u << (n - i)) - 1u;
        any_ff |= m;
    }
    if (__builtin_expect(any_ff == 0u, 1)) return end;
    return fj_stuff_ff_slow(start, n);
#else
    for (size_t i = 0; i < n; ++i) {
        if (start[i] == 0xFFu) return fj_stuff_ff_slow(start, n);
    }
    return end;
#endif
}

#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
__attribute__((target("avx2,bmi,bmi2")))
static inline uint8_t* fj_stuff_ff_inplace_avx2(uint8_t* start, uint8_t* end) {
    size_t n = (size_t)(end - start);
    const __m256i v_ff = _mm256_set1_epi8((char)0xFF);
    size_t i = 0;
    uint32_t any_ff = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(start + i));
        any_ff |= (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, v_ff));
    }
    if (i < n) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(start + i));
        uint32_t m = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, v_ff));
        m &= (1u << (n - i)) - 1u;
        any_ff |= m;
    }
    if (__builtin_expect(any_ff == 0u, 1)) return end;
    return fj_stuff_ff_slow(start, n);
}

__attribute__((target("avx512f,avx512bw,avx512vl,bmi,bmi2")))
static inline uint8_t* fj_stuff_ff_inplace_avx512(uint8_t* start, uint8_t* end) {
    size_t n = (size_t)(end - start);
    const __m512i v_ff = _mm512_set1_epi8((char)0xFF);
    size_t i = 0;
    uint64_t any_ff = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512((const void*)(start + i));
        any_ff |= (uint64_t)_mm512_cmpeq_epi8_mask(v, v_ff);
    }
    if (i < n) {
        __mmask64 tail_mask = ((__mmask64)1ULL << (n - i)) - 1ULL;
        __m512i v = _mm512_loadu_si512((const void*)(start + i));
        any_ff |= (uint64_t)_mm512_mask_cmpeq_epi8_mask(tail_mask, v, v_ff);
    }
    if (__builtin_expect(any_ff == 0ULL, 1)) return end;
    return fj_stuff_ff_slow(start, n);
}
#endif

/* Core 2x-unrolled branchless Huffman block encoder (shared by SSE2, AVX2, AVX-512BW).
 * Caller MUST guarantee >= 512 bytes of slack at dst and call fj_stuff_ff_inplace_* per MCU. */
static inline uint8_t* fj_encode_zz_block_2x(
    const int16_t zz[64],
    uint64_t nz_mask,
    int32_t* dc_pred,
    const fj_huff_lut_t* dc_h,
    const fj_huff_lut_t* ac_h,
    uint8_t* dst,
    uint64_t* io_bbuf,
    int* io_bcnt
) {
    uint64_t bbuf = *io_bbuf;
    int bcnt = *io_bcnt;

    /* DC coefficient */
    int32_t dc = (int32_t)zz[0];
    int32_t diff = dc - *dc_pred;
    *dc_pred = dc;
    if (diff == 0) {
        uint32_t e = dc_h->packed[0];
        int nb = (int)(e >> 26);
        bbuf |= ((uint64_t)(e & 0x03FFFFFFu)) << (64 - bcnt - nb);
        bcnt += nb;
    } else {
        int32_t sign = diff >> 31;
        uint32_t absv = (uint32_t)((diff ^ sign) - sign);
        int cat = (int)(32u - fj_clz32(absv));
        uint32_t e = dc_h->packed[cat];
        uint32_t vb = (uint32_t)(diff + sign) & kFjCatMask[cat];
        int nb = (int)(e >> 26);
        bbuf |= ((uint64_t)((e & 0x03FFFFFFu) | vb)) << (64 - bcnt - nb);
        bcnt += nb;
    }

    uint64_t ac_mask = nz_mask & ~1ULL;
    if (ac_mask == 0ULL) {
        /* DC-only block: fuse EOB into same 64-bit write */
        uint32_t eob = ac_h->packed[0x00];
        int nb = (int)(eob >> 26);
        bbuf |= ((uint64_t)(eob & 0x03FFFFFFu)) << (64 - bcnt - nb);
        bcnt += nb;
        FJ_FLUSH_PENDING_BRANCHLESS();
        *io_bbuf = bbuf;
        *io_bcnt = bcnt;
        return dst;
    }

    FJ_FLUSH_PENDING_BRANCHLESS();

    int prev_pos = 0;
    uint32_t zrl_e = ac_h->packed[0xF0];
    uint32_t zrl_b = zrl_e & 0x03FFFFFFu;
    int zrl_n = (int)(zrl_e >> 26);

    /* Unroll 2 non-zero AC symbols per branchless 8-byte flush (7 + 26 + 26 = 59 < 64 bits) */
    while (ac_mask) {
        int idx0 = fj_ctz64(ac_mask);
        uint64_t m1 = ac_mask & (ac_mask - 1ULL);
        int run0 = idx0 - prev_pos - 1;
        prev_pos = idx0;
        if (__builtin_expect(run0 >= 16, 0)) {
            do {
                FJ_EMIT_BRANCHLESS(zrl_b, zrl_n);
                run0 -= 16;
            } while (run0 >= 16);
        }
        int32_t ac0 = (int32_t)zz[idx0];
        int32_t s0 = ac0 >> 31;
        int c0 = (int)(32u - fj_clz32((uint32_t)((ac0 ^ s0) - s0)));
        uint32_t e0 = ac_h->packed[(uint32_t)((run0 << 4) | c0)];
        uint32_t b0 = (e0 & 0x03FFFFFFu) | ((uint32_t)(ac0 + s0) & kFjCatMask[c0]);
        int n0 = (int)(e0 >> 26);
        bbuf |= ((uint64_t)b0) << (64 - bcnt - n0);
        bcnt += n0;

        if (!m1) {
            FJ_FLUSH_PENDING_BRANCHLESS();
            break;
        }
        int idx1 = fj_ctz64(m1);
        ac_mask = m1 & (m1 - 1ULL);
        int run1 = idx1 - prev_pos - 1;
        prev_pos = idx1;
        if (__builtin_expect(run1 >= 16, 0)) {
            FJ_FLUSH_PENDING_BRANCHLESS();
            do {
                FJ_EMIT_BRANCHLESS(zrl_b, zrl_n);
                run1 -= 16;
            } while (run1 >= 16);
        }
        int32_t ac1 = (int32_t)zz[idx1];
        int32_t s1 = ac1 >> 31;
        int c1 = (int)(32u - fj_clz32((uint32_t)((ac1 ^ s1) - s1)));
        uint32_t e1 = ac_h->packed[(uint32_t)((run1 << 4) | c1)];
        uint32_t b1 = (e1 & 0x03FFFFFFu) | ((uint32_t)(ac1 + s1) & kFjCatMask[c1]);
        int n1 = (int)(e1 >> 26);
        bbuf |= ((uint64_t)b1) << (64 - bcnt - n1);
        bcnt += n1;

        FJ_FLUSH_PENDING_BRANCHLESS();
    }
    if (prev_pos < 63) {
        uint32_t eob = ac_h->packed[0x00];
        FJ_EMIT_BRANCHLESS(eob & 0x03FFFFFFu, (int)(eob >> 26));
    }

    *io_bbuf = bbuf;
    *io_bcnt = bcnt;
    return dst;
}

/*
 * ============================================================================
 * Fast Integer 8x8 LLM Forward DCT & Exact Reciprocal Quantization
 *
 * Reference:
 *   C. Loeffler, A. Ligtenberg, and G. S. Moschytz, "Practical Fast 1-D DCT
 *   Algorithms with 11 Multiplications," Proc. IEEE International Conference
 *   on Acoustics, Speech, and Signal Processing (ICASSP '89), Glasgow, UK,
 *   May 1989, pp. 988-991.
 *
 *   O. Watanabe, JPEGenc SIMD-accelerated line-buffer / L1-resident JPEG-1
 *   encoder architecture (MCU-fused pipeline with runtime SSE2/AVX2/AVX-512
 *   dispatch).
 *
 * Core algorithmic ideas & GFX100S adaptation:
 *   1. 13-bit fixed-point cosine kernel (CONST_BITS = 13, PASS1_BITS = 2)
 *      using 16x16->32 multiply-add (pmaddwd): Pass 1 scales by 4x, one
 *      in-lane 8x8 transpose follows, and Pass 2 produces exact 8*DCT(u,v)
 *      in transposed layout (max magnitude 8192, zero int16 overflow,
 *      <= 0.14 coeff-unit error vs exact IEEE-754 double DCT).
 *   2. Exact two-mulhi_epu16 reciprocal quantization for all Q in [1..255]:
 *      q_abs = mulhi_epu16(mulhi_epu16(abs_x + 4*Q, recip), shift_mul),
 *      verified 0-error across all 255 * 8193 (Q, abs_x) pairs.
 *   3. Multi-block SIMD parallelism: SSE2 computes 1 block, AVX2 computes 2
 *      blocks simultaneously ([Y0|Y1], then [Cb|Cr]), and AVX-512BW computes
 *      all 4 blocks of a 16x8 YCbCr 4:2:2 MCU ([Y0|Y1|Cb|Cr]) in a single
 *      8-register pass. All three ISA tiers produce bit-for-bit identical
 *      JPEG bitstreams.
 * ============================================================================
 */

static inline int16_t fj_quant_scalar_exact(int32_t x, uint16_t corr, uint16_t recip, uint16_t smul) {
    int32_t sign = x >> 31;
    uint32_t ax = (uint32_t)((x ^ sign) - sign);
    uint32_t h1 = ((ax + (uint32_t)corr) * (uint32_t)recip) >> 16;
    uint32_t q  = (h1 * (uint32_t)smul) >> 16;
    return (int16_t)(((int32_t)q ^ sign) - sign);
}

/* Exact row-constant 8x8 block encoder (bit-identical to full 2D LLM DCT on 8 identical rows).
 * Caller MUST guarantee >= 512 bytes slack at dst and run fj_stuff_ff_inplace_* per MCU. */
static inline uint8_t* fj_encode_block_row_const_fast(
    const uint8_t* row0,
    const uint16_t corr_t[64],
    const uint16_t recip_t[64],
    const uint16_t smul_t[64],
    int32_t* dc_pred,
    const fj_huff_lut_t* dc_h,
    const fj_huff_lut_t* ac_h,
    uint8_t* dst,
    uint64_t* io_bbuf,
    int* io_bcnt
) {
    uint64_t w0;
    memcpy(&w0, row0, 8u);
    if (w0 == (uint64_t)row0[0] * 0x0101010101010101ULL) {
        int32_t dc_val = 64 * ((int32_t)row0[0] - 128);
        int16_t zz0[64];
        zz0[0] = fj_quant_scalar_exact(dc_val, corr_t[0], recip_t[0], smul_t[0]);
        return fj_encode_zz_block_2x(zz0, 1ULL, dc_pred, dc_h, ac_h, dst, io_bbuf, io_bcnt);
    }

    /* All 8 rows identical: vertical Pass 1 produces 32*(row0[c]-128) in u=0, zeros in u=1..7.
     * Horizontal Pass 2 runs exact LLM Pass 2 on in[0..7] = 32*(row0[c]-128). */
    int32_t d0 = ((int32_t)row0[0] - 128) << 5, d1 = ((int32_t)row0[1] - 128) << 5;
    int32_t d2 = ((int32_t)row0[2] - 128) << 5, d3 = ((int32_t)row0[3] - 128) << 5;
    int32_t d4 = ((int32_t)row0[4] - 128) << 5, d5 = ((int32_t)row0[5] - 128) << 5;
    int32_t d6 = ((int32_t)row0[6] - 128) << 5, d7 = ((int32_t)row0[7] - 128) << 5;

    int32_t t0 = d0 + d7, t7 = d0 - d7;
    int32_t t1 = d1 + d6, t6 = d1 - d6;
    int32_t t2 = d2 + d5, t5 = d2 - d5;
    int32_t t3 = d3 + d4, t4 = d3 - d4;
    int32_t t10 = t0 + t3, t13 = t0 - t3;
    int32_t t11 = t1 + t2, t12 = t1 - t2;

    int32_t r[8];
    r[0] = (t10 + t11 + 2) >> 2;
    r[4] = (t10 - t11 + 2) >> 2;
    r[2] = (t13 * 10703 + t12 * 4433 + 16384) >> 15;
    r[6] = (t13 * 4433 - t12 * 10703 + 16384) >> 15;
    r[1] = (t7 * 11363 + t6 * 9633 + t5 * 6436 + t4 * 2260 + 16384) >> 15;
    r[3] = (t7 * 9633 - t6 * 2260 - t5 * 11363 - t4 * 6436 + 16384) >> 15;
    r[5] = (t7 * 6436 - t6 * 11363 + t5 * 2260 + t4 * 9633 + 16384) >> 15;
    r[7] = (t7 * 2260 - t6 * 6436 + t5 * 9633 - t4 * 11363 + 16384) >> 15;

    static const uint8_t kRow0Zz[8] = { 0, 1, 5, 6, 14, 15, 27, 28 };
    int16_t zz[64];
    uint64_t nz_mask = 0ULL;
    for (int v = 0; v < 8; ++v) {
        int16_t qv = fj_quant_scalar_exact(r[v], corr_t[v * 8], recip_t[v * 8], smul_t[v * 8]);
        int zi = kRow0Zz[v];
        zz[zi] = qv;
        if (qv != 0) nz_mask |= (1ULL << zi);
    }
    return fj_encode_zz_block_2x(zz, nz_mask, dc_pred, dc_h, ac_h, dst, io_bbuf, io_bcnt);
}

typedef enum {
    FJ_BUILTIN_SRC_BGR24 = 0,
    FJ_BUILTIN_SRC_UYVY  = 1,
    FJ_BUILTIN_SRC_SCALED_BGR24 = 2,
    FJ_BUILTIN_SRC_YYUV  = 3
} fj_builtin_src_mode_t;

typedef enum {
    FJ_SIMD_TIER_SSE2   = 0,
    FJ_SIMD_TIER_AVX2   = 1,
    FJ_SIMD_TIER_AVX512 = 2
} fj_simd_tier_t;

typedef struct {
    fj_builtin_src_mode_t mode;
    fj_simd_tier_t simd_tier;
    const uint8_t* src;
    int32_t src_w;
    int32_t src_h;
    int32_t src_stride;
    int32_t crop_x;
    int32_t crop_y;
    int32_t crop_w;
    int32_t crop_h;
    int32_t dst_w;
    int32_t dst_h;
    int32_t aligned_w;
    int32_t mcu_cols;
    int32_t mcu_rows;
    int32_t rows_per_iv;
    int32_t num_iv;
    int32_t n_threads;
    const int32_t* x_map;
    /* Transposed 8x8 reciprocal quantizer tables (row v holds u=0..7) */
    uint16_t corr_y[64];
    uint16_t recip_y[64];
    uint16_t smul_y[64];
    uint16_t corr_c[64];
    uint16_t recip_c[64];
    uint16_t smul_c[64];
    /* Interleaved 4-block AVX-512 quantizer rows: [Y(8) | Y(8) | C(8) | C(8)] */
    uint16_t corr_512[8][32];
    uint16_t recip_512[8][32];
    uint16_t smul_512[8][32];
    fj_huff_lut_t dc_luma_huff;
    fj_huff_lut_t dc_chroma_huff;
    fj_huff_lut_t ac_luma_huff;
    fj_huff_lut_t ac_chroma_huff;
    int32_t rgb2y_r[256], rgb2y_g[256], rgb2y_b[256];
    int32_t rgb2cb_r[256], rgb2cb_g[256], rgb2cb_b[256];
    int32_t rgb2cr_r[256], rgb2cr_g[256], rgb2cr_b[256];
    fj_bitwriter_t* thread_bw[LSRAW_MAX_THREADS];
    /* Parallel stitch parameters */
    uint8_t* stitch_dst;
    size_t   stitch_off[LSRAW_MAX_THREADS];
} fj_builtin_job_t;

/* ==================== SSE2 1-Block LLM DCT + Quant + ZigZag Bitmask ==================== */
#if defined(__SSE2__) || defined(_M_X64)
#define FJ_SSE2_TRANSPOSE8X8_EPI16(r0,r1,r2,r3,r4,r5,r6,r7) do { \
    __m128i _t0=_mm_unpacklo_epi16(r0,r1), _t1=_mm_unpackhi_epi16(r0,r1); \
    __m128i _t2=_mm_unpacklo_epi16(r2,r3), _t3=_mm_unpackhi_epi16(r2,r3); \
    __m128i _t4=_mm_unpacklo_epi16(r4,r5), _t5=_mm_unpackhi_epi16(r4,r5); \
    __m128i _t6=_mm_unpacklo_epi16(r6,r7), _t7=_mm_unpackhi_epi16(r6,r7); \
    __m128i _u0=_mm_unpacklo_epi32(_t0,_t2), _u1=_mm_unpackhi_epi32(_t0,_t2); \
    __m128i _u2=_mm_unpacklo_epi32(_t1,_t3), _u3=_mm_unpackhi_epi32(_t1,_t3); \
    __m128i _u4=_mm_unpacklo_epi32(_t4,_t6), _u5=_mm_unpackhi_epi32(_t4,_t6); \
    __m128i _u6=_mm_unpacklo_epi32(_t5,_t7), _u7=_mm_unpackhi_epi32(_t5,_t7); \
    r0=_mm_unpacklo_epi64(_u0,_u4); r1=_mm_unpackhi_epi64(_u0,_u4); \
    r2=_mm_unpacklo_epi64(_u1,_u5); r3=_mm_unpackhi_epi64(_u1,_u5); \
    r4=_mm_unpacklo_epi64(_u2,_u6); r5=_mm_unpackhi_epi64(_u2,_u6); \
    r6=_mm_unpacklo_epi64(_u3,_u7); r7=_mm_unpackhi_epi64(_u3,_u7); \
} while (0)

#define FJ_SSE2_LLM_1D_PASS(r0,r1,r2,r3,r4,r5,r6,r7, IS_PASS2) do { \
    __m128i _t0=_mm_add_epi16(r0,r7), _t7=_mm_sub_epi16(r0,r7); \
    __m128i _t1=_mm_add_epi16(r1,r6), _t6=_mm_sub_epi16(r1,r6); \
    __m128i _t2=_mm_add_epi16(r2,r5), _t5=_mm_sub_epi16(r2,r5); \
    __m128i _t3=_mm_add_epi16(r3,r4), _t4=_mm_sub_epi16(r3,r4); \
    __m128i _t10=_mm_add_epi16(_t0,_t3), _t13=_mm_sub_epi16(_t0,_t3); \
    __m128i _t11=_mm_add_epi16(_t1,_t2), _t12=_mm_sub_epi16(_t1,_t2); \
    if (!(IS_PASS2)) { \
        r0=_mm_slli_epi16(_mm_add_epi16(_t10,_t11), 2); \
        r4=_mm_slli_epi16(_mm_sub_epi16(_t10,_t11), 2); \
    } else { \
        const __m128i _v2=_mm_set1_epi16(2); \
        r0=_mm_srai_epi16(_mm_add_epi16(_mm_add_epi16(_t10,_t11),_v2), 2); \
        r4=_mm_srai_epi16(_mm_add_epi16(_mm_sub_epi16(_t10,_t11),_v2), 2); \
    } \
    const __m128i _rnd=_mm_set1_epi32((IS_PASS2)?16384:1024); \
    const int _sh=(IS_PASS2)?15:11; \
    __m128i _p1312_lo=_mm_unpacklo_epi16(_t13,_t12), _p1312_hi=_mm_unpackhi_epi16(_t13,_t12); \
    const __m128i _k2=_mm_set1_epi32(fj_pack_i16_pair(10703,4433)); \
    const __m128i _k6=_mm_set1_epi32(fj_pack_i16_pair(4433,-10703)); \
    r2=_mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(_p1312_lo,_k2),_rnd),_sh), \
                       _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(_p1312_hi,_k2),_rnd),_sh)); \
    r6=_mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(_p1312_lo,_k6),_rnd),_sh), \
                       _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(_p1312_hi,_k6),_rnd),_sh)); \
    __m128i _p76_lo=_mm_unpacklo_epi16(_t7,_t6), _p76_hi=_mm_unpackhi_epi16(_t7,_t6); \
    __m128i _p54_lo=_mm_unpacklo_epi16(_t5,_t4), _p54_hi=_mm_unpackhi_epi16(_t5,_t4); \
    const __m128i _k1a=_mm_set1_epi32(fj_pack_i16_pair(11363,9633)), _k1b=_mm_set1_epi32(fj_pack_i16_pair(6436,2260)); \
    const __m128i _k3a=_mm_set1_epi32(fj_pack_i16_pair(9633,-2260)), _k3b=_mm_set1_epi32(fj_pack_i16_pair(-11363,-6436)); \
    const __m128i _k5a=_mm_set1_epi32(fj_pack_i16_pair(6436,-11363)), _k5b=_mm_set1_epi32(fj_pack_i16_pair(2260,9633)); \
    const __m128i _k7a=_mm_set1_epi32(fj_pack_i16_pair(2260,-6436)), _k7b=_mm_set1_epi32(fj_pack_i16_pair(9633,-11363)); \
    r1=_mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_p76_lo,_k1a),_mm_madd_epi16(_p54_lo,_k1b)),_rnd),_sh), \
                       _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_p76_hi,_k1a),_mm_madd_epi16(_p54_hi,_k1b)),_rnd),_sh)); \
    r3=_mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_p76_lo,_k3a),_mm_madd_epi16(_p54_lo,_k3b)),_rnd),_sh), \
                       _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_p76_hi,_k3a),_mm_madd_epi16(_p54_hi,_k3b)),_rnd),_sh)); \
    r5=_mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_p76_lo,_k5a),_mm_madd_epi16(_p54_lo,_k5b)),_rnd),_sh), \
                       _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_p76_hi,_k5a),_mm_madd_epi16(_p54_hi,_k5b)),_rnd),_sh)); \
    r7=_mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_p76_lo,_k7a),_mm_madd_epi16(_p54_lo,_k7b)),_rnd),_sh), \
                       _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(_p76_hi,_k7a),_mm_madd_epi16(_p54_hi,_k7b)),_rnd),_sh)); \
} while (0)

#define FJ_SSE2_QUANT_ROW(row, v_idx, corr, recip, smul) do { \
    __m128i _c=_mm_loadu_si128((const __m128i*)((corr) + (v_idx) * 8)); \
    __m128i _r=_mm_loadu_si128((const __m128i*)((recip) + (v_idx) * 8)); \
    __m128i _m=_mm_loadu_si128((const __m128i*)((smul) + (v_idx) * 8)); \
    __m128i _s=_mm_srai_epi16((row), 15); \
    __m128i _a=_mm_sub_epi16(_mm_xor_si128((row), _s), _s); \
    __m128i _q=_mm_mulhi_epu16(_mm_mulhi_epu16(_mm_add_epi16(_a, _c), _r), _m); \
    (row)=_mm_sub_epi16(_mm_xor_si128(_q, _s), _s); \
} while (0)

static inline uint8_t* fj_encode_block_llm_sse2(
    const uint8_t* src_plane,
    int32_t plane_stride,
    unsigned repeated_rows,
    const uint16_t corr_t[64],
    const uint16_t recip_t[64],
    const uint16_t smul_t[64],
    int32_t* dc_pred,
    const fj_huff_lut_t* dc_h,
    const fj_huff_lut_t* ac_h,
    uint8_t* dst,
    uint64_t* io_bbuf,
    int* io_bcnt
) {
    if (repeated_rows != 0) {
        int r;
        for (r = 1; r < 8; ++r) {
            if (!(repeated_rows & (1u << r)) &&
                memcmp(src_plane, src_plane + (size_t)r * (size_t)plane_stride, 8) != 0) break;
        }
        if (r == 8) {
            return fj_encode_block_row_const_fast(
                src_plane, corr_t, recip_t, smul_t, dc_pred, dc_h, ac_h, dst, io_bbuf, io_bcnt);
        }
    }

    const __m128i v_zero = _mm_setzero_si128();
    const __m128i v_128  = _mm_set1_epi16(128);
    __m128i r0 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(src_plane + (size_t)0 * (size_t)plane_stride)), v_zero), v_128);
    __m128i r1 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(src_plane + (size_t)1 * (size_t)plane_stride)), v_zero), v_128);
    __m128i r2 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(src_plane + (size_t)2 * (size_t)plane_stride)), v_zero), v_128);
    __m128i r3 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(src_plane + (size_t)3 * (size_t)plane_stride)), v_zero), v_128);
    __m128i r4 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(src_plane + (size_t)4 * (size_t)plane_stride)), v_zero), v_128);
    __m128i r5 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(src_plane + (size_t)5 * (size_t)plane_stride)), v_zero), v_128);
    __m128i r6 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(src_plane + (size_t)6 * (size_t)plane_stride)), v_zero), v_128);
    __m128i r7 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i*)(src_plane + (size_t)7 * (size_t)plane_stride)), v_zero), v_128);

    FJ_SSE2_LLM_1D_PASS(r0,r1,r2,r3,r4,r5,r6,r7, 0);
    FJ_SSE2_TRANSPOSE8X8_EPI16(r0,r1,r2,r3,r4,r5,r6,r7);
    FJ_SSE2_LLM_1D_PASS(r0,r1,r2,r3,r4,r5,r6,r7, 1);

    FJ_SSE2_QUANT_ROW(r0, 0, corr_t, recip_t, smul_t);
    FJ_SSE2_QUANT_ROW(r1, 1, corr_t, recip_t, smul_t);
    FJ_SSE2_QUANT_ROW(r2, 2, corr_t, recip_t, smul_t);
    FJ_SSE2_QUANT_ROW(r3, 3, corr_t, recip_t, smul_t);
    FJ_SSE2_QUANT_ROW(r4, 4, corr_t, recip_t, smul_t);
    FJ_SSE2_QUANT_ROW(r5, 5, corr_t, recip_t, smul_t);
    FJ_SSE2_QUANT_ROW(r6, 6, corr_t, recip_t, smul_t);
    FJ_SSE2_QUANT_ROW(r7, 7, corr_t, recip_t, smul_t);

    int16_t qt[64], zz[64];
    _mm_storeu_si128((__m128i*)(qt +  0), r0); _mm_storeu_si128((__m128i*)(qt +  8), r1);
    _mm_storeu_si128((__m128i*)(qt + 16), r2); _mm_storeu_si128((__m128i*)(qt + 24), r3);
    _mm_storeu_si128((__m128i*)(qt + 32), r4); _mm_storeu_si128((__m128i*)(qt + 40), r5);
    _mm_storeu_si128((__m128i*)(qt + 48), r6); _mm_storeu_si128((__m128i*)(qt + 56), r7);
    for (int i = 0; i < 64; ++i) zz[i] = qt[kJpegZigZagT[i]];

    uint32_t m0 = ~(uint32_t)_mm_movemask_epi8(_mm_packs_epi16(
        _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(zz +  0)), v_zero),
        _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(zz +  8)), v_zero))) & 0xFFFFu;
    uint32_t m1 = ~(uint32_t)_mm_movemask_epi8(_mm_packs_epi16(
        _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(zz + 16)), v_zero),
        _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(zz + 24)), v_zero))) & 0xFFFFu;
    uint32_t m2 = ~(uint32_t)_mm_movemask_epi8(_mm_packs_epi16(
        _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(zz + 32)), v_zero),
        _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(zz + 40)), v_zero))) & 0xFFFFu;
    uint32_t m3 = ~(uint32_t)_mm_movemask_epi8(_mm_packs_epi16(
        _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(zz + 48)), v_zero),
        _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(zz + 56)), v_zero))) & 0xFFFFu;
    uint64_t nz_mask = (uint64_t)m0 | ((uint64_t)m1 << 16) | ((uint64_t)m2 << 32) | ((uint64_t)m3 << 48);

    return fj_encode_zz_block_2x(zz, nz_mask, dc_pred, dc_h, ac_h, dst, io_bbuf, io_bcnt);
}
#else
static inline void fj_llm_1d_scalar(const int16_t in[8], int16_t out[8], int is_pass2) {
    int32_t t0 = in[0] + in[7], t7 = in[0] - in[7];
    int32_t t1 = in[1] + in[6], t6 = in[1] - in[6];
    int32_t t2 = in[2] + in[5], t5 = in[2] - in[5];
    int32_t t3 = in[3] + in[4], t4 = in[3] - in[4];
    int32_t t10 = t0 + t3, t13 = t0 - t3;
    int32_t t11 = t1 + t2, t12 = t1 - t2;
    int32_t rnd = is_pass2 ? 16384 : 1024;
    int sh = is_pass2 ? 15 : 11;
    out[0] = (int16_t)(is_pass2 ? ((t10 + t11 + 2) >> 2) : ((t10 + t11) << 2));
    out[4] = (int16_t)(is_pass2 ? ((t10 - t11 + 2) >> 2) : ((t10 - t11) << 2));
    out[2] = (int16_t)((t13 * 10703 + t12 * 4433 + rnd) >> sh);
    out[6] = (int16_t)((t13 * 4433 - t12 * 10703 + rnd) >> sh);
    out[1] = (int16_t)((t7 * 11363 + t6 * 9633 + t5 * 6436 + t4 * 2260 + rnd) >> sh);
    out[3] = (int16_t)((t7 * 9633 - t6 * 2260 - t5 * 11363 - t4 * 6436 + rnd) >> sh);
    out[5] = (int16_t)((t7 * 6436 - t6 * 11363 + t5 * 2260 + t4 * 9633 + rnd) >> sh);
    out[7] = (int16_t)((t7 * 2260 - t6 * 6436 + t5 * 9633 - t4 * 11363 + rnd) >> sh);
}

static inline uint8_t* fj_encode_block_llm_sse2(
    const uint8_t* src_plane,
    int32_t plane_stride,
    unsigned repeated_rows,
    const uint16_t corr_t[64],
    const uint16_t recip_t[64],
    const uint16_t smul_t[64],
    int32_t* dc_pred,
    const fj_huff_lut_t* dc_h,
    const fj_huff_lut_t* ac_h,
    uint8_t* dst,
    uint64_t* io_bbuf,
    int* io_bcnt
) {
    if (repeated_rows != 0) {
        int r;
        for (r = 1; r < 8; ++r) {
            if (!(repeated_rows & (1u << r)) &&
                memcmp(src_plane, src_plane + (size_t)r * (size_t)plane_stride, 8) != 0) break;
        }
        if (r == 8) {
            return fj_encode_block_row_const_fast(
                src_plane, corr_t, recip_t, smul_t, dc_pred, dc_h, ac_h, dst, io_bbuf, io_bcnt);
        }
    }
    int16_t tmp[64], qt[64], zz[64];
    for (int c = 0; c < 8; ++c) {
        int16_t col[8], out[8];
        for (int r = 0; r < 8; ++r) col[r] = (int16_t)src_plane[(size_t)r * (size_t)plane_stride + (size_t)c] - 128;
        fj_llm_1d_scalar(col, out, 0);
        for (int r = 0; r < 8; ++r) tmp[c * 8 + r] = out[r];
    }
    for (int u = 0; u < 8; ++u) {
        int16_t col[8], out[8];
        for (int v = 0; v < 8; ++v) col[v] = tmp[v * 8 + u];
        fj_llm_1d_scalar(col, out, 1);
        for (int v = 0; v < 8; ++v) {
            int idx = v * 8 + u;
            qt[idx] = fj_quant_scalar_exact(out[v], corr_t[idx], recip_t[idx], smul_t[idx]);
        }
    }
    uint64_t nz_mask = 0ULL;
    for (int i = 0; i < 64; ++i) {
        zz[i] = qt[kJpegZigZagT[i]];
        if (zz[i] != 0) nz_mask |= (1ULL << i);
    }
    return fj_encode_zz_block_2x(zz, nz_mask, dc_pred, dc_h, ac_h, dst, io_bbuf, io_bcnt);
}
#endif

/* Unpack a single 16x8 UYVY or YYUV MCU (used for right-edge partial MCUs and SSE2 fallback) */
static inline void fj_unpack_422_mcu_edge(
    const uint8_t* const srows[8],
    int32_t x0,
    int32_t dst_w,
    int is_yyuv,
    uint8_t y_blk[8][16],
    uint8_t cb_blk[8][8],
    uint8_t cr_blk[8][8]
) {
    int32_t last_dx = dst_w - 1;
    for (int r = 0; r < 8; ++r) {
        const uint8_t* srow = srows[r];
        for (int dx = 0; dx < 16; dx += 2) {
            int32_t x = x0 + dx;
            if (x + 1 < dst_w) {
                const uint8_t* p = srow + (size_t)x * 2u;
                uint8_t y0, y1, u, v;
                if (is_yyuv) {
                    y0 = p[0]; y1 = p[1]; u = p[2]; v = p[3];
                    if ((y0 == 0 && y1 == 0 && u == 0 && v == 0) ||
                        (y0 == 0x80 && y1 == 0x80 && u == 0 && v == 0)) {
                        y0 = 0; y1 = 0; u = 0x80; v = 0x80;
                    }
                } else {
                    u = p[0]; y0 = p[1]; v = p[2]; y1 = p[3];
                    if ((u | y0 | v | y1) == 0u ||
                        (u == 0u && y0 == 0u && v == 128u && y1 == 128u) ||
                        (u == 128u && y0 == 128u && v == 0u && y1 == 0u)) {
                        y0 = 0u; y1 = 0u; u = 128u; v = 128u;
                    }
                }
                y_blk[r][dx] = y0;
                y_blk[r][dx + 1] = y1;
                cb_blk[r][dx >> 1] = u;
                cr_blk[r][dx >> 1] = v;
            } else if (x == last_dx) {
                const uint8_t* p = srow + (size_t)x * 2u;
                uint8_t y0, u, v;
                if (is_yyuv) {
                    y0 = p[0]; u = p[2]; v = p[3];
                    if ((y0 == 0 && u == 0 && v == 0) || (y0 == 0x80 && u == 0 && v == 0)) {
                        y0 = 0; u = 0x80; v = 0x80;
                    }
                } else {
                    u = p[0]; y0 = p[1]; v = p[2];
                    if ((y0 | u | v) == 0u) { u = 128u; v = 128u; }
                }
                y_blk[r][dx] = y0;
                y_blk[r][dx + 1] = y0;
                cb_blk[r][dx >> 1] = u;
                cr_blk[r][dx >> 1] = v;
            } else {
                uint8_t py = y_blk[r][dx - 1];
                uint8_t pu = cb_blk[r][(dx >> 1) - 1];
                uint8_t pv = cr_blk[r][(dx >> 1) - 1];
                y_blk[r][dx] = py;
                y_blk[r][dx + 1] = py;
                cb_blk[r][dx >> 1] = pu;
                cr_blk[r][dx >> 1] = pv;
            }
        }
    }
}

/* ==================== AVX2 2-Block L1-Fused MCU Row Encoders ==================== */
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))

#define FJ_AVX2_TRANSPOSE8X8_EPI16(r0,r1,r2,r3,r4,r5,r6,r7) do { \
    __m256i _t0=_mm256_unpacklo_epi16(r0,r1), _t1=_mm256_unpackhi_epi16(r0,r1); \
    __m256i _t2=_mm256_unpacklo_epi16(r2,r3), _t3=_mm256_unpackhi_epi16(r2,r3); \
    __m256i _t4=_mm256_unpacklo_epi16(r4,r5), _t5=_mm256_unpackhi_epi16(r4,r5); \
    __m256i _t6=_mm256_unpacklo_epi16(r6,r7), _t7=_mm256_unpackhi_epi16(r6,r7); \
    __m256i _u0=_mm256_unpacklo_epi32(_t0,_t2), _u1=_mm256_unpackhi_epi32(_t0,_t2); \
    __m256i _u2=_mm256_unpacklo_epi32(_t1,_t3), _u3=_mm256_unpackhi_epi32(_t1,_t3); \
    __m256i _u4=_mm256_unpacklo_epi32(_t4,_t6), _u5=_mm256_unpackhi_epi32(_t4,_t6); \
    __m256i _u6=_mm256_unpacklo_epi32(_t5,_t7), _u7=_mm256_unpackhi_epi32(_t5,_t7); \
    r0=_mm256_unpacklo_epi64(_u0,_u4); r1=_mm256_unpackhi_epi64(_u0,_u4); \
    r2=_mm256_unpacklo_epi64(_u1,_u5); r3=_mm256_unpackhi_epi64(_u1,_u5); \
    r4=_mm256_unpacklo_epi64(_u2,_u6); r5=_mm256_unpackhi_epi64(_u2,_u6); \
    r6=_mm256_unpacklo_epi64(_u3,_u7); r7=_mm256_unpackhi_epi64(_u3,_u7); \
} while (0)

#define FJ_AVX2_LLM_1D_PASS(r0,r1,r2,r3,r4,r5,r6,r7, IS_PASS2) do { \
    __m256i _t0=_mm256_add_epi16(r0,r7), _t7=_mm256_sub_epi16(r0,r7); \
    __m256i _t1=_mm256_add_epi16(r1,r6), _t6=_mm256_sub_epi16(r1,r6); \
    __m256i _t2=_mm256_add_epi16(r2,r5), _t5=_mm256_sub_epi16(r2,r5); \
    __m256i _t3=_mm256_add_epi16(r3,r4), _t4=_mm256_sub_epi16(r3,r4); \
    __m256i _t10=_mm256_add_epi16(_t0,_t3), _t13=_mm256_sub_epi16(_t0,_t3); \
    __m256i _t11=_mm256_add_epi16(_t1,_t2), _t12=_mm256_sub_epi16(_t1,_t2); \
    if (!(IS_PASS2)) { \
        r0=_mm256_slli_epi16(_mm256_add_epi16(_t10,_t11), 2); \
        r4=_mm256_slli_epi16(_mm256_sub_epi16(_t10,_t11), 2); \
    } else { \
        const __m256i _v2=_mm256_set1_epi16(2); \
        r0=_mm256_srai_epi16(_mm256_add_epi16(_mm256_add_epi16(_t10,_t11),_v2), 2); \
        r4=_mm256_srai_epi16(_mm256_add_epi16(_mm256_sub_epi16(_t10,_t11),_v2), 2); \
    } \
    const __m256i _rnd=_mm256_set1_epi32((IS_PASS2)?16384:1024); \
    const int _sh=(IS_PASS2)?15:11; \
    __m256i _p1312_lo=_mm256_unpacklo_epi16(_t13,_t12), _p1312_hi=_mm256_unpackhi_epi16(_t13,_t12); \
    const __m256i _k2=_mm256_set1_epi32(fj_pack_i16_pair(10703,4433)); \
    const __m256i _k6=_mm256_set1_epi32(fj_pack_i16_pair(4433,-10703)); \
    r2=_mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p1312_lo,_k2),_rnd),_sh), \
                          _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p1312_hi,_k2),_rnd),_sh)); \
    r6=_mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p1312_lo,_k6),_rnd),_sh), \
                          _mm256_srai_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p1312_hi,_k6),_rnd),_sh)); \
    __m256i _p76_lo=_mm256_unpacklo_epi16(_t7,_t6), _p76_hi=_mm256_unpackhi_epi16(_t7,_t6); \
    __m256i _p54_lo=_mm256_unpacklo_epi16(_t5,_t4), _p54_hi=_mm256_unpackhi_epi16(_t5,_t4); \
    const __m256i _k1a=_mm256_set1_epi32(fj_pack_i16_pair(11363,9633)), _k1b=_mm256_set1_epi32(fj_pack_i16_pair(6436,2260)); \
    const __m256i _k3a=_mm256_set1_epi32(fj_pack_i16_pair(9633,-2260)), _k3b=_mm256_set1_epi32(fj_pack_i16_pair(-11363,-6436)); \
    const __m256i _k5a=_mm256_set1_epi32(fj_pack_i16_pair(6436,-11363)), _k5b=_mm256_set1_epi32(fj_pack_i16_pair(2260,9633)); \
    const __m256i _k7a=_mm256_set1_epi32(fj_pack_i16_pair(2260,-6436)), _k7b=_mm256_set1_epi32(fj_pack_i16_pair(9633,-11363)); \
    r1=_mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p76_lo,_k1a),_mm256_madd_epi16(_p54_lo,_k1b)),_rnd),_sh), \
                          _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p76_hi,_k1a),_mm256_madd_epi16(_p54_hi,_k1b)),_rnd),_sh)); \
    r3=_mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p76_lo,_k3a),_mm256_madd_epi16(_p54_lo,_k3b)),_rnd),_sh), \
                          _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p76_hi,_k3a),_mm256_madd_epi16(_p54_hi,_k3b)),_rnd),_sh)); \
    r5=_mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p76_lo,_k5a),_mm256_madd_epi16(_p54_lo,_k5b)),_rnd),_sh), \
                          _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p76_hi,_k5a),_mm256_madd_epi16(_p54_hi,_k5b)),_rnd),_sh)); \
    r7=_mm256_packs_epi32(_mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p76_lo,_k7a),_mm256_madd_epi16(_p54_lo,_k7b)),_rnd),_sh), \
                          _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(_p76_hi,_k7a),_mm256_madd_epi16(_p54_hi,_k7b)),_rnd),_sh)); \
} while (0)

#define FJ_AVX2_QUANT_ROW(row, v_idx, corr, recip, smul) do { \
    __m256i _c=_mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i*)((corr) + (v_idx) * 8))); \
    __m256i _r=_mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i*)((recip) + (v_idx) * 8))); \
    __m256i _m=_mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i*)((smul) + (v_idx) * 8))); \
    __m256i _s=_mm256_srai_epi16((row), 15); \
    __m256i _a=_mm256_sub_epi16(_mm256_xor_si256((row), _s), _s); \
    __m256i _q=_mm256_mulhi_epu16(_mm256_mulhi_epu16(_mm256_add_epi16(_a, _c), _r), _m); \
    (row)=_mm256_sub_epi16(_mm256_xor_si256(_q, _s), _s); \
} while (0)

__attribute__((target("avx2,bmi,bmi2")))
static inline uint64_t fj_avx2_nz_mask64(const int16_t zz[64], __m256i v_zero) {
    __m256i m0 = _mm256_permute4x64_epi64(_mm256_packs_epi16(
        _mm256_cmpeq_epi16(_mm256_loadu_si256((const __m256i*)(zz +  0)), v_zero),
        _mm256_cmpeq_epi16(_mm256_loadu_si256((const __m256i*)(zz + 16)), v_zero)), 0xD8);
    __m256i m1 = _mm256_permute4x64_epi64(_mm256_packs_epi16(
        _mm256_cmpeq_epi16(_mm256_loadu_si256((const __m256i*)(zz + 32)), v_zero),
        _mm256_cmpeq_epi16(_mm256_loadu_si256((const __m256i*)(zz + 48)), v_zero)), 0xD8);
    return (uint64_t)(~(uint32_t)_mm256_movemask_epi8(m0))
         | ((uint64_t)(~(uint32_t)_mm256_movemask_epi8(m1)) << 32);
}

__attribute__((target("avx2,bmi,bmi2")))
static inline uint8_t* fj_avx2_dct_quant_encode_pair(
    __m256i r0, __m256i r1, __m256i r2, __m256i r3,
    __m256i r4, __m256i r5, __m256i r6, __m256i r7,
    const uint16_t corr[64], const uint16_t recip[64], const uint16_t smul[64],
    int32_t* dc_a, int32_t* dc_b,
    const fj_huff_lut_t* dc_h, const fj_huff_lut_t* ac_h,
    uint8_t* dst, uint64_t* io_bbuf, int* io_bcnt
) {
    FJ_AVX2_LLM_1D_PASS(r0,r1,r2,r3,r4,r5,r6,r7, 0);
    FJ_AVX2_TRANSPOSE8X8_EPI16(r0,r1,r2,r3,r4,r5,r6,r7);
    FJ_AVX2_LLM_1D_PASS(r0,r1,r2,r3,r4,r5,r6,r7, 1);

    FJ_AVX2_QUANT_ROW(r0, 0, corr, recip, smul);
    FJ_AVX2_QUANT_ROW(r1, 1, corr, recip, smul);
    FJ_AVX2_QUANT_ROW(r2, 2, corr, recip, smul);
    FJ_AVX2_QUANT_ROW(r3, 3, corr, recip, smul);
    FJ_AVX2_QUANT_ROW(r4, 4, corr, recip, smul);
    FJ_AVX2_QUANT_ROW(r5, 5, corr, recip, smul);
    FJ_AVX2_QUANT_ROW(r6, 6, corr, recip, smul);
    FJ_AVX2_QUANT_ROW(r7, 7, corr, recip, smul);

    int16_t qa[64], qb[64], zza[64], zzb[64];
    _mm_storeu_si128((__m128i*)(qa +  0), _mm256_castsi256_si128(r0)); _mm_storeu_si128((__m128i*)(qb +  0), _mm256_extracti128_si256(r0, 1));
    _mm_storeu_si128((__m128i*)(qa +  8), _mm256_castsi256_si128(r1)); _mm_storeu_si128((__m128i*)(qb +  8), _mm256_extracti128_si256(r1, 1));
    _mm_storeu_si128((__m128i*)(qa + 16), _mm256_castsi256_si128(r2)); _mm_storeu_si128((__m128i*)(qb + 16), _mm256_extracti128_si256(r2, 1));
    _mm_storeu_si128((__m128i*)(qa + 24), _mm256_castsi256_si128(r3)); _mm_storeu_si128((__m128i*)(qb + 24), _mm256_extracti128_si256(r3, 1));
    _mm_storeu_si128((__m128i*)(qa + 32), _mm256_castsi256_si128(r4)); _mm_storeu_si128((__m128i*)(qb + 32), _mm256_extracti128_si256(r4, 1));
    _mm_storeu_si128((__m128i*)(qa + 40), _mm256_castsi256_si128(r5)); _mm_storeu_si128((__m128i*)(qb + 40), _mm256_extracti128_si256(r5, 1));
    _mm_storeu_si128((__m128i*)(qa + 48), _mm256_castsi256_si128(r6)); _mm_storeu_si128((__m128i*)(qb + 48), _mm256_extracti128_si256(r6, 1));
    _mm_storeu_si128((__m128i*)(qa + 56), _mm256_castsi256_si128(r7)); _mm_storeu_si128((__m128i*)(qb + 56), _mm256_extracti128_si256(r7, 1));

    for (int i = 0; i < 64; ++i) {
        int idx = kJpegZigZagT[i];
        zza[i] = qa[idx];
        zzb[i] = qb[idx];
    }
    const __m256i v_zero = _mm256_setzero_si256();
    uint64_t nza = fj_avx2_nz_mask64(zza, v_zero);
    uint64_t nzb = fj_avx2_nz_mask64(zzb, v_zero);
    dst = fj_encode_zz_block_2x(zza, nza, dc_a, dc_h, ac_h, dst, io_bbuf, io_bcnt);
    dst = fj_encode_zz_block_2x(zzb, nzb, dc_b, dc_h, ac_h, dst, io_bbuf, io_bcnt);
    return dst;
}

__attribute__((target("avx2,bmi,bmi2")))
static void fj_encode_422_mcu_row_avx2(
    const fj_builtin_job_t* job,
    const uint8_t* const srows[8],
    int is_yyuv,
    int32_t* dc_y, int32_t* dc_cb, int32_t* dc_cr,
    fj_bitwriter_t* bw
) {
    int32_t full_mcus = job->dst_w >> 4;
    const __m256i v_zero = _mm256_setzero_si256();
    const __m256i v_128  = _mm256_set1_epi16(128);
    const __m256i v_00FF = _mm256_set1_epi16(0x00FF);
    const __m256i v_blk1 = _mm256_set1_epi32((int)0x80800000u);
    const __m256i v_blk2 = _mm256_set1_epi32(0x00008080);
    const __m256i v_neut_uyvy = _mm256_set1_epi32(0x00800080);
    const __m256i v_neut_yyuv = _mm256_set1_epi32((int)0x80800000u);
    const __m256i v_shuf_uyvy_uv = _mm256_setr_epi8(
        0,1, 4,5, 8,9, 12,13,  2,3, 6,7, 10,11, 14,15,
        0,1, 4,5, 8,9, 12,13,  2,3, 6,7, 10,11, 14,15
    );
    const __m256i v_shuf_yyuv_y = _mm256_setr_epi8(
        0,-1, 1,-1, 4,-1, 5,-1, 8,-1, 9,-1, 12,-1, 13,-1,
        0,-1, 1,-1, 4,-1, 5,-1, 8,-1, 9,-1, 12,-1, 13,-1
    );
    const __m256i v_shuf_yyuv_uv = _mm256_setr_epi8(
        2,-1, 6,-1, 10,-1, 14,-1, 3,-1, 7,-1, 11,-1, 15,-1,
        2,-1, 6,-1, 10,-1, 14,-1, 3,-1, 7,-1, 11,-1, 15,-1
    );

    uint64_t bbuf = bw->bit_buf;
    int bcnt = bw->bit_cnt;

    for (int32_t mc = 0; mc < full_mcus; ++mc) {
        if (bw->len + 2048u > bw->cap && !fj_bw_reserve(bw, 65536u)) return;
        uint8_t* mcu_start = bw->data + bw->len;
        uint8_t* dst = mcu_start;
        size_t xoff = (size_t)mc * 32u;

        __m256i y[8], c[8];
        if (!is_yyuv) {
            for (int r = 0; r < 8; ++r) {
                __m256i v = _mm256_loadu_si256((const __m256i*)(srows[r] + xoff));
                __m256i m = _mm256_or_si256(_mm256_cmpeq_epi32(v, v_zero),
                            _mm256_or_si256(_mm256_cmpeq_epi32(v, v_blk1), _mm256_cmpeq_epi32(v, v_blk2)));
                v = _mm256_or_si256(_mm256_andnot_si256(m, v), _mm256_and_si256(m, v_neut_uyvy));
                y[r] = _mm256_sub_epi16(_mm256_srli_epi16(v, 8), v_128);
                __m256i uv = _mm256_shuffle_epi8(_mm256_and_si256(v, v_00FF), v_shuf_uyvy_uv);
                c[r] = _mm256_sub_epi16(_mm256_permute4x64_epi64(uv, 0xD8), v_128);
            }
        } else {
            for (int r = 0; r < 8; ++r) {
                __m256i v = _mm256_loadu_si256((const __m256i*)(srows[r] + xoff));
                __m256i m = _mm256_or_si256(_mm256_cmpeq_epi32(v, v_zero), _mm256_cmpeq_epi32(v, v_blk2));
                v = _mm256_or_si256(_mm256_andnot_si256(m, v), _mm256_and_si256(m, v_neut_yyuv));
                y[r] = _mm256_sub_epi16(_mm256_shuffle_epi8(v, v_shuf_yyuv_y), v_128);
                __m256i uv = _mm256_shuffle_epi8(v, v_shuf_yyuv_uv);
                c[r] = _mm256_sub_epi16(_mm256_permute4x64_epi64(uv, 0xD8), v_128);
            }
        }

        dst = fj_avx2_dct_quant_encode_pair(
            y[0],y[1],y[2],y[3],y[4],y[5],y[6],y[7],
            job->corr_y, job->recip_y, job->smul_y,
            dc_y, dc_y, &job->dc_luma_huff, &job->ac_luma_huff, dst, &bbuf, &bcnt);
        dst = fj_avx2_dct_quant_encode_pair(
            c[0],c[1],c[2],c[3],c[4],c[5],c[6],c[7],
            job->corr_c, job->recip_c, job->smul_c,
            dc_cb, dc_cr, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);

        dst = fj_stuff_ff_inplace_avx2(mcu_start, dst);
        bw->len = (size_t)(dst - bw->data);
    }

    /* Right-edge partial MCU if dst_w is not a multiple of 16 */
    if (full_mcus < job->mcu_cols) {
        if (bw->len + 2048u > bw->cap && !fj_bw_reserve(bw, 65536u)) return;
        uint8_t y_blk[8][16], cb_blk[8][8], cr_blk[8][8];
        fj_unpack_422_mcu_edge(srows, full_mcus * 16, job->dst_w, is_yyuv, y_blk, cb_blk, cr_blk);
        uint8_t* mcu_start = bw->data + bw->len;
        uint8_t* dst = mcu_start;
        dst = fj_encode_block_llm_sse2(&y_blk[0][0],  16, 0, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
        dst = fj_encode_block_llm_sse2(&y_blk[0][8],  16, 0, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
        dst = fj_encode_block_llm_sse2(&cb_blk[0][0],  8, 0, job->corr_c, job->recip_c, job->smul_c, dc_cb, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
        dst = fj_encode_block_llm_sse2(&cr_blk[0][0],  8, 0, job->corr_c, job->recip_c, job->smul_c, dc_cr, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
        dst = fj_stuff_ff_inplace_avx2(mcu_start, dst);
        bw->len = (size_t)(dst - bw->data);
    }

    bw->bit_buf = bbuf;
    bw->bit_cnt = bcnt;
}

__attribute__((target("avx2,bmi,bmi2")))
static void fj_encode_planar_mcu_row_avx2(
    const fj_builtin_job_t* job,
    const uint8_t* y_strip, const uint8_t* cb_strip, const uint8_t* cr_strip,
    int32_t aw, int32_t cw,
    unsigned repeated_rows,
    int32_t* dc_y, int32_t* dc_cb, int32_t* dc_cr,
    fj_bitwriter_t* bw
) {
    const __m256i v_128 = _mm256_set1_epi16(128);
    uint64_t bbuf = bw->bit_buf;
    int bcnt = bw->bit_cnt;

    for (int32_t mc = 0; mc < job->mcu_cols; ++mc) {
        if (bw->len + 2048u > bw->cap && !fj_bw_reserve(bw, 65536u)) return;
        uint8_t* mcu_start = bw->data + bw->len;
        uint8_t* dst = mcu_start;
        int32_t x0 = mc * 16, cx0 = mc * 8;

        if (repeated_rows != 0) {
            dst = fj_encode_block_llm_sse2(y_strip + x0,     aw, repeated_rows, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
            dst = fj_encode_block_llm_sse2(y_strip + x0 + 8, aw, repeated_rows, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
            dst = fj_encode_block_llm_sse2(cb_strip + cx0,   cw, repeated_rows, job->corr_c, job->recip_c, job->smul_c, dc_cb, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
            dst = fj_encode_block_llm_sse2(cr_strip + cx0,   cw, repeated_rows, job->corr_c, job->recip_c, job->smul_c, dc_cr, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
        } else {
            __m256i y[8], c[8];
            for (int r = 0; r < 8; ++r) {
                __m128i y16 = _mm_loadu_si128((const __m128i*)(y_strip + (size_t)r * (size_t)aw + (size_t)x0));
                y[r] = _mm256_sub_epi16(_mm256_cvtepu8_epi16(y16), v_128);
                __m128i cb8 = _mm_loadl_epi64((const __m128i*)(cb_strip + (size_t)r * (size_t)cw + (size_t)cx0));
                __m128i cr8 = _mm_loadl_epi64((const __m128i*)(cr_strip + (size_t)r * (size_t)cw + (size_t)cx0));
                c[r] = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_unpacklo_epi64(cb8, cr8)), v_128);
            }
            dst = fj_avx2_dct_quant_encode_pair(
                y[0],y[1],y[2],y[3],y[4],y[5],y[6],y[7],
                job->corr_y, job->recip_y, job->smul_y,
                dc_y, dc_y, &job->dc_luma_huff, &job->ac_luma_huff, dst, &bbuf, &bcnt);
            dst = fj_avx2_dct_quant_encode_pair(
                c[0],c[1],c[2],c[3],c[4],c[5],c[6],c[7],
                job->corr_c, job->recip_c, job->smul_c,
                dc_cb, dc_cr, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
        }
        dst = fj_stuff_ff_inplace_avx2(mcu_start, dst);
        bw->len = (size_t)(dst - bw->data);
    }

    bw->bit_buf = bbuf;
    bw->bit_cnt = bcnt;
}

/* ==================== AVX-512BW+VL 4-Block L1-Fused MCU Row Encoders ==================== */
#define FJ_AVX512_TRANSPOSE8X8_EPI16(r0,r1,r2,r3,r4,r5,r6,r7) do { \
    __m512i _t0=_mm512_unpacklo_epi16(r0,r1), _t1=_mm512_unpackhi_epi16(r0,r1); \
    __m512i _t2=_mm512_unpacklo_epi16(r2,r3), _t3=_mm512_unpackhi_epi16(r2,r3); \
    __m512i _t4=_mm512_unpacklo_epi16(r4,r5), _t5=_mm512_unpackhi_epi16(r4,r5); \
    __m512i _t6=_mm512_unpacklo_epi16(r6,r7), _t7=_mm512_unpackhi_epi16(r6,r7); \
    __m512i _u0=_mm512_unpacklo_epi32(_t0,_t2), _u1=_mm512_unpackhi_epi32(_t0,_t2); \
    __m512i _u2=_mm512_unpacklo_epi32(_t1,_t3), _u3=_mm512_unpackhi_epi32(_t1,_t3); \
    __m512i _u4=_mm512_unpacklo_epi32(_t4,_t6), _u5=_mm512_unpackhi_epi32(_t4,_t6); \
    __m512i _u6=_mm512_unpacklo_epi32(_t5,_t7), _u7=_mm512_unpackhi_epi32(_t5,_t7); \
    r0=_mm512_unpacklo_epi64(_u0,_u4); r1=_mm512_unpackhi_epi64(_u0,_u4); \
    r2=_mm512_unpacklo_epi64(_u1,_u5); r3=_mm512_unpackhi_epi64(_u1,_u5); \
    r4=_mm512_unpacklo_epi64(_u2,_u6); r5=_mm512_unpackhi_epi64(_u2,_u6); \
    r6=_mm512_unpacklo_epi64(_u3,_u7); r7=_mm512_unpackhi_epi64(_u3,_u7); \
} while (0)

#define FJ_AVX512_LLM_1D_PASS(r0,r1,r2,r3,r4,r5,r6,r7, IS_PASS2) do { \
    __m512i _t0=_mm512_add_epi16(r0,r7), _t7=_mm512_sub_epi16(r0,r7); \
    __m512i _t1=_mm512_add_epi16(r1,r6), _t6=_mm512_sub_epi16(r1,r6); \
    __m512i _t2=_mm512_add_epi16(r2,r5), _t5=_mm512_sub_epi16(r2,r5); \
    __m512i _t3=_mm512_add_epi16(r3,r4), _t4=_mm512_sub_epi16(r3,r4); \
    __m512i _t10=_mm512_add_epi16(_t0,_t3), _t13=_mm512_sub_epi16(_t0,_t3); \
    __m512i _t11=_mm512_add_epi16(_t1,_t2), _t12=_mm512_sub_epi16(_t1,_t2); \
    if (!(IS_PASS2)) { \
        r0=_mm512_slli_epi16(_mm512_add_epi16(_t10,_t11), 2); \
        r4=_mm512_slli_epi16(_mm512_sub_epi16(_t10,_t11), 2); \
    } else { \
        const __m512i _v2=_mm512_set1_epi16(2); \
        r0=_mm512_srai_epi16(_mm512_add_epi16(_mm512_add_epi16(_t10,_t11),_v2), 2); \
        r4=_mm512_srai_epi16(_mm512_add_epi16(_mm512_sub_epi16(_t10,_t11),_v2), 2); \
    } \
    const __m512i _rnd=_mm512_set1_epi32((IS_PASS2)?16384:1024); \
    const int _sh=(IS_PASS2)?15:11; \
    __m512i _p1312_lo=_mm512_unpacklo_epi16(_t13,_t12), _p1312_hi=_mm512_unpackhi_epi16(_t13,_t12); \
    const __m512i _k2=_mm512_set1_epi32(fj_pack_i16_pair(10703,4433)); \
    const __m512i _k6=_mm512_set1_epi32(fj_pack_i16_pair(4433,-10703)); \
    r2=_mm512_packs_epi32(_mm512_srai_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p1312_lo,_k2),_rnd),_sh), \
                          _mm512_srai_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p1312_hi,_k2),_rnd),_sh)); \
    r6=_mm512_packs_epi32(_mm512_srai_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p1312_lo,_k6),_rnd),_sh), \
                          _mm512_srai_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p1312_hi,_k6),_rnd),_sh)); \
    __m512i _p76_lo=_mm512_unpacklo_epi16(_t7,_t6), _p76_hi=_mm512_unpackhi_epi16(_t7,_t6); \
    __m512i _p54_lo=_mm512_unpacklo_epi16(_t5,_t4), _p54_hi=_mm512_unpackhi_epi16(_t5,_t4); \
    const __m512i _k1a=_mm512_set1_epi32(fj_pack_i16_pair(11363,9633)), _k1b=_mm512_set1_epi32(fj_pack_i16_pair(6436,2260)); \
    const __m512i _k3a=_mm512_set1_epi32(fj_pack_i16_pair(9633,-2260)), _k3b=_mm512_set1_epi32(fj_pack_i16_pair(-11363,-6436)); \
    const __m512i _k5a=_mm512_set1_epi32(fj_pack_i16_pair(6436,-11363)), _k5b=_mm512_set1_epi32(fj_pack_i16_pair(2260,9633)); \
    const __m512i _k7a=_mm512_set1_epi32(fj_pack_i16_pair(2260,-6436)), _k7b=_mm512_set1_epi32(fj_pack_i16_pair(9633,-11363)); \
    r1=_mm512_packs_epi32(_mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p76_lo,_k1a),_mm512_madd_epi16(_p54_lo,_k1b)),_rnd),_sh), \
                          _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p76_hi,_k1a),_mm512_madd_epi16(_p54_hi,_k1b)),_rnd),_sh)); \
    r3=_mm512_packs_epi32(_mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p76_lo,_k3a),_mm512_madd_epi16(_p54_lo,_k3b)),_rnd),_sh), \
                          _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p76_hi,_k3a),_mm512_madd_epi16(_p54_hi,_k3b)),_rnd),_sh)); \
    r5=_mm512_packs_epi32(_mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p76_lo,_k5a),_mm512_madd_epi16(_p54_lo,_k5b)),_rnd),_sh), \
                          _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p76_hi,_k5a),_mm512_madd_epi16(_p54_hi,_k5b)),_rnd),_sh)); \
    r7=_mm512_packs_epi32(_mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p76_lo,_k7a),_mm512_madd_epi16(_p54_lo,_k7b)),_rnd),_sh), \
                          _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_madd_epi16(_p76_hi,_k7a),_mm512_madd_epi16(_p54_hi,_k7b)),_rnd),_sh)); \
} while (0)

#define FJ_AVX512_QUANT_ROW(row, v_idx, job_p) do { \
    __m512i _c=_mm512_loadu_si512((const void*)(job_p)->corr_512[v_idx]); \
    __m512i _r=_mm512_loadu_si512((const void*)(job_p)->recip_512[v_idx]); \
    __m512i _m=_mm512_loadu_si512((const void*)(job_p)->smul_512[v_idx]); \
    __m512i _s=_mm512_srai_epi16((row), 15); \
    __m512i _a=_mm512_sub_epi16(_mm512_xor_si512((row), _s), _s); \
    __m512i _q=_mm512_mulhi_epu16(_mm512_mulhi_epu16(_mm512_add_epi16(_a, _c), _r), _m); \
    (row)=_mm512_sub_epi16(_mm512_xor_si512(_q, _s), _s); \
} while (0)

__attribute__((target("avx512f,avx512bw,avx512vl,bmi,bmi2")))
static inline uint8_t* fj_avx512_dct_quant_encode_mcu(
    __m512i m0, __m512i m1, __m512i m2, __m512i m3,
    __m512i m4, __m512i m5, __m512i m6, __m512i m7,
    const fj_builtin_job_t* job,
    __m512i v_zzt_lo, __m512i v_zzt_hi, __m512i v_zero512,
    int32_t* dc_y, int32_t* dc_cb, int32_t* dc_cr,
    uint8_t* dst, uint64_t* io_bbuf, int* io_bcnt
) {
    FJ_AVX512_LLM_1D_PASS(m0,m1,m2,m3,m4,m5,m6,m7, 0);
    FJ_AVX512_TRANSPOSE8X8_EPI16(m0,m1,m2,m3,m4,m5,m6,m7);
    FJ_AVX512_LLM_1D_PASS(m0,m1,m2,m3,m4,m5,m6,m7, 1);

    FJ_AVX512_QUANT_ROW(m0, 0, job); FJ_AVX512_QUANT_ROW(m1, 1, job);
    FJ_AVX512_QUANT_ROW(m2, 2, job); FJ_AVX512_QUANT_ROW(m3, 3, job);
    FJ_AVX512_QUANT_ROW(m4, 4, job); FJ_AVX512_QUANT_ROW(m5, 5, job);
    FJ_AVX512_QUANT_ROW(m6, 6, job); FJ_AVX512_QUANT_ROW(m7, 7, job);

    /* De-interleave [Y0|Y1|Cb|Cr] across 128-bit lanes into 4 contiguous 64-coeff blocks */
    __m512i a0 = _mm512_shuffle_i64x2(m0, m1, 0x44);
    __m512i a1 = _mm512_shuffle_i64x2(m0, m1, 0xEE);
    __m512i a2 = _mm512_shuffle_i64x2(m2, m3, 0x44);
    __m512i a3 = _mm512_shuffle_i64x2(m2, m3, 0xEE);
    __m512i lo[4] = {
        _mm512_shuffle_i64x2(a0, a2, 0x88),
        _mm512_shuffle_i64x2(a0, a2, 0xDD),
        _mm512_shuffle_i64x2(a1, a3, 0x88),
        _mm512_shuffle_i64x2(a1, a3, 0xDD)
    };

    __m512i b0 = _mm512_shuffle_i64x2(m4, m5, 0x44);
    __m512i b1 = _mm512_shuffle_i64x2(m4, m5, 0xEE);
    __m512i b2 = _mm512_shuffle_i64x2(m6, m7, 0x44);
    __m512i b3 = _mm512_shuffle_i64x2(m6, m7, 0xEE);
    __m512i hi[4] = {
        _mm512_shuffle_i64x2(b0, b2, 0x88),
        _mm512_shuffle_i64x2(b0, b2, 0xDD),
        _mm512_shuffle_i64x2(b1, b3, 0x88),
        _mm512_shuffle_i64x2(b1, b3, 0xDD)
    };

    int16_t zz[64];
    for (int k = 0; k < 4; ++k) {
        __m512i zl = _mm512_permutex2var_epi16(lo[k], v_zzt_lo, hi[k]);
        __m512i zh = _mm512_permutex2var_epi16(lo[k], v_zzt_hi, hi[k]);
        uint64_t nz = (uint64_t)(uint32_t)_mm512_cmpneq_epi16_mask(zl, v_zero512)
                    | ((uint64_t)(uint32_t)_mm512_cmpneq_epi16_mask(zh, v_zero512) << 32);
        _mm512_storeu_si512((void*)(zz + 0), zl);
        if (nz >> 32) _mm512_storeu_si512((void*)(zz + 32), zh);
        int32_t* dcp = (k < 2) ? dc_y : (k == 2 ? dc_cb : dc_cr);
        const fj_huff_lut_t* dch = (k < 2) ? &job->dc_luma_huff : &job->dc_chroma_huff;
        const fj_huff_lut_t* ach = (k < 2) ? &job->ac_luma_huff : &job->ac_chroma_huff;
        dst = fj_encode_zz_block_2x(zz, nz, dcp, dch, ach, dst, io_bbuf, io_bcnt);
    }
    return dst;
}

__attribute__((target("avx512f,avx512bw,avx512vl,bmi,bmi2")))
static void fj_encode_422_mcu_row_avx512(
    const fj_builtin_job_t* job,
    const uint8_t* const srows[8],
    int is_yyuv,
    int32_t* dc_y, int32_t* dc_cb, int32_t* dc_cr,
    fj_bitwriter_t* bw
) {
    int32_t full_mcus = job->dst_w >> 4;
    const __m256i v_zero = _mm256_setzero_si256();
    const __m256i v_128  = _mm256_set1_epi16(128);
    const __m256i v_00FF = _mm256_set1_epi16(0x00FF);
    const __m256i v_blk1 = _mm256_set1_epi32((int)0x80800000u);
    const __m256i v_blk2 = _mm256_set1_epi32(0x00008080);
    const __m256i v_neut_uyvy = _mm256_set1_epi32(0x00800080);
    const __m256i v_neut_yyuv = _mm256_set1_epi32((int)0x80800000u);
    const __m256i v_shuf_uyvy_uv = _mm256_setr_epi8(
        0,1, 4,5, 8,9, 12,13,  2,3, 6,7, 10,11, 14,15,
        0,1, 4,5, 8,9, 12,13,  2,3, 6,7, 10,11, 14,15
    );
    const __m256i v_shuf_yyuv_y = _mm256_setr_epi8(
        0,-1, 1,-1, 4,-1, 5,-1, 8,-1, 9,-1, 12,-1, 13,-1,
        0,-1, 1,-1, 4,-1, 5,-1, 8,-1, 9,-1, 12,-1, 13,-1
    );
    const __m256i v_shuf_yyuv_uv = _mm256_setr_epi8(
        2,-1, 6,-1, 10,-1, 14,-1, 3,-1, 7,-1, 11,-1, 15,-1,
        2,-1, 6,-1, 10,-1, 14,-1, 3,-1, 7,-1, 11,-1, 15,-1
    );
    const __m512i v_zzt_lo  = _mm512_loadu_si512((const void*)(kJpegZigZagT + 0));
    const __m512i v_zzt_hi  = _mm512_loadu_si512((const void*)(kJpegZigZagT + 32));
    const __m512i v_zero512 = _mm512_setzero_si512();

    uint64_t bbuf = bw->bit_buf;
    int bcnt = bw->bit_cnt;

    for (int32_t mc = 0; mc < full_mcus; ++mc) {
        if (bw->len + 2048u > bw->cap && !fj_bw_reserve(bw, 65536u)) return;
        uint8_t* mcu_start = bw->data + bw->len;
        uint8_t* dst = mcu_start;
        size_t xoff = (size_t)mc * 32u;

        __m512i m[8];
        if (!is_yyuv) {
            for (int r = 0; r < 8; ++r) {
                __m256i v = _mm256_loadu_si256((const __m256i*)(srows[r] + xoff));
                __mmask8 mk = _mm256_cmpeq_epi32_mask(v, v_zero)
                            | _mm256_cmpeq_epi32_mask(v, v_blk1)
                            | _mm256_cmpeq_epi32_mask(v, v_blk2);
                v = _mm256_mask_mov_epi32(v, mk, v_neut_uyvy);
                __m256i y  = _mm256_sub_epi16(_mm256_srli_epi16(v, 8), v_128);
                __m256i uv = _mm256_shuffle_epi8(_mm256_and_si256(v, v_00FF), v_shuf_uyvy_uv);
                __m256i c  = _mm256_sub_epi16(_mm256_permute4x64_epi64(uv, 0xD8), v_128);
                m[r] = _mm512_inserti64x4(_mm512_castsi256_si512(y), c, 1);
            }
        } else {
            for (int r = 0; r < 8; ++r) {
                __m256i v = _mm256_loadu_si256((const __m256i*)(srows[r] + xoff));
                __mmask8 mk = _mm256_cmpeq_epi32_mask(v, v_zero)
                            | _mm256_cmpeq_epi32_mask(v, v_blk2);
                v = _mm256_mask_mov_epi32(v, mk, v_neut_yyuv);
                __m256i y  = _mm256_sub_epi16(_mm256_shuffle_epi8(v, v_shuf_yyuv_y), v_128);
                __m256i uv = _mm256_shuffle_epi8(v, v_shuf_yyuv_uv);
                __m256i c  = _mm256_sub_epi16(_mm256_permute4x64_epi64(uv, 0xD8), v_128);
                m[r] = _mm512_inserti64x4(_mm512_castsi256_si512(y), c, 1);
            }
        }

        dst = fj_avx512_dct_quant_encode_mcu(
            m[0],m[1],m[2],m[3],m[4],m[5],m[6],m[7],
            job, v_zzt_lo, v_zzt_hi, v_zero512,
            dc_y, dc_cb, dc_cr, dst, &bbuf, &bcnt);

        dst = fj_stuff_ff_inplace_avx512(mcu_start, dst);
        bw->len = (size_t)(dst - bw->data);
    }

    if (full_mcus < job->mcu_cols) {
        if (bw->len + 2048u > bw->cap && !fj_bw_reserve(bw, 65536u)) return;
        uint8_t y_blk[8][16], cb_blk[8][8], cr_blk[8][8];
        fj_unpack_422_mcu_edge(srows, full_mcus * 16, job->dst_w, is_yyuv, y_blk, cb_blk, cr_blk);
        uint8_t* mcu_start = bw->data + bw->len;
        uint8_t* dst = mcu_start;
        dst = fj_encode_block_llm_sse2(&y_blk[0][0],  16, 0, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
        dst = fj_encode_block_llm_sse2(&y_blk[0][8],  16, 0, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
        dst = fj_encode_block_llm_sse2(&cb_blk[0][0],  8, 0, job->corr_c, job->recip_c, job->smul_c, dc_cb, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
        dst = fj_encode_block_llm_sse2(&cr_blk[0][0],  8, 0, job->corr_c, job->recip_c, job->smul_c, dc_cr, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
        dst = fj_stuff_ff_inplace_avx512(mcu_start, dst);
        bw->len = (size_t)(dst - bw->data);
    }

    bw->bit_buf = bbuf;
    bw->bit_cnt = bcnt;
}

__attribute__((target("avx512f,avx512bw,avx512vl,bmi,bmi2")))
static void fj_encode_planar_mcu_row_avx512(
    const fj_builtin_job_t* job,
    const uint8_t* y_strip, const uint8_t* cb_strip, const uint8_t* cr_strip,
    int32_t aw, int32_t cw,
    unsigned repeated_rows,
    int32_t* dc_y, int32_t* dc_cb, int32_t* dc_cr,
    fj_bitwriter_t* bw
) {
    const __m512i v_128_512 = _mm512_set1_epi16(128);
    const __m512i v_zzt_lo  = _mm512_loadu_si512((const void*)(kJpegZigZagT + 0));
    const __m512i v_zzt_hi  = _mm512_loadu_si512((const void*)(kJpegZigZagT + 32));
    const __m512i v_zero512 = _mm512_setzero_si512();
    uint64_t bbuf = bw->bit_buf;
    int bcnt = bw->bit_cnt;

    for (int32_t mc = 0; mc < job->mcu_cols; ++mc) {
        if (bw->len + 2048u > bw->cap && !fj_bw_reserve(bw, 65536u)) return;
        uint8_t* mcu_start = bw->data + bw->len;
        uint8_t* dst = mcu_start;
        int32_t x0 = mc * 16, cx0 = mc * 8;

        if (repeated_rows != 0) {
            dst = fj_encode_block_llm_sse2(y_strip + x0,     aw, repeated_rows, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
            dst = fj_encode_block_llm_sse2(y_strip + x0 + 8, aw, repeated_rows, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
            dst = fj_encode_block_llm_sse2(cb_strip + cx0,   cw, repeated_rows, job->corr_c, job->recip_c, job->smul_c, dc_cb, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
            dst = fj_encode_block_llm_sse2(cr_strip + cx0,   cw, repeated_rows, job->corr_c, job->recip_c, job->smul_c, dc_cr, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
        } else {
            __m512i m[8];
            for (int r = 0; r < 8; ++r) {
                __m128i y16 = _mm_loadu_si128((const __m128i*)(y_strip + (size_t)r * (size_t)aw + (size_t)x0));
                __m128i cb8 = _mm_loadl_epi64((const __m128i*)(cb_strip + (size_t)r * (size_t)cw + (size_t)cx0));
                __m128i cr8 = _mm_loadl_epi64((const __m128i*)(cr_strip + (size_t)r * (size_t)cw + (size_t)cx0));
                __m256i pack32 = _mm256_inserti128_si256(_mm256_castsi128_si256(y16), _mm_unpacklo_epi64(cb8, cr8), 1);
                m[r] = _mm512_sub_epi16(_mm512_cvtepu8_epi16(pack32), v_128_512);
            }
            dst = fj_avx512_dct_quant_encode_mcu(
                m[0],m[1],m[2],m[3],m[4],m[5],m[6],m[7],
                job, v_zzt_lo, v_zzt_hi, v_zero512,
                dc_y, dc_cb, dc_cr, dst, &bbuf, &bcnt);
        }
        dst = fj_stuff_ff_inplace_avx512(mcu_start, dst);
        bw->len = (size_t)(dst - bw->data);
    }

    bw->bit_buf = bbuf;
    bw->bit_cnt = bcnt;
}
#endif

static void fj_encode_422_mcu_row_sse2(
    const fj_builtin_job_t* job,
    const uint8_t* const srows[8],
    int is_yyuv,
    int32_t* dc_y, int32_t* dc_cb, int32_t* dc_cr,
    fj_bitwriter_t* bw
) {
    uint64_t bbuf = bw->bit_buf;
    int bcnt = bw->bit_cnt;
    uint8_t y_blk[8][16], cb_blk[8][8], cr_blk[8][8];

    for (int32_t mc = 0; mc < job->mcu_cols; ++mc) {
        if (bw->len + 2048u > bw->cap && !fj_bw_reserve(bw, 65536u)) return;
        fj_unpack_422_mcu_edge(srows, mc * 16, job->dst_w, is_yyuv, y_blk, cb_blk, cr_blk);
        uint8_t* mcu_start = bw->data + bw->len;
        uint8_t* dst = mcu_start;
        dst = fj_encode_block_llm_sse2(&y_blk[0][0],  16, 0, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
        dst = fj_encode_block_llm_sse2(&y_blk[0][8],  16, 0, job->corr_y, job->recip_y, job->smul_y, dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
        dst = fj_encode_block_llm_sse2(&cb_blk[0][0],  8, 0, job->corr_c, job->recip_c, job->smul_c, dc_cb, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
        dst = fj_encode_block_llm_sse2(&cr_blk[0][0],  8, 0, job->corr_c, job->recip_c, job->smul_c, dc_cr, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
        dst = fj_stuff_ff_inplace_sse2(mcu_start, dst);
        bw->len = (size_t)(dst - bw->data);
    }

    bw->bit_buf = bbuf;
    bw->bit_cnt = bcnt;
}

static void fj_builtin_encode_worker(void* ctx, int32_t tid) {
    fj_builtin_job_t* job = (fj_builtin_job_t*)ctx;
    int32_t iv_start = (tid * job->num_iv) / job->n_threads;
    int32_t iv_end   = ((tid + 1) * job->num_iv) / job->n_threads;
    if (iv_start >= iv_end) return;

    fj_bitwriter_t* bw = job->thread_bw[tid];
    bw->len = 0;
    bw->oom = 0;
    bw->bit_buf = 0;
    bw->bit_cnt = 0;

    size_t est_bytes = (size_t)(iv_end - iv_start) * (size_t)job->rows_per_iv * (size_t)job->dst_w + 8192u;
    if (est_bytes < 65536u) est_bytes = 65536u;
    if (!fj_bw_reserve(bw, est_bytes)) return;

    int32_t dst_w = job->dst_w;
    int32_t dst_h = job->dst_h;
    int32_t last_dx = dst_w - 1;
    int32_t last_dy = dst_h - 1;

    /* L1-Fused direct path for packed 4:2:2 (UYVY / YYUV): ZERO intermediate planar strip allocation! */
    if (job->mode == FJ_BUILTIN_SRC_UYVY || job->mode == FJ_BUILTIN_SRC_YYUV) {
        int is_yyuv = (job->mode == FJ_BUILTIN_SRC_YYUV);
        for (int32_t iv = iv_start; iv < iv_end; ++iv) {
            int32_t mr_start = iv * job->rows_per_iv;
            int32_t mr_end   = mr_start + job->rows_per_iv;
            if (mr_end > job->mcu_rows) mr_end = job->mcu_rows;

            int32_t dc_y = 0, dc_cb = 0, dc_cr = 0;
            for (int32_t mr = mr_start; mr < mr_end; ++mr) {
                int32_t base_y = mr * 8;
                const uint8_t* srows[8];
                for (int r = 0; r < 8; ++r) {
                    int32_t dy = base_y + r;
                    if (dy > last_dy) dy = last_dy;
                    srows[r] = job->src + (size_t)dy * (size_t)job->src_stride;
                }
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
                if (job->simd_tier == FJ_SIMD_TIER_AVX512) {
                    fj_encode_422_mcu_row_avx512(job, srows, is_yyuv, &dc_y, &dc_cb, &dc_cr, bw);
                } else if (job->simd_tier == FJ_SIMD_TIER_AVX2) {
                    fj_encode_422_mcu_row_avx2(job, srows, is_yyuv, &dc_y, &dc_cb, &dc_cr, bw);
                } else
#endif
                {
                    fj_encode_422_mcu_row_sse2(job, srows, is_yyuv, &dc_y, &dc_cb, &dc_cr, bw);
                }
            }
            fj_bw_flush_rst(bw, (iv < job->num_iv - 1) ? 1 : 0, iv);
        }
        return;
    }

    /* BGR24 / SCALED_BGR24 path (retains cached_sy & exact row-constant fast path) */
    int32_t aw = job->aligned_w;
    int32_t cw = aw >> 1;
    size_t y_strip_sz = (size_t)9 * (size_t)aw;
    size_t c_strip_sz = (size_t)9 * (size_t)cw;
    uint8_t* strip = (uint8_t*)malloc(y_strip_sz + 2u * c_strip_sz);
    if (!strip) {
        bw->oom = 1;
        return;
    }
    uint8_t* y_strip   = strip;
    uint8_t* cb_strip  = y_strip + y_strip_sz;
    uint8_t* cr_strip  = cb_strip + c_strip_sz;
    uint8_t* cached_y  = y_strip  + (size_t)8 * (size_t)aw;
    uint8_t* cached_cb = cb_strip + (size_t)8 * (size_t)cw;
    uint8_t* cached_cr = cr_strip + (size_t)8 * (size_t)cw;
    int32_t cached_sy  = -1;

    for (int32_t iv = iv_start; iv < iv_end; ++iv) {
        int32_t mr_start = iv * job->rows_per_iv;
        int32_t mr_end   = mr_start + job->rows_per_iv;
        if (mr_end > job->mcu_rows) mr_end = job->mcu_rows;

        int32_t dc_y = 0, dc_cb = 0, dc_cr = 0;

        for (int32_t mr = mr_start; mr < mr_end; ++mr) {
            int32_t base_y = mr * 8;
            int all_rows_identical = 0;
            unsigned repeated_rows = 0;

            if (job->mode == FJ_BUILTIN_SRC_SCALED_BGR24) {
                int32_t dy0 = base_y > last_dy ? last_dy : base_y;
                int32_t dy7 = (base_y + 7) > last_dy ? last_dy : (base_y + 7);
                int32_t sy0 = clamp_i32(job->crop_y + (int32_t)(((int64_t)dy0 * (int64_t)job->crop_h) / dst_h), 0, job->src_h - 1);
                int32_t sy7 = clamp_i32(job->crop_y + (int32_t)(((int64_t)dy7 * (int64_t)job->crop_h) / dst_h), 0, job->src_h - 1);
                if (sy0 == sy7) {
                    all_rows_identical = 1;
                    if (sy0 != cached_sy) {
                        cached_sy = sy0;
                        const uint8_t* srow = job->src + (size_t)sy0 * (size_t)job->src_stride;
                        const int32_t* xmap = job->x_map;
                        for (int32_t x = 0; x + 1 < dst_w; x += 2) {
                            const uint8_t* p0 = srow + xmap[x];
                            const uint8_t* p1 = srow + xmap[x + 1];
                            uint8_t b0 = p0[0], g0 = p0[1], r0 = p0[2];
                            uint8_t b1 = p1[0], g1 = p1[1], r1 = p1[2];
                            cached_y[x]     = (uint8_t)((job->rgb2y_r[r0] + job->rgb2y_g[g0] + job->rgb2y_b[b0]) >> 16);
                            cached_y[x + 1] = (uint8_t)((job->rgb2y_r[r1] + job->rgb2y_g[g1] + job->rgb2y_b[b1]) >> 16);
                            int32_t cb0 = (job->rgb2cb_r[r0] + job->rgb2cb_g[g0] + job->rgb2cb_b[b0]) >> 16;
                            int32_t cb1 = (job->rgb2cb_r[r1] + job->rgb2cb_g[g1] + job->rgb2cb_b[b1]) >> 16;
                            int32_t cr0 = (job->rgb2cr_r[r0] + job->rgb2cr_g[g0] + job->rgb2cr_b[b0]) >> 16;
                            int32_t cr1 = (job->rgb2cr_r[r1] + job->rgb2cr_g[g1] + job->rgb2cr_b[b1]) >> 16;
                            cached_cb[x >> 1] = (uint8_t)((cb0 + cb1 + 1) >> 1);
                            cached_cr[x >> 1] = (uint8_t)((cr0 + cr1 + 1) >> 1);
                        }
                        if (dst_w & 1) {
                            int32_t x = dst_w - 1;
                            const uint8_t* p0 = srow + xmap[x];
                            uint8_t b0 = p0[0], g0 = p0[1], r0 = p0[2];
                            cached_y[x] = (uint8_t)((job->rgb2y_r[r0] + job->rgb2y_g[g0] + job->rgb2y_b[b0]) >> 16);
                            cached_cb[x >> 1] = (uint8_t)((job->rgb2cb_r[r0] + job->rgb2cb_g[g0] + job->rgb2cb_b[b0]) >> 16);
                            cached_cr[x >> 1] = (uint8_t)((job->rgb2cr_r[r0] + job->rgb2cr_g[g0] + job->rgb2cr_b[b0]) >> 16);
                        }
                        uint8_t pad_y  = cached_y[last_dx];
                        uint8_t pad_cb = cached_cb[last_dx >> 1];
                        uint8_t pad_cr = cached_cr[last_dx >> 1];
                        for (int32_t x = dst_w; x < aw; ++x) cached_y[x] = pad_y;
                        for (int32_t cx = (dst_w + 1) >> 1; cx < cw; ++cx) {
                            cached_cb[cx] = pad_cb;
                            cached_cr[cx] = pad_cr;
                        }
                    }
                }
            }

            if (all_rows_identical) {
                uint64_t bbuf = bw->bit_buf;
                int bcnt = bw->bit_cnt;
                for (int32_t mc = 0; mc < job->mcu_cols; ++mc) {
                    if (bw->len + 2048u > bw->cap && !fj_bw_reserve(bw, 65536u)) { free(strip); return; }
                    uint8_t* mcu_start = bw->data + bw->len;
                    uint8_t* dst = mcu_start;
                    int32_t x0 = mc * 16, cx0 = mc * 8;
                    dst = fj_encode_block_row_const_fast(cached_y + x0,     job->corr_y, job->recip_y, job->smul_y, &dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
                    dst = fj_encode_block_row_const_fast(cached_y + x0 + 8, job->corr_y, job->recip_y, job->smul_y, &dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
                    dst = fj_encode_block_row_const_fast(cached_cb + cx0,   job->corr_c, job->recip_c, job->smul_c, &dc_cb, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
                    dst = fj_encode_block_row_const_fast(cached_cr + cx0,   job->corr_c, job->recip_c, job->smul_c, &dc_cr, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
                    dst = fj_stuff_ff_inplace_sse2(mcu_start, dst);
                    bw->len = (size_t)(dst - bw->data);
                }
                bw->bit_buf = bbuf;
                bw->bit_cnt = bcnt;
                continue;
            }

            for (int r = 0; r < 8; ++r) {
                int32_t dy = base_y + r;
                if (dy > last_dy) dy = last_dy;

                uint8_t* y_dst  = y_strip  + (size_t)r * (size_t)aw;
                uint8_t* cb_dst = cb_strip + (size_t)r * (size_t)cw;
                uint8_t* cr_dst = cr_strip + (size_t)r * (size_t)cw;

                if (job->mode == FJ_BUILTIN_SRC_BGR24) {
                    const uint8_t* srow = job->src + (size_t)dy * (size_t)job->src_stride;
                    for (int32_t x = 0; x + 1 < dst_w; x += 2) {
                        const uint8_t* p0 = srow + (size_t)x * 3u;
                        const uint8_t* p1 = p0 + 3;
                        uint8_t b0 = p0[0], g0 = p0[1], r0 = p0[2];
                        uint8_t b1 = p1[0], g1 = p1[1], r1 = p1[2];
                        y_dst[x]     = (uint8_t)((job->rgb2y_r[r0] + job->rgb2y_g[g0] + job->rgb2y_b[b0]) >> 16);
                        y_dst[x + 1] = (uint8_t)((job->rgb2y_r[r1] + job->rgb2y_g[g1] + job->rgb2y_b[b1]) >> 16);
                        int32_t cb0 = (job->rgb2cb_r[r0] + job->rgb2cb_g[g0] + job->rgb2cb_b[b0]) >> 16;
                        int32_t cb1 = (job->rgb2cb_r[r1] + job->rgb2cb_g[g1] + job->rgb2cb_b[b1]) >> 16;
                        int32_t cr0 = (job->rgb2cr_r[r0] + job->rgb2cr_g[g0] + job->rgb2cr_b[b0]) >> 16;
                        int32_t cr1 = (job->rgb2cr_r[r1] + job->rgb2cr_g[g1] + job->rgb2cr_b[b1]) >> 16;
                        cb_dst[x >> 1] = (uint8_t)((cb0 + cb1 + 1) >> 1);
                        cr_dst[x >> 1] = (uint8_t)((cr0 + cr1 + 1) >> 1);
                    }
                    if (dst_w & 1) {
                        int32_t x = dst_w - 1;
                        const uint8_t* p0 = srow + (size_t)x * 3u;
                        uint8_t b0 = p0[0], g0 = p0[1], r0 = p0[2];
                        y_dst[x] = (uint8_t)((job->rgb2y_r[r0] + job->rgb2y_g[g0] + job->rgb2y_b[b0]) >> 16);
                        cb_dst[x >> 1] = (uint8_t)((job->rgb2cb_r[r0] + job->rgb2cb_g[g0] + job->rgb2cb_b[b0]) >> 16);
                        cr_dst[x >> 1] = (uint8_t)((job->rgb2cr_r[r0] + job->rgb2cr_g[g0] + job->rgb2cr_b[b0]) >> 16);
                    }
                    uint8_t pad_y  = y_dst[last_dx];
                    uint8_t pad_cb = cb_dst[last_dx >> 1];
                    uint8_t pad_cr = cr_dst[last_dx >> 1];
                    for (int32_t x = dst_w; x < aw; ++x) y_dst[x] = pad_y;
                    for (int32_t cx = (dst_w + 1) >> 1; cx < cw; ++cx) {
                        cb_dst[cx] = pad_cb;
                        cr_dst[cx] = pad_cr;
                    }
                } else {
                    int32_t sy = job->crop_y + (int32_t)(((int64_t)dy * (int64_t)job->crop_h) / dst_h);
                    sy = clamp_i32(sy, 0, job->src_h - 1);
                    if (sy == cached_sy) {
                        if (r != 0) repeated_rows |= 1u << r;
                        memcpy(y_dst,  cached_y,  (size_t)aw);
                        memcpy(cb_dst, cached_cb, (size_t)cw);
                        memcpy(cr_dst, cached_cr, (size_t)cw);
                        continue;
                    }
                    cached_sy = sy;
                    const uint8_t* srow = job->src + (size_t)sy * (size_t)job->src_stride;
                    const int32_t* xmap = job->x_map;
                    for (int32_t x = 0; x + 1 < dst_w; x += 2) {
                        const uint8_t* p0 = srow + xmap[x];
                        const uint8_t* p1 = srow + xmap[x + 1];
                        uint8_t b0 = p0[0], g0 = p0[1], r0 = p0[2];
                        uint8_t b1 = p1[0], g1 = p1[1], r1 = p1[2];
                        y_dst[x]     = (uint8_t)((job->rgb2y_r[r0] + job->rgb2y_g[g0] + job->rgb2y_b[b0]) >> 16);
                        y_dst[x + 1] = (uint8_t)((job->rgb2y_r[r1] + job->rgb2y_g[g1] + job->rgb2y_b[b1]) >> 16);
                        int32_t cb0 = (job->rgb2cb_r[r0] + job->rgb2cb_g[g0] + job->rgb2cb_b[b0]) >> 16;
                        int32_t cb1 = (job->rgb2cb_r[r1] + job->rgb2cb_g[g1] + job->rgb2cb_b[b1]) >> 16;
                        int32_t cr0 = (job->rgb2cr_r[r0] + job->rgb2cr_g[g0] + job->rgb2cr_b[b0]) >> 16;
                        int32_t cr1 = (job->rgb2cr_r[r1] + job->rgb2cr_g[g1] + job->rgb2cr_b[b1]) >> 16;
                        cb_dst[x >> 1] = (uint8_t)((cb0 + cb1 + 1) >> 1);
                        cr_dst[x >> 1] = (uint8_t)((cr0 + cr1 + 1) >> 1);
                    }
                    if (dst_w & 1) {
                        int32_t x = dst_w - 1;
                        const uint8_t* p0 = srow + xmap[x];
                        uint8_t b0 = p0[0], g0 = p0[1], r0 = p0[2];
                        y_dst[x] = (uint8_t)((job->rgb2y_r[r0] + job->rgb2y_g[g0] + job->rgb2y_b[b0]) >> 16);
                        cb_dst[x >> 1] = (uint8_t)((job->rgb2cb_r[r0] + job->rgb2cb_g[g0] + job->rgb2cb_b[b0]) >> 16);
                        cr_dst[x >> 1] = (uint8_t)((job->rgb2cr_r[r0] + job->rgb2cr_g[g0] + job->rgb2cr_b[b0]) >> 16);
                    }
                    uint8_t pad_y  = y_dst[last_dx];
                    uint8_t pad_cb = cb_dst[last_dx >> 1];
                    uint8_t pad_cr = cr_dst[last_dx >> 1];
                    for (int32_t x = dst_w; x < aw; ++x) y_dst[x] = pad_y;
                    for (int32_t cx = (dst_w + 1) >> 1; cx < cw; ++cx) {
                        cb_dst[cx] = pad_cb;
                        cr_dst[cx] = pad_cr;
                    }
                    memcpy(cached_y,  y_dst,  (size_t)aw);
                    memcpy(cached_cb, cb_dst, (size_t)cw);
                    memcpy(cached_cr, cr_dst, (size_t)cw);
                }
            }

#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
            if (job->simd_tier == FJ_SIMD_TIER_AVX512) {
                fj_encode_planar_mcu_row_avx512(job, y_strip, cb_strip, cr_strip, aw, cw, repeated_rows, &dc_y, &dc_cb, &dc_cr, bw);
            } else if (job->simd_tier == FJ_SIMD_TIER_AVX2) {
                fj_encode_planar_mcu_row_avx2(job, y_strip, cb_strip, cr_strip, aw, cw, repeated_rows, &dc_y, &dc_cb, &dc_cr, bw);
            } else
#endif
            {
                uint64_t bbuf = bw->bit_buf;
                int bcnt = bw->bit_cnt;
                for (int32_t mc = 0; mc < job->mcu_cols; ++mc) {
                    if (bw->len + 2048u > bw->cap && !fj_bw_reserve(bw, 65536u)) { free(strip); return; }
                    uint8_t* mcu_start = bw->data + bw->len;
                    uint8_t* dst = mcu_start;
                    int32_t x0 = mc * 16, cx0 = mc * 8;
                    dst = fj_encode_block_llm_sse2(y_strip + x0,     aw, repeated_rows, job->corr_y, job->recip_y, job->smul_y, &dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
                    dst = fj_encode_block_llm_sse2(y_strip + x0 + 8, aw, repeated_rows, job->corr_y, job->recip_y, job->smul_y, &dc_y,  &job->dc_luma_huff,   &job->ac_luma_huff,   dst, &bbuf, &bcnt);
                    dst = fj_encode_block_llm_sse2(cb_strip + cx0,   cw, repeated_rows, job->corr_c, job->recip_c, job->smul_c, &dc_cb, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
                    dst = fj_encode_block_llm_sse2(cr_strip + cx0,   cw, repeated_rows, job->corr_c, job->recip_c, job->smul_c, &dc_cr, &job->dc_chroma_huff, &job->ac_chroma_huff, dst, &bbuf, &bcnt);
                    dst = fj_stuff_ff_inplace_sse2(mcu_start, dst);
                    bw->len = (size_t)(dst - bw->data);
                }
                bw->bit_buf = bbuf;
                bw->bit_cnt = bcnt;
            }
        }

        fj_bw_flush_rst(bw, (iv < job->num_iv - 1) ? 1 : 0, iv);
    }

    free(strip);
}

static void fj_builtin_stitch_worker(void* ctx, int32_t tid) {
    fj_builtin_job_t* job = (fj_builtin_job_t*)ctx;
    fj_bitwriter_t* bw = job->thread_bw[tid];
    if (bw->len > 0) {
        memcpy(job->stitch_dst + job->stitch_off[tid], bw->data, bw->len);
    }
}

/* ============================================================================
 * Persistent JPEG Worker Thread Pool + Reusable Bitwriter Scratch Buffers
 * Eliminates per-encode pthread_create/join and OS mmap/page-fault overhead
 * on CH burst and 102MP still encodes (strictly KERNEL32.dll + msvcrt.dll on Win64).
 * ============================================================================ */

typedef struct {
    int initialized;
    int num_workers; /* background workers: 1 .. num_workers (tid 0 runs on caller) */
    int active_threads;
    fj_pool_fn_t fn;
    void* ctx;
    fj_bitwriter_t scratch_bw[LSRAW_MAX_THREADS];
#if defined(_WIN32)
    CRITICAL_SECTION call_lock;
    HANDLE start_ev[LSRAW_MAX_THREADS];
    HANDLE done_ev[LSRAW_MAX_THREADS];
    int worker_ids[LSRAW_MAX_THREADS];
#else
    pthread_mutex_t call_lock;
    pthread_mutex_t work_lock;
    pthread_cond_t  work_cv;
    pthread_cond_t  done_cv;
    uint64_t        gen;
    int             done_count;
#endif
} fj_jpeg_pool_t;

static fj_jpeg_pool_t g_jpeg_pool;

#if defined(_WIN32)
static INIT_ONCE g_jpeg_pool_once = INIT_ONCE_STATIC_INIT;

static unsigned __stdcall fj_jpeg_pool_worker_win(void* arg) {
    int32_t tid = *(int32_t*)arg;
    for (;;) {
        WaitForSingleObject(g_jpeg_pool.start_ev[tid], INFINITE);
        if (tid < g_jpeg_pool.active_threads && g_jpeg_pool.fn) {
            g_jpeg_pool.fn(g_jpeg_pool.ctx, tid);
        }
        SetEvent(g_jpeg_pool.done_ev[tid]);
    }
    return 0;
}

static BOOL CALLBACK fj_jpeg_pool_init_cb(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    memset(&g_jpeg_pool, 0, sizeof(g_jpeg_pool));
    InitializeCriticalSection(&g_jpeg_pool.call_lock);
    int32_t n = fuji_codec_default_threads();
    if (n > LSRAW_MAX_THREADS) n = LSRAW_MAX_THREADS;
    int spawned = 0;
    for (int32_t t = 1; t < n; ++t) {
        g_jpeg_pool.start_ev[t] = CreateEventA(NULL, FALSE, FALSE, NULL);
        g_jpeg_pool.done_ev[t]  = CreateEventA(NULL, FALSE, FALSE, NULL);
        g_jpeg_pool.worker_ids[t] = t;
        if (g_jpeg_pool.start_ev[t] && g_jpeg_pool.done_ev[t]) {
            uintptr_t h = _beginthreadex(NULL, 0, fj_jpeg_pool_worker_win, &g_jpeg_pool.worker_ids[t], 0, NULL);
            if (h != 0) {
                CloseHandle((HANDLE)h);
                spawned = t;
                continue;
            }
        }
        break;
    }
    g_jpeg_pool.num_workers = spawned;
    g_jpeg_pool.initialized = 1;
    return TRUE;
}

static void fj_jpeg_pool_ensure_init(void) {
    InitOnceExecuteOnce(&g_jpeg_pool_once, fj_jpeg_pool_init_cb, NULL, NULL);
}

static void fj_jpeg_pool_run(int32_t n_threads, fj_pool_fn_t fn, void* ctx) {
    int32_t bg = n_threads - 1;
    if (bg > g_jpeg_pool.num_workers) bg = g_jpeg_pool.num_workers;
    g_jpeg_pool.fn = fn;
    g_jpeg_pool.ctx = ctx;
    g_jpeg_pool.active_threads = n_threads;
    for (int32_t t = 1; t <= bg; ++t) {
        SetEvent(g_jpeg_pool.start_ev[t]);
    }
    fn(ctx, 0);
    for (int32_t t = bg + 1; t < n_threads; ++t) {
        fn(ctx, t);
    }
    if (bg > 0) {
        WaitForMultipleObjects((DWORD)bg, &g_jpeg_pool.done_ev[1], TRUE, INFINITE);
    }
}
#else
static pthread_once_t g_jpeg_pool_once = PTHREAD_ONCE_INIT;

static void* fj_jpeg_pool_worker_posix(void* arg) {
    int32_t tid = (int32_t)(intptr_t)arg;
    uint64_t seen_gen = 0;
    for (;;) {
        pthread_mutex_lock(&g_jpeg_pool.work_lock);
        while (g_jpeg_pool.gen == seen_gen) {
            pthread_cond_wait(&g_jpeg_pool.work_cv, &g_jpeg_pool.work_lock);
        }
        seen_gen = g_jpeg_pool.gen;
        int32_t active = g_jpeg_pool.active_threads;
        fj_pool_fn_t fn = g_jpeg_pool.fn;
        void* ctx = g_jpeg_pool.ctx;
        pthread_mutex_unlock(&g_jpeg_pool.work_lock);

        if (tid < active && fn) {
            fn(ctx, tid);
        }

        pthread_mutex_lock(&g_jpeg_pool.work_lock);
        g_jpeg_pool.done_count++;
        if (g_jpeg_pool.done_count >= g_jpeg_pool.num_workers) {
            pthread_cond_signal(&g_jpeg_pool.done_cv);
        }
        pthread_mutex_unlock(&g_jpeg_pool.work_lock);
    }
    return NULL;
}

static void fj_jpeg_pool_init_posix(void) {
    memset(&g_jpeg_pool, 0, sizeof(g_jpeg_pool));
    pthread_mutex_init(&g_jpeg_pool.call_lock, NULL);
    pthread_mutex_init(&g_jpeg_pool.work_lock, NULL);
    pthread_cond_init(&g_jpeg_pool.work_cv, NULL);
    pthread_cond_init(&g_jpeg_pool.done_cv, NULL);

    int32_t n = fuji_codec_default_threads();
    if (n > LSRAW_MAX_THREADS) n = LSRAW_MAX_THREADS;
    int spawned = 0;
    for (int32_t t = 1; t < n; ++t) {
        pthread_t th;
        if (pthread_create(&th, NULL, fj_jpeg_pool_worker_posix, (void*)(intptr_t)t) == 0) {
            pthread_detach(th);
            spawned = t;
        } else {
            break;
        }
    }
    g_jpeg_pool.num_workers = spawned;
    g_jpeg_pool.initialized = 1;
}

static void fj_jpeg_pool_ensure_init(void) {
    pthread_once(&g_jpeg_pool_once, fj_jpeg_pool_init_posix);
}

static void fj_jpeg_pool_run(int32_t n_threads, fj_pool_fn_t fn, void* ctx) {
    int32_t bg = g_jpeg_pool.num_workers;
    if (n_threads <= 1 || bg <= 0) {
        for (int32_t t = 0; t < n_threads; ++t) fn(ctx, t);
        return;
    }
    pthread_mutex_lock(&g_jpeg_pool.work_lock);
    g_jpeg_pool.fn = fn;
    g_jpeg_pool.ctx = ctx;
    g_jpeg_pool.active_threads = n_threads;
    g_jpeg_pool.done_count = 0;
    g_jpeg_pool.gen++;
    pthread_cond_broadcast(&g_jpeg_pool.work_cv);
    pthread_mutex_unlock(&g_jpeg_pool.work_lock);

    fn(ctx, 0);
    for (int32_t t = bg + 1; t < n_threads; ++t) {
        fn(ctx, t);
    }

    pthread_mutex_lock(&g_jpeg_pool.work_lock);
    while (g_jpeg_pool.done_count < bg) {
        pthread_cond_wait(&g_jpeg_pool.done_cv, &g_jpeg_pool.work_lock);
    }
    pthread_mutex_unlock(&g_jpeg_pool.work_lock);
}
#endif

static void fj_jpeg_pool_run_locked(int32_t n_threads, fj_pool_fn_t fn, void* ctx) {
    fj_jpeg_pool_ensure_init();
#if defined(_WIN32)
    EnterCriticalSection(&g_jpeg_pool.call_lock);
    fj_jpeg_pool_run(n_threads, fn, ctx);
    LeaveCriticalSection(&g_jpeg_pool.call_lock);
#else
    pthread_mutex_lock(&g_jpeg_pool.call_lock);
    fj_jpeg_pool_run(n_threads, fn, ctx);
    pthread_mutex_unlock(&g_jpeg_pool.call_lock);
#endif
}

static int32_t fj_write_dht_marker(uint8_t* dst, uint8_t tc_th, const uint8_t bits[16], const uint8_t* vals, int32_t nvals) {
    int32_t pos = 0;
    uint16_t mlen = (uint16_t)(2 + 1 + 16 + nvals);
    dst[pos++] = 0xFF; dst[pos++] = 0xC4;
    dst[pos++] = (uint8_t)(mlen >> 8); dst[pos++] = (uint8_t)(mlen & 0xFF);
    dst[pos++] = tc_th;
    memcpy(dst + pos, bits, 16); pos += 16;
    memcpy(dst + pos, vals, (size_t)nvals); pos += nvals;
    return pos;
}

static fj_simd_tier_t fj_select_simd_tier(void) {
    const char* ov = getenv("FUJI_JPEG_SIMD");
    if (ov && ov[0]) {
        if (strcmp(ov, "sse2") == 0) return FJ_SIMD_TIER_SSE2;
        if (strcmp(ov, "avx2") == 0 && g_rt.has_avx2_bmi2) return FJ_SIMD_TIER_AVX2;
        if (strcmp(ov, "avx512") == 0 && g_rt.has_avx512_bw_vl) return FJ_SIMD_TIER_AVX512;
    }
    if (g_rt.has_avx512_bw_vl) return FJ_SIMD_TIER_AVX512;
    if (g_rt.has_avx2_bmi2)    return FJ_SIMD_TIER_AVX2;
    return FJ_SIMD_TIER_SSE2;
}

static int32_t fj_builtin_jpeg_encode_core(
    fj_builtin_src_mode_t mode,
    const uint8_t* src,
    int32_t src_w,
    int32_t src_h,
    int32_t src_stride,
    int32_t crop_x,
    int32_t crop_y,
    int32_t crop_w,
    int32_t crop_h,
    int32_t dst_w,
    int32_t dst_h,
    int32_t quality,
    int32_t max_bytes,
    uint8_t* dst_fixed,
    int32_t dst_fixed_cap,
    uint8_t** out_alloc,
    int32_t* out_len
) {
    ensure_runtime_init();
    fj_jpeg_pool_ensure_init();

    fj_builtin_job_t* job = (fj_builtin_job_t*)calloc(1, sizeof(fj_builtin_job_t));
    if (!job) return FUJI_CODEC_ERR_CODEC;

    job->mode = mode;
    job->simd_tier = fj_select_simd_tier();
    job->src = src;
    job->src_w = src_w;
    job->src_h = src_h;
    job->src_stride = src_stride;
    job->crop_x = crop_x;
    job->crop_y = crop_y;
    job->crop_w = crop_w;
    job->crop_h = crop_h;
    job->dst_w = dst_w;
    job->dst_h = dst_h;
    job->aligned_w = (dst_w + 15) & ~15;
    job->mcu_cols = job->aligned_w >> 4;
    job->mcu_rows = (dst_h + 7) >> 3;

    int32_t* x_map_buf = NULL;
    if (mode == FJ_BUILTIN_SRC_SCALED_BGR24) {
        x_map_buf = (int32_t*)malloc((size_t)dst_w * sizeof(int32_t));
        if (!x_map_buf) {
            free(job);
            return FUJI_CODEC_ERR_CODEC;
        }
        for (int32_t dx = 0; dx < dst_w; ++dx) {
            int32_t sx = crop_x + (int32_t)(((int64_t)dx * (int64_t)crop_w) / dst_w);
            sx = clamp_i32(sx, 0, src_w - 1);
            x_map_buf[dx] = sx * 3;
        }
        job->x_map = x_map_buf;
    }

    int32_t q = clamp_i32(quality, 1, 100);
    int32_t q_scale = (q < 50) ? (5000 / q) : (200 - q * 2);
    uint8_t qtbl_y_nat[64], qtbl_c_nat[64];
    for (int u = 0; u < 8; ++u) {
        for (int v = 0; v < 8; ++v) {
            int idx = u * 8 + v;
            int qy = clamp_i32((kStdLumaQuant[idx] * q_scale + 50) / 100, 1, 255);
            int qc = clamp_i32((kStdChromaQuant[idx] * q_scale + 50) / 100, 1, 255);
            qtbl_y_nat[idx] = (uint8_t)qy;
            qtbl_c_nat[idx] = (uint8_t)qc;

            uint32_t dy = (uint32_t)qy * 8u;
            int sy = 1;
            while (sy < 15 && (((1ULL << (16 + sy + 1)) + dy - 1) / dy) <= 65535ULL) sy++;
            uint16_t cy = (uint16_t)(dy >> 1);
            uint16_t ry = (uint16_t)(((1ULL << (16 + sy)) + dy - 1) / dy);
            uint16_t my = (uint16_t)(1u << (16 - sy));

            uint32_t dc = (uint32_t)qc * 8u;
            int sc = 1;
            while (sc < 15 && (((1ULL << (16 + sc + 1)) + dc - 1) / dc) <= 65535ULL) sc++;
            uint16_t cc = (uint16_t)(dc >> 1);
            uint16_t rc = (uint16_t)(((1ULL << (16 + sc)) + dc - 1) / dc);
            uint16_t mc = (uint16_t)(1u << (16 - sc));

            int tidx = v * 8 + u; /* transposed layout matching Pass1->Transpose->Pass2 */
            job->corr_y[tidx]  = cy; job->recip_y[tidx]  = ry; job->smul_y[tidx]  = my;
            job->corr_c[tidx]  = cc; job->recip_c[tidx]  = rc; job->smul_c[tidx]  = mc;

            job->corr_512[v][u]       = cy; job->corr_512[v][8 + u]  = cy;
            job->corr_512[v][16 + u]  = cc; job->corr_512[v][24 + u] = cc;
            job->recip_512[v][u]      = ry; job->recip_512[v][8 + u] = ry;
            job->recip_512[v][16 + u] = rc; job->recip_512[v][24 + u]= rc;
            job->smul_512[v][u]       = my; job->smul_512[v][8 + u]  = my;
            job->smul_512[v][16 + u]  = mc; job->smul_512[v][24 + u] = mc;
        }
    }

    fj_huff_build(&job->dc_luma_huff,   kDcLumaBits,   kDcLumaVals);
    fj_huff_build(&job->dc_chroma_huff, kDcChromaBits, kDcChromaVals);
    fj_huff_build(&job->ac_luma_huff,   kAcLumaBits,   kAcLumaVals);
    fj_huff_build(&job->ac_chroma_huff, kAcChromaBits, kAcChromaVals);

    if (mode == FJ_BUILTIN_SRC_BGR24 || mode == FJ_BUILTIN_SRC_SCALED_BGR24) {
        for (int i = 0; i < 256; ++i) {
            job->rgb2y_r[i]  =  19595 * i;
            job->rgb2y_g[i]  =  38470 * i;
            job->rgb2y_b[i]  =   7471 * i + 32768;
            job->rgb2cb_r[i] = -11056 * i;
            job->rgb2cb_g[i] = -21712 * i;
            job->rgb2cb_b[i] =  32768 * i + (128 << 16) + 32768;
            job->rgb2cr_r[i] =  32768 * i;
            job->rgb2cr_g[i] = -27440 * i;
            job->rgb2cr_b[i] =  -5328 * i + (128 << 16) + 32768;
        }
    }

    int32_t n_threads = fuji_codec_default_threads();
    const char* env_thr = getenv("FUJI_JPEG_THREADS");
    if (env_thr && env_thr[0]) {
        int v = atoi(env_thr);
        if (v >= 1 && v <= LSRAW_MAX_THREADS) n_threads = v;
    }
    if (n_threads > LSRAW_MAX_THREADS) n_threads = LSRAW_MAX_THREADS;
    if ((int64_t)dst_w * (int64_t)dst_h < 262144LL || job->mcu_cols > 65535 || job->mcu_rows < 8) {
        n_threads = 1;
    }

    int32_t dri = 0;
    if (n_threads > 1) {
        int32_t target_iv = n_threads * 2;
        int32_t rpi = job->mcu_rows / target_iv;
        if (rpi < 1) rpi = 1;
        while (rpi > 1 && (int64_t)rpi * (int64_t)job->mcu_cols > 65535LL) {
            rpi--;
        }
        int32_t niv = (job->mcu_rows + rpi - 1) / rpi;
        if (niv > 1 && (int64_t)rpi * (int64_t)job->mcu_cols <= 65535LL) {
            job->rows_per_iv = rpi;
            job->num_iv = niv;
            dri = rpi * job->mcu_cols;
            if (n_threads > niv) n_threads = niv;
        } else {
            n_threads = 1;
        }
    }
    if (n_threads <= 1) {
        n_threads = 1;
        job->rows_per_iv = job->mcu_rows;
        job->num_iv = 1;
        dri = 0;
    }
    job->n_threads = n_threads;

#if defined(_WIN32)
    EnterCriticalSection(&g_jpeg_pool.call_lock);
#else
    pthread_mutex_lock(&g_jpeg_pool.call_lock);
#endif

    for (int32_t t = 0; t < n_threads; ++t) {
        job->thread_bw[t] = &g_jpeg_pool.scratch_bw[t];
    }

    if (n_threads == 1) {
        fj_builtin_encode_worker(job, 0);
    } else {
        fj_jpeg_pool_run(n_threads, fj_builtin_encode_worker, job);
    }

    int oom = 0;
    size_t scan_bytes = 0;
    for (int32_t t = 0; t < n_threads; ++t) {
        if (job->thread_bw[t]->oom) oom = 1;
        scan_bytes += job->thread_bw[t]->len;
    }

    uint8_t hdr[768];
    int32_t hpos = 0;
    /* SOI (no APP0 JFIF — firmware wraps SOI with EXIF APP1, and EXIF 2.32 forbids JFIF after APP1) */
    hdr[hpos++] = 0xFF; hdr[hpos++] = 0xD8;

    /* DQT luma + chroma in zigzag order */
    hdr[hpos++] = 0xFF; hdr[hpos++] = 0xDB; hdr[hpos++] = 0x00; hdr[hpos++] = 0x43; hdr[hpos++] = 0x00;
    for (int i = 0; i < 64; ++i) hdr[hpos++] = qtbl_y_nat[kJpegZigZag[i]];
    hdr[hpos++] = 0xFF; hdr[hpos++] = 0xDB; hdr[hpos++] = 0x00; hdr[hpos++] = 0x43; hdr[hpos++] = 0x01;
    for (int i = 0; i < 64; ++i) hdr[hpos++] = qtbl_c_nat[kJpegZigZag[i]];

    /* SOF0 (Baseline DCT, 8-bit, YCbCr 4:2:2: Y=2x1 q0, Cb=1x1 q1, Cr=1x1 q1) */
    hdr[hpos++] = 0xFF; hdr[hpos++] = 0xC0; hdr[hpos++] = 0x00; hdr[hpos++] = 0x11;
    hdr[hpos++] = 0x08;
    hdr[hpos++] = (uint8_t)(dst_h >> 8); hdr[hpos++] = (uint8_t)(dst_h & 0xFF);
    hdr[hpos++] = (uint8_t)(dst_w >> 8); hdr[hpos++] = (uint8_t)(dst_w & 0xFF);
    hdr[hpos++] = 0x03;
    hdr[hpos++] = 0x01; hdr[hpos++] = 0x21; hdr[hpos++] = 0x00;
    hdr[hpos++] = 0x02; hdr[hpos++] = 0x11; hdr[hpos++] = 0x01;
    hdr[hpos++] = 0x03; hdr[hpos++] = 0x11; hdr[hpos++] = 0x01;

    /* DHT */
    hpos += fj_write_dht_marker(hdr + hpos, 0x00, kDcLumaBits,   kDcLumaVals,   12);
    hpos += fj_write_dht_marker(hdr + hpos, 0x10, kAcLumaBits,   kAcLumaVals,   162);
    hpos += fj_write_dht_marker(hdr + hpos, 0x01, kDcChromaBits, kDcChromaVals, 12);
    hpos += fj_write_dht_marker(hdr + hpos, 0x11, kAcChromaBits, kAcChromaVals, 162);

    if (dri > 0) {
        hdr[hpos++] = 0xFF; hdr[hpos++] = 0xDD; hdr[hpos++] = 0x00; hdr[hpos++] = 0x04;
        hdr[hpos++] = (uint8_t)(dri >> 8); hdr[hpos++] = (uint8_t)(dri & 0xFF);
    }

    /* SOS */
    static const uint8_t kSos[14] = {
        0xFF, 0xDA, 0x00, 0x0C, 0x03,
        0x01, 0x00, 0x02, 0x11, 0x03, 0x11,
        0x00, 0x3F, 0x00
    };
    memcpy(hdr + hpos, kSos, sizeof(kSos)); hpos += (int32_t)sizeof(kSos);

    int32_t rc = FUJI_CODEC_ERR_CODEC;
    size_t total_sz = (size_t)hpos + scan_bytes + 2u;
    if (!oom && total_sz <= (size_t)INT32_MAX) {
        int32_t total = (int32_t)total_sz;
        if (out_len) *out_len = total;
        uint8_t* target_out = NULL;
        if (out_alloc) {
            if (max_bytes > 0 && total > max_bytes) {
                rc = FUJI_CODEC_ERR_OVERFLOW;
            } else {
                target_out = (uint8_t*)malloc(total_sz);
                if (target_out) {
                    *out_alloc = target_out;
                    rc = total;
                }
            }
        } else {
            if (!dst_fixed || total > dst_fixed_cap) {
                rc = FUJI_CODEC_ERR_OVERFLOW;
            } else {
                target_out = dst_fixed;
                rc = total;
            }
        }

        if (target_out) {
            memcpy(target_out, hdr, (size_t)hpos);
            size_t pos = (size_t)hpos;
            for (int32_t t = 0; t < n_threads; ++t) {
                job->stitch_off[t] = pos;
                pos += job->thread_bw[t]->len;
            }
            target_out[pos]     = 0xFF;
            target_out[pos + 1] = 0xD9;

            if (n_threads >= 2 && scan_bytes >= 524288u) {
                job->stitch_dst = target_out;
                fj_jpeg_pool_run(n_threads, fj_builtin_stitch_worker, job);
            } else {
                for (int32_t t = 0; t < n_threads; ++t) {
                    if (job->thread_bw[t]->len > 0) {
                        memcpy(target_out + job->stitch_off[t], job->thread_bw[t]->data, job->thread_bw[t]->len);
                    }
                }
            }
        }
    }

    /* Trim oversized scratch buffers (>32 MB per worker) while keeping normal buffers warm for CH bursts */
    for (int32_t t = 0; t < n_threads; ++t) {
        if (g_jpeg_pool.scratch_bw[t].cap > 33554432u) {
            free(g_jpeg_pool.scratch_bw[t].data);
            g_jpeg_pool.scratch_bw[t].data = NULL;
            g_jpeg_pool.scratch_bw[t].cap = 0;
        }
        g_jpeg_pool.scratch_bw[t].len = 0;
    }

#if defined(_WIN32)
    LeaveCriticalSection(&g_jpeg_pool.call_lock);
#else
    pthread_mutex_unlock(&g_jpeg_pool.call_lock);
#endif

    free(x_map_buf);
    free(job);
    return rc;
}

static int32_t fj_builtin_jpeg_encode_422_alloc(
    const uint8_t* src_422,
    int32_t width,
    int32_t height,
    int32_t src_stride_bytes,
    int32_t quality,
    int32_t max_bytes,
    uint8_t** out_buf,
    int32_t* out_actual_size,
    int is_yyuv
) {
    return fj_builtin_jpeg_encode_core(
        is_yyuv ? FJ_BUILTIN_SRC_YYUV : FJ_BUILTIN_SRC_UYVY,
        src_422, width, height, src_stride_bytes,
        0, 0, width, height, width, height, quality, max_bytes,
        NULL, 0, out_buf, out_actual_size
    );
}

static int32_t fj_builtin_jpeg_encode_bgr24_alloc(
    const uint8_t* src_bgr24,
    int32_t width,
    int32_t height,
    int32_t src_stride_bytes,
    int32_t quality,
    int32_t max_bytes,
    uint8_t** out_buf,
    int32_t* out_actual_size
) {
    return fj_builtin_jpeg_encode_core(
        FJ_BUILTIN_SRC_BGR24, src_bgr24, width, height, src_stride_bytes,
        0, 0, width, height, width, height, quality, max_bytes,
        NULL, 0, out_buf, out_actual_size
    );
}

static int32_t jpeg_encode_422_alloc(
    const uint8_t* src_422,
    int32_t width,
    int32_t height,
    int32_t src_stride_bytes,
    int32_t quality,
    int32_t max_bytes,
    uint8_t** out_buf,
    int32_t* out_actual_size,
    int is_yyuv
) {
    if (!src_422 || width <= 0 || height <= 0 || src_stride_bytes < width * 2 || !out_buf) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }
    *out_buf = NULL;
    if (out_actual_size) *out_actual_size = 0;

    int32_t q = clamp_i32(quality, 1, 100);
    ensure_runtime_init();

    /* For large frames (>= 1MP) on multi-core hosts, use the built-in multi-threaded pure-C
     * YCbCr 4:2:2 baseline encoder (up to 16 threads with DRI restart markers) for 3x-5x higher
     * throughput than single-threaded libjpeg8/libjpeg62 while keeping zero RGB round-trip. */
    if ((int64_t)width * (int64_t)height >= 1048576LL && fuji_codec_default_threads() >= 2) {
        return fj_builtin_jpeg_encode_422_alloc(
            src_422, width, height, src_stride_bytes, q, max_bytes, out_buf, out_actual_size, is_yyuv
        );
    }

    if (g_rt.has_libjpeg8) {
        /* Streaming 8-line planar YUV422 raw FDCT: ZERO RGB round-trip & only ~190 KB scratch for 102MP! */
        struct fj_jpeg_compress_struct cinfo;
        struct fj_err_ctx jerr;
        unsigned char* volatile mem_buf = NULL;
        unsigned long mem_size = 0;
        uint8_t* volatile strip_buf = NULL;

        memset(&cinfo, 0, sizeof(cinfo));
        cinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;

        if (setjmp(jerr.env) != 0) {
            free(strip_buf);
            if (mem_buf) free(mem_buf);
            g_rt.destroy_compress(&cinfo);
            return FUJI_CODEC_ERR_CODEC;
        }

        g_rt.create_compress(&cinfo, FJ_JPEG_LIB_VERSION, sizeof(cinfo));
        g_rt.mem_dest(&cinfo, (unsigned char**)&mem_buf, &mem_size);

        cinfo.image_width      = (fj_JDIMENSION)width;
        cinfo.image_height     = (fj_JDIMENSION)height;
        cinfo.input_components = 3;
        cinfo.in_color_space   = FJ_JCS_YCbCr;

        g_rt.set_defaults(&cinfo);
        cinfo.write_JFIF_header = 0;
        g_rt.set_quality(&cinfo, q, 1);
        cinfo.dct_method = FJ_JDCT_ISLOW;
        /* Explicit 4:2:2 horizontal subsampling matching MemYc UYVY422 (1x8 iMCU row = 8 scanlines) */
        cinfo.comp_info[0].h_samp_factor = 2;
        cinfo.comp_info[0].v_samp_factor = 1;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;
        cinfo.raw_data_in = 1;

        g_rt.start_compress(&cinfo, 1);

        int32_t y_stride = (width + 15) & ~15;
        int32_t c_stride = y_stride >> 1;
        size_t y_plane_sz = (size_t)FJ_DCTSIZE * (size_t)y_stride;
        size_t c_plane_sz = (size_t)FJ_DCTSIZE * (size_t)c_stride;
        strip_buf = (uint8_t*)malloc(y_plane_sz + 2u * c_plane_sz);
        if (!strip_buf) {
            g_rt.destroy_compress(&cinfo);
            if (mem_buf) free(mem_buf);
            return FUJI_CODEC_ERR_CODEC;
        }

        uint8_t* y_base  = strip_buf;
        uint8_t* cb_base = y_base + y_plane_sz;
        uint8_t* cr_base = cb_base + c_plane_sz;

        fj_JSAMPROW y_rows[FJ_DCTSIZE];
        fj_JSAMPROW cb_rows[FJ_DCTSIZE];
        fj_JSAMPROW cr_rows[FJ_DCTSIZE];
        for (int r = 0; r < FJ_DCTSIZE; ++r) {
            y_rows[r]  = y_base  + (size_t)r * (size_t)y_stride;
            cb_rows[r] = cb_base + (size_t)r * (size_t)c_stride;
            cr_rows[r] = cr_base + (size_t)r * (size_t)c_stride;
        }
        fj_JSAMPARRAY planes[3] = { y_rows, cb_rows, cr_rows };

        for (int32_t y = 0; y < height; y += FJ_DCTSIZE) {
            for (int32_t r = 0; r < FJ_DCTSIZE; ++r) {
                int32_t sy = y + r;
                if (sy >= height) sy = height - 1;
                const uint8_t* src_row = src_422 + (size_t)sy * (size_t)src_stride_bytes;
                unpack_422_row_to_planar422(
                    src_row, width, is_yyuv, y_rows[r], cb_rows[r], cr_rows[r], y_stride, c_stride
                );
            }
            g_rt.write_raw_data(&cinfo, planes, FJ_DCTSIZE);
        }

        g_rt.finish_compress(&cinfo);
        g_rt.destroy_compress(&cinfo);
        free(strip_buf);

        if (!mem_buf || mem_size == 0 || mem_size > (unsigned long)INT32_MAX) {
            if (mem_buf) free(mem_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        int32_t actual = (int32_t)mem_size;
        if (out_actual_size) *out_actual_size = actual;
        if (max_bytes > 0 && actual > max_bytes) {
            free(mem_buf);
            return FUJI_CODEC_ERR_OVERFLOW;
        }
        *out_buf = mem_buf;
        return actual;
    }

    if (g_rt.has_libjpeg62) {
        struct fj62_jpeg_compress_struct cinfo;
        struct fj_err_ctx jerr;
        unsigned char* volatile mem_buf = NULL;
        unsigned long mem_size = 0;
        uint8_t* volatile strip_buf = NULL;

        memset(&cinfo, 0, sizeof(cinfo));
        cinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;

        if (setjmp(jerr.env) != 0) {
            free(strip_buf);
            if (mem_buf) free(mem_buf);
            g_rt.destroy_compress(&cinfo);
            return FUJI_CODEC_ERR_CODEC;
        }

        g_rt.create_compress(&cinfo, FJ_JPEG_LIB_VERSION_62, sizeof(cinfo));
        g_rt.mem_dest(&cinfo, (unsigned char**)&mem_buf, &mem_size);

        cinfo.image_width      = (fj_JDIMENSION)width;
        cinfo.image_height     = (fj_JDIMENSION)height;
        cinfo.input_components = 3;
        cinfo.in_color_space   = FJ_JCS_YCbCr;

        g_rt.set_defaults(&cinfo);
        cinfo.write_JFIF_header = 0;
        g_rt.set_quality(&cinfo, q, 1);
        cinfo.dct_method = FJ_JDCT_ISLOW;
        cinfo.comp_info[0].h_samp_factor = 2;
        cinfo.comp_info[0].v_samp_factor = 1;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;
        cinfo.raw_data_in = 1;

        g_rt.start_compress(&cinfo, 1);

        int32_t y_stride = (width + 15) & ~15;
        int32_t c_stride = y_stride >> 1;
        size_t y_plane_sz = (size_t)FJ_DCTSIZE * (size_t)y_stride;
        size_t c_plane_sz = (size_t)FJ_DCTSIZE * (size_t)c_stride;
        strip_buf = (uint8_t*)malloc(y_plane_sz + 2u * c_plane_sz);
        if (!strip_buf) {
            g_rt.destroy_compress(&cinfo);
            if (mem_buf) free(mem_buf);
            return FUJI_CODEC_ERR_CODEC;
        }

        uint8_t* y_base  = strip_buf;
        uint8_t* cb_base = y_base + y_plane_sz;
        uint8_t* cr_base = cb_base + c_plane_sz;

        fj_JSAMPROW y_rows[FJ_DCTSIZE];
        fj_JSAMPROW cb_rows[FJ_DCTSIZE];
        fj_JSAMPROW cr_rows[FJ_DCTSIZE];
        for (int r = 0; r < FJ_DCTSIZE; ++r) {
            y_rows[r]  = y_base  + (size_t)r * (size_t)y_stride;
            cb_rows[r] = cb_base + (size_t)r * (size_t)c_stride;
            cr_rows[r] = cr_base + (size_t)r * (size_t)c_stride;
        }
        fj_JSAMPARRAY planes[3] = { y_rows, cb_rows, cr_rows };

        for (int32_t y = 0; y < height; y += FJ_DCTSIZE) {
            for (int32_t r = 0; r < FJ_DCTSIZE; ++r) {
                int32_t sy = y + r;
                if (sy >= height) sy = height - 1;
                const uint8_t* src_row = src_422 + (size_t)sy * (size_t)src_stride_bytes;
                unpack_422_row_to_planar422(
                    src_row, width, is_yyuv, y_rows[r], cb_rows[r], cr_rows[r], y_stride, c_stride
                );
            }
            g_rt.write_raw_data(&cinfo, planes, FJ_DCTSIZE);
        }

        g_rt.finish_compress(&cinfo);
        g_rt.destroy_compress(&cinfo);
        free(strip_buf);

        if (!mem_buf || mem_size == 0 || mem_size > (unsigned long)INT32_MAX) {
            if (mem_buf) free(mem_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        int32_t actual = (int32_t)mem_size;
        if (out_actual_size) *out_actual_size = actual;
        if (max_bytes > 0 && actual > max_bytes) {
            free(mem_buf);
            return FUJI_CODEC_ERR_OVERFLOW;
        }
        *out_buf = mem_buf;
        return actual;
    }

    if (g_rt.has_turbojpeg) {
        int32_t y_stride = (width + 15) & ~15;
        int32_t c_stride = y_stride >> 1;
        size_t y_sz = (size_t)height * (size_t)y_stride;
        size_t c_sz = (size_t)height * (size_t)c_stride;
        uint8_t* yuv = (uint8_t*)malloc(y_sz + 2u * c_sz);
        if (!yuv) return FUJI_CODEC_ERR_CODEC;

        uint8_t* y_plane  = yuv;
        uint8_t* cb_plane = y_plane + y_sz;
        uint8_t* cr_plane = cb_plane + c_sz;

        for (int32_t y = 0; y < height; ++y) {
            const uint8_t* src_row = src_422 + (size_t)y * (size_t)src_stride_bytes;
            unpack_422_row_to_planar422(
                src_row, width, is_yyuv,
                y_plane + (size_t)y * (size_t)y_stride,
                cb_plane + (size_t)y * (size_t)c_stride,
                cr_plane + (size_t)y * (size_t)c_stride,
                y_stride, c_stride
            );
        }

        tjhandle tj = g_rt.tj_init_compress();
        if (!tj) {
            free(yuv);
            return FUJI_CODEC_ERR_CODEC;
        }
        const unsigned char* planes[3] = { y_plane, cb_plane, cr_plane };
        int strides[3] = { y_stride, c_stride, c_stride };
        unsigned char* tj_buf = NULL;
        unsigned long tj_size = 0;
        int rc = g_rt.tj_compress_from_yuv_planes(
            tj, planes, width, strides, height, FJ_TJSAMP_422, &tj_buf, &tj_size, q, 0
        );
        g_rt.tj_destroy(tj);
        free(yuv);

        if (rc != 0 || !tj_buf || tj_size == 0 || tj_size > (unsigned long)INT32_MAX) {
            if (tj_buf) g_rt.tj_free(tj_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        int32_t actual = (int32_t)tj_size;
        if (out_actual_size) *out_actual_size = actual;
        if (max_bytes > 0 && actual > max_bytes) {
            g_rt.tj_free(tj_buf);
            return FUJI_CODEC_ERR_OVERFLOW;
        }
        /* Copy to CRT malloc buffer so fuji_codec_free() works uniformly across Windows CRTs */
        uint8_t* out = (uint8_t*)malloc((size_t)actual);
        if (!out) {
            g_rt.tj_free(tj_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        memcpy(out, tj_buf, (size_t)actual);
        g_rt.tj_free(tj_buf);
        *out_buf = out;
        return actual;
    }

    return fj_builtin_jpeg_encode_422_alloc(
        src_422, width, height, src_stride_bytes, q, max_bytes, out_buf, out_actual_size, is_yyuv
    );
}

FUJI_CODEC_EXPORT int32_t fuji_jpeg_encode_uyvy_alloc(
    const uint8_t* src_uyvy,
    int32_t width,
    int32_t height,
    int32_t src_stride_bytes,
    int32_t quality,
    int32_t max_bytes,
    uint8_t** out_buf,
    int32_t* out_actual_size
) {
    return jpeg_encode_422_alloc(
        src_uyvy, width, height, src_stride_bytes, quality, max_bytes, out_buf, out_actual_size, 0
    );
}

FUJI_CODEC_EXPORT int32_t fuji_jpeg_encode_yyuv_alloc(
    const uint8_t* src_yyuv,
    int32_t width,
    int32_t height,
    int32_t src_stride_bytes,
    int32_t quality,
    int32_t max_bytes,
    uint8_t** out_buf,
    int32_t* out_actual_size
) {
    return jpeg_encode_422_alloc(
        src_yyuv, width, height, src_stride_bytes, quality, max_bytes, out_buf, out_actual_size, 1
    );
}

FUJI_CODEC_EXPORT int32_t fuji_jpeg_encode_bgr24_alloc(
    const uint8_t* src_bgr24,
    int32_t width,
    int32_t height,
    int32_t src_stride_bytes,
    int32_t quality,
    int32_t max_bytes,
    uint8_t** out_buf,
    int32_t* out_actual_size
) {
    if (!src_bgr24 || width <= 0 || height <= 0 || src_stride_bytes < width * 3 || !out_buf) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }
    *out_buf = NULL;
    if (out_actual_size) *out_actual_size = 0;

    int32_t q = clamp_i32(quality, 1, 100);
    ensure_runtime_init();

    if ((int64_t)width * (int64_t)height >= 1048576LL && fuji_codec_default_threads() >= 2) {
        return fj_builtin_jpeg_encode_bgr24_alloc(
            src_bgr24, width, height, src_stride_bytes, q, max_bytes, out_buf, out_actual_size
        );
    }

    if (g_rt.has_libjpeg8) {
        struct fj_jpeg_compress_struct cinfo;
        struct fj_err_ctx jerr;
        unsigned char* volatile mem_buf = NULL;
        unsigned long mem_size = 0;

        memset(&cinfo, 0, sizeof(cinfo));
        cinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;

        if (setjmp(jerr.env) != 0) {
            if (mem_buf) free(mem_buf);
            g_rt.destroy_compress(&cinfo);
            return FUJI_CODEC_ERR_CODEC;
        }

        g_rt.create_compress(&cinfo, FJ_JPEG_LIB_VERSION, sizeof(cinfo));
        g_rt.mem_dest(&cinfo, (unsigned char**)&mem_buf, &mem_size);

        cinfo.image_width      = (fj_JDIMENSION)width;
        cinfo.image_height     = (fj_JDIMENSION)height;
        cinfo.input_components = 3;
        cinfo.in_color_space   = FJ_JCS_EXT_BGR;

        g_rt.set_defaults(&cinfo);
        cinfo.write_JFIF_header = 0;
        g_rt.set_quality(&cinfo, q, 1);
        cinfo.dct_method = FJ_JDCT_ISLOW;
        /* 4:2:2 subsampling for photographic fidelity */
        cinfo.comp_info[0].h_samp_factor = 2;
        cinfo.comp_info[0].v_samp_factor = 1;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;

        g_rt.start_compress(&cinfo, 1);

        fj_JSAMPROW row_ptrs[16];
        int32_t y = 0;
        while (y < height) {
            int32_t batch = height - y;
            if (batch > 16) batch = 16;
            for (int32_t i = 0; i < batch; ++i) {
                row_ptrs[i] = (fj_JSAMPROW)(uintptr_t)(src_bgr24 + (size_t)(y + i) * (size_t)src_stride_bytes);
            }
            g_rt.write_scanlines(&cinfo, row_ptrs, (fj_JDIMENSION)batch);
            y += batch;
        }

        g_rt.finish_compress(&cinfo);
        g_rt.destroy_compress(&cinfo);

        if (!mem_buf || mem_size == 0 || mem_size > (unsigned long)INT32_MAX) {
            if (mem_buf) free(mem_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        int32_t actual = (int32_t)mem_size;
        if (out_actual_size) *out_actual_size = actual;
        if (max_bytes > 0 && actual > max_bytes) {
            free(mem_buf);
            return FUJI_CODEC_ERR_OVERFLOW;
        }
        *out_buf = mem_buf;
        return actual;
    }

    if (g_rt.has_libjpeg62) {
        /* Use standard JCS_RGB with 16-row BGR->RGB swap so both libjpeg-turbo v62 and IJG 6b work */
        struct fj62_jpeg_compress_struct cinfo;
        struct fj_err_ctx jerr;
        unsigned char* volatile mem_buf = NULL;
        unsigned long mem_size = 0;
        uint8_t* volatile rgb_batch = NULL;

        memset(&cinfo, 0, sizeof(cinfo));
        cinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;

        if (setjmp(jerr.env) != 0) {
            free(rgb_batch);
            if (mem_buf) free(mem_buf);
            g_rt.destroy_compress(&cinfo);
            return FUJI_CODEC_ERR_CODEC;
        }

        g_rt.create_compress(&cinfo, FJ_JPEG_LIB_VERSION_62, sizeof(cinfo));
        g_rt.mem_dest(&cinfo, (unsigned char**)&mem_buf, &mem_size);

        cinfo.image_width      = (fj_JDIMENSION)width;
        cinfo.image_height     = (fj_JDIMENSION)height;
        cinfo.input_components = 3;
        cinfo.in_color_space   = FJ_JCS_RGB;

        g_rt.set_defaults(&cinfo);
        cinfo.write_JFIF_header = 0;
        g_rt.set_quality(&cinfo, q, 1);
        cinfo.dct_method = FJ_JDCT_ISLOW;
        cinfo.comp_info[0].h_samp_factor = 2;
        cinfo.comp_info[0].v_samp_factor = 1;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;

        g_rt.start_compress(&cinfo, 1);

        size_t rgb_row_bytes = (size_t)width * 3u;
        rgb_batch = (uint8_t*)malloc(rgb_row_bytes * 16u);
        if (!rgb_batch) {
            g_rt.destroy_compress(&cinfo);
            if (mem_buf) free(mem_buf);
            return FUJI_CODEC_ERR_CODEC;
        }

        fj_JSAMPROW row_ptrs[16];
        int32_t y = 0;
        while (y < height) {
            int32_t batch = height - y;
            if (batch > 16) batch = 16;
            for (int32_t i = 0; i < batch; ++i) {
                const uint8_t* src_row = src_bgr24 + (size_t)(y + i) * (size_t)src_stride_bytes;
                uint8_t* dst_row = rgb_batch + (size_t)i * rgb_row_bytes;
                for (int32_t x = 0; x < width; ++x) {
                    dst_row[x * 3 + 0] = src_row[x * 3 + 2];
                    dst_row[x * 3 + 1] = src_row[x * 3 + 1];
                    dst_row[x * 3 + 2] = src_row[x * 3 + 0];
                }
                row_ptrs[i] = dst_row;
            }
            g_rt.write_scanlines(&cinfo, row_ptrs, (fj_JDIMENSION)batch);
            y += batch;
        }

        g_rt.finish_compress(&cinfo);
        g_rt.destroy_compress(&cinfo);
        free(rgb_batch);

        if (!mem_buf || mem_size == 0 || mem_size > (unsigned long)INT32_MAX) {
            if (mem_buf) free(mem_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        int32_t actual = (int32_t)mem_size;
        if (out_actual_size) *out_actual_size = actual;
        if (max_bytes > 0 && actual > max_bytes) {
            free(mem_buf);
            return FUJI_CODEC_ERR_OVERFLOW;
        }
        *out_buf = mem_buf;
        return actual;
    }

    if (g_rt.has_turbojpeg) {
        tjhandle tj = g_rt.tj_init_compress();
        if (!tj) return FUJI_CODEC_ERR_CODEC;
        unsigned char* tj_buf = NULL;
        unsigned long tj_size = 0;
        int rc = g_rt.tj_compress2(
            tj, src_bgr24, width, src_stride_bytes, height, FJ_TJPF_BGR,
            &tj_buf, &tj_size, FJ_TJSAMP_422, q, 0
        );
        g_rt.tj_destroy(tj);
        if (rc != 0 || !tj_buf || tj_size == 0 || tj_size > (unsigned long)INT32_MAX) {
            if (tj_buf) g_rt.tj_free(tj_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        int32_t actual = (int32_t)tj_size;
        if (out_actual_size) *out_actual_size = actual;
        if (max_bytes > 0 && actual > max_bytes) {
            g_rt.tj_free(tj_buf);
            return FUJI_CODEC_ERR_OVERFLOW;
        }
        uint8_t* out = (uint8_t*)malloc((size_t)actual);
        if (!out) {
            g_rt.tj_free(tj_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        memcpy(out, tj_buf, (size_t)actual);
        g_rt.tj_free(tj_buf);
        *out_buf = out;
        return actual;
    }

    return fj_builtin_jpeg_encode_bgr24_alloc(
        src_bgr24, width, height, src_stride_bytes, q, max_bytes, out_buf, out_actual_size
    );
}

static void fj_scale_bgr24_strip_row(
    const uint8_t* src_bgr,
    int32_t src_stride,
    int32_t src_h,
    int32_t crop_y,
    int32_t crop_h,
    int32_t dst_w,
    int32_t dst_h,
    int32_t dy,
    const int32_t* x_map,
    uint8_t* dst_row,
    int32_t swap_bgr_to_rgb,
    int32_t* prev_sy,
    const uint8_t* prev_dst_row
) {
    int32_t sy = crop_y + (int32_t)(((int64_t)dy * (int64_t)crop_h) / dst_h);
    sy = clamp_i32(sy, 0, src_h - 1);
    if (prev_dst_row && sy == *prev_sy) {
        memcpy(dst_row, prev_dst_row, (size_t)dst_w * 3u);
        return;
    }
    *prev_sy = sy;
    const uint8_t* srow = src_bgr + (size_t)sy * (size_t)src_stride;
    if (swap_bgr_to_rgb) {
        for (int32_t dx = 0; dx < dst_w; ++dx) {
            const uint8_t* sp = srow + x_map[dx];
            dst_row[dx * 3 + 0] = sp[2];
            dst_row[dx * 3 + 1] = sp[1];
            dst_row[dx * 3 + 2] = sp[0];
        }
    } else {
        for (int32_t dx = 0; dx < dst_w; ++dx) {
            const uint8_t* sp = srow + x_map[dx];
            dst_row[dx * 3 + 0] = sp[0];
            dst_row[dx * 3 + 1] = sp[1];
            dst_row[dx * 3 + 2] = sp[2];
        }
    }
}

FUJI_CODEC_EXPORT int32_t fuji_codec_jpeg_encode_scaled_bgr24(
    const uint8_t* src_bgr,
    int32_t src_w,
    int32_t src_h,
    int32_t crop_x,
    int32_t crop_y,
    int32_t crop_w,
    int32_t crop_h,
    int32_t dst_w,
    int32_t dst_h,
    int32_t quality,
    uint8_t* dst_jpeg,
    int32_t dst_cap,
    int32_t* out_len
) {
    if (!src_bgr || src_w <= 0 || src_h <= 0 ||
        crop_x < 0 || crop_y < 0 || crop_w <= 0 || crop_h <= 0 ||
        crop_x + crop_w > src_w || crop_y + crop_h > src_h ||
        dst_w <= 0 || dst_h <= 0 || dst_cap < 0) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }
    if (out_len) *out_len = 0;

    int32_t q = clamp_i32(quality, 1, 100);
    ensure_runtime_init();

    /* Use the multi-threaded SSE2 built-in pure-C encoder whenever external libjpeg is absent
     * OR for large scaled frames (>= 4 MP, e.g. 102MP capture) where multi-threaded DRI + exact
     * row-constant DCT beats single-threaded libjpeg by ~4-8x on both Linux and Windows! */
    if ((!g_rt.has_libjpeg8 && !g_rt.has_libjpeg62) ||
        ((int64_t)dst_w * (int64_t)dst_h >= 4000000LL)) {
        return fj_builtin_jpeg_encode_core(
            FJ_BUILTIN_SRC_SCALED_BGR24,
            src_bgr, src_w, src_h, src_w * 3,
            crop_x, crop_y, crop_w, crop_h,
            dst_w, dst_h, q, 0,
            dst_jpeg, dst_cap, NULL, out_len
        );
    }

    int32_t* volatile x_map = (int32_t*)malloc((size_t)dst_w * sizeof(int32_t));
    uint8_t* volatile strip_buf = (uint8_t*)malloc((size_t)dst_w * 16u * 3u);
    if (!x_map || !strip_buf) {
        free(x_map);
        free(strip_buf);
        return FUJI_CODEC_ERR_CODEC;
    }
    for (int32_t dx = 0; dx < dst_w; ++dx) {
        int32_t sx = crop_x + (int32_t)(((int64_t)dx * (int64_t)crop_w) / dst_w);
        sx = clamp_i32(sx, 0, src_w - 1);
        x_map[dx] = sx * 3;
    }

    if (g_rt.has_libjpeg8) {
        struct fj_jpeg_compress_struct cinfo;
        struct fj_err_ctx jerr;
        unsigned char* volatile mem_buf = NULL;
        unsigned long mem_size = 0;

        memset(&cinfo, 0, sizeof(cinfo));
        cinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;

        if (setjmp(jerr.env) != 0) {
            if (mem_buf) free(mem_buf);
            free(x_map);
            free(strip_buf);
            g_rt.destroy_compress(&cinfo);
            return FUJI_CODEC_ERR_CODEC;
        }

        g_rt.create_compress(&cinfo, FJ_JPEG_LIB_VERSION, sizeof(cinfo));
        g_rt.mem_dest(&cinfo, (unsigned char**)&mem_buf, &mem_size);

        cinfo.image_width      = (fj_JDIMENSION)dst_w;
        cinfo.image_height     = (fj_JDIMENSION)dst_h;
        cinfo.input_components = 3;
        cinfo.in_color_space   = FJ_JCS_EXT_BGR;

        g_rt.set_defaults(&cinfo);
        cinfo.write_JFIF_header = 0;
        g_rt.set_quality(&cinfo, q, 1);
        cinfo.dct_method = FJ_JDCT_ISLOW;
        cinfo.comp_info[0].h_samp_factor = 2;
        cinfo.comp_info[0].v_samp_factor = 1;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;

        g_rt.start_compress(&cinfo, 1);

        fj_JSAMPROW row_ptrs[16];
        size_t row_bytes = (size_t)dst_w * 3u;
        int32_t prev_sy = -1;
        const uint8_t* prev_row = NULL;
        int32_t y = 0;
        while (y < dst_h) {
            int32_t batch = dst_h - y;
            if (batch > 16) batch = 16;
            for (int32_t i = 0; i < batch; ++i) {
                uint8_t* dst_row = strip_buf + (size_t)i * row_bytes;
                fj_scale_bgr24_strip_row(
                    src_bgr, src_w * 3, src_h, crop_y, crop_h, dst_w, dst_h, y + i,
                    x_map, dst_row, 0, &prev_sy, prev_row
                );
                prev_row = dst_row;
                row_ptrs[i] = dst_row;
            }
            g_rt.write_scanlines(&cinfo, row_ptrs, (fj_JDIMENSION)batch);
            y += batch;
        }

        g_rt.finish_compress(&cinfo);
        g_rt.destroy_compress(&cinfo);
        free(x_map);
        free(strip_buf);

        if (!mem_buf || mem_size == 0 || mem_size > (unsigned long)INT32_MAX) {
            if (mem_buf) free(mem_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        int32_t actual = (int32_t)mem_size;
        if (out_len) *out_len = actual;
        if (!dst_jpeg || actual > dst_cap) {
            free(mem_buf);
            return FUJI_CODEC_ERR_OVERFLOW;
        }
        memcpy(dst_jpeg, mem_buf, (size_t)actual);
        free(mem_buf);
        return actual;
    }

    /* has_libjpeg62 */
    {
        struct fj62_jpeg_compress_struct cinfo;
        struct fj_err_ctx jerr;
        unsigned char* volatile mem_buf = NULL;
        unsigned long mem_size = 0;

        memset(&cinfo, 0, sizeof(cinfo));
        cinfo.err = g_rt.std_error(&jerr.pub);
        jerr.pub.error_exit = fj_jpeg_error_exit;
        jerr.pub.emit_message = fj_jpeg_emit_message;

        if (setjmp(jerr.env) != 0) {
            if (mem_buf) free(mem_buf);
            free(x_map);
            free(strip_buf);
            g_rt.destroy_compress(&cinfo);
            return FUJI_CODEC_ERR_CODEC;
        }

        g_rt.create_compress(&cinfo, FJ_JPEG_LIB_VERSION_62, sizeof(cinfo));
        g_rt.mem_dest(&cinfo, (unsigned char**)&mem_buf, &mem_size);

        cinfo.image_width      = (fj_JDIMENSION)dst_w;
        cinfo.image_height     = (fj_JDIMENSION)dst_h;
        cinfo.input_components = 3;
        cinfo.in_color_space   = FJ_JCS_RGB;

        g_rt.set_defaults(&cinfo);
        cinfo.write_JFIF_header = 0;
        g_rt.set_quality(&cinfo, q, 1);
        cinfo.dct_method = FJ_JDCT_ISLOW;
        cinfo.comp_info[0].h_samp_factor = 2;
        cinfo.comp_info[0].v_samp_factor = 1;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;

        g_rt.start_compress(&cinfo, 1);

        fj_JSAMPROW row_ptrs[16];
        size_t row_bytes = (size_t)dst_w * 3u;
        int32_t prev_sy = -1;
        const uint8_t* prev_row = NULL;
        int32_t y = 0;
        while (y < dst_h) {
            int32_t batch = dst_h - y;
            if (batch > 16) batch = 16;
            for (int32_t i = 0; i < batch; ++i) {
                uint8_t* dst_row = strip_buf + (size_t)i * row_bytes;
                fj_scale_bgr24_strip_row(
                    src_bgr, src_w * 3, src_h, crop_y, crop_h, dst_w, dst_h, y + i,
                    x_map, dst_row, 1, &prev_sy, prev_row
                );
                prev_row = dst_row;
                row_ptrs[i] = dst_row;
            }
            g_rt.write_scanlines(&cinfo, row_ptrs, (fj_JDIMENSION)batch);
            y += batch;
        }

        g_rt.finish_compress(&cinfo);
        g_rt.destroy_compress(&cinfo);
        free(x_map);
        free(strip_buf);

        if (!mem_buf || mem_size == 0 || mem_size > (unsigned long)INT32_MAX) {
            if (mem_buf) free(mem_buf);
            return FUJI_CODEC_ERR_CODEC;
        }
        int32_t actual = (int32_t)mem_size;
        if (out_len) *out_len = actual;
        if (!dst_jpeg || actual > dst_cap) {
            free(mem_buf);
            return FUJI_CODEC_ERR_OVERFLOW;
        }
        memcpy(dst_jpeg, mem_buf, (size_t)actual);
        free(mem_buf);
        return actual;
    }
}

/* ========================================================================= */
/* Wave 4: Atomic Native C Method-4 LZSS Page Decoder                        */
/* ========================================================================= */

FUJI_CODEC_EXPORT int32_t fuji_codec_method4_decode(
    const uint8_t* src,
    int32_t src_len,
    uint8_t* dst,
    int32_t dst_cap,
    uint8_t* history,
    int32_t* state
) {
    if (!state || !history || src_len < 0 || (src_len > 0 && !src) || dst_cap < 0) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }
    const int32_t total_output = state[0];
    const int32_t total_packed = state[1];
    int32_t cons = state[2];
    const int32_t start_prod = state[3];
    int32_t lit = state[4];
    int32_t mf  = state[5];

    if (total_output < 0 || total_packed < 0 || start_prod < 0 || start_prod > total_output || cons < 0) {
        return FUJI_CODEC_ERR_INVALID_ARGS;
    }
    if (src_len > total_packed - cons) {
        return -10;
    }

    const int32_t remaining_out = total_output - start_prod;
    const int32_t prefix_len = (start_prod < 2048) ? start_prod : 2048;
    const int32_t max_work_size = prefix_len + remaining_out;

    uint8_t stack_work[133120]; /* 2048 prefix + 128 KiB output: zero malloc for >99.9% of pages */
    uint8_t* heap_work = NULL;
    uint8_t* work = stack_work;
    int32_t work_cap = (int32_t)sizeof(stack_work);

    if (prefix_len > 0) {
        if (start_prod < 2048) {
            memcpy(work, history, (size_t)prefix_len);
        } else {
            const int32_t tail_start = start_prod & 2047;
            const int32_t first = 2048 - tail_start;
            memcpy(work, history + tail_start, (size_t)first);
            if (tail_start > 0) {
                memcpy(work + first, history, (size_t)tail_start);
            }
        }
    }

    int32_t pos = prefix_len;
    int32_t prod = start_prod;
    int32_t i = 0;
    int32_t rc = 0;

    #define M4_ENSURE_CAP(need_end) do { \
        if (__builtin_expect((need_end) > work_cap, 0)) { \
            int32_t next_cap = work_cap * 2; \
            if (next_cap < (need_end) + 4096) next_cap = (need_end) + 4096; \
            if (next_cap > max_work_size) next_cap = max_work_size; \
            uint8_t* nb = (uint8_t*)malloc((size_t)next_cap); \
            if (!nb) { rc = FUJI_CODEC_ERR_CODEC; goto fail; } \
            memcpy(nb, work, (size_t)pos); \
            free(heap_work); \
            heap_work = nb; \
            work = nb; \
            work_cap = next_cap; \
        } \
    } while (0)

    while (i < src_len) {
        if (lit > 0) {
            int32_t chunk = (lit < src_len - i) ? lit : (src_len - i);
            if (__builtin_expect(prod + chunk > total_output, 0)) { rc = -11; goto fail; }
            M4_ENSURE_CAP(pos + chunk);
            memcpy(work + pos, src + i, (size_t)chunk);
            pos += chunk;
            prod += chunk;
            lit -= chunk;
            i += chunk;
            cons += chunk;
            continue;
        }
        uint32_t v = src[i++];
        cons++;
        if (mf >= 0) {
            int32_t dist = ((mf & 127) << 4) | (int32_t)(v >> 4);
            int32_t cnt  = (int32_t)(v & 15u);
            if (__builtin_expect(dist < 1 || dist > prod || cnt <= 0, 0)) { rc = -12; goto fail; }
            if (__builtin_expect(prod + cnt > total_output, 0)) { rc = -11; goto fail; }
            mf = -1;
            M4_ENSURE_CAP(pos + cnt);
            uint8_t* dp = work + pos;
            const uint8_t* sp = dp - dist;
            if (dist >= cnt) {
                memcpy(dp, sp, (size_t)cnt);
            } else if (dist == 1) {
                memset(dp, sp[0], (size_t)cnt);
            } else {
                for (int32_t k = 0; k < cnt; ++k) dp[k] = sp[k];
            }
            pos += cnt;
            prod += cnt;
        } else if (v == 0u) {
            rc = -13;
            goto fail;
        } else if (v < 128u) {
            lit = (int32_t)v;
        } else {
            mf = (int32_t)v;
            if (__builtin_expect(i < src_len, 1)) {
                uint32_t v2 = src[i++];
                cons++;
                int32_t dist = ((mf & 127) << 4) | (int32_t)(v2 >> 4);
                int32_t cnt  = (int32_t)(v2 & 15u);
                if (__builtin_expect(dist < 1 || dist > prod || cnt <= 0, 0)) { rc = -12; goto fail; }
                if (__builtin_expect(prod + cnt > total_output, 0)) { rc = -11; goto fail; }
                mf = -1;
                M4_ENSURE_CAP(pos + cnt);
                uint8_t* dp = work + pos;
                const uint8_t* sp = dp - dist;
                if (dist >= cnt) {
                    memcpy(dp, sp, (size_t)cnt);
                } else if (dist == 1) {
                    memset(dp, sp[0], (size_t)cnt);
                } else {
                    for (int32_t k = 0; k < cnt; ++k) dp[k] = sp[k];
                }
                pos += cnt;
                prod += cnt;
            }
        }
    }
    #undef M4_ENSURE_CAP

    if (cons == total_packed && (lit != 0 || mf >= 0 || prod != total_output)) {
        rc = -14;
        goto fail;
    }

    const int32_t out_len = pos - prefix_len;
    if (out_len > dst_cap) {
        rc = FUJI_CODEC_ERR_OVERFLOW;
        goto fail;
    }
    if (out_len > 0) {
        if (!dst) { rc = FUJI_CODEC_ERR_INVALID_ARGS; goto fail; }
        memcpy(dst, work + prefix_len, (size_t)out_len);
        const int32_t to_copy = (out_len < 2048) ? out_len : 2048;
        const int32_t h_start = (prod - to_copy) & 2047;
        const int32_t first = (to_copy < 2048 - h_start) ? to_copy : (2048 - h_start);
        memcpy(history + h_start, work + pos - to_copy, (size_t)first);
        const int32_t rem = to_copy - first;
        if (rem > 0) {
            memcpy(history, work + pos - to_copy + first, (size_t)rem);
        }
    }
    state[2] = cons;
    state[3] = prod;
    state[4] = lit;
    state[5] = mf;
    free(heap_work);
    return out_len;

fail:
    free(heap_work);
    return rc;
}
