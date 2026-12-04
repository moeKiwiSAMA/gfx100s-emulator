/*
 * fuji_isp_simd.c - Multi-threaded AVX-512 / AVX2+FMA / SSE2 / Scalar CPU ISP
 * Demosaic (+ WB Gain + 3x3 CCM + 16x16x16 3D FilmSim LUT + Tone LUT +
 * UYVY422/YYUV422/NV16/NV12 + 5-tap HPF Focus Peaking + 256-bin YRGB Histogram
 * + Single-Pass AF Contrast) and Heavy Spatial Optical Filter Kernels
 * (Black Mist, UV Filter, Star Cross-Screen).
 */

#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <unistd.h>
#else
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "fuji_isp_simd.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) || defined(_M_X64)
#define FUJI_X86_64 1
#include <immintrin.h>
#if defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#endif
#if (defined(__GNUC__) && !defined(__clang__) && (__GNUC__ >= 7)) || \
    (defined(__clang__) && (__clang_major__ >= 7))
#define FUJI_HAS_AVX512_TARGET 1
#define FUJI_AVX512_TARGET __attribute__((target("avx512f,avx512bw,avx512dq,avx512vl,fma")))
#else
#define FUJI_HAS_AVX512_TARGET 0
#endif
#define FUJI_AVX2_TARGET __attribute__((target("avx2,fma")))
#else
#define FUJI_X86_64 0
#define FUJI_HAS_AVX512_TARGET 0
#endif

#define FUJI_PI 3.14159265358979323846
#define FUJI_ISP_MAX_THREADS 8

/* ========================================================================= */
/* Runtime CPUID / OSXSAVE SIMD Level Detection                              */
/* ========================================================================= */

static int ascii_eq_ci(const char* a, const char* b) {
    if (a == NULL || b == NULL) return 0;
    while (*a && *b) {
        int ca = (unsigned char)*a++;
        int cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static int parse_simd_cap_env(void) {
    const char* env = getenv("FUJI_ISP_SIMD_MAX");
    if (env == NULL || env[0] == '\0') return FUJI_ISP_SIMD_AVX512;
    if (ascii_eq_ci(env, "scalar") || ascii_eq_ci(env, "0")) return FUJI_ISP_SIMD_SCALAR;
    if (ascii_eq_ci(env, "sse2")   || ascii_eq_ci(env, "1")) return FUJI_ISP_SIMD_SSE2;
    if (ascii_eq_ci(env, "avx2")   || ascii_eq_ci(env, "2")) return FUJI_ISP_SIMD_AVX2;
    if (ascii_eq_ci(env, "avx512") || ascii_eq_ci(env, "3")) return FUJI_ISP_SIMD_AVX512;
    return FUJI_ISP_SIMD_AVX512;
}

#if FUJI_X86_64
static uint64_t read_xcr0(void) {
    uint32_t eax = 0u, edx = 0u;
    __asm__ __volatile__("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0u));
    return ((uint64_t)edx << 32) | (uint64_t)eax;
}

static int detect_hw_simd_level(void) {
    unsigned int eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    if (!__get_cpuid(0u, &eax, &ebx, &ecx, &edx)) {
        return FUJI_ISP_SIMD_SCALAR;
    }
    unsigned int max_leaf = eax;
    if (max_leaf < 1u) return FUJI_ISP_SIMD_SCALAR;

    __get_cpuid(1u, &eax, &ebx, &ecx, &edx);
    int has_sse2    = (edx & (1u << 26)) != 0u;
    int has_osxsave = (ecx & (1u << 27)) != 0u;
    int has_avx     = (ecx & (1u << 28)) != 0u;
    int has_fma     = (ecx & (1u << 12)) != 0u;
    if (!has_sse2) return FUJI_ISP_SIMD_SCALAR;

    int level = FUJI_ISP_SIMD_SSE2;
    if (has_osxsave && has_avx && max_leaf >= 7u) {
        uint64_t xcr0 = read_xcr0();
        if ((xcr0 & 0x6ull) == 0x6ull) {
            __get_cpuid_count(7u, 0u, &eax, &ebx, &ecx, &edx);
            int has_avx2 = (ebx & (1u << 5)) != 0u;
            if (has_avx2 && has_fma) {
                level = FUJI_ISP_SIMD_AVX2;
#if FUJI_HAS_AVX512_TARGET
                if ((xcr0 & 0xE6ull) == 0xE6ull) {
                    int has_512f  = (ebx & (1u << 16)) != 0u;
                    int has_512dq = (ebx & (1u << 17)) != 0u;
                    int has_512bw = (ebx & (1u << 30)) != 0u;
                    int has_512vl = (ebx & (1u << 31)) != 0u;
                    if (has_512f && has_512dq && has_512bw && has_512vl) {
                        level = FUJI_ISP_SIMD_AVX512;
                    }
                }
#endif
            }
        }
    }
    return level;
}
#else
static int detect_hw_simd_level(void) {
    return FUJI_ISP_SIMD_SCALAR;
}
#endif

static int g_hw_simd_level = -1;

static int get_simd_level(void) {
    if (g_hw_simd_level < 0) {
        g_hw_simd_level = detect_hw_simd_level();
    }
    int cap = parse_simd_cap_env();
    return g_hw_simd_level < cap ? g_hw_simd_level : cap;
}

static int detect_default_threads(void) {
    const char* env = getenv("FUJI_ISP_SIMD_THREADS");
    if (env != NULL && env[0] != '\0') {
        int v = atoi(env);
        if (v >= 1) {
            return v > FUJI_ISP_MAX_THREADS ? FUJI_ISP_MAX_THREADS : v;
        }
    }
    int cores = 4;
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    if (si.dwNumberOfProcessors >= 1) {
        cores = (int)si.dwNumberOfProcessors;
    }
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n >= 1) cores = (int)n;
#endif
    if (cores < 1) cores = 1;
    if (cores > FUJI_ISP_MAX_THREADS) cores = FUJI_ISP_MAX_THREADS;
    return cores;
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_simd_abi_version(void) {
    return FUJI_ISP_SIMD_ABI_VERSION;
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_simd_level(void) {
    return get_simd_level();
}

FUJI_ISP_SIMD_EXPORT const char* fuji_isp_simd_backend_name(void) {
    switch (get_simd_level()) {
        case FUJI_ISP_SIMD_AVX512: return "avx512-mt";
        case FUJI_ISP_SIMD_AVX2:   return "avx2-mt";
        case FUJI_ISP_SIMD_SSE2:   return "sse2-mt";
        default:                   return "scalar-mt";
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_simd_default_threads(void) {
    return detect_default_threads();
}

/* ========================================================================= */
/* Lightweight Persistent Worker Thread Pool (POSIX pthread / Win32 native)  */
/* Caller executes task 0 inline; up to FUJI_ISP_MAX_THREADS-1 workers run   */
/* tasks 1..num_tasks-1 concurrently and join before returning to caller.    */
/* ========================================================================= */

typedef void (*fuji_task_fn)(int32_t task_idx, int32_t num_tasks, void* ctx);

typedef struct {
    _Alignas(64) uint64_t gen;
} fuji_padded_gen;

static inline void fuji_pool_pause(void) {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    __asm__ __volatile__("pause");
#elif defined(__aarch64__) || defined(_M_ARM64)
    __asm__ __volatile__("yield");
#endif
}

typedef struct {
#if defined(_WIN32)
    CRITICAL_SECTION submit_cs;
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE wake_cv[FUJI_ISP_MAX_THREADS - 1];
    CONDITION_VARIABLE done_cv;
    HANDLE workers[FUJI_ISP_MAX_THREADS - 1];
#else
    pthread_mutex_t submit_mu;
    pthread_mutex_t mu;
    pthread_cond_t wake_cv[FUJI_ISP_MAX_THREADS - 1];
    pthread_cond_t done_cv;
    pthread_t workers[FUJI_ISP_MAX_THREADS - 1];
#endif
    int initialized;
    int shutdown;
    int num_workers;
    fuji_task_fn fn;
    void* ctx;
    int32_t active_tasks;
    fuji_padded_gen worker_gen[FUJI_ISP_MAX_THREADS - 1];
    _Alignas(64) int32_t remaining;
    _Alignas(64) uint32_t parked_mask;
    _Alignas(64) uint32_t caller_parked;
} fuji_thread_pool;

static fuji_thread_pool g_pool;

#if defined(_WIN32)
static INIT_ONCE g_pool_once = INIT_ONCE_STATIC_INIT;

static DWORD WINAPI pool_worker_main(LPVOID arg) {
    int32_t worker_slot = (int32_t)(intptr_t)arg; /* 1..num_workers */
    int32_t idx = worker_slot - 1;
    uint32_t my_bit = 1u << (uint32_t)idx;
    uint64_t seen_gen = 0;
    for (;;) {
        uint64_t cur = __atomic_load_n(&g_pool.worker_gen[idx].gen, __ATOMIC_ACQUIRE);
        if (cur == seen_gen && !__atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE)) {
            for (uint32_t s = 0u; s < 2500u; ++s) {
                fuji_pool_pause();
                cur = __atomic_load_n(&g_pool.worker_gen[idx].gen, __ATOMIC_ACQUIRE);
                if (cur != seen_gen || __atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE)) break;
            }
        }
        if (cur == seen_gen && !__atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE)) {
            EnterCriticalSection(&g_pool.cs);
            __atomic_fetch_or(&g_pool.parked_mask, my_bit, __ATOMIC_SEQ_CST);
            while (!__atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE) &&
                   __atomic_load_n(&g_pool.worker_gen[idx].gen, __ATOMIC_SEQ_CST) == seen_gen) {
                SleepConditionVariableCS(&g_pool.wake_cv[idx], &g_pool.cs, INFINITE);
            }
            __atomic_fetch_and(&g_pool.parked_mask, ~my_bit, __ATOMIC_RELAXED);
            LeaveCriticalSection(&g_pool.cs);
            cur = __atomic_load_n(&g_pool.worker_gen[idx].gen, __ATOMIC_ACQUIRE);
        }
        if (__atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE)) {
            return 0;
        }
        seen_gen = cur;
        fuji_task_fn fn = g_pool.fn;
        void* ctx = g_pool.ctx;
        int32_t ntasks = g_pool.active_tasks;

        if (worker_slot < ntasks && fn != NULL) {
            fn(worker_slot, ntasks, ctx);
        }

        if (__atomic_sub_fetch(&g_pool.remaining, 1, __ATOMIC_SEQ_CST) == 0) {
            if (__atomic_load_n(&g_pool.caller_parked, __ATOMIC_SEQ_CST) != 0u) {
                EnterCriticalSection(&g_pool.cs);
                WakeConditionVariable(&g_pool.done_cv);
                LeaveCriticalSection(&g_pool.cs);
            }
        }
    }
}

static BOOL CALLBACK pool_init_once_cb(PINIT_ONCE once, PVOID param, PVOID* context) {
    (void)once; (void)param; (void)context;
    InitializeCriticalSection(&g_pool.submit_cs);
    InitializeCriticalSection(&g_pool.cs);
    InitializeConditionVariable(&g_pool.done_cv);
    g_pool.shutdown = 0;
    g_pool.remaining = 0;
    g_pool.parked_mask = 0u;
    g_pool.caller_parked = 0u;
    g_pool.num_workers = FUJI_ISP_MAX_THREADS - 1;
    for (int i = 0; i < g_pool.num_workers; ++i) {
        g_pool.worker_gen[i].gen = 0u;
        InitializeConditionVariable(&g_pool.wake_cv[i]);
        g_pool.workers[i] = CreateThread(NULL, 0, pool_worker_main, (LPVOID)(intptr_t)(i + 1), 0, NULL);
        if (g_pool.workers[i] == NULL) {
            g_pool.num_workers = i;
            break;
        }
    }
    g_pool.initialized = 1;
    return TRUE;
}

static void pool_ensure_init(void) {
    InitOnceExecuteOnce(&g_pool_once, pool_init_once_cb, NULL, NULL);
}

static void pool_parallel_run(int32_t num_tasks, fuji_task_fn fn, void* ctx) {
    if (num_tasks <= 1) {
        fn(0, 1, ctx);
        return;
    }
    pool_ensure_init();
    if (g_pool.num_workers <= 0) {
        for (int32_t i = 0; i < num_tasks; ++i) fn(i, num_tasks, ctx);
        return;
    }
    if (!TryEnterCriticalSection(&g_pool.submit_cs)) {
        /* Concurrent JVM caller: run inline without blocking or deadlocking. */
        for (int32_t i = 0; i < num_tasks; ++i) fn(i, num_tasks, ctx);
        return;
    }
    int32_t clamped = num_tasks;
    if (clamped > g_pool.num_workers + 1) clamped = g_pool.num_workers + 1;
    int32_t need_workers = clamped - 1;

    g_pool.fn = fn;
    g_pool.ctx = ctx;
    g_pool.active_tasks = clamped;
    __atomic_store_n(&g_pool.remaining, need_workers, __ATOMIC_RELEASE);
    uint32_t active_mask = 0u;
    for (int32_t i = 0; i < need_workers; ++i) {
        active_mask |= (1u << (uint32_t)i);
        uint64_t next_g = __atomic_load_n(&g_pool.worker_gen[i].gen, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_pool.worker_gen[i].gen, next_g, __ATOMIC_RELEASE);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t wake_mask = __atomic_load_n(&g_pool.parked_mask, __ATOMIC_RELAXED) & active_mask;
    if (wake_mask != 0u) {
        EnterCriticalSection(&g_pool.cs);
        for (int32_t i = 0; i < need_workers; ++i) {
            if ((wake_mask & (1u << (uint32_t)i)) != 0u) {
                WakeConditionVariable(&g_pool.wake_cv[i]);
            }
        }
        LeaveCriticalSection(&g_pool.cs);
    }

    /* Calling thread executes task 0 concurrently */
    fn(0, clamped, ctx);

    for (uint32_t s = 0u; s < 4000u && __atomic_load_n(&g_pool.remaining, __ATOMIC_ACQUIRE) > 0; ++s) {
        fuji_pool_pause();
    }
    if (__atomic_load_n(&g_pool.remaining, __ATOMIC_ACQUIRE) > 0) {
        EnterCriticalSection(&g_pool.cs);
        __atomic_store_n(&g_pool.caller_parked, 1u, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&g_pool.remaining, __ATOMIC_SEQ_CST) > 0) {
            SleepConditionVariableCS(&g_pool.done_cv, &g_pool.cs, INFINITE);
        }
        __atomic_store_n(&g_pool.caller_parked, 0u, __ATOMIC_RELAXED);
        LeaveCriticalSection(&g_pool.cs);
    }
    LeaveCriticalSection(&g_pool.submit_cs);
}
#else
static pthread_once_t g_pool_once = PTHREAD_ONCE_INIT;

static void* pool_worker_main(void* arg) {
    int32_t worker_slot = (int32_t)(intptr_t)arg; /* 1..num_workers */
    int32_t idx = worker_slot - 1;
    uint32_t my_bit = 1u << (uint32_t)idx;
    uint64_t seen_gen = 0;
    for (;;) {
        uint64_t cur = __atomic_load_n(&g_pool.worker_gen[idx].gen, __ATOMIC_ACQUIRE);
        if (cur == seen_gen && !__atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE)) {
            for (uint32_t s = 0u; s < 2500u; ++s) {
                fuji_pool_pause();
                cur = __atomic_load_n(&g_pool.worker_gen[idx].gen, __ATOMIC_ACQUIRE);
                if (cur != seen_gen || __atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE)) break;
            }
        }
        if (cur == seen_gen && !__atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE)) {
            pthread_mutex_lock(&g_pool.mu);
            __atomic_fetch_or(&g_pool.parked_mask, my_bit, __ATOMIC_SEQ_CST);
            while (!__atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE) &&
                   __atomic_load_n(&g_pool.worker_gen[idx].gen, __ATOMIC_SEQ_CST) == seen_gen) {
                pthread_cond_wait(&g_pool.wake_cv[idx], &g_pool.mu);
            }
            __atomic_fetch_and(&g_pool.parked_mask, ~my_bit, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_pool.mu);
            cur = __atomic_load_n(&g_pool.worker_gen[idx].gen, __ATOMIC_ACQUIRE);
        }
        if (__atomic_load_n(&g_pool.shutdown, __ATOMIC_ACQUIRE)) {
            return NULL;
        }
        seen_gen = cur;
        fuji_task_fn fn = g_pool.fn;
        void* ctx = g_pool.ctx;
        int32_t ntasks = g_pool.active_tasks;

        if (worker_slot < ntasks && fn != NULL) {
            fn(worker_slot, ntasks, ctx);
        }

        if (__atomic_sub_fetch(&g_pool.remaining, 1, __ATOMIC_SEQ_CST) == 0) {
            if (__atomic_load_n(&g_pool.caller_parked, __ATOMIC_SEQ_CST) != 0u) {
                pthread_mutex_lock(&g_pool.mu);
                pthread_cond_signal(&g_pool.done_cv);
                pthread_mutex_unlock(&g_pool.mu);
            }
        }
    }
}

static void pool_init_once_cb(void) {
    pthread_mutex_init(&g_pool.submit_mu, NULL);
    pthread_mutex_init(&g_pool.mu, NULL);
    pthread_cond_init(&g_pool.done_cv, NULL);
    g_pool.shutdown = 0;
    g_pool.remaining = 0;
    g_pool.parked_mask = 0u;
    g_pool.caller_parked = 0u;
    g_pool.num_workers = FUJI_ISP_MAX_THREADS - 1;
    for (int i = 0; i < g_pool.num_workers; ++i) {
        g_pool.worker_gen[i].gen = 0u;
        pthread_cond_init(&g_pool.wake_cv[i], NULL);
        if (pthread_create(&g_pool.workers[i], NULL, pool_worker_main, (void*)(intptr_t)(i + 1)) != 0) {
            pthread_cond_destroy(&g_pool.wake_cv[i]);
            g_pool.num_workers = i;
            break;
        }
    }
    g_pool.initialized = 1;
}

__attribute__((destructor))
static void pool_destroy_on_unload(void) {
    if (!g_pool.initialized) return;
    pthread_mutex_lock(&g_pool.mu);
    __atomic_store_n(&g_pool.shutdown, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < g_pool.num_workers; ++i) {
        pthread_cond_signal(&g_pool.wake_cv[i]);
    }
    pthread_mutex_unlock(&g_pool.mu);
    for (int i = 0; i < g_pool.num_workers; ++i) {
        pthread_join(g_pool.workers[i], NULL);
        pthread_cond_destroy(&g_pool.wake_cv[i]);
    }
    pthread_cond_destroy(&g_pool.done_cv);
    pthread_mutex_destroy(&g_pool.mu);
    pthread_mutex_destroy(&g_pool.submit_mu);
    g_pool.initialized = 0;
}

static void pool_ensure_init(void) {
    pthread_once(&g_pool_once, pool_init_once_cb);
}

static void pool_parallel_run(int32_t num_tasks, fuji_task_fn fn, void* ctx) {
    if (num_tasks <= 1) {
        fn(0, 1, ctx);
        return;
    }
    pool_ensure_init();
    if (g_pool.num_workers <= 0) {
        for (int32_t i = 0; i < num_tasks; ++i) fn(i, num_tasks, ctx);
        return;
    }
    if (pthread_mutex_trylock(&g_pool.submit_mu) != 0) {
        for (int32_t i = 0; i < num_tasks; ++i) fn(i, num_tasks, ctx);
        return;
    }
    int32_t clamped = num_tasks;
    if (clamped > g_pool.num_workers + 1) clamped = g_pool.num_workers + 1;
    int32_t need_workers = clamped - 1;

    g_pool.fn = fn;
    g_pool.ctx = ctx;
    g_pool.active_tasks = clamped;
    __atomic_store_n(&g_pool.remaining, need_workers, __ATOMIC_RELEASE);
    uint32_t active_mask = 0u;
    for (int32_t i = 0; i < need_workers; ++i) {
        active_mask |= (1u << (uint32_t)i);
        uint64_t next_g = __atomic_load_n(&g_pool.worker_gen[i].gen, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_pool.worker_gen[i].gen, next_g, __ATOMIC_RELEASE);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t wake_mask = __atomic_load_n(&g_pool.parked_mask, __ATOMIC_RELAXED) & active_mask;
    if (wake_mask != 0u) {
        pthread_mutex_lock(&g_pool.mu);
        for (int32_t i = 0; i < need_workers; ++i) {
            if ((wake_mask & (1u << (uint32_t)i)) != 0u) {
                pthread_cond_signal(&g_pool.wake_cv[i]);
            }
        }
        pthread_mutex_unlock(&g_pool.mu);
    }

    /* Calling thread executes task 0 concurrently */
    fn(0, clamped, ctx);

    for (uint32_t s = 0u; s < 4000u && __atomic_load_n(&g_pool.remaining, __ATOMIC_ACQUIRE) > 0; ++s) {
        fuji_pool_pause();
    }
    if (__atomic_load_n(&g_pool.remaining, __ATOMIC_ACQUIRE) > 0) {
        pthread_mutex_lock(&g_pool.mu);
        __atomic_store_n(&g_pool.caller_parked, 1u, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&g_pool.remaining, __ATOMIC_SEQ_CST) > 0) {
            pthread_cond_wait(&g_pool.done_cv, &g_pool.mu);
        }
        __atomic_store_n(&g_pool.caller_parked, 0u, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&g_pool.mu);
    }
    pthread_mutex_unlock(&g_pool.submit_mu);
}
#endif

static int32_t resolve_threads(int32_t req_threads, int32_t work_items, int32_t min_items_per_thread) {
    int32_t t = (req_threads <= 0) ? detect_default_threads() : req_threads;
    if (t > FUJI_ISP_MAX_THREADS) t = FUJI_ISP_MAX_THREADS;
    if (t < 1) t = 1;
    if (min_items_per_thread > 0 && work_items < min_items_per_thread * 2) return 1;
    if (min_items_per_thread > 0) {
        int32_t max_t = work_items / min_items_per_thread;
        if (max_t < 1) max_t = 1;
        if (t > max_t) t = max_t;
    }
    return t;
}

/* ========================================================================= */
/* Common Scalar Helpers                                                     */
/* ========================================================================= */

static inline int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint8_t clamp_u8_i32(int32_t v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline void store_u32_le(uint8_t* p, uint32_t v) {
    memcpy(p, &v, sizeof(v));
}

static void fill_u32_pattern(uint8_t* dst, int32_t byte_len, uint32_t pattern) {
    int32_t n = byte_len >> 2;
    for (int32_t i = 0; i < n; ++i) {
        store_u32_le(dst + (i << 2), pattern);
    }
}

static int32_t g_sample8_to_12[256];
static volatile int g_sample8_inited = 0;

static void init_sample8_to_12(void) {
    if (g_sample8_inited) return;
    for (int i = 0; i < 256; ++i) {
        g_sample8_to_12[i] = (i * 4095) / 255;
    }
    g_sample8_inited = 1;
}

/* ========================================================================= */
/* PART 1: Multi-Threaded SIMD CPU ISP Pipeline                              */
/* ========================================================================= */

#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void convert_bayer_row_u16_avx512(const uint8_t* src, int32_t src_w, int32_t* dst_inner) {
    int32_t x = 0;
    for (; x + 16 <= src_w; x += 16) {
        __m256i v16 = _mm256_loadu_si256((const __m256i*)(src + (x << 1)));
        __m512i v32 = _mm512_cvtepu16_epi32(v16);
        _mm512_storeu_si512((void*)(dst_inner + x), _mm512_srli_epi32(v32, 4));
    }
    for (; x < src_w; ++x) {
        int32_t off = x << 1;
        dst_inner[x] = (((int32_t)src[off]) | (((int32_t)src[off + 1]) << 8)) >> 4;
    }
}
#endif

FUJI_AVX2_TARGET
static void convert_bayer_row_u16_avx2(const uint8_t* src, int32_t src_w, int32_t* dst_inner) {
    int32_t x = 0;
    for (; x + 8 <= src_w; x += 8) {
        __m128i v16 = _mm_loadu_si128((const __m128i*)(src + (x << 1)));
        __m256i v32 = _mm256_cvtepu16_epi32(v16);
        _mm256_storeu_si256((__m256i*)(dst_inner + x), _mm256_srli_epi32(v32, 4));
    }
    for (; x < src_w; ++x) {
        int32_t off = x << 1;
        dst_inner[x] = (((int32_t)src[off]) | (((int32_t)src[off + 1]) << 8)) >> 4;
    }
}

static void convert_bayer_row_u16_sse2(const uint8_t* src, int32_t src_w, int32_t* dst_inner) {
    const __m128i zero = _mm_setzero_si128();
    int32_t x = 0;
    for (; x + 8 <= src_w; x += 8) {
        __m128i v16 = _mm_loadu_si128((const __m128i*)(src + (x << 1)));
        __m128i lo = _mm_srli_epi32(_mm_unpacklo_epi16(v16, zero), 4);
        __m128i hi = _mm_srli_epi32(_mm_unpackhi_epi16(v16, zero), 4);
        _mm_storeu_si128((__m128i*)(dst_inner + x), lo);
        _mm_storeu_si128((__m128i*)(dst_inner + x + 4), hi);
    }
    for (; x < src_w; ++x) {
        int32_t off = x << 1;
        dst_inner[x] = (((int32_t)src[off]) | (((int32_t)src[off + 1]) << 8)) >> 4;
    }
}
#endif

static void convert_bayer_row_to_i32(
    const uint8_t* raw,
    int32_t sy,
    int32_t src_w,
    int32_t is_16bit,
    int simd_level,
    int32_t* out_padded /* length src_w + 2; pixels live at [1..src_w] */
) {
    int32_t* inner = out_padded + 1;
    if (is_16bit) {
        const uint8_t* src = raw + (size_t)sy * (size_t)src_w * 2u;
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
        if (simd_level >= FUJI_ISP_SIMD_AVX512) {
            convert_bayer_row_u16_avx512(src, src_w, inner);
        } else
#endif
        if (simd_level >= FUJI_ISP_SIMD_AVX2) {
            convert_bayer_row_u16_avx2(src, src_w, inner);
        } else if (simd_level >= FUJI_ISP_SIMD_SSE2) {
            convert_bayer_row_u16_sse2(src, src_w, inner);
        } else
#endif
        {
            (void)simd_level;
            for (int32_t x = 0; x < src_w; ++x) {
                int32_t off = x << 1;
                inner[x] = (((int32_t)src[off]) | (((int32_t)src[off + 1]) << 8)) >> 4;
            }
        }
    } else {
        const uint8_t* src = raw + (size_t)sy * (size_t)src_w;
        for (int32_t x = 0; x < src_w; ++x) {
            inner[x] = g_sample8_to_12[src[x]];
        }
    }
    /* Mirror edge columns by 1 to preserve 2x2 RGGB Bayer CFA parity (BUG-V3-7-6). */
    out_padded[0]         = (src_w > 1) ? inner[1] : inner[0];
    out_padded[src_w + 1] = (src_w > 1) ? inner[src_w - 2] : inner[0];
}

/* 16x16x16 3D LUT trilinear interpolation (scalar reference) */
static inline void apply_lut3d_scalar(
    const float* lut3d,
    int32_t r8, int32_t g8, int32_t b8,
    int32_t* out_r, int32_t* out_g, int32_t* out_b
) {
    const float scale = 15.0f / 255.0f;
    float fr = (float)r8 * scale;
    float fg = (float)g8 * scale;
    float fb = (float)b8 * scale;
    int32_t r0 = (int32_t)fr; if (r0 > 14) r0 = 14;
    int32_t g0 = (int32_t)fg; if (g0 > 14) g0 = 14;
    int32_t b0 = (int32_t)fb; if (b0 > 14) b0 = 14;
    float dr = fr - (float)r0;
    float dg = fg - (float)g0;
    float db = fb - (float)b0;

    int32_t base = ((b0 * 16 + g0) * 16 + r0) * 3;
    const float* p000 = lut3d + base;
    const float* p100 = p000 + 3;
    const float* p010 = p000 + 48;
    const float* p110 = p010 + 3;
    const float* p001 = p000 + 768;
    const float* p101 = p001 + 3;
    const float* p011 = p001 + 48;
    const float* p111 = p011 + 3;

    int32_t res[3];
    for (int c = 0; c < 3; ++c) {
        float c00 = p000[c] + (p100[c] - p000[c]) * dr;
        float c10 = p010[c] + (p110[c] - p010[c]) * dr;
        float c01 = p001[c] + (p101[c] - p001[c]) * dr;
        float c11 = p011[c] + (p111[c] - p011[c]) * dr;
        float c0  = c00 + (c10 - c00) * dg;
        float c1  = c01 + (c11 - c01) * dg;
        float val = c0 + (c1 - c0) * db;
        if (val < 0.0f) val = 0.0f;
        if (val > 1.0f) val = 1.0f;
        res[c] = clamp_i32((int32_t)(val * 255.0f + 0.5f), 0, 255);
    }
    *out_r = res[0];
    *out_g = res[1];
    *out_b = res[2];
}

static void isp_process_row_scalar(
    const int32_t* sp, const int32_t* sc, const int32_t* sn, int32_t sy_odd,
    const int32_t* src_x_map, int32_t off_x, int32_t end_x,
    int32_t gain_r, int32_t gain_g, int32_t gain_b, int32_t unity_gain,
    int32_t has_ccm, const int32_t* ccm,
    const int32_t* lut_r, const int32_t* lut_g, const int32_t* lut_b,
    const float* lut3d,
    int32_t has_yuv_mat, const int32_t* yuv_mat, int32_t yuv_shift, int32_t yuv_half,
    uint8_t* row_r, uint8_t* row_g, uint8_t* row_b, uint8_t* row_y
) {
    for (int32_t x = off_x; x < end_x; ++x) {
        int32_t sx = src_x_map[x];
        int32_t sx_odd = sx & 1;
        int32_t c  = sc[sx];
        int32_t l  = sc[sx - 1];
        int32_t r  = sc[sx + 1];
        int32_t u  = sp[sx];
        int32_t d  = sn[sx];
        int32_t ul = sp[sx - 1];
        int32_t ur = sp[sx + 1];
        int32_t dl = sn[sx - 1];
        int32_t dr = sn[sx + 1];

        int32_t r_lin, g_lin, b_lin;
        if (!sy_odd && !sx_odd) {
            r_lin = c;
            g_lin = (l + r + u + d + 2) >> 2;
            b_lin = (ul + ur + dl + dr + 2) >> 2;
        } else if (!sy_odd && sx_odd) {
            r_lin = (l + r + 1) >> 1;
            g_lin = c;
            b_lin = (u + d + 1) >> 1;
        } else if (sy_odd && !sx_odd) {
            r_lin = (u + d + 1) >> 1;
            g_lin = c;
            b_lin = (l + r + 1) >> 1;
        } else {
            r_lin = (ul + ur + dl + dr + 2) >> 2;
            g_lin = (l + r + u + d + 2) >> 2;
            b_lin = c;
        }

        if (!unity_gain) {
            r_lin = clamp_i32((int32_t)(((int64_t)r_lin * (int64_t)gain_r) >> 10), 0, 4095);
            g_lin = clamp_i32((int32_t)(((int64_t)g_lin * (int64_t)gain_g) >> 10), 0, 4095);
            b_lin = clamp_i32((int32_t)(((int64_t)b_lin * (int64_t)gain_b) >> 10), 0, 4095);
        }

        int32_t ri, gi, bi;
        if (has_ccm) {
            ri = clamp_i32((ccm[0] * r_lin + ccm[1] * g_lin + ccm[2] * b_lin + 512) >> 10, 0, 4095);
            gi = clamp_i32((ccm[3] * r_lin + ccm[4] * g_lin + ccm[5] * b_lin + 512) >> 10, 0, 4095);
            bi = clamp_i32((ccm[6] * r_lin + ccm[7] * g_lin + ccm[8] * b_lin + 512) >> 10, 0, 4095);
        } else {
            ri = r_lin; gi = g_lin; bi = b_lin;
        }

        int32_t r8 = lut_r[ri];
        int32_t g8 = lut_g[gi];
        int32_t b8 = lut_b[bi];

        if (lut3d != NULL) {
            apply_lut3d_scalar(lut3d, r8, g8, b8, &r8, &g8, &b8);
        }

        int32_t y8;
        if (has_yuv_mat) {
            y8 = clamp_i32((yuv_mat[0] * r8 + yuv_mat[1] * g8 + yuv_mat[2] * b8 + yuv_half) >> yuv_shift, 0, 255);
        } else {
            y8 = clamp_i32((77 * r8 + 150 * g8 + 29 * b8 + 128) >> 8, 0, 255);
        }
        row_r[x] = (uint8_t)r8;
        row_g[x] = (uint8_t)g8;
        row_b[x] = (uint8_t)b8;
        row_y[x] = (uint8_t)y8;
    }
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static inline void apply_lut3d_8_avx2(
    const float* lut3d,
    __m256i* r8_io, __m256i* g8_io, __m256i* b8_io
) {
    const __m256 v_scale = _mm256_set1_ps(15.0f / 255.0f);
    const __m256 v_zero_f = _mm256_setzero_ps();
    const __m256 v_one_f  = _mm256_set1_ps(1.0f);
    const __m256 v_255_f  = _mm256_set1_ps(255.0f);
    const __m256 v_half_f = _mm256_set1_ps(0.5f);
    const __m256i v_14    = _mm256_set1_epi32(14);
    const __m256i v_zero  = _mm256_setzero_si256();
    const __m256i v_255   = _mm256_set1_epi32(255);

    __m256 fr = _mm256_mul_ps(_mm256_cvtepi32_ps(*r8_io), v_scale);
    __m256 fg = _mm256_mul_ps(_mm256_cvtepi32_ps(*g8_io), v_scale);
    __m256 fb = _mm256_mul_ps(_mm256_cvtepi32_ps(*b8_io), v_scale);

    __m256i r0 = _mm256_min_epi32(_mm256_cvttps_epi32(fr), v_14);
    __m256i g0 = _mm256_min_epi32(_mm256_cvttps_epi32(fg), v_14);
    __m256i b0 = _mm256_min_epi32(_mm256_cvttps_epi32(fb), v_14);

    __m256 dr = _mm256_sub_ps(fr, _mm256_cvtepi32_ps(r0));
    __m256 dg = _mm256_sub_ps(fg, _mm256_cvtepi32_ps(g0));
    __m256 db = _mm256_sub_ps(fb, _mm256_cvtepi32_ps(b0));

    /* idx000 = ((b0 * 16 + g0) * 16 + r0) * 3 */
    __m256i lin = _mm256_add_epi32(_mm256_slli_epi32(b0, 8), _mm256_add_epi32(_mm256_slli_epi32(g0, 4), r0));
    __m256i i000 = _mm256_add_epi32(lin, _mm256_slli_epi32(lin, 1));
    __m256i i100 = _mm256_add_epi32(i000, _mm256_set1_epi32(3));
    __m256i i010 = _mm256_add_epi32(i000, _mm256_set1_epi32(48));
    __m256i i110 = _mm256_add_epi32(i010, _mm256_set1_epi32(3));
    __m256i i001 = _mm256_add_epi32(i000, _mm256_set1_epi32(768));
    __m256i i101 = _mm256_add_epi32(i001, _mm256_set1_epi32(3));
    __m256i i011 = _mm256_add_epi32(i001, _mm256_set1_epi32(48));
    __m256i i111 = _mm256_add_epi32(i011, _mm256_set1_epi32(3));

    __m256i* outs[3] = { r8_io, g8_io, b8_io };
    for (int c = 0; c < 3; ++c) {
        const float* base = lut3d + c;
        __m256 c000 = _mm256_i32gather_ps(base, i000, 4);
        __m256 c100 = _mm256_i32gather_ps(base, i100, 4);
        __m256 c010 = _mm256_i32gather_ps(base, i010, 4);
        __m256 c110 = _mm256_i32gather_ps(base, i110, 4);
        __m256 c001 = _mm256_i32gather_ps(base, i001, 4);
        __m256 c101 = _mm256_i32gather_ps(base, i101, 4);
        __m256 c011 = _mm256_i32gather_ps(base, i011, 4);
        __m256 c111 = _mm256_i32gather_ps(base, i111, 4);

        __m256 c00 = _mm256_fmadd_ps(_mm256_sub_ps(c100, c000), dr, c000);
        __m256 c10 = _mm256_fmadd_ps(_mm256_sub_ps(c110, c010), dr, c010);
        __m256 c01 = _mm256_fmadd_ps(_mm256_sub_ps(c101, c001), dr, c001);
        __m256 c11 = _mm256_fmadd_ps(_mm256_sub_ps(c111, c011), dr, c011);
        __m256 c0  = _mm256_fmadd_ps(_mm256_sub_ps(c10, c00), dg, c00);
        __m256 c1  = _mm256_fmadd_ps(_mm256_sub_ps(c11, c01), dg, c01);
        __m256 val = _mm256_fmadd_ps(_mm256_sub_ps(c1, c0), db, c0);
        val = _mm256_min_ps(v_one_f, _mm256_max_ps(v_zero_f, val));
        __m256i vi = _mm256_cvttps_epi32(_mm256_fmadd_ps(val, v_255_f, v_half_f));
        *outs[c] = _mm256_max_epi32(v_zero, _mm256_min_epi32(v_255, vi));
    }
}

FUJI_AVX2_TARGET
static void isp_process_row_avx2(
    const int32_t* sp, const int32_t* sc, const int32_t* sn, int32_t sy_odd,
    const int32_t* src_x_map, int32_t off_x, int32_t end_x, int32_t same_dims,
    int32_t gain_r, int32_t gain_g, int32_t gain_b, int32_t unity_gain,
    int32_t has_ccm, const int32_t* ccm,
    const int32_t* lut_r, const int32_t* lut_g, const int32_t* lut_b,
    const float* lut3d,
    int32_t has_yuv_mat, const int32_t* yuv_mat, int32_t yuv_shift, int32_t yuv_half,
    uint8_t* row_r, uint8_t* row_g, uint8_t* row_b, uint8_t* row_y
) {
    const int32_t fast_gain_ok = unity_gain ||
        (gain_r >= 0 && gain_r <= 524287 && gain_g >= 0 && gain_g <= 524287 && gain_b >= 0 && gain_b <= 524287);
    if (!fast_gain_ok) {
        isp_process_row_scalar(sp, sc, sn, sy_odd, src_x_map, off_x, end_x, gain_r, gain_g, gain_b, unity_gain, has_ccm, ccm, lut_r, lut_g, lut_b, lut3d, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, row_r, row_g, row_b, row_y);
        return;
    }

    const __m256i v_zero  = _mm256_setzero_si256();
    const __m256i v_one   = _mm256_set1_epi32(1);
    const __m256i v_two   = _mm256_set1_epi32(2);
    const __m256i v_4095  = _mm256_set1_epi32(4095);
    const __m256i v_255   = _mm256_set1_epi32(255);
    const __m256i v_512   = _mm256_set1_epi32(512);
    const __m256i v_gr    = _mm256_set1_epi32(gain_r);
    const __m256i v_gg    = _mm256_set1_epi32(gain_g);
    const __m256i v_gb    = _mm256_set1_epi32(gain_b);
    const __m256i v_ym0   = _mm256_set1_epi32(has_yuv_mat ? yuv_mat[0] : 77);
    const __m256i v_ym1   = _mm256_set1_epi32(has_yuv_mat ? yuv_mat[1] : 150);
    const __m256i v_ym2   = _mm256_set1_epi32(has_yuv_mat ? yuv_mat[2] : 29);
    const __m256i v_yhalf = _mm256_set1_epi32(has_yuv_mat ? yuv_half : 128);
    const int32_t y_sh    = has_yuv_mat ? yuv_shift : 8;
    const __m256i pack_shuf = _mm256_setr_epi8(
        0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
    );
    const __m256i odd_even0 = _mm256_setr_epi32(0, -1, 0, -1, 0, -1, 0, -1);
    const __m256i odd_even1 = _mm256_setr_epi32(-1, 0, -1, 0, -1, 0, -1, 0);

    int32_t x = off_x;
    for (; x + 8 <= end_x; x += 8) {
        __m256i c, l, r, u, d, ul, ur, dl, dr, odd_mask;
        if (same_dims) {
            c  = _mm256_loadu_si256((const __m256i*)(sc + x));
            l  = _mm256_loadu_si256((const __m256i*)(sc + x - 1));
            r  = _mm256_loadu_si256((const __m256i*)(sc + x + 1));
            u  = _mm256_loadu_si256((const __m256i*)(sp + x));
            d  = _mm256_loadu_si256((const __m256i*)(sn + x));
            ul = _mm256_loadu_si256((const __m256i*)(sp + x - 1));
            ur = _mm256_loadu_si256((const __m256i*)(sp + x + 1));
            dl = _mm256_loadu_si256((const __m256i*)(sn + x - 1));
            dr = _mm256_loadu_si256((const __m256i*)(sn + x + 1));
            odd_mask = ((x & 1) == 0) ? odd_even0 : odd_even1;
        } else {
            __m256i sx = _mm256_loadu_si256((const __m256i*)(src_x_map + x));
            odd_mask = _mm256_cmpeq_epi32(_mm256_and_si256(sx, v_one), v_one);
            c  = _mm256_i32gather_epi32(sc,     sx, 4);
            l  = _mm256_i32gather_epi32(sc - 1, sx, 4);
            r  = _mm256_i32gather_epi32(sc + 1, sx, 4);
            u  = _mm256_i32gather_epi32(sp,     sx, 4);
            d  = _mm256_i32gather_epi32(sn,     sx, 4);
            ul = _mm256_i32gather_epi32(sp - 1, sx, 4);
            ur = _mm256_i32gather_epi32(sp + 1, sx, 4);
            dl = _mm256_i32gather_epi32(sn - 1, sx, 4);
            dr = _mm256_i32gather_epi32(sn + 1, sx, 4);
        }

        __m256i h_avg = _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(l, r), v_one), 1);
        __m256i v_avg = _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(u, d), v_one), 1);
        __m256i x_avg = _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_add_epi32(l, r), _mm256_add_epi32(u, d)), v_two), 2);
        __m256i q_avg = _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_add_epi32(ul, ur), _mm256_add_epi32(dl, dr)), v_two), 2);

        __m256i r_lin, g_lin, b_lin;
        if (!sy_odd) {
            r_lin = _mm256_blendv_epi8(c,     h_avg, odd_mask);
            g_lin = _mm256_blendv_epi8(x_avg, c,     odd_mask);
            b_lin = _mm256_blendv_epi8(q_avg, v_avg, odd_mask);
        } else {
            r_lin = _mm256_blendv_epi8(v_avg, q_avg, odd_mask);
            g_lin = _mm256_blendv_epi8(c,     x_avg, odd_mask);
            b_lin = _mm256_blendv_epi8(h_avg, c,     odd_mask);
        }

        if (!unity_gain) {
            r_lin = _mm256_min_epi32(v_4095, _mm256_srli_epi32(_mm256_mullo_epi32(r_lin, v_gr), 10));
            g_lin = _mm256_min_epi32(v_4095, _mm256_srli_epi32(_mm256_mullo_epi32(g_lin, v_gg), 10));
            b_lin = _mm256_min_epi32(v_4095, _mm256_srli_epi32(_mm256_mullo_epi32(b_lin, v_gb), 10));
        }

        __m256i ri, gi, bi;
        if (has_ccm) {
            ri = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_mullo_epi32(_mm256_set1_epi32(ccm[0]), r_lin), _mm256_mullo_epi32(_mm256_set1_epi32(ccm[1]), g_lin)), _mm256_add_epi32(_mm256_mullo_epi32(_mm256_set1_epi32(ccm[2]), b_lin), v_512)), 10);
            gi = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_mullo_epi32(_mm256_set1_epi32(ccm[3]), r_lin), _mm256_mullo_epi32(_mm256_set1_epi32(ccm[4]), g_lin)), _mm256_add_epi32(_mm256_mullo_epi32(_mm256_set1_epi32(ccm[5]), b_lin), v_512)), 10);
            bi = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_mullo_epi32(_mm256_set1_epi32(ccm[6]), r_lin), _mm256_mullo_epi32(_mm256_set1_epi32(ccm[7]), g_lin)), _mm256_add_epi32(_mm256_mullo_epi32(_mm256_set1_epi32(ccm[8]), b_lin), v_512)), 10);
            ri = _mm256_max_epi32(v_zero, _mm256_min_epi32(v_4095, ri));
            gi = _mm256_max_epi32(v_zero, _mm256_min_epi32(v_4095, gi));
            bi = _mm256_max_epi32(v_zero, _mm256_min_epi32(v_4095, bi));
        } else {
            ri = r_lin; gi = g_lin; bi = b_lin;
        }

        __m256i r8 = _mm256_i32gather_epi32(lut_r, ri, 4);
        __m256i g8 = _mm256_i32gather_epi32(lut_g, gi, 4);
        __m256i b8 = _mm256_i32gather_epi32(lut_b, bi, 4);

        if (lut3d != NULL) {
            apply_lut3d_8_avx2(lut3d, &r8, &g8, &b8);
        }

        __m256i y8 = _mm256_add_epi32(
            _mm256_add_epi32(_mm256_mullo_epi32(v_ym0, r8), _mm256_mullo_epi32(v_ym1, g8)),
            _mm256_add_epi32(_mm256_mullo_epi32(v_ym2, b8), v_yhalf)
        );
        y8 = _mm256_srai_epi32(y8, y_sh);
        y8 = _mm256_max_epi32(v_zero, _mm256_min_epi32(v_255, y8));

        __m256i rp = _mm256_shuffle_epi8(r8, pack_shuf);
        __m256i gp = _mm256_shuffle_epi8(g8, pack_shuf);
        __m256i bp = _mm256_shuffle_epi8(b8, pack_shuf);
        __m256i yp = _mm256_shuffle_epi8(y8, pack_shuf);
        store_u32_le(row_r + x,     (uint32_t)_mm256_extract_epi32(rp, 0));
        store_u32_le(row_r + x + 4, (uint32_t)_mm256_extract_epi32(rp, 4));
        store_u32_le(row_g + x,     (uint32_t)_mm256_extract_epi32(gp, 0));
        store_u32_le(row_g + x + 4, (uint32_t)_mm256_extract_epi32(gp, 4));
        store_u32_le(row_b + x,     (uint32_t)_mm256_extract_epi32(bp, 0));
        store_u32_le(row_b + x + 4, (uint32_t)_mm256_extract_epi32(bp, 4));
        store_u32_le(row_y + x,     (uint32_t)_mm256_extract_epi32(yp, 0));
        store_u32_le(row_y + x + 4, (uint32_t)_mm256_extract_epi32(yp, 4));
    }
    if (x < end_x) {
        isp_process_row_scalar(sp, sc, sn, sy_odd, src_x_map, x, end_x, gain_r, gain_g, gain_b, unity_gain, has_ccm, ccm, lut_r, lut_g, lut_b, lut3d, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, row_r, row_g, row_b, row_y);
    }
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static inline void apply_lut3d_16_avx512(
    const float* lut3d,
    __m512i* r8_io, __m512i* g8_io, __m512i* b8_io
) {
    const __m512 v_scale  = _mm512_set1_ps(15.0f / 255.0f);
    const __m512 v_zero_f = _mm512_setzero_ps();
    const __m512 v_one_f  = _mm512_set1_ps(1.0f);
    const __m512 v_255_f  = _mm512_set1_ps(255.0f);
    const __m512 v_half_f = _mm512_set1_ps(0.5f);
    const __m512i v_14    = _mm512_set1_epi32(14);
    const __m512i v_zero  = _mm512_setzero_si512();
    const __m512i v_255   = _mm512_set1_epi32(255);

    __m512 fr = _mm512_mul_ps(_mm512_cvtepi32_ps(*r8_io), v_scale);
    __m512 fg = _mm512_mul_ps(_mm512_cvtepi32_ps(*g8_io), v_scale);
    __m512 fb = _mm512_mul_ps(_mm512_cvtepi32_ps(*b8_io), v_scale);

    __m512i r0 = _mm512_min_epi32(_mm512_cvttps_epi32(fr), v_14);
    __m512i g0 = _mm512_min_epi32(_mm512_cvttps_epi32(fg), v_14);
    __m512i b0 = _mm512_min_epi32(_mm512_cvttps_epi32(fb), v_14);

    __m512 dr = _mm512_sub_ps(fr, _mm512_cvtepi32_ps(r0));
    __m512 dg = _mm512_sub_ps(fg, _mm512_cvtepi32_ps(g0));
    __m512 db = _mm512_sub_ps(fb, _mm512_cvtepi32_ps(b0));

    __m512i lin = _mm512_add_epi32(_mm512_slli_epi32(b0, 8), _mm512_add_epi32(_mm512_slli_epi32(g0, 4), r0));
    __m512i i000 = _mm512_add_epi32(lin, _mm512_slli_epi32(lin, 1));
    __m512i i100 = _mm512_add_epi32(i000, _mm512_set1_epi32(3));
    __m512i i010 = _mm512_add_epi32(i000, _mm512_set1_epi32(48));
    __m512i i110 = _mm512_add_epi32(i010, _mm512_set1_epi32(3));
    __m512i i001 = _mm512_add_epi32(i000, _mm512_set1_epi32(768));
    __m512i i101 = _mm512_add_epi32(i001, _mm512_set1_epi32(3));
    __m512i i011 = _mm512_add_epi32(i001, _mm512_set1_epi32(48));
    __m512i i111 = _mm512_add_epi32(i011, _mm512_set1_epi32(3));

    __m512i* outs[3] = { r8_io, g8_io, b8_io };
    for (int c = 0; c < 3; ++c) {
        const float* base = lut3d + c;
        __m512 c000 = _mm512_i32gather_ps(i000, base, 4);
        __m512 c100 = _mm512_i32gather_ps(i100, base, 4);
        __m512 c010 = _mm512_i32gather_ps(i010, base, 4);
        __m512 c110 = _mm512_i32gather_ps(i110, base, 4);
        __m512 c001 = _mm512_i32gather_ps(i001, base, 4);
        __m512 c101 = _mm512_i32gather_ps(i101, base, 4);
        __m512 c011 = _mm512_i32gather_ps(i011, base, 4);
        __m512 c111 = _mm512_i32gather_ps(i111, base, 4);

        __m512 c00 = _mm512_fmadd_ps(_mm512_sub_ps(c100, c000), dr, c000);
        __m512 c10 = _mm512_fmadd_ps(_mm512_sub_ps(c110, c010), dr, c010);
        __m512 c01 = _mm512_fmadd_ps(_mm512_sub_ps(c101, c001), dr, c001);
        __m512 c11 = _mm512_fmadd_ps(_mm512_sub_ps(c111, c011), dr, c011);
        __m512 c0  = _mm512_fmadd_ps(_mm512_sub_ps(c10, c00), dg, c00);
        __m512 c1  = _mm512_fmadd_ps(_mm512_sub_ps(c11, c01), dg, c01);
        __m512 val = _mm512_fmadd_ps(_mm512_sub_ps(c1, c0), db, c0);
        val = _mm512_min_ps(v_one_f, _mm512_max_ps(v_zero_f, val));
        __m512i vi = _mm512_cvttps_epi32(_mm512_fmadd_ps(val, v_255_f, v_half_f));
        *outs[c] = _mm512_max_epi32(v_zero, _mm512_min_epi32(v_255, vi));
    }
}

FUJI_AVX512_TARGET
static void isp_process_row_avx512(
    const int32_t* sp, const int32_t* sc, const int32_t* sn, int32_t sy_odd,
    const int32_t* src_x_map, int32_t off_x, int32_t end_x, int32_t same_dims,
    int32_t gain_r, int32_t gain_g, int32_t gain_b, int32_t unity_gain,
    int32_t has_ccm, const int32_t* ccm,
    const int32_t* lut_r, const int32_t* lut_g, const int32_t* lut_b,
    const float* lut3d,
    int32_t has_yuv_mat, const int32_t* yuv_mat, int32_t yuv_shift, int32_t yuv_half,
    uint8_t* row_r, uint8_t* row_g, uint8_t* row_b, uint8_t* row_y
) {
    const int32_t fast_gain_ok = unity_gain ||
        (gain_r >= 0 && gain_r <= 524287 && gain_g >= 0 && gain_g <= 524287 && gain_b >= 0 && gain_b <= 524287);
    if (!fast_gain_ok) {
        isp_process_row_scalar(sp, sc, sn, sy_odd, src_x_map, off_x, end_x, gain_r, gain_g, gain_b, unity_gain, has_ccm, ccm, lut_r, lut_g, lut_b, lut3d, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, row_r, row_g, row_b, row_y);
        return;
    }

    const __m512i v_zero  = _mm512_setzero_si512();
    const __m512i v_one   = _mm512_set1_epi32(1);
    const __m512i v_two   = _mm512_set1_epi32(2);
    const __m512i v_4095  = _mm512_set1_epi32(4095);
    const __m512i v_255   = _mm512_set1_epi32(255);
    const __m512i v_512   = _mm512_set1_epi32(512);
    const __m512i v_gr    = _mm512_set1_epi32(gain_r);
    const __m512i v_gg    = _mm512_set1_epi32(gain_g);
    const __m512i v_gb    = _mm512_set1_epi32(gain_b);
    const __m512i v_ym0   = _mm512_set1_epi32(has_yuv_mat ? yuv_mat[0] : 77);
    const __m512i v_ym1   = _mm512_set1_epi32(has_yuv_mat ? yuv_mat[1] : 150);
    const __m512i v_ym2   = _mm512_set1_epi32(has_yuv_mat ? yuv_mat[2] : 29);
    const __m512i v_yhalf = _mm512_set1_epi32(has_yuv_mat ? yuv_half : 128);
    const unsigned int y_sh = (unsigned int)(has_yuv_mat ? yuv_shift : 8);

    int32_t x = off_x;
    for (; x + 16 <= end_x; x += 16) {
        __m512i c, l, r, u, d, ul, ur, dl, dr;
        __mmask16 odd_k;
        if (same_dims) {
            c  = _mm512_loadu_si512((const void*)(sc + x));
            l  = _mm512_loadu_si512((const void*)(sc + x - 1));
            r  = _mm512_loadu_si512((const void*)(sc + x + 1));
            u  = _mm512_loadu_si512((const void*)(sp + x));
            d  = _mm512_loadu_si512((const void*)(sn + x));
            ul = _mm512_loadu_si512((const void*)(sp + x - 1));
            ur = _mm512_loadu_si512((const void*)(sp + x + 1));
            dl = _mm512_loadu_si512((const void*)(sn + x - 1));
            dr = _mm512_loadu_si512((const void*)(sn + x + 1));
            odd_k = ((x & 1) == 0) ? 0xAAAAu : 0x5555u;
        } else {
            __m512i sx = _mm512_loadu_si512((const void*)(src_x_map + x));
            odd_k = _mm512_test_epi32_mask(sx, v_one);
            c  = _mm512_i32gather_epi32(sx, (const void*)sc, 4);
            l  = _mm512_i32gather_epi32(sx, (const void*)(sc - 1), 4);
            r  = _mm512_i32gather_epi32(sx, (const void*)(sc + 1), 4);
            u  = _mm512_i32gather_epi32(sx, (const void*)sp, 4);
            d  = _mm512_i32gather_epi32(sx, (const void*)sn, 4);
            ul = _mm512_i32gather_epi32(sx, (const void*)(sp - 1), 4);
            ur = _mm512_i32gather_epi32(sx, (const void*)(sp + 1), 4);
            dl = _mm512_i32gather_epi32(sx, (const void*)(sn - 1), 4);
            dr = _mm512_i32gather_epi32(sx, (const void*)(sn + 1), 4);
        }

        __m512i h_avg = _mm512_srli_epi32(_mm512_add_epi32(_mm512_add_epi32(l, r), v_one), 1);
        __m512i v_avg = _mm512_srli_epi32(_mm512_add_epi32(_mm512_add_epi32(u, d), v_one), 1);
        __m512i x_avg = _mm512_srli_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_add_epi32(l, r), _mm512_add_epi32(u, d)), v_two), 2);
        __m512i q_avg = _mm512_srli_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_add_epi32(ul, ur), _mm512_add_epi32(dl, dr)), v_two), 2);

        __m512i r_lin, g_lin, b_lin;
        if (!sy_odd) {
            r_lin = _mm512_mask_blend_epi32(odd_k, c,     h_avg);
            g_lin = _mm512_mask_blend_epi32(odd_k, x_avg, c);
            b_lin = _mm512_mask_blend_epi32(odd_k, q_avg, v_avg);
        } else {
            r_lin = _mm512_mask_blend_epi32(odd_k, v_avg, q_avg);
            g_lin = _mm512_mask_blend_epi32(odd_k, c,     x_avg);
            b_lin = _mm512_mask_blend_epi32(odd_k, h_avg, c);
        }

        if (!unity_gain) {
            r_lin = _mm512_min_epi32(v_4095, _mm512_srli_epi32(_mm512_mullo_epi32(r_lin, v_gr), 10));
            g_lin = _mm512_min_epi32(v_4095, _mm512_srli_epi32(_mm512_mullo_epi32(g_lin, v_gg), 10));
            b_lin = _mm512_min_epi32(v_4095, _mm512_srli_epi32(_mm512_mullo_epi32(b_lin, v_gb), 10));
        }

        __m512i ri, gi, bi;
        if (has_ccm) {
            ri = _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_mullo_epi32(_mm512_set1_epi32(ccm[0]), r_lin), _mm512_mullo_epi32(_mm512_set1_epi32(ccm[1]), g_lin)), _mm512_add_epi32(_mm512_mullo_epi32(_mm512_set1_epi32(ccm[2]), b_lin), v_512)), 10);
            gi = _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_mullo_epi32(_mm512_set1_epi32(ccm[3]), r_lin), _mm512_mullo_epi32(_mm512_set1_epi32(ccm[4]), g_lin)), _mm512_add_epi32(_mm512_mullo_epi32(_mm512_set1_epi32(ccm[5]), b_lin), v_512)), 10);
            bi = _mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_mullo_epi32(_mm512_set1_epi32(ccm[6]), r_lin), _mm512_mullo_epi32(_mm512_set1_epi32(ccm[7]), g_lin)), _mm512_add_epi32(_mm512_mullo_epi32(_mm512_set1_epi32(ccm[8]), b_lin), v_512)), 10);
            ri = _mm512_max_epi32(v_zero, _mm512_min_epi32(v_4095, ri));
            gi = _mm512_max_epi32(v_zero, _mm512_min_epi32(v_4095, gi));
            bi = _mm512_max_epi32(v_zero, _mm512_min_epi32(v_4095, bi));
        } else {
            ri = r_lin; gi = g_lin; bi = b_lin;
        }

        __m512i r8 = _mm512_i32gather_epi32(ri, (const void*)lut_r, 4);
        __m512i g8 = _mm512_i32gather_epi32(gi, (const void*)lut_g, 4);
        __m512i b8 = _mm512_i32gather_epi32(bi, (const void*)lut_b, 4);

        if (lut3d != NULL) {
            apply_lut3d_16_avx512(lut3d, &r8, &g8, &b8);
        }

        __m512i y8 = _mm512_add_epi32(
            _mm512_add_epi32(_mm512_mullo_epi32(v_ym0, r8), _mm512_mullo_epi32(v_ym1, g8)),
            _mm512_add_epi32(_mm512_mullo_epi32(v_ym2, b8), v_yhalf)
        );
        y8 = _mm512_srai_epi32(y8, y_sh);
        y8 = _mm512_max_epi32(v_zero, _mm512_min_epi32(v_255, y8));

        _mm_storeu_si128((__m128i*)(row_r + x), _mm512_cvtepi32_epi8(r8));
        _mm_storeu_si128((__m128i*)(row_g + x), _mm512_cvtepi32_epi8(g8));
        _mm_storeu_si128((__m128i*)(row_b + x), _mm512_cvtepi32_epi8(b8));
        _mm_storeu_si128((__m128i*)(row_y + x), _mm512_cvtepi32_epi8(y8));
    }
    if (x < end_x) {
        isp_process_row_scalar(sp, sc, sn, sy_odd, src_x_map, x, end_x, gain_r, gain_g, gain_b, unity_gain, has_ccm, ccm, lut_r, lut_g, lut_b, lut3d, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, row_r, row_g, row_b, row_y);
    }
}
#endif
#endif

static inline void pack_uv_pair_scalar(
    int32_t avg_r, int32_t avg_g, int32_t avg_b,
    int32_t mono_mode, int32_t has_yuv_mat, const int32_t* yuv_mat, int32_t yuv_shift, int32_t yuv_half,
    uint8_t* u_out, uint8_t* v_out
) {
    if (mono_mode) {
        *u_out = 128u;
        *v_out = 128u;
    } else if (has_yuv_mat) {
        *u_out = clamp_u8_i32(((yuv_mat[3] * avg_r + yuv_mat[4] * avg_g + yuv_mat[5] * avg_b + yuv_half) >> yuv_shift) + 128);
        *v_out = clamp_u8_i32(((yuv_mat[6] * avg_r + yuv_mat[7] * avg_g + yuv_mat[8] * avg_b + yuv_half) >> yuv_shift) + 128);
    } else {
        *u_out = clamp_u8_i32(((-43 * avg_r - 85 * avg_g + 128 * avg_b + 128) >> 8) + 128);
        *v_out = clamp_u8_i32(((128 * avg_r - 107 * avg_g - 21 * avg_b + 128) >> 8) + 128);
    }
}

static void pack_interior_yuv_scalar(
    const uint8_t* row_r, const uint8_t* row_g, const uint8_t* row_b, const uint8_t* row_y,
    int32_t even_start, int32_t even_end,
    int32_t mono_mode, int32_t has_yuv_mat, const int32_t* yuv_mat, int32_t yuv_shift, int32_t yuv_half,
    int32_t is_semi_planar, int32_t is_yyuv422, uint8_t* dst_row, uint8_t* uv_row
) {
    for (int32_t x = even_start; x < even_end; x += 2) {
        int32_t ar = ((int32_t)row_r[x] + (int32_t)row_r[x + 1]) >> 1;
        int32_t ag = ((int32_t)row_g[x] + (int32_t)row_g[x + 1]) >> 1;
        int32_t ab = ((int32_t)row_b[x] + (int32_t)row_b[x + 1]) >> 1;
        uint8_t u8, v8;
        pack_uv_pair_scalar(ar, ag, ab, mono_mode, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, &u8, &v8);
        if (is_semi_planar) {
            uv_row[x]     = u8;
            uv_row[x + 1] = v8;
        } else if (is_yyuv422) {
            uint8_t* p = dst_row + (x << 1);
            p[0] = row_y[x];
            p[1] = row_y[x + 1];
            p[2] = u8;
            p[3] = v8;
        } else {
            uint8_t* p = dst_row + (x << 1);
            p[0] = u8;
            p[1] = row_y[x];
            p[2] = v8;
            p[3] = row_y[x + 1];
        }
    }
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void pack_interior_yuv_avx2(
    const uint8_t* row_r, const uint8_t* row_g, const uint8_t* row_b, const uint8_t* row_y,
    int32_t even_start, int32_t even_end,
    int32_t mono_mode, int32_t has_yuv_mat, const int32_t* yuv_mat, int32_t yuv_shift, int32_t yuv_half,
    int32_t is_semi_planar, int32_t is_yyuv422, uint8_t* dst_row, uint8_t* uv_row
) {
    const __m128i ones_8   = _mm_set1_epi8(1);
    const __m256i v_zero   = _mm256_setzero_si256();
    const __m256i v_255    = _mm256_set1_epi32(255);
    const __m256i v_128    = _mm256_set1_epi32(128);
    const __m256i v_u0     = _mm256_set1_epi32(has_yuv_mat ? yuv_mat[3] : -43);
    const __m256i v_u1     = _mm256_set1_epi32(has_yuv_mat ? yuv_mat[4] : -85);
    const __m256i v_u2     = _mm256_set1_epi32(has_yuv_mat ? yuv_mat[5] : 128);
    const __m256i v_v0     = _mm256_set1_epi32(has_yuv_mat ? yuv_mat[6] : 128);
    const __m256i v_v1     = _mm256_set1_epi32(has_yuv_mat ? yuv_mat[7] : -107);
    const __m256i v_v2     = _mm256_set1_epi32(has_yuv_mat ? yuv_mat[8] : -21);
    const __m256i v_half   = _mm256_set1_epi32(has_yuv_mat ? yuv_half : 128);
    const int32_t sh       = has_yuv_mat ? yuv_shift : 8;
    const __m128i uv_mono  = _mm_set1_epi8((char)0x80);
    const __m256i pack_shuf = _mm256_setr_epi8(
        0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1
    );

    int32_t x = even_start;
    for (; x + 16 <= even_end; x += 16) {
        __m128i uv16;
        if (mono_mode) {
            uv16 = uv_mono;
        } else {
            /* Exact truncating pair average (a + b) >> 1 matching Kotlin ushr 1 */
            __m128i r16 = _mm_srli_epi16(_mm_maddubs_epi16(_mm_loadu_si128((const __m128i*)(row_r + x)), ones_8), 1);
            __m128i g16 = _mm_srli_epi16(_mm_maddubs_epi16(_mm_loadu_si128((const __m128i*)(row_g + x)), ones_8), 1);
            __m128i b16 = _mm_srli_epi16(_mm_maddubs_epi16(_mm_loadu_si128((const __m128i*)(row_b + x)), ones_8), 1);
            __m256i ar = _mm256_cvtepu16_epi32(r16);
            __m256i ag = _mm256_cvtepu16_epi32(g16);
            __m256i ab = _mm256_cvtepu16_epi32(b16);

            __m256i u32 = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_mullo_epi32(v_u0, ar), _mm256_mullo_epi32(v_u1, ag)), _mm256_add_epi32(_mm256_mullo_epi32(v_u2, ab), v_half)), sh), v_128);
            __m256i v32 = _mm256_add_epi32(_mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_mullo_epi32(v_v0, ar), _mm256_mullo_epi32(v_v1, ag)), _mm256_add_epi32(_mm256_mullo_epi32(v_v2, ab), v_half)), sh), v_128);
            u32 = _mm256_max_epi32(v_zero, _mm256_min_epi32(v_255, u32));
            v32 = _mm256_max_epi32(v_zero, _mm256_min_epi32(v_255, v32));

            __m256i up = _mm256_shuffle_epi8(u32, pack_shuf);
            __m256i vp = _mm256_shuffle_epi8(v32, pack_shuf);
            uint64_t u64 = ((uint64_t)(uint32_t)_mm256_extract_epi32(up, 0)) | (((uint64_t)(uint32_t)_mm256_extract_epi32(up, 4)) << 32);
            uint64_t v64 = ((uint64_t)(uint32_t)_mm256_extract_epi32(vp, 0)) | (((uint64_t)(uint32_t)_mm256_extract_epi32(vp, 4)) << 32);
            uv16 = _mm_unpacklo_epi8(_mm_cvtsi64_si128((long long)u64), _mm_cvtsi64_si128((long long)v64));
        }

        if (is_semi_planar) {
            _mm_storeu_si128((__m128i*)(uv_row + x), uv16);
        } else {
            __m128i y16 = _mm_loadu_si128((const __m128i*)(row_y + x));
            if (is_yyuv422) {
                _mm_storeu_si128((__m128i*)(dst_row + (x << 1)),      _mm_unpacklo_epi16(y16, uv16));
                _mm_storeu_si128((__m128i*)(dst_row + (x << 1) + 16), _mm_unpackhi_epi16(y16, uv16));
            } else {
                _mm_storeu_si128((__m128i*)(dst_row + (x << 1)),      _mm_unpacklo_epi8(uv16, y16));
                _mm_storeu_si128((__m128i*)(dst_row + (x << 1) + 16), _mm_unpackhi_epi8(uv16, y16));
            }
        }
    }
    if (x < even_end) {
        pack_interior_yuv_scalar(row_r, row_g, row_b, row_y, x, even_end, mono_mode, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, is_semi_planar, is_yyuv422, dst_row, uv_row);
    }
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void pack_interior_yuv_avx512(
    const uint8_t* row_r, const uint8_t* row_g, const uint8_t* row_b, const uint8_t* row_y,
    int32_t even_start, int32_t even_end,
    int32_t mono_mode, int32_t has_yuv_mat, const int32_t* yuv_mat, int32_t yuv_shift, int32_t yuv_half,
    int32_t is_semi_planar, int32_t is_yyuv422, uint8_t* dst_row, uint8_t* uv_row
) {
    const __m256i ones_8   = _mm256_set1_epi8(1);
    const __m512i v_zero   = _mm512_setzero_si512();
    const __m512i v_255    = _mm512_set1_epi32(255);
    const __m512i v_128    = _mm512_set1_epi32(128);
    const __m512i v_u0     = _mm512_set1_epi32(has_yuv_mat ? yuv_mat[3] : -43);
    const __m512i v_u1     = _mm512_set1_epi32(has_yuv_mat ? yuv_mat[4] : -85);
    const __m512i v_u2     = _mm512_set1_epi32(has_yuv_mat ? yuv_mat[5] : 128);
    const __m512i v_v0     = _mm512_set1_epi32(has_yuv_mat ? yuv_mat[6] : 128);
    const __m512i v_v1     = _mm512_set1_epi32(has_yuv_mat ? yuv_mat[7] : -107);
    const __m512i v_v2     = _mm512_set1_epi32(has_yuv_mat ? yuv_mat[8] : -21);
    const __m512i v_half   = _mm512_set1_epi32(has_yuv_mat ? yuv_half : 128);
    const unsigned int sh  = (unsigned int)(has_yuv_mat ? yuv_shift : 8);
    const __m128i uv_mono  = _mm_set1_epi8((char)0x80);

    int32_t x = even_start;
    for (; x + 32 <= even_end; x += 32) {
        __m128i uv_lo, uv_hi;
        if (mono_mode) {
            uv_lo = uv_mono;
            uv_hi = uv_mono;
        } else {
            __m256i r16 = _mm256_srli_epi16(_mm256_maddubs_epi16(_mm256_loadu_si256((const __m256i*)(row_r + x)), ones_8), 1);
            __m256i g16 = _mm256_srli_epi16(_mm256_maddubs_epi16(_mm256_loadu_si256((const __m256i*)(row_g + x)), ones_8), 1);
            __m256i b16 = _mm256_srli_epi16(_mm256_maddubs_epi16(_mm256_loadu_si256((const __m256i*)(row_b + x)), ones_8), 1);
            __m512i ar = _mm512_cvtepu16_epi32(r16);
            __m512i ag = _mm512_cvtepu16_epi32(g16);
            __m512i ab = _mm512_cvtepu16_epi32(b16);

            __m512i u32 = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_mullo_epi32(v_u0, ar), _mm512_mullo_epi32(v_u1, ag)), _mm512_add_epi32(_mm512_mullo_epi32(v_u2, ab), v_half)), sh), v_128);
            __m512i v32 = _mm512_add_epi32(_mm512_srai_epi32(_mm512_add_epi32(_mm512_add_epi32(_mm512_mullo_epi32(v_v0, ar), _mm512_mullo_epi32(v_v1, ag)), _mm512_add_epi32(_mm512_mullo_epi32(v_v2, ab), v_half)), sh), v_128);
            u32 = _mm512_max_epi32(v_zero, _mm512_min_epi32(v_255, u32));
            v32 = _mm512_max_epi32(v_zero, _mm512_min_epi32(v_255, v32));

            __m128i u16 = _mm512_cvtepi32_epi8(u32);
            __m128i v16 = _mm512_cvtepi32_epi8(v32);
            uv_lo = _mm_unpacklo_epi8(u16, v16);
            uv_hi = _mm_unpackhi_epi8(u16, v16);
        }

        if (is_semi_planar) {
            _mm_storeu_si128((__m128i*)(uv_row + x),      uv_lo);
            _mm_storeu_si128((__m128i*)(uv_row + x + 16), uv_hi);
        } else {
            __m128i y_lo = _mm_loadu_si128((const __m128i*)(row_y + x));
            __m128i y_hi = _mm_loadu_si128((const __m128i*)(row_y + x + 16));
            uint8_t* p = dst_row + (x << 1);
            if (is_yyuv422) {
                _mm_storeu_si128((__m128i*)(p),      _mm_unpacklo_epi16(y_lo, uv_lo));
                _mm_storeu_si128((__m128i*)(p + 16), _mm_unpackhi_epi16(y_lo, uv_lo));
                _mm_storeu_si128((__m128i*)(p + 32), _mm_unpacklo_epi16(y_hi, uv_hi));
                _mm_storeu_si128((__m128i*)(p + 48), _mm_unpackhi_epi16(y_hi, uv_hi));
            } else {
                _mm_storeu_si128((__m128i*)(p),      _mm_unpacklo_epi8(uv_lo, y_lo));
                _mm_storeu_si128((__m128i*)(p + 16), _mm_unpackhi_epi8(uv_lo, y_lo));
                _mm_storeu_si128((__m128i*)(p + 32), _mm_unpacklo_epi8(uv_hi, y_hi));
                _mm_storeu_si128((__m128i*)(p + 48), _mm_unpackhi_epi8(uv_hi, y_hi));
            }
        }
    }
    if (x < even_end) {
        pack_interior_yuv_avx2(row_r, row_g, row_b, row_y, x, even_end, mono_mode, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, is_semi_planar, is_yyuv422, dst_row, uv_row);
    }
}
#endif
#endif

/* 5-tap HPF Focus Peaking Row Stamp (supports UYVY422, YYUV422, NV16/NV12) */
static inline void stamp_peaking_pixel(
    int32_t px, uint8_t hi_y, uint8_t hi_cb, uint8_t hi_cr,
    int32_t is_semi_planar, int32_t is_yyuv422,
    uint8_t* y_or_uyvy_row, uint8_t* uv_row
) {
    int32_t pair_x = px & ~1;
    if (is_semi_planar) {
        y_or_uyvy_row[px] = hi_y;
        if (uv_row != NULL) {
            uv_row[pair_x]     = hi_cb;
            uv_row[pair_x + 1] = hi_cr;
        }
    } else if (is_yyuv422) {
        uint8_t* p = y_or_uyvy_row + (pair_x << 1);
        p[(px & 1) ? 1 : 0] = hi_y;
        p[2] = hi_cb;
        p[3] = hi_cr;
    } else {
        uint8_t* p = y_or_uyvy_row + (pair_x << 1);
        p[0] = hi_cb;
        p[2] = hi_cr;
        p[(px & 1) ? 3 : 1] = hi_y;
    }
}

static int32_t isp_peaking_row_scalar(
    const uint8_t* yp2, const uint8_t* yp1, const uint8_t* yc, const uint8_t* yn1, const uint8_t* yn2,
    int32_t width, int32_t thr, uint8_t hi_y, uint8_t hi_cb, uint8_t hi_cr,
    int32_t is_semi_planar, int32_t is_yyuv422, uint8_t* y_or_uyvy_row, uint8_t* uv_row
) {
    int32_t stamped = 0;
    const int32_t x_end = width - 2;
    for (int32_t x = 2; x < x_end; ++x) {
        int32_t gx1 = abs((int)yc[x + 1] - (int)yc[x - 1]);
        int32_t gx2 = abs((int)yc[x + 2] - (int)yc[x - 2]);
        int32_t gy1 = abs((int)yn1[x] - (int)yp1[x]);
        int32_t gy2 = abs((int)yn2[x] - (int)yp2[x]);
        int32_t mag = (gx1 > gx2 ? gx1 : gx2) + (gy1 > gy2 ? gy1 : gy2);
        if (mag > thr) {
            stamp_peaking_pixel(x, hi_y, hi_cb, hi_cr, is_semi_planar, is_yyuv422, y_or_uyvy_row, uv_row);
            stamped++;
        }
    }
    return stamped;
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static int32_t isp_peaking_row_avx2(
    const uint8_t* yp2, const uint8_t* yp1, const uint8_t* yc, const uint8_t* yn1, const uint8_t* yn2,
    int32_t width, int32_t thr, uint8_t hi_y, uint8_t hi_cb, uint8_t hi_cr,
    int32_t is_semi_planar, int32_t is_yyuv422, uint8_t* y_or_uyvy_row, uint8_t* uv_row
) {
    int32_t stamped = 0;
    const __m256i v_thr = _mm256_set1_epi16((short)thr);
    const int32_t x_end = width - 2;
    int32_t x = 2;
    for (; x + 16 <= x_end; x += 16) {
        __m128i l1 = _mm_loadu_si128((const __m128i*)(yc + x - 1));
        __m128i r1 = _mm_loadu_si128((const __m128i*)(yc + x + 1));
        __m128i l2 = _mm_loadu_si128((const __m128i*)(yc + x - 2));
        __m128i r2 = _mm_loadu_si128((const __m128i*)(yc + x + 2));
        __m128i u1 = _mm_loadu_si128((const __m128i*)(yp1 + x));
        __m128i d1 = _mm_loadu_si128((const __m128i*)(yn1 + x));
        __m128i u2 = _mm_loadu_si128((const __m128i*)(yp2 + x));
        __m128i d2 = _mm_loadu_si128((const __m128i*)(yn2 + x));

        __m128i gx1 = _mm_or_si128(_mm_subs_epu8(r1, l1), _mm_subs_epu8(l1, r1));
        __m128i gx2 = _mm_or_si128(_mm_subs_epu8(r2, l2), _mm_subs_epu8(l2, r2));
        __m128i gy1 = _mm_or_si128(_mm_subs_epu8(d1, u1), _mm_subs_epu8(u1, d1));
        __m128i gy2 = _mm_or_si128(_mm_subs_epu8(d2, u2), _mm_subs_epu8(u2, d2));

        __m128i mx = _mm_max_epu8(gx1, gx2);
        __m128i my = _mm_max_epu8(gy1, gy2);
        __m256i sum16 = _mm256_add_epi16(_mm256_cvtepu8_epi16(mx), _mm256_cvtepu8_epi16(my));
        uint32_t mask = (uint32_t)_mm256_movemask_epi8(_mm256_cmpgt_epi16(sum16, v_thr));
        if (mask == 0u) continue;
        mask &= 0x55555555u;
        while (mask != 0u) {
            int bit = __builtin_ctz(mask) >> 1;
            mask &= (mask - 1u);
            stamp_peaking_pixel(x + bit, hi_y, hi_cb, hi_cr, is_semi_planar, is_yyuv422, y_or_uyvy_row, uv_row);
            stamped++;
        }
    }
    for (; x < x_end; ++x) {
        int32_t gx1 = abs((int)yc[x + 1] - (int)yc[x - 1]);
        int32_t gx2 = abs((int)yc[x + 2] - (int)yc[x - 2]);
        int32_t gy1 = abs((int)yn1[x] - (int)yp1[x]);
        int32_t gy2 = abs((int)yn2[x] - (int)yp2[x]);
        int32_t mag = (gx1 > gx2 ? gx1 : gx2) + (gy1 > gy2 ? gy1 : gy2);
        if (mag > thr) {
            stamp_peaking_pixel(x, hi_y, hi_cb, hi_cr, is_semi_planar, is_yyuv422, y_or_uyvy_row, uv_row);
            stamped++;
        }
    }
    return stamped;
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static int32_t isp_peaking_row_avx512(
    const uint8_t* yp2, const uint8_t* yp1, const uint8_t* yc, const uint8_t* yn1, const uint8_t* yn2,
    int32_t width, int32_t thr, uint8_t hi_y, uint8_t hi_cb, uint8_t hi_cr,
    int32_t is_semi_planar, int32_t is_yyuv422, uint8_t* y_or_uyvy_row, uint8_t* uv_row
) {
    int32_t stamped = 0;
    const __m512i v_thr = _mm512_set1_epi16((short)thr);
    const int32_t x_end = width - 2;
    int32_t x = 2;
    for (; x + 32 <= x_end; x += 32) {
        __m256i l1 = _mm256_loadu_si256((const __m256i*)(yc + x - 1));
        __m256i r1 = _mm256_loadu_si256((const __m256i*)(yc + x + 1));
        __m256i l2 = _mm256_loadu_si256((const __m256i*)(yc + x - 2));
        __m256i r2 = _mm256_loadu_si256((const __m256i*)(yc + x + 2));
        __m256i u1 = _mm256_loadu_si256((const __m256i*)(yp1 + x));
        __m256i d1 = _mm256_loadu_si256((const __m256i*)(yn1 + x));
        __m256i u2 = _mm256_loadu_si256((const __m256i*)(yp2 + x));
        __m256i d2 = _mm256_loadu_si256((const __m256i*)(yn2 + x));

        __m256i gx1 = _mm256_or_si256(_mm256_subs_epu8(r1, l1), _mm256_subs_epu8(l1, r1));
        __m256i gx2 = _mm256_or_si256(_mm256_subs_epu8(r2, l2), _mm256_subs_epu8(l2, r2));
        __m256i gy1 = _mm256_or_si256(_mm256_subs_epu8(d1, u1), _mm256_subs_epu8(u1, d1));
        __m256i gy2 = _mm256_or_si256(_mm256_subs_epu8(d2, u2), _mm256_subs_epu8(u2, d2));

        __m256i mx = _mm256_max_epu8(gx1, gx2);
        __m256i my = _mm256_max_epu8(gy1, gy2);
        __m512i sum16 = _mm512_add_epi16(_mm512_cvtepu8_epi16(mx), _mm512_cvtepu8_epi16(my));
        uint32_t mask = (uint32_t)_mm512_cmpgt_epi16_mask(sum16, v_thr);
        if (mask == 0u) continue;
        while (mask != 0u) {
            int bit = __builtin_ctz(mask);
            mask &= (mask - 1u);
            stamp_peaking_pixel(x + bit, hi_y, hi_cb, hi_cr, is_semi_planar, is_yyuv422, y_or_uyvy_row, uv_row);
            stamped++;
        }
    }
    for (; x < x_end; ++x) {
        int32_t gx1 = abs((int)yc[x + 1] - (int)yc[x - 1]);
        int32_t gx2 = abs((int)yc[x + 2] - (int)yc[x - 2]);
        int32_t gy1 = abs((int)yn1[x] - (int)yp1[x]);
        int32_t gy2 = abs((int)yn2[x] - (int)yp2[x]);
        int32_t mag = (gx1 > gx2 ? gx1 : gx2) + (gy1 > gy2 ? gy1 : gy2);
        if (mag > thr) {
            stamp_peaking_pixel(x, hi_y, hi_cb, hi_cr, is_semi_planar, is_yyuv422, y_or_uyvy_row, uv_row);
            stamped++;
        }
    }
    return stamped;
}
#endif

/* Single-pass SIMD AF contrast row energy: sum(|Y(x+1)-Y(x-1)| + |Y(y+1)-Y(y-1)|) */
FUJI_AVX2_TARGET
static uint64_t isp_af_contrast_row_avx2(const uint8_t* yp1, const uint8_t* yc, const uint8_t* yn1, int32_t x_start, int32_t x_end) {
    __m256i acc = _mm256_setzero_si256();
    int32_t x = x_start;
    for (; x + 32 <= x_end; x += 32) {
        __m256i l = _mm256_loadu_si256((const __m256i*)(yc + x - 1));
        __m256i r = _mm256_loadu_si256((const __m256i*)(yc + x + 1));
        __m256i u = _mm256_loadu_si256((const __m256i*)(yp1 + x));
        __m256i d = _mm256_loadu_si256((const __m256i*)(yn1 + x));
        acc = _mm256_add_epi64(acc, _mm256_sad_epu8(l, r));
        acc = _mm256_add_epi64(acc, _mm256_sad_epu8(u, d));
    }
    uint64_t lanes[4];
    _mm256_storeu_si256((__m256i*)lanes, acc);
    uint64_t sum = lanes[0] + lanes[1] + lanes[2] + lanes[3];
    for (; x < x_end; ++x) {
        sum += (uint64_t)abs((int)yc[x + 1] - (int)yc[x - 1]) + (uint64_t)abs((int)yn1[x] - (int)yp1[x]);
    }
    return sum;
}
#endif

static uint64_t isp_af_contrast_row_scalar(const uint8_t* yp1, const uint8_t* yc, const uint8_t* yn1, int32_t x_start, int32_t x_end) {
    uint64_t sum = 0;
    for (int32_t x = x_start; x < x_end; ++x) {
        sum += (uint64_t)abs((int)yc[x + 1] - (int)yc[x - 1]) + (uint64_t)abs((int)yn1[x] - (int)yp1[x]);
    }
    return sum;
}

typedef struct {
    const uint8_t* raw;
    uint8_t* y_or_uyvy_dst;
    uint8_t* uv_dst;
    const int32_t* src_x_map;
    const int32_t* ccm;
    const int32_t* lut_r;
    const int32_t* lut_g;
    const int32_t* lut_b;
    const float* lut3d;
    const int32_t* yuv_mat;
    int32_t src_w, src_h, is_16bit;
    int32_t dst_w, dst_h, stride;
    int32_t is_semi_planar, is_nv12, is_yyuv422;
    int32_t off_x, off_y, fit_w, fit_h, end_x, end_y;
    int32_t gain_r, gain_g, gain_b, unity_gain;
    int32_t has_ccm, has_yuv_mat, mono_mode;
    int32_t yuv_shift, yuv_half, same_dims;
    int32_t peaking_active, peaking_thr;
    uint8_t hi_y, hi_cb, hi_cr;
    int32_t compute_hist;
    int32_t compute_af;
    int simd_level;
    int32_t stamped_per_thread[FUJI_ISP_MAX_THREADS];
    uint64_t af_per_thread[FUJI_ISP_MAX_THREADS];
    int32_t hist_per_thread[FUJI_ISP_MAX_THREADS][1024];
} isp_mt_ctx;

static void isp_strip_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    isp_mt_ctx* ctx = (isp_mt_ctx*)vctx;
    const int32_t dst_h = ctx->dst_h;
    const int32_t dst_w = ctx->dst_w;
    const int32_t src_w = ctx->src_w;
    const int32_t src_h = ctx->src_h;
    const int32_t max_y = src_h - 1;
    const int32_t stride = ctx->stride;
    const int32_t uv_height = ctx->is_nv12 ? (dst_h / 2) : dst_h;
    const int32_t uv_max_row = uv_height - 1;

    /* Align strip boundaries to even rows so NV12 UV rows are owned exclusively by one strip */
    int32_t y_start = (int32_t)(((int64_t)task_idx * (int64_t)dst_h) / (int64_t)num_tasks);
    int32_t y_end   = (int32_t)(((int64_t)(task_idx + 1) * (int64_t)dst_h) / (int64_t)num_tasks);
    if (task_idx > 0) y_start &= ~1;
    if (task_idx + 1 < num_tasks) y_end &= ~1;
    if (y_start >= y_end) {
        ctx->stamped_per_thread[task_idx] = 0;
        ctx->af_per_thread[task_idx] = 0;
        return;
    }

    int32_t* local_hist = ctx->compute_hist ? ctx->hist_per_thread[task_idx] : NULL;
    /*
     * 4-bank privatized per-thread YRGB histogram (O. Polychroniou, A. Raghavan,
     * K. A. Ross, "Rethinking SIMD Vectorization for In-Memory Databases", ACM SIGMOD 2015):
     * 4-way replicated banks eliminate store-to-load forwarding stalls on flat/uniform regions
     * and stay 16 KiB L1d-resident per thread before a single end-of-strip bank reduction.
     */
    int32_t hist_banks[4][1024];
    if (local_hist != NULL) {
        memset(hist_banks, 0, sizeof(hist_banks));
    }

    /* Halo rows needed for 5-tap peaking (2) or 3-tap AF contrast (1) */
    const int32_t halo = ctx->peaking_active ? 2 : (ctx->compute_af ? 1 : 0);
    const int32_t loop_start = (y_start - halo > 0) ? (y_start - halo) : 0;
    const int32_t loop_end   = (y_end + halo < dst_h) ? (y_end + halo) : dst_h;

    int32_t stack_src_rows[3 * (2048 + 2)];
    uint8_t stack_rgb[3 * 2048];
    uint8_t stack_y_ring[5 * 2048];

    int32_t* src_rows_buf = stack_src_rows;
    uint8_t* rgb_buf      = stack_rgb;
    uint8_t* y_ring_buf   = stack_y_ring;
    const size_t src_row_stride = (size_t)src_w + 2u;
    if (src_w > 2048) src_rows_buf = (int32_t*)malloc(3u * src_row_stride * sizeof(int32_t));
    if (dst_w > 2048) {
        rgb_buf    = (uint8_t*)malloc(3u * (size_t)dst_w);
        y_ring_buf = (uint8_t*)malloc(5u * (size_t)dst_w);
    }

    int32_t* sp_buf = src_rows_buf;
    int32_t* sc_buf = src_rows_buf + src_row_stride;
    int32_t* sn_buf = src_rows_buf + 2u * src_row_stride;
    uint8_t* row_r  = rgb_buf;
    uint8_t* row_g  = rgb_buf + dst_w;
    uint8_t* row_b  = rgb_buf + 2 * dst_w;
    int32_t cached_sy_p = -1, cached_sy_c = -1, cached_sy_n = -1;
    int32_t prev_proc_sy = -1;
    uint8_t* prev_proc_row_y = NULL;
    int prev_packed_valid = 0;
    int32_t prev_uv_row_idx = -1;

    int32_t stamped_pixels = 0;
    uint64_t af_sum = 0;
    const int simd_level = ctx->simd_level;
    const int32_t af_x0 = ctx->off_x + 1;
    const int32_t af_x1 = ctx->end_x - 1;
    const int32_t af_y_min = ctx->off_y + 1;
    const int32_t af_y_max = ctx->end_y - 2;

    for (int32_t y = loop_start; y < loop_end; ++y) {
        uint8_t* row_y = y_ring_buf + (size_t)(y % 5) * (size_t)dst_w;
        const int in_owned_strip = (y >= y_start && y < y_end);

        if (y < ctx->off_y || y >= ctx->end_y) {
            prev_proc_sy = -1;
            prev_proc_row_y = NULL;
            prev_packed_valid = 0;
            prev_uv_row_idx = -1;
            if (halo > 0) memset(row_y, 0, (size_t)dst_w);
            if (in_owned_strip) {
                const size_t y_row_off = (size_t)y * (size_t)stride;
                const int write_uv_row = !ctx->is_nv12 || ((y & 1) == 0);
                const int32_t uv_row_idx = ctx->is_nv12 ? (y >> 1) : y;
                const size_t uv_row_off = (size_t)uv_row_idx * (size_t)stride;
                if (ctx->is_semi_planar) {
                    memset(ctx->y_or_uyvy_dst + y_row_off, 0, (size_t)dst_w);
                    if (write_uv_row) {
                        memset(ctx->uv_dst + uv_row_off, 0x80, (size_t)dst_w);
                    }
                } else {
                    uint32_t black_pat = ctx->is_yyuv422 ? 0x80800000u : 0x00800080u;
                    fill_u32_pattern(ctx->y_or_uyvy_dst + y_row_off, dst_w * 2, black_pat);
                }
            }
        } else {
            const int32_t sy = ctx->same_dims ? y : (int32_t)(((int64_t)(y - ctx->off_y) * (int64_t)src_h) / (int64_t)ctx->fit_h);
            const int32_t sy_clamped = (sy < 0) ? 0 : (sy > max_y ? max_y : sy);
            const int reuse_prev_sy = (sy_clamped == prev_proc_sy && prev_proc_row_y != NULL);

            if (reuse_prev_sy) {
                /* Same source Bayer row as y-1: row_r/g/b are untouched and prev_proc_row_y holds exact row_y. */
                memcpy(row_y, prev_proc_row_y, (size_t)dst_w);
            } else {
                const int32_t y_prev = (sy_clamped > 0) ? (sy_clamped - 1) : ((max_y > 0) ? 1 : 0);
                const int32_t y_next = (sy_clamped < max_y) ? (sy_clamped + 1) : ((max_y > 0) ? (max_y - 1) : 0);

                /* Rotate 3-row rolling Bayer buffer in O(1) to eliminate 2/3 redundant conversions. */
                if (y_prev == cached_sy_c && sy_clamped == cached_sy_n) {
                    int32_t* tmp = sp_buf;
                    sp_buf = sc_buf;
                    sc_buf = sn_buf;
                    sn_buf = tmp;
                    cached_sy_p = cached_sy_c;
                    cached_sy_c = cached_sy_n;
                    cached_sy_n = -1;
                } else if (y_prev == cached_sy_n) {
                    int32_t* tmp = sp_buf;
                    sp_buf = sn_buf;
                    sn_buf = tmp;
                    cached_sy_p = cached_sy_n;
                    cached_sy_n = -1;
                }

                if (y_prev != cached_sy_p) {
                    convert_bayer_row_to_i32(ctx->raw, y_prev, src_w, ctx->is_16bit, simd_level, sp_buf);
                    cached_sy_p = y_prev;
                }
                if (sy_clamped != cached_sy_c) {
                    convert_bayer_row_to_i32(ctx->raw, sy_clamped, src_w, ctx->is_16bit, simd_level, sc_buf);
                    cached_sy_c = sy_clamped;
                }
                if (y_next != cached_sy_n) {
                    convert_bayer_row_to_i32(ctx->raw, y_next, src_w, ctx->is_16bit, simd_level, sn_buf);
                    cached_sy_n = y_next;
                }

                if (ctx->off_x > 0) memset(row_y, 0, (size_t)ctx->off_x);
                if (ctx->end_x < dst_w) memset(row_y + ctx->end_x, 0, (size_t)(dst_w - ctx->end_x));

#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
                if (simd_level >= FUJI_ISP_SIMD_AVX512) {
                    isp_process_row_avx512(
                        sp_buf + 1, sc_buf + 1, sn_buf + 1, sy_clamped & 1,
                        ctx->src_x_map, ctx->off_x, ctx->end_x, ctx->same_dims,
                        ctx->gain_r, ctx->gain_g, ctx->gain_b, ctx->unity_gain,
                        ctx->has_ccm, ctx->ccm, ctx->lut_r, ctx->lut_g, ctx->lut_b,
                        ctx->lut3d,
                        ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half,
                        row_r, row_g, row_b, row_y
                    );
                } else
#endif
                if (simd_level >= FUJI_ISP_SIMD_AVX2) {
                    isp_process_row_avx2(
                        sp_buf + 1, sc_buf + 1, sn_buf + 1, sy_clamped & 1,
                        ctx->src_x_map, ctx->off_x, ctx->end_x, ctx->same_dims,
                        ctx->gain_r, ctx->gain_g, ctx->gain_b, ctx->unity_gain,
                        ctx->has_ccm, ctx->ccm, ctx->lut_r, ctx->lut_g, ctx->lut_b,
                        ctx->lut3d,
                        ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half,
                        row_r, row_g, row_b, row_y
                    );
                } else
#endif
                {
                    isp_process_row_scalar(
                        sp_buf + 1, sc_buf + 1, sn_buf + 1, sy_clamped & 1,
                        ctx->src_x_map, ctx->off_x, ctx->end_x,
                        ctx->gain_r, ctx->gain_g, ctx->gain_b, ctx->unity_gain,
                        ctx->has_ccm, ctx->ccm, ctx->lut_r, ctx->lut_g, ctx->lut_b,
                        ctx->lut3d,
                        ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half,
                        row_r, row_g, row_b, row_y
                    );
                }
                prev_proc_sy = sy_clamped;
                prev_packed_valid = 0;
                prev_uv_row_idx = -1;
            }
            prev_proc_row_y = row_y;

            if (in_owned_strip) {
                if (local_hist != NULL) {
                    int32_t* hy0 = hist_banks[0];       int32_t* hy1 = hist_banks[1];
                    int32_t* hy2 = hist_banks[2];       int32_t* hy3 = hist_banks[3];
                    int32_t* hr0 = hist_banks[0] + 256; int32_t* hr1 = hist_banks[1] + 256;
                    int32_t* hr2 = hist_banks[2] + 256; int32_t* hr3 = hist_banks[3] + 256;
                    int32_t* hg0 = hist_banks[0] + 512; int32_t* hg1 = hist_banks[1] + 512;
                    int32_t* hg2 = hist_banks[2] + 512; int32_t* hg3 = hist_banks[3] + 512;
                    int32_t* hb0 = hist_banks[0] + 768; int32_t* hb1 = hist_banks[1] + 768;
                    int32_t* hb2 = hist_banks[2] + 768; int32_t* hb3 = hist_banks[3] + 768;
                    int32_t x = ctx->off_x;
                    for (; x + 4 <= ctx->end_x; x += 4) {
                        hy0[row_y[x]]++;     hy1[row_y[x + 1]]++; hy2[row_y[x + 2]]++; hy3[row_y[x + 3]]++;
                        hr0[row_r[x]]++;     hr1[row_r[x + 1]]++; hr2[row_r[x + 2]]++; hr3[row_r[x + 3]]++;
                        hg0[row_g[x]]++;     hg1[row_g[x + 1]]++; hg2[row_g[x + 2]]++; hg3[row_g[x + 3]]++;
                        hb0[row_b[x]]++;     hb1[row_b[x + 1]]++; hb2[row_b[x + 2]]++; hb3[row_b[x + 3]]++;
                    }
                    for (; x < ctx->end_x; ++x) {
                        hy0[row_y[x]]++;
                        hr0[row_r[x]]++;
                        hg0[row_g[x]]++;
                        hb0[row_b[x]]++;
                    }
                }

                const size_t y_row_off = (size_t)y * (size_t)stride;
                const int write_uv_row = !ctx->is_nv12 || ((y & 1) == 0);
                const int32_t uv_row_idx = ctx->is_nv12 ? (y >> 1) : y;
                const size_t uv_row_off = (size_t)uv_row_idx * (size_t)stride;
                const int32_t even_start = (ctx->off_x + 1) & ~1;
                const int32_t even_end   = ctx->end_x & ~1;

                if (ctx->is_semi_planar) {
                    memcpy(ctx->y_or_uyvy_dst + y_row_off, row_y, (size_t)dst_w);
                    if (write_uv_row) {
                        uint8_t* uv_row = ctx->uv_dst + uv_row_off;
                        if (reuse_prev_sy && prev_uv_row_idx >= 0 && !ctx->peaking_active) {
                            memcpy(uv_row, ctx->uv_dst + (size_t)prev_uv_row_idx * (size_t)stride, (size_t)dst_w);
                        } else {
                            for (int32_t x = 0; x < even_start && x < dst_w; x += 2) {
                                const int in0 = (x >= ctx->off_x && x < ctx->end_x);
                                const int in1 = (x + 1 >= ctx->off_x && x + 1 < ctx->end_x);
                                if (!in0 && !in1) { uv_row[x] = 0x80u; uv_row[x + 1] = 0x80u; }
                                else {
                                    int32_t ar = in0 ? row_r[x] : row_r[x + 1];
                                    int32_t ag = in0 ? row_g[x] : row_g[x + 1];
                                    int32_t ab = in0 ? row_b[x] : row_b[x + 1];
                                    pack_uv_pair_scalar(ar, ag, ab, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, &uv_row[x], &uv_row[x + 1]);
                                }
                            }
                            if (even_start < even_end) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
                                if (simd_level >= FUJI_ISP_SIMD_AVX512) {
                                    pack_interior_yuv_avx512(row_r, row_g, row_b, row_y, even_start, even_end, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, 1, 0, NULL, uv_row);
                                } else
#endif
                                if (simd_level >= FUJI_ISP_SIMD_AVX2) {
                                    pack_interior_yuv_avx2(row_r, row_g, row_b, row_y, even_start, even_end, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, 1, 0, NULL, uv_row);
                                } else
#endif
                                {
                                    pack_interior_yuv_scalar(row_r, row_g, row_b, row_y, even_start, even_end, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, 1, 0, NULL, uv_row);
                                }
                            }
                            for (int32_t x = (even_end > even_start ? even_end : even_start); x < dst_w; x += 2) {
                                const int in0 = (x >= ctx->off_x && x < ctx->end_x);
                                const int in1 = (x + 1 >= ctx->off_x && x + 1 < ctx->end_x);
                                if (!in0 && !in1) { uv_row[x] = 0x80u; uv_row[x + 1] = 0x80u; }
                                else {
                                    int32_t ar = in0 ? row_r[x] : row_r[x + 1];
                                    int32_t ag = in0 ? row_g[x] : row_g[x + 1];
                                    int32_t ab = in0 ? row_b[x] : row_b[x + 1];
                                    pack_uv_pair_scalar(ar, ag, ab, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, &uv_row[x], &uv_row[x + 1]);
                                }
                            }
                        }
                        prev_uv_row_idx = uv_row_idx;
                    }
                } else {
                    uint8_t* dst_row = ctx->y_or_uyvy_dst + y_row_off;
                    if (reuse_prev_sy && prev_packed_valid) {
                        /* Row y-1 has not been touched by peaking (which writes py = y - 2). */
                        memcpy(dst_row, ctx->y_or_uyvy_dst + (size_t)(y - 1) * (size_t)stride, (size_t)dst_w * 2u);
                    } else {
                        for (int32_t x = 0; x < even_start && x < dst_w; x += 2) {
                            const int in0 = (x >= ctx->off_x && x < ctx->end_x);
                            const int in1 = (x + 1 >= ctx->off_x && x + 1 < ctx->end_x);
                            uint8_t* p = dst_row + (x << 1);
                            uint8_t u8 = 0x80u, v8 = 0x80u;
                            uint8_t y0 = in0 ? row_y[x] : 0u;
                            uint8_t y1 = in1 ? row_y[x + 1] : 0u;
                            if (in0 || in1) {
                                int32_t ar = in0 ? row_r[x] : row_r[x + 1];
                                int32_t ag = in0 ? row_g[x] : row_g[x + 1];
                                int32_t ab = in0 ? row_b[x] : row_b[x + 1];
                                pack_uv_pair_scalar(ar, ag, ab, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, &u8, &v8);
                            }
                            if (ctx->is_yyuv422) { p[0] = y0; p[1] = y1; p[2] = u8; p[3] = v8; }
                            else                { p[0] = u8; p[1] = y0; p[2] = v8; p[3] = y1; }
                        }
                        if (even_start < even_end) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
                            if (simd_level >= FUJI_ISP_SIMD_AVX512) {
                                pack_interior_yuv_avx512(row_r, row_g, row_b, row_y, even_start, even_end, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, 0, ctx->is_yyuv422, dst_row, NULL);
                            } else
#endif
                            if (simd_level >= FUJI_ISP_SIMD_AVX2) {
                                pack_interior_yuv_avx2(row_r, row_g, row_b, row_y, even_start, even_end, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, 0, ctx->is_yyuv422, dst_row, NULL);
                            } else
#endif
                            {
                                pack_interior_yuv_scalar(row_r, row_g, row_b, row_y, even_start, even_end, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, 0, ctx->is_yyuv422, dst_row, NULL);
                            }
                        }
                        for (int32_t x = (even_end > even_start ? even_end : even_start); x < dst_w; x += 2) {
                            const int in0 = (x >= ctx->off_x && x < ctx->end_x);
                            const int in1 = (x + 1 >= ctx->off_x && x + 1 < ctx->end_x);
                            uint8_t* p = dst_row + (x << 1);
                            uint8_t u8 = 0x80u, v8 = 0x80u;
                            uint8_t y0 = in0 ? row_y[x] : 0u;
                            uint8_t y1 = in1 ? row_y[x + 1] : 0u;
                            if (in0 || in1) {
                                int32_t ar = in0 ? row_r[x] : row_r[x + 1];
                                int32_t ag = in0 ? row_g[x] : row_g[x + 1];
                                int32_t ab = in0 ? row_b[x] : row_b[x + 1];
                                pack_uv_pair_scalar(ar, ag, ab, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, &u8, &v8);
                            }
                            if (ctx->is_yyuv422) { p[0] = y0; p[1] = y1; p[2] = u8; p[3] = v8; }
                            else                { p[0] = u8; p[1] = y0; p[2] = v8; p[3] = y1; }
                        }
                        prev_packed_valid = 1;
                    }
                }
            }
        }

        if (in_owned_strip) {
            const size_t y_row_off = (size_t)y * (size_t)stride;
            if (ctx->is_semi_planar) {
                const int write_uv_row = !ctx->is_nv12 || ((y & 1) == 0);
                const int32_t uv_row_idx = ctx->is_nv12 ? (y >> 1) : y;
                const size_t uv_row_off = (size_t)uv_row_idx * (size_t)stride;
                if (y < dst_h - 1 && stride > dst_w) {
                    memset(ctx->y_or_uyvy_dst + y_row_off + dst_w, 0, (size_t)(stride - dst_w));
                }
                if (write_uv_row && uv_row_idx < uv_max_row && stride > dst_w) {
                    memset(ctx->uv_dst + uv_row_off + dst_w, 0, (size_t)(stride - dst_w));
                }
            } else {
                if (y < dst_h - 1 && stride > dst_w * 2) {
                    memset(ctx->y_or_uyvy_dst + y_row_off + dst_w * 2, 0, (size_t)(stride - dst_w * 2));
                }
            }
        }

        /* Single-pass AF contrast on row ay = y - 1 (once ay-1, ay, ay+1 are in y_ring_buf) */
        if (ctx->compute_af && y >= loop_start + 2 && af_x0 < af_x1) {
            const int32_t ay = y - 1;
            if (ay >= y_start && ay < y_end && ay >= af_y_min && ay <= af_y_max) {
                const uint8_t* yp1 = y_ring_buf + (size_t)((ay - 1) % 5) * (size_t)dst_w;
                const uint8_t* yc  = y_ring_buf + (size_t)(ay % 5) * (size_t)dst_w;
                const uint8_t* yn1 = y_ring_buf + (size_t)((ay + 1) % 5) * (size_t)dst_w;
#if FUJI_X86_64
                if (simd_level >= FUJI_ISP_SIMD_AVX2) {
                    af_sum += isp_af_contrast_row_avx2(yp1, yc, yn1, af_x0, af_x1);
                } else
#endif
                {
                    af_sum += isp_af_contrast_row_scalar(yp1, yc, yn1, af_x0, af_x1);
                }
            }
        }

        /* Fused L1-hot 5-tap HPF Focus Peaking on row py = y - 2 */
        if (ctx->peaking_active && y >= loop_start + 4) {
            const int32_t py = y - 2;
            if (py >= y_start && py < y_end && py >= 2 && py < dst_h - 2) {
                const uint8_t* yp2 = y_ring_buf + (size_t)((py - 2) % 5) * (size_t)dst_w;
                const uint8_t* yp1 = y_ring_buf + (size_t)((py - 1) % 5) * (size_t)dst_w;
                const uint8_t* yc  = y_ring_buf + (size_t)(py % 5) * (size_t)dst_w;
                const uint8_t* yn1 = y_ring_buf + (size_t)((py + 1) % 5) * (size_t)dst_w;
                const uint8_t* yn2 = y_ring_buf + (size_t)((py + 2) % 5) * (size_t)dst_w;
                uint8_t* dst_py = ctx->y_or_uyvy_dst + (size_t)py * (size_t)stride;
                uint8_t* uv_py  = NULL;
                if (ctx->is_semi_planar) {
                    const int32_t p_uv_row = ctx->is_nv12 ? (py >> 1) : py;
                    if (p_uv_row < uv_height) uv_py = ctx->uv_dst + (size_t)p_uv_row * (size_t)stride;
                }
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
                if (simd_level >= FUJI_ISP_SIMD_AVX512) {
                    stamped_pixels += isp_peaking_row_avx512(yp2, yp1, yc, yn1, yn2, dst_w, ctx->peaking_thr, ctx->hi_y, ctx->hi_cb, ctx->hi_cr, ctx->is_semi_planar, ctx->is_yyuv422, dst_py, uv_py);
                } else
#endif
                if (simd_level >= FUJI_ISP_SIMD_AVX2) {
                    stamped_pixels += isp_peaking_row_avx2(yp2, yp1, yc, yn1, yn2, dst_w, ctx->peaking_thr, ctx->hi_y, ctx->hi_cb, ctx->hi_cr, ctx->is_semi_planar, ctx->is_yyuv422, dst_py, uv_py);
                } else
#endif
                {
                    stamped_pixels += isp_peaking_row_scalar(yp2, yp1, yc, yn1, yn2, dst_w, ctx->peaking_thr, ctx->hi_y, ctx->hi_cb, ctx->hi_cr, ctx->is_semi_planar, ctx->is_yyuv422, dst_py, uv_py);
                }
            }
        }
    }

    if (local_hist != NULL) {
        for (int32_t i = 0; i < 1024; ++i) {
            local_hist[i] = hist_banks[0][i] + hist_banks[1][i] + hist_banks[2][i] + hist_banks[3][i];
        }
    }

    ctx->stamped_per_thread[task_idx] = stamped_pixels;
    ctx->af_per_thread[task_idx] = af_sum;

    if (src_rows_buf != stack_src_rows) free(src_rows_buf);
    if (rgb_buf != stack_rgb) free(rgb_buf);
    if (y_ring_buf != stack_y_ring) free(y_ring_buf);
}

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
) {
    if (raw == NULL || y_or_uyvy_dst == NULL || src_x_map == NULL ||
        lut_r == NULL || lut_g == NULL || lut_b == NULL || cfg == NULL) {
        return -1;
    }

    const int32_t src_w          = cfg[0];
    const int32_t src_h          = cfg[1];
    const int32_t is_16bit       = cfg[2];
    const int32_t dst_w          = cfg[3];
    const int32_t dst_h          = cfg[4];
    const int32_t stride         = cfg[5];
    const int32_t is_semi_planar = cfg[6];
    const int32_t is_nv12        = cfg[7];
    const int32_t off_x          = cfg[8];
    const int32_t off_y          = cfg[9];
    const int32_t fit_w          = cfg[10];
    const int32_t fit_h          = cfg[11];
    const int32_t gain_r         = cfg[12];
    const int32_t gain_g         = cfg[13];
    const int32_t gain_b         = cfg[14];
    const int32_t flags          = cfg[15];
    const int32_t yuv_shift      = cfg[16];
    const int32_t peaking_thr    = cfg[17];
    const uint32_t peaking_pack  = (uint32_t)cfg[18];
    const int32_t req_threads    = cfg[19];

    if (src_w < 2 || src_h < 2 || dst_w < 2 || (dst_w & 1) != 0 || dst_h < 1) return -2;
    if (is_semi_planar && uv_dst == NULL) return -3;
    if (fit_w <= 0 || fit_h <= 0 || off_x < 0 || off_y < 0 || off_x + fit_w > dst_w || off_y + fit_h > dst_h) return -4;

    if (!is_16bit) init_sample8_to_12();

    isp_mt_ctx ctx;
    ctx.raw            = raw;
    ctx.y_or_uyvy_dst  = y_or_uyvy_dst;
    ctx.uv_dst         = uv_dst;
    ctx.src_x_map      = src_x_map;
    ctx.ccm            = ccm;
    ctx.lut_r          = lut_r;
    ctx.lut_g          = lut_g;
    ctx.lut_b          = lut_b;
    ctx.lut3d          = ((flags & FUJI_ISP_FLAG_HAS_LUT3D) != 0) ? lut3d_16 : NULL;
    ctx.yuv_mat        = yuv_mat;
    ctx.src_w          = src_w;
    ctx.src_h          = src_h;
    ctx.is_16bit       = is_16bit;
    ctx.dst_w          = dst_w;
    ctx.dst_h          = dst_h;
    ctx.stride         = stride;
    ctx.is_semi_planar = is_semi_planar;
    ctx.is_nv12        = is_nv12;
    ctx.is_yyuv422     = (!is_semi_planar && ((flags & FUJI_ISP_FLAG_YYUV422) != 0)) ? 1 : 0;
    ctx.off_x          = off_x;
    ctx.off_y          = off_y;
    ctx.fit_w          = fit_w;
    ctx.fit_h          = fit_h;
    ctx.end_x          = off_x + fit_w;
    ctx.end_y          = off_y + fit_h;
    ctx.gain_r         = gain_r;
    ctx.gain_g         = gain_g;
    ctx.gain_b         = gain_b;
    ctx.unity_gain     = (gain_r == 1024 && gain_g == 1024 && gain_b == 1024) ? 1 : 0;
    ctx.has_ccm        = (((flags & FUJI_ISP_FLAG_HAS_CCM) != 0) && ccm != NULL) ? 1 : 0;
    ctx.has_yuv_mat    = (((flags & FUJI_ISP_FLAG_HAS_YUV_MAT) != 0) && yuv_mat != NULL) ? 1 : 0;
    ctx.mono_mode      = ((flags & FUJI_ISP_FLAG_MONO_MODE) != 0) ? 1 : 0;
    ctx.yuv_shift      = (yuv_shift > 0 && yuv_shift <= 24) ? yuv_shift : 10;
    ctx.yuv_half       = 1 << (ctx.yuv_shift - 1);
    ctx.same_dims      = (src_w == dst_w && src_h == dst_h && off_x == 0 && off_y == 0) ? 1 : 0;
    ctx.peaking_active = (((flags & FUJI_ISP_FLAG_PEAKING) != 0) &&
                          (is_semi_planar ? (dst_w >= 6 && dst_h >= 5) : (dst_w >= 4 && dst_h >= 3))) ? 1 : 0;
    ctx.peaking_thr    = peaking_thr;
    ctx.hi_y           = (uint8_t)(peaking_pack & 0xffu);
    ctx.hi_cb          = (uint8_t)((peaking_pack >> 8) & 0xffu);
    ctx.hi_cr          = (uint8_t)((peaking_pack >> 16) & 0xffu);
    ctx.compute_hist   = (hist_yrgb != NULL) ? 1 : 0;
    ctx.compute_af     = (out_af_contrast != NULL && ((flags & FUJI_ISP_FLAG_AF_CONTRAST) != 0)) ? 1 : 0;
    ctx.simd_level     = get_simd_level();

    /* Only spin up MT when frame has enough work (>= 64 rows and >= 64k pixels).
     * Cap <= 1M-pixel LiveView/Movie frames to 4 threads to avoid 8-core AVX-512 turbo throttling
     * and worker wakeup overhead inside critical FFM calls. */
    int32_t num_tasks = 1;
    const int64_t dst_px = (int64_t)dst_w * (int64_t)dst_h;
    if (dst_px >= 65536 && dst_h >= 64) {
        const int32_t eff_req = (req_threads == 0 && dst_px <= 1048576LL) ? 4 : req_threads;
        num_tasks = resolve_threads(eff_req, dst_h, 32);
    }

    pool_parallel_run(num_tasks, isp_strip_worker, &ctx);

    int32_t total_stamped = 0;
    uint64_t total_af = 0;
    for (int32_t t = 0; t < num_tasks; ++t) {
        total_stamped += ctx.stamped_per_thread[t];
        total_af      += ctx.af_per_thread[t];
    }
    if (hist_yrgb != NULL) {
        memcpy(hist_yrgb, ctx.hist_per_thread[0], 1024u * sizeof(int32_t));
        for (int32_t t = 1; t < num_tasks; ++t) {
            const int32_t* h = ctx.hist_per_thread[t];
            for (int32_t i = 0; i < 1024; ++i) {
                hist_yrgb[i] += h[i];
            }
        }
    }
    if (out_af_contrast != NULL) {
        *out_af_contrast = (int64_t)total_af;
    }
    return total_stamped;
}

/* ========================================================================= */
/* PART 2: Heavy Spatial Optical Filter Kernels (Black Mist, UV, Star)       */
/* ========================================================================= */

/* Horizontal sliding-window box blur (4-row unrolled for full FPU latency hiding) */
static void box_blur_h_rows_f32(
    const float* src,
    float* dst,
    int32_t width,
    int32_t y_start,
    int32_t y_end,
    int32_t radius
) {
    const int32_t max_x = width - 1;
    const float inv_k = 1.0f / (float)(radius * 2 + 1);
    int32_t y = y_start;

    for (; y + 4 <= y_end; y += 4) {
        const float* s0 = src + (size_t)y * (size_t)width;
        const float* s1 = s0 + width;
        const float* s2 = s1 + width;
        const float* s3 = s2 + width;
        float* d0 = dst + (size_t)y * (size_t)width;
        float* d1 = d0 + width;
        float* d2 = d1 + width;
        float* d3 = d2 + width;

        float sum0 = s0[0] * (float)(radius + 1);
        float sum1 = s1[0] * (float)(radius + 1);
        float sum2 = s2[0] * (float)(radius + 1);
        float sum3 = s3[0] * (float)(radius + 1);
        for (int32_t k = 1; k <= radius; ++k) {
            int32_t idx = k < max_x ? k : max_x;
            sum0 += s0[idx];
            sum1 += s1[idx];
            sum2 += s2[idx];
            sum3 += s3[idx];
        }

        /* Left border x in [0, radius] */
        int32_t x = 0;
        int32_t left_end = (radius + 1 < width) ? (radius + 1) : width;
        for (; x < left_end; ++x) {
            d0[x] = sum0 * inv_k;
            d1[x] = sum1 * inv_k;
            d2[x] = sum2 * inv_k;
            d3[x] = sum3 * inv_k;
            int32_t add_x = (x + radius + 1 < max_x) ? (x + radius + 1) : max_x;
            int32_t rem_x = (x - radius > 0) ? (x - radius) : 0;
            sum0 += s0[add_x] - s0[rem_x];
            sum1 += s1[add_x] - s1[rem_x];
            sum2 += s2[add_x] - s2[rem_x];
            sum3 += s3[add_x] - s3[rem_x];
        }
        /* Interior x: branch-free sliding window */
        int32_t mid_end = max_x - radius;
        for (; x < mid_end; ++x) {
            d0[x] = sum0 * inv_k;
            d1[x] = sum1 * inv_k;
            d2[x] = sum2 * inv_k;
            d3[x] = sum3 * inv_k;
            int32_t ax = x + radius + 1;
            int32_t rx = x - radius;
            sum0 += s0[ax] - s0[rx];
            sum1 += s1[ax] - s1[rx];
            sum2 += s2[ax] - s2[rx];
            sum3 += s3[ax] - s3[rx];
        }
        /* Right border */
        for (; x < width; ++x) {
            d0[x] = sum0 * inv_k;
            d1[x] = sum1 * inv_k;
            d2[x] = sum2 * inv_k;
            d3[x] = sum3 * inv_k;
            int32_t add_x = (x + radius + 1 < max_x) ? (x + radius + 1) : max_x;
            int32_t rem_x = (x - radius > 0) ? (x - radius) : 0;
            sum0 += s0[add_x] - s0[rem_x];
            sum1 += s1[add_x] - s1[rem_x];
            sum2 += s2[add_x] - s2[rem_x];
            sum3 += s3[add_x] - s3[rem_x];
        }
    }

    for (; y < y_end; ++y) {
        const float* s = src + (size_t)y * (size_t)width;
        float* d = dst + (size_t)y * (size_t)width;
        float sum = s[0] * (float)(radius + 1);
        for (int32_t k = 1; k <= radius; ++k) {
            sum += s[k < max_x ? k : max_x];
        }
        for (int32_t x = 0; x < width; ++x) {
            d[x] = sum * inv_k;
            int32_t add_x = (x + radius + 1 < max_x) ? (x + radius + 1) : max_x;
            int32_t rem_x = (x - radius > 0) ? (x - radius) : 0;
            sum += s[add_x] - s[rem_x];
        }
    }
}

/* Row-major vertical sliding-window box blur on column slice [x0, x1) (100% L1/L2 cache-resident SIMD!) */
static void box_blur_v_slice_scalar_f32(
    const float* src, float* dst, int32_t width, int32_t height, int32_t radius, int32_t x0, int32_t x1
) {
    const int32_t span = x1 - x0;
    float stack_col[1024];
    float* col_sum = (span <= 1024) ? stack_col : (float*)malloc((size_t)span * sizeof(float));
    const int32_t max_y = height - 1;
    const float r1 = (float)(radius + 1);
    const float inv_k = 1.0f / (float)(radius * 2 + 1);

    for (int32_t i = 0; i < span; ++i) col_sum[i] = src[x0 + i] * r1;
    for (int32_t k = 1; k <= radius; ++k) {
        const float* rk = src + (size_t)(k < max_y ? k : max_y) * (size_t)width + x0;
        for (int32_t i = 0; i < span; ++i) col_sum[i] += rk[i];
    }
    for (int32_t y = 0; y < height; ++y) {
        float* drow = dst + (size_t)y * (size_t)width + x0;
        const float* add_row = src + (size_t)(y + radius + 1 < max_y ? y + radius + 1 : max_y) * (size_t)width + x0;
        const float* rem_row = src + (size_t)(y - radius > 0 ? y - radius : 0) * (size_t)width + x0;
        for (int32_t i = 0; i < span; ++i) {
            float s = col_sum[i];
            drow[i] = s * inv_k;
            col_sum[i] = s + (add_row[i] - rem_row[i]);
        }
    }
    if (col_sum != stack_col) free(col_sum);
}

#if FUJI_X86_64
static void box_blur_v_slice_sse2_f32(
    const float* src, float* dst, int32_t width, int32_t height, int32_t radius, int32_t x0, int32_t x1
) {
    const int32_t span = x1 - x0;
    float stack_col[1024];
    float* col_sum = (span <= 1024) ? stack_col : (float*)malloc((size_t)span * sizeof(float));
    const int32_t max_y = height - 1;
    const __m128 v_r1 = _mm_set1_ps((float)(radius + 1));
    const __m128 v_inv = _mm_set1_ps(1.0f / (float)(radius * 2 + 1));
    const float inv_k = 1.0f / (float)(radius * 2 + 1);
    const int32_t s4 = span & ~3;

    const float* r0 = src + x0;
    for (int32_t i = 0; i < s4; i += 4) _mm_storeu_ps(col_sum + i, _mm_mul_ps(_mm_loadu_ps(r0 + i), v_r1));
    for (int32_t i = s4; i < span; ++i) col_sum[i] = r0[i] * (float)(radius + 1);

    for (int32_t k = 1; k <= radius; ++k) {
        const float* rk = src + (size_t)(k < max_y ? k : max_y) * (size_t)width + x0;
        for (int32_t i = 0; i < s4; i += 4) _mm_storeu_ps(col_sum + i, _mm_add_ps(_mm_loadu_ps(col_sum + i), _mm_loadu_ps(rk + i)));
        for (int32_t i = s4; i < span; ++i) col_sum[i] += rk[i];
    }

    for (int32_t y = 0; y < height; ++y) {
        float* drow = dst + (size_t)y * (size_t)width + x0;
        const float* add_row = src + (size_t)(y + radius + 1 < max_y ? y + radius + 1 : max_y) * (size_t)width + x0;
        const float* rem_row = src + (size_t)(y - radius > 0 ? y - radius : 0) * (size_t)width + x0;
        for (int32_t i = 0; i < s4; i += 4) {
            __m128 s = _mm_loadu_ps(col_sum + i);
            _mm_storeu_ps(drow + i, _mm_mul_ps(s, v_inv));
            _mm_storeu_ps(col_sum + i, _mm_add_ps(s, _mm_sub_ps(_mm_loadu_ps(add_row + i), _mm_loadu_ps(rem_row + i))));
        }
        for (int32_t i = s4; i < span; ++i) {
            float s = col_sum[i];
            drow[i] = s * inv_k;
            col_sum[i] = s + (add_row[i] - rem_row[i]);
        }
    }
    if (col_sum != stack_col) free(col_sum);
}

FUJI_AVX2_TARGET
static void box_blur_v_slice_avx2_f32(
    const float* src, float* dst, int32_t width, int32_t height, int32_t radius, int32_t x0, int32_t x1
) {
    const int32_t span = x1 - x0;
    float stack_col[1024];
    float* col_sum = (span <= 1024) ? stack_col : (float*)malloc((size_t)span * sizeof(float));
    const int32_t max_y = height - 1;
    const __m256 v_r1 = _mm256_set1_ps((float)(radius + 1));
    const __m256 v_inv = _mm256_set1_ps(1.0f / (float)(radius * 2 + 1));
    const float inv_k = 1.0f / (float)(radius * 2 + 1);
    const int32_t s8 = span & ~7;

    const float* r0 = src + x0;
    for (int32_t i = 0; i < s8; i += 8) _mm256_storeu_ps(col_sum + i, _mm256_mul_ps(_mm256_loadu_ps(r0 + i), v_r1));
    for (int32_t i = s8; i < span; ++i) col_sum[i] = r0[i] * (float)(radius + 1);

    for (int32_t k = 1; k <= radius; ++k) {
        const float* rk = src + (size_t)(k < max_y ? k : max_y) * (size_t)width + x0;
        for (int32_t i = 0; i < s8; i += 8) _mm256_storeu_ps(col_sum + i, _mm256_add_ps(_mm256_loadu_ps(col_sum + i), _mm256_loadu_ps(rk + i)));
        for (int32_t i = s8; i < span; ++i) col_sum[i] += rk[i];
    }

    for (int32_t y = 0; y < height; ++y) {
        float* drow = dst + (size_t)y * (size_t)width + x0;
        const float* add_row = src + (size_t)(y + radius + 1 < max_y ? y + radius + 1 : max_y) * (size_t)width + x0;
        const float* rem_row = src + (size_t)(y - radius > 0 ? y - radius : 0) * (size_t)width + x0;
        for (int32_t i = 0; i < s8; i += 8) {
            __m256 s = _mm256_loadu_ps(col_sum + i);
            _mm256_storeu_ps(drow + i, _mm256_mul_ps(s, v_inv));
            _mm256_storeu_ps(col_sum + i, _mm256_add_ps(s, _mm256_sub_ps(_mm256_loadu_ps(add_row + i), _mm256_loadu_ps(rem_row + i))));
        }
        for (int32_t i = s8; i < span; ++i) {
            float s = col_sum[i];
            drow[i] = s * inv_k;
            col_sum[i] = s + (add_row[i] - rem_row[i]);
        }
    }
    if (col_sum != stack_col) free(col_sum);
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void box_blur_v_slice_avx512_f32(
    const float* src, float* dst, int32_t width, int32_t height, int32_t radius, int32_t x0, int32_t x1
) {
    const int32_t span = x1 - x0;
    float stack_col[1024];
    float* col_sum = (span <= 1024) ? stack_col : (float*)malloc((size_t)span * sizeof(float));
    const int32_t max_y = height - 1;
    const __m512 v_r1 = _mm512_set1_ps((float)(radius + 1));
    const __m512 v_inv = _mm512_set1_ps(1.0f / (float)(radius * 2 + 1));
    const float inv_k = 1.0f / (float)(radius * 2 + 1);
    const int32_t s16 = span & ~15;

    const float* r0 = src + x0;
    for (int32_t i = 0; i < s16; i += 16) _mm512_storeu_ps(col_sum + i, _mm512_mul_ps(_mm512_loadu_ps(r0 + i), v_r1));
    for (int32_t i = s16; i < span; ++i) col_sum[i] = r0[i] * (float)(radius + 1);

    for (int32_t k = 1; k <= radius; ++k) {
        const float* rk = src + (size_t)(k < max_y ? k : max_y) * (size_t)width + x0;
        for (int32_t i = 0; i < s16; i += 16) _mm512_storeu_ps(col_sum + i, _mm512_add_ps(_mm512_loadu_ps(col_sum + i), _mm512_loadu_ps(rk + i)));
        for (int32_t i = s16; i < span; ++i) col_sum[i] += rk[i];
    }

    for (int32_t y = 0; y < height; ++y) {
        float* drow = dst + (size_t)y * (size_t)width + x0;
        const float* add_row = src + (size_t)(y + radius + 1 < max_y ? y + radius + 1 : max_y) * (size_t)width + x0;
        const float* rem_row = src + (size_t)(y - radius > 0 ? y - radius : 0) * (size_t)width + x0;
        for (int32_t i = 0; i < s16; i += 16) {
            __m512 s = _mm512_loadu_ps(col_sum + i);
            _mm512_storeu_ps(drow + i, _mm512_mul_ps(s, v_inv));
            _mm512_storeu_ps(col_sum + i, _mm512_add_ps(s, _mm512_sub_ps(_mm512_loadu_ps(add_row + i), _mm512_loadu_ps(rem_row + i))));
        }
        for (int32_t i = s16; i < span; ++i) {
            float s = col_sum[i];
            drow[i] = s * inv_k;
            col_sum[i] = s + (add_row[i] - rem_row[i]);
        }
    }
    if (col_sum != stack_col) free(col_sum);
}
#endif
#endif

static void box_blur_v_slice_dispatch_f32(
    const float* src, float* dst, int32_t width, int32_t height, int32_t radius, int32_t x0, int32_t x1, int simd_level
) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
    if (simd_level >= FUJI_ISP_SIMD_AVX512) {
        box_blur_v_slice_avx512_f32(src, dst, width, height, radius, x0, x1);
        return;
    }
#endif
    if (simd_level >= FUJI_ISP_SIMD_AVX2) {
        box_blur_v_slice_avx2_f32(src, dst, width, height, radius, x0, x1);
        return;
    }
    if (simd_level >= FUJI_ISP_SIMD_SSE2) {
        box_blur_v_slice_sse2_f32(src, dst, width, height, radius, x0, x1);
        return;
    }
#endif
    (void)simd_level;
    box_blur_v_slice_scalar_f32(src, dst, width, height, radius, x0, x1);
}

/* Full-parallel separable RGB box blur: scales cleanly across all worker threads via
 * (channel, row-strip) for H-pass and cache-resident (channel, col-tile) for V-pass! */
typedef struct {
    const float* in[3];
    float* tmp[3];
    float* out[3];
    int32_t width, height, radius, pass_idx;
    int simd_level;
    int phase; /* 0 = horizontal, 1 = vertical */
} blur3_ctx;

static void blur3_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    blur3_ctx* ctx = (blur3_ctx*)vctx;
    if (ctx->phase == 0) {
        /* Split 3 * height rows evenly across all num_tasks workers */
        int32_t total_rows = 3 * ctx->height;
        int32_t r0 = (int32_t)(((int64_t)task_idx * (int64_t)total_rows) / (int64_t)num_tasks);
        int32_t r1 = (int32_t)(((int64_t)(task_idx + 1) * (int64_t)total_rows) / (int64_t)num_tasks);
        while (r0 < r1) {
            int32_t ch = r0 / ctx->height;
            int32_t y0 = r0 - ch * ctx->height;
            int32_t ch_end = (ch + 1) * ctx->height;
            int32_t seg_end = (r1 < ch_end) ? r1 : ch_end;
            int32_t y1 = seg_end - ch * ctx->height;
            const float* src = (ctx->pass_idx == 0) ? ctx->in[ch] : ctx->out[ch];
            box_blur_h_rows_f32(src, ctx->tmp[ch], ctx->width, y0, y1, ctx->radius);
            r0 = seg_end;
        }
    } else {
        /* Split 3 * width columns into SIMD-aligned cache-resident tiles across all workers */
        int32_t tile_w = 256;
        int32_t tiles_per_ch = (ctx->width + tile_w - 1) / tile_w;
        int32_t total_tiles = 3 * tiles_per_ch;
        for (int32_t ti = task_idx; ti < total_tiles; ti += num_tasks) {
            int32_t ch = ti / tiles_per_ch;
            int32_t tx = ti - ch * tiles_per_ch;
            int32_t x0 = tx * tile_w;
            int32_t x1 = x0 + tile_w;
            if (x1 > ctx->width) x1 = ctx->width;
            box_blur_v_slice_dispatch_f32(ctx->tmp[ch], ctx->out[ch], ctx->width, ctx->height, ctx->radius, x0, x1, ctx->simd_level);
        }
    }
}

static void blur_rgb_separable(
    const float* in_r, const float* in_g, const float* in_b,
    float* tmp_r, float* tmp_g, float* tmp_b,
    float* out_r, float* out_g, float* out_b,
    int32_t width, int32_t height, int32_t radius, int32_t passes,
    int simd_level, int32_t req_threads
) {
    blur3_ctx ctx;
    ctx.in[0]  = in_r;  ctx.in[1]  = in_g;  ctx.in[2]  = in_b;
    ctx.tmp[0] = tmp_r; ctx.tmp[1] = tmp_g; ctx.tmp[2] = tmp_b;
    ctx.out[0] = out_r; ctx.out[1] = out_g; ctx.out[2] = out_b;
    ctx.width  = width;
    ctx.height = height;
    ctx.radius = radius;
    ctx.simd_level = simd_level;
    int32_t ntasks = ((int64_t)width * (int64_t)height >= 32768 && req_threads != 1)
        ? resolve_threads(req_threads, 3 * height, 48)
        : 1;
    for (int32_t p = 0; p < passes; ++p) {
        ctx.pass_idx = p;
        ctx.phase = 0;
        pool_parallel_run(ntasks, blur3_worker, &ctx);
        ctx.phase = 1;
        pool_parallel_run(ntasks, blur3_worker, &ctx);
    }
}

/* ---------- Black Mist Highlight Extract + Recombine (AVX-512/AVX2/SSE2/Scalar) ---------- */

static void bm_extract_scalar(
    const float* r, const float* g, const float* b,
    float* hr, float* hg, float* hb,
    int32_t start, int32_t end, float thr
) {
    const float knee = 0.25f;
    for (int32_t i = start; i < end; ++i) {
        float cr = r[i], cg = g[i], cb = b[i];
        float lum = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
        float excess = lum - thr;
        float w = (excess > 0.0f) ? (excess / (excess + knee)) : 0.0f;
        hr[i] = cr * w;
        hg[i] = cg * w;
        hb[i] = cb * w;
    }
}

static void bm_recombine_scalar(
    float* r, float* g, float* b,
    const float* hr, const float* hg, const float* hb,
    int32_t start, int32_t end, float gain, float lift
) {
    for (int32_t i = start; i < end; ++i) {
        r[i] = r[i] + hr[i] * gain + lift;
        g[i] = g[i] + hg[i] * gain + lift;
        b[i] = b[i] + hb[i] * gain + lift;
    }
}

#if FUJI_X86_64
static void bm_extract_sse2(
    const float* r, const float* g, const float* b,
    float* hr, float* hg, float* hb,
    int32_t start, int32_t end, float thr
) {
    const __m128 kr = _mm_set1_ps(0.2126f), kg = _mm_set1_ps(0.7152f), kb = _mm_set1_ps(0.0722f);
    const __m128 v_thr = _mm_set1_ps(thr), v_zero = _mm_setzero_ps(), v_knee = _mm_set1_ps(0.25f);
    int32_t i = start;
    for (; i + 4 <= end; i += 4) {
        __m128 cr = _mm_loadu_ps(r + i), cg = _mm_loadu_ps(g + i), cb = _mm_loadu_ps(b + i);
        __m128 lum = _mm_add_ps(_mm_add_ps(_mm_mul_ps(kr, cr), _mm_mul_ps(kg, cg)), _mm_mul_ps(kb, cb));
        __m128 ex = _mm_max_ps(v_zero, _mm_sub_ps(lum, v_thr));
        __m128 w = _mm_div_ps(ex, _mm_add_ps(ex, v_knee));
        _mm_storeu_ps(hr + i, _mm_mul_ps(cr, w));
        _mm_storeu_ps(hg + i, _mm_mul_ps(cg, w));
        _mm_storeu_ps(hb + i, _mm_mul_ps(cb, w));
    }
    bm_extract_scalar(r, g, b, hr, hg, hb, i, end, thr);
}

static void bm_recombine_sse2(
    float* r, float* g, float* b,
    const float* hr, const float* hg, const float* hb,
    int32_t start, int32_t end, float gain, float lift
) {
    const __m128 v_gain = _mm_set1_ps(gain), v_lift = _mm_set1_ps(lift);
    int32_t i = start;
    for (; i + 4 <= end; i += 4) {
        _mm_storeu_ps(r + i, _mm_add_ps(_mm_add_ps(_mm_loadu_ps(r + i), _mm_mul_ps(_mm_loadu_ps(hr + i), v_gain)), v_lift));
        _mm_storeu_ps(g + i, _mm_add_ps(_mm_add_ps(_mm_loadu_ps(g + i), _mm_mul_ps(_mm_loadu_ps(hg + i), v_gain)), v_lift));
        _mm_storeu_ps(b + i, _mm_add_ps(_mm_add_ps(_mm_loadu_ps(b + i), _mm_mul_ps(_mm_loadu_ps(hb + i), v_gain)), v_lift));
    }
    bm_recombine_scalar(r, g, b, hr, hg, hb, i, end, gain, lift);
}

FUJI_AVX2_TARGET
static void bm_extract_avx2(
    const float* r, const float* g, const float* b,
    float* hr, float* hg, float* hb,
    int32_t start, int32_t end, float thr
) {
    const __m256 kr = _mm256_set1_ps(0.2126f), kg = _mm256_set1_ps(0.7152f), kb = _mm256_set1_ps(0.0722f);
    const __m256 v_thr = _mm256_set1_ps(thr), v_zero = _mm256_setzero_ps(), v_knee = _mm256_set1_ps(0.25f);
    int32_t i = start;
    for (; i + 8 <= end; i += 8) {
        __m256 cr = _mm256_loadu_ps(r + i), cg = _mm256_loadu_ps(g + i), cb = _mm256_loadu_ps(b + i);
        __m256 lum = _mm256_fmadd_ps(kr, cr, _mm256_fmadd_ps(kg, cg, _mm256_mul_ps(kb, cb)));
        __m256 ex = _mm256_max_ps(v_zero, _mm256_sub_ps(lum, v_thr));
        __m256 w = _mm256_div_ps(ex, _mm256_add_ps(ex, v_knee));
        _mm256_storeu_ps(hr + i, _mm256_mul_ps(cr, w));
        _mm256_storeu_ps(hg + i, _mm256_mul_ps(cg, w));
        _mm256_storeu_ps(hb + i, _mm256_mul_ps(cb, w));
    }
    bm_extract_scalar(r, g, b, hr, hg, hb, i, end, thr);
}

FUJI_AVX2_TARGET
static void bm_recombine_avx2(
    float* r, float* g, float* b,
    const float* hr, const float* hg, const float* hb,
    int32_t start, int32_t end, float gain, float lift
) {
    const __m256 v_gain = _mm256_set1_ps(gain), v_lift = _mm256_set1_ps(lift);
    int32_t i = start;
    for (; i + 8 <= end; i += 8) {
        _mm256_storeu_ps(r + i, _mm256_add_ps(_mm256_fmadd_ps(_mm256_loadu_ps(hr + i), v_gain, _mm256_loadu_ps(r + i)), v_lift));
        _mm256_storeu_ps(g + i, _mm256_add_ps(_mm256_fmadd_ps(_mm256_loadu_ps(hg + i), v_gain, _mm256_loadu_ps(g + i)), v_lift));
        _mm256_storeu_ps(b + i, _mm256_add_ps(_mm256_fmadd_ps(_mm256_loadu_ps(hb + i), v_gain, _mm256_loadu_ps(b + i)), v_lift));
    }
    bm_recombine_scalar(r, g, b, hr, hg, hb, i, end, gain, lift);
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void bm_extract_avx512(
    const float* r, const float* g, const float* b,
    float* hr, float* hg, float* hb,
    int32_t start, int32_t end, float thr
) {
    const __m512 kr = _mm512_set1_ps(0.2126f), kg = _mm512_set1_ps(0.7152f), kb = _mm512_set1_ps(0.0722f);
    const __m512 v_thr = _mm512_set1_ps(thr), v_zero = _mm512_setzero_ps(), v_knee = _mm512_set1_ps(0.25f);
    int32_t i = start;
    for (; i + 16 <= end; i += 16) {
        __m512 cr = _mm512_loadu_ps(r + i), cg = _mm512_loadu_ps(g + i), cb = _mm512_loadu_ps(b + i);
        __m512 lum = _mm512_fmadd_ps(kr, cr, _mm512_fmadd_ps(kg, cg, _mm512_mul_ps(kb, cb)));
        __m512 ex = _mm512_max_ps(v_zero, _mm512_sub_ps(lum, v_thr));
        __m512 w = _mm512_div_ps(ex, _mm512_add_ps(ex, v_knee));
        _mm512_storeu_ps(hr + i, _mm512_mul_ps(cr, w));
        _mm512_storeu_ps(hg + i, _mm512_mul_ps(cg, w));
        _mm512_storeu_ps(hb + i, _mm512_mul_ps(cb, w));
    }
    bm_extract_scalar(r, g, b, hr, hg, hb, i, end, thr);
}

FUJI_AVX512_TARGET
static void bm_recombine_avx512(
    float* r, float* g, float* b,
    const float* hr, const float* hg, const float* hb,
    int32_t start, int32_t end, float gain, float lift
) {
    const __m512 v_gain = _mm512_set1_ps(gain), v_lift = _mm512_set1_ps(lift);
    int32_t i = start;
    for (; i + 16 <= end; i += 16) {
        _mm512_storeu_ps(r + i, _mm512_add_ps(_mm512_fmadd_ps(_mm512_loadu_ps(hr + i), v_gain, _mm512_loadu_ps(r + i)), v_lift));
        _mm512_storeu_ps(g + i, _mm512_add_ps(_mm512_fmadd_ps(_mm512_loadu_ps(hg + i), v_gain, _mm512_loadu_ps(g + i)), v_lift));
        _mm512_storeu_ps(b + i, _mm512_add_ps(_mm512_fmadd_ps(_mm512_loadu_ps(hb + i), v_gain, _mm512_loadu_ps(b + i)), v_lift));
    }
    bm_recombine_scalar(r, g, b, hr, hg, hb, i, end, gain, lift);
}
#endif
#endif

typedef struct {
    float *r, *g, *b;
    float *hr, *hg, *hb;
    int32_t count;
    float p0, p1;
    int simd_level;
    int mode; /* 0 = extract, 1 = recombine */
} bm_vec_ctx;

static void bm_vec_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    bm_vec_ctx* c = (bm_vec_ctx*)vctx;
    int32_t s = (int32_t)(((int64_t)task_idx * (int64_t)c->count) / (int64_t)num_tasks);
    int32_t e = (int32_t)(((int64_t)(task_idx + 1) * (int64_t)c->count) / (int64_t)num_tasks);
    if (c->mode == 0) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
        if (c->simd_level >= FUJI_ISP_SIMD_AVX512) { bm_extract_avx512(c->r, c->g, c->b, c->hr, c->hg, c->hb, s, e, c->p0); return; }
#endif
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2)   { bm_extract_avx2(c->r, c->g, c->b, c->hr, c->hg, c->hb, s, e, c->p0); return; }
        if (c->simd_level >= FUJI_ISP_SIMD_SSE2)   { bm_extract_sse2(c->r, c->g, c->b, c->hr, c->hg, c->hb, s, e, c->p0); return; }
#endif
        bm_extract_scalar(c->r, c->g, c->b, c->hr, c->hg, c->hb, s, e, c->p0);
    } else {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
        if (c->simd_level >= FUJI_ISP_SIMD_AVX512) { bm_recombine_avx512(c->r, c->g, c->b, c->hr, c->hg, c->hb, s, e, c->p0, c->p1); return; }
#endif
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2)   { bm_recombine_avx2(c->r, c->g, c->b, c->hr, c->hg, c->hb, s, e, c->p0, c->p1); return; }
        if (c->simd_level >= FUJI_ISP_SIMD_SSE2)   { bm_recombine_sse2(c->r, c->g, c->b, c->hr, c->hg, c->hb, s, e, c->p0, c->p1); return; }
#endif
        bm_recombine_scalar(c->r, c->g, c->b, c->hr, c->hg, c->hb, s, e, c->p0, c->p1);
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_black_mist_f32(
    float* red, float* green, float* blue,
    float* hi_r, float* hi_g, float* hi_b,
    float* tmp_r, float* tmp_g, float* tmp_b,
    int32_t width, int32_t height,
    float threshold, float strength, int32_t radius, int32_t threads
) {
    if (!red || !green || !blue || !hi_r || !hi_g || !hi_b || !tmp_r || !tmp_g || !tmp_b) return -1;
    if (width < 4 || height < 4 || radius < 1) return -2;

    const int32_t count = width * height;
    const int simd_level = get_simd_level();
    const int32_t vec_tasks = resolve_threads(threads, count, 32768);

    bm_vec_ctx vc;
    vc.r = red; vc.g = green; vc.b = blue;
    vc.hr = hi_r; vc.hg = hi_g; vc.hb = hi_b;
    vc.count = count;
    vc.p0 = threshold; vc.p1 = 0.0f;
    vc.simd_level = simd_level;
    vc.mode = 0;
    pool_parallel_run(vec_tasks, bm_vec_worker, &vc);

    blur_rgb_separable(hi_r, hi_g, hi_b, tmp_r, tmp_g, tmp_b, hi_r, hi_g, hi_b, width, height, radius, 2, simd_level, threads);

    vc.p0 = strength * 0.65f;
    vc.p1 = strength * 0.008f;
    vc.mode = 1;
    pool_parallel_run(vec_tasks, bm_vec_worker, &vc);
    return 0;
}

/* ---------- UV Filter: Softness + Point-Symmetric Ghost + Veiling Glare + Tint ---------- */

static void uv_blend_scalar(
    float* r, float* g, float* b,
    const float* br, const float* bg, const float* bb,
    int32_t s, int32_t e, float inv_s, float soft
) {
    for (int32_t i = s; i < e; ++i) {
        r[i] = r[i] * inv_s + br[i] * soft;
        g[i] = g[i] * inv_s + bg[i] * soft;
        b[i] = b[i] * inv_s + bb[i] * soft;
    }
}

static void uv_ghost_add_scalar(
    float* r, float* g, float* b,
    const float* gr, const float* gg, const float* gb,
    int32_t s, int32_t e, float kR, float kG, float kB
) {
    for (int32_t i = s; i < e; ++i) {
        r[i] += gr[i] * kR;
        g[i] += gg[i] * kG;
        b[i] += gb[i] * kB;
    }
}

static void uv_glare_tint_scalar(
    float* r, float* g, float* b,
    int32_t s, int32_t e,
    float keep, float veil_r, float veil_g, float veil_b,
    float tR, float tG, float tB
) {
    for (int32_t i = s; i < e; ++i) {
        r[i] = (r[i] * keep + veil_r) * tR;
        g[i] = (g[i] * keep + veil_g) * tG;
        b[i] = (b[i] * keep + veil_b) * tB;
    }
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void uv_blend_avx2(
    float* r, float* g, float* b,
    const float* br, const float* bg, const float* bb,
    int32_t s, int32_t e, float inv_s, float soft
) {
    const __m256 v_inv = _mm256_set1_ps(inv_s), v_s = _mm256_set1_ps(soft);
    int32_t i = s;
    for (; i + 8 <= e; i += 8) {
        _mm256_storeu_ps(r + i, _mm256_fmadd_ps(_mm256_loadu_ps(br + i), v_s, _mm256_mul_ps(_mm256_loadu_ps(r + i), v_inv)));
        _mm256_storeu_ps(g + i, _mm256_fmadd_ps(_mm256_loadu_ps(bg + i), v_s, _mm256_mul_ps(_mm256_loadu_ps(g + i), v_inv)));
        _mm256_storeu_ps(b + i, _mm256_fmadd_ps(_mm256_loadu_ps(bb + i), v_s, _mm256_mul_ps(_mm256_loadu_ps(b + i), v_inv)));
    }
    uv_blend_scalar(r, g, b, br, bg, bb, i, e, inv_s, soft);
}

FUJI_AVX2_TARGET
static void uv_ghost_add_avx2(
    float* r, float* g, float* b,
    const float* gr, const float* gg, const float* gb,
    int32_t s, int32_t e, float kR, float kG, float kB
) {
    const __m256 v_kr = _mm256_set1_ps(kR), v_kg = _mm256_set1_ps(kG), v_kb = _mm256_set1_ps(kB);
    int32_t i = s;
    for (; i + 8 <= e; i += 8) {
        _mm256_storeu_ps(r + i, _mm256_fmadd_ps(_mm256_loadu_ps(gr + i), v_kr, _mm256_loadu_ps(r + i)));
        _mm256_storeu_ps(g + i, _mm256_fmadd_ps(_mm256_loadu_ps(gg + i), v_kg, _mm256_loadu_ps(g + i)));
        _mm256_storeu_ps(b + i, _mm256_fmadd_ps(_mm256_loadu_ps(gb + i), v_kb, _mm256_loadu_ps(b + i)));
    }
    uv_ghost_add_scalar(r, g, b, gr, gg, gb, i, e, kR, kG, kB);
}

FUJI_AVX2_TARGET
static void uv_glare_tint_avx2(
    float* r, float* g, float* b,
    int32_t s, int32_t e,
    float keep, float veil_r, float veil_g, float veil_b,
    float tR, float tG, float tB
) {
    const __m256 vk = _mm256_set1_ps(keep);
    const __m256 vvr = _mm256_set1_ps(veil_r), vvg = _mm256_set1_ps(veil_g), vvb = _mm256_set1_ps(veil_b);
    const __m256 vtr = _mm256_set1_ps(tR), vtg = _mm256_set1_ps(tG), vtb = _mm256_set1_ps(tB);
    int32_t i = s;
    for (; i + 8 <= e; i += 8) {
        _mm256_storeu_ps(r + i, _mm256_mul_ps(_mm256_fmadd_ps(_mm256_loadu_ps(r + i), vk, vvr), vtr));
        _mm256_storeu_ps(g + i, _mm256_mul_ps(_mm256_fmadd_ps(_mm256_loadu_ps(g + i), vk, vvg), vtg));
        _mm256_storeu_ps(b + i, _mm256_mul_ps(_mm256_fmadd_ps(_mm256_loadu_ps(b + i), vk, vvb), vtb));
    }
    uv_glare_tint_scalar(r, g, b, i, e, keep, veil_r, veil_g, veil_b, tR, tG, tB);
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void uv_blend_avx512(
    float* r, float* g, float* b,
    const float* br, const float* bg, const float* bb,
    int32_t s, int32_t e, float inv_s, float soft
) {
    const __m512 v_inv = _mm512_set1_ps(inv_s), v_s = _mm512_set1_ps(soft);
    int32_t i = s;
    for (; i + 16 <= e; i += 16) {
        _mm512_storeu_ps(r + i, _mm512_fmadd_ps(_mm512_loadu_ps(br + i), v_s, _mm512_mul_ps(_mm512_loadu_ps(r + i), v_inv)));
        _mm512_storeu_ps(g + i, _mm512_fmadd_ps(_mm512_loadu_ps(bg + i), v_s, _mm512_mul_ps(_mm512_loadu_ps(g + i), v_inv)));
        _mm512_storeu_ps(b + i, _mm512_fmadd_ps(_mm512_loadu_ps(bb + i), v_s, _mm512_mul_ps(_mm512_loadu_ps(b + i), v_inv)));
    }
    uv_blend_scalar(r, g, b, br, bg, bb, i, e, inv_s, soft);
}

FUJI_AVX512_TARGET
static void uv_ghost_add_avx512(
    float* r, float* g, float* b,
    const float* gr, const float* gg, const float* gb,
    int32_t s, int32_t e, float kR, float kG, float kB
) {
    const __m512 v_kr = _mm512_set1_ps(kR), v_kg = _mm512_set1_ps(kG), v_kb = _mm512_set1_ps(kB);
    int32_t i = s;
    for (; i + 16 <= e; i += 16) {
        _mm512_storeu_ps(r + i, _mm512_fmadd_ps(_mm512_loadu_ps(gr + i), v_kr, _mm512_loadu_ps(r + i)));
        _mm512_storeu_ps(g + i, _mm512_fmadd_ps(_mm512_loadu_ps(gg + i), v_kg, _mm512_loadu_ps(g + i)));
        _mm512_storeu_ps(b + i, _mm512_fmadd_ps(_mm512_loadu_ps(gb + i), v_kb, _mm512_loadu_ps(b + i)));
    }
    uv_ghost_add_scalar(r, g, b, gr, gg, gb, i, e, kR, kG, kB);
}

FUJI_AVX512_TARGET
static void uv_glare_tint_avx512(
    float* r, float* g, float* b,
    int32_t s, int32_t e,
    float keep, float veil_r, float veil_g, float veil_b,
    float tR, float tG, float tB
) {
    const __m512 vk = _mm512_set1_ps(keep);
    const __m512 vvr = _mm512_set1_ps(veil_r), vvg = _mm512_set1_ps(veil_g), vvb = _mm512_set1_ps(veil_b);
    const __m512 vtr = _mm512_set1_ps(tR), vtg = _mm512_set1_ps(tG), vtb = _mm512_set1_ps(tB);
    int32_t i = s;
    for (; i + 16 <= e; i += 16) {
        _mm512_storeu_ps(r + i, _mm512_mul_ps(_mm512_fmadd_ps(_mm512_loadu_ps(r + i), vk, vvr), vtr));
        _mm512_storeu_ps(g + i, _mm512_mul_ps(_mm512_fmadd_ps(_mm512_loadu_ps(g + i), vk, vvg), vtg));
        _mm512_storeu_ps(b + i, _mm512_mul_ps(_mm512_fmadd_ps(_mm512_loadu_ps(b + i), vk, vvb), vtb));
    }
    uv_glare_tint_scalar(r, g, b, i, e, keep, veil_r, veil_g, veil_b, tR, tG, tB);
}
#endif
#endif

typedef struct {
    float *r, *g, *b;
    float *sr, *sg, *sb;
    int32_t width, height, count;
    float f0, f1, f2, f3, f4, f5, f6;
    int simd_level;
    int mode; /* 0=blend, 1=ghost_extract, 2=ghost_add, 3=sum_rgb, 4=glare_tint */
    int any_spec[FUJI_ISP_MAX_THREADS];
    double sum_r[FUJI_ISP_MAX_THREADS];
    double sum_g[FUJI_ISP_MAX_THREADS];
    double sum_b[FUJI_ISP_MAX_THREADS];
} uv_vec_ctx;

#if FUJI_X86_64
FUJI_AVX2_TARGET
static int uv_ghost_extract_avx2(
    const float* r, const float* g, const float* b,
    float* sr, float* sg, float* sb,
    int32_t s, int32_t e, int32_t last
) {
    const float thr = 0.45f;
    const __m256 kr = _mm256_set1_ps(0.2126f), kg = _mm256_set1_ps(0.7152f), kb = _mm256_set1_ps(0.0722f);
    const __m256 v_thr = _mm256_set1_ps(thr), v_zero = _mm256_setzero_ps();
    int found = 0;
    int32_t i = s;
    for (; i + 8 <= e; i += 8) {
        __m256 cr = _mm256_loadu_ps(r + i), cg = _mm256_loadu_ps(g + i), cb = _mm256_loadu_ps(b + i);
        __m256 lum = _mm256_fmadd_ps(kr, cr, _mm256_fmadd_ps(kg, cg, _mm256_mul_ps(kb, cb)));
        int mask = _mm256_movemask_ps(_mm256_cmp_ps(lum, v_thr, _CMP_GT_OQ));
        if (mask == 0) {
            int32_t d0 = last - (i + 7);
            _mm256_storeu_ps(sr + d0, v_zero);
            _mm256_storeu_ps(sg + d0, v_zero);
            _mm256_storeu_ps(sb + d0, v_zero);
            continue;
        }
        for (int32_t k = 0; k < 8; ++k) {
            int32_t idx = i + k;
            int32_t d = last - idx;
            float r0 = r[idx], g0 = g[idx], b0 = b[idx];
            float l0 = 0.2126f * r0 + 0.7152f * g0 + 0.0722f * b0;
            if (l0 > thr) {
                float denom = (l0 > 1e-4f) ? l0 : 1e-4f;
                float ex = (l0 - thr) / denom;
                sr[d] = r0 * ex; sg[d] = g0 * ex; sb[d] = b0 * ex;
                found = 1;
            } else {
                sr[d] = 0.0f; sg[d] = 0.0f; sb[d] = 0.0f;
            }
        }
    }
    for (; i < e; ++i) {
        float cr = r[i], cg = g[i], cb = b[i];
        float lum = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
        int32_t d = last - i;
        if (lum > thr) {
            float denom = (lum > 1e-4f) ? lum : 1e-4f;
            float ex = (lum - thr) / denom;
            sr[d] = cr * ex; sg[d] = cg * ex; sb[d] = cb * ex;
            found = 1;
        } else {
            sr[d] = 0.0f; sg[d] = 0.0f; sb[d] = 0.0f;
        }
    }
    return found;
}
#endif

static void uv_vec_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    uv_vec_ctx* c = (uv_vec_ctx*)vctx;
    int32_t s = (int32_t)(((int64_t)task_idx * (int64_t)c->count) / (int64_t)num_tasks);
    int32_t e = (int32_t)(((int64_t)(task_idx + 1) * (int64_t)c->count) / (int64_t)num_tasks);
    if (c->mode == 0) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
        if (c->simd_level >= FUJI_ISP_SIMD_AVX512) { uv_blend_avx512(c->r, c->g, c->b, c->sr, c->sg, c->sb, s, e, c->f0, c->f1); return; }
#endif
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2)   { uv_blend_avx2(c->r, c->g, c->b, c->sr, c->sg, c->sb, s, e, c->f0, c->f1); return; }
#endif
        uv_blend_scalar(c->r, c->g, c->b, c->sr, c->sg, c->sb, s, e, c->f0, c->f1);
    } else if (c->mode == 1) {
        /* Point-symmetric ghost extract: dst_idx = count - 1 - src_idx (exact for (h-1-y)*w + (w-1-x)!) */
        const int32_t last = c->count - 1;
#if FUJI_X86_64
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
            c->any_spec[task_idx] = uv_ghost_extract_avx2(c->r, c->g, c->b, c->sr, c->sg, c->sb, s, e, last);
            return;
        }
#endif
        const float thr = 0.45f;
        int found = 0;
        for (int32_t i = s; i < e; ++i) {
            float cr = c->r[i], cg = c->g[i], cb = c->b[i];
            float lum = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
            int32_t d = last - i;
            if (lum > thr) {
                float denom = (lum > 1e-4f) ? lum : 1e-4f;
                float ex = (lum - thr) / denom;
                c->sr[d] = cr * ex;
                c->sg[d] = cg * ex;
                c->sb[d] = cb * ex;
                found = 1;
            } else {
                c->sr[d] = 0.0f;
                c->sg[d] = 0.0f;
                c->sb[d] = 0.0f;
            }
        }
        c->any_spec[task_idx] = found;
    } else if (c->mode == 2) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
        if (c->simd_level >= FUJI_ISP_SIMD_AVX512) { uv_ghost_add_avx512(c->r, c->g, c->b, c->sr, c->sg, c->sb, s, e, c->f0, c->f1, c->f2); return; }
#endif
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2)   { uv_ghost_add_avx2(c->r, c->g, c->b, c->sr, c->sg, c->sb, s, e, c->f0, c->f1, c->f2); return; }
#endif
        uv_ghost_add_scalar(c->r, c->g, c->b, c->sr, c->sg, c->sb, s, e, c->f0, c->f1, c->f2);
    } else if (c->mode == 3) {
        double sr = 0.0, sg = 0.0, sb = 0.0;
        for (int32_t i = s; i < e; ++i) {
            sr += (double)c->r[i];
            sg += (double)c->g[i];
            sb += (double)c->b[i];
        }
        c->sum_r[task_idx] = sr;
        c->sum_g[task_idx] = sg;
        c->sum_b[task_idx] = sb;
    } else if (c->mode == 4) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
        if (c->simd_level >= FUJI_ISP_SIMD_AVX512) { uv_glare_tint_avx512(c->r, c->g, c->b, s, e, c->f0, c->f1, c->f2, c->f3, c->f4, c->f5, c->f6); return; }
#endif
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2)   { uv_glare_tint_avx2(c->r, c->g, c->b, s, e, c->f0, c->f1, c->f2, c->f3, c->f4, c->f5, c->f6); return; }
#endif
        uv_glare_tint_scalar(c->r, c->g, c->b, s, e, c->f0, c->f1, c->f2, c->f3, c->f4, c->f5, c->f6);
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_uv_filter_f32(
    float* red, float* green, float* blue,
    float* scratch_r, float* scratch_g, float* scratch_b,
    float* aux_r, float* aux_g, float* aux_b,
    int32_t width, int32_t height,
    float softness, float ghost_intensity, float veiling_glare,
    float tint_r, float tint_g, float tint_b,
    int32_t has_tint, int32_t threads
) {
    if (!red || !green || !blue || !scratch_r || !scratch_g || !scratch_b || !aux_r || !aux_g || !aux_b) return -1;
    if (width < 4 || height < 4) return -2;

    const int32_t count = width * height;
    const int simd_level = get_simd_level();
    const int32_t vec_tasks = resolve_threads(threads, count, 32768);

    uv_vec_ctx vc;
    memset(&vc, 0, sizeof(vc));
    vc.r = red; vc.g = green; vc.b = blue;
    vc.sr = scratch_r; vc.sg = scratch_g; vc.sb = scratch_b;
    vc.width = width; vc.height = height; vc.count = count;
    vc.simd_level = simd_level;

    /* 1. Micro-softness MTF degradation */
    if ((double)softness > 1e-4) {
        int32_t blur_radius = ((double)softness >= 0.25) ? 2 : 1;
        blur_rgb_separable(red, green, blue, aux_r, aux_g, aux_b, scratch_r, scratch_g, scratch_b, width, height, blur_radius, 1, simd_level, threads);
        vc.f0 = 1.0f - softness;
        vc.f1 = softness;
        vc.mode = 0;
        pool_parallel_run(vec_tasks, uv_vec_worker, &vc);
    }

    /* 2. Point-symmetric internal double-reflection chromatic ghosting */
    if ((double)ghost_intensity > 1e-4) {
        vc.mode = 1;
        pool_parallel_run(vec_tasks, uv_vec_worker, &vc);
        int any_spec = 0;
        for (int32_t t = 0; t < vec_tasks; ++t) any_spec |= vc.any_spec[t];
        if (any_spec) {
            int32_t min_dim = (width < height) ? width : height;
            int32_t ghost_radius = clamp_i32(min_dim / 32, 2, 16);
            blur_rgb_separable(scratch_r, scratch_g, scratch_b, aux_r, aux_g, aux_b, scratch_r, scratch_g, scratch_b, width, height, ghost_radius, 1, simd_level, threads);
            float gain = (float)((double)ghost_intensity * 2.4);
            vc.f0 = gain * 0.90f;
            vc.f1 = gain * 1.24f;
            vc.f2 = gain * 1.06f;
            vc.mode = 2;
            pool_parallel_run(vec_tasks, uv_vec_worker, &vc);
        }
    }

    /* 3. Veiling glare / stray-light contrast washout + glass chromatic cast */
    if ((double)veiling_glare > 1e-4 || has_tint) {
        double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0;
        if ((double)veiling_glare > 1e-4) {
            vc.mode = 3;
            pool_parallel_run(vec_tasks, uv_vec_worker, &vc);
            for (int32_t t = 0; t < vec_tasks; ++t) {
                sum_r += vc.sum_r[t];
                sum_g += vc.sum_g[t];
                sum_b += vc.sum_b[t];
            }
        }
        double inv_n = 1.0 / (double)count;
        float keep = 1.0f - 0.28f * veiling_glare;
        if (keep < 0.55f) keep = 0.55f;
        float veil_r = (float)(sum_r * inv_n * (double)veiling_glare * 0.50);
        float veil_g = (float)(sum_g * inv_n * (double)veiling_glare * 0.50);
        float veil_b = (float)(sum_b * inv_n * (double)veiling_glare * 0.50);

        double luma_norm = 0.2126 * (double)tint_r + 0.7152 * (double)tint_g + 0.0722 * (double)tint_b;
        if (luma_norm < 0.1) luma_norm = 0.1;
        float tR = has_tint ? (float)((double)tint_r / luma_norm) : 1.0f;
        float tG = has_tint ? (float)((double)tint_g / luma_norm) : 1.0f;
        float tB = has_tint ? (float)((double)tint_b / luma_norm) : 1.0f;

        vc.f0 = keep;
        vc.f1 = veil_r; vc.f2 = veil_g; vc.f3 = veil_b;
        vc.f4 = tR;     vc.f5 = tG;     vc.f6 = tB;
        vc.mode = 4;
        pool_parallel_run(vec_tasks, uv_vec_worker, &vc);
    }
    return 0;
}

/* ---------- Star Cross-Screen (4/6/8-pt Diffraction Streaks) ---------- */

#define FUJI_STAR_MAX_HOT 2400
#define FUJI_STAR_MAX_RAYS 4
#define FUJI_STAR_MAX_LEN 180

typedef struct {
    int32_t x, y;
    float sr, sg, sb;
} star_hot_px;

typedef struct {
    double dx_step[FUJI_STAR_MAX_RAYS][FUJI_STAR_MAX_LEN + 1];
    double dy_step[FUJI_STAR_MAX_RAYS][FUJI_STAR_MAX_LEN + 1];
    float decay[FUJI_STAR_MAX_LEN + 1];
    star_hot_px hots[FUJI_STAR_MAX_HOT];
    int32_t hot_count;
    int32_t ray_count;
    int32_t max_len;
    int32_t width, height;
    float *r, *g, *b;
    float *acc_r, *acc_g, *acc_b;
    int simd_level;
} star_ctx;

static int32_t star_scan_hot_pixels(
    const float* red, const float* green, const float* blue,
    int32_t width, int32_t height,
    float thr, float gain, int simd_level,
    star_hot_px* out_hots
) {
    int32_t hot_count = 0;
    for (int32_t y = 0; y < height && hot_count < FUJI_STAR_MAX_HOT; ++y) {
        const size_t row = (size_t)y * (size_t)width;
        const float* rr = red + row;
        const float* gg = green + row;
        const float* bb = blue + row;
        int32_t x = 0;

#if FUJI_X86_64
        if (simd_level >= FUJI_ISP_SIMD_SSE2) {
            const __m128 kr = _mm_set1_ps(0.2126f), kg = _mm_set1_ps(0.7152f), kb = _mm_set1_ps(0.0722f);
            const __m128 v_thr = _mm_set1_ps(thr);
            for (; x + 4 <= width && hot_count < FUJI_STAR_MAX_HOT; x += 4) {
                __m128 lum = _mm_add_ps(_mm_add_ps(_mm_mul_ps(kr, _mm_loadu_ps(rr + x)), _mm_mul_ps(kg, _mm_loadu_ps(gg + x))), _mm_mul_ps(kb, _mm_loadu_ps(bb + x)));
                int mask = _mm_movemask_ps(_mm_cmpgt_ps(lum, v_thr));
                if (mask == 0) continue;
                for (int k = 0; k < 4 && hot_count < FUJI_STAR_MAX_HOT; ++k) {
                    if ((mask & (1 << k)) == 0) continue;
                    int32_t px = x + k;
                    if (hot_count > 400 && (((px ^ y) & 1) != 0)) continue;
                    float cr = rr[px], cg = gg[px], cb = bb[px];
                    float l = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
                    if (l <= thr) continue;
                    float denom = (l > 1e-4f) ? l : 1e-4f;
                    float coeff = ((l - thr) / denom) * gain;
                    out_hots[hot_count].x = px;
                    out_hots[hot_count].y = y;
                    out_hots[hot_count].sr = cr * coeff;
                    out_hots[hot_count].sg = cg * coeff;
                    out_hots[hot_count].sb = cb * coeff;
                    hot_count++;
                }
            }
        }
#else
        (void)simd_level;
#endif
        for (; x < width && hot_count < FUJI_STAR_MAX_HOT; ++x) {
            float cr = rr[x], cg = gg[x], cb = bb[x];
            float l = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
            if (l <= thr) continue;
            if (hot_count > 400 && (((x ^ y) & 1) != 0)) continue;
            float denom = (l > 1e-4f) ? l : 1e-4f;
            float coeff = ((l - thr) / denom) * gain;
            out_hots[hot_count].x = x;
            out_hots[hot_count].y = y;
            out_hots[hot_count].sr = cr * coeff;
            out_hots[hot_count].sg = cg * coeff;
            out_hots[hot_count].sb = cb * coeff;
            hot_count++;
        }
    }
    return hot_count;
}

static void star_add_scalar(float* r, float* g, float* b, const float* ar, const float* ag, const float* ab, int32_t s, int32_t e) {
    for (int32_t i = s; i < e; ++i) {
        r[i] += ar[i];
        g[i] += ag[i];
        b[i] += ab[i];
    }
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void star_add_avx2(float* r, float* g, float* b, const float* ar, const float* ag, const float* ab, int32_t s, int32_t e) {
    int32_t i = s;
    for (; i + 8 <= e; i += 8) {
        _mm256_storeu_ps(r + i, _mm256_add_ps(_mm256_loadu_ps(r + i), _mm256_loadu_ps(ar + i)));
        _mm256_storeu_ps(g + i, _mm256_add_ps(_mm256_loadu_ps(g + i), _mm256_loadu_ps(ag + i)));
        _mm256_storeu_ps(b + i, _mm256_add_ps(_mm256_loadu_ps(b + i), _mm256_loadu_ps(ab + i)));
    }
    star_add_scalar(r, g, b, ar, ag, ab, i, e);
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void star_add_avx512(float* r, float* g, float* b, const float* ar, const float* ag, const float* ab, int32_t s, int32_t e) {
    int32_t i = s;
    for (; i + 16 <= e; i += 16) {
        _mm512_storeu_ps(r + i, _mm512_add_ps(_mm512_loadu_ps(r + i), _mm512_loadu_ps(ar + i)));
        _mm512_storeu_ps(g + i, _mm512_add_ps(_mm512_loadu_ps(g + i), _mm512_loadu_ps(ag + i)));
        _mm512_storeu_ps(b + i, _mm512_add_ps(_mm512_loadu_ps(b + i), _mm512_loadu_ps(ab + i)));
    }
    star_add_scalar(r, g, b, ar, ag, ab, i, e);
}
#endif
#endif

static void star_band_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    star_ctx* c = (star_ctx*)vctx;
    const int32_t w = c->width;
    const int32_t h = c->height;
    const int32_t y0 = (int32_t)(((int64_t)task_idx * (int64_t)h) / (int64_t)num_tasks);
    const int32_t y1 = (int32_t)(((int64_t)(task_idx + 1) * (int64_t)h) / (int64_t)num_tasks);
    if (y0 >= y1) return;

    const int32_t start_px = y0 * w;
    const int32_t end_px   = y1 * w;
    const size_t band_bytes = (size_t)(end_px - start_px) * sizeof(float);
    memset(c->acc_r + start_px, 0, band_bytes);
    memset(c->acc_g + start_px, 0, band_bytes);
    memset(c->acc_b + start_px, 0, band_bytes);

    const int32_t max_len = c->max_len;
    const int32_t ray_count = c->ray_count;
    float* ar = c->acc_r;
    float* ag = c->acc_g;
    float* ab = c->acc_b;

    for (int32_t i = 0; i < c->hot_count; ++i) {
        const star_hot_px* hp = &c->hots[i];
        const int32_t hy = hp->y;
        if (hy + max_len + 1 < y0 || hy - max_len - 1 >= y1) continue;
        const int32_t hx = hp->x;
        const float sr = hp->sr, sg = hp->sg, sb = hp->sb;

        const double dhx = (double)hx;
        const double dhy = (double)hy;
        for (int32_t k = 0; k < ray_count; ++k) {
            const double* dxs = c->dx_step[k];
            const double* dys = c->dy_step[k];
            for (int32_t step = 1; step <= max_len; ++step) {
                const float wt = c->decay[step];
                const float wr = sr * wt;
                const float wg = sg * wt;
                const float wb = sb * wt;
                const double dxv = dxs[step];
                const double dyv = dys[step];

                int32_t px1 = (int32_t)floor((dhx + dxv) + 0.5);
                int32_t py1 = (int32_t)floor((dhy + dyv) + 0.5);
                if (px1 >= 0 && px1 < w && py1 >= y0 && py1 < y1) {
                    int32_t d1 = py1 * w + px1;
                    ar[d1] += wr;
                    ag[d1] += wg;
                    ab[d1] += wb;
                }
                int32_t px2 = (int32_t)floor((dhx - dxv) + 0.5);
                int32_t py2 = (int32_t)floor((dhy - dyv) + 0.5);
                if (px2 >= 0 && px2 < w && py2 >= y0 && py2 < y1) {
                    int32_t d2 = py2 * w + px2;
                    ar[d2] += wr;
                    ag[d2] += wg;
                    ab[d2] += wb;
                }
            }
        }
    }

#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
    if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
        star_add_avx512(c->r, c->g, c->b, ar, ag, ab, start_px, end_px);
        return;
    }
#endif
    if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
        star_add_avx2(c->r, c->g, c->b, ar, ag, ab, start_px, end_px);
        return;
    }
#endif
    star_add_scalar(c->r, c->g, c->b, ar, ag, ab, start_px, end_px);
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_star_filter_f32(
    float* red, float* green, float* blue,
    float* acc_r, float* acc_g, float* acc_b,
    int32_t width, int32_t height,
    int32_t points, float strength, float threshold, float length_frac,
    double angle_deg, int32_t threads
) {
    if (!red || !green || !blue || !acc_r || !acc_g || !acc_b) return -1;
    if (width < 4 || height < 4) return -2;

    int32_t clamped_pts = (points == 4 || points == 6 || points == 8) ? points : 4;
    int32_t ray_count = clamped_pts / 2;
    int32_t min_dim = (width < height) ? width : height;
    int32_t max_len = clamp_i32((int32_t)floor((double)min_dim * (double)length_frac + 0.5), 4, FUJI_STAR_MAX_LEN);
    float gain = (float)((double)strength * 0.28 / (double)ray_count);

    star_ctx* c = (star_ctx*)malloc(sizeof(star_ctx));
    if (c == NULL) return -3;
    c->simd_level = get_simd_level();
    c->hot_count = star_scan_hot_pixels(red, green, blue, width, height, threshold, gain, c->simd_level, c->hots);
    if (c->hot_count <= 0) {
        free(c);
        return 0;
    }

    const double base_angle = angle_deg * (FUJI_PI / 180.0);
    const double angle_step = FUJI_PI / (double)ray_count;
    for (int32_t k = 0; k < ray_count; ++k) {
        double dx = cos(base_angle + (double)k * angle_step);
        double dy = sin(base_angle + (double)k * angle_step);
        for (int32_t step = 1; step <= max_len; ++step) {
            c->dx_step[k][step] = dx * (double)step;
            c->dy_step[k][step] = dy * (double)step;
        }
    }
    for (int32_t step = 0; step <= max_len; ++step) {
        double t = (double)step / (double)max_len;
        c->decay[step] = (float)((1.0 - t) * exp(-2.6 * t));
    }

    c->ray_count = ray_count;
    c->max_len   = max_len;
    c->width     = width;
    c->height    = height;
    c->r = red; c->g = green; c->b = blue;
    c->acc_r = acc_r; c->acc_g = acc_g; c->acc_b = acc_b;

    int32_t num_tasks = (c->hot_count >= 32 && height >= 64)
        ? resolve_threads(threads, height, 64)
        : 1;
    pool_parallel_run(num_tasks, star_band_worker, c);

    int32_t hot_count = c->hot_count;
    free(c);
    return hot_count;
}

/* ========================================================================= */
/* Phase 3 Movie Pipeline Kernels:                                           */
/* 1. fuji_isp_pack_movie_tiles_yyuv422_to_y0l2 (RESZ E000 0x131)            */
/* 2. fuji_isp_scale_face_preview_1024x576_to_640x360 (UniResz F000)         */
/* 3. fuji_isp_face_integrals_yyuv422 (Face7C000 4x4 Integral Tables)        */
/* 4. fuji_mve_sample_macroblocks_y0l2 (Mali-V61 Y0L2 Sampler)               */
/* 5. fuji_mve_encode_h264_slice_y0l2 (Mali-V61 H.264 CAVLC + I_PCM)         */
/* ========================================================================= */

static inline uint32_t load_u32_le(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline int32_t ashr6_i32(int32_t v) {
    return (v < 0) ? (int32_t)(~((~(uint32_t)v) >> 6)) : (v >> 6);
}

/* ------------------------------------------------------------------------- */
/* 1. Movie Tile Packer: YYUV422 [Y0,Y1,Cb,Cr] -> 10-bit packed Y0L2         */
/* ------------------------------------------------------------------------- */

static void pack_y0l2_row_1to1_scalar(const uint8_t* s_top, const uint8_t* s_bot, uint8_t* d_row, int32_t pair_start, int32_t pair_count) {
    for (int32_t p = pair_start; p < pair_count; ++p) {
        uint32_t tw = load_u32_le(s_top + (size_t)p * 4u);
        uint32_t bw = load_u32_le(s_bot + (size_t)p * 4u);
        uint32_t cb = (((tw >> 16) & 0xffu) + ((bw >> 16) & 0xffu) + 1u) >> 1;
        uint32_t cr = ((tw >> 24) + (bw >> 24) + 1u) >> 1;
        uint32_t w0 = ((tw & 0xffu) << 2) | (cb << 12) | (((tw >> 8) & 0xffu) << 22);
        uint32_t w1 = ((bw & 0xffu) << 2) | (cr << 12) | (((bw >> 8) & 0xffu) << 22);
        store_u32_le(d_row + (size_t)p * 8u, w0);
        store_u32_le(d_row + (size_t)p * 8u + 4u, w1);
    }
}

#if FUJI_X86_64
static void pack_y0l2_row_1to1_sse2(const uint8_t* s_top, const uint8_t* s_bot, uint8_t* d_row, int32_t pair_count) {
    const __m128i mff = _mm_set1_epi32(0xFF);
    int32_t p = 0;
    for (; p + 4 <= pair_count; p += 4) {
        __m128i vt = _mm_loadu_si128((const __m128i*)(s_top + (size_t)p * 4u));
        __m128i vb = _mm_loadu_si128((const __m128i*)(s_bot + (size_t)p * 4u));
        __m128i vavg = _mm_avg_epu8(vt, vb);

        __m128i y0t = _mm_and_si128(vt, mff);
        __m128i y1t = _mm_and_si128(_mm_srli_epi32(vt, 8), mff);
        __m128i cb  = _mm_and_si128(_mm_srli_epi32(vavg, 16), mff);
        __m128i w0  = _mm_or_si128(_mm_or_si128(_mm_slli_epi32(y0t, 2), _mm_slli_epi32(cb, 12)), _mm_slli_epi32(y1t, 22));

        __m128i y0b = _mm_and_si128(vb, mff);
        __m128i y1b = _mm_and_si128(_mm_srli_epi32(vb, 8), mff);
        __m128i cr  = _mm_srli_epi32(vavg, 24);
        __m128i w1  = _mm_or_si128(_mm_or_si128(_mm_slli_epi32(y0b, 2), _mm_slli_epi32(cr, 12)), _mm_slli_epi32(y1b, 22));

        __m128i lo = _mm_unpacklo_epi32(w0, w1);
        __m128i hi = _mm_unpackhi_epi32(w0, w1);
        _mm_storeu_si128((__m128i*)(d_row + (size_t)p * 8u), lo);
        _mm_storeu_si128((__m128i*)(d_row + (size_t)p * 8u + 16u), hi);
    }
    if (p < pair_count) {
        pack_y0l2_row_1to1_scalar(s_top, s_bot, d_row, p, pair_count);
    }
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void pack_y0l2_row_1to1_avx512(
    const uint8_t* s_top,
    const uint8_t* s_bot,
    uint8_t* d_row,
    int32_t pair_count,
    int use_nt
) {
    const __m512i mff = _mm512_set1_epi32(0xFF);
    const __m512i idx_lo = _mm512_setr_epi32(
        0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23
    );
    const __m512i idx_hi = _mm512_setr_epi32(
        8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31
    );
    const int nt_aligned = use_nt && (((uintptr_t)d_row & 63u) == 0u);
    int32_t p = 0;
    for (; p + 16 <= pair_count; p += 16) {
        __m512i vt = _mm512_loadu_si512((const void*)(s_top + (size_t)p * 4u));
        __m512i vb = _mm512_loadu_si512((const void*)(s_bot + (size_t)p * 4u));
        __m512i vavg = _mm512_avg_epu8(vt, vb);

        __m512i y0t = _mm512_and_si512(vt, mff);
        __m512i y1t = _mm512_and_si512(_mm512_srli_epi32(vt, 8), mff);
        __m512i cb  = _mm512_and_si512(_mm512_srli_epi32(vavg, 16), mff);
        __m512i w0  = _mm512_or_si512(_mm512_or_si512(_mm512_slli_epi32(y0t, 2), _mm512_slli_epi32(cb, 12)), _mm512_slli_epi32(y1t, 22));

        __m512i y0b = _mm512_and_si512(vb, mff);
        __m512i y1b = _mm512_and_si512(_mm512_srli_epi32(vb, 8), mff);
        __m512i cr  = _mm512_srli_epi32(vavg, 24);
        __m512i w1  = _mm512_or_si512(_mm512_or_si512(_mm512_slli_epi32(y0b, 2), _mm512_slli_epi32(cr, 12)), _mm512_slli_epi32(y1b, 22));

        __m512i o0 = _mm512_permutex2var_epi32(w0, idx_lo, w1);
        __m512i o1 = _mm512_permutex2var_epi32(w0, idx_hi, w1);
        if (nt_aligned) {
            _mm512_stream_si512((__m512i*)(d_row + (size_t)p * 8u), o0);
            _mm512_stream_si512((__m512i*)(d_row + (size_t)p * 8u + 64u), o1);
        } else {
            _mm512_storeu_si512((void*)(d_row + (size_t)p * 8u), o0);
            _mm512_storeu_si512((void*)(d_row + (size_t)p * 8u + 64u), o1);
        }
    }
    if (p < pair_count) {
        pack_y0l2_row_1to1_scalar(s_top, s_bot, d_row, p, pair_count);
    }
}
#endif

FUJI_AVX2_TARGET
static void pack_y0l2_row_1to1_avx2_nt(
    const uint8_t* s_top,
    const uint8_t* s_bot,
    uint8_t* d_row,
    int32_t pair_count,
    int use_nt
) {
    const __m256i mff = _mm256_set1_epi32(0xFF);
    const int nt_aligned = use_nt && (((uintptr_t)d_row & 31u) == 0u);
    int32_t p = 0;
    for (; p + 8 <= pair_count; p += 8) {
        __m256i vt = _mm256_loadu_si256((const __m256i*)(s_top + (size_t)p * 4u));
        __m256i vb = _mm256_loadu_si256((const __m256i*)(s_bot + (size_t)p * 4u));
        __m256i vavg = _mm256_avg_epu8(vt, vb);

        __m256i y0t = _mm256_and_si256(vt, mff);
        __m256i y1t = _mm256_and_si256(_mm256_srli_epi32(vt, 8), mff);
        __m256i cb  = _mm256_and_si256(_mm256_srli_epi32(vavg, 16), mff);
        __m256i w0  = _mm256_or_si256(_mm256_or_si256(_mm256_slli_epi32(y0t, 2), _mm256_slli_epi32(cb, 12)), _mm256_slli_epi32(y1t, 22));

        __m256i y0b = _mm256_and_si256(vb, mff);
        __m256i y1b = _mm256_and_si256(_mm256_srli_epi32(vb, 8), mff);
        __m256i cr  = _mm256_srli_epi32(vavg, 24);
        __m256i w1  = _mm256_or_si256(_mm256_or_si256(_mm256_slli_epi32(y0b, 2), _mm256_slli_epi32(cr, 12)), _mm256_slli_epi32(y1b, 22));

        __m256i lo = _mm256_unpacklo_epi32(w0, w1);
        __m256i hi = _mm256_unpackhi_epi32(w0, w1);
        __m256i o0 = _mm256_permute2x128_si256(lo, hi, 0x20);
        __m256i o1 = _mm256_permute2x128_si256(lo, hi, 0x31);
        if (nt_aligned) {
            _mm256_stream_si256((__m256i*)(d_row + (size_t)p * 8u), o0);
            _mm256_stream_si256((__m256i*)(d_row + (size_t)p * 8u + 32u), o1);
        } else {
            _mm256_storeu_si256((__m256i*)(d_row + (size_t)p * 8u), o0);
            _mm256_storeu_si256((__m256i*)(d_row + (size_t)p * 8u + 32u), o1);
        }
    }
    if (p < pair_count) {
        pack_y0l2_row_1to1_scalar(s_top, s_bot, d_row, p, pair_count);
    }
}

/* Zero-gather AVX2 scaled YYUV422 -> Y0L2 packer: processes 2 groups = 8 pairs = 64 output bytes/iter */
FUJI_AVX2_TARGET
static void pack_y0l2_row_scaled_avx2(
    const uint8_t* s_top,
    const uint8_t* s_bot,
    uint8_t* d_row,
    const int32_t* grp_base,
    const uint8_t* grp_shuf,
    int32_t num_groups,
    int same_row
) {
    int32_t g = 0;
    if (same_row) {
        for (; g + 2 <= num_groups; g += 2) {
            __m128i t0 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g]));
            __m128i t1 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g + 1]));
            __m256i t256 = _mm256_inserti128_si256(_mm256_castsi128_si256(t0), t1, 1);
            __m256i shuf = _mm256_loadu_si256((const __m256i*)(grp_shuf + (size_t)g * 16u));
            __m256i ts = _mm256_shuffle_epi8(t256, shuf);
            __m128i t_lo = _mm256_castsi256_si128(ts);
            __m128i t_hi = _mm256_extracti128_si256(ts, 1);
            __m128i y01 = _mm_unpacklo_epi32(t_lo, t_hi);
            __m128i cbcr = _mm_unpackhi_epi32(t_lo, t_hi);
            __m256i y0 = _mm256_cvtepu8_epi32(y01);
            __m256i y1 = _mm256_cvtepu8_epi32(_mm_srli_si128(y01, 8));
            __m256i cb = _mm256_cvtepu8_epi32(cbcr);
            __m256i cr = _mm256_cvtepu8_epi32(_mm_srli_si128(cbcr, 8));
            __m256i ybase = _mm256_or_si256(_mm256_slli_epi32(y0, 2), _mm256_slli_epi32(y1, 22));
            __m256i w0 = _mm256_or_si256(ybase, _mm256_slli_epi32(cb, 12));
            __m256i w1 = _mm256_or_si256(ybase, _mm256_slli_epi32(cr, 12));
            __m256i lo = _mm256_unpacklo_epi32(w0, w1);
            __m256i hi = _mm256_unpackhi_epi32(w0, w1);
            __m256i o0 = _mm256_permute2x128_si256(lo, hi, 0x20);
            __m256i o1 = _mm256_permute2x128_si256(lo, hi, 0x31);
            _mm256_storeu_si256((__m256i*)(d_row + (size_t)g * 32u), o0);
            _mm256_storeu_si256((__m256i*)(d_row + (size_t)g * 32u + 32u), o1);
        }
    } else {
        for (; g + 2 <= num_groups; g += 2) {
            __m128i t0 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g]));
            __m128i t1 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g + 1]));
            __m128i b0 = _mm_loadu_si128((const __m128i*)(s_bot + grp_base[g]));
            __m128i b1 = _mm_loadu_si128((const __m128i*)(s_bot + grp_base[g + 1]));
            __m256i t256 = _mm256_inserti128_si256(_mm256_castsi128_si256(t0), t1, 1);
            __m256i b256 = _mm256_inserti128_si256(_mm256_castsi128_si256(b0), b1, 1);
            __m256i shuf = _mm256_loadu_si256((const __m256i*)(grp_shuf + (size_t)g * 16u));
            __m256i ts = _mm256_shuffle_epi8(t256, shuf);
            __m256i bs = _mm256_shuffle_epi8(b256, shuf);
            __m256i ca = _mm256_avg_epu8(ts, bs);
            __m128i t_lo = _mm256_castsi256_si128(ts);
            __m128i t_hi = _mm256_extracti128_si256(ts, 1);
            __m128i b_lo = _mm256_castsi256_si128(bs);
            __m128i b_hi = _mm256_extracti128_si256(bs, 1);
            __m128i c_lo = _mm256_castsi256_si128(ca);
            __m128i c_hi = _mm256_extracti128_si256(ca, 1);
            __m128i y01t = _mm_unpacklo_epi32(t_lo, t_hi);
            __m128i y01b = _mm_unpacklo_epi32(b_lo, b_hi);
            __m128i cbcr = _mm_unpackhi_epi32(c_lo, c_hi);
            __m256i y0t = _mm256_cvtepu8_epi32(y01t);
            __m256i y1t = _mm256_cvtepu8_epi32(_mm_srli_si128(y01t, 8));
            __m256i y0b = _mm256_cvtepu8_epi32(y01b);
            __m256i y1b = _mm256_cvtepu8_epi32(_mm_srli_si128(y01b, 8));
            __m256i cb = _mm256_cvtepu8_epi32(cbcr);
            __m256i cr = _mm256_cvtepu8_epi32(_mm_srli_si128(cbcr, 8));
            __m256i w0 = _mm256_or_si256(
                _mm256_slli_epi32(y0t, 2),
                _mm256_or_si256(_mm256_slli_epi32(cb, 12), _mm256_slli_epi32(y1t, 22))
            );
            __m256i w1 = _mm256_or_si256(
                _mm256_slli_epi32(y0b, 2),
                _mm256_or_si256(_mm256_slli_epi32(cr, 12), _mm256_slli_epi32(y1b, 22))
            );
            __m256i lo = _mm256_unpacklo_epi32(w0, w1);
            __m256i hi = _mm256_unpackhi_epi32(w0, w1);
            __m256i o0 = _mm256_permute2x128_si256(lo, hi, 0x20);
            __m256i o1 = _mm256_permute2x128_si256(lo, hi, 0x31);
            _mm256_storeu_si256((__m256i*)(d_row + (size_t)g * 32u), o0);
            _mm256_storeu_si256((__m256i*)(d_row + (size_t)g * 32u + 32u), o1);
        }
    }
    if (g < num_groups) {
        /* 1 remaining group (4 pairs = 32 bytes) */
        __m128i t0 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g]));
        __m128i shuf = _mm_loadu_si128((const __m128i*)(grp_shuf + (size_t)g * 16u));
        __m128i ts = _mm_shuffle_epi8(t0, shuf);
        __m128i bs = same_row ? ts : _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(s_bot + grp_base[g])), shuf);
        __m128i ca = same_row ? ts : _mm_avg_epu8(ts, bs);
        __m128i y0t = _mm_cvtepu8_epi32(ts);
        __m128i y1t = _mm_cvtepu8_epi32(_mm_srli_si128(ts, 4));
        __m128i y0b = _mm_cvtepu8_epi32(bs);
        __m128i y1b = _mm_cvtepu8_epi32(_mm_srli_si128(bs, 4));
        __m128i cb = _mm_cvtepu8_epi32(_mm_srli_si128(ca, 8));
        __m128i cr = _mm_cvtepu8_epi32(_mm_srli_si128(ca, 12));
        __m128i w0 = _mm_or_si128(_mm_slli_epi32(y0t, 2), _mm_or_si128(_mm_slli_epi32(cb, 12), _mm_slli_epi32(y1t, 22)));
        __m128i w1 = _mm_or_si128(_mm_slli_epi32(y0b, 2), _mm_or_si128(_mm_slli_epi32(cr, 12), _mm_slli_epi32(y1b, 22)));
        _mm_storeu_si128((__m128i*)(d_row + (size_t)g * 32u), _mm_unpacklo_epi32(w0, w1));
        _mm_storeu_si128((__m128i*)(d_row + (size_t)g * 32u + 16u), _mm_unpackhi_epi32(w0, w1));
    }
}

#if FUJI_HAS_AVX512_TARGET
/* Zero-gather AVX-512BW scaled YYUV422 -> Y0L2 packer: processes 4 groups = 16 pairs = 128 output bytes/iter */
FUJI_AVX512_TARGET
static void pack_y0l2_row_scaled_avx512(
    const uint8_t* s_top,
    const uint8_t* s_bot,
    uint8_t* d_row,
    const int32_t* grp_base,
    const uint8_t* grp_shuf,
    int32_t num_groups,
    int same_row
) {
    const __m512i idx_y0 = _mm512_setr_epi32(0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15);
    const __m512i idx_lo = _mm512_setr_epi32(0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
    const __m512i idx_hi = _mm512_setr_epi32(8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
    int32_t g = 0;
    if (same_row) {
        for (; g + 4 <= num_groups; g += 4) {
            __m128i t0 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g]));
            __m128i t1 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g + 1]));
            __m128i t2 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g + 2]));
            __m128i t3 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g + 3]));
            __m256i t01 = _mm256_inserti128_si256(_mm256_castsi128_si256(t0), t1, 1);
            __m256i t23 = _mm256_inserti128_si256(_mm256_castsi128_si256(t2), t3, 1);
            __m512i t512 = _mm512_inserti64x4(_mm512_castsi256_si512(t01), t23, 1);
            __m512i shuf = _mm512_loadu_si512((const void*)(grp_shuf + (size_t)g * 16u));
            __m512i ts = _mm512_permutexvar_epi32(idx_y0, _mm512_shuffle_epi8(t512, shuf));
            /* ts lanes: [0..15]=y0, [16..31]=y1, [32..47]=cb, [48..63]=cr */
            __m512i y0 = _mm512_cvtepu8_epi32(_mm512_castsi512_si128(ts));
            __m512i y1 = _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(ts, 1));
            __m512i cb = _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(ts, 2));
            __m512i cr = _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(ts, 3));
            __m512i ybase = _mm512_or_si512(_mm512_slli_epi32(y0, 2), _mm512_slli_epi32(y1, 22));
            __m512i w0 = _mm512_or_si512(ybase, _mm512_slli_epi32(cb, 12));
            __m512i w1 = _mm512_or_si512(ybase, _mm512_slli_epi32(cr, 12));
            __m512i o0 = _mm512_permutex2var_epi32(w0, idx_lo, w1);
            __m512i o1 = _mm512_permutex2var_epi32(w0, idx_hi, w1);
            _mm512_storeu_si512((void*)(d_row + (size_t)g * 32u), o0);
            _mm512_storeu_si512((void*)(d_row + (size_t)g * 32u + 64u), o1);
        }
    } else {
        for (; g + 4 <= num_groups; g += 4) {
            __m128i t0 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g]));
            __m128i t1 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g + 1]));
            __m128i t2 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g + 2]));
            __m128i t3 = _mm_loadu_si128((const __m128i*)(s_top + grp_base[g + 3]));
            __m128i b0 = _mm_loadu_si128((const __m128i*)(s_bot + grp_base[g]));
            __m128i b1 = _mm_loadu_si128((const __m128i*)(s_bot + grp_base[g + 1]));
            __m128i b2 = _mm_loadu_si128((const __m128i*)(s_bot + grp_base[g + 2]));
            __m128i b3 = _mm_loadu_si128((const __m128i*)(s_bot + grp_base[g + 3]));
            __m512i t512 = _mm512_inserti64x4(
                _mm512_castsi256_si512(_mm256_inserti128_si256(_mm256_castsi128_si256(t0), t1, 1)),
                _mm256_inserti128_si256(_mm256_castsi128_si256(t2), t3, 1), 1);
            __m512i b512 = _mm512_inserti64x4(
                _mm512_castsi256_si512(_mm256_inserti128_si256(_mm256_castsi128_si256(b0), b1, 1)),
                _mm256_inserti128_si256(_mm256_castsi128_si256(b2), b3, 1), 1);
            __m512i shuf = _mm512_loadu_si512((const void*)(grp_shuf + (size_t)g * 16u));
            __m512i ts_raw = _mm512_shuffle_epi8(t512, shuf);
            __m512i bs_raw = _mm512_shuffle_epi8(b512, shuf);
            __m512i ca_raw = _mm512_avg_epu8(ts_raw, bs_raw);
            __m512i ts = _mm512_permutexvar_epi32(idx_y0, ts_raw);
            __m512i bs = _mm512_permutexvar_epi32(idx_y0, bs_raw);
            __m512i ca = _mm512_permutexvar_epi32(idx_y0, ca_raw);
            __m512i y0t = _mm512_cvtepu8_epi32(_mm512_castsi512_si128(ts));
            __m512i y1t = _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(ts, 1));
            __m512i y0b = _mm512_cvtepu8_epi32(_mm512_castsi512_si128(bs));
            __m512i y1b = _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(bs, 1));
            __m512i cb = _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(ca, 2));
            __m512i cr = _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(ca, 3));
            __m512i w0 = _mm512_or_si512(
                _mm512_slli_epi32(y0t, 2),
                _mm512_or_si512(_mm512_slli_epi32(cb, 12), _mm512_slli_epi32(y1t, 22))
            );
            __m512i w1 = _mm512_or_si512(
                _mm512_slli_epi32(y0b, 2),
                _mm512_or_si512(_mm512_slli_epi32(cr, 12), _mm512_slli_epi32(y1b, 22))
            );
            __m512i o0 = _mm512_permutex2var_epi32(w0, idx_lo, w1);
            __m512i o1 = _mm512_permutex2var_epi32(w0, idx_hi, w1);
            _mm512_storeu_si512((void*)(d_row + (size_t)g * 32u), o0);
            _mm512_storeu_si512((void*)(d_row + (size_t)g * 32u + 64u), o1);
        }
    }
    if (g < num_groups) {
        pack_y0l2_row_scaled_avx2(s_top, s_bot, d_row + (size_t)g * 32u,
                                  grp_base + g, grp_shuf + (size_t)g * 16u,
                                  num_groups - g, same_row);
    }
}
#endif
#endif

typedef struct {
    const uint8_t* src;
    uint8_t* dst;
    int32_t src_stride;
    int32_t dst_stride;
    int32_t crop_x;
    int32_t crop_w;
    int32_t crop_h;
    int32_t width;
    int32_t height;
    int32_t pair_count;
    int32_t one_to_one_x;
    int32_t simd_level;
    int32_t use_nt;
    const int32_t* x0_off;
    const int32_t* x1_off;
    const int32_t* ch_off;
    const int32_t* grp_base;
    const uint8_t* grp_shuf;
    int32_t num_groups;
} pack_y0l2_ctx;

static void pack_y0l2_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const pack_y0l2_ctx* c = (const pack_y0l2_ctx*)vctx;
    const int32_t total_rows = (c->height + 1) >> 1;
    const int32_t ry0 = (int32_t)(((int64_t)task_idx * total_rows) / num_tasks);
    const int32_t ry1 = (int32_t)(((int64_t)(task_idx + 1) * total_rows) / num_tasks);
    if (ry0 >= ry1) return;

    const int64_t h_long = c->height;
    const int64_t ch_long = c->crop_h;
    const size_t src_stride = (size_t)c->src_stride;
    const size_t dst_stride = (size_t)c->dst_stride;

    if (c->one_to_one_x) {
        const size_t crop_byte_off = (size_t)(c->crop_x << 1);
        const size_t tile_row_bytes = (size_t)c->pair_count * 8u;
        const int use_nt = c->use_nt;
        int32_t prev_top_y = -1;
        int32_t prev_bot_y = -1;
        uint8_t* prev_d_row = NULL;
        for (int32_t ry = ry0; ry < ry1; ++ry) {
            int32_t dy = ry << 1;
            int32_t dy1 = (dy + 1 < c->height) ? (dy + 1) : (c->height - 1);
            int32_t top_y = (int32_t)(((int64_t)dy * ch_long) / h_long);
            int32_t bot_y = (int32_t)(((int64_t)dy1 * ch_long) / h_long);
            uint8_t* d_row = c->dst + (size_t)ry * dst_stride;
            if (!use_nt && top_y == prev_top_y && bot_y == prev_bot_y && prev_d_row != NULL) {
                memcpy(d_row, prev_d_row, tile_row_bytes);
                continue;
            }
            const uint8_t* s_top = c->src + (size_t)top_y * src_stride + crop_byte_off;
            const uint8_t* s_bot = c->src + (size_t)bot_y * src_stride + crop_byte_off;
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
            if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                pack_y0l2_row_1to1_avx512(s_top, s_bot, d_row, c->pair_count, use_nt);
            } else
#endif
            if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                pack_y0l2_row_1to1_avx2_nt(s_top, s_bot, d_row, c->pair_count, use_nt);
            } else if (c->simd_level >= FUJI_ISP_SIMD_SSE2) {
                pack_y0l2_row_1to1_sse2(s_top, s_bot, d_row, c->pair_count);
            } else {
                pack_y0l2_row_1to1_scalar(s_top, s_bot, d_row, 0, c->pair_count);
            }
#else
            (void)use_nt;
            pack_y0l2_row_1to1_scalar(s_top, s_bot, d_row, 0, c->pair_count);
#endif
            prev_top_y = top_y;
            prev_bot_y = bot_y;
            prev_d_row = d_row;
        }
#if FUJI_X86_64
        if (use_nt && c->simd_level >= FUJI_ISP_SIMD_AVX2) {
            _mm_sfence();
        }
#endif
        return;
    }

    const int32_t* x0_off = c->x0_off;
    const int32_t* x1_off = c->x1_off;
    const int32_t* ch_off = c->ch_off;
    const int32_t pair_count = c->pair_count;
    const size_t tile_row_bytes = (size_t)pair_count * 8u;
    const int32_t simd_pairs = c->num_groups * 4;
    int32_t prev_top_y = -1;
    int32_t prev_bot_y = -1;
    uint8_t* prev_d_row = NULL;
    for (int32_t ry = ry0; ry < ry1; ++ry) {
        int32_t dy = ry << 1;
        int32_t dy1 = (dy + 1 < c->height) ? (dy + 1) : (c->height - 1);
        int32_t top_y = (int32_t)(((int64_t)dy * ch_long) / h_long);
        int32_t bot_y = (int32_t)(((int64_t)dy1 * ch_long) / h_long);
        uint8_t* d_row = c->dst + (size_t)ry * dst_stride;
        if (top_y == prev_top_y && bot_y == prev_bot_y && prev_d_row != NULL) {
            memcpy(d_row, prev_d_row, tile_row_bytes);
            continue;
        }
        const uint8_t* s_top = c->src + (size_t)top_y * src_stride;
        const uint8_t* s_bot = c->src + (size_t)bot_y * src_stride;
        const int same_row = (top_y == bot_y);
        int32_t p_start = 0;
#if FUJI_X86_64
        if (c->num_groups > 0 && c->simd_level >= FUJI_ISP_SIMD_AVX2) {
#if FUJI_HAS_AVX512_TARGET
            if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                pack_y0l2_row_scaled_avx512(s_top, s_bot, d_row, c->grp_base, c->grp_shuf, c->num_groups, same_row);
            } else
#endif
            {
                pack_y0l2_row_scaled_avx2(s_top, s_bot, d_row, c->grp_base, c->grp_shuf, c->num_groups, same_row);
            }
            p_start = simd_pairs;
        }
#endif
        if (same_row) {
            for (int32_t p = p_start; p < pair_count; ++p) {
                int32_t ch = ch_off[p];
                uint32_t y0v = s_top[x0_off[p]];
                uint32_t y1v = s_top[x1_off[p]];
                uint32_t cb  = s_top[ch];
                uint32_t cr  = s_top[ch + 1];
                uint32_t y_base = (y0v << 2) | (y1v << 22);
                store_u32_le(d_row + (size_t)p * 8u, y_base | (cb << 12));
                store_u32_le(d_row + (size_t)p * 8u + 4u, y_base | (cr << 12));
            }
        } else {
            for (int32_t p = p_start; p < pair_count; ++p) {
                int32_t y0i = x0_off[p];
                int32_t y1i = x1_off[p];
                int32_t ch  = ch_off[p];
                uint32_t cb = ((uint32_t)s_top[ch] + (uint32_t)s_bot[ch] + 1u) >> 1;
                uint32_t cr = ((uint32_t)s_top[ch + 1] + (uint32_t)s_bot[ch + 1] + 1u) >> 1;
                uint32_t w0 = ((uint32_t)s_top[y0i] << 2) | (cb << 12) | ((uint32_t)s_top[y1i] << 22);
                uint32_t w1 = ((uint32_t)s_bot[y0i] << 2) | (cr << 12) | ((uint32_t)s_bot[y1i] << 22);
                store_u32_le(d_row + (size_t)p * 8u, w0);
                store_u32_le(d_row + (size_t)p * 8u + 4u, w1);
            }
        }
        prev_top_y = top_y;
        prev_bot_y = bot_y;
        prev_d_row = d_row;
    }
}

typedef struct {
    int32_t valid;
    int32_t crop_x;
    int32_t crop_w;
    int32_t width;
    int32_t src_stride;
    int32_t simd_level;
    int32_t num_groups;
    int32_t x0_off[2048];
    int32_t x1_off[2048];
    int32_t ch_off[2048];
    int32_t grp_base[512];
    uint8_t grp_shuf[512 * 16];
} pack_y0l2_plan_cache_t;

#if defined(__GNUC__) || defined(__clang__)
static __thread pack_y0l2_plan_cache_t tls_pack_y0l2_plan;
#define FUJI_HAS_Y0L2_TLS_PLAN 1
#else
#define FUJI_HAS_Y0L2_TLS_PLAN 0
#endif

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
) {
    if (!src || !dst || width < 1 || height < 1 || crop_w < 1 || crop_h < 1 || crop_x < 0) return -1;
    int32_t pair_count = (width + 1) >> 1;
    int32_t tile_row_bytes = pair_count * 8;
    int32_t src_row_bytes = ((crop_x + crop_w + 1) & ~1) * 2;
    if (src_stride < src_row_bytes || dst_stride < tile_row_bytes) return -2;

    const int32_t simd_level = get_simd_level();
    int32_t one_to_one_x = (crop_w == width) && ((crop_x & 1) == 0) && ((width & 1) == 0);
    const int32_t* x0_off = NULL;
    const int32_t* x1_off = NULL;
    const int32_t* ch_off = NULL;
    const int32_t* grp_base = NULL;
    const uint8_t* grp_shuf = NULL;
    int32_t num_groups = 0;
    int32_t* heap_buf = NULL;
    if (!one_to_one_x) {
#if FUJI_HAS_Y0L2_TLS_PLAN
        if (pair_count <= 2048) {
            pack_y0l2_plan_cache_t* plan = &tls_pack_y0l2_plan;
            if (!plan->valid || plan->crop_x != crop_x || plan->crop_w != crop_w ||
                plan->width != width || plan->src_stride != src_stride || plan->simd_level != simd_level) {
                int64_t w_long = width;
                int64_t cw_long = crop_w;
                for (int32_t p = 0; p < pair_count; ++p) {
                    int32_t dx = p << 1;
                    int32_t dx1 = (dx + 1 < width) ? (dx + 1) : (width - 1);
                    int32_t x0 = crop_x + (int32_t)(((int64_t)dx * cw_long) / w_long);
                    int32_t x1 = crop_x + (int32_t)(((int64_t)dx1 * cw_long) / w_long);
                    plan->x0_off[p] = ((x0 & ~1) << 1) + (x0 & 1);
                    plan->x1_off[p] = ((x1 & ~1) << 1) + (x1 & 1);
                    plan->ch_off[p] = ((x0 & ~1) << 1) + 2;
                }
                plan->num_groups = 0;
                int32_t cand_groups = pair_count >> 2;
                if (cand_groups > 0 && cand_groups <= 512 && simd_level >= FUJI_ISP_SIMD_AVX2) {
                    int all_fit = 1;
                    int32_t valid_groups = 0;
                    for (int32_t g = 0; g < cand_groups; ++g) {
                        int32_t p0 = g << 2;
                        int32_t mn = plan->x0_off[p0];
                        int32_t mx = plan->ch_off[p0] + 1;
                        for (int32_t k = 0; k < 4; ++k) {
                            int32_t a = plan->x0_off[p0 + k];
                            int32_t b = plan->x1_off[p0 + k];
                            int32_t c0 = plan->ch_off[p0 + k];
                            int32_t c1 = c0 + 1;
                            if (a < mn) mn = a;
                            if (b < mn) mn = b;
                            if (c0 < mn) mn = c0;
                            if (a > mx) mx = a;
                            if (b > mx) mx = b;
                            if (c1 > mx) mx = c1;
                        }
                        if (mx - mn > 15 || mn + 16 > src_stride) {
                            if (g + 4 < cand_groups) all_fit = 0;
                            break;
                        }
                        plan->grp_base[g] = mn;
                        uint8_t* m = plan->grp_shuf + (size_t)g * 16u;
                        for (int32_t k = 0; k < 4; ++k) {
                            m[k]      = (uint8_t)(plan->x0_off[p0 + k] - mn);
                            m[4 + k]  = (uint8_t)(plan->x1_off[p0 + k] - mn);
                            m[8 + k]  = (uint8_t)(plan->ch_off[p0 + k] - mn);
                            m[12 + k] = (uint8_t)(plan->ch_off[p0 + k] + 1 - mn);
                        }
                        valid_groups = g + 1;
                    }
                    if (all_fit && valid_groups > 0) {
                        plan->num_groups = valid_groups;
                    }
                }
                plan->crop_x = crop_x;
                plan->crop_w = crop_w;
                plan->width = width;
                plan->src_stride = src_stride;
                plan->simd_level = simd_level;
                plan->valid = 1;
            }
            x0_off = plan->x0_off;
            x1_off = plan->x1_off;
            ch_off = plan->ch_off;
            num_groups = plan->num_groups;
            if (num_groups > 0) {
                grp_base = plan->grp_base;
                grp_shuf = plan->grp_shuf;
            }
        } else
#endif
        {
            heap_buf = (int32_t*)malloc((size_t)pair_count * 3u * sizeof(int32_t));
            if (!heap_buf) return -3;
            int32_t* hx0 = heap_buf;
            int32_t* hx1 = heap_buf + pair_count;
            int32_t* hch = heap_buf + pair_count * 2;
            int64_t w_long = width;
            int64_t cw_long = crop_w;
            for (int32_t p = 0; p < pair_count; ++p) {
                int32_t dx = p << 1;
                int32_t dx1 = (dx + 1 < width) ? (dx + 1) : (width - 1);
                int32_t x0 = crop_x + (int32_t)(((int64_t)dx * cw_long) / w_long);
                int32_t x1 = crop_x + (int32_t)(((int64_t)dx1 * cw_long) / w_long);
                hx0[p] = ((x0 & ~1) << 1) + (x0 & 1);
                hx1[p] = ((x1 & ~1) << 1) + (x1 & 1);
                hch[p] = ((x0 & ~1) << 1) + 2;
            }
            x0_off = hx0;
            x1_off = hx1;
            ch_off = hch;
        }
    }

    pack_y0l2_ctx ctx;
    ctx.src = src;
    ctx.dst = dst;
    ctx.src_stride = src_stride;
    ctx.dst_stride = dst_stride;
    ctx.crop_x = crop_x;
    ctx.crop_w = crop_w;
    ctx.crop_h = crop_h;
    ctx.width = width;
    ctx.height = height;
    ctx.pair_count = pair_count;
    ctx.one_to_one_x = one_to_one_x;
    ctx.simd_level = simd_level;
    ctx.x0_off = x0_off;
    ctx.x1_off = x1_off;
    ctx.ch_off = ch_off;
    ctx.grp_base = grp_base;
    ctx.grp_shuf = grp_shuf;
    ctx.num_groups = num_groups;

    int32_t tile_rows = (height + 1) >> 1;
    /* Only use NT stores when output exceeds L3 cache (>= 16 MiB); keep 1080p/4K VPU tiles hot in L3! */
    ctx.use_nt = ((int64_t)tile_rows * (int64_t)tile_row_bytes >= 16777216LL) ? 1 : 0;
    /* Cap default 1080p (<=540 tile rows) to 4 threads to avoid 8-core AVX-512 turbo throttling & spin overhead. */
    int32_t req_t = (threads == 0 && tile_rows <= 540) ? 4 : threads;
    int32_t ntasks = resolve_threads(req_t, tile_rows, 64);
    pool_parallel_run(ntasks, pack_y0l2_worker, &ctx);

    free(heap_buf);
    return 0;
}

typedef struct {
    const uint8_t* src;
    uint8_t* dst;
    int32_t src_h;
    int32_t src_stride;
    int32_t dst_stride;
    int32_t frame_height;
    int32_t first_row;
    int32_t max_active_row;
    int32_t tile_pairs;
    int32_t pair_count;
    int32_t one_to_one_yyuv;
    int32_t ch_step;
    int32_t simd_level;
    int32_t use_nt;
    const int32_t* x0_off;
    const int32_t* x1_off;
    const int32_t* ch_off;
    const int32_t* grp_base;
    const uint8_t* grp_shuf;
    int32_t num_groups;
} pack_recc_strip_ctx;

static void pack_recc_strip_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const pack_recc_strip_ctx* c = (const pack_recc_strip_ctx*)vctx;
    const int32_t ry0 = (int32_t)(((int64_t)task_idx * c->tile_pairs) / num_tasks);
    const int32_t ry1 = (int32_t)(((int64_t)(task_idx + 1) * c->tile_pairs) / num_tasks);
    if (ry0 >= ry1) return;

    const int64_t sh_long = c->src_h;
    const int64_t fh_long = c->frame_height;
    const size_t src_stride = (size_t)c->src_stride;
    const size_t dst_stride = (size_t)c->dst_stride;
    const int32_t first_row = c->first_row;
    const int32_t max_active = c->max_active_row;
    const int32_t pair_count = c->pair_count;
    const size_t tile_row_bytes = (size_t)pair_count * 8u;

    if (c->one_to_one_yyuv) {
        const int use_nt = c->use_nt;
        int32_t prev_top_y = -1;
        int32_t prev_bot_y = -1;
        uint8_t* prev_d_row = NULL;
        for (int32_t ry = ry0; ry < ry1; ++ry) {
            int32_t y0 = first_row + (ry << 1);
            int32_t y1 = y0 + 1;
            if (y0 > max_active) y0 = max_active;
            if (y1 > max_active) y1 = max_active;
            int32_t top_y = (int32_t)(((int64_t)y0 * sh_long) / fh_long);
            int32_t bot_y = (int32_t)(((int64_t)y1 * sh_long) / fh_long);
            uint8_t* d_row = c->dst + (size_t)ry * dst_stride;
            if (!use_nt && top_y == prev_top_y && bot_y == prev_bot_y && prev_d_row != NULL) {
                memcpy(d_row, prev_d_row, tile_row_bytes);
                continue;
            }
            const uint8_t* s_top = c->src + (size_t)top_y * src_stride;
            const uint8_t* s_bot = c->src + (size_t)bot_y * src_stride;
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
            if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                pack_y0l2_row_1to1_avx512(s_top, s_bot, d_row, pair_count, use_nt);
            } else
#endif
            if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                pack_y0l2_row_1to1_avx2_nt(s_top, s_bot, d_row, pair_count, use_nt);
            } else if (c->simd_level >= FUJI_ISP_SIMD_SSE2) {
                pack_y0l2_row_1to1_sse2(s_top, s_bot, d_row, pair_count);
            } else {
                pack_y0l2_row_1to1_scalar(s_top, s_bot, d_row, 0, pair_count);
            }
#else
            (void)use_nt;
            pack_y0l2_row_1to1_scalar(s_top, s_bot, d_row, 0, pair_count);
#endif
            prev_top_y = top_y;
            prev_bot_y = bot_y;
            prev_d_row = d_row;
        }
#if FUJI_X86_64
        if (use_nt && c->simd_level >= FUJI_ISP_SIMD_AVX2) {
            _mm_sfence();
        }
#endif
        return;
    }

    const int32_t* x0_off = c->x0_off;
    const int32_t* x1_off = c->x1_off;
    const int32_t* ch_off = c->ch_off;
    const int32_t ch_step = c->ch_step;
    const int32_t simd_pairs = c->num_groups * 4;
    int32_t prev_top_y = -1;
    int32_t prev_bot_y = -1;
    uint8_t* prev_d_row = NULL;
    for (int32_t ry = ry0; ry < ry1; ++ry) {
        int32_t y0 = first_row + (ry << 1);
        int32_t y1 = y0 + 1;
        if (y0 > max_active) y0 = max_active;
        if (y1 > max_active) y1 = max_active;
        int32_t top_y = (int32_t)(((int64_t)y0 * sh_long) / fh_long);
        int32_t bot_y = (int32_t)(((int64_t)y1 * sh_long) / fh_long);
        uint8_t* d_row = c->dst + (size_t)ry * dst_stride;
        if (top_y == prev_top_y && bot_y == prev_bot_y && prev_d_row != NULL) {
            memcpy(d_row, prev_d_row, tile_row_bytes);
            continue;
        }
        const uint8_t* s_top = c->src + (size_t)top_y * src_stride;
        const uint8_t* s_bot = c->src + (size_t)bot_y * src_stride;
        const int same_row = (top_y == bot_y);
        int32_t p_start = 0;
#if FUJI_X86_64
        if (c->num_groups > 0 && c->simd_level >= FUJI_ISP_SIMD_AVX2) {
#if FUJI_HAS_AVX512_TARGET
            if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                pack_y0l2_row_scaled_avx512(s_top, s_bot, d_row, c->grp_base, c->grp_shuf, c->num_groups, same_row);
            } else
#endif
            {
                pack_y0l2_row_scaled_avx2(s_top, s_bot, d_row, c->grp_base, c->grp_shuf, c->num_groups, same_row);
            }
            p_start = simd_pairs;
        }
#endif
        if (same_row) {
            for (int32_t p = p_start; p < pair_count; ++p) {
                int32_t ch = ch_off[p];
                uint32_t y0v = s_top[x0_off[p]];
                uint32_t y1v = s_top[x1_off[p]];
                uint32_t cb  = s_top[ch];
                uint32_t cr  = s_top[ch + ch_step];
                uint32_t y_base = (y0v << 2) | (y1v << 22);
                store_u32_le(d_row + (size_t)p * 8u, y_base | (cb << 12));
                store_u32_le(d_row + (size_t)p * 8u + 4u, y_base | (cr << 12));
            }
        } else {
            for (int32_t p = p_start; p < pair_count; ++p) {
                int32_t y0i = x0_off[p];
                int32_t y1i = x1_off[p];
                int32_t ch  = ch_off[p];
                uint32_t cb = ((uint32_t)s_top[ch] + (uint32_t)s_bot[ch] + 1u) >> 1;
                uint32_t cr = ((uint32_t)s_top[ch + ch_step] + (uint32_t)s_bot[ch + ch_step] + 1u) >> 1;
                uint32_t w0 = ((uint32_t)s_top[y0i] << 2) | (cb << 12) | ((uint32_t)s_top[y1i] << 22);
                uint32_t w1 = ((uint32_t)s_bot[y0i] << 2) | (cr << 12) | ((uint32_t)s_bot[y1i] << 22);
                store_u32_le(d_row + (size_t)p * 8u, w0);
                store_u32_le(d_row + (size_t)p * 8u + 4u, w1);
            }
        }
        prev_top_y = top_y;
        prev_bot_y = bot_y;
        prev_d_row = d_row;
    }
}

typedef struct {
    int32_t valid;
    int32_t src_w;
    int32_t width;
    int32_t src_stride;
    int32_t src_is_yyuv422;
    int32_t simd_level;
    int32_t num_groups;
    int32_t x0_off[2048];
    int32_t x1_off[2048];
    int32_t ch_off[2048];
    int32_t grp_base[512];
    uint8_t grp_shuf[512 * 16];
} pack_recc_plan_cache_t;

#if FUJI_HAS_Y0L2_TLS_PLAN
static __thread pack_recc_plan_cache_t tls_pack_recc_plan;
#endif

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
) {
    if (!src || !dst || width < 2 || (width & 1) != 0 || frame_height < 2 ||
        first_row < 0 || (first_row & 1) != 0 || rows < 1 || output_rows < 1 ||
        first_row > frame_height - rows || src_w < 2 || (src_w & 1) != 0 || src_h < 1) {
        return -1;
    }
    const int32_t pair_count = width >> 1;
    const int32_t tile_row_bytes = width * 4;
    if (src_stride < src_w * 2 || dst_stride < tile_row_bytes) return -2;

    const int32_t simd_level = get_simd_level();
    const int32_t is_yyuv = (src_is_yyuv422 != 0) ? 1 : 0;
    const int32_t one_to_one_yyuv = (width == src_w) && is_yyuv;
    const int32_t ch_step = is_yyuv ? 1 : 2;
    const int32_t* x0_off = NULL;
    const int32_t* x1_off = NULL;
    const int32_t* ch_off = NULL;
    const int32_t* grp_base = NULL;
    const uint8_t* grp_shuf = NULL;
    int32_t num_groups = 0;
    int32_t* heap_buf = NULL;

    if (!one_to_one_yyuv) {
#if FUJI_HAS_Y0L2_TLS_PLAN
        if (pair_count <= 2048) {
            pack_recc_plan_cache_t* plan = &tls_pack_recc_plan;
            if (!plan->valid || plan->src_w != src_w || plan->width != width ||
                plan->src_stride != src_stride || plan->src_is_yyuv422 != is_yyuv ||
                plan->simd_level != simd_level) {
                const int64_t sw_long = src_w;
                const int64_t w_long = width;
                for (int32_t p = 0; p < pair_count; ++p) {
                    int32_t dx = p << 1;
                    int32_t x0 = (width == src_w) ? dx : (int32_t)(((int64_t)dx * sw_long) / w_long);
                    int32_t x1 = (width == src_w) ? (dx + 1) : (int32_t)(((int64_t)(dx + 1) * sw_long) / w_long);
                    if (is_yyuv) {
                        plan->x0_off[p] = ((x0 & ~1) << 1) + (x0 & 1);
                        plan->x1_off[p] = ((x1 & ~1) << 1) + (x1 & 1);
                        plan->ch_off[p] = ((x0 & ~1) << 1) + 2;
                    } else {
                        plan->x0_off[p] = (x0 << 1) + 1;
                        plan->x1_off[p] = (x1 << 1) + 1;
                        plan->ch_off[p] = (x0 & ~1) << 1;
                    }
                }
                plan->num_groups = 0;
                int32_t cand_groups = pair_count >> 2;
                if (cand_groups > 0 && cand_groups <= 512 && simd_level >= FUJI_ISP_SIMD_AVX2) {
                    int all_fit = 1;
                    int32_t valid_groups = 0;
                    for (int32_t g = 0; g < cand_groups; ++g) {
                        int32_t p0 = g << 2;
                        int32_t mn = plan->x0_off[p0];
                        int32_t mx = plan->ch_off[p0] + ch_step;
                        for (int32_t k = 0; k < 4; ++k) {
                            int32_t a = plan->x0_off[p0 + k];
                            int32_t b = plan->x1_off[p0 + k];
                            int32_t c0 = plan->ch_off[p0 + k];
                            int32_t c1 = c0 + ch_step;
                            if (a < mn) mn = a;
                            if (b < mn) mn = b;
                            if (c0 < mn) mn = c0;
                            if (a > mx) mx = a;
                            if (b > mx) mx = b;
                            if (c1 > mx) mx = c1;
                        }
                        if (mx - mn > 15 || mn + 16 > src_stride) {
                            if (g + 4 < cand_groups) all_fit = 0;
                            break;
                        }
                        plan->grp_base[g] = mn;
                        uint8_t* m = plan->grp_shuf + (size_t)g * 16u;
                        for (int32_t k = 0; k < 4; ++k) {
                            m[k]      = (uint8_t)(plan->x0_off[p0 + k] - mn);
                            m[4 + k]  = (uint8_t)(plan->x1_off[p0 + k] - mn);
                            m[8 + k]  = (uint8_t)(plan->ch_off[p0 + k] - mn);
                            m[12 + k] = (uint8_t)(plan->ch_off[p0 + k] + ch_step - mn);
                        }
                        valid_groups = g + 1;
                    }
                    if (all_fit && valid_groups > 0) {
                        plan->num_groups = valid_groups;
                    }
                }
                plan->src_w = src_w;
                plan->width = width;
                plan->src_stride = src_stride;
                plan->src_is_yyuv422 = is_yyuv;
                plan->simd_level = simd_level;
                plan->valid = 1;
            }
            x0_off = plan->x0_off;
            x1_off = plan->x1_off;
            ch_off = plan->ch_off;
            num_groups = plan->num_groups;
            if (num_groups > 0) {
                grp_base = plan->grp_base;
                grp_shuf = plan->grp_shuf;
            }
        } else
#endif
        {
            heap_buf = (int32_t*)malloc((size_t)pair_count * 3u * sizeof(int32_t));
            if (!heap_buf) return -3;
            int32_t* hx0 = heap_buf;
            int32_t* hx1 = heap_buf + pair_count;
            int32_t* hch = heap_buf + pair_count * 2;
            const int64_t sw_long = src_w;
            const int64_t w_long = width;
            for (int32_t p = 0; p < pair_count; ++p) {
                int32_t dx = p << 1;
                int32_t x0 = (width == src_w) ? dx : (int32_t)(((int64_t)dx * sw_long) / w_long);
                int32_t x1 = (width == src_w) ? (dx + 1) : (int32_t)(((int64_t)(dx + 1) * sw_long) / w_long);
                if (is_yyuv) {
                    hx0[p] = ((x0 & ~1) << 1) + (x0 & 1);
                    hx1[p] = ((x1 & ~1) << 1) + (x1 & 1);
                    hch[p] = ((x0 & ~1) << 1) + 2;
                } else {
                    hx0[p] = (x0 << 1) + 1;
                    hx1[p] = (x1 << 1) + 1;
                    hch[p] = (x0 & ~1) << 1;
                }
            }
            x0_off = hx0;
            x1_off = hx1;
            ch_off = hch;
        }
    }

    const int32_t tile_pairs = (output_rows + 1) >> 1;
    pack_recc_strip_ctx ctx;
    ctx.src = src;
    ctx.dst = dst;
    ctx.src_h = src_h;
    ctx.src_stride = src_stride;
    ctx.dst_stride = dst_stride;
    ctx.frame_height = frame_height;
    ctx.first_row = first_row;
    ctx.max_active_row = first_row + rows - 1;
    ctx.tile_pairs = tile_pairs;
    ctx.pair_count = pair_count;
    ctx.one_to_one_yyuv = one_to_one_yyuv;
    ctx.ch_step = ch_step;
    ctx.simd_level = simd_level;
    ctx.use_nt = ((int64_t)tile_pairs * (int64_t)tile_row_bytes >= 16777216LL) ? 1 : 0;
    ctx.x0_off = x0_off;
    ctx.x1_off = x1_off;
    ctx.ch_off = ch_off;
    ctx.grp_base = grp_base;
    ctx.grp_shuf = grp_shuf;
    ctx.num_groups = num_groups;

    int32_t req_t = (threads == 0 && tile_pairs <= 540) ? 4 : threads;
    int32_t ntasks = (tile_pairs >= 64) ? resolve_threads(req_t, tile_pairs, 32) : 1;
    if (ntasks > 1) {
        pool_parallel_run(ntasks, pack_recc_strip_worker, &ctx);
    } else {
        pack_recc_strip_worker(0, 1, &ctx);
    }
    free(heap_buf);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* 2. Face Preview Scaler: 1024x576 -> 640x360 w/ Inline Margin Normalize    */
/* ------------------------------------------------------------------------- */

#define FACE_DENOM 229401U /* 639 * 359 */
#define FACE_HALF  114700U /* FACE_DENOM / 2 */
#define FACE_SHIFT 45
#define FACE_RECIP (((1ULL << FACE_SHIFT) / (uint64_t)FACE_DENOM) + 1ULL)

static int g_face_lut_init = 0;
static int32_t g_face_x0_y[640];
static int32_t g_face_x1_y[640];
static int32_t g_face_x0_uv[640];
static int32_t g_face_x1_uv[640];
static int32_t g_face_wx[640];
static int32_t g_face_cx[640];
static int32_t g_face_y0[360];
static int32_t g_face_y1[360];
static int32_t g_face_wy[360];
static int32_t g_face_cy[360];
/* Zero-gather 8-pixel block LUTs for AVX2 pshufb + vpmaddwd (80 blocks x 8 px = 640 px) */
static int32_t g_face_blk_ybase[80];
static int32_t g_face_blk_cbase[80];
static uint8_t g_face_blk_shuf_y[80][16];
static uint8_t g_face_blk_shuf_c[80][16];
static int16_t g_face_blk_w16[80][16];

static void ensure_face_preview_luts(void) {
    if (g_face_lut_init) return;
    int32_t sx0_all[640];
    int32_t sx1_all[640];
    for (int32_t dx = 0; dx < 640; ++dx) {
        int32_t sx0 = (dx * 1023) / 639;
        int32_t sx1 = (sx0 + 1 < 1023) ? (sx0 + 1) : 1023;
        sx0_all[dx] = sx0;
        sx1_all[dx] = sx1;
        g_face_x0_y[dx]  = ((sx0 & ~1) << 1) + (sx0 & 1);
        g_face_x1_y[dx]  = ((sx1 & ~1) << 1) + (sx1 & 1);
        g_face_x0_uv[dx] = ((sx0 & ~1) << 1) + 2;
        g_face_x1_uv[dx] = ((sx1 & ~1) << 1) + 2;
        int32_t wx = dx * 1023 - sx0 * 639;
        g_face_wx[dx] = wx;
        g_face_cx[dx] = 639 - wx;
    }
    for (int32_t blk = 0; blk < 80; ++blk) {
        const int32_t dx0 = blk * 8;
        const int32_t yb = sx0_all[dx0];
        const int32_t cb = yb >> 1;
        g_face_blk_ybase[blk] = yb;
        g_face_blk_cbase[blk] = cb;
        for (int32_t k = 0; k < 8; ++k) {
            const int32_t dx = dx0 + k;
            g_face_blk_shuf_y[blk][2 * k]     = (uint8_t)(sx0_all[dx] - yb);
            g_face_blk_shuf_y[blk][2 * k + 1] = (uint8_t)(sx1_all[dx] - yb);
            g_face_blk_shuf_c[blk][2 * k]     = (uint8_t)((sx0_all[dx] >> 1) - cb);
            g_face_blk_shuf_c[blk][2 * k + 1] = (uint8_t)((sx1_all[dx] >> 1) - cb);
            g_face_blk_w16[blk][2 * k]        = (int16_t)g_face_cx[dx];
            g_face_blk_w16[blk][2 * k + 1]    = (int16_t)g_face_wx[dx];
        }
    }
    for (int32_t dy = 0; dy < 360; ++dy) {
        int32_t sy0 = (dy * 575) / 359;
        int32_t sy1 = (sy0 + 1 < 575) ? (sy0 + 1) : 575;
        g_face_y0[dy] = sy0;
        g_face_y1[dy] = sy1;
        int32_t wy = dy * 575 - sy0 * 359;
        g_face_wy[dy] = wy;
        g_face_cy[dy] = 359 - wy;
    }
    g_face_lut_init = 1;
}

static inline void copy_normalize_yyuv_row_1024_scalar(const uint8_t* src_row, uint8_t* dst_row) {
    for (int32_t i = 0; i < 2048; i += 4) {
        uint32_t w = load_u32_le(src_row + i);
        if (w == 0u || w == 0x00008080u) w = 0x80800000u;
        store_u32_le(dst_row + i, w);
    }
}

#if FUJI_X86_64
typedef struct {
    uint8_t y[1040];
    uint8_t u[528];
    uint8_t v[528];
} face_row_planar;

FUJI_AVX2_TARGET
static void copy_normalize_deinterleave_yyuv_1024_avx2(const uint8_t* src_row, face_row_planar* dst) {
    const __m256i vzero = _mm256_setzero_si256();
    const __m256i vbad  = _mm256_set1_epi32(0x00008080);
    const __m256i vfix  = _mm256_set1_epi32((int)0x80800000u);
    const __m256i shuf_deint = _mm256_setr_epi8(
        0, 1, 4, 5, 8, 9, 12, 13,  2, 6, 10, 14,  3, 7, 11, 15,
        0, 1, 4, 5, 8, 9, 12, 13,  2, 6, 10, 14,  3, 7, 11, 15
    );
    for (int32_t p = 0; p < 512; p += 8) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(src_row + ((size_t)p << 2)));
        __m256i m = _mm256_or_si256(_mm256_cmpeq_epi32(v, vzero), _mm256_cmpeq_epi32(v, vbad));
        __m256i r = _mm256_blendv_epi8(v, vfix, m);
        __m256i d = _mm256_shuffle_epi8(r, shuf_deint);
        __m128i lo = _mm256_castsi256_si128(d);
        __m128i hi = _mm256_extracti128_si256(d, 1);
        _mm_storel_epi64((__m128i*)(dst->y + (p << 1)),     lo);
        _mm_storel_epi64((__m128i*)(dst->y + (p << 1) + 8), hi);
        store_u32_le(dst->u + p,     (uint32_t)_mm_extract_epi32(lo, 2));
        store_u32_le(dst->u + p + 4, (uint32_t)_mm_extract_epi32(hi, 2));
        store_u32_le(dst->v + p,     (uint32_t)_mm_extract_epi32(lo, 3));
        store_u32_le(dst->v + p + 4, (uint32_t)_mm_extract_epi32(hi, 3));
    }
}

FUJI_AVX2_TARGET
static inline __m256i face_div8_avx2(__m256i n, __m256i v_half, __m256i v_recip) {
    __m256i nh = _mm256_add_epi32(n, v_half);
    __m256i lo = _mm256_srli_epi64(_mm256_mul_epu32(nh, v_recip), FACE_SHIFT);
    __m256i hi = _mm256_srli_epi64(_mm256_mul_epu32(_mm256_srli_epi64(nh, 32), v_recip), FACE_SHIFT);
    return _mm256_or_si256(lo, _mm256_slli_epi64(hi, 32));
}

FUJI_AVX2_TARGET
static void face_scale_row_avx2(
    const face_row_planar* r0,
    const face_row_planar* r1,
    uint32_t wy,
    uint32_t cy,
    int32_t yyuv422_out,
    uint8_t* out_row
) {
    /* Zero-gather AVX2 bilinear 1024->640 using 16B loads + pshufb + vpmaddwd (100% bit-exact). */
    const __m256i v_wy       = _mm256_set1_epi32((int32_t)wy);
    const __m256i v_cy       = _mm256_set1_epi32((int32_t)cy);
    const __m256i v_half     = _mm256_set1_epi32((int32_t)FACE_HALF);
    const __m256i v_recip    = _mm256_set1_epi32((int32_t)(uint32_t)FACE_RECIP);
    const __m256i v_even_idx = _mm256_setr_epi32(0, 2, 4, 6, 0, 0, 0, 0);

    for (int32_t blk = 0; blk < 80; ++blk) {
        const __m256i w_pair  = _mm256_loadu_si256((const __m256i*)g_face_blk_w16[blk]);
        const __m128i sy_mask = _mm_loadu_si128((const __m128i*)g_face_blk_shuf_y[blk]);
        const __m128i sc_mask = _mm_loadu_si128((const __m128i*)g_face_blk_shuf_c[blk]);
        const int32_t yb = g_face_blk_ybase[blk];
        const int32_t cb = g_face_blk_cbase[blk];

        __m256i y0_ab = _mm256_cvtepu8_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(r0->y + yb)), sy_mask));
        __m256i y1_ab = _mm256_cvtepu8_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(r1->y + yb)), sy_mask));
        __m256i top_y = _mm256_madd_epi16(y0_ab, w_pair);
        __m256i bot_y = _mm256_madd_epi16(y1_ab, w_pair);
        __m256i ny    = _mm256_add_epi32(_mm256_mullo_epi32(top_y, v_cy), _mm256_mullo_epi32(bot_y, v_wy));
        __m256i out_y = face_div8_avx2(ny, v_half, v_recip);

        __m256i u0_ab = _mm256_cvtepu8_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(r0->u + cb)), sc_mask));
        __m256i u1_ab = _mm256_cvtepu8_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(r1->u + cb)), sc_mask));
        __m256i top_u = _mm256_madd_epi16(u0_ab, w_pair);
        __m256i bot_u = _mm256_madd_epi16(u1_ab, w_pair);
        __m256i nu    = _mm256_add_epi32(_mm256_mullo_epi32(top_u, v_cy), _mm256_mullo_epi32(bot_u, v_wy));
        __m256i out_u = face_div8_avx2(nu, v_half, v_recip);

        __m256i v0_ab = _mm256_cvtepu8_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(r0->v + cb)), sc_mask));
        __m256i v1_ab = _mm256_cvtepu8_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(r1->v + cb)), sc_mask));
        __m256i top_v = _mm256_madd_epi16(v0_ab, w_pair);
        __m256i bot_v = _mm256_madd_epi16(v1_ab, w_pair);
        __m256i nv    = _mm256_add_epi32(_mm256_mullo_epi32(top_v, v_cy), _mm256_mullo_epi32(bot_v, v_wy));
        __m256i out_v = face_div8_avx2(nv, v_half, v_recip);

        __m256i y_odd = _mm256_srli_epi64(out_y, 32);
        __m256i u_avg = _mm256_srli_epi32(_mm256_add_epi32(out_u, _mm256_srli_epi64(out_u, 32)), 1);
        __m256i v_avg = _mm256_srli_epi32(_mm256_add_epi32(out_v, _mm256_srli_epi64(out_v, 32)), 1);

        __m256i packed;
        if (yyuv422_out) {
            packed = _mm256_or_si256(
                _mm256_or_si256(out_y, _mm256_slli_epi32(y_odd, 8)),
                _mm256_or_si256(_mm256_slli_epi32(u_avg, 16), _mm256_slli_epi32(v_avg, 24))
            );
        } else {
            packed = _mm256_or_si256(
                _mm256_or_si256(u_avg, _mm256_slli_epi32(out_y, 8)),
                _mm256_or_si256(_mm256_slli_epi32(v_avg, 16), _mm256_slli_epi32(y_odd, 24))
            );
        }
        __m256i comp = _mm256_permutevar8x32_epi32(packed, v_even_idx);
        _mm_storeu_si128((__m128i*)(out_row + (size_t)blk * 16u), _mm256_castsi256_si128(comp));
    }
}
#endif

typedef struct {
    const uint8_t* src;
    int32_t src_stride;
    uint8_t* dst;
    int32_t yyuv422_out;
    int32_t simd_level;
} face_scale_ctx;

static void face_scale_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const face_scale_ctx* c = (const face_scale_ctx*)vctx;
    const int32_t dy0 = (int32_t)(((int64_t)task_idx * 360) / num_tasks);
    const int32_t dy1 = (int32_t)(((int64_t)(task_idx + 1) * 360) / num_tasks);
    if (dy0 >= dy1) return;

    const size_t src_stride = (size_t)c->src_stride;
#if FUJI_X86_64
    if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
        face_row_planar p_a;
        face_row_planar p_b;
        int32_t cached_a = -1;
        int32_t cached_b = -1;
        for (int32_t dy = dy0; dy < dy1; ++dy) {
            int32_t sy0 = g_face_y0[dy];
            int32_t sy1 = g_face_y1[dy];
            const face_row_planar* r0;
            const face_row_planar* r1;
            if (sy0 == cached_a) {
                r0 = &p_a;
            } else if (sy0 == cached_b) {
                r0 = &p_b;
            } else {
                face_row_planar* target = (cached_a != sy1) ? &p_a : &p_b;
                copy_normalize_deinterleave_yyuv_1024_avx2(c->src + (size_t)sy0 * src_stride, target);
                if (target == &p_a) cached_a = sy0; else cached_b = sy0;
                r0 = target;
            }
            if (sy1 == sy0) {
                r1 = r0;
            } else if (sy1 == cached_a) {
                r1 = &p_a;
            } else if (sy1 == cached_b) {
                r1 = &p_b;
            } else {
                face_row_planar* target = (r0 == &p_a) ? &p_b : &p_a;
                copy_normalize_deinterleave_yyuv_1024_avx2(c->src + (size_t)sy1 * src_stride, target);
                if (target == &p_a) cached_a = sy1; else cached_b = sy1;
                r1 = target;
            }
            face_scale_row_avx2(r0, r1, (uint32_t)g_face_wy[dy], (uint32_t)g_face_cy[dy], c->yyuv422_out, c->dst + (size_t)dy * 1280u);
        }
        return;
    }
#endif

    uint8_t buf_a[2048];
    uint8_t buf_b[2048];
    int32_t cached_a = -1;
    int32_t cached_b = -1;

    for (int32_t dy = dy0; dy < dy1; ++dy) {
        int32_t sy0 = g_face_y0[dy];
        int32_t sy1 = g_face_y1[dy];
        const uint8_t* r0;
        const uint8_t* r1;
        if (sy0 == cached_a) {
            r0 = buf_a;
        } else if (sy0 == cached_b) {
            r0 = buf_b;
        } else {
            uint8_t* target = (cached_a != sy1) ? buf_a : buf_b;
            copy_normalize_yyuv_row_1024_scalar(c->src + (size_t)sy0 * src_stride, target);
            if (target == buf_a) cached_a = sy0; else cached_b = sy0;
            r0 = target;
        }
        if (sy1 == sy0) {
            r1 = r0;
        } else if (sy1 == cached_a) {
            r1 = buf_a;
        } else if (sy1 == cached_b) {
            r1 = buf_b;
        } else {
            uint8_t* target = (r0 == buf_a) ? buf_b : buf_a;
            copy_normalize_yyuv_row_1024_scalar(c->src + (size_t)sy1 * src_stride, target);
            if (target == buf_a) cached_a = sy1; else cached_b = sy1;
            r1 = target;
        }

        const uint32_t wy = (uint32_t)g_face_wy[dy];
        const uint32_t cy = (uint32_t)g_face_cy[dy];
        uint8_t* out_row = c->dst + (size_t)dy * 1280u;
        for (int32_t dx = 0; dx < 640; dx += 2) {
            uint32_t wx0 = (uint32_t)g_face_wx[dx];
            uint32_t cx0 = (uint32_t)g_face_cx[dx];
            int32_t a_y0 = g_face_x0_y[dx], b_y0 = g_face_x1_y[dx];
            int32_t a_uv0 = g_face_x0_uv[dx], b_uv0 = g_face_x1_uv[dx];

            uint32_t topY0 = (uint32_t)r0[a_y0] * cx0 + (uint32_t)r0[b_y0] * wx0;
            uint32_t botY0 = (uint32_t)r1[a_y0] * cx0 + (uint32_t)r1[b_y0] * wx0;
            uint32_t outY0 = (uint32_t)(((uint64_t)(topY0 * cy + botY0 * wy + FACE_HALF) * FACE_RECIP) >> FACE_SHIFT);

            uint32_t topU0 = (uint32_t)r0[a_uv0] * cx0 + (uint32_t)r0[b_uv0] * wx0;
            uint32_t botU0 = (uint32_t)r1[a_uv0] * cx0 + (uint32_t)r1[b_uv0] * wx0;
            uint32_t outU0 = (uint32_t)(((uint64_t)(topU0 * cy + botU0 * wy + FACE_HALF) * FACE_RECIP) >> FACE_SHIFT);

            uint32_t topV0 = (uint32_t)r0[a_uv0 + 1] * cx0 + (uint32_t)r0[b_uv0 + 1] * wx0;
            uint32_t botV0 = (uint32_t)r1[a_uv0 + 1] * cx0 + (uint32_t)r1[b_uv0 + 1] * wx0;
            uint32_t outV0 = (uint32_t)(((uint64_t)(topV0 * cy + botV0 * wy + FACE_HALF) * FACE_RECIP) >> FACE_SHIFT);

            int32_t dx1 = dx + 1;
            uint32_t wx1 = (uint32_t)g_face_wx[dx1];
            uint32_t cx1 = (uint32_t)g_face_cx[dx1];
            int32_t a_y1 = g_face_x0_y[dx1], b_y1 = g_face_x1_y[dx1];
            int32_t a_uv1 = g_face_x0_uv[dx1], b_uv1 = g_face_x1_uv[dx1];

            uint32_t topY1 = (uint32_t)r0[a_y1] * cx1 + (uint32_t)r0[b_y1] * wx1;
            uint32_t botY1 = (uint32_t)r1[a_y1] * cx1 + (uint32_t)r1[b_y1] * wx1;
            uint32_t outY1 = (uint32_t)(((uint64_t)(topY1 * cy + botY1 * wy + FACE_HALF) * FACE_RECIP) >> FACE_SHIFT);

            uint32_t topU1 = (uint32_t)r0[a_uv1] * cx1 + (uint32_t)r0[b_uv1] * wx1;
            uint32_t botU1 = (uint32_t)r1[a_uv1] * cx1 + (uint32_t)r1[b_uv1] * wx1;
            uint32_t outU1 = (uint32_t)(((uint64_t)(topU1 * cy + botU1 * wy + FACE_HALF) * FACE_RECIP) >> FACE_SHIFT);

            uint32_t topV1 = (uint32_t)r0[a_uv1 + 1] * cx1 + (uint32_t)r0[b_uv1 + 1] * wx1;
            uint32_t botV1 = (uint32_t)r1[a_uv1 + 1] * cx1 + (uint32_t)r1[b_uv1 + 1] * wx1;
            uint32_t outV1 = (uint32_t)(((uint64_t)(topV1 * cy + botV1 * wy + FACE_HALF) * FACE_RECIP) >> FACE_SHIFT);

            uint32_t u = (outU0 + outU1) >> 1;
            uint32_t v = (outV0 + outV1) >> 1;
            uint32_t packed = c->yyuv422_out
                ? (outY0 | (outY1 << 8) | (u << 16) | (v << 24))
                : (u | (outY0 << 8) | (v << 16) | (outY1 << 24));
            store_u32_le(out_row + (size_t)dx * 2u, packed);
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_scale_face_preview_1024x576_to_640x360(
    const uint8_t* src,
    int32_t src_stride,
    uint8_t* dst,
    int32_t yyuv422_out,
    int32_t threads
) {
    if (!src || !dst || src_stride < 2048) return -1;
    ensure_face_preview_luts();
    face_scale_ctx ctx;
    ctx.src = src;
    ctx.src_stride = src_stride;
    ctx.dst = dst;
    ctx.yyuv422_out = yyuv422_out ? 1 : 0;
    ctx.simd_level = get_simd_level();
    /* Zero-gather AVX2 scales 640x360 across up to 4 threads (90 rows/task). */
    int32_t ntasks = (threads == 0 && ctx.simd_level >= FUJI_ISP_SIMD_AVX2)
        ? resolve_threads(4, 360, 90)
        : resolve_threads(threads, 360, 60);
    pool_parallel_run(ntasks, face_scale_worker, &ctx);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* 3. Face Detector 4x4 Integral Image Builder (YYUV422)                     */
/* ------------------------------------------------------------------------- */

static int is_uniform_letterbox_row(const uint8_t* frame, int32_t frame_len, int32_t row_off, int32_t width) {
    if (row_off + width * 2 > frame_len) return 1;
    int32_t first = frame[row_off];
    for (int32_t x = 8; x < width - 8; x += 16) {
        int32_t y = frame[row_off + ((x >> 1) << 2) + (x & 1)];
        int32_t d = y - first;
        if (d < -4 || d > 4) return 0;
    }
    return 1;
}

typedef struct {
    const uint8_t* frame;
    int32_t frame_len;
    int32_t stride_bytes;
    int32_t dw;
    int32_t iw;
    int32_t active_top_cell;
    int32_t active_bot_cell;
    const float* skin_norm_lut;
    const float* skin_high_lut;
    const float* luma_w_lut;
    double* out_int_y;
    double* out_int_y2;
    double* out_int_skin;
} face_integrals_ctx;

static void face_integrals_row_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const face_integrals_ctx* c = (const face_integrals_ctx*)vctx;
    const int32_t active_rows = c->active_bot_cell - c->active_top_cell;
    const int32_t cy0 = c->active_top_cell + (int32_t)(((int64_t)task_idx * active_rows) / num_tasks);
    const int32_t cy1 = c->active_top_cell + (int32_t)(((int64_t)(task_idx + 1) * active_rows) / num_tasks);
    if (cy0 >= cy1) return;

    const uint8_t* frame = c->frame;
    const int32_t frame_len = c->frame_len;
    const int32_t stride_bytes = c->stride_bytes;
    const int32_t dw = c->dw;
    const int32_t iw = c->iw;
    const float* skin_norm_lut = c->skin_norm_lut;
    const float* skin_high_lut = c->skin_high_lut;
    const float* luma_w_lut = c->luma_w_lut;

    for (int32_t cy = cy0; cy < cy1; ++cy) {
        const int32_t dst_row = (cy + 1) * iw;
        double* ry  = c->out_int_y    + dst_row;
        double* ry2 = c->out_int_y2   + dst_row;
        double* rs  = c->out_int_skin + dst_row;
        ry[0] = 0.0;
        ry2[0] = 0.0;
        rs[0] = 0.0;
        double row_sum_y = 0.0;
        double row_sum_y2 = 0.0;
        double row_sum_skin = 0.0;
        const int32_t py0 = cy * 4;
        const int32_t full_interior = ((py0 + 3) * stride_bytes + dw * 8 <= frame_len);
        if (full_interior) {
            const uint8_t* r0 = frame + (size_t)(py0 + 0) * (size_t)stride_bytes;
            const uint8_t* r1 = r0 + (size_t)stride_bytes;
            const uint8_t* r2 = r1 + (size_t)stride_bytes;
            const uint8_t* r3 = r2 + (size_t)stride_bytes;
            for (int32_t cx = 0; cx < dw; ++cx) {
                const size_t px = (size_t)cx * 8u;
                int32_t sum_y = 0;
                int32_t sum_y2 = 0;
                float sum_skin = 0.0f;
                const uint8_t* rows[4] = { r0 + px, r1 + px, r2 + px, r3 + px };
                for (int32_t dy = 0; dy < 4; ++dy) {
                    const uint8_t* p = rows[dy];
                    for (int32_t k = 0; k < 8; k += 4) {
                        uint32_t y0 = p[k];
                        uint32_t y1 = p[k + 1];
                        uint32_t cb = p[k + 2];
                        uint32_t cr = p[k + 3];
                        sum_y  += (int32_t)(y0 + y1);
                        sum_y2 += (int32_t)(y0 * y0 + y1 * y1);
                        float lw0 = luma_w_lut[y0];
                        float lw1 = luma_w_lut[y1];
                        if (lw0 > 0.0f || lw1 > 0.0f) {
                            uint32_t cc = (cb << 8) | cr;
                            if (lw0 > 0.0f) sum_skin += (y0 >= 228u ? skin_high_lut[cc] : skin_norm_lut[cc]) * lw0;
                            if (lw1 > 0.0f) sum_skin += (y1 >= 228u ? skin_high_lut[cc] : skin_norm_lut[cc]) * lw1;
                        }
                    }
                }
                row_sum_y    += (double)sum_y * 0.0625;
                row_sum_y2   += (double)sum_y2 * 0.0625;
                row_sum_skin += (double)sum_skin * 0.0625;
                ry[cx + 1]  = row_sum_y;
                ry2[cx + 1] = row_sum_y2;
                rs[cx + 1]  = row_sum_skin;
            }
        } else {
            for (int32_t cx = 0; cx < dw; ++cx) {
                const int32_t px_byte = cx * 8;
                int32_t sum_y = 0;
                int32_t sum_y2 = 0;
                float sum_skin = 0.0f;
                int32_t samples = 0;
                for (int32_t dy = 0; dy < 4; ++dy) {
                    int32_t pair_off = (py0 + dy) * stride_bytes + px_byte;
                    int32_t end_off = pair_off + 8;
                    while (pair_off < end_off && pair_off + 3 < frame_len) {
                        uint32_t y0 = frame[pair_off];
                        uint32_t y1 = frame[pair_off + 1];
                        uint32_t cb = frame[pair_off + 2];
                        uint32_t cr = frame[pair_off + 3];
                        sum_y  += (int32_t)(y0 + y1);
                        sum_y2 += (int32_t)(y0 * y0 + y1 * y1);
                        uint32_t cc = (cb << 8) | cr;
                        float lw0 = luma_w_lut[y0];
                        if (lw0 > 0.0f) {
                            sum_skin += (y0 >= 228u ? skin_high_lut[cc] : skin_norm_lut[cc]) * lw0;
                        }
                        float lw1 = luma_w_lut[y1];
                        if (lw1 > 0.0f) {
                            sum_skin += (y1 >= 228u ? skin_high_lut[cc] : skin_norm_lut[cc]) * lw1;
                        }
                        samples += 2;
                        pair_off += 4;
                    }
                }
                if (samples > 0) {
                    double inv = 1.0 / (double)samples;
                    row_sum_y    += (double)sum_y * inv;
                    row_sum_y2   += (double)sum_y2 * inv;
                    row_sum_skin += (double)sum_skin * inv;
                }
                ry[cx + 1]  = row_sum_y;
                ry2[cx + 1] = row_sum_y2;
                rs[cx + 1]  = row_sum_skin;
            }
        }
    }
}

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
) {
    if (!frame || !skin_norm_lut || !skin_high_lut || !luma_w_lut ||
        !out_int_y || !out_int_y2 || !out_int_skin || !out_active_bounds) return -1;
    if (width < 64 || height < 64 || stride_bytes < width * 2 || frame_len <= 0) return -2;
    int32_t max_rows = frame_len / stride_bytes;
    if (height < max_rows) max_rows = height;
    if (max_rows < 64) return 0;

    int32_t active_top = 0;
    while (active_top < max_rows - 32 && is_uniform_letterbox_row(frame, frame_len, active_top * stride_bytes, width)) {
        active_top++;
    }
    int32_t active_bot = max_rows;
    while (active_bot > active_top + 32 && is_uniform_letterbox_row(frame, frame_len, (active_bot - 1) * stride_bytes, width)) {
        active_bot--;
    }
    out_active_bounds[0] = active_top;
    out_active_bounds[1] = active_bot;
    if (active_bot - active_top < 48) return 0;

    const int32_t dw = width / 4;
    const int32_t dh = max_rows / 4;
    if (dw < 16 || dh < 16) return 0;
    const int32_t iw = dw + 1;

    memset(out_int_y, 0, (size_t)iw * sizeof(double));
    memset(out_int_y2, 0, (size_t)iw * sizeof(double));
    memset(out_int_skin, 0, (size_t)iw * sizeof(double));

    const int32_t active_top_cell = active_top / 4;
    const int32_t active_bot_cell = active_bot / 4;

    /* Phase 1: Parallel per-row horizontal prefix sums across up to 4 threads */
    if (active_bot_cell > active_top_cell) {
        face_integrals_ctx fctx;
        fctx.frame = frame;
        fctx.frame_len = frame_len;
        fctx.stride_bytes = stride_bytes;
        fctx.dw = dw;
        fctx.iw = iw;
        fctx.active_top_cell = active_top_cell;
        fctx.active_bot_cell = active_bot_cell;
        fctx.skin_norm_lut = skin_norm_lut;
        fctx.skin_high_lut = skin_high_lut;
        fctx.luma_w_lut = luma_w_lut;
        fctx.out_int_y = out_int_y;
        fctx.out_int_y2 = out_int_y2;
        fctx.out_int_skin = out_int_skin;
        int32_t active_rows = active_bot_cell - active_top_cell;
        int32_t ntasks = (active_rows >= 32 && dw >= 64) ? resolve_threads(4, active_rows, 16) : 1;
        pool_parallel_run(ntasks, face_integrals_row_worker, &fctx);
    }

    /* Phase 2: Fast vertical prefix-sum accumulation (exact 0-ULP summation order) */
    for (int32_t cy = 0; cy < dh; ++cy) {
        const int32_t dst_row = (cy + 1) * iw;
        const int32_t prev_row = cy * iw;
        if (cy < active_top_cell || cy >= active_bot_cell) {
            out_int_y[dst_row] = 0.0;
            out_int_y2[dst_row] = 0.0;
            out_int_skin[dst_row] = 0.0;
            memcpy(out_int_y + dst_row + 1, out_int_y + prev_row + 1, (size_t)dw * sizeof(double));
            memcpy(out_int_y2 + dst_row + 1, out_int_y2 + prev_row + 1, (size_t)dw * sizeof(double));
            memcpy(out_int_skin + dst_row + 1, out_int_skin + prev_row + 1, (size_t)dw * sizeof(double));
        } else {
            double* dy  = out_int_y + dst_row + 1;
            const double* py = out_int_y + prev_row + 1;
            double* dy2 = out_int_y2 + dst_row + 1;
            const double* py2 = out_int_y2 + prev_row + 1;
            double* ds  = out_int_skin + dst_row + 1;
            const double* ps = out_int_skin + prev_row + 1;
            for (int32_t cx = 0; cx < dw; ++cx) {
                dy[cx]  = py[cx]  + dy[cx];
                dy2[cx] = py2[cx] + dy2[cx];
                ds[cx]  = ps[cx]  + ds[cx];
            }
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* 4. Mali-V61 MVE Y0L2 Direct Page-Table Helpers & Sampler                  */
/* ------------------------------------------------------------------------- */

static inline int32_t mve_read_u16_le(const uint64_t* page_ptrs, int32_t page_count, int32_t va_base_off, uint64_t rel) {
    uint64_t pos = (uint64_t)(uint32_t)va_base_off + rel;
    uint32_t p0 = (uint32_t)(pos >> 12);
    uint32_t o0 = (uint32_t)(pos & 0xFFFu);
    if ((int32_t)p0 >= page_count) return -1;
    uint64_t ptr0 = page_ptrs[p0];
    if (ptr0 == 0u) return -1;
    const uint8_t* b0 = (const uint8_t*)(uintptr_t)ptr0;
    if (o0 <= 4094u) {
        return (int32_t)b0[o0] | ((int32_t)b0[o0 + 1u] << 8);
    }
    uint32_t p1 = p0 + 1u;
    if ((int32_t)p1 >= page_count) return -1;
    uint64_t ptr1 = page_ptrs[p1];
    if (ptr1 == 0u) return -1;
    const uint8_t* b1 = (const uint8_t*)(uintptr_t)ptr1;
    return (int32_t)b0[4095u] | ((int32_t)b1[0] << 8);
}

static inline int mve_read_u32_le(const uint64_t* page_ptrs, int32_t page_count, int32_t va_base_off, uint64_t rel, uint32_t* out_val) {
    uint64_t pos = (uint64_t)(uint32_t)va_base_off + rel;
    uint32_t p0 = (uint32_t)(pos >> 12);
    uint32_t o0 = (uint32_t)(pos & 0xFFFu);
    if ((int32_t)p0 >= page_count) return 0;
    uint64_t ptr0 = page_ptrs[p0];
    if (ptr0 == 0u) return 0;
    const uint8_t* b0 = (const uint8_t*)(uintptr_t)ptr0;
    if (o0 <= 4092u) {
        *out_val = load_u32_le(b0 + o0);
        return 1;
    }
    uint32_t p1 = p0 + 1u;
    if ((int32_t)p1 >= page_count) return 0;
    uint64_t ptr1 = page_ptrs[p1];
    if (ptr1 == 0u) return 0;
    const uint8_t* b1 = (const uint8_t*)(uintptr_t)ptr1;
    uint8_t tmp[4];
    for (uint32_t k = 0; k < 4u; ++k) {
        tmp[k] = (o0 + k < 4096u) ? b0[o0 + k] : b1[o0 + k - 4096u];
    }
    *out_val = load_u32_le(tmp);
    return 1;
}

typedef struct {
    const uint64_t* page_ptrs;
    int32_t page_count;
    int32_t va_base_off;
    int32_t width;
    int32_t height;
    int32_t stride;
    int32_t mb_w;
    int32_t mb_h;
    int32_t block_cols;
    int32_t block_rows;
    int32_t fast_bx_limit;
    uint8_t* out_y;
    uint8_t* out_cb;
    uint8_t* out_cr;
    uint8_t* out_detail;
    int32_t error;
} mve_sample_ctx;

static void mve_sample_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    mve_sample_ctx* c = (mve_sample_ctx*)vctx;
    const int32_t mb_h = c->mb_h;
    const int32_t mb_w = c->mb_w;
    const int32_t width = c->width;
    const int32_t height = c->height;
    const int32_t stride = c->stride;
    const int32_t va_base_off = c->va_base_off;
    const int32_t page_count = c->page_count;
    const uint64_t* page_ptrs = c->page_ptrs;

    const int32_t my0 = (int32_t)(((int64_t)task_idx * mb_h) / num_tasks);
    const int32_t my1 = (int32_t)(((int64_t)(task_idx + 1) * mb_h) / num_tasks);
    if (my0 >= my1) return;

    for (int32_t my = my0; my < my1; ++my) {
        int32_t py = my * 16 + 8;
        if (py >= height) py = height - 1;
        uint64_t tile_row = (uint64_t)(py >> 1) * (uint64_t)stride;
        uint32_t y_row_delta = (uint32_t)(py & 1) * 4u;
        int32_t row_idx = my * mb_w;
        uint32_t cached_p = 0xFFFFFFFFu;
        const uint8_t* cached_b = NULL;
        for (int32_t mx = 0; mx < mb_w; ++mx) {
            int32_t px = mx * 16 + 8;
            if (px >= width) px = width - 1;
            uint64_t tile = tile_row + (uint64_t)(px >> 1) * 8u;
            int32_t odd_x = px & 1;
            uint64_t pos = (uint64_t)(uint32_t)va_base_off + tile;
            uint32_t p0 = (uint32_t)(pos >> 12);
            uint32_t o0 = (uint32_t)(pos & 0xFFFu);
            if (__builtin_expect(o0 <= 4088u, 1)) {
                if (__builtin_expect(p0 != cached_p, 0)) {
                    if ((int32_t)p0 >= page_count || page_ptrs[p0] == 0u) {
                        __atomic_store_n(&c->error, -1, __ATOMIC_RELAXED);
                        return;
                    }
                    cached_p = p0;
                    cached_b = (const uint8_t*)(uintptr_t)page_ptrs[p0];
                }
                const uint8_t* tp = cached_b + o0;
                uint32_t tw = load_u32_le(tp);
                uint32_t bw = load_u32_le(tp + 4);
                uint32_t yv = (py & 1) ? bw : tw;
                c->out_y[row_idx + mx]  = (uint8_t)(yv >> (odd_x ? 22u : 2u));
                c->out_cb[row_idx + mx] = (uint8_t)((tw >> 12) & 0xFFu);
                c->out_cr[row_idx + mx] = (uint8_t)((bw >> 12) & 0xFFu);
            } else {
                int32_t yv  = mve_read_u16_le(page_ptrs, page_count, va_base_off, tile + y_row_delta + (odd_x ? 2u : 0u));
                int32_t cbv = mve_read_u16_le(page_ptrs, page_count, va_base_off, tile + 1u);
                int32_t crv = mve_read_u16_le(page_ptrs, page_count, va_base_off, tile + 5u);
                if (yv < 0 || cbv < 0 || crv < 0) {
                    __atomic_store_n(&c->error, -1, __ATOMIC_RELAXED);
                    return;
                }
                c->out_y[row_idx + mx]  = (uint8_t)((uint32_t)yv >> (odd_x ? 6u : 2u));
                c->out_cb[row_idx + mx] = (uint8_t)((uint32_t)cbv >> 4u);
                c->out_cr[row_idx + mx] = (uint8_t)((uint32_t)crv >> 4u);
            }
        }
    }

    const int32_t block_cols = c->block_cols;
    const int32_t block_rows = c->block_rows;
    const int32_t fast_bx_limit = c->fast_bx_limit;
    const int32_t by0 = my0 * 4;
    int32_t by1 = my1 * 4;
    if (by1 > block_rows) by1 = block_rows;
    for (int32_t by = by0; by < by1; ++by) {
        int32_t y = by * 4 + 2;
        if (y >= height) y = height - 1;
        uint64_t row_rel = (uint64_t)(y >> 1) * (uint64_t)stride + (uint64_t)(y & 1) * 4u;
        uint8_t* d_row = c->out_detail + (size_t)by * (size_t)block_cols;
        uint32_t cached_p = 0xFFFFFFFFu;
        const uint8_t* cached_b = NULL;
        int32_t bx = 0;
        while (bx < fast_bx_limit) {
            /* x = bx * 4 + 2 is always even (< width), so (x >> 1) * 8 = bx * 16 + 8. */
            uint64_t pos = (uint64_t)(uint32_t)va_base_off + row_rel + (uint64_t)bx * 16u + 8u;
            uint32_t p0 = (uint32_t)(pos >> 12);
            uint32_t o0 = (uint32_t)(pos & 0xFFFu);
            if (__builtin_expect(p0 != cached_p, 0)) {
                if ((int32_t)p0 >= page_count || page_ptrs[p0] == 0u) {
                    __atomic_store_n(&c->error, -1, __ATOMIC_RELAXED);
                    return;
                }
                cached_p = p0;
                cached_b = (const uint8_t*)(uintptr_t)page_ptrs[p0];
            }
            if (__builtin_expect(o0 <= 4094u, 1)) {
                int32_t span = (int32_t)((4094u - o0) >> 4) + 1;
                int32_t end_bx = bx + span;
                if (end_bx > fast_bx_limit) end_bx = fast_bx_limit;
                const uint8_t* p = cached_b + o0;
                for (; bx < end_bx; ++bx, p += 16) {
                    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
                    d_row[bx] = (uint8_t)(v >> 2);
                }
            } else {
                int32_t v = mve_read_u16_le(page_ptrs, page_count, va_base_off, row_rel + (uint64_t)bx * 16u + 8u);
                if (v < 0) {
                    __atomic_store_n(&c->error, -1, __ATOMIC_RELAXED);
                    return;
                }
                d_row[bx++] = (uint8_t)((uint32_t)v >> 2);
            }
        }
        for (; bx < block_cols; ++bx) {
            int32_t x = width - 1;
            int32_t odd_x = x & 1;
            int32_t v = mve_read_u16_le(page_ptrs, page_count, va_base_off, row_rel + (uint64_t)(x >> 1) * 8u + (odd_x ? 2u : 0u));
            if (v < 0) {
                __atomic_store_n(&c->error, -1, __ATOMIC_RELAXED);
                return;
            }
            d_row[bx] = (uint8_t)((uint32_t)v >> (odd_x ? 6u : 2u));
        }
    }
}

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
) {
    if (!page_ptrs || page_count <= 0 || va_base_off < 0 || va_base_off >= 4096 ||
        width < 16 || height < 16 || stride <= 0 || !out_y || !out_cb || !out_cr || !out_detail) {
        return -1;
    }
    const int32_t mb_w = (width + 15) / 16;
    const int32_t mb_h = (height + 15) / 16;
    const int32_t block_cols = mb_w * 4;
    const int32_t block_rows = mb_h * 4;
    const int32_t full_bx_cols = (width >= 3) ? ((width - 3) / 4 + 1) : 0;
    const int32_t fast_bx_limit = (full_bx_cols < block_cols) ? full_bx_cols : block_cols;

    mve_sample_ctx ctx;
    ctx.page_ptrs = page_ptrs;
    ctx.page_count = page_count;
    ctx.va_base_off = va_base_off;
    ctx.width = width;
    ctx.height = height;
    ctx.stride = stride;
    ctx.mb_w = mb_w;
    ctx.mb_h = mb_h;
    ctx.block_cols = block_cols;
    ctx.block_rows = block_rows;
    ctx.fast_bx_limit = fast_bx_limit;
    ctx.out_y = out_y;
    ctx.out_cb = out_cb;
    ctx.out_cr = out_cr;
    ctx.out_detail = out_detail;
    ctx.error = 0;

    int32_t ntasks = (block_rows >= 64) ? resolve_threads(0, mb_h, 16) : 1;
    pool_parallel_run(ntasks, mve_sample_worker, &ctx);
    return ctx.error ? -1 : 0;
}

/* ------------------------------------------------------------------------- */
/* 5. Mali-V61 H.264 Baseline CAVLC + I_PCM + P_Skip Native Slice Encoder    */
/* ------------------------------------------------------------------------- */

static int16_t g_q4_level[511];
static int16_t g_q4_rec_delta[511];
static uint32_t g_cavlc_bits[4][33];
static uint8_t g_cavlc_len[4][33];
static uint32_t g_ue_bits[64];
static uint8_t g_ue_len[64];

static void h264_enc_tables_init(void) {
    for (int32_t d = -255; d <= 255; ++d) {
        int32_t lv = (d * 2) / 5;
        g_q4_level[d + 255] = (int16_t)lv;
        g_q4_rec_delta[d + 255] = (int16_t)ashr6_i32(lv * 160 + 32);
    }
    for (int32_t v = 0; v < 64; ++v) {
        uint32_t code_num = (uint32_t)v + 1u;
        int32_t bits = 32 - __builtin_clz(code_num);
        g_ue_bits[v] = code_num;
        g_ue_len[v] = (uint8_t)((bits - 1) + bits);
    }
    for (int32_t ctx = 0; ctx < 4; ++ctx) {
        const int is_chroma_dc = (ctx >> 1) & 1;
        const int pcm_neighbour = ctx & 1;
        for (int32_t level = -16; level <= 16; ++level) {
            uint64_t acc = 0ULL;
            int32_t len = 0;
            if (level == 0) {
                if (pcm_neighbour) { acc = 3ULL; len = 6; }
                else if (is_chroma_dc) { acc = 1ULL; len = 2; }
                else { acc = 1ULL; len = 1; }
            } else {
                int32_t abs_level = (level < 0) ? -level : level;
                uint32_t sign_bit = (level < 0) ? 1u : 0u;
                if (abs_level == 1) {
                    if (pcm_neighbour) { acc = 1ULL; len = 6; }
                    else if (is_chroma_dc) { acc = 1ULL; len = 1; }
                    else { acc = 1ULL; len = 2; }
                    acc = (acc << 1) | sign_bit;
                    len += 1;
                } else {
                    if (pcm_neighbour) { acc = 0ULL; len = 6; }
                    else if (is_chroma_dc) { acc = 7ULL; len = 6; }
                    else { acc = 5ULL; len = 6; }
                    int32_t adj_code = (abs_level << 1) - 4 + (int32_t)sign_bit;
                    if (adj_code < 14) {
                        acc = (acc << (adj_code + 1)) | 1ULL;
                        len += adj_code + 1;
                    } else {
                        acc = (acc << 15) | 1ULL;
                        len += 15;
                        acc = (acc << 4) | (uint64_t)(adj_code - 14);
                        len += 4;
                    }
                }
                acc = (acc << 1) | 1ULL;
                len += 1;
            }
            g_cavlc_bits[ctx][level + 16] = (uint32_t)acc;
            g_cavlc_len[ctx][level + 16] = (uint8_t)len;
        }
    }
}

#if defined(_WIN32)
static INIT_ONCE g_h264_tbl_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK h264_enc_tables_once_cb(PINIT_ONCE once, PVOID param, PVOID* context) {
    (void)once; (void)param; (void)context;
    h264_enc_tables_init();
    return TRUE;
}
static inline void h264_enc_tables_ensure(void) {
    InitOnceExecuteOnce(&g_h264_tbl_once, h264_enc_tables_once_cb, NULL, NULL);
}
#else
static pthread_once_t g_h264_tbl_once = PTHREAD_ONCE_INIT;
static inline void h264_enc_tables_ensure(void) {
    pthread_once(&g_h264_tbl_once, h264_enc_tables_init);
}
#endif

typedef struct {
    uint8_t* buf;
    int32_t cap;
    int32_t pos;
    int32_t overflow;
    uint64_t bitbuf;
    int32_t bits_in_buf;
    int32_t zeros;
} h264_bw;

static inline void bw_init(h264_bw* bw, uint8_t* buf, int32_t cap, uint8_t nal_hdr) {
    bw->buf = buf;
    bw->cap = cap;
    bw->pos = 0;
    bw->overflow = 0;
    bw->bitbuf = 0ULL;
    bw->bits_in_buf = 0;
    bw->zeros = 0;
    if (cap < 5) {
        bw->overflow = 1;
        return;
    }
    buf[0] = 0u; buf[1] = 0u; buf[2] = 0u; buf[3] = 1u; buf[4] = nal_hdr;
    bw->pos = 5;
}

static inline void bw_write_payload_byte(h264_bw* bw, uint32_t value) {
    if (bw->pos + 2 > bw->cap) {
        bw->overflow = 1;
        return;
    }
    if (bw->zeros == 2 && value <= 3u) {
        bw->buf[bw->pos++] = 3u;
        bw->zeros = 0;
    }
    bw->buf[bw->pos++] = (uint8_t)value;
    bw->zeros = (value == 0u) ? (bw->zeros + 1) : 0;
}

static inline void bw_flush32(h264_bw* bw) {
    /* Precondition: bw->bits_in_buf >= 32 */
    int32_t rem = bw->bits_in_buf - 32;
    uint32_t w = (uint32_t)(bw->bitbuf >> rem);
    bw->bits_in_buf = rem;
    bw->bitbuf &= (rem == 0) ? 0ULL : ((1ULL << rem) - 1ULL);
    if (__builtin_expect(bw->pos + 6 > bw->cap, 0)) {
        for (int s = 24; s >= 0; s -= 8) {
            bw_write_payload_byte(bw, (w >> s) & 0xFFu);
            if (bw->overflow) return;
        }
        return;
    }
    uint32_t has_zero = (w - 0x01010101u) & ~w & 0x80808080u;
    if (__builtin_expect(has_zero == 0u && bw->zeros < 2, 1)) {
        uint32_t be = __builtin_bswap32(w);
        memcpy(bw->buf + bw->pos, &be, 4u);
        bw->pos += 4;
        bw->zeros = 0;
        return;
    }
    uint8_t* dst = bw->buf;
    int32_t pos = bw->pos;
    int32_t z = bw->zeros;
    for (int s = 24; s >= 0; s -= 8) {
        uint32_t v = (w >> s) & 0xFFu;
        if (z == 2 && v <= 3u) { dst[pos++] = 3u; z = 0; }
        dst[pos++] = (uint8_t)v;
        z = (v == 0u) ? (z + 1) : 0;
    }
    bw->pos = pos;
    bw->zeros = z;
}

static inline void bw_flush_whole_bytes(h264_bw* bw) {
    while (bw->bits_in_buf >= 8) {
        bw->bits_in_buf -= 8;
        uint32_t b = (uint32_t)((bw->bitbuf >> bw->bits_in_buf) & 0xFFu);
        bw->bitbuf &= (bw->bits_in_buf == 0) ? 0ULL : ((1ULL << bw->bits_in_buf) - 1ULL);
        bw_write_payload_byte(bw, b);
    }
}

static inline void bw_write_bit(h264_bw* bw, uint32_t bit) {
    bw->bitbuf = (bw->bitbuf << 1) | (uint64_t)(bit & 1u);
    bw->bits_in_buf++;
    if (__builtin_expect(bw->bits_in_buf >= 32, 0)) bw_flush32(bw);
}

static inline void bw_write_bits_raw(h264_bw* bw, uint64_t value, int32_t count) {
    /* Fast path when count in 1..32 and bits_in_buf < 32 (always true after flush). */
    bw->bitbuf = (bw->bitbuf << count) | value;
    bw->bits_in_buf += count;
    if (__builtin_expect(bw->bits_in_buf >= 32, 0)) bw_flush32(bw);
}

static inline void bw_write_bits(h264_bw* bw, uint64_t value, int32_t count) {
    if (__builtin_expect(count <= 32, 1)) {
        uint64_t mask = (count == 32) ? 0xFFFFFFFFULL : ((1ULL << count) - 1ULL);
        bw_write_bits_raw(bw, value & mask, count);
        return;
    }
    int32_t rem = count;
    while (rem > 24) {
        rem -= 24;
        bw_write_bits_raw(bw, (value >> rem) & 0xFFFFFFULL, 24);
    }
    if (rem > 0) {
        bw_write_bits_raw(bw, value & ((1ULL << rem) - 1ULL), rem);
    }
}

static inline void bw_write_ue(h264_bw* bw, int32_t value) {
    if (__builtin_expect((uint32_t)value < 64u, 1)) {
        bw_write_bits_raw(bw, (uint64_t)g_ue_bits[value], (int32_t)g_ue_len[value]);
        return;
    }
    uint32_t code_num = (uint32_t)value + 1u;
    int32_t bits = 32 - __builtin_clz(code_num);
    if (bits > 16) {
        bw_write_bits(bw, 0ULL, bits - 1);
        bw_write_bits(bw, (uint64_t)code_num, bits);
    } else {
        bw_write_bits_raw(bw, (uint64_t)code_num, (bits - 1) + bits);
    }
}

static inline void bw_write_se(h264_bw* bw, int32_t value) {
    int32_t code_num = (value > 0) ? ((value << 1) - 1) : ((-value) << 1);
    bw_write_ue(bw, code_num);
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void bw_write_pcm8_u8_fast_avx2(const uint8_t* pcm8, uint8_t* b, int32_t* io_wp, int32_t* io_z) {
    int32_t wp = *io_wp;
    int32_t z = *io_z;
    const __m256i mask_fc = _mm256_set1_epi8((char)0xFC);
    const __m256i zero = _mm256_setzero_si256();
    for (int32_t i = 0; i < 384; i += 32) {
        __m256i packed = _mm256_loadu_si256((const __m256i*)(pcm8 + i));
        uint32_t low_mask = (uint32_t)_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(_mm256_and_si256(packed, mask_fc), zero));
        if (__builtin_expect(low_mask == 0u, 1)) {
            _mm256_storeu_si256((__m256i*)(b + wp), packed);
            wp += 32;
            z = 0;
        } else {
            for (int32_t k = 0; k < 32; ++k) {
                uint32_t v = pcm8[i + k];
                if (z == 2 && v <= 3u) {
                    b[wp++] = 3u;
                    z = 0;
                }
                b[wp++] = (uint8_t)v;
                z = (v == 0u) ? (z + 1) : 0;
            }
        }
    }
    *io_wp = wp;
    *io_z = z;
}
#endif

static inline void bw_write_pcm8_u8(h264_bw* bw, const uint8_t* pcm8, int32_t use_avx2) {
    bw_flush_whole_bytes(bw);
    if (bw->bits_in_buf != 0) {
        bw_write_payload_byte(bw, (uint32_t)(bw->bitbuf << (8 - bw->bits_in_buf)));
        bw->bitbuf = 0ULL;
        bw->bits_in_buf = 0;
    }
    if (bw->overflow) return;
    uint8_t* b = bw->buf;
    int32_t cap = bw->cap;
    int32_t wp = bw->pos;
    int32_t z = bw->zeros;
    if (__builtin_expect(wp + 580 <= cap, 1)) {
#if FUJI_X86_64
        if (use_avx2) {
            bw_write_pcm8_u8_fast_avx2(pcm8, b, &wp, &z);
            bw->pos = wp;
            bw->zeros = z;
            return;
        }
#else
        (void)use_avx2;
#endif
        for (int32_t i = 0; i < 384; ++i) {
            uint32_t v = pcm8[i];
            if (__builtin_expect(v <= 3u, 0)) {
                if (z == 2) {
                    b[wp++] = 3u;
                    z = 0;
                }
                b[wp++] = (uint8_t)v;
                z = (v == 0u) ? (z + 1) : 0;
            } else {
                b[wp++] = (uint8_t)v;
                z = 0;
            }
        }
    } else {
        for (int32_t i = 0; i < 384; ++i) {
            uint32_t v = pcm8[i];
            if (wp + 2 > cap) {
                bw->overflow = 1;
                bw->pos = wp;
                bw->zeros = z;
                return;
            }
            if (z == 2 && v <= 3u) {
                b[wp++] = 3u;
                z = 0;
            }
            b[wp++] = (uint8_t)v;
            z = (v == 0u) ? (z + 1) : 0;
        }
    }
    bw->pos = wp;
    bw->zeros = z;
}

static inline void bw_write_cavlc_single_dc0(h264_bw* bw, int32_t level, int is_chroma_dc, int pcm_neighbour) {
    if (__builtin_expect((uint32_t)(level + 16) <= 32u, 1)) {
        const int32_t ctx = (is_chroma_dc << 1) | pcm_neighbour;
        const int32_t idx = level + 16;
        bw_write_bits_raw(bw, (uint64_t)g_cavlc_bits[ctx][idx], (int32_t)g_cavlc_len[ctx][idx]);
        return;
    }
    int32_t abs_level = (level < 0) ? -level : level;
    uint32_t sign_bit = (level < 0) ? 1u : 0u;
    if (pcm_neighbour) bw_write_bits_raw(bw, 0ULL, 6);
    else if (is_chroma_dc) bw_write_bits_raw(bw, 7ULL, 6);
    else bw_write_bits_raw(bw, 5ULL, 6);
    int32_t adj_code = (abs_level << 1) - 4 + (int32_t)sign_bit;
    if (adj_code < 30) {
        bw_write_bits_raw(bw, 1ULL, 15);
        bw_write_bits_raw(bw, (uint64_t)(adj_code - 14), 4);
    } else {
        bw_write_bits_raw(bw, 1ULL, 16);
        bw_write_bits_raw(bw, (uint64_t)(adj_code - 30), 12);
    }
    bw_write_bit(bw, 1u);
}

static inline void bw_write_rbsp_trailing_bits(h264_bw* bw) {
    bw_write_bit(bw, 1u);
    bw_flush_whole_bytes(bw);
    if (bw->bits_in_buf != 0) {
        bw_write_payload_byte(bw, (uint32_t)(bw->bitbuf << (8 - bw->bits_in_buf)));
        bw->bitbuf = 0ULL;
        bw->bits_in_buf = 0;
    }
}

static inline const uint8_t* mve_get_64b_row(
    const uint64_t* page_ptrs, int32_t page_count, int32_t va_base_off,
    uint64_t rel, uint8_t scratch[64]
) {
    uint64_t pos = (uint64_t)(uint32_t)va_base_off + rel;
    uint32_t p0 = (uint32_t)(pos >> 12);
    uint32_t o0 = (uint32_t)(pos & 0xFFFu);
    if (__builtin_expect((int32_t)p0 >= page_count, 0)) return NULL;
    uint64_t ptr0 = page_ptrs[p0];
    if (__builtin_expect(ptr0 == 0u, 0)) return NULL;
    const uint8_t* b0 = (const uint8_t*)(uintptr_t)ptr0;
    if (__builtin_expect(o0 <= 4032u, 1)) {
        return b0 + o0;
    }
    uint32_t p1 = p0 + 1u;
    if ((int32_t)p1 >= page_count) return NULL;
    uint64_t ptr1 = page_ptrs[p1];
    if (ptr1 == 0u) return NULL;
    uint32_t first = 4096u - o0;
    memcpy(scratch, b0 + o0, first);
    memcpy(scratch + first, (const uint8_t*)(uintptr_t)ptr1, 64u - first);
    return scratch;
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void mve_unpack_y0l2_row_64b_u8_avx2(
    const uint8_t* rp, uint8_t* lp0, uint8_t* lp1, uint8_t* cbp, uint8_t* crp
) {
    __m256i v0 = _mm256_loadu_si256((const __m256i*)rp);
    __m256i v1 = _mm256_loadu_si256((const __m256i*)(rp + 32));
    __m256 f0 = _mm256_castsi256_ps(v0);
    __m256 f1 = _mm256_castsi256_ps(v1);
    __m256i top_shuf = _mm256_castps_si256(_mm256_shuffle_ps(f0, f1, _MM_SHUFFLE(2, 0, 2, 0)));
    __m256i bot_shuf = _mm256_castps_si256(_mm256_shuffle_ps(f0, f1, _MM_SHUFFLE(3, 1, 3, 1)));
    __m256i top8 = _mm256_permute4x64_epi64(top_shuf, _MM_SHUFFLE(3, 1, 2, 0));
    __m256i bot8 = _mm256_permute4x64_epi64(bot_shuf, _MM_SHUFFLE(3, 1, 2, 0));
    const __m256i mask8 = _mm256_set1_epi32(0xFF);
    __m256i lp0_u16 = _mm256_or_si256(
        _mm256_and_si256(_mm256_srli_epi32(top8, 2), mask8),
        _mm256_slli_epi32(_mm256_and_si256(_mm256_srli_epi32(top8, 22), mask8), 16));
    __m128i lp0_u8 = _mm_packus_epi16(_mm256_castsi256_si128(lp0_u16), _mm256_extracti128_si256(lp0_u16, 1));
    _mm_storeu_si128((__m128i*)lp0, lp0_u8);

    __m256i lp1_u16 = _mm256_or_si256(
        _mm256_and_si256(_mm256_srli_epi32(bot8, 2), mask8),
        _mm256_slli_epi32(_mm256_and_si256(_mm256_srli_epi32(bot8, 22), mask8), 16));
    __m128i lp1_u8 = _mm_packus_epi16(_mm256_castsi256_si128(lp1_u16), _mm256_extracti128_si256(lp1_u16, 1));
    _mm_storeu_si128((__m128i*)lp1, lp1_u8);

    __m256i cb32 = _mm256_and_si256(_mm256_srli_epi32(top8, 12), mask8);
    __m256i cr32 = _mm256_and_si256(_mm256_srli_epi32(bot8, 12), mask8);
    __m128i cb16 = _mm_packus_epi32(_mm256_castsi256_si128(cb32), _mm256_extracti128_si256(cb32, 1));
    __m128i cr16 = _mm_packus_epi32(_mm256_castsi256_si128(cr32), _mm256_extracti128_si256(cr32, 1));
    __m128i cbcr = _mm_packus_epi16(cb16, cr16);
    _mm_storel_epi64((__m128i*)cbp, cbcr);
    _mm_storel_epi64((__m128i*)crp, _mm_srli_si128(cbcr, 8));
}

FUJI_AVX2_TARGET
static int mve_match_y0l2_row_64b_avx2(
    const uint8_t* rp, const uint8_t* ly0, const uint8_t* ly1, const uint8_t* cb, const uint8_t* cr
) {
    __m256i v0 = _mm256_loadu_si256((const __m256i*)rp);
    __m256i v1 = _mm256_loadu_si256((const __m256i*)(rp + 32));
    __m256 f0 = _mm256_castsi256_ps(v0);
    __m256 f1 = _mm256_castsi256_ps(v1);
    __m256i top_shuf = _mm256_castps_si256(_mm256_shuffle_ps(f0, f1, _MM_SHUFFLE(2, 0, 2, 0)));
    __m256i bot_shuf = _mm256_castps_si256(_mm256_shuffle_ps(f0, f1, _MM_SHUFFLE(3, 1, 3, 1)));
    __m256i top8 = _mm256_permute4x64_epi64(top_shuf, _MM_SHUFFLE(3, 1, 2, 0));
    __m256i bot8 = _mm256_permute4x64_epi64(bot_shuf, _MM_SHUFFLE(3, 1, 2, 0));
    const __m256i mask8 = _mm256_set1_epi32(0xFF);
    __m256i lp0_u16 = _mm256_or_si256(
        _mm256_and_si256(_mm256_srli_epi32(top8, 2), mask8),
        _mm256_slli_epi32(_mm256_and_si256(_mm256_srli_epi32(top8, 22), mask8), 16));
    __m128i lp0_u8 = _mm_packus_epi16(_mm256_castsi256_si128(lp0_u16), _mm256_extracti128_si256(lp0_u16, 1));
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(lp0_u8, _mm_loadu_si128((const __m128i*)ly0))) != 0xFFFF) return 0;

    __m256i lp1_u16 = _mm256_or_si256(
        _mm256_and_si256(_mm256_srli_epi32(bot8, 2), mask8),
        _mm256_slli_epi32(_mm256_and_si256(_mm256_srli_epi32(bot8, 22), mask8), 16));
    __m128i lp1_u8 = _mm_packus_epi16(_mm256_castsi256_si128(lp1_u16), _mm256_extracti128_si256(lp1_u16, 1));
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(lp1_u8, _mm_loadu_si128((const __m128i*)ly1))) != 0xFFFF) return 0;

    __m256i cb32 = _mm256_and_si256(_mm256_srli_epi32(top8, 12), mask8);
    __m256i cr32 = _mm256_and_si256(_mm256_srli_epi32(bot8, 12), mask8);
    __m128i cb16 = _mm_packus_epi32(_mm256_castsi256_si128(cb32), _mm256_extracti128_si256(cb32, 1));
    __m128i cr16 = _mm_packus_epi32(_mm256_castsi256_si128(cr32), _mm256_extracti128_si256(cr32, 1));
    __m128i cbcr = _mm_packus_epi16(cb16, cr16);
    uint64_t ref_cb, ref_cr;
    memcpy(&ref_cb, cb, 8u);
    memcpy(&ref_cr, cr, 8u);
    __m128i ref_cbcr = _mm_set_epi64x((long long)ref_cr, (long long)ref_cb);
    return _mm_movemask_epi8(_mm_cmpeq_epi8(cbcr, ref_cbcr)) == 0xFFFF;
}
#endif

static int mve_read_y0l2_block_u8(
    const uint64_t* page_ptrs, int32_t page_count, int32_t va_base_off,
    int32_t width, int32_t height, int32_t stride,
    int32_t mb_x, int32_t mb_y, uint8_t* pcm8, int32_t use_avx2
) {
    const int32_t x0 = mb_x * 16;
    const int32_t y0 = mb_y * 16;
    const int32_t last_y = height - 1 - y0;
    int32_t cols = width - x0;
    if (cols > 16) cols = 16;

    if (__builtin_expect(cols == 16 && last_y >= 15, 1)) {
        const uint64_t row_base0 = (uint64_t)(y0 >> 1) * (uint64_t)stride + (uint64_t)(x0 >> 1) * 8u;
        uint8_t scratch[64];
        for (int32_t y = 0; y < 8; ++y) {
            const uint8_t* rp = mve_get_64b_row(page_ptrs, page_count, va_base_off, row_base0 + (uint64_t)y * (uint64_t)stride, scratch);
            if (__builtin_expect(!rp, 0)) return 0;
            uint8_t* lp0 = pcm8 + y * 32;
            uint8_t* lp1 = lp0 + 16;
            uint8_t* cbp = pcm8 + 256 + y * 8;
            uint8_t* crp = pcm8 + 320 + y * 8;
#if FUJI_X86_64
            if (use_avx2) {
                mve_unpack_y0l2_row_64b_u8_avx2(rp, lp0, lp1, cbp, crp);
                continue;
            }
#else
            (void)use_avx2;
#endif
            for (int32_t x = 0; x < 8; ++x) {
                uint32_t top_w = load_u32_le(rp + x * 8);
                uint32_t bot_w = load_u32_le(rp + x * 8 + 4);
                lp0[x * 2]     = (uint8_t)((top_w >> 2) & 0xFFu);
                lp0[x * 2 + 1] = (uint8_t)((top_w >> 22) & 0xFFu);
                lp1[x * 2]     = (uint8_t)((bot_w >> 2) & 0xFFu);
                lp1[x * 2 + 1] = (uint8_t)((bot_w >> 22) & 0xFFu);
                cbp[x]         = (uint8_t)((top_w >> 12) & 0xFFu);
                crp[x]         = (uint8_t)((bot_w >> 12) & 0xFFu);
            }
        }
        return 1;
    }

    for (int32_t dy = 0; dy < 16; ++dy) {
        int32_t sy = (dy < last_y) ? dy : last_y;
        int32_t dest = dy * 16;
        uint64_t start = (uint64_t)((y0 + sy) >> 1) * (uint64_t)stride + (uint64_t)(x0 >> 1) * 8u + (uint64_t)((y0 + sy) & 1) * 4u;
        for (int32_t dx = 0; dx < cols; dx += 2) {
            uint32_t pair;
            if (!mve_read_u32_le(page_ptrs, page_count, va_base_off, start + (uint64_t)dx * 4u, &pair)) return 0;
            pcm8[dest + dx] = (uint8_t)((pair >> 2) & 0xFFu);
            if (dx + 1 < cols) pcm8[dest + dx + 1] = (uint8_t)((pair >> 22) & 0xFFu);
        }
        if (cols < 16) {
            uint8_t fill = pcm8[dest + cols - 1];
            for (int32_t dx = cols; dx < 16; ++dx) pcm8[dest + dx] = fill;
        }
    }
    const int32_t max_cx = (width - 1) >> 1;
    for (int32_t dy = 0; dy < 8; ++dy) {
        int32_t sy = (dy < (last_y >> 1)) ? dy : (last_y >> 1);
        uint64_t row_rel = (uint64_t)((y0 >> 1) + sy) * (uint64_t)stride;
        for (int32_t dx = 0; dx < 8; ++dx) {
            int32_t sx = (x0 >> 1) + dx;
            if (sx > max_cx) sx = max_cx;
            uint32_t top_w, bot_w;
            if (!mve_read_u32_le(page_ptrs, page_count, va_base_off, row_rel + (uint64_t)sx * 8u, &top_w) ||
                !mve_read_u32_le(page_ptrs, page_count, va_base_off, row_rel + (uint64_t)sx * 8u + 4u, &bot_w)) {
                return 0;
            }
            int32_t i = dy * 8 + dx;
            pcm8[256 + i] = (uint8_t)((top_w >> 12) & 0xFFu);
            pcm8[320 + i] = (uint8_t)((bot_w >> 12) & 0xFFu);
        }
    }
    return 1;
}

static inline int avc_has_coarse_detail_4x4(const uint8_t* p, int32_t stride4, int32_t target_y) {
#if FUJI_X86_64
    __m128i r0 = _mm_cvtsi32_si128((int)load_u32_le(p));
    __m128i r1 = _mm_cvtsi32_si128((int)load_u32_le(p + stride4));
    __m128i r2 = _mm_cvtsi32_si128((int)load_u32_le(p + stride4 * 2));
    __m128i r3 = _mm_cvtsi32_si128((int)load_u32_le(p + stride4 * 3));
    __m128i m  = _mm_unpacklo_epi64(_mm_unpacklo_epi32(r0, r1), _mm_unpacklo_epi32(r2, r3));
    __m128i t  = _mm_set1_epi8((char)(uint8_t)target_y);
    __m128i ad = _mm_or_si128(_mm_subs_epu8(m, t), _mm_subs_epu8(t, m));
    __m128i ex = _mm_subs_epu8(ad, _mm_set1_epi8(3));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(ex, _mm_setzero_si128())) != 0xFFFF;
#else
    int32_t roff = 0;
    for (int32_t by = 0; by < 4; ++by) {
        for (int32_t bx = 0; bx < 4; ++bx) {
            int32_t d = (int32_t)p[roff + bx] - target_y;
            if (d >= 4 || d <= -4) return 1;
        }
        roff += stride4;
    }
    return 0;
#endif
}

static inline int avc_has_fine_detail_u8(const uint8_t* pcm8, const uint8_t* coarse, int32_t first, int32_t stride4) {
#if FUJI_X86_64
    const __m128i three = _mm_set1_epi8(3);
    const __m128i zero  = _mm_setzero_si128();
    for (int32_t by = 0; by < 4; ++by) {
        __m128i ce = _mm_cvtsi32_si128((int)load_u32_le(coarse + first + by * stride4));
        ce = _mm_unpacklo_epi8(ce, ce);
        ce = _mm_unpacklo_epi16(ce, ce);
        const uint8_t* row = pcm8 + (by * 4) * 16;
        __m128i p0 = _mm_loadu_si128((const __m128i*)row);
        __m128i p1 = _mm_loadu_si128((const __m128i*)(row + 16));
        __m128i p2 = _mm_loadu_si128((const __m128i*)(row + 32));
        __m128i p3 = _mm_loadu_si128((const __m128i*)(row + 48));
        __m128i ad0 = _mm_or_si128(_mm_subs_epu8(p0, ce), _mm_subs_epu8(ce, p0));
        __m128i ad1 = _mm_or_si128(_mm_subs_epu8(p1, ce), _mm_subs_epu8(ce, p1));
        __m128i ad2 = _mm_or_si128(_mm_subs_epu8(p2, ce), _mm_subs_epu8(ce, p2));
        __m128i ad3 = _mm_or_si128(_mm_subs_epu8(p3, ce), _mm_subs_epu8(ce, p3));
        __m128i ex = _mm_or_si128(
            _mm_or_si128(_mm_subs_epu8(ad0, three), _mm_subs_epu8(ad1, three)),
            _mm_or_si128(_mm_subs_epu8(ad2, three), _mm_subs_epu8(ad3, three)));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(ex, zero)) != 0xFFFF) return 1;
    }
    return 0;
#else
    for (int32_t by = 0; by < 4; ++by) {
        const uint8_t* crow = coarse + first + by * stride4;
        for (int32_t bx = 0; bx < 4; ++bx) {
            int32_t lower = (int32_t)crow[bx] - 3;
            for (int32_t row = 0; row < 4; ++row) {
                const uint8_t* p = pcm8 + (by * 4 + row) * 16 + bx * 4;
                for (int32_t x = 0; x < 4; ++x) {
                    int32_t d = (int32_t)p[x] - lower;
                    if ((uint32_t)d >= 7u) return 1;
                }
            }
        }
    }
    return 0;
#endif
}

static int mve_read_y0l2_detailed_block_u8(
    const uint64_t* page_ptrs, int32_t page_count, int32_t va_base_off,
    int32_t width, int32_t height, int32_t stride,
    int32_t mb_x, int32_t mb_y, uint8_t* pcm8,
    const uint8_t* coarse, int32_t first, int32_t coarse_stride, int32_t use_avx2
) {
    /* Read + AVX2-unpack the full 16x16 block once; eliminates double Y0L2 scans when detailed! */
    if (!mve_read_y0l2_block_u8(page_ptrs, page_count, va_base_off, width, height, stride, mb_x, mb_y, pcm8, use_avx2)) {
        return 0;
    }
    return avc_has_fine_detail_u8(pcm8, coarse, first, coarse_stride);
}

static int mve_matches_ref_pcm_y0l2(
    const uint64_t* page_ptrs, int32_t page_count, int32_t va_base_off,
    int32_t width, int32_t height, int32_t stride,
    int32_t mb_x, int32_t mb_y, const uint8_t* ref_pcm, int32_t use_avx2
) {
    if (__builtin_expect(mb_x * 16 + 16 > width || mb_y * 16 + 16 > height, 0)) {
        uint8_t tmp[384];
        if (!mve_read_y0l2_block_u8(page_ptrs, page_count, va_base_off, width, height, stride, mb_x, mb_y, tmp, use_avx2)) return -1;
        return memcmp(tmp, ref_pcm, 384u) == 0 ? 1 : 0;
    }
    const uint64_t base_rel = (uint64_t)(mb_y * 8) * (uint64_t)stride + (uint64_t)(mb_x * 64);
    uint8_t scratch[64];
    for (int32_t r = 0; r < 8; ++r) {
        const uint8_t* rp = mve_get_64b_row(page_ptrs, page_count, va_base_off, base_rel + (uint64_t)r * (uint64_t)stride, scratch);
        if (__builtin_expect(!rp, 0)) return -1;
        const uint8_t* ly0 = ref_pcm + (r * 2) * 16;
        const uint8_t* ly1 = ly0 + 16;
        const uint8_t* cb = ref_pcm + 256 + r * 8;
        const uint8_t* cr = ref_pcm + 320 + r * 8;
#if FUJI_X86_64
        if (use_avx2) {
            if (!mve_match_y0l2_row_64b_avx2(rp, ly0, ly1, cb, cr)) return 0;
            continue;
        }
#else
        (void)use_avx2;
#endif
        for (int32_t x = 0; x < 8; ++x) {
            uint32_t top_w = load_u32_le(rp + x * 8);
            uint32_t bot_w = load_u32_le(rp + x * 8 + 4);
            if ((uint8_t)((top_w >> 2) & 0xFFu) != ly0[x * 2] ||
                (uint8_t)((top_w >> 22) & 0xFFu) != ly0[x * 2 + 1] ||
                (uint8_t)((bot_w >> 2) & 0xFFu) != ly1[x * 2] ||
                (uint8_t)((bot_w >> 22) & 0xFFu) != ly1[x * 2 + 1] ||
                (uint8_t)((top_w >> 12) & 0xFFu) != cb[x] ||
                (uint8_t)((bot_w >> 12) & 0xFFu) != cr[x]) {
                return 0;
            }
        }
    }
    return 1;
}

typedef struct {
    int32_t w;
    int32_t h;
    int32_t mb_w;
    int32_t mb_h;
    int32_t stride4;
    int32_t y0l2_page_count;
    int32_t y0l2_va_base_off;
    int32_t y0l2_stride;
    int32_t use_avx2;
    const uint8_t* mb_y;
    const uint8_t* mb_cb;
    const uint8_t* mb_cr;
    const uint8_t* luma4x4;
    const uint8_t* prev_y;
    const uint8_t* prev_cb;
    const uint8_t* prev_cr;
    const uint8_t* prev_detail;
    const int32_t* prev_pcm_offsets;
    const uint8_t* prev_pcm_slab;
    const uint64_t* y0l2_page_ptrs;
    uint8_t* pre_match;
} h264_prematch_ctx;

static void h264_prematch_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const h264_prematch_ctx* c = (const h264_prematch_ctx*)vctx;
    const int32_t mb_h = c->mb_h;
    const int32_t mb_w = c->mb_w;
    const int32_t my0 = (int32_t)(((int64_t)task_idx * mb_h) / num_tasks);
    const int32_t my1 = (int32_t)(((int64_t)(task_idx + 1) * mb_h) / num_tasks);
    const int32_t stride4 = c->stride4;

    for (int32_t my = my0; my < my1; ++my) {
        const int32_t row_off = my * mb_w;
        const int32_t first_row = my * 4;
        for (int32_t mx = 0; mx < mb_w; ++mx) {
            const int32_t idx = row_off + mx;
            int32_t coarse_ok =
                ((c->mb_y == NULL && c->prev_y == NULL) || (c->mb_y != NULL && c->prev_y != NULL && c->mb_y[idx] == c->prev_y[idx])) &&
                ((c->mb_cb == NULL && c->prev_cb == NULL) || (c->mb_cb != NULL && c->prev_cb != NULL && c->mb_cb[idx] == c->prev_cb[idx])) &&
                ((c->mb_cr == NULL && c->prev_cr == NULL) || (c->mb_cr != NULL && c->prev_cr != NULL && c->mb_cr[idx] == c->prev_cr[idx]));
            if (!coarse_ok) {
                c->pre_match[idx] = 0u;
                continue;
            }
            int32_t matches_ref = 0;
            if (c->luma4x4 == NULL) {
                matches_ref = (c->prev_detail == NULL);
            } else if (c->prev_detail != NULL) {
                const int32_t detail_off = first_row * stride4 + mx * 4;
                const uint8_t* sp = c->luma4x4 + detail_off;
                const uint8_t* pp = c->prev_detail + detail_off;
                uint32_t diff =
                    (load_u32_le(sp) ^ load_u32_le(pp)) |
                    (load_u32_le(sp + stride4) ^ load_u32_le(pp + stride4)) |
                    (load_u32_le(sp + stride4 * 2) ^ load_u32_le(pp + stride4 * 2)) |
                    (load_u32_le(sp + stride4 * 3) ^ load_u32_le(pp + stride4 * 3));
                matches_ref = (diff == 0u);
            }
            if (!matches_ref) {
                c->pre_match[idx] = 0u;
                continue;
            }
            int32_t prior_pcm_off = c->prev_pcm_offsets[idx];
            if (prior_pcm_off < 0) {
                c->pre_match[idx] = 3u;
                continue;
            }
            int m = mve_matches_ref_pcm_y0l2(
                c->y0l2_page_ptrs, c->y0l2_page_count, c->y0l2_va_base_off,
                c->w, c->h, c->y0l2_stride, mx, my, c->prev_pcm_slab + prior_pcm_off, c->use_avx2
            );
            c->pre_match[idx] = (m == 1) ? 1u : ((m == 0) ? 2u : 255u);
        }
    }
}

#if FUJI_X86_64
static inline int32_t chroma_variation_vec(__m128i v) {
    const __m128i mask = _mm_set_epi8(
        0, -1, -1, -1, -1, -1, -1, -1,
        0, -1, -1, -1, -1, -1, -1, -1);
    __m128i sh = _mm_srli_si128(v, 1);
    __m128i ad = _mm_or_si128(_mm_subs_epu8(v, sh), _mm_subs_epu8(sh, v));
    __m128i mad = _mm_and_si128(ad, mask);
    __m128i sad = _mm_sad_epu8(mad, _mm_setzero_si128());
    return _mm_cvtsi128_si32(sad) + _mm_cvtsi128_si32(_mm_srli_si128(sad, 8));
}
#endif

static inline int32_t chroma_variation(const uint8_t* edge) {
    int32_t total = 0;
    int32_t prev = edge[0];
    for (int32_t i = 1; i < 8; ++i) {
        int32_t cur = edge[i];
        int32_t d = cur - prev;
        total += (d >= 0) ? d : -d;
        prev = cur;
    }
    prev = edge[8];
    for (int32_t i = 1; i < 8; ++i) {
        int32_t cur = edge[8 + i];
        int32_t d = cur - prev;
        total += (d >= 0) ? d : -d;
        prev = cur;
    }
    return total;
}

static inline int32_t chroma_mean(const uint8_t* top, const uint8_t* left, int32_t mx, int32_t plane, int32_t mode) {
    if (mode == 0) return 128;
    const uint8_t* p = (mode == 1) ? (left + (plane << 3)) : (top + (mx << 4) + (plane << 3));
    int32_t sum = p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
    return (sum + 4) >> 3;
}

static inline void chroma_reconstruct(uint8_t* top, uint8_t* left, int32_t mx, int32_t plane, int32_t mode, int32_t residual) {
    uint8_t* tb = top + (mx << 4) + (plane << 3);
    uint8_t* lb = left + (plane << 3);
    if (mode == 1) {
        for (int32_t i = 0; i < 8; ++i) {
            lb[i] = clamp_u8_i32((int32_t)lb[i] + residual);
        }
        memset(tb, lb[7], 8u);
    } else if (mode == 2) {
        for (int32_t i = 0; i < 8; ++i) {
            tb[i] = clamp_u8_i32((int32_t)tb[i] + residual);
        }
        memset(lb, tb[7], 8u);
    } else {
        uint8_t v = clamp_u8_i32(128 + residual);
        memset(tb, v, 8u);
        memset(lb, v, 8u);
    }
}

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
) {
    if (!cfg || !out_nal) return -1;
    h264_enc_tables_ensure();

    int32_t w = clamp_i32(cfg[0], 16, 4096);
    int32_t h = clamp_i32(cfg[1], 16, 2160);
    int32_t idr_pic_id = cfg[2];
    int32_t frame_num = cfg[3];
    int32_t predictive = cfg[4] ? 1 : 0;
    int32_t target_bytes = cfg[5];
    int32_t constant_rate = cfg[6] ? 1 : 0;
    int32_t y0l2_page_count = cfg[7];
    int32_t y0l2_va_base_off = cfg[8];
    int32_t y0l2_stride = cfg[9];
    int32_t cur_pcm_slab_cap = cfg[10];
    int32_t out_nal_cap = cfg[11];

    const int32_t mb_w = (w + 15) / 16;
    const int32_t mb_h = (h + 15) / 16;
    const int32_t total_mbs = mb_w * mb_h;
    const int32_t stride4 = mb_w * 4;
    const int32_t has_luma = (mb_y != NULL);
    const int32_t has_chroma = (has_luma && mb_cb != NULL && mb_cr != NULL);
    const int32_t has_pcm_src = (y0l2_page_ptrs != NULL && y0l2_page_count > 0 && y0l2_stride > 0);
    const int32_t track_chroma = has_pcm_src;
#if FUJI_X86_64
    const int32_t simd_lvl = get_simd_level();
    const int32_t use_sse2 = (simd_lvl >= FUJI_ISP_SIMD_SSE2);
    const int32_t use_avx2 = (simd_lvl >= FUJI_ISP_SIMD_AVX2);
#else
    const int32_t use_avx2 = 0;
#endif

    if (predictive && !prev_edges) return -1;

    uint8_t stack_pre_match[36864];
    uint8_t* heap_pre_match = NULL;
    const uint8_t* pre_match = NULL;
    if (predictive && cur_edges != NULL && has_pcm_src && prev_pcm_offsets != NULL &&
        prev_pcm_slab != NULL && total_mbs >= 2048) {
        uint8_t* pm_buf;
        if (total_mbs <= (int32_t)sizeof(stack_pre_match)) {
            pm_buf = stack_pre_match;
        } else {
            heap_pre_match = (uint8_t*)malloc((size_t)total_mbs);
            pm_buf = heap_pre_match;
        }
        if (pm_buf != NULL) {
            h264_prematch_ctx pctx;
            pctx.w = w; pctx.h = h; pctx.mb_w = mb_w; pctx.mb_h = mb_h; pctx.stride4 = stride4;
            pctx.y0l2_page_count = y0l2_page_count;
            pctx.y0l2_va_base_off = y0l2_va_base_off;
            pctx.y0l2_stride = y0l2_stride;
            pctx.use_avx2 = use_avx2;
            pctx.mb_y = mb_y; pctx.mb_cb = mb_cb; pctx.mb_cr = mb_cr; pctx.luma4x4 = luma4x4;
            pctx.prev_y = prev_y; pctx.prev_cb = prev_cb; pctx.prev_cr = prev_cr; pctx.prev_detail = prev_detail;
            pctx.prev_pcm_offsets = prev_pcm_offsets;
            pctx.prev_pcm_slab = prev_pcm_slab;
            pctx.y0l2_page_ptrs = y0l2_page_ptrs;
            pctx.pre_match = pm_buf;
            int32_t ntasks = resolve_threads(0, mb_h, 16);
            pool_parallel_run(ntasks, h264_prematch_worker, &pctx);
            pre_match = pm_buf;
        }
    }

    h264_bw bw;
    bw_init(&bw, out_nal, out_nal_cap, predictive ? 0x41u : 0x65u);
    bw_write_ue(&bw, 0);
    bw_write_ue(&bw, predictive ? 5 : 7);
    bw_write_ue(&bw, 0);
    bw_write_bits(&bw, predictive ? (uint64_t)(frame_num & 15) : 0ULL, 4);
    if (predictive) {
        bw_write_bit(&bw, 0u);
        bw_write_bit(&bw, 0u);
        bw_write_bit(&bw, 0u);
    } else {
        bw_write_ue(&bw, idr_pic_id & 0xFFFF);
        bw_write_bit(&bw, 0u);
        bw_write_bit(&bw, 0u);
    }
    bw_write_se(&bw, -2);

    /* Max mb_w for 4096px is 256 -> stack arrays are tiny and zero-malloc. */
    int32_t top_luma[256 * 4];
    int32_t left_luma[4];
    int32_t levels4x4[16];
    int32_t rec_cb[256];
    int32_t rec_cr[256];
    uint8_t pcm_above[256];
    uint8_t chroma_top[256 * 16];
    uint8_t chroma_left[16];
    uint8_t pcm8[384];

    memset(top_luma, 0, (size_t)(mb_w * 4) * sizeof(int32_t));
    memset(left_luma, 0, sizeof(left_luma));
    memset(rec_cb, 0, (size_t)mb_w * sizeof(int32_t));
    memset(rec_cr, 0, (size_t)mb_w * sizeof(int32_t));
    memset(pcm_above, 0, (size_t)mb_w);
    if (track_chroma) {
        memset(chroma_top, 0, (size_t)(mb_w * 16));
        memset(chroma_left, 0, sizeof(chroma_left));
    }

    int32_t skip_run = 0;
    int32_t pcm_slab_used = 0;
    if (cur_pcm_offsets != NULL) {
        memset(cur_pcm_offsets, 0xFF, (size_t)total_mbs * sizeof(int32_t));
    }

    for (int32_t my = 0; my < mb_h; ++my) {
        const int32_t row_off = my * mb_w;
        int32_t pcm_left = 0;
        for (int32_t mx = 0; mx < mb_w; ++mx) {
            if (__builtin_expect(bw.overflow, 0)) { free(heap_pre_match); return -2; }
            const int32_t idx = row_off + mx;
            const int32_t first_col = mx * 4;
            const int32_t first_row = my * 4;
            const int32_t edge = idx * 10;
            const int32_t detail_off = first_row * stride4 + first_col;
            const int32_t target_y = has_luma ? (int32_t)mb_y[idx] : 128;

            int32_t can_spend;
            if (target_bytes <= 0) {
                can_spend = 0;
            } else {
                const int64_t budget_limit = ((int64_t)target_bytes * (int64_t)(idx + 1)) / (int64_t)total_mbs;
                const int64_t pos_approx = (int64_t)bw.pos + (int64_t)(bw.bits_in_buf >> 3) + 385;
                if (pos_approx > budget_limit) {
                    can_spend = 0;
                } else if (pos_approx + 3 <= budget_limit) {
                    can_spend = 1;
                } else {
                    bw_flush_whole_bytes(&bw);
                    can_spend = ((int64_t)bw.pos + 385) <= budget_limit;
                }
            }

            int32_t prior_pcm_off = (predictive && prev_pcm_offsets != NULL) ? prev_pcm_offsets[idx] : -1;
            int32_t has_prior_pcm = (prior_pcm_off >= 0);

            int32_t matches_ref = 0;
            int32_t pre_state = -1;
            if (pre_match != NULL) {
                uint8_t pm = pre_match[idx];
                if (pm != 255u) {
                    pre_state = (int32_t)pm;
                    matches_ref = (pm != 0u);
                }
            }
            if (pre_state < 0 && predictive && cur_edges != NULL) {
                int32_t coarse_ok =
                    ((mb_y == NULL && prev_y == NULL) || (mb_y != NULL && prev_y != NULL && mb_y[idx] == prev_y[idx])) &&
                    ((mb_cb == NULL && prev_cb == NULL) || (mb_cb != NULL && prev_cb != NULL && mb_cb[idx] == prev_cb[idx])) &&
                    ((mb_cr == NULL && prev_cr == NULL) || (mb_cr != NULL && prev_cr != NULL && mb_cr[idx] == prev_cr[idx]));
                if (coarse_ok) {
                    if (luma4x4 == NULL) {
                        matches_ref = (prev_detail == NULL);
                    } else if (prev_detail != NULL) {
                        const uint8_t* sp = luma4x4 + detail_off;
                        const uint8_t* pp = prev_detail + detail_off;
                        uint32_t diff =
                            (load_u32_le(sp) ^ load_u32_le(pp)) |
                            (load_u32_le(sp + stride4) ^ load_u32_le(pp + stride4)) |
                            (load_u32_le(sp + stride4 * 2) ^ load_u32_le(pp + stride4 * 2)) |
                            (load_u32_le(sp + stride4 * 3) ^ load_u32_le(pp + stride4 * 3));
                        matches_ref = (diff == 0u);
                    }
                }
            }

            const int32_t can_promote = can_spend && !constant_rate && (luma4x4 != NULL);
            const int32_t check_promotion = matches_ref && !has_prior_pcm;
            int32_t have_raw = 0;
            int32_t skip_ok = 0;
            int32_t promote = 0;
            int32_t has_detail = 0;
            int32_t has_detail_computed = 0;

            if (matches_ref && has_prior_pcm) {
                if (has_pcm_src && prev_pcm_slab != NULL) {
                    int m;
                    if (pre_state == 1) m = 1;
                    else if (pre_state == 2) m = 0;
                    else {
                        m = mve_matches_ref_pcm_y0l2(
                            y0l2_page_ptrs, y0l2_page_count, y0l2_va_base_off,
                            w, h, y0l2_stride, mx, my, prev_pcm_slab + prior_pcm_off, use_avx2
                        );
                    }
                    if (m == 1) {
                        skip_ok = 1;
                    } else if (m == 0 && can_spend) {
                        if (constant_rate) {
                            have_raw = mve_read_y0l2_block_u8(
                                y0l2_page_ptrs, y0l2_page_count, y0l2_va_base_off,
                                w, h, y0l2_stride, mx, my, pcm8, use_avx2
                            );
                        } else if (luma4x4 != NULL) {
                            has_detail = avc_has_coarse_detail_4x4(luma4x4 + detail_off, stride4, target_y);
                            has_detail_computed = 1;
                            if (has_detail) {
                                have_raw = mve_read_y0l2_block_u8(
                                    y0l2_page_ptrs, y0l2_page_count, y0l2_va_base_off,
                                    w, h, y0l2_stride, mx, my, pcm8, use_avx2
                                );
                            } else {
                                have_raw = mve_read_y0l2_detailed_block_u8(
                                    y0l2_page_ptrs, y0l2_page_count, y0l2_va_base_off,
                                    w, h, y0l2_stride, mx, my, pcm8,
                                    luma4x4, detail_off, stride4, use_avx2
                                );
                            }
                        }
                    }
                }
            } else if (check_promotion) {
                if (has_pcm_src && can_promote) {
                    have_raw = mve_read_y0l2_detailed_block_u8(
                        y0l2_page_ptrs, y0l2_page_count, y0l2_va_base_off,
                        w, h, y0l2_stride, mx, my, pcm8,
                        luma4x4, detail_off, stride4, use_avx2
                    );
                }
                promote = have_raw;
                skip_ok = !promote;
            } else if (has_pcm_src && can_spend) {
                if (constant_rate) {
                    have_raw = mve_read_y0l2_block_u8(
                        y0l2_page_ptrs, y0l2_page_count, y0l2_va_base_off,
                        w, h, y0l2_stride, mx, my, pcm8, use_avx2
                    );
                } else if (luma4x4 != NULL) {
                    has_detail = avc_has_coarse_detail_4x4(luma4x4 + detail_off, stride4, target_y);
                    has_detail_computed = 1;
                    if (has_detail) {
                        have_raw = mve_read_y0l2_block_u8(
                            y0l2_page_ptrs, y0l2_page_count, y0l2_va_base_off,
                            w, h, y0l2_stride, mx, my, pcm8, use_avx2
                        );
                    } else {
                        have_raw = mve_read_y0l2_detailed_block_u8(
                            y0l2_page_ptrs, y0l2_page_count, y0l2_va_base_off,
                            w, h, y0l2_stride, mx, my, pcm8,
                            luma4x4, detail_off, stride4, use_avx2
                        );
                    }
                }
            }

            if (skip_ok) {
                memcpy(cur_edges + edge, prev_edges + edge, 10u);
                if (has_prior_pcm && cur_pcm_offsets != NULL && cur_pcm_slab != NULL && prev_pcm_slab != NULL) {
                    if (pcm_slab_used + 384 > cur_pcm_slab_cap) { free(heap_pre_match); return -3; }
                    memcpy(cur_pcm_slab + pcm_slab_used, prev_pcm_slab + prior_pcm_off, 384u);
                    cur_pcm_offsets[idx] = pcm_slab_used;
                    pcm_slab_used += 384;
                }
                for (int32_t col = 0; col < 4; ++col) {
                    top_luma[first_col + col] = prev_edges[edge + col];
                    left_luma[col] = prev_edges[edge + 4 + col];
                }
                rec_cb[mx] = prev_edges[edge + 8];
                rec_cr[mx] = prev_edges[edge + 9];
                if (track_chroma) {
                    int32_t cbase = mx << 4;
                    if (prev_chroma_edges != NULL) {
                        memcpy(chroma_top + cbase, prev_chroma_edges + idx * 32, 16u);
                        memcpy(chroma_left, prev_chroma_edges + idx * 32 + 16, 16u);
                    } else {
                        memset(chroma_top + cbase, prev_edges[edge + 8], 8u);
                        memset(chroma_left, prev_edges[edge + 8], 8u);
                        memset(chroma_top + cbase + 8, prev_edges[edge + 9], 8u);
                        memset(chroma_left + 8, prev_edges[edge + 9], 8u);
                    }
                    if (cur_chroma_edges != NULL) {
                        memcpy(cur_chroma_edges + idx * 32, chroma_top + cbase, 16u);
                        memcpy(cur_chroma_edges + idx * 32 + 16, chroma_left, 16u);
                    }
                }
                pcm_above[mx] = 0u;
                pcm_left = 0;
                skip_run++;
                continue;
            }

            if (predictive) {
                bw_write_ue(&bw, skip_run);
                skip_run = 0;
            }

            const int32_t was_pcm_above = pcm_above[mx];
            const int32_t was_pcm_left = pcm_left;
            const int32_t pcm_cand = (have_raw && can_spend);
            const int32_t use_pcm = pcm_cand && (constant_rate || promote);

            if (!use_pcm && !has_detail_computed && luma4x4 != NULL) {
                has_detail = avc_has_coarse_detail_4x4(luma4x4 + detail_off, stride4, target_y);
            }

            const int32_t emit_pcm = pcm_cand;
            pcm_above[mx] = (uint8_t)emit_pcm;
            pcm_left = emit_pcm;

            if (emit_pcm) {
                if (cur_pcm_offsets != NULL && cur_pcm_slab != NULL) {
                    if (pcm_slab_used + 384 > cur_pcm_slab_cap) { free(heap_pre_match); return -3; }
                    memcpy(cur_pcm_slab + pcm_slab_used, pcm8, 384u);
                    cur_pcm_offsets[idx] = pcm_slab_used;
                    pcm_slab_used += 384;
                }
                bw_write_ue(&bw, predictive ? 30 : 25);
                bw_write_pcm8_u8(&bw, pcm8, use_avx2);
                for (int32_t i = 0; i < 4; ++i) {
                    int32_t b_off = 240 + i * 4;
                    int32_t bottom = (int32_t)pcm8[b_off] + pcm8[b_off + 1] + pcm8[b_off + 2] + pcm8[b_off + 3];
                    int32_t r_base = i * 64 + 15;
                    int32_t right  = (int32_t)pcm8[r_base] + pcm8[r_base + 16] + pcm8[r_base + 32] + pcm8[r_base + 48];
                    top_luma[first_col + i] = (bottom + 2) >> 2;
                    left_luma[i] = (right + 2) >> 2;
                }
                int32_t cb_sum = 0, cr_sum = 0;
                for (int32_t i = 0; i < 64; ++i) {
                    cb_sum += (int32_t)pcm8[256 + i];
                    cr_sum += (int32_t)pcm8[320 + i];
                }
                rec_cb[mx] = (cb_sum + 32) >> 6;
                rec_cr[mx] = (cr_sum + 32) >> 6;
                if (track_chroma) {
                    int32_t tb0 = mx << 4;
                    memcpy(chroma_top + tb0, pcm8 + 312, 8u);
                    memcpy(chroma_top + tb0 + 8, pcm8 + 376, 8u);
                    for (int32_t i = 0; i < 8; ++i) {
                        chroma_left[i]     = pcm8[256 + (i << 3) + 7];
                        chroma_left[8 + i] = pcm8[320 + (i << 3) + 7];
                    }
                    if (cur_chroma_edges != NULL) {
                        memcpy(cur_chroma_edges + idx * 32, chroma_top + tb0, 16u);
                        memcpy(cur_chroma_edges + idx * 32 + 16, chroma_left, 16u);
                    }
                }
                if (cur_edges != NULL) {
                    for (int32_t i = 0; i < 4; ++i) {
                        cur_edges[edge + i]     = (uint8_t)top_luma[first_col + i];
                        cur_edges[edge + 4 + i] = (uint8_t)left_luma[i];
                    }
                    cur_edges[edge + 8] = (uint8_t)rec_cb[mx];
                    cur_edges[edge + 9] = (uint8_t)rec_cr[mx];
                }
                continue;
            }

            int32_t dc_y = 0;
            if (has_detail && luma4x4 != NULL) {
                if (__builtin_expect(mx > 0 && my > 0, 1)) {
                    const uint8_t* p0 = luma4x4 + detail_off;
                    const uint8_t* p1 = p0 + stride4;
                    const uint8_t* p2 = p1 + stride4;
                    const uint8_t* p3 = p2 + stride4;
                    int32_t tl0 = top_luma[first_col + 0];
                    int32_t tl1 = top_luma[first_col + 1];
                    int32_t tl2 = top_luma[first_col + 2];
                    int32_t tl3 = top_luma[first_col + 3];
                    int32_t ll0 = left_luma[0];
                    int32_t ll1 = left_luma[1];
                    int32_t ll2 = left_luma[2];
                    int32_t ll3 = left_luma[3];
                    #define Q4_STEP(BLK, SAMP, TV, LV) do { \
                        int32_t _pr = ((TV) + (LV) + 1) >> 1; \
                        int32_t _di = (int32_t)(SAMP) - _pr + 255; \
                        levels4x4[(BLK)] = g_q4_level[_di]; \
                        int32_t _rc = clamp_u8_i32(_pr + g_q4_rec_delta[_di]); \
                        (TV) = _rc; (LV) = _rc; \
                    } while (0)
                    Q4_STEP( 0, p0[0], tl0, ll0);
                    Q4_STEP( 1, p0[1], tl1, ll0);
                    Q4_STEP( 2, p1[0], tl0, ll1);
                    Q4_STEP( 3, p1[1], tl1, ll1);
                    Q4_STEP( 4, p0[2], tl2, ll0);
                    Q4_STEP( 5, p0[3], tl3, ll0);
                    Q4_STEP( 6, p1[2], tl2, ll1);
                    Q4_STEP( 7, p1[3], tl3, ll1);
                    Q4_STEP( 8, p2[0], tl0, ll2);
                    Q4_STEP( 9, p2[1], tl1, ll2);
                    Q4_STEP(10, p3[0], tl0, ll3);
                    Q4_STEP(11, p3[1], tl1, ll3);
                    Q4_STEP(12, p2[2], tl2, ll2);
                    Q4_STEP(13, p2[3], tl3, ll2);
                    Q4_STEP(14, p3[2], tl2, ll3);
                    Q4_STEP(15, p3[3], tl3, ll3);
                    #undef Q4_STEP
                    top_luma[first_col + 0] = tl0;
                    top_luma[first_col + 1] = tl1;
                    top_luma[first_col + 2] = tl2;
                    top_luma[first_col + 3] = tl3;
                    left_luma[0] = ll0;
                    left_luma[1] = ll1;
                    left_luma[2] = ll2;
                    left_luma[3] = ll3;
                } else {
                    for (int32_t block = 0; block < 16; ++block) {
                        int32_t bx = ((block >> 2) & 1) * 2 + (block & 1);
                        int32_t by = (block >> 3) * 2 + ((block >> 1) & 1);
                        int32_t x = first_col + bx;
                        int32_t y = first_row + by;
                        int32_t pred;
                        if (x == 0 && y == 0) pred = 128;
                        else if (x == 0) pred = top_luma[x];
                        else if (y == 0) pred = left_luma[by];
                        else pred = (top_luma[x] + left_luma[by] + 1) >> 1;
                        int32_t di = (int32_t)luma4x4[y * stride4 + x] - pred + 255;
                        levels4x4[block] = g_q4_level[di];
                        int32_t rec = clamp_u8_i32(pred + g_q4_rec_delta[di]);
                        top_luma[x] = rec;
                        left_luma[by] = rec;
                    }
                }
            } else {
                int32_t top_sum = top_luma[first_col] + top_luma[first_col + 1] + top_luma[first_col + 2] + top_luma[first_col + 3];
                int32_t left_sum = left_luma[0] + left_luma[1] + left_luma[2] + left_luma[3];
                int32_t pred;
                if (mx == 0 && my == 0) pred = 128;
                else if (mx == 0) pred = (top_sum + 2) >> 2;
                else if (my == 0) pred = (left_sum + 2) >> 2;
                else pred = (top_sum + left_sum + 4) >> 3;
                dc_y = ((target_y - pred) * 64) / 40;
                int32_t rec = clamp_i32(pred + ashr6_i32(dc_y * 40 + 32), 0, 255);
                top_luma[first_col] = rec;
                top_luma[first_col + 1] = rec;
                top_luma[first_col + 2] = rec;
                top_luma[first_col + 3] = rec;
                left_luma[0] = rec;
                left_luma[1] = rec;
                left_luma[2] = rec;
                left_luma[3] = rec;
            }

            int32_t dc_cb = 0, dc_cr = 0;
            int32_t chroma_mode;
#if FUJI_X86_64
            if (track_chroma && use_sse2) {
                __m128i cl = _mm_loadu_si128((const __m128i*)chroma_left);
                __m128i ct = _mm_loadu_si128((const __m128i*)(chroma_top + (mx << 4)));
                if (mx == 0) chroma_mode = (my == 0) ? 0 : 2;
                else if (my == 0) chroma_mode = 1;
                else chroma_mode = (chroma_variation_vec(cl) <= chroma_variation_vec(ct)) ? 1 : 2;

                if (has_chroma) {
                    int32_t pred_cb, pred_cr;
                    __m128i src_vec;
                    const __m128i zero = _mm_setzero_si128();
                    if (chroma_mode == 0) {
                        src_vec = zero;
                        pred_cb = 128;
                        pred_cr = 128;
                    } else {
                        src_vec = (chroma_mode == 1) ? cl : ct;
                        __m128i sad = _mm_sad_epu8(src_vec, zero);
                        pred_cb = (_mm_cvtsi128_si32(sad) + 4) >> 3;
                        pred_cr = (_mm_cvtsi128_si32(_mm_srli_si128(sad, 8)) + 4) >> 3;
                    }
                    int32_t t_cb = mb_cb[idx];
                    int32_t t_cr = mb_cr[idx];
                    dc_cb = ((t_cb - pred_cb) * 64) / 80;
                    dc_cr = ((t_cr - pred_cr) * 64) / 80;
                    int32_t act_cb = ashr6_i32(dc_cb * 80 + 32);
                    int32_t act_cr = ashr6_i32(dc_cr * 80 + 32);
                    rec_cb[mx] = clamp_i32(pred_cb + act_cb, 0, 255);
                    rec_cr[mx] = clamp_i32(pred_cr + act_cr, 0, 255);

                    __m128i nt, nl;
                    if (chroma_mode == 0) {
                        uint8_t vcb = clamp_u8_i32(128 + act_cb);
                        uint8_t vcr = clamp_u8_i32(128 + act_cr);
                        __m128i nv = _mm_set_epi64x((long long)((uint64_t)vcr * 0x0101010101010101ULL),
                                                    (long long)((uint64_t)vcb * 0x0101010101010101ULL));
                        nt = nv;
                        nl = nv;
                    } else {
                        __m128i nv;
                        if ((act_cb | act_cr) == 0) {
                            nv = src_vec;
                        } else {
                            __m128i lo = _mm_add_epi16(_mm_unpacklo_epi8(src_vec, zero), _mm_set1_epi16((int16_t)act_cb));
                            __m128i hi = _mm_add_epi16(_mm_unpackhi_epi8(src_vec, zero), _mm_set1_epi16((int16_t)act_cr));
                            nv = _mm_packus_epi16(lo, hi);
                        }
                        uint8_t cb7 = (uint8_t)((uint32_t)_mm_extract_epi16(nv, 3) >> 8);
                        uint8_t cr7 = (uint8_t)((uint32_t)_mm_extract_epi16(nv, 7) >> 8);
                        __m128i rep = _mm_set_epi64x((long long)((uint64_t)cr7 * 0x0101010101010101ULL),
                                                     (long long)((uint64_t)cb7 * 0x0101010101010101ULL));
                        nt = (chroma_mode == 1) ? rep : nv;
                        nl = (chroma_mode == 1) ? nv  : rep;
                    }
                    _mm_storeu_si128((__m128i*)(chroma_top + (mx << 4)), nt);
                    _mm_storeu_si128((__m128i*)chroma_left, nl);
                    if (cur_chroma_edges != NULL) {
                        _mm_storeu_si128((__m128i*)(cur_chroma_edges + idx * 32), nt);
                        _mm_storeu_si128((__m128i*)(cur_chroma_edges + idx * 32 + 16), nl);
                    }
                } else {
                    rec_cb[mx] = 128;
                    rec_cr[mx] = 128;
                    if (cur_chroma_edges != NULL) {
                        _mm_storeu_si128((__m128i*)(cur_chroma_edges + idx * 32), ct);
                        _mm_storeu_si128((__m128i*)(cur_chroma_edges + idx * 32 + 16), cl);
                    }
                }
            } else
#endif
            {
                if (track_chroma) {
                    if (mx == 0) chroma_mode = (my == 0) ? 0 : 2;
                    else if (my == 0) chroma_mode = 1;
                    else chroma_mode = (chroma_variation(chroma_left) <= chroma_variation(chroma_top + (mx << 4))) ? 1 : 2;
                } else {
                    chroma_mode = (mx > 0) ? 1 : ((my > 0) ? 2 : 0);
                }

                if (has_chroma) {
                    int32_t pred_cb, pred_cr;
                    if (track_chroma) {
                        pred_cb = chroma_mean(chroma_top, chroma_left, mx, 0, chroma_mode);
                        pred_cr = chroma_mean(chroma_top, chroma_left, mx, 1, chroma_mode);
                    } else {
                        pred_cb = (chroma_mode == 1) ? rec_cb[mx - 1] : ((chroma_mode == 2) ? rec_cb[mx] : 128);
                        pred_cr = (chroma_mode == 1) ? rec_cr[mx - 1] : ((chroma_mode == 2) ? rec_cr[mx] : 128);
                    }
                    int32_t t_cb = mb_cb[idx];
                    int32_t t_cr = mb_cr[idx];
                    dc_cb = ((t_cb - pred_cb) * 64) / 80;
                    dc_cr = ((t_cr - pred_cr) * 64) / 80;
                    int32_t act_cb = ashr6_i32(dc_cb * 80 + 32);
                    int32_t act_cr = ashr6_i32(dc_cr * 80 + 32);
                    rec_cb[mx] = clamp_i32(pred_cb + act_cb, 0, 255);
                    rec_cr[mx] = clamp_i32(pred_cr + act_cr, 0, 255);
                    if (track_chroma) {
                        chroma_reconstruct(chroma_top, chroma_left, mx, 0, chroma_mode, act_cb);
                        chroma_reconstruct(chroma_top, chroma_left, mx, 1, chroma_mode, act_cr);
                    }
                } else {
                    rec_cb[mx] = 128;
                    rec_cr[mx] = 128;
                }
                if (track_chroma && cur_chroma_edges != NULL) {
                    memcpy(cur_chroma_edges + idx * 32, chroma_top + (mx << 4), 16u);
                    memcpy(cur_chroma_edges + idx * 32 + 16, chroma_left, 16u);
                }
            }

            const int32_t encode_chroma_dc = (dc_cb != 0 || dc_cr != 0);
            if (cur_edges != NULL) {
                for (int32_t i = 0; i < 4; ++i) {
                    cur_edges[edge + i]     = (uint8_t)top_luma[first_col + i];
                    cur_edges[edge + 4 + i] = (uint8_t)left_luma[i];
                }
                cur_edges[edge + 8] = (uint8_t)rec_cb[mx];
                cur_edges[edge + 9] = (uint8_t)rec_cr[mx];
            }

            const int32_t intra_type_base = predictive ? 5 : 0;
            if (has_detail) {
                bw_write_ue(&bw, intra_type_base);
                bw_write_bits_raw(&bw, 0xFFFFULL, 16);
                bw_write_ue(&bw, chroma_mode);
                bw_write_ue(&bw, encode_chroma_dc ? 1 : 2);
                bw_write_se(&bw, 0);
                if (__builtin_expect(!was_pcm_left && !was_pcm_above, 1)) {
                    for (int32_t block = 0; block < 16; ++block) {
                        bw_write_cavlc_single_dc0(&bw, levels4x4[block], 0, 0);
                    }
                } else {
                    static const uint8_t k_blk_edge[16] = { 3, 2, 1, 0, 2, 2, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0 };
                    const int32_t pmask = (was_pcm_left ? 1 : 0) | (was_pcm_above ? 2 : 0);
                    for (int32_t block = 0; block < 16; ++block) {
                        int pcm_nb = (k_blk_edge[block] & pmask) != 0;
                        bw_write_cavlc_single_dc0(&bw, levels4x4[block], 0, pcm_nb);
                    }
                }
            } else {
                bw_write_ue(&bw, intra_type_base + (encode_chroma_dc ? 7 : 3));
                bw_write_ue(&bw, chroma_mode);
                bw_write_se(&bw, 0);
                bw_write_cavlc_single_dc0(&bw, dc_y, 0, was_pcm_above || was_pcm_left);
            }

            if (encode_chroma_dc) {
                bw_write_cavlc_single_dc0(&bw, dc_cb, 1, 0);
                bw_write_cavlc_single_dc0(&bw, dc_cr, 1, 0);
            }
        }
    }

    if (skip_run > 0) bw_write_ue(&bw, skip_run);
    bw_write_rbsp_trailing_bits(&bw);
    free(heap_pre_match);
    if (bw.overflow) return -2;
    if (out_cur_pcm_used != NULL) *out_cur_pcm_used = pcm_slab_used;
    return bw.pos;
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_mve_write_runs(
    const uint8_t* src,
    int32_t len,
    const uint64_t* run_ptrs,
    const int32_t* run_lens,
    int32_t run_count
) {
    if (!src || len < 0 || !run_ptrs || !run_lens || run_count < 0) return -1;
    int32_t off = 0;
    for (int32_t i = 0; i < run_count && off < len; ++i) {
        int32_t cap = run_lens[i];
        uint64_t ptr = run_ptrs[i];
        if (cap <= 0 || ptr == 0u) return -1;
        int32_t take = len - off;
        if (take > cap) take = cap;
        memcpy((void*)(uintptr_t)ptr, src + off, (size_t)take);
        off += take;
    }
    return (off == len) ? 0 : -1;
}

/* ============================================================================
 * Phase 4 Playback & 102MP RESZ (0xFFF7E000) Kernels:
 * 1. fuji_isp_scale_yyuv422_bilinear_mt (bilinear / box-decim / nearest + inline margin norm)
 * 2. fuji_isp_unpack_movie_tiles_y0l2_to_yyuv422 (10-bit 2x2 Y0L2 -> packed YYUV422)
 * ============================================================================ */

static inline uint32_t norm_yyuv_margin_word(uint32_t w) {
    return (w == 0u || w == 0x00008080u) ? 0x80800000u : w;
}

static inline uint32_t read_norm_yyuv_word(const uint8_t* src, int64_t src_len, int64_t pair_off, int32_t pair_col, int32_t src_stride) {
    if (pair_off >= 0 && pair_off + 4 <= src_len && pair_col + 3 < src_stride) {
        uint32_t w;
        memcpy(&w, src + pair_off, 4u);
        return norm_yyuv_margin_word(w);
    }
    uint32_t y0 = (pair_off >= 0 && pair_off < src_len) ? (uint32_t)src[pair_off] : 0u;
    uint32_t y1 = (pair_off + 1 >= 0 && pair_off + 1 < src_len) ? (uint32_t)src[pair_off + 1] : 0u;
    uint32_t u  = (pair_col + 2 < src_stride && pair_off + 2 >= 0 && pair_off + 2 < src_len) ? (uint32_t)src[pair_off + 2] : 128u;
    uint32_t v  = (pair_col + 3 < src_stride && pair_off + 3 >= 0 && pair_off + 3 < src_len) ? (uint32_t)src[pair_off + 3] : 128u;
    if (pair_off >= 0 && pair_off + 4 <= src_len) {
        uint32_t raw;
        memcpy(&raw, src + pair_off, 4u);
        if (raw == 0u || raw == 0x00008080u) return 0x80800000u;
    }
    return y0 | (y1 << 8) | (u << 16) | (v << 24);
}

static inline void sample_yyuv_box(
    const uint8_t* src, int64_t src_len, int32_t src_stride,
    int32_t bx, int32_t by, int32_t x_limit, int32_t y_limit,
    int32_t step_x, int32_t step_y,
    int32_t* out_y, int32_t* out_u, int32_t* out_v
) {
    if (step_x == 1 && step_y == 1) {
        int32_t pair_col = (bx & ~1) * 2;
        int64_t pair_off = (int64_t)by * (int64_t)src_stride + (int64_t)pair_col;
        uint32_t w = read_norm_yyuv_word(src, src_len, pair_off, pair_col, src_stride);
        *out_y = (int32_t)((bx & 1) ? ((w >> 8) & 0xFFu) : (w & 0xFFu));
        *out_u = (int32_t)((w >> 16) & 0xFFu);
        *out_v = (int32_t)((w >> 24) & 0xFFu);
        return;
    }
    int32_t x_end = bx + step_x;
    if (x_end > x_limit) x_end = x_limit;
    int32_t y_end = by + step_y;
    if (y_end > y_limit) y_end = y_limit;
    int32_t sum_y = 0, sum_u = 0, sum_v = 0, count = 0;
    for (int32_t yy = by; yy < y_end; ++yy) {
        int64_t row_off = (int64_t)yy * (int64_t)src_stride;
        int32_t xx = bx;
        while (xx < x_end) {
            int32_t pair_col = (xx & ~1) * 2;
            uint32_t w = read_norm_yyuv_word(src, src_len, row_off + (int64_t)pair_col, pair_col, src_stride);
            int32_t u_val = (int32_t)((w >> 16) & 0xFFu);
            int32_t v_val = (int32_t)((w >> 24) & 0xFFu);
            if ((xx & 1) == 0 && xx + 1 < x_end) {
                sum_y += (int32_t)(w & 0xFFu) + (int32_t)((w >> 8) & 0xFFu);
                sum_u += u_val * 2;
                sum_v += v_val * 2;
                count += 2;
                xx += 2;
            } else {
                sum_y += (int32_t)((xx & 1) ? ((w >> 8) & 0xFFu) : (w & 0xFFu));
                sum_u += u_val;
                sum_v += v_val;
                count += 1;
                xx += 1;
            }
        }
    }
    if (count == 0) {
        *out_y = 0; *out_u = 128; *out_v = 128;
    } else {
        *out_y = sum_y / count;
        *out_u = sum_u / count;
        *out_v = sum_v / count;
    }
}

static inline int32_t bilinear_u8(int32_t c00, int32_t c10, int32_t c01, int32_t c11, double fx, double fy) {
    double top = (double)c00 + (double)(c10 - c00) * fx;
    double bot = (double)c01 + (double)(c11 - c01) * fx;
    int32_t v = (int32_t)(top + (bot - top) * fy + 0.5);
    return clamp_i32(v, 0, 255);
}

typedef struct {
    const uint8_t* src;
    int64_t src_len;
    uint8_t* dst;
    int32_t src_stride;
    int32_t dst_stride;
    int32_t crop_x;
    int32_t crop_y;
    int32_t crop_w;
    int32_t crop_h;
    int32_t effective_crop_w;
    int32_t dst_w;
    int32_t dst_h;
    int32_t step_x;
    int32_t step_y;
    int32_t mode;
    const int32_t* xa;
    const int32_t* xb;
    const double* fx;
} resz_yyuv_ctx;

static void resz_yyuv_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const resz_yyuv_ctx* c = (const resz_yyuv_ctx*)vctx;
    int32_t y_start = (int32_t)(((int64_t)task_idx * (int64_t)c->dst_h) / (int64_t)num_tasks);
    int32_t y_end   = (int32_t)(((int64_t)(task_idx + 1) * (int64_t)c->dst_h) / (int64_t)num_tasks);
    const int32_t max_src_y = c->crop_y + c->crop_h - 1;
    const int32_t x_limit = c->crop_x + c->crop_w;
    const int32_t y_limit = c->crop_y + c->crop_h;

    if (c->mode == 1) {
        /* Nearest-neighbor fast path (102MP / >16 MiB surfaces) */
        const int32_t fast_copy = (c->effective_crop_w == c->dst_w && (c->crop_x & 1) == 0 && (c->dst_w & 1) == 0);
        for (int32_t dy = y_start; dy < y_end; ++dy) {
            int32_t sy = (c->dst_h == 1) ? c->crop_y : c->crop_y + (int32_t)(((int64_t)dy * (int64_t)(c->crop_h - 1)) / (int64_t)(c->dst_h - 1));
            int64_t srow = (int64_t)sy * (int64_t)c->src_stride;
            uint8_t* drow = c->dst + (int64_t)dy * (int64_t)c->dst_stride;
            if (fast_copy) {
                int32_t pairs = c->dst_w >> 1;
                int32_t base_col = c->crop_x * 2;
                for (int32_t p = 0; p < pairs; ++p) {
                    int32_t col = base_col + p * 4;
                    uint32_t w = read_norm_yyuv_word(c->src, c->src_len, srow + (int64_t)col, col, c->src_stride);
                    memcpy(drow + p * 4, &w, 4u);
                }
            } else {
                int32_t dx = 0;
                while (dx < c->dst_w) {
                    int32_t x0 = c->xa[dx];
                    int32_t col0 = (x0 & ~1) * 2;
                    uint32_t w0 = read_norm_yyuv_word(c->src, c->src_len, srow + (int64_t)col0, col0, c->src_stride);
                    uint8_t y0 = (uint8_t)((x0 & 1) ? ((w0 >> 8) & 0xFFu) : (w0 & 0xFFu));
                    int32_t p = dx * 2;
                    if (dx + 1 < c->dst_w) {
                        int32_t x1 = c->xa[dx + 1];
                        int32_t col1 = (x1 & ~1) * 2;
                        uint32_t w1 = (col1 == col0) ? w0 : read_norm_yyuv_word(c->src, c->src_len, srow + (int64_t)col1, col1, c->src_stride);
                        uint8_t y1 = (uint8_t)((x1 & 1) ? ((w1 >> 8) & 0xFFu) : (w1 & 0xFFu));
                        drow[p]     = y0;
                        drow[p + 1] = y1;
                        drow[p + 2] = (uint8_t)((w0 >> 16) & 0xFFu);
                        drow[p + 3] = (uint8_t)((w0 >> 24) & 0xFFu);
                    } else {
                        drow[p]     = y0;
                        drow[p + 1] = y0;
                    }
                    dx += 2;
                }
            }
        }
        return;
    }

    /* Mode 0: Bilinear (+ optional box decimation when step_x > 1 || step_y > 1) */
    const double inv_step_y = 1.0 / (double)c->step_y;
    for (int32_t dy = y_start; dy < y_end; ++dy) {
        double sy = (c->dst_h == 1) ? (double)c->crop_y : (double)c->crop_y + ((double)dy * (double)(c->crop_h - 1)) / (double)(c->dst_h - 1);
        int32_t y0 = clamp_i32((int32_t)sy, c->crop_y, max_src_y);
        int32_t y1 = clamp_i32(y0 + c->step_y, c->crop_y, max_src_y);
        double fy = (sy - (double)y0) * inv_step_y;
        if (fy < 0.0) fy = 0.0; else if (fy > 1.0) fy = 1.0;

        uint8_t* drow = c->dst + (int64_t)dy * (int64_t)c->dst_stride;
        int32_t dx = 0;
        while (dx < c->dst_w) {
            int32_t x0a = c->xa[dx], x0b = c->xb[dx];
            double fx0 = c->fx[dx];
            int32_t y00, u00, v00, y10, u10, v10, y01, u01, v01, y11, u11, v11;
            sample_yyuv_box(c->src, c->src_len, c->src_stride, x0a, y0, x_limit, y_limit, c->step_x, c->step_y, &y00, &u00, &v00);
            sample_yyuv_box(c->src, c->src_len, c->src_stride, x0b, y0, x_limit, y_limit, c->step_x, c->step_y, &y10, &u10, &v10);
            sample_yyuv_box(c->src, c->src_len, c->src_stride, x0a, y1, x_limit, y_limit, c->step_x, c->step_y, &y01, &u01, &v01);
            sample_yyuv_box(c->src, c->src_len, c->src_stride, x0b, y1, x_limit, y_limit, c->step_x, c->step_y, &y11, &u11, &v11);
            int32_t out_y0 = bilinear_u8(y00, y10, y01, y11, fx0, fy);
            int32_t out_u0 = bilinear_u8(u00, u10, u01, u11, fx0, fy);
            int32_t out_v0 = bilinear_u8(v00, v10, v01, v11, fx0, fy);

            int32_t p = dx * 2;
            if (dx + 1 < c->dst_w) {
                int32_t x1a = c->xa[dx + 1], x1b = c->xb[dx + 1];
                double fx1 = c->fx[dx + 1];
                int32_t ry00, ru00, rv00, ry10, ru10, rv10, ry01, ru01, rv01, ry11, ru11, rv11;
                sample_yyuv_box(c->src, c->src_len, c->src_stride, x1a, y0, x_limit, y_limit, c->step_x, c->step_y, &ry00, &ru00, &rv00);
                sample_yyuv_box(c->src, c->src_len, c->src_stride, x1b, y0, x_limit, y_limit, c->step_x, c->step_y, &ry10, &ru10, &rv10);
                sample_yyuv_box(c->src, c->src_len, c->src_stride, x1a, y1, x_limit, y_limit, c->step_x, c->step_y, &ry01, &ru01, &rv01);
                sample_yyuv_box(c->src, c->src_len, c->src_stride, x1b, y1, x_limit, y_limit, c->step_x, c->step_y, &ry11, &ru11, &rv11);
                int32_t out_y1 = bilinear_u8(ry00, ry10, ry01, ry11, fx1, fy);
                int32_t out_u1 = bilinear_u8(ru00, ru10, ru01, ru11, fx1, fy);
                int32_t out_v1 = bilinear_u8(rv00, rv10, rv01, rv11, fx1, fy);
                drow[p]     = (uint8_t)out_y0;
                drow[p + 1] = (uint8_t)out_y1;
                drow[p + 2] = (uint8_t)clamp_i32((out_u0 + out_u1) / 2, 0, 255);
                drow[p + 3] = (uint8_t)clamp_i32((out_v0 + out_v1) / 2, 0, 255);
            } else {
                drow[p]     = (uint8_t)out_y0;
                drow[p + 1] = (uint8_t)out_y0;
            }
            dx += 2;
        }
    }
}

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
) {
    if (!src || !dst || src_len <= 0 || src_stride < 2 || dst_stride < dst_w * 2) return -1;
    if (crop_x < 0 || crop_y < 0 || crop_w < 1 || crop_h < 1 || effective_crop_w < 1) return -2;
    if (dst_w < 1 || dst_h < 1 || step_x < 1 || step_y < 1 || (mode != 0 && mode != 1)) return -3;

    int32_t stack_xa[2048];
    int32_t stack_xb[2048];
    double  stack_fx[2048];
    int32_t* xa = (dst_w <= 2048) ? stack_xa : (int32_t*)malloc((size_t)dst_w * sizeof(int32_t));
    int32_t* xb = (mode == 0) ? ((dst_w <= 2048) ? stack_xb : (int32_t*)malloc((size_t)dst_w * sizeof(int32_t))) : NULL;
    double*  fx = (mode == 0) ? ((dst_w <= 2048) ? stack_fx : (double*)malloc((size_t)dst_w * sizeof(double))) : NULL;
    if (!xa || (mode == 0 && (!xb || !fx))) {
        if (xa != stack_xa) free(xa);
        if (xb && xb != stack_xb) free(xb);
        if (fx && fx != stack_fx) free(fx);
        return -4;
    }

    const int32_t max_src_x = crop_x + effective_crop_w - 1;
    if (mode == 1) {
        for (int32_t x = 0; x < dst_w; ++x) {
            xa[x] = (dst_w == 1) ? crop_x : crop_x + (int32_t)(((int64_t)x * (int64_t)(effective_crop_w - 1)) / (int64_t)(dst_w - 1));
        }
    } else {
        const double inv_step_x = 1.0 / (double)step_x;
        for (int32_t x = 0; x < dst_w; ++x) {
            double sx = (dst_w == 1) ? (double)crop_x : (double)crop_x + ((double)x * (double)(crop_w - 1)) / (double)(dst_w - 1);
            int32_t a = clamp_i32((int32_t)sx, crop_x, max_src_x);
            int32_t b = clamp_i32(a + step_x, crop_x, max_src_x);
            double f = (sx - (double)a) * inv_step_x;
            if (f < 0.0) f = 0.0; else if (f > 1.0) f = 1.0;
            xa[x] = a;
            xb[x] = b;
            fx[x] = f;
        }
    }

    resz_yyuv_ctx ctx;
    ctx.src = src;
    ctx.src_len = src_len;
    ctx.dst = dst;
    ctx.src_stride = src_stride;
    ctx.dst_stride = dst_stride;
    ctx.crop_x = crop_x;
    ctx.crop_y = crop_y;
    ctx.crop_w = crop_w;
    ctx.crop_h = crop_h;
    ctx.effective_crop_w = effective_crop_w;
    ctx.dst_w = dst_w;
    ctx.dst_h = dst_h;
    ctx.step_x = step_x;
    ctx.step_y = step_y;
    ctx.mode = mode;
    ctx.xa = xa;
    ctx.xb = xb;
    ctx.fx = fx;

    int64_t work = (int64_t)dst_w * (int64_t)dst_h * (int64_t)step_x * (int64_t)step_y;
    int32_t ntasks = (work >= 65536 && threads != 1) ? resolve_threads(threads, dst_h, 32) : 1;
    pool_parallel_run(ntasks, resz_yyuv_worker, &ctx);

    if (xa != stack_xa) free(xa);
    if (xb && xb != stack_xb) free(xb);
    if (fx && fx != stack_fx) free(fx);
    return 0;
}

typedef struct {
    const uint8_t* src;
    uint8_t* dst;
    int32_t src_stride;
    int32_t dst_stride;
    int32_t first_tile_row;
    int32_t crop_x;
    int32_t crop_y;
    int32_t crop_w;
    int32_t crop_h;
    int32_t width;
    int32_t height;
    int32_t one_to_one_x;
    const int32_t* x_samples;
    int simd_level;
} unpack_y0l2_ctx;

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void unpack_y0l2_row_1to1_avx2(const uint8_t* src_row, uint8_t* dst_row, int32_t pairs, int32_t odd_y) {
    const __m256i m_ff = _mm256_set1_epi32(0xFF);
    int32_t p = 0;
    for (; p + 4 <= pairs; p += 4) {
        /* 4 tiles = 32 bytes: [w0_0,w1_0, w0_1,w1_1, w0_2,w1_2, w0_3,w1_3] */
        __m256i raw = _mm256_loadu_si256((const __m256i*)(src_row + p * 8));
        /* Deinterleave even (w0) and odd (w1) 32-bit lanes within each 128-bit lane */
        __m256i w0_shuf = _mm256_shuffle_epi32(raw, _MM_SHUFFLE(2, 0, 2, 0)); /* [w0_0,w0_1, *,* | w0_2,w0_3, *,*] */
        __m256i w1_shuf = _mm256_shuffle_epi32(raw, _MM_SHUFFLE(3, 1, 3, 1)); /* [w1_0,w1_1, *,* | w1_2,w1_3, *,*] */
        __m128i w0 = _mm_unpacklo_epi64(_mm256_castsi256_si128(w0_shuf), _mm256_extracti128_si256(w0_shuf, 1));
        __m128i w1 = _mm_unpacklo_epi64(_mm256_castsi256_si128(w1_shuf), _mm256_extracti128_si256(w1_shuf, 1));
        __m128i wf = odd_y ? w1 : w0;
        __m128i m128 = _mm256_castsi256_si128(m_ff);
        __m128i y0 = _mm_and_si128(_mm_srli_epi32(wf, 2), m128);
        __m128i y1 = _mm_and_si128(_mm_srli_epi32(wf, 22), m128);
        __m128i cb = _mm_and_si128(_mm_srli_epi32(w0, 12), m128);
        __m128i cr = _mm_and_si128(_mm_srli_epi32(w1, 12), m128);
        __m128i out = _mm_or_si128(
            _mm_or_si128(y0, _mm_slli_epi32(y1, 8)),
            _mm_or_si128(_mm_slli_epi32(cb, 16), _mm_slli_epi32(cr, 24))
        );
        _mm_storeu_si128((__m128i*)(dst_row + p * 4), out);
    }
    int32_t field = odd_y ? 4 : 0;
    for (; p < pairs; ++p) {
        const uint8_t* tp = src_row + p * 8;
        uint32_t w0 = load_u32_le(tp);
        uint32_t w1 = load_u32_le(tp + 4);
        uint32_t wf = field ? w1 : w0;
        dst_row[p * 4]     = (uint8_t)(wf >> 2);
        dst_row[p * 4 + 1] = (uint8_t)(wf >> 22);
        dst_row[p * 4 + 2] = (uint8_t)(w0 >> 12);
        dst_row[p * 4 + 3] = (uint8_t)(w1 >> 12);
    }
}
#endif

static void unpack_y0l2_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const unpack_y0l2_ctx* c = (const unpack_y0l2_ctx*)vctx;
    int32_t y_start = (int32_t)(((int64_t)task_idx * (int64_t)c->height) / (int64_t)num_tasks);
    int32_t y_end   = (int32_t)(((int64_t)(task_idx + 1) * (int64_t)c->height) / (int64_t)num_tasks);
    const int32_t pairs = (c->width + 1) >> 1;

    if (c->one_to_one_x) {
        const int32_t tile_x_off = (c->crop_x >> 1) * 8;
        for (int32_t y = y_start; y < y_end; ++y) {
            int32_t sy = c->crop_y + (int32_t)(((int64_t)y * (int64_t)c->crop_h) / (int64_t)c->height);
            const uint8_t* srow = c->src + (int64_t)((sy >> 1) - c->first_tile_row) * (int64_t)c->src_stride + tile_x_off;
            uint8_t* drow = c->dst + (int64_t)y * (int64_t)c->dst_stride;
            int32_t odd_y = sy & 1;
#if FUJI_X86_64
            if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                unpack_y0l2_row_1to1_avx2(srow, drow, pairs, odd_y);
                continue;
            }
#endif
            for (int32_t p = 0; p < pairs; ++p) {
                const uint8_t* tp = srow + p * 8;
                uint32_t w0 = load_u32_le(tp);
                uint32_t w1 = load_u32_le(tp + 4);
                uint32_t wf = odd_y ? w1 : w0;
                drow[p * 4]     = (uint8_t)(wf >> 2);
                drow[p * 4 + 1] = (uint8_t)(wf >> 22);
                drow[p * 4 + 2] = (uint8_t)(w0 >> 12);
                drow[p * 4 + 3] = (uint8_t)(w1 >> 12);
            }
        }
        return;
    }

    const int32_t x_len = (c->width + 1) & ~1;
    for (int32_t y = y_start; y < y_end; ++y) {
        int32_t sy = c->crop_y + (int32_t)(((int64_t)y * (int64_t)c->crop_h) / (int64_t)c->height);
        const uint8_t* srow = c->src + (int64_t)((sy >> 1) - c->first_tile_row) * (int64_t)c->src_stride;
        int32_t field = (sy & 1) * 4;
        uint8_t* drow = c->dst + (int64_t)y * (int64_t)c->dst_stride;
        int32_t d = 0;
        for (int32_t x = 0; x < x_len; x += 2) {
            int32_t a = c->x_samples[x];
            int32_t b = c->x_samples[x + 1];
            const uint8_t* ta = srow + (a >> 1) * 8;
            const uint8_t* tb = srow + (b >> 1) * 8;
            uint32_t wa_f = load_u32_le(ta + field);
            uint32_t wb_f = load_u32_le(tb + field);
            uint32_t y0 = wa_f >> (2 + (a & 1) * 20);
            uint32_t y1 = wb_f >> (2 + (b & 1) * 20);
            uint32_t u0 = (load_u32_le(ta) >> 12) & 0xFFu;
            uint32_t u1 = (load_u32_le(tb) >> 12) & 0xFFu;
            uint32_t v0 = (load_u32_le(ta + 4) >> 12) & 0xFFu;
            uint32_t v1 = (load_u32_le(tb + 4) >> 12) & 0xFFu;
            drow[d++] = (uint8_t)y0;
            drow[d++] = (uint8_t)y1;
            drow[d++] = (uint8_t)((u0 + u1 + 1u) >> 1);
            drow[d++] = (uint8_t)((v0 + v1 + 1u) >> 1);
        }
    }
}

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
) {
    if (!src || !dst || width < 1 || height < 1 || crop_w < 1 || crop_h < 1) return -1;
    if (crop_x < 0 || crop_y < 0 || first_tile_row < 0) return -2;
    int32_t row_bytes = ((width + 1) & ~1) * 2;
    int32_t tile_row_bytes = ((crop_x + crop_w + 1) / 2) * 8;
    if (src_stride < tile_row_bytes || dst_stride < row_bytes) return -3;

    int32_t one_to_one_x = (crop_w == width && (crop_x & 1) == 0 && (width & 1) == 0);
    int32_t stack_x[4096];
    int32_t x_len = (width + 1) & ~1;
    int32_t* x_samples = NULL;
    if (!one_to_one_x) {
        x_samples = (x_len <= 4096) ? stack_x : (int32_t*)malloc((size_t)x_len * sizeof(int32_t));
        if (!x_samples) return -4;
        for (int32_t x = 0; x < x_len; ++x) {
            int32_t cx = (x < width - 1) ? x : (width - 1);
            x_samples[x] = crop_x + (int32_t)(((int64_t)cx * (int64_t)crop_w) / (int64_t)width);
        }
    }

    unpack_y0l2_ctx ctx;
    ctx.src = src;
    ctx.dst = dst;
    ctx.src_stride = src_stride;
    ctx.dst_stride = dst_stride;
    ctx.first_tile_row = first_tile_row;
    ctx.crop_x = crop_x;
    ctx.crop_y = crop_y;
    ctx.crop_w = crop_w;
    ctx.crop_h = crop_h;
    ctx.width = width;
    ctx.height = height;
    ctx.one_to_one_x = one_to_one_x;
    ctx.x_samples = x_samples;
    ctx.simd_level = get_simd_level();

    int32_t ntasks = ((int64_t)width * (int64_t)height >= 65536 && threads != 1)
        ? resolve_threads(threads, height, 32)
        : 1;
    pool_parallel_run(ntasks, unpack_y0l2_worker, &ctx);

    if (x_samples && x_samples != stack_x) free(x_samples);
    return 0;
}

#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void copy_bytes_nt_avx512(uint8_t* dst, const uint8_t* src, size_t n) {
    size_t i = 0;
    const size_t head = (64u - ((uintptr_t)dst & 63u)) & 63u;
    if (head > 0 && head <= n) {
        memcpy(dst, src, head);
        i = head;
    }
    const size_t lim256 = i + ((n - i) & ~(size_t)255u);
    for (; i < lim256; i += 256u) {
        _mm_prefetch((const char*)(src + i + 512u), _MM_HINT_T0);
        __m512i v0 = _mm512_loadu_si512((const void*)(src + i));
        __m512i v1 = _mm512_loadu_si512((const void*)(src + i + 64u));
        __m512i v2 = _mm512_loadu_si512((const void*)(src + i + 128u));
        __m512i v3 = _mm512_loadu_si512((const void*)(src + i + 192u));
        _mm512_stream_si512((__m512i*)(dst + i), v0);
        _mm512_stream_si512((__m512i*)(dst + i + 64u), v1);
        _mm512_stream_si512((__m512i*)(dst + i + 128u), v2);
        _mm512_stream_si512((__m512i*)(dst + i + 192u), v3);
    }
    const size_t lim64 = i + ((n - i) & ~(size_t)63u);
    for (; i < lim64; i += 64u) {
        __m512i v0 = _mm512_loadu_si512((const void*)(src + i));
        _mm512_stream_si512((__m512i*)(dst + i), v0);
    }
    if (i < n) {
        memcpy(dst + i, src + i, n - i);
    }
}
#endif

FUJI_AVX2_TARGET
static void copy_bytes_nt_avx2(uint8_t* dst, const uint8_t* src, size_t n) {
    size_t i = 0;
    const size_t head = (32u - ((uintptr_t)dst & 31u)) & 31u;
    if (head > 0 && head <= n) {
        memcpy(dst, src, head);
        i = head;
    }
    const size_t lim128 = i + ((n - i) & ~(size_t)127u);
    for (; i < lim128; i += 128u) {
        _mm_prefetch((const char*)(src + i + 384u), _MM_HINT_T0);
        __m256i v0 = _mm256_loadu_si256((const __m256i*)(src + i));
        __m256i v1 = _mm256_loadu_si256((const __m256i*)(src + i + 32u));
        __m256i v2 = _mm256_loadu_si256((const __m256i*)(src + i + 64u));
        __m256i v3 = _mm256_loadu_si256((const __m256i*)(src + i + 96u));
        _mm256_stream_si256((__m256i*)(dst + i), v0);
        _mm256_stream_si256((__m256i*)(dst + i + 32u), v1);
        _mm256_stream_si256((__m256i*)(dst + i + 64u), v2);
        _mm256_stream_si256((__m256i*)(dst + i + 96u), v3);
    }
    const size_t lim32 = i + ((n - i) & ~(size_t)31u);
    for (; i < lim32; i += 32u) {
        __m256i v0 = _mm256_loadu_si256((const __m256i*)(src + i));
        _mm256_stream_si256((__m256i*)(dst + i), v0);
    }
    if (i < n) {
        memcpy(dst + i, src + i, n - i);
    }
}
#endif

typedef struct {
    const uint8_t* src;
    uint8_t* dst;
    size_t row_bytes;
    size_t src_stride;
    size_t dst_stride;
    int32_t height;
    int32_t simd_level;
    int32_t use_nt;
    int32_t swizzle_mode;
} copy_strided_2d_ctx;

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void swizzle_422_row_avx2(uint8_t* dst, const uint8_t* src, size_t n, int32_t mode) {
    /* mode 1: YYUV [Y0,Y1,U,V] -> UYVY [U,Y0,V,Y1] (2,0,3,1); mode 2: UYVY -> YYUV (1,3,0,2) */
    const __m256i shuf = (mode == 1)
        ? _mm256_setr_epi8(
              2, 0, 3, 1, 6, 4, 7, 5, 10, 8, 11, 9, 14, 12, 15, 13,
              2, 0, 3, 1, 6, 4, 7, 5, 10, 8, 11, 9, 14, 12, 15, 13)
        : _mm256_setr_epi8(
              1, 3, 0, 2, 5, 7, 4, 6, 9, 11, 8, 10, 13, 15, 12, 14,
              1, 3, 0, 2, 5, 7, 4, 6, 9, 11, 8, 10, 13, 15, 12, 14);
    size_t i = 0;
    for (; i + 32u <= n; i += 32u) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(src + i));
        _mm256_storeu_si256((__m256i*)(dst + i), _mm256_shuffle_epi8(v, shuf));
    }
    if (mode == 1) {
        for (; i + 4u <= n; i += 4u) {
            uint8_t y0 = src[i], y1 = src[i + 1], u = src[i + 2], v = src[i + 3];
            dst[i] = u; dst[i + 1] = y0; dst[i + 2] = v; dst[i + 3] = y1;
        }
    } else {
        for (; i + 4u <= n; i += 4u) {
            uint8_t u = src[i], y0 = src[i + 1], v = src[i + 2], y1 = src[i + 3];
            dst[i] = y0; dst[i + 1] = y1; dst[i + 2] = u; dst[i + 3] = v;
        }
    }
}
#endif

static void swizzle_422_row_scalar(uint8_t* dst, const uint8_t* src, size_t n, int32_t mode) {
    if (mode == 1) {
        for (size_t i = 0; i + 4u <= n; i += 4u) {
            uint8_t y0 = src[i], y1 = src[i + 1], u = src[i + 2], v = src[i + 3];
            dst[i] = u; dst[i + 1] = y0; dst[i + 2] = v; dst[i + 3] = y1;
        }
    } else {
        for (size_t i = 0; i + 4u <= n; i += 4u) {
            uint8_t u = src[i], y0 = src[i + 1], v = src[i + 2], y1 = src[i + 3];
            dst[i] = y0; dst[i + 1] = y1; dst[i + 2] = u; dst[i + 3] = v;
        }
    }
}

static void copy_strided_2d_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const copy_strided_2d_ctx* c = (const copy_strided_2d_ctx*)vctx;
    const int32_t r0 = (int32_t)(((int64_t)task_idx * c->height) / num_tasks);
    const int32_t r1 = (int32_t)(((int64_t)(task_idx + 1) * c->height) / num_tasks);
    if (r0 >= r1) return;
    const size_t rb = c->row_bytes;
    const size_t s_st = c->src_stride;
    const size_t d_st = c->dst_stride;
    if (c->swizzle_mode != 0) {
        for (int32_t row = r0; row < r1; ++row) {
            const uint8_t* sp = c->src + (size_t)row * s_st;
            uint8_t* dp = c->dst + (size_t)row * d_st;
#if FUJI_X86_64
            if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                swizzle_422_row_avx2(dp, sp, rb, c->swizzle_mode);
            } else
#endif
            {
                swizzle_422_row_scalar(dp, sp, rb, c->swizzle_mode);
            }
        }
        return;
    }
#if FUJI_X86_64
    if (c->use_nt && c->simd_level >= FUJI_ISP_SIMD_AVX2) {
#if FUJI_HAS_AVX512_TARGET
        const int use_512 = (c->simd_level >= FUJI_ISP_SIMD_AVX512);
#else
        const int use_512 = 0;
#endif
        if (s_st == rb && d_st == rb) {
            const size_t off = (size_t)r0 * rb;
            const size_t len = (size_t)(r1 - r0) * rb;
#if FUJI_HAS_AVX512_TARGET
            if (use_512) copy_bytes_nt_avx512(c->dst + off, c->src + off, len);
            else
#endif
            copy_bytes_nt_avx2(c->dst + off, c->src + off, len);
        } else {
            for (int32_t row = r0; row < r1; ++row) {
                const uint8_t* sp = c->src + (size_t)row * s_st;
                uint8_t* dp = c->dst + (size_t)row * d_st;
#if FUJI_HAS_AVX512_TARGET
                if (use_512) copy_bytes_nt_avx512(dp, sp, rb);
                else
#endif
                copy_bytes_nt_avx2(dp, sp, rb);
            }
        }
        (void)use_512;
        _mm_sfence();
        return;
    }
#endif
    if (s_st == rb && d_st == rb) {
        const size_t off = (size_t)r0 * rb;
        memcpy(c->dst + off, c->src + off, (size_t)(r1 - r0) * rb);
        return;
    }
    for (int32_t row = r0; row < r1; ++row) {
        memcpy(c->dst + (size_t)row * d_st, c->src + (size_t)row * s_st, rb);
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_copy_strided_2d_ex(
    const uint8_t* src,
    int32_t src_stride,
    uint8_t* dst,
    int32_t dst_stride,
    int32_t row_bytes,
    int32_t height,
    int32_t swizzle_mode
) {
    if (!src || !dst || row_bytes <= 0 || src_stride < row_bytes || dst_stride < row_bytes || height <= 0) return -1;
    if (swizzle_mode < 0 || swizzle_mode > 2) return -1;
    if (swizzle_mode != 0 && (row_bytes & 3) != 0) return -1;
    const size_t rb = (size_t)row_bytes;
    const size_t s_st = (size_t)src_stride;
    const size_t d_st = (size_t)dst_stride;
    const int64_t total_bytes = (int64_t)height * (int64_t)row_bytes;
    const size_t src_span = (size_t)(height - 1) * s_st + rb;
    const size_t dst_span = (size_t)(height - 1) * d_st + rb;
    const uintptr_t s_addr = (uintptr_t)src;
    const uintptr_t d_addr = (uintptr_t)dst;
    const int disjoint = (s_addr + src_span <= d_addr) || (d_addr + dst_span <= s_addr);
    const int simd_level = get_simd_level();
    /* LiveView/Movie DMA rings (1–4 MiB) are read milliseconds later by LCDC/Resizer/VPU, so keep
     * them hot in L3 cache via cached memcpy; only use NT streaming stores for huge buffers (>= 16 MiB)
     * such as 102MP still capture transfers that exceed L3 capacity. */
    const int use_nt = (swizzle_mode == 0) && disjoint && (total_bytes >= 16777216LL) && (rb >= 128u);
    copy_strided_2d_ctx ctx;
    ctx.src = src;
    ctx.dst = dst;
    ctx.row_bytes = rb;
    ctx.src_stride = s_st;
    ctx.dst_stride = d_st;
    ctx.height = height;
    ctx.simd_level = simd_level;
    ctx.use_nt = use_nt;
    ctx.swizzle_mode = swizzle_mode;
    if (disjoint && total_bytes >= 524288LL && height >= 256) {
        int32_t max_t = (total_bytes >= 4194304LL) ? 4 : 2;
        int32_t ntasks = resolve_threads(max_t, height, 128);
        if (ntasks > 1) {
            pool_parallel_run(ntasks, copy_strided_2d_worker, &ctx);
            return 0;
        }
    }
    copy_strided_2d_worker(0, 1, &ctx);
    return 0;
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_copy_strided_2d(
    const uint8_t* src,
    uint8_t* dst,
    int32_t row_bytes,
    int32_t stride,
    int32_t height
) {
    return fuji_isp_copy_strided_2d_ex(src, stride, dst, stride, row_bytes, height, 0);
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void pack_decoded_y0l2_row_8bit_avx2(
    const uint8_t* y_top,
    const uint8_t* y_bot,
    const uint8_t* cb_row,
    const uint8_t* cr_row,
    int32_t half_w,
    uint8_t* out_row
) {
    const __m256i mask16 = _mm256_set1_epi32(0xFFFF);
    int32_t p = 0;
    for (; p + 8 <= half_w; p += 8) {
        __m128i yt16_raw = _mm_loadu_si128((const __m128i*)(y_top + (size_t)p * 2u));
        __m128i yb16_raw = _mm_loadu_si128((const __m128i*)(y_bot + (size_t)p * 2u));
        __m128i cb8_raw  = _mm_loadl_epi64((const __m128i*)(cb_row + p));
        __m128i cr8_raw  = _mm_loadl_epi64((const __m128i*)(cr_row + p));

        __m256i yt16 = _mm256_cvtepu8_epi16(yt16_raw);
        __m256i yb16 = _mm256_cvtepu8_epi16(yb16_raw);
        __m256i y0t  = _mm256_and_si256(yt16, mask16);
        __m256i y1t  = _mm256_srli_epi32(yt16, 16);
        __m256i y0b  = _mm256_and_si256(yb16, mask16);
        __m256i y1b  = _mm256_srli_epi32(yb16, 16);
        __m256i cb32 = _mm256_cvtepu8_epi32(cb8_raw);
        __m256i cr32 = _mm256_cvtepu8_epi32(cr8_raw);

        __m256i w0 = _mm256_or_si256(
            _mm256_slli_epi32(y0t, 2),
            _mm256_or_si256(_mm256_slli_epi32(cb32, 12), _mm256_slli_epi32(y1t, 22))
        );
        __m256i w1 = _mm256_or_si256(
            _mm256_slli_epi32(y0b, 2),
            _mm256_or_si256(_mm256_slli_epi32(cr32, 12), _mm256_slli_epi32(y1b, 22))
        );

        __m256i lo = _mm256_unpacklo_epi32(w0, w1);
        __m256i hi = _mm256_unpackhi_epi32(w0, w1);
        __m256i o0 = _mm256_permute2x128_si256(lo, hi, 0x20);
        __m256i o1 = _mm256_permute2x128_si256(lo, hi, 0x31);
        _mm256_storeu_si256((__m256i*)(out_row + (size_t)p * 8u), o0);
        _mm256_storeu_si256((__m256i*)(out_row + (size_t)p * 8u + 32u), o1);
    }
    for (; p < half_w; ++p) {
        const size_t x = (size_t)p * 2u;
        uint32_t w0 = ((uint32_t)y_top[x] << 2) | ((uint32_t)cb_row[p] << 12) | ((uint32_t)y_top[x + 1u] << 22);
        uint32_t w1 = ((uint32_t)y_bot[x] << 2) | ((uint32_t)cr_row[p] << 12) | ((uint32_t)y_bot[x + 1u] << 22);
        store_u32_le(out_row + (size_t)p * 8u, w0);
        store_u32_le(out_row + (size_t)p * 8u + 4u, w1);
    }
}
#endif

static inline uint32_t read_planar_sample10(const uint8_t* yuv, size_t idx) {
    const size_t off = idx * 2u;
    return (uint32_t)yuv[off] | (((uint32_t)yuv[off + 1u] & 3u) << 8);
}

static inline void scatter_mve_row_to_pages(
    const uint64_t* dst_page_ptrs,
    int64_t row_rel_va,
    const uint8_t* row_buf,
    int32_t row_bytes
) {
    int32_t remaining = row_bytes;
    int32_t src_off = 0;
    int64_t rel = row_rel_va;
    while (remaining > 0) {
        int32_t page_idx = (int32_t)(rel >> 12);
        int32_t page_off = (int32_t)(rel & 0xFFFLL);
        int32_t chunk = 4096 - page_off;
        if (chunk > remaining) chunk = remaining;
        uint8_t* page_ptr = (uint8_t*)(uintptr_t)dst_page_ptrs[page_idx];
        memcpy(page_ptr + page_off, row_buf + src_off, (size_t)chunk);
        src_off += chunk;
        rel += (int64_t)chunk;
        remaining -= chunk;
    }
}

typedef struct {
    const uint8_t* yuv;
    int32_t bit_depth;
    int32_t width;
    int32_t height;
    int32_t tile_rows;
    int32_t row_bytes;
    const uint64_t* dst_page_ptrs;
    int32_t dst_va_base_off;
    int32_t dst_stride;
    int use_avx2;
} mve_pack_decoded_ctx;

static void mve_pack_decoded_y0l2_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const mve_pack_decoded_ctx* c = (const mve_pack_decoded_ctx*)vctx;
    const int32_t ty0 = (int32_t)(((int64_t)task_idx * (int64_t)c->tile_rows) / (int64_t)num_tasks);
    const int32_t ty1 = (int32_t)(((int64_t)(task_idx + 1) * (int64_t)c->tile_rows) / (int64_t)num_tasks);
    if (ty0 >= ty1) return;

    uint8_t stack_row[16384];
    uint8_t* row_buf = (c->row_bytes <= (int32_t)sizeof(stack_row))
        ? stack_row
        : (uint8_t*)malloc((size_t)c->row_bytes);
    if (!row_buf) return;

    const size_t chroma_base = (size_t)c->width * (size_t)c->height;
    const size_t cr_base = chroma_base + (chroma_base >> 2);
    const int32_t half_w = c->width >> 1;

    if (c->bit_depth == 8) {
        for (int32_t ty = ty0; ty < ty1; ++ty) {
            const uint8_t* y_top = c->yuv + (size_t)(ty * 2) * (size_t)c->width;
            const uint8_t* y_bot = y_top + (size_t)c->width;
            const uint8_t* cb_row = c->yuv + chroma_base + (size_t)ty * (size_t)half_w;
            const uint8_t* cr_row = c->yuv + cr_base + (size_t)ty * (size_t)half_w;
#if FUJI_X86_64
            if (c->use_avx2) {
                pack_decoded_y0l2_row_8bit_avx2(y_top, y_bot, cb_row, cr_row, half_w, row_buf);
            } else
#endif
            {
                for (int32_t p = 0; p < half_w; ++p) {
                    const size_t x = (size_t)p * 2u;
                    uint32_t w0 = ((uint32_t)y_top[x] << 2) | ((uint32_t)cb_row[p] << 12) | ((uint32_t)y_top[x + 1u] << 22);
                    uint32_t w1 = ((uint32_t)y_bot[x] << 2) | ((uint32_t)cr_row[p] << 12) | ((uint32_t)y_bot[x + 1u] << 22);
                    store_u32_le(row_buf + (size_t)p * 8u, w0);
                    store_u32_le(row_buf + (size_t)p * 8u + 4u, w1);
                }
            }
            const int64_t row_rel_va = (int64_t)c->dst_va_base_off + (int64_t)ty * (int64_t)c->dst_stride;
            scatter_mve_row_to_pages(c->dst_page_ptrs, row_rel_va, row_buf, c->row_bytes);
        }
    } else {
        for (int32_t ty = ty0; ty < ty1; ++ty) {
            const size_t top_base = (size_t)(ty * 2) * (size_t)c->width;
            const size_t bot_base = top_base + (size_t)c->width;
            const size_t ch_row_base = (size_t)ty * (size_t)half_w;
            for (int32_t p = 0; p < half_w; ++p) {
                const size_t top = top_base + (size_t)p * 2u;
                const size_t bot = bot_base + (size_t)p * 2u;
                const size_t ch  = ch_row_base + (size_t)p;
                uint32_t w0 = read_planar_sample10(c->yuv, top)
                    | (read_planar_sample10(c->yuv, chroma_base + ch) << 10)
                    | (read_planar_sample10(c->yuv, top + 1u) << 20);
                uint32_t w1 = read_planar_sample10(c->yuv, bot)
                    | (read_planar_sample10(c->yuv, cr_base + ch) << 10)
                    | (read_planar_sample10(c->yuv, bot + 1u) << 20);
                store_u32_le(row_buf + (size_t)p * 8u, w0);
                store_u32_le(row_buf + (size_t)p * 8u + 4u, w1);
            }
            const int64_t row_rel_va = (int64_t)c->dst_va_base_off + (int64_t)ty * (int64_t)c->dst_stride;
            scatter_mve_row_to_pages(c->dst_page_ptrs, row_rel_va, row_buf, c->row_bytes);
        }
    }

    if (row_buf != stack_row) free(row_buf);
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_mve_pack_decoded_y0l2(
    const uint8_t* yuv,
    int32_t bit_depth,
    int32_t width,
    int32_t height,
    const uint64_t* dst_page_ptrs,
    int32_t dst_page_count,
    int32_t dst_va_base_off,
    int32_t dst_stride
) {
    if (!yuv || !dst_page_ptrs || width < 2 || height < 2 || (width & 1) != 0 || (height & 1) != 0) return -1;
    if (bit_depth != 8 && bit_depth != 10) return -2;
    const int32_t row_bytes = width * 4;
    if (dst_stride < row_bytes || dst_page_count <= 0 || dst_va_base_off < 0 || dst_va_base_off >= 4096) return -3;

    const int32_t tile_rows = height >> 1;
    const int64_t span = (int64_t)(tile_rows - 1) * (int64_t)dst_stride + (int64_t)row_bytes;
    const int64_t req_pages = ((int64_t)dst_va_base_off + span + 4095LL) >> 12;
    if (req_pages <= 0 || req_pages > (int64_t)dst_page_count) return -4;

    for (int32_t i = 0; i < (int32_t)req_pages; ++i) {
        if (dst_page_ptrs[i] == 0u) return -5;
    }

    mve_pack_decoded_ctx ctx;
    ctx.yuv = yuv;
    ctx.bit_depth = bit_depth;
    ctx.width = width;
    ctx.height = height;
    ctx.tile_rows = tile_rows;
    ctx.row_bytes = row_bytes;
    ctx.dst_page_ptrs = dst_page_ptrs;
    ctx.dst_va_base_off = dst_va_base_off;
    ctx.dst_stride = dst_stride;
    ctx.use_avx2 = (get_simd_level() >= FUJI_ISP_SIMD_AVX2);

    const int64_t total_out = (int64_t)tile_rows * (int64_t)row_bytes;
    int32_t ntasks = (total_out >= 262144LL && tile_rows >= 128) ? resolve_threads(0, tile_rows, 64) : 1;
    pool_parallel_run(ntasks, mve_pack_decoded_y0l2_worker, &ctx);
    return 0;
}

/* ========================================================================= */
/* Algorithm A: Strip-Streamed AVX-512 / AVX2 / SSE2 Y0L2 -> Y0L2 Tile       */
/* Resampler (Movie RESZ 0xFFF7E000, E008=0x133)                             */
/*                                                                           */
/* Paper / Algorithmic Basis:                                                */
/*   J. Ragan-Kelley, C. Barnes, A. Adams, S. Paris, F. Durand,              */
/*   S. Amarasinghe, "Halide: A Language and Compiler for Optimizing         */
/*   Parallelism, Locality, and Recomputation in Image Processing Pipelines",*/
/*   ACM PLDI 2013.                                                          */
/*   Core idea: strip-parallel row scheduling with L1-resident horizontal    */
/*   tile locality and fused SIMD bitfield extraction/repacking to avoid     */
/*   intermediate frame copies (O(1) working-set memory per thread vs        */
/*   16.8 MB intermediate gather buffer in the JVM scalar baseline).         */
/*   GFX100S adaptation: dual-dword 64-bit Y0L2 lane packing computes both   */
/*   even-row (w0: y00|cb|y01) and odd-row (w1: y10|cr|y11) 10-bit fields    */
/*   simultaneously inside 512-bit/256-bit registers without deinterleaving, */
/*   with specialized contiguous paths for 1:1 identity, 2:1 horizontal      */
/*   downscale (4K->1080p), 1:1 horizontal vertical-scale, and AVX-512/AVX2  */
/*   gather + variable-shift (vpsrlvd) general scaling, bit-exact (0-LSB).   */
/* ========================================================================= */

static inline uint64_t load_u64_le(const uint8_t* p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void store_u64_le(uint8_t* p, uint64_t v) {
    memcpy(p, &v, sizeof(v));
}

static void scale_y0l2_row_1to1_scalar(const uint8_t* s_row, uint8_t* d_row, int32_t start_p, int32_t pair_count) {
    for (int32_t p = start_p; p < pair_count; ++p) {
        uint64_t t = load_u64_le(s_row + (size_t)p * 8u);
        store_u64_le(d_row + (size_t)p * 8u, t & 0x3FFFFFFF3FFFFFFFULL);
    }
}

static void scale_y0l2_row_2to1_scalar(
    const uint8_t* top_row,
    const uint8_t* bot_row,
    uint8_t* d_row,
    int32_t start_p,
    int32_t pair_count,
    int32_t top_odd,
    int32_t bot_odd
) {
    for (int32_t p = start_p; p < pair_count; ++p) {
        const size_t off0 = (size_t)p * 16u;
        uint64_t t00 = load_u64_le(top_row + off0);
        uint64_t t01 = load_u64_le(top_row + off0 + 8u);
        uint64_t t10 = load_u64_le(bot_row + off0);
        uint64_t t11 = load_u64_le(bot_row + off0 + 8u);
        uint32_t w0_00 = (uint32_t)t00, w1_00 = (uint32_t)(t00 >> 32);
        uint32_t w0_01 = (uint32_t)t01, w1_01 = (uint32_t)(t01 >> 32);
        uint32_t w0_10 = (uint32_t)t10, w1_10 = (uint32_t)(t10 >> 32);
        uint32_t w0_11 = (uint32_t)t11, w1_11 = (uint32_t)(t11 >> 32);
        uint32_t y00 = (top_odd ? w1_00 : w0_00) & 1023u;
        uint32_t y01 = (top_odd ? w1_01 : w0_01) & 1023u;
        uint32_t y10 = (bot_odd ? w1_10 : w0_10) & 1023u;
        uint32_t y11 = (bot_odd ? w1_11 : w0_11) & 1023u;
        uint32_t cb  = (((w0_00 >> 10) & 1023u) + ((w0_01 >> 10) & 1023u) +
                        ((w0_10 >> 10) & 1023u) + ((w0_11 >> 10) & 1023u) + 2u) >> 2;
        uint32_t cr  = (((w1_00 >> 10) & 1023u) + ((w1_01 >> 10) & 1023u) +
                        ((w1_10 >> 10) & 1023u) + ((w1_11 >> 10) & 1023u) + 2u) >> 2;
        uint32_t ow0 = y00 | (cb << 10) | (y01 << 20);
        uint32_t ow1 = y10 | (cr << 10) | (y11 << 20);
        store_u32_le(d_row + (size_t)p * 8u, ow0);
        store_u32_le(d_row + (size_t)p * 8u + 4u, ow1);
    }
}

static void scale_y0l2_row_1to1x_scalar(
    const uint8_t* top_row,
    const uint8_t* bot_row,
    uint8_t* d_row,
    int32_t start_p,
    int32_t pair_count,
    int32_t top_odd,
    int32_t bot_odd
) {
    for (int32_t p = start_p; p < pair_count; ++p) {
        uint64_t t00 = load_u64_le(top_row + (size_t)p * 8u);
        uint64_t t10 = load_u64_le(bot_row + (size_t)p * 8u);
        uint32_t w0_00 = (uint32_t)t00, w1_00 = (uint32_t)(t00 >> 32);
        uint32_t w0_10 = (uint32_t)t10, w1_10 = (uint32_t)(t10 >> 32);
        uint32_t wt = top_odd ? w1_00 : w0_00;
        uint32_t wb = bot_odd ? w1_10 : w0_10;
        uint32_t y00 = wt & 1023u;
        uint32_t y01 = (wt >> 20) & 1023u;
        uint32_t y10 = wb & 1023u;
        uint32_t y11 = (wb >> 20) & 1023u;
        uint32_t cb  = (((w0_00 >> 10) & 1023u) + ((w0_10 >> 10) & 1023u) + 1u) >> 1;
        uint32_t cr  = (((w1_00 >> 10) & 1023u) + ((w1_10 >> 10) & 1023u) + 1u) >> 1;
        store_u32_le(d_row + (size_t)p * 8u, y00 | (cb << 10) | (y01 << 20));
        store_u32_le(d_row + (size_t)p * 8u + 4u, y10 | (cr << 10) | (y11 << 20));
    }
}

static void scale_y0l2_row_general_scalar(
    const uint8_t* top_row,
    const uint8_t* bot_row,
    uint8_t* d_row,
    const int32_t* tx0,
    const int32_t* tx1,
    const uint64_t* sh0_dup,
    const uint64_t* sh1_dup,
    int32_t start_p,
    int32_t pair_count,
    int32_t top_odd,
    int32_t bot_odd
) {
    const int same_row = (top_row == bot_row);
    for (int32_t p = start_p; p < pair_count; ++p) {
        const size_t a = (size_t)tx0[p] * 8u;
        const size_t b = (size_t)tx1[p] * 8u;
        const uint32_t s0 = (uint32_t)sh0_dup[p];
        const uint32_t s1 = (uint32_t)sh1_dup[p];
        uint64_t t00 = load_u64_le(top_row + a);
        uint64_t t01 = (a == b) ? t00 : load_u64_le(top_row + b);
        uint64_t t10 = same_row ? t00 : load_u64_le(bot_row + a);
        uint64_t t11 = same_row ? t01 : ((a == b) ? t10 : load_u64_le(bot_row + b));
        uint32_t w0_00 = (uint32_t)t00, w1_00 = (uint32_t)(t00 >> 32);
        uint32_t w0_01 = (uint32_t)t01, w1_01 = (uint32_t)(t01 >> 32);
        uint32_t w0_10 = (uint32_t)t10, w1_10 = (uint32_t)(t10 >> 32);
        uint32_t w0_11 = (uint32_t)t11, w1_11 = (uint32_t)(t11 >> 32);
        uint32_t y00 = ((top_odd ? w1_00 : w0_00) >> s0) & 1023u;
        uint32_t y01 = ((top_odd ? w1_01 : w0_01) >> s1) & 1023u;
        uint32_t y10 = ((bot_odd ? w1_10 : w0_10) >> s0) & 1023u;
        uint32_t y11 = ((bot_odd ? w1_11 : w0_11) >> s1) & 1023u;
        uint32_t cb  = (((w0_00 >> 10) & 1023u) + ((w0_01 >> 10) & 1023u) +
                        ((w0_10 >> 10) & 1023u) + ((w0_11 >> 10) & 1023u) + 2u) >> 2;
        uint32_t cr  = (((w1_00 >> 10) & 1023u) + ((w1_01 >> 10) & 1023u) +
                        ((w1_10 >> 10) & 1023u) + ((w1_11 >> 10) & 1023u) + 2u) >> 2;
        store_u32_le(d_row + (size_t)p * 8u, y00 | (cb << 10) | (y01 << 20));
        store_u32_le(d_row + (size_t)p * 8u + 4u, y10 | (cr << 10) | (y11 << 20));
    }
}

#if FUJI_X86_64
static void scale_y0l2_row_1to1_sse2(const uint8_t* s_row, uint8_t* d_row, int32_t pair_count) {
    const __m128i mask = _mm_set1_epi32(0x3FFFFFFF);
    int32_t p = 0;
    for (; p + 2 <= pair_count; p += 2) {
        __m128i v = _mm_loadu_si128((const __m128i*)(s_row + (size_t)p * 8u));
        _mm_storeu_si128((__m128i*)(d_row + (size_t)p * 8u), _mm_and_si128(v, mask));
    }
    if (p < pair_count) scale_y0l2_row_1to1_scalar(s_row, d_row, p, pair_count);
}

FUJI_AVX2_TARGET
static void scale_y0l2_row_1to1_avx2(const uint8_t* s_row, uint8_t* d_row, int32_t pair_count, int use_nt) {
    const __m256i mask = _mm256_set1_epi32(0x3FFFFFFF);
    const int nt_ok = use_nt && (((uintptr_t)d_row & 31u) == 0u);
    int32_t p = 0;
    for (; p + 16 <= pair_count; p += 16) {
        const size_t off = (size_t)p * 8u;
        __m256i v0 = _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(s_row + off)), mask);
        __m256i v1 = _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(s_row + off + 32u)), mask);
        __m256i v2 = _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(s_row + off + 64u)), mask);
        __m256i v3 = _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(s_row + off + 96u)), mask);
        if (nt_ok) {
            _mm256_stream_si256((__m256i*)(d_row + off), v0);
            _mm256_stream_si256((__m256i*)(d_row + off + 32u), v1);
            _mm256_stream_si256((__m256i*)(d_row + off + 64u), v2);
            _mm256_stream_si256((__m256i*)(d_row + off + 96u), v3);
        } else {
            _mm256_storeu_si256((__m256i*)(d_row + off), v0);
            _mm256_storeu_si256((__m256i*)(d_row + off + 32u), v1);
            _mm256_storeu_si256((__m256i*)(d_row + off + 64u), v2);
            _mm256_storeu_si256((__m256i*)(d_row + off + 96u), v3);
        }
    }
    for (; p + 4 <= pair_count; p += 4) {
        const size_t off = (size_t)p * 8u;
        __m256i v = _mm256_and_si256(_mm256_loadu_si256((const __m256i*)(s_row + off)), mask);
        if (nt_ok) _mm256_stream_si256((__m256i*)(d_row + off), v);
        else _mm256_storeu_si256((__m256i*)(d_row + off), v);
    }
    if (p < pair_count) scale_y0l2_row_1to1_scalar(s_row, d_row, p, pair_count);
}

FUJI_AVX2_TARGET
static void scale_y0l2_row_2to1_avx2(
    const uint8_t* top_row,
    const uint8_t* bot_row,
    uint8_t* d_row,
    int32_t pair_count,
    int32_t top_odd,
    int32_t bot_odd,
    int use_nt
) {
    const __m256i m1023 = _mm256_set1_epi32(1023);
    const __m256i v2    = _mm256_set1_epi32(2);
    const int same_row  = (top_row == bot_row);
    const int nt_ok     = use_nt && (((uintptr_t)d_row & 31u) == 0u);
    int32_t p = 0;
    for (; p + 4 <= pair_count; p += 4) {
        const size_t soff = (size_t)p * 16u;
        __m256i ta = _mm256_loadu_si256((const __m256i*)(top_row + soff));
        __m256i tb = _mm256_loadu_si256((const __m256i*)(top_row + soff + 32u));
        __m256i te = _mm256_unpacklo_epi64(ta, tb); /* tiles [0, 2 | 1, 3] even */
        __m256i to = _mm256_unpackhi_epi64(ta, tb); /* tiles [0, 2 | 1, 3] odd  */
        __m256i be, bo;
        if (same_row) {
            be = te;
            bo = to;
        } else {
            __m256i ba = _mm256_loadu_si256((const __m256i*)(bot_row + soff));
            __m256i bb = _mm256_loadu_si256((const __m256i*)(bot_row + soff + 32u));
            be = _mm256_unpacklo_epi64(ba, bb);
            bo = _mm256_unpackhi_epi64(ba, bb);
        }
        __m256i cte = _mm256_and_si256(_mm256_srli_epi32(te, 10), m1023);
        __m256i cto = _mm256_and_si256(_mm256_srli_epi32(to, 10), m1023);
        __m256i cbe = _mm256_and_si256(_mm256_srli_epi32(be, 10), m1023);
        __m256i cbo = _mm256_and_si256(_mm256_srli_epi32(bo, 10), m1023);
        __m256i cavg = _mm256_srli_epi32(
            _mm256_add_epi32(_mm256_add_epi32(cte, cto), _mm256_add_epi32(_mm256_add_epi32(cbe, cbo), v2)),
            2
        );
        __m256i tl0 = top_odd ? _mm256_srli_epi64(te, 32) : te;
        __m256i bl0 = bot_odd ? be : _mm256_slli_epi64(be, 32);
        __m256i yl  = _mm256_and_si256(_mm256_blend_epi32(tl0, bl0, 0xAA), m1023);

        __m256i tl1 = top_odd ? _mm256_srli_epi64(to, 32) : to;
        __m256i bl1 = bot_odd ? bo : _mm256_slli_epi64(bo, 32);
        __m256i yr  = _mm256_and_si256(_mm256_blend_epi32(tl1, bl1, 0xAA), m1023);

        __m256i out_p = _mm256_or_si256(
            _mm256_or_si256(yl, _mm256_slli_epi32(cavg, 10)),
            _mm256_slli_epi32(yr, 20)
        );
        __m256i out = _mm256_permute4x64_epi64(out_p, _MM_SHUFFLE(3, 1, 2, 0));
        if (nt_ok) _mm256_stream_si256((__m256i*)(d_row + (size_t)p * 8u), out);
        else _mm256_storeu_si256((__m256i*)(d_row + (size_t)p * 8u), out);
    }
    if (p < pair_count) scale_y0l2_row_2to1_scalar(top_row, bot_row, d_row, p, pair_count, top_odd, bot_odd);
}

FUJI_AVX2_TARGET
static void scale_y0l2_row_1to1x_avx2(
    const uint8_t* top_row,
    const uint8_t* bot_row,
    uint8_t* d_row,
    int32_t pair_count,
    int32_t top_odd,
    int32_t bot_odd,
    int use_nt
) {
    const __m256i m1023 = _mm256_set1_epi32(1023);
    const __m256i v1    = _mm256_set1_epi32(1);
    const int same_row  = (top_row == bot_row);
    const int nt_ok     = use_nt && (((uintptr_t)d_row & 31u) == 0u);
    int32_t p = 0;
    for (; p + 4 <= pair_count; p += 4) {
        const size_t off = (size_t)p * 8u;
        __m256i t0 = _mm256_loadu_si256((const __m256i*)(top_row + off));
        __m256i b0 = same_row ? t0 : _mm256_loadu_si256((const __m256i*)(bot_row + off));
        __m256i ct = _mm256_and_si256(_mm256_srli_epi32(t0, 10), m1023);
        __m256i cb = _mm256_and_si256(_mm256_srli_epi32(b0, 10), m1023);
        __m256i cavg = _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(ct, cb), v1), 1);
        __m256i tl = top_odd ? _mm256_srli_epi64(t0, 32) : t0;
        __m256i bl = bot_odd ? b0 : _mm256_slli_epi64(b0, 32);
        __m256i lw = _mm256_blend_epi32(tl, bl, 0xAA);
        __m256i yl = _mm256_and_si256(lw, m1023);
        __m256i yr = _mm256_and_si256(_mm256_srli_epi32(lw, 20), m1023);
        __m256i out = _mm256_or_si256(
            _mm256_or_si256(yl, _mm256_slli_epi32(cavg, 10)),
            _mm256_slli_epi32(yr, 20)
        );
        if (nt_ok) _mm256_stream_si256((__m256i*)(d_row + off), out);
        else _mm256_storeu_si256((__m256i*)(d_row + off), out);
    }
    if (p < pair_count) scale_y0l2_row_1to1x_scalar(top_row, bot_row, d_row, p, pair_count, top_odd, bot_odd);
}

FUJI_AVX2_TARGET
static void scale_y0l2_row_general_avx2(
    const uint8_t* top_row,
    const uint8_t* bot_row,
    uint8_t* d_row,
    const int32_t* tx0,
    const int32_t* tx1,
    const uint64_t* sh0_dup,
    const uint64_t* sh1_dup,
    int32_t pair_count,
    int32_t top_odd,
    int32_t bot_odd,
    int use_nt
) {
    const __m256i m1023 = _mm256_set1_epi32(1023);
    const __m256i v2    = _mm256_set1_epi32(2);
    const int same_row  = (top_row == bot_row);
    const int nt_ok     = use_nt && (((uintptr_t)d_row & 31u) == 0u);
    const long long* top64 = (const long long*)top_row;
    const long long* bot64 = (const long long*)bot_row;
    int32_t p = 0;
    for (; p + 4 <= pair_count; p += 4) {
        __m128i i0 = _mm_loadu_si128((const __m128i*)(tx0 + p));
        __m128i i1 = _mm_loadu_si128((const __m128i*)(tx1 + p));
        __m256i t00 = _mm256_i32gather_epi64(top64, i0, 8);
        __m256i t01 = _mm256_i32gather_epi64(top64, i1, 8);
        __m256i t10 = same_row ? t00 : _mm256_i32gather_epi64(bot64, i0, 8);
        __m256i t11 = same_row ? t01 : _mm256_i32gather_epi64(bot64, i1, 8);

        __m256i c00 = _mm256_and_si256(_mm256_srli_epi32(t00, 10), m1023);
        __m256i c01 = _mm256_and_si256(_mm256_srli_epi32(t01, 10), m1023);
        __m256i c10 = _mm256_and_si256(_mm256_srli_epi32(t10, 10), m1023);
        __m256i c11 = _mm256_and_si256(_mm256_srli_epi32(t11, 10), m1023);
        __m256i cavg = _mm256_srli_epi32(
            _mm256_add_epi32(_mm256_add_epi32(c00, c01), _mm256_add_epi32(_mm256_add_epi32(c10, c11), v2)),
            2
        );

        __m256i tl0 = top_odd ? _mm256_srli_epi64(t00, 32) : t00;
        __m256i bl0 = bot_odd ? t10 : _mm256_slli_epi64(t10, 32);
        __m256i l0  = _mm256_blend_epi32(tl0, bl0, 0xAA);

        __m256i tl1 = top_odd ? _mm256_srli_epi64(t01, 32) : t01;
        __m256i bl1 = bot_odd ? t11 : _mm256_slli_epi64(t11, 32);
        __m256i l1  = _mm256_blend_epi32(tl1, bl1, 0xAA);

        __m256i s0 = _mm256_loadu_si256((const __m256i*)(sh0_dup + p));
        __m256i s1 = _mm256_loadu_si256((const __m256i*)(sh1_dup + p));
        __m256i yl = _mm256_and_si256(_mm256_srlv_epi32(l0, s0), m1023);
        __m256i yr = _mm256_and_si256(_mm256_srlv_epi32(l1, s1), m1023);

        __m256i out = _mm256_or_si256(
            _mm256_or_si256(yl, _mm256_slli_epi32(cavg, 10)),
            _mm256_slli_epi32(yr, 20)
        );
        if (nt_ok) _mm256_stream_si256((__m256i*)(d_row + (size_t)p * 8u), out);
        else _mm256_storeu_si256((__m256i*)(d_row + (size_t)p * 8u), out);
    }
    if (p < pair_count) {
        scale_y0l2_row_general_scalar(top_row, bot_row, d_row, tx0, tx1, sh0_dup, sh1_dup, p, pair_count, top_odd, bot_odd);
    }
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void scale_y0l2_row_1to1_avx512(const uint8_t* s_row, uint8_t* d_row, int32_t pair_count, int use_nt) {
    const __m512i mask = _mm512_set1_epi32(0x3FFFFFFF);
    const int nt_ok = use_nt && (((uintptr_t)d_row & 63u) == 0u);
    int32_t p = 0;
    for (; p + 32 <= pair_count; p += 32) {
        const size_t off = (size_t)p * 8u;
        _mm_prefetch((const char*)(s_row + off + 512u), _MM_HINT_T0);
        __m512i v0 = _mm512_and_si512(_mm512_loadu_si512((const void*)(s_row + off)), mask);
        __m512i v1 = _mm512_and_si512(_mm512_loadu_si512((const void*)(s_row + off + 64u)), mask);
        __m512i v2 = _mm512_and_si512(_mm512_loadu_si512((const void*)(s_row + off + 128u)), mask);
        __m512i v3 = _mm512_and_si512(_mm512_loadu_si512((const void*)(s_row + off + 192u)), mask);
        if (nt_ok) {
            _mm512_stream_si512((__m512i*)(d_row + off), v0);
            _mm512_stream_si512((__m512i*)(d_row + off + 64u), v1);
            _mm512_stream_si512((__m512i*)(d_row + off + 128u), v2);
            _mm512_stream_si512((__m512i*)(d_row + off + 192u), v3);
        } else {
            _mm512_storeu_si512((void*)(d_row + off), v0);
            _mm512_storeu_si512((void*)(d_row + off + 64u), v1);
            _mm512_storeu_si512((void*)(d_row + off + 128u), v2);
            _mm512_storeu_si512((void*)(d_row + off + 192u), v3);
        }
    }
    for (; p + 8 <= pair_count; p += 8) {
        const size_t off = (size_t)p * 8u;
        __m512i v = _mm512_and_si512(_mm512_loadu_si512((const void*)(s_row + off)), mask);
        if (nt_ok) _mm512_stream_si512((__m512i*)(d_row + off), v);
        else _mm512_storeu_si512((void*)(d_row + off), v);
    }
    if (p < pair_count) scale_y0l2_row_1to1_scalar(s_row, d_row, p, pair_count);
}

FUJI_AVX512_TARGET
static void scale_y0l2_row_2to1_avx512(
    const uint8_t* top_row,
    const uint8_t* bot_row,
    uint8_t* d_row,
    int32_t pair_count,
    int32_t top_odd,
    int32_t bot_odd,
    int use_nt
) {
    const __m512i m1023    = _mm512_set1_epi32(1023);
    const __m512i v2       = _mm512_set1_epi32(2);
    const __m512i idx_even = _mm512_setr_epi64(0, 2, 4, 6, 8, 10, 12, 14);
    const __m512i idx_odd  = _mm512_setr_epi64(1, 3, 5, 7, 9, 11, 13, 15);
    const int same_row     = (top_row == bot_row);
    const int nt_ok        = use_nt && (((uintptr_t)d_row & 63u) == 0u);
    int32_t p = 0;
    for (; p + 8 <= pair_count; p += 8) {
        const size_t soff = (size_t)p * 16u;
        __m512i ta = _mm512_loadu_si512((const void*)(top_row + soff));
        __m512i tb = _mm512_loadu_si512((const void*)(top_row + soff + 64u));
        __m512i te = _mm512_permutex2var_epi64(ta, idx_even, tb);
        __m512i to = _mm512_permutex2var_epi64(ta, idx_odd,  tb);
        __m512i be, bo;
        if (same_row) {
            be = te;
            bo = to;
        } else {
            __m512i ba = _mm512_loadu_si512((const void*)(bot_row + soff));
            __m512i bb = _mm512_loadu_si512((const void*)(bot_row + soff + 64u));
            be = _mm512_permutex2var_epi64(ba, idx_even, bb);
            bo = _mm512_permutex2var_epi64(ba, idx_odd,  bb);
        }
        __m512i cte = _mm512_and_si512(_mm512_srli_epi32(te, 10), m1023);
        __m512i cto = _mm512_and_si512(_mm512_srli_epi32(to, 10), m1023);
        __m512i cbe = _mm512_and_si512(_mm512_srli_epi32(be, 10), m1023);
        __m512i cbo = _mm512_and_si512(_mm512_srli_epi32(bo, 10), m1023);
        __m512i cavg = _mm512_srli_epi32(
            _mm512_add_epi32(_mm512_add_epi32(cte, cto), _mm512_add_epi32(_mm512_add_epi32(cbe, cbo), v2)),
            2
        );
        __m512i tl0 = top_odd ? _mm512_srli_epi64(te, 32) : te;
        __m512i bl0 = bot_odd ? be : _mm512_slli_epi64(be, 32);
        __m512i yl  = _mm512_and_si512(_mm512_mask_blend_epi32(0xAAAAu, tl0, bl0), m1023);

        __m512i tl1 = top_odd ? _mm512_srli_epi64(to, 32) : to;
        __m512i bl1 = bot_odd ? bo : _mm512_slli_epi64(bo, 32);
        __m512i yr  = _mm512_and_si512(_mm512_mask_blend_epi32(0xAAAAu, tl1, bl1), m1023);

        __m512i out = _mm512_or_si512(
            _mm512_or_si512(yl, _mm512_slli_epi32(cavg, 10)),
            _mm512_slli_epi32(yr, 20)
        );
        if (nt_ok) _mm512_stream_si512((__m512i*)(d_row + (size_t)p * 8u), out);
        else _mm512_storeu_si512((void*)(d_row + (size_t)p * 8u), out);
    }
    if (p < pair_count) scale_y0l2_row_2to1_scalar(top_row, bot_row, d_row, p, pair_count, top_odd, bot_odd);
}

FUJI_AVX512_TARGET
static void scale_y0l2_row_1to1x_avx512(
    const uint8_t* top_row,
    const uint8_t* bot_row,
    uint8_t* d_row,
    int32_t pair_count,
    int32_t top_odd,
    int32_t bot_odd,
    int use_nt
) {
    const __m512i m1023 = _mm512_set1_epi32(1023);
    const __m512i v1    = _mm512_set1_epi32(1);
    const int same_row  = (top_row == bot_row);
    const int nt_ok     = use_nt && (((uintptr_t)d_row & 63u) == 0u);
    int32_t p = 0;
    for (; p + 8 <= pair_count; p += 8) {
        const size_t off = (size_t)p * 8u;
        __m512i t0 = _mm512_loadu_si512((const void*)(top_row + off));
        __m512i b0 = same_row ? t0 : _mm512_loadu_si512((const void*)(bot_row + off));
        __m512i ct = _mm512_and_si512(_mm512_srli_epi32(t0, 10), m1023);
        __m512i cb = _mm512_and_si512(_mm512_srli_epi32(b0, 10), m1023);
        __m512i cavg = _mm512_srli_epi32(_mm512_add_epi32(_mm512_add_epi32(ct, cb), v1), 1);
        __m512i tl = top_odd ? _mm512_srli_epi64(t0, 32) : t0;
        __m512i bl = bot_odd ? b0 : _mm512_slli_epi64(b0, 32);
        __m512i lw = _mm512_mask_blend_epi32(0xAAAAu, tl, bl);
        __m512i yl = _mm512_and_si512(lw, m1023);
        __m512i yr = _mm512_and_si512(_mm512_srli_epi32(lw, 20), m1023);
        __m512i out = _mm512_or_si512(
            _mm512_or_si512(yl, _mm512_slli_epi32(cavg, 10)),
            _mm512_slli_epi32(yr, 20)
        );
        if (nt_ok) _mm512_stream_si512((__m512i*)(d_row + off), out);
        else _mm512_storeu_si512((void*)(d_row + off), out);
    }
    if (p < pair_count) scale_y0l2_row_1to1x_scalar(top_row, bot_row, d_row, p, pair_count, top_odd, bot_odd);
}

FUJI_AVX512_TARGET
static void scale_y0l2_row_general_avx512(
    const uint8_t* top_row,
    const uint8_t* bot_row,
    uint8_t* d_row,
    const int32_t* tx0,
    const int32_t* tx1,
    const uint64_t* sh0_dup,
    const uint64_t* sh1_dup,
    int32_t pair_count,
    int32_t source_tiles,
    int32_t top_odd,
    int32_t bot_odd,
    int use_nt
) {
    const __m512i m1023 = _mm512_set1_epi32(1023);
    const __m512i v2    = _mm512_set1_epi32(2);
    const int same_row  = (top_row == bot_row);
    const int nt_ok     = use_nt && (((uintptr_t)d_row & 63u) == 0u);
    int32_t p = 0;
    for (; p + 8 <= pair_count; p += 8) {
        __m256i i0 = _mm256_loadu_si256((const __m256i*)(tx0 + p));
        __m256i i1 = _mm256_loadu_si256((const __m256i*)(tx1 + p));
        const int32_t b0 = tx0[p];
        const int32_t bmax = tx1[p + 7];
        __m512i t00, t01, t10, t11;
        if (bmax - b0 < 16 && b0 + 16 <= source_tiles) {
            /* Contiguous 128-byte sliding window + vpermt2q replaces 32 gather uops for <=2x downscale & all upscales */
            const size_t woff = (size_t)b0 * 8u;
            __m256i vb0 = _mm256_set1_epi32(b0);
            __m512i rel0 = _mm512_cvtepi32_epi64(_mm256_sub_epi32(i0, vb0));
            __m512i rel1 = _mm512_cvtepi32_epi64(_mm256_sub_epi32(i1, vb0));
            __m512i ta = _mm512_loadu_si512((const void*)(top_row + woff));
            __m512i tb = _mm512_loadu_si512((const void*)(top_row + woff + 64u));
            t00 = _mm512_permutex2var_epi64(ta, rel0, tb);
            t01 = _mm512_permutex2var_epi64(ta, rel1, tb);
            if (same_row) {
                t10 = t00;
                t11 = t01;
            } else {
                __m512i ba = _mm512_loadu_si512((const void*)(bot_row + woff));
                __m512i bb = _mm512_loadu_si512((const void*)(bot_row + woff + 64u));
                t10 = _mm512_permutex2var_epi64(ba, rel0, bb);
                t11 = _mm512_permutex2var_epi64(ba, rel1, bb);
            }
        } else {
            t00 = _mm512_i32gather_epi64(i0, (const void*)top_row, 8);
            t01 = _mm512_i32gather_epi64(i1, (const void*)top_row, 8);
            t10 = same_row ? t00 : _mm512_i32gather_epi64(i0, (const void*)bot_row, 8);
            t11 = same_row ? t01 : _mm512_i32gather_epi64(i1, (const void*)bot_row, 8);
        }

        __m512i c00 = _mm512_and_si512(_mm512_srli_epi32(t00, 10), m1023);
        __m512i c01 = _mm512_and_si512(_mm512_srli_epi32(t01, 10), m1023);
        __m512i c10 = _mm512_and_si512(_mm512_srli_epi32(t10, 10), m1023);
        __m512i c11 = _mm512_and_si512(_mm512_srli_epi32(t11, 10), m1023);
        __m512i cavg = _mm512_srli_epi32(
            _mm512_add_epi32(_mm512_add_epi32(c00, c01), _mm512_add_epi32(_mm512_add_epi32(c10, c11), v2)),
            2
        );

        __m512i tl0 = top_odd ? _mm512_srli_epi64(t00, 32) : t00;
        __m512i bl0 = bot_odd ? t10 : _mm512_slli_epi64(t10, 32);
        __m512i l0  = _mm512_mask_blend_epi32(0xAAAAu, tl0, bl0);

        __m512i tl1 = top_odd ? _mm512_srli_epi64(t01, 32) : t01;
        __m512i bl1 = bot_odd ? t11 : _mm512_slli_epi64(t11, 32);
        __m512i l1  = _mm512_mask_blend_epi32(0xAAAAu, tl1, bl1);

        __m512i s0 = _mm512_loadu_si512((const void*)(sh0_dup + p));
        __m512i s1 = _mm512_loadu_si512((const void*)(sh1_dup + p));
        __m512i yl = _mm512_and_si512(_mm512_srlv_epi32(l0, s0), m1023);
        __m512i yr = _mm512_and_si512(_mm512_srlv_epi32(l1, s1), m1023);

        __m512i out = _mm512_or_si512(
            _mm512_or_si512(yl, _mm512_slli_epi32(cavg, 10)),
            _mm512_slli_epi32(yr, 20)
        );
        if (nt_ok) _mm512_stream_si512((__m512i*)(d_row + (size_t)p * 8u), out);
        else _mm512_storeu_si512((void*)(d_row + (size_t)p * 8u), out);
    }
    if (p < pair_count) {
        scale_y0l2_row_general_scalar(top_row, bot_row, d_row, tx0, tx1, sh0_dup, sh1_dup, p, pair_count, top_odd, bot_odd);
    }
}
#endif
#endif

typedef struct {
    const uint8_t* src;
    uint8_t* dst;
    int32_t src_stride;
    int32_t dst_stride;
    int32_t first_tile_y;
    int32_t crop_y;
    int32_t crop_h;
    int32_t height;
    int32_t pair_count;
    int32_t source_tiles;
    int32_t dst_tile_rows;
    int32_t mode; /* 0 = 1:1 identity, 1 = 2:1 horiz, 2 = 1:1 horiz, 3 = general */
    int32_t simd_level;
    int32_t use_nt;
    const int32_t* tx0;
    const int32_t* tx1;
    const uint64_t* sh0_dup;
    const uint64_t* sh1_dup;
} scale_y0l2_ctx;

static void scale_y0l2_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const scale_y0l2_ctx* c = (const scale_y0l2_ctx*)vctx;
    const int32_t ry0 = (int32_t)(((int64_t)task_idx * (int64_t)c->dst_tile_rows) / (int64_t)num_tasks);
    const int32_t ry1 = (int32_t)(((int64_t)(task_idx + 1) * (int64_t)c->dst_tile_rows) / (int64_t)num_tasks);
    if (ry0 >= ry1) return;

    const size_t src_stride = (size_t)c->src_stride;
    const size_t dst_stride = (size_t)c->dst_stride;
    const int32_t pair_count = c->pair_count;
    const int use_nt = c->use_nt;
    const int simd_level = c->simd_level;

    if (c->mode == 0) {
        for (int32_t ry = ry0; ry < ry1; ++ry) {
            const uint8_t* s_row = c->src + (size_t)ry * src_stride;
            uint8_t* d_row       = c->dst + (size_t)ry * dst_stride;
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
            if (simd_level >= FUJI_ISP_SIMD_AVX512) {
                scale_y0l2_row_1to1_avx512(s_row, d_row, pair_count, use_nt);
            } else
#endif
            if (simd_level >= FUJI_ISP_SIMD_AVX2) {
                scale_y0l2_row_1to1_avx2(s_row, d_row, pair_count, use_nt);
            } else if (simd_level >= FUJI_ISP_SIMD_SSE2) {
                scale_y0l2_row_1to1_sse2(s_row, d_row, pair_count);
            } else
#endif
            {
                scale_y0l2_row_1to1_scalar(s_row, d_row, 0, pair_count);
            }
        }
    } else if (c->mode == 1) {
        for (int32_t ry = ry0; ry < ry1; ++ry) {
            const int32_t dy  = ry << 1;
            const int32_t dy1 = (dy + 1 < c->height) ? (dy + 1) : (c->height - 1);
            const int32_t sy0 = c->crop_y + (int32_t)(((int64_t)dy * (int64_t)c->crop_h) / (int64_t)c->height);
            const int32_t sy1 = c->crop_y + (int32_t)(((int64_t)dy1 * (int64_t)c->crop_h) / (int64_t)c->height);
            const uint8_t* top_row = c->src + (size_t)((sy0 >> 1) - c->first_tile_y) * src_stride;
            const uint8_t* bot_row = c->src + (size_t)((sy1 >> 1) - c->first_tile_y) * src_stride;
            uint8_t* d_row         = c->dst + (size_t)ry * dst_stride;
            const int32_t top_odd  = sy0 & 1;
            const int32_t bot_odd  = sy1 & 1;
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
            if (simd_level >= FUJI_ISP_SIMD_AVX512) {
                scale_y0l2_row_2to1_avx512(top_row, bot_row, d_row, pair_count, top_odd, bot_odd, use_nt);
            } else
#endif
            if (simd_level >= FUJI_ISP_SIMD_AVX2) {
                scale_y0l2_row_2to1_avx2(top_row, bot_row, d_row, pair_count, top_odd, bot_odd, use_nt);
            } else
#endif
            {
                scale_y0l2_row_2to1_scalar(top_row, bot_row, d_row, 0, pair_count, top_odd, bot_odd);
            }
        }
    } else if (c->mode == 2) {
        for (int32_t ry = ry0; ry < ry1; ++ry) {
            const int32_t dy  = ry << 1;
            const int32_t dy1 = (dy + 1 < c->height) ? (dy + 1) : (c->height - 1);
            const int32_t sy0 = c->crop_y + (int32_t)(((int64_t)dy * (int64_t)c->crop_h) / (int64_t)c->height);
            const int32_t sy1 = c->crop_y + (int32_t)(((int64_t)dy1 * (int64_t)c->crop_h) / (int64_t)c->height);
            const uint8_t* top_row = c->src + (size_t)((sy0 >> 1) - c->first_tile_y) * src_stride;
            const uint8_t* bot_row = c->src + (size_t)((sy1 >> 1) - c->first_tile_y) * src_stride;
            uint8_t* d_row         = c->dst + (size_t)ry * dst_stride;
            const int32_t top_odd  = sy0 & 1;
            const int32_t bot_odd  = sy1 & 1;
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
            if (simd_level >= FUJI_ISP_SIMD_AVX512) {
                scale_y0l2_row_1to1x_avx512(top_row, bot_row, d_row, pair_count, top_odd, bot_odd, use_nt);
            } else
#endif
            if (simd_level >= FUJI_ISP_SIMD_AVX2) {
                scale_y0l2_row_1to1x_avx2(top_row, bot_row, d_row, pair_count, top_odd, bot_odd, use_nt);
            } else
#endif
            {
                scale_y0l2_row_1to1x_scalar(top_row, bot_row, d_row, 0, pair_count, top_odd, bot_odd);
            }
        }
    } else {
        for (int32_t ry = ry0; ry < ry1; ++ry) {
            const int32_t dy  = ry << 1;
            const int32_t dy1 = (dy + 1 < c->height) ? (dy + 1) : (c->height - 1);
            const int32_t sy0 = c->crop_y + (int32_t)(((int64_t)dy * (int64_t)c->crop_h) / (int64_t)c->height);
            const int32_t sy1 = c->crop_y + (int32_t)(((int64_t)dy1 * (int64_t)c->crop_h) / (int64_t)c->height);
            const uint8_t* top_row = c->src + (size_t)((sy0 >> 1) - c->first_tile_y) * src_stride;
            const uint8_t* bot_row = c->src + (size_t)((sy1 >> 1) - c->first_tile_y) * src_stride;
            uint8_t* d_row         = c->dst + (size_t)ry * dst_stride;
            const int32_t top_odd  = sy0 & 1;
            const int32_t bot_odd  = sy1 & 1;
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
            if (simd_level >= FUJI_ISP_SIMD_AVX512) {
                scale_y0l2_row_general_avx512(top_row, bot_row, d_row, c->tx0, c->tx1, c->sh0_dup, c->sh1_dup, pair_count, c->source_tiles, top_odd, bot_odd, use_nt);
            } else
#endif
            if (simd_level >= FUJI_ISP_SIMD_AVX2) {
                scale_y0l2_row_general_avx2(top_row, bot_row, d_row, c->tx0, c->tx1, c->sh0_dup, c->sh1_dup, pair_count, top_odd, bot_odd, use_nt);
            } else
#endif
            {
                scale_y0l2_row_general_scalar(top_row, bot_row, d_row, c->tx0, c->tx1, c->sh0_dup, c->sh1_dup, 0, pair_count, top_odd, bot_odd);
            }
        }
    }

#if FUJI_X86_64
    if (use_nt && simd_level >= FUJI_ISP_SIMD_AVX2) {
        _mm_sfence();
    }
#else
    (void)use_nt;
    (void)simd_level;
#endif
}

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
) {
    if (!src || !dst || crop_x < 0 || crop_y < 0 || crop_w < 1 || crop_h < 1 || width < 1 || height < 1) {
        return -1;
    }
    const int32_t first_tile_x = crop_x >> 1;
    const int32_t first_tile_y = crop_y >> 1;
    const int32_t source_tiles = ((crop_x + crop_w - 1) >> 1) - first_tile_x + 1;
    const int32_t source_row_bytes = source_tiles * 8;
    const int32_t pair_count = (width + 1) >> 1;
    const int32_t dst_tile_rows = (height + 1) >> 1;
    const int32_t target_row_bytes = pair_count * 8;
    if (src_stride < first_tile_x * 8 + source_row_bytes || dst_stride < target_row_bytes) {
        return -2;
    }

    int32_t mode = 3;
    if (crop_w == width && crop_h == height &&
        (crop_x & 1) == 0 && (crop_y & 1) == 0 &&
        (width & 1) == 0 && (height & 1) == 0) {
        mode = 0;
    } else if (crop_w == width * 2 && (crop_x & 1) == 0 && (width & 1) == 0) {
        mode = 1;
    } else if (crop_w == width && (crop_x & 1) == 0 && (width & 1) == 0) {
        mode = 2;
    }

    int32_t stack_tx[2 * 2048];
    uint64_t stack_sh[2 * 2048];
    int32_t* tx0 = NULL;
    int32_t* tx1 = NULL;
    uint64_t* sh0_dup = NULL;
    uint64_t* sh1_dup = NULL;
    int32_t* heap_tx = NULL;
    uint64_t* heap_sh = NULL;

    if (mode == 3) {
        if (pair_count <= 2048) {
            tx0 = stack_tx;
            tx1 = stack_tx + pair_count;
            sh0_dup = stack_sh;
            sh1_dup = stack_sh + pair_count;
        } else {
            heap_tx = (int32_t*)malloc((size_t)pair_count * 2u * sizeof(int32_t));
            heap_sh = (uint64_t*)malloc((size_t)pair_count * 2u * sizeof(uint64_t));
            if (!heap_tx || !heap_sh) {
                free(heap_tx);
                free(heap_sh);
                return -3;
            }
            tx0 = heap_tx;
            tx1 = heap_tx + pair_count;
            sh0_dup = heap_sh;
            sh1_dup = heap_sh + pair_count;
        }
        const int64_t w_long = width;
        const int64_t cw_long = crop_w;
        for (int32_t p = 0; p < pair_count; ++p) {
            const int32_t dx0 = p << 1;
            const int32_t dx1 = (dx0 + 1 < width) ? (dx0 + 1) : (width - 1);
            const int32_t x0 = crop_x + (int32_t)(((int64_t)dx0 * cw_long) / w_long);
            const int32_t x1 = crop_x + (int32_t)(((int64_t)dx1 * cw_long) / w_long);
            tx0[p] = (x0 >> 1) - first_tile_x;
            tx1[p] = (x1 >> 1) - first_tile_x;
            const uint32_t s0 = (uint32_t)((x0 & 1) * 20);
            const uint32_t s1 = (uint32_t)((x1 & 1) * 20);
            sh0_dup[p] = ((uint64_t)s0 << 32) | (uint64_t)s0;
            sh1_dup[p] = ((uint64_t)s1 << 32) | (uint64_t)s1;
        }
    }

    const int64_t dst_bytes = (int64_t)dst_tile_rows * (int64_t)target_row_bytes;
    scale_y0l2_ctx ctx;
    ctx.src = src;
    ctx.dst = dst;
    ctx.src_stride = src_stride;
    ctx.dst_stride = dst_stride;
    ctx.first_tile_y = first_tile_y;
    ctx.crop_y = crop_y;
    ctx.crop_h = crop_h;
    ctx.height = height;
    ctx.pair_count = pair_count;
    ctx.source_tiles = source_tiles;
    ctx.dst_tile_rows = dst_tile_rows;
    ctx.mode = mode;
    ctx.simd_level = get_simd_level();
    ctx.use_nt = (dst_bytes >= 2LL * 1024LL * 1024LL) ? 1 : 0;
    ctx.tx0 = tx0;
    ctx.tx1 = tx1;
    ctx.sh0_dup = sh0_dup;
    ctx.sh1_dup = sh1_dup;

    const int64_t total_tiles = (int64_t)pair_count * (int64_t)dst_tile_rows;
    int32_t ntasks = (total_tiles >= 16384LL && dst_tile_rows >= 32 && threads != 1)
        ? resolve_threads(threads, dst_tile_rows, 32)
        : 1;
    pool_parallel_run(ntasks, scale_y0l2_worker, &ctx);

    free(heap_tx);
    free(heap_sh);
    return 0;
}

/* ========================================================================= */
/* Algorithm B: Multi-Bank Private Histogram + AVX-512/AVX2 vpmaddwd         */
/* 16x16 Bayer AE Grid & Multi-Band 13x9 CDAF Reduction                      */
/*                                                                           */
/* Paper / Algorithmic Basis:                                                */
/*   O. Polychroniou, A. Raghavan, K. A. Ross, "Rethinking SIMD              */
/*   Vectorization for In-Memory Databases", ACM SIGMOD 2015.                */
/*   Core idea: (1) 4-way privatized per-thread histogram banks eliminate    */
/*   store-to-load forwarding stalls on repeated/flat pixel runs (O(1)       */
/*   latency per pixel instead of ~5-cycle RAW pipeline stalls), merged once */
/*   per thread; (2) monotonic cell-span partitioning replaces indirect      */
/*   per-pixel LUT indexing with register-blocked AVX-512/AVX2 16-bit        */
/*   accumulation flushed via vpmaddwd (_mm512_madd_epi16/_mm256_madd_epi16) */
/*   once per cell-row; (3) vectorized 8-band Tenengrad + Laplacian CDAF     */
/*   evaluates 8..16 green samples per cycle in 32-bit exact integer math.   */
/*   GFX100S adaptation: 100% bit-exact (0-LSB) match to                     */
/*   IspStatsSramEngine.updateAeFromBayer and updateCdafFromBayer across     */
/*   both 16-bit LE and 8-bit RGGB Bayer frames (stepPx=2 and stepPx=4).     */
/* ========================================================================= */

#if FUJI_X86_64
FUJI_AVX2_TARGET
static inline uint64_t hsum_u32_avx2(__m256i v) {
    __m128i lo = _mm256_castsi256_si128(v);
    __m128i hi = _mm256_extracti128_si256(v, 1);
    __m256i lo64 = _mm256_cvtepu32_epi64(lo);
    __m256i hi64 = _mm256_cvtepu32_epi64(hi);
    __m256i s64  = _mm256_add_epi64(lo64, hi64);
    __m128i s128 = _mm_add_epi64(_mm256_castsi256_si128(s64), _mm256_extracti128_si256(s64, 1));
    uint64_t tmp[2];
    _mm_storeu_si128((__m128i*)tmp, s128);
    return tmp[0] + tmp[1];
}

FUJI_AVX2_TARGET
static inline int32_t hmax_epi32_avx2(__m256i v) {
    __m128i m = _mm_max_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
    m = _mm_max_epi32(m, _mm_shuffle_epi32(m, _MM_SHUFFLE(1, 0, 3, 2)));
    m = _mm_max_epi32(m, _mm_shuffle_epi32(m, _MM_SHUFFLE(2, 3, 0, 1)));
    return _mm_cvtsi128_si32(m);
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static inline uint64_t hsum_u32_avx512(__m512i v) {
    __m256i lo = _mm512_castsi512_si256(v);
    __m256i hi = _mm512_extracti64x4_epi64(v, 1);
    __m512i s64 = _mm512_add_epi64(_mm512_cvtepu32_epi64(lo), _mm512_cvtepu32_epi64(hi));
    return (uint64_t)_mm512_reduce_add_epi64(s64);
}

FUJI_AVX512_TARGET
static inline int32_t hmax_epi32_avx512(__m512i v) {
    return _mm512_reduce_max_epi32(v);
}
#endif
#endif

static inline uint16_t load_u16_le(const uint8_t* p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

typedef struct {
    const uint8_t* raw;
    int32_t src_w;
    int32_t src_h;
    int32_t is_16bit;
    int32_t active_x0;
    int32_t active_y0;
    int32_t step_px;
    int32_t simd_level;
    int32_t k_start[16];
    int32_t k_end[16];
    int32_t ky_start[16];
    int32_t ky_end[16];
    int64_t* out_r;
    int64_t* out_g1;
    int64_t* out_g2;
    int64_t* out_b;
    int32_t* out_cnt;
    int32_t compute_hist;
    int32_t hist_per_thread[FUJI_ISP_MAX_THREADS][1024];
} bayer_ae_ctx;

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void bayer_ae_cell_u16_s4_avx2(
    const uint8_t* raw, int32_t src_w, int32_t active_x0, int32_t active_y0,
    int32_t ky0, int32_t ky1, int32_t k0, int32_t k1,
    int64_t* out_r, int64_t* out_g1, int64_t* out_g2, int64_t* out_b
) {
    const __m256i m_ev = _mm256_set1_epi64x(0x0000000000000001LL);
    const __m256i m_od = _mm256_set1_epi64x(0x0000000000010000LL);
    __m256i vr = _mm256_setzero_si256();
    __m256i vg1 = _mm256_setzero_si256();
    __m256i vg2 = _mm256_setzero_si256();
    __m256i vb = _mm256_setzero_si256();
    uint64_t sr = 0, sg1 = 0, sg2 = 0, sb = 0;

    int32_t k_vec_end = k0;
    {
        int32_t max_k_safe = (src_w - active_x0) / 4;
        int32_t lim = (k1 < max_k_safe) ? k1 : max_k_safe;
        if (lim > k0) k_vec_end = k0 + ((lim - k0) & ~3);
    }

    for (int32_t ky = ky0; ky < ky1; ++ky) {
        const int32_t y = active_y0 + ky * 4;
        const uint8_t* row_ev = raw + ((size_t)y * (size_t)src_w + (size_t)active_x0) * 2u;
        const uint8_t* row_od = raw + ((size_t)(y + 1) * (size_t)src_w + (size_t)active_x0) * 2u;
        __m256i a_ev = _mm256_setzero_si256();
        __m256i a_od = _mm256_setzero_si256();
        int32_t batch = 0;
        for (int32_t k = k0; k < k_vec_end; k += 4) {
            const size_t off = (size_t)k * 8u;
            a_ev = _mm256_add_epi16(a_ev, _mm256_srli_epi16(_mm256_loadu_si256((const __m256i*)(row_ev + off)), 6));
            a_od = _mm256_add_epi16(a_od, _mm256_srli_epi16(_mm256_loadu_si256((const __m256i*)(row_od + off)), 6));
            if (++batch == 31) {
                vr  = _mm256_add_epi32(vr,  _mm256_madd_epi16(a_ev, m_ev));
                vg1 = _mm256_add_epi32(vg1, _mm256_madd_epi16(a_ev, m_od));
                vg2 = _mm256_add_epi32(vg2, _mm256_madd_epi16(a_od, m_ev));
                vb  = _mm256_add_epi32(vb,  _mm256_madd_epi16(a_od, m_od));
                a_ev = _mm256_setzero_si256();
                a_od = _mm256_setzero_si256();
                batch = 0;
            }
        }
        if (batch > 0) {
            vr  = _mm256_add_epi32(vr,  _mm256_madd_epi16(a_ev, m_ev));
            vg1 = _mm256_add_epi32(vg1, _mm256_madd_epi16(a_ev, m_od));
            vg2 = _mm256_add_epi32(vg2, _mm256_madd_epi16(a_od, m_ev));
            vb  = _mm256_add_epi32(vb,  _mm256_madd_epi16(a_od, m_od));
        }
        for (int32_t k = k_vec_end; k < k1; ++k) {
            const size_t off = (size_t)k * 8u;
            sr  += (uint32_t)(load_u16_le(row_ev + off) >> 6);
            sg1 += (uint32_t)(load_u16_le(row_ev + off + 2u) >> 6);
            sg2 += (uint32_t)(load_u16_le(row_od + off) >> 6);
            sb  += (uint32_t)(load_u16_le(row_od + off + 2u) >> 6);
        }
    }
    *out_r  = (int64_t)(sr  + hsum_u32_avx2(vr));
    *out_g1 = (int64_t)(sg1 + hsum_u32_avx2(vg1));
    *out_g2 = (int64_t)(sg2 + hsum_u32_avx2(vg2));
    *out_b  = (int64_t)(sb  + hsum_u32_avx2(vb));
}

FUJI_AVX2_TARGET
static void bayer_ae_cell_u16_s2_avx2(
    const uint8_t* raw, int32_t src_w, int32_t active_x0, int32_t active_y0,
    int32_t ky0, int32_t ky1, int32_t k0, int32_t k1,
    int64_t* out_r, int64_t* out_g1, int64_t* out_g2, int64_t* out_b
) {
    const __m256i m_ev = _mm256_set1_epi32(0x00000001);
    const __m256i m_od = _mm256_set1_epi32(0x00010000);
    __m256i vr = _mm256_setzero_si256();
    __m256i vg1 = _mm256_setzero_si256();
    __m256i vg2 = _mm256_setzero_si256();
    __m256i vb = _mm256_setzero_si256();
    uint64_t sr = 0, sg1 = 0, sg2 = 0, sb = 0;

    int32_t k_vec_end = k0;
    {
        int32_t max_k_safe = (src_w - active_x0) / 2;
        int32_t lim = (k1 < max_k_safe) ? k1 : max_k_safe;
        if (lim > k0) k_vec_end = k0 + ((lim - k0) & ~7);
    }

    for (int32_t ky = ky0; ky < ky1; ++ky) {
        const int32_t y = active_y0 + ky * 2;
        const uint8_t* row_ev = raw + ((size_t)y * (size_t)src_w + (size_t)active_x0) * 2u;
        const uint8_t* row_od = raw + ((size_t)(y + 1) * (size_t)src_w + (size_t)active_x0) * 2u;
        __m256i a_ev = _mm256_setzero_si256();
        __m256i a_od = _mm256_setzero_si256();
        int32_t batch = 0;
        for (int32_t k = k0; k < k_vec_end; k += 8) {
            const size_t off = (size_t)k * 4u;
            a_ev = _mm256_add_epi16(a_ev, _mm256_srli_epi16(_mm256_loadu_si256((const __m256i*)(row_ev + off)), 6));
            a_od = _mm256_add_epi16(a_od, _mm256_srli_epi16(_mm256_loadu_si256((const __m256i*)(row_od + off)), 6));
            if (++batch == 31) {
                vr  = _mm256_add_epi32(vr,  _mm256_madd_epi16(a_ev, m_ev));
                vg1 = _mm256_add_epi32(vg1, _mm256_madd_epi16(a_ev, m_od));
                vg2 = _mm256_add_epi32(vg2, _mm256_madd_epi16(a_od, m_ev));
                vb  = _mm256_add_epi32(vb,  _mm256_madd_epi16(a_od, m_od));
                a_ev = _mm256_setzero_si256();
                a_od = _mm256_setzero_si256();
                batch = 0;
            }
        }
        if (batch > 0) {
            vr  = _mm256_add_epi32(vr,  _mm256_madd_epi16(a_ev, m_ev));
            vg1 = _mm256_add_epi32(vg1, _mm256_madd_epi16(a_ev, m_od));
            vg2 = _mm256_add_epi32(vg2, _mm256_madd_epi16(a_od, m_ev));
            vb  = _mm256_add_epi32(vb,  _mm256_madd_epi16(a_od, m_od));
        }
        for (int32_t k = k_vec_end; k < k1; ++k) {
            const size_t off = (size_t)k * 4u;
            sr  += (uint32_t)(load_u16_le(row_ev + off) >> 6);
            sg1 += (uint32_t)(load_u16_le(row_ev + off + 2u) >> 6);
            sg2 += (uint32_t)(load_u16_le(row_od + off) >> 6);
            sb  += (uint32_t)(load_u16_le(row_od + off + 2u) >> 6);
        }
    }
    *out_r  = (int64_t)(sr  + hsum_u32_avx2(vr));
    *out_g1 = (int64_t)(sg1 + hsum_u32_avx2(vg1));
    *out_g2 = (int64_t)(sg2 + hsum_u32_avx2(vg2));
    *out_b  = (int64_t)(sb  + hsum_u32_avx2(vb));
}

FUJI_AVX2_TARGET
static void bayer_ae_cell_u8_s4_avx2(
    const uint8_t* raw, int32_t src_w, int32_t active_x0, int32_t active_y0,
    int32_t ky0, int32_t ky1, int32_t k0, int32_t k1,
    int64_t* out_r, int64_t* out_g1, int64_t* out_g2, int64_t* out_b
) {
    const __m256i m_ff = _mm256_set1_epi32(0xFF);
    __m256i vr = _mm256_setzero_si256();
    __m256i vg1 = _mm256_setzero_si256();
    __m256i vg2 = _mm256_setzero_si256();
    __m256i vb = _mm256_setzero_si256();
    uint64_t sr = 0, sg1 = 0, sg2 = 0, sb = 0;

    int32_t k_vec_end = k0;
    {
        int32_t max_k_safe = (src_w - active_x0) / 4;
        int32_t lim = (k1 < max_k_safe) ? k1 : max_k_safe;
        if (lim > k0) k_vec_end = k0 + ((lim - k0) & ~7);
    }

    for (int32_t ky = ky0; ky < ky1; ++ky) {
        const int32_t y = active_y0 + ky * 4;
        const uint8_t* row_ev = raw + (size_t)y * (size_t)src_w + (size_t)active_x0;
        const uint8_t* row_od = raw + (size_t)(y + 1) * (size_t)src_w + (size_t)active_x0;
        for (int32_t k = k0; k < k_vec_end; k += 8) {
            const size_t off = (size_t)k * 4u;
            __m256i ve = _mm256_loadu_si256((const __m256i*)(row_ev + off));
            __m256i vo = _mm256_loadu_si256((const __m256i*)(row_od + off));
            vr  = _mm256_add_epi32(vr,  _mm256_and_si256(ve, m_ff));
            vg1 = _mm256_add_epi32(vg1, _mm256_and_si256(_mm256_srli_epi32(ve, 8), m_ff));
            vg2 = _mm256_add_epi32(vg2, _mm256_and_si256(vo, m_ff));
            vb  = _mm256_add_epi32(vb,  _mm256_and_si256(_mm256_srli_epi32(vo, 8), m_ff));
        }
        for (int32_t k = k_vec_end; k < k1; ++k) {
            const size_t off = (size_t)k * 4u;
            sr  += row_ev[off];
            sg1 += row_ev[off + 1u];
            sg2 += row_od[off];
            sb  += row_od[off + 1u];
        }
    }
    *out_r  = (int64_t)((sr  + hsum_u32_avx2(vr))  << 2);
    *out_g1 = (int64_t)((sg1 + hsum_u32_avx2(vg1)) << 2);
    *out_g2 = (int64_t)((sg2 + hsum_u32_avx2(vg2)) << 2);
    *out_b  = (int64_t)((sb  + hsum_u32_avx2(vb))  << 2);
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void bayer_ae_cell_u16_s4_avx512(
    const uint8_t* raw, int32_t src_w, int32_t active_x0, int32_t active_y0,
    int32_t ky0, int32_t ky1, int32_t k0, int32_t k1,
    int64_t* out_r, int64_t* out_g1, int64_t* out_g2, int64_t* out_b
) {
    const __m512i m_ev = _mm512_set1_epi64(0x0000000000000001LL);
    const __m512i m_od = _mm512_set1_epi64(0x0000000000010000LL);
    __m512i vr = _mm512_setzero_si512();
    __m512i vg1 = _mm512_setzero_si512();
    __m512i vg2 = _mm512_setzero_si512();
    __m512i vb = _mm512_setzero_si512();
    uint64_t sr = 0, sg1 = 0, sg2 = 0, sb = 0;

    int32_t k_vec_end = k0;
    {
        int32_t max_k_safe = (src_w - active_x0) / 4;
        int32_t lim = (k1 < max_k_safe) ? k1 : max_k_safe;
        if (lim > k0) k_vec_end = k0 + ((lim - k0) & ~7);
    }

    for (int32_t ky = ky0; ky < ky1; ++ky) {
        const int32_t y = active_y0 + ky * 4;
        const uint8_t* row_ev = raw + ((size_t)y * (size_t)src_w + (size_t)active_x0) * 2u;
        const uint8_t* row_od = raw + ((size_t)(y + 1) * (size_t)src_w + (size_t)active_x0) * 2u;
        __m512i a_ev = _mm512_setzero_si512();
        __m512i a_od = _mm512_setzero_si512();
        int32_t batch = 0;
        for (int32_t k = k0; k < k_vec_end; k += 8) {
            const size_t off = (size_t)k * 8u;
            a_ev = _mm512_add_epi16(a_ev, _mm512_srli_epi16(_mm512_loadu_si512((const void*)(row_ev + off)), 6));
            a_od = _mm512_add_epi16(a_od, _mm512_srli_epi16(_mm512_loadu_si512((const void*)(row_od + off)), 6));
            if (++batch == 31) {
                vr  = _mm512_add_epi32(vr,  _mm512_madd_epi16(a_ev, m_ev));
                vg1 = _mm512_add_epi32(vg1, _mm512_madd_epi16(a_ev, m_od));
                vg2 = _mm512_add_epi32(vg2, _mm512_madd_epi16(a_od, m_ev));
                vb  = _mm512_add_epi32(vb,  _mm512_madd_epi16(a_od, m_od));
                a_ev = _mm512_setzero_si512();
                a_od = _mm512_setzero_si512();
                batch = 0;
            }
        }
        if (batch > 0) {
            vr  = _mm512_add_epi32(vr,  _mm512_madd_epi16(a_ev, m_ev));
            vg1 = _mm512_add_epi32(vg1, _mm512_madd_epi16(a_ev, m_od));
            vg2 = _mm512_add_epi32(vg2, _mm512_madd_epi16(a_od, m_ev));
            vb  = _mm512_add_epi32(vb,  _mm512_madd_epi16(a_od, m_od));
        }
        for (int32_t k = k_vec_end; k < k1; ++k) {
            const size_t off = (size_t)k * 8u;
            sr  += (uint32_t)(load_u16_le(row_ev + off) >> 6);
            sg1 += (uint32_t)(load_u16_le(row_ev + off + 2u) >> 6);
            sg2 += (uint32_t)(load_u16_le(row_od + off) >> 6);
            sb  += (uint32_t)(load_u16_le(row_od + off + 2u) >> 6);
        }
    }
    *out_r  = (int64_t)(sr  + hsum_u32_avx512(vr));
    *out_g1 = (int64_t)(sg1 + hsum_u32_avx512(vg1));
    *out_g2 = (int64_t)(sg2 + hsum_u32_avx512(vg2));
    *out_b  = (int64_t)(sb  + hsum_u32_avx512(vb));
}

FUJI_AVX512_TARGET
static void bayer_ae_cell_u16_s2_avx512(
    const uint8_t* raw, int32_t src_w, int32_t active_x0, int32_t active_y0,
    int32_t ky0, int32_t ky1, int32_t k0, int32_t k1,
    int64_t* out_r, int64_t* out_g1, int64_t* out_g2, int64_t* out_b
) {
    const __m512i m_ev = _mm512_set1_epi32(0x00000001);
    const __m512i m_od = _mm512_set1_epi32(0x00010000);
    __m512i vr = _mm512_setzero_si512();
    __m512i vg1 = _mm512_setzero_si512();
    __m512i vg2 = _mm512_setzero_si512();
    __m512i vb = _mm512_setzero_si512();
    uint64_t sr = 0, sg1 = 0, sg2 = 0, sb = 0;

    int32_t k_vec_end = k0;
    {
        int32_t max_k_safe = (src_w - active_x0) / 2;
        int32_t lim = (k1 < max_k_safe) ? k1 : max_k_safe;
        if (lim > k0) k_vec_end = k0 + ((lim - k0) & ~15);
    }

    for (int32_t ky = ky0; ky < ky1; ++ky) {
        const int32_t y = active_y0 + ky * 2;
        const uint8_t* row_ev = raw + ((size_t)y * (size_t)src_w + (size_t)active_x0) * 2u;
        const uint8_t* row_od = raw + ((size_t)(y + 1) * (size_t)src_w + (size_t)active_x0) * 2u;
        __m512i a_ev = _mm512_setzero_si512();
        __m512i a_od = _mm512_setzero_si512();
        int32_t batch = 0;
        for (int32_t k = k0; k < k_vec_end; k += 16) {
            const size_t off = (size_t)k * 4u;
            a_ev = _mm512_add_epi16(a_ev, _mm512_srli_epi16(_mm512_loadu_si512((const void*)(row_ev + off)), 6));
            a_od = _mm512_add_epi16(a_od, _mm512_srli_epi16(_mm512_loadu_si512((const void*)(row_od + off)), 6));
            if (++batch == 31) {
                vr  = _mm512_add_epi32(vr,  _mm512_madd_epi16(a_ev, m_ev));
                vg1 = _mm512_add_epi32(vg1, _mm512_madd_epi16(a_ev, m_od));
                vg2 = _mm512_add_epi32(vg2, _mm512_madd_epi16(a_od, m_ev));
                vb  = _mm512_add_epi32(vb,  _mm512_madd_epi16(a_od, m_od));
                a_ev = _mm512_setzero_si512();
                a_od = _mm512_setzero_si512();
                batch = 0;
            }
        }
        if (batch > 0) {
            vr  = _mm512_add_epi32(vr,  _mm512_madd_epi16(a_ev, m_ev));
            vg1 = _mm512_add_epi32(vg1, _mm512_madd_epi16(a_ev, m_od));
            vg2 = _mm512_add_epi32(vg2, _mm512_madd_epi16(a_od, m_ev));
            vb  = _mm512_add_epi32(vb,  _mm512_madd_epi16(a_od, m_od));
        }
        for (int32_t k = k_vec_end; k < k1; ++k) {
            const size_t off = (size_t)k * 4u;
            sr  += (uint32_t)(load_u16_le(row_ev + off) >> 6);
            sg1 += (uint32_t)(load_u16_le(row_ev + off + 2u) >> 6);
            sg2 += (uint32_t)(load_u16_le(row_od + off) >> 6);
            sb  += (uint32_t)(load_u16_le(row_od + off + 2u) >> 6);
        }
    }
    *out_r  = (int64_t)(sr  + hsum_u32_avx512(vr));
    *out_g1 = (int64_t)(sg1 + hsum_u32_avx512(vg1));
    *out_g2 = (int64_t)(sg2 + hsum_u32_avx512(vg2));
    *out_b  = (int64_t)(sb  + hsum_u32_avx512(vb));
}

FUJI_AVX512_TARGET
static void bayer_ae_cell_u8_s4_avx512(
    const uint8_t* raw, int32_t src_w, int32_t active_x0, int32_t active_y0,
    int32_t ky0, int32_t ky1, int32_t k0, int32_t k1,
    int64_t* out_r, int64_t* out_g1, int64_t* out_g2, int64_t* out_b
) {
    const __m512i m_ff = _mm512_set1_epi32(0xFF);
    __m512i vr = _mm512_setzero_si512();
    __m512i vg1 = _mm512_setzero_si512();
    __m512i vg2 = _mm512_setzero_si512();
    __m512i vb = _mm512_setzero_si512();
    uint64_t sr = 0, sg1 = 0, sg2 = 0, sb = 0;

    int32_t k_vec_end = k0;
    {
        int32_t max_k_safe = (src_w - active_x0) / 4;
        int32_t lim = (k1 < max_k_safe) ? k1 : max_k_safe;
        if (lim > k0) k_vec_end = k0 + ((lim - k0) & ~15);
    }

    for (int32_t ky = ky0; ky < ky1; ++ky) {
        const int32_t y = active_y0 + ky * 4;
        const uint8_t* row_ev = raw + (size_t)y * (size_t)src_w + (size_t)active_x0;
        const uint8_t* row_od = raw + (size_t)(y + 1) * (size_t)src_w + (size_t)active_x0;
        for (int32_t k = k0; k < k_vec_end; k += 16) {
            const size_t off = (size_t)k * 4u;
            __m512i ve = _mm512_loadu_si512((const void*)(row_ev + off));
            __m512i vo = _mm512_loadu_si512((const void*)(row_od + off));
            vr  = _mm512_add_epi32(vr,  _mm512_and_si512(ve, m_ff));
            vg1 = _mm512_add_epi32(vg1, _mm512_and_si512(_mm512_srli_epi32(ve, 8), m_ff));
            vg2 = _mm512_add_epi32(vg2, _mm512_and_si512(vo, m_ff));
            vb  = _mm512_add_epi32(vb,  _mm512_and_si512(_mm512_srli_epi32(vo, 8), m_ff));
        }
        for (int32_t k = k_vec_end; k < k1; ++k) {
            const size_t off = (size_t)k * 4u;
            sr  += row_ev[off];
            sg1 += row_ev[off + 1u];
            sg2 += row_od[off];
            sb  += row_od[off + 1u];
        }
    }
    *out_r  = (int64_t)((sr  + hsum_u32_avx512(vr))  << 2);
    *out_g1 = (int64_t)((sg1 + hsum_u32_avx512(vg1)) << 2);
    *out_g2 = (int64_t)((sg2 + hsum_u32_avx512(vg2)) << 2);
    *out_b  = (int64_t)((sb  + hsum_u32_avx512(vb))  << 2);
}
#endif
#endif

static void bayer_ae_cell_scalar(
    const uint8_t* raw, int32_t src_w, int32_t is_16bit, int32_t active_x0, int32_t active_y0,
    int32_t step_px, int32_t ky0, int32_t ky1, int32_t k0, int32_t k1,
    int64_t* out_r, int64_t* out_g1, int64_t* out_g2, int64_t* out_b
) {
    uint64_t sr = 0, sg1 = 0, sg2 = 0, sb = 0;
    if (is_16bit) {
        const size_t k_byte_step = (size_t)step_px * 2u;
        for (int32_t ky = ky0; ky < ky1; ++ky) {
            const int32_t y = active_y0 + ky * step_px;
            const uint8_t* row_ev = raw + ((size_t)y * (size_t)src_w + (size_t)active_x0) * 2u;
            const uint8_t* row_od = raw + ((size_t)(y + 1) * (size_t)src_w + (size_t)active_x0) * 2u;
            for (int32_t k = k0; k < k1; ++k) {
                const size_t off = (size_t)k * k_byte_step;
                sr  += (uint32_t)(load_u16_le(row_ev + off) >> 6);
                sg1 += (uint32_t)(load_u16_le(row_ev + off + 2u) >> 6);
                sg2 += (uint32_t)(load_u16_le(row_od + off) >> 6);
                sb  += (uint32_t)(load_u16_le(row_od + off + 2u) >> 6);
            }
        }
        *out_r = (int64_t)sr; *out_g1 = (int64_t)sg1; *out_g2 = (int64_t)sg2; *out_b = (int64_t)sb;
    } else {
        for (int32_t ky = ky0; ky < ky1; ++ky) {
            const int32_t y = active_y0 + ky * step_px;
            const uint8_t* row_ev = raw + (size_t)y * (size_t)src_w + (size_t)active_x0;
            const uint8_t* row_od = raw + (size_t)(y + 1) * (size_t)src_w + (size_t)active_x0;
            for (int32_t k = k0; k < k1; ++k) {
                const size_t off = (size_t)k * (size_t)step_px;
                sr  += row_ev[off];
                sg1 += row_ev[off + 1u];
                sg2 += row_od[off];
                sb  += row_od[off + 1u];
            }
        }
        *out_r = (int64_t)(sr << 2); *out_g1 = (int64_t)(sg1 << 2);
        *out_g2 = (int64_t)(sg2 << 2); *out_b = (int64_t)(sb << 2);
    }
}

/* 4-bank privatized Bayer RGGB histogram accumulation (eliminates store-to-load forwarding stalls) */
static void bayer_hist_4bank_rows(
    const uint8_t* raw, int32_t src_w, int32_t is_16bit, int32_t active_x0, int32_t active_y0,
    int32_t step_px, int32_t ky0, int32_t ky1, int32_t k_total, int32_t* out_hist_1024
) {
    int32_t hr[4][256];
    int32_t hg1[4][256];
    int32_t hg2[4][256];
    int32_t hb[4][256];
    memset(hr,  0, sizeof(hr));
    memset(hg1, 0, sizeof(hg1));
    memset(hg2, 0, sizeof(hg2));
    memset(hb,  0, sizeof(hb));

    if (is_16bit) {
        const size_t st = (size_t)step_px * 2u;
        for (int32_t ky = ky0; ky < ky1; ++ky) {
            const int32_t y = active_y0 + ky * step_px;
            const uint8_t* re = raw + ((size_t)y * (size_t)src_w + (size_t)active_x0) * 2u;
            const uint8_t* ro = raw + ((size_t)(y + 1) * (size_t)src_w + (size_t)active_x0) * 2u;
            int32_t k = 0;
            for (; k + 4 <= k_total; k += 4) {
                const size_t o0 = (size_t)k * st;
                const size_t o1 = o0 + st;
                const size_t o2 = o1 + st;
                const size_t o3 = o2 + st;
                /* High byte of 16-bit LE pixel == (u16 >> 8) == ((u16 >> 6) >> 2) */
                hr[0][re[o0 + 1u]]++;  hg1[0][re[o0 + 3u]]++;  hg2[0][ro[o0 + 1u]]++;  hb[0][ro[o0 + 3u]]++;
                hr[1][re[o1 + 1u]]++;  hg1[1][re[o1 + 3u]]++;  hg2[1][ro[o1 + 1u]]++;  hb[1][ro[o1 + 3u]]++;
                hr[2][re[o2 + 1u]]++;  hg1[2][re[o2 + 3u]]++;  hg2[2][ro[o2 + 1u]]++;  hb[2][ro[o2 + 3u]]++;
                hr[3][re[o3 + 1u]]++;  hg1[3][re[o3 + 3u]]++;  hg2[3][ro[o3 + 1u]]++;  hb[3][ro[o3 + 3u]]++;
            }
            for (; k < k_total; ++k) {
                const size_t o = (size_t)k * st;
                hr[0][re[o + 1u]]++;  hg1[0][re[o + 3u]]++;  hg2[0][ro[o + 1u]]++;  hb[0][ro[o + 3u]]++;
            }
        }
    } else {
        const size_t st = (size_t)step_px;
        for (int32_t ky = ky0; ky < ky1; ++ky) {
            const int32_t y = active_y0 + ky * step_px;
            const uint8_t* re = raw + (size_t)y * (size_t)src_w + (size_t)active_x0;
            const uint8_t* ro = raw + (size_t)(y + 1) * (size_t)src_w + (size_t)active_x0;
            int32_t k = 0;
            for (; k + 4 <= k_total; k += 4) {
                const size_t o0 = (size_t)k * st;
                const size_t o1 = o0 + st;
                const size_t o2 = o1 + st;
                const size_t o3 = o2 + st;
                hr[0][re[o0]]++;  hg1[0][re[o0 + 1u]]++;  hg2[0][ro[o0]]++;  hb[0][ro[o0 + 1u]]++;
                hr[1][re[o1]]++;  hg1[1][re[o1 + 1u]]++;  hg2[1][ro[o1]]++;  hb[1][ro[o1 + 1u]]++;
                hr[2][re[o2]]++;  hg1[2][re[o2 + 1u]]++;  hg2[2][ro[o2]]++;  hb[2][ro[o2 + 1u]]++;
                hr[3][re[o3]]++;  hg1[3][re[o3 + 1u]]++;  hg2[3][ro[o3]]++;  hb[3][ro[o3 + 1u]]++;
            }
            for (; k < k_total; ++k) {
                const size_t o = (size_t)k * st;
                hr[0][re[o]]++;  hg1[0][re[o + 1u]]++;  hg2[0][ro[o]]++;  hb[0][ro[o + 1u]]++;
            }
        }
    }

    for (int32_t i = 0; i < 256; ++i) {
        out_hist_1024[i]       = hr[0][i]  + hr[1][i]  + hr[2][i]  + hr[3][i];
        out_hist_1024[256 + i] = hg1[0][i] + hg1[1][i] + hg1[2][i] + hg1[3][i];
        out_hist_1024[512 + i] = hg2[0][i] + hg2[1][i] + hg2[2][i] + hg2[3][i];
        out_hist_1024[768 + i] = hb[0][i]  + hb[1][i]  + hb[2][i]  + hb[3][i];
    }
}

static void bayer_ae_grid_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    bayer_ae_ctx* c = (bayer_ae_ctx*)vctx;
    const int32_t gy0 = (task_idx * 16) / num_tasks;
    const int32_t gy1 = ((task_idx + 1) * 16) / num_tasks;
    if (gy0 >= gy1) {
        if (c->compute_hist) memset(c->hist_per_thread[task_idx], 0, 1024u * sizeof(int32_t));
        return;
    }

    for (int32_t gy = gy0; gy < gy1; ++gy) {
        const int32_t ky0 = c->ky_start[gy];
        const int32_t ky1 = c->ky_end[gy];
        const int32_t row_base = gy * 16;
        for (int32_t gx = 0; gx < 16; ++gx) {
            const int32_t k0 = c->k_start[gx];
            const int32_t k1 = c->k_end[gx];
            const int32_t idx = row_base + gx;
            const int32_t cnt = (ky1 - ky0) * (k1 - k0);
            c->out_cnt[idx] = cnt;
            if (cnt <= 0) {
                c->out_r[idx] = 0; c->out_g1[idx] = 0; c->out_g2[idx] = 0; c->out_b[idx] = 0;
                continue;
            }
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
            if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                if (c->is_16bit) {
                    if (c->step_px == 4) {
                        bayer_ae_cell_u16_s4_avx512(c->raw, c->src_w, c->active_x0, c->active_y0, ky0, ky1, k0, k1,
                            &c->out_r[idx], &c->out_g1[idx], &c->out_g2[idx], &c->out_b[idx]);
                        continue;
                    } else if (c->step_px == 2) {
                        bayer_ae_cell_u16_s2_avx512(c->raw, c->src_w, c->active_x0, c->active_y0, ky0, ky1, k0, k1,
                            &c->out_r[idx], &c->out_g1[idx], &c->out_g2[idx], &c->out_b[idx]);
                        continue;
                    }
                } else if (c->step_px == 4) {
                    bayer_ae_cell_u8_s4_avx512(c->raw, c->src_w, c->active_x0, c->active_y0, ky0, ky1, k0, k1,
                        &c->out_r[idx], &c->out_g1[idx], &c->out_g2[idx], &c->out_b[idx]);
                    continue;
                }
            }
#endif
            if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                if (c->is_16bit) {
                    if (c->step_px == 4) {
                        bayer_ae_cell_u16_s4_avx2(c->raw, c->src_w, c->active_x0, c->active_y0, ky0, ky1, k0, k1,
                            &c->out_r[idx], &c->out_g1[idx], &c->out_g2[idx], &c->out_b[idx]);
                        continue;
                    } else if (c->step_px == 2) {
                        bayer_ae_cell_u16_s2_avx2(c->raw, c->src_w, c->active_x0, c->active_y0, ky0, ky1, k0, k1,
                            &c->out_r[idx], &c->out_g1[idx], &c->out_g2[idx], &c->out_b[idx]);
                        continue;
                    }
                } else if (c->step_px == 4) {
                    bayer_ae_cell_u8_s4_avx2(c->raw, c->src_w, c->active_x0, c->active_y0, ky0, ky1, k0, k1,
                        &c->out_r[idx], &c->out_g1[idx], &c->out_g2[idx], &c->out_b[idx]);
                    continue;
                }
            }
#endif
            bayer_ae_cell_scalar(c->raw, c->src_w, c->is_16bit, c->active_x0, c->active_y0, c->step_px, ky0, ky1, k0, k1,
                &c->out_r[idx], &c->out_g1[idx], &c->out_g2[idx], &c->out_b[idx]);
        }
    }

    if (c->compute_hist) {
        const int32_t ky0 = c->ky_start[gy0];
        const int32_t ky1 = c->ky_end[gy1 - 1];
        const int32_t k_total = c->k_end[15];
        if (ky0 < ky1 && k_total > 0) {
            bayer_hist_4bank_rows(c->raw, c->src_w, c->is_16bit, c->active_x0, c->active_y0,
                c->step_px, ky0, ky1, k_total, c->hist_per_thread[task_idx]);
        } else {
            memset(c->hist_per_thread[task_idx], 0, 1024u * sizeof(int32_t));
        }
    }
}

/* ---- CDAF Multi-Band 8-Band Tenengrad + Laplacian SIMD Reduction ---- */

typedef struct {
    const uint8_t* raw;
    int32_t src_w;
    int32_t src_h;
    int32_t is_16bit;
    int32_t step_px;
    int32_t ob_g;
    int32_t num_cells;
    int32_t simd_level;
    const int32_t* af_rects;
    int32_t* out_max_g;
    int64_t* out_sum_g;
    int32_t* out_cnt_g;
    int64_t* out_edge;
    int64_t* out_bands;
} bayer_cdaf_ctx;

static inline int32_t cdaf_sample14_scalar(const uint8_t* raw, size_t px_idx, int32_t is_16bit) {
    if (is_16bit) return (int32_t)(load_u16_le(raw + px_idx * 2u) >> 2);
    return ((int32_t)raw[px_idx]) << 6;
}

static void cdaf_cell_scalar_tail(
    const uint8_t* raw, int32_t src_w, int32_t is_16bit, int32_t step_px, int32_t ob_g,
    int32_t x_start, int32_t px1,
    size_t row_off, size_t row_off2, size_t row_off4, size_t row_off8,
    int32_t has_d1, int32_t has_d2, int32_t has_d4,
    int32_t* io_max_g, int64_t* io_sum_g, int32_t* io_cnt_g,
    int64_t* io_b0, int64_t* io_b1, int64_t* io_b2, int64_t* io_b3,
    int64_t* io_b4, int64_t* io_b5, int64_t* io_b6, int64_t* io_b7
) {
    int32_t max_g = *io_max_g;
    int64_t sum_g = *io_sum_g;
    int32_t cnt_g = *io_cnt_g;
    int64_t b0 = *io_b0, b1 = *io_b1, b2 = *io_b2, b3 = *io_b3;
    int64_t b4 = *io_b4, b5 = *io_b5, b6 = *io_b6, b7 = *io_b7;

    for (int32_t x = x_start; x < px1; x += step_px) {
        const int32_t sig14 = cdaf_sample14_scalar(raw, row_off + (size_t)x, is_16bit);
        int32_t v14 = sig14 + ob_g;
        if (v14 > 0xFFFF) v14 = 0xFFFF;
        if (v14 > max_g) max_g = v14;
        sum_g += v14;
        cnt_g++;

        if (x + 2 < src_w) {
            const int32_t gR1 = cdaf_sample14_scalar(raw, row_off + (size_t)(x + 2), is_16bit);
            const int64_t dH1 = (int64_t)(gR1 - sig14);
            b0 += (int64_t)((uint64_t)(dH1 * dH1) >> 10);
            if (x + 4 < src_w) {
                const int32_t gR2 = cdaf_sample14_scalar(raw, row_off + (size_t)(x + 4), is_16bit);
                const int64_t dH2 = (int64_t)(gR2 - sig14);
                const int64_t lapH1 = (int64_t)((gR1 << 1) - sig14 - gR2);
                b1 += (int64_t)((uint64_t)(dH2 * dH2) >> 10);
                b2 += (int64_t)((uint64_t)(lapH1 * lapH1) >> 9);
                if (x + 8 < src_w) {
                    const int32_t gR4 = cdaf_sample14_scalar(raw, row_off + (size_t)(x + 8), is_16bit);
                    const int64_t lapH2 = (int64_t)((gR2 << 1) - sig14 - gR4);
                    b3 += (int64_t)((uint64_t)(lapH2 * lapH2) >> 9);
                }
            }
        }
        if (has_d1) {
            const int32_t gD1 = cdaf_sample14_scalar(raw, row_off2 + (size_t)x, is_16bit);
            const int64_t dV1 = (int64_t)(gD1 - sig14);
            b4 += (int64_t)((uint64_t)(dV1 * dV1) >> 10);
            if (has_d2) {
                const int32_t gD2 = cdaf_sample14_scalar(raw, row_off4 + (size_t)x, is_16bit);
                const int64_t dV2 = (int64_t)(gD2 - sig14);
                const int64_t lapV1 = (int64_t)((gD1 << 1) - sig14 - gD2);
                b5 += (int64_t)((uint64_t)(dV2 * dV2) >> 10);
                b6 += (int64_t)((uint64_t)(lapV1 * lapV1) >> 9);
                if (has_d4) {
                    const int32_t gD4 = cdaf_sample14_scalar(raw, row_off8 + (size_t)x, is_16bit);
                    const int64_t lapV2 = (int64_t)((gD2 << 1) - sig14 - gD4);
                    b7 += (int64_t)((uint64_t)(lapV2 * lapV2) >> 9);
                }
            }
        }
    }

    *io_max_g = max_g; *io_sum_g = sum_g; *io_cnt_g = cnt_g;
    *io_b0 = b0; *io_b1 = b1; *io_b2 = b2; *io_b3 = b3;
    *io_b4 = b4; *io_b5 = b5; *io_b6 = b6; *io_b7 = b7;
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static inline __m256i cdaf_load8_avx2(const uint8_t* row_ptr, int32_t x, int32_t is_16bit, int32_t step_px, __m256i m_ffff, __m256i m_ff) {
    if (is_16bit) {
        const uint8_t* p = row_ptr + (size_t)x * 2u;
        if (step_px == 2) {
            __m256i v = _mm256_loadu_si256((const __m256i*)p);
            return _mm256_srli_epi32(_mm256_and_si256(v, m_ffff), 2);
        } else {
            /* step_px == 4: lanes [a0,a2,b0,b2 | a4,a6,b4,b6]; consistent across all neighbor loads */
            __m256i a = _mm256_loadu_si256((const __m256i*)p);
            __m256i b = _mm256_loadu_si256((const __m256i*)(p + 32u));
            __m256i v = _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b), _MM_SHUFFLE(2, 0, 2, 0)));
            return _mm256_srli_epi32(_mm256_and_si256(v, m_ffff), 2);
        }
    } else {
        const uint8_t* p = row_ptr + (size_t)x;
        if (step_px == 2) {
            __m128i raw16 = _mm_loadu_si128((const __m128i*)p);
            __m256i v = _mm256_cvtepu16_epi32(raw16);
            return _mm256_slli_epi32(_mm256_and_si256(v, m_ff), 6);
        } else {
            __m256i v = _mm256_loadu_si256((const __m256i*)p);
            return _mm256_slli_epi32(_mm256_and_si256(v, m_ff), 6);
        }
    }
}

FUJI_AVX2_TARGET
static void cdaf_cell_avx2(
    const uint8_t* raw, int32_t src_w, int32_t src_h, int32_t is_16bit, int32_t step_px, int32_t ob_g,
    int32_t py0, int32_t py1, int32_t px0, int32_t px1,
    int32_t* out_max_g, int64_t* out_sum_g, int32_t* out_cnt_g, int64_t* out_edge, int64_t* out_bands8
) {
    const __m256i m_ffff = _mm256_set1_epi32(0xFFFF);
    const __m256i m_ff   = _mm256_set1_epi32(0xFF);
    const __m256i v_obg  = _mm256_set1_epi32(ob_g);
    const __m256i v_maxc = _mm256_set1_epi32(0xFFFF);
    const int32_t x_vec_span = 8 * step_px;
    const int32_t x_safe_max = src_w - (8 + x_vec_span);
    const int32_t x_limit = (px1 - x_vec_span < x_safe_max) ? (px1 - x_vec_span) : x_safe_max;

    int32_t max_g = 0;
    int64_t sum_g = 0;
    int32_t cnt_g = 0;
    int64_t b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0, b7 = 0;

    for (int32_t y = py0; y < py1; y += step_px) {
        const size_t row_off = (size_t)y * (size_t)src_w;
        const int32_t has_d1 = (y + 2 < src_h);
        const int32_t has_d2 = has_d1 && (y + 4 < src_h);
        const int32_t has_d4 = has_d2 && (y + 8 < src_h);
        const size_t row_off2 = has_d1 ? (size_t)(y + 2) * (size_t)src_w : 0u;
        const size_t row_off4 = has_d2 ? (size_t)(y + 4) * (size_t)src_w : 0u;
        const size_t row_off8 = has_d4 ? (size_t)(y + 8) * (size_t)src_w : 0u;
        const size_t elem_sz = is_16bit ? 2u : 1u;
        const uint8_t* r0 = raw + row_off * elem_sz;
        const uint8_t* r2 = raw + row_off2 * elem_sz;
        const uint8_t* r4 = raw + row_off4 * elem_sz;
        const uint8_t* r8 = raw + row_off8 * elem_sz;

        __m256i vmax = _mm256_set1_epi32(max_g);
        __m256i vsum = _mm256_setzero_si256();
        __m256i vb0 = _mm256_setzero_si256(), vb1 = _mm256_setzero_si256();
        __m256i vb2 = _mm256_setzero_si256(), vb3 = _mm256_setzero_si256();
        __m256i vb4 = _mm256_setzero_si256(), vb5 = _mm256_setzero_si256();
        __m256i vb6 = _mm256_setzero_si256(), vb7 = _mm256_setzero_si256();
        int32_t vec_iters = 0;

        int32_t x = px0;
        for (; x <= x_limit; x += x_vec_span) {
            __m256i s   = cdaf_load8_avx2(r0, x,     is_16bit, step_px, m_ffff, m_ff);
            __m256i v14 = _mm256_min_epi32(_mm256_add_epi32(s, v_obg), v_maxc);
            vmax = _mm256_max_epi32(vmax, v14);
            vsum = _mm256_add_epi32(vsum, v14);

            __m256i gR1 = cdaf_load8_avx2(r0, x + 2, is_16bit, step_px, m_ffff, m_ff);
            __m256i gR2 = cdaf_load8_avx2(r0, x + 4, is_16bit, step_px, m_ffff, m_ff);
            __m256i gR4 = cdaf_load8_avx2(r0, x + 8, is_16bit, step_px, m_ffff, m_ff);

            __m256i dH1  = _mm256_sub_epi32(gR1, s);
            __m256i dH2  = _mm256_sub_epi32(gR2, s);
            __m256i lap1 = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_slli_epi32(gR1, 1), s), gR2);
            __m256i lap2 = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_slli_epi32(gR2, 1), s), gR4);

            vb0 = _mm256_add_epi32(vb0, _mm256_srli_epi32(_mm256_mullo_epi32(dH1, dH1), 10));
            vb1 = _mm256_add_epi32(vb1, _mm256_srli_epi32(_mm256_mullo_epi32(dH2, dH2), 10));
            vb2 = _mm256_add_epi32(vb2, _mm256_srli_epi32(_mm256_mullo_epi32(lap1, lap1), 9));
            vb3 = _mm256_add_epi32(vb3, _mm256_srli_epi32(_mm256_mullo_epi32(lap2, lap2), 9));

            if (has_d1) {
                __m256i gD1 = cdaf_load8_avx2(r2, x, is_16bit, step_px, m_ffff, m_ff);
                __m256i dV1 = _mm256_sub_epi32(gD1, s);
                vb4 = _mm256_add_epi32(vb4, _mm256_srli_epi32(_mm256_mullo_epi32(dV1, dV1), 10));
                if (has_d2) {
                    __m256i gD2 = cdaf_load8_avx2(r4, x, is_16bit, step_px, m_ffff, m_ff);
                    __m256i dV2 = _mm256_sub_epi32(gD2, s);
                    __m256i lapV1 = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_slli_epi32(gD1, 1), s), gD2);
                    vb5 = _mm256_add_epi32(vb5, _mm256_srli_epi32(_mm256_mullo_epi32(dV2, dV2), 10));
                    vb6 = _mm256_add_epi32(vb6, _mm256_srli_epi32(_mm256_mullo_epi32(lapV1, lapV1), 9));
                    if (has_d4) {
                        __m256i gD4 = cdaf_load8_avx2(r8, x, is_16bit, step_px, m_ffff, m_ff);
                        __m256i lapV2 = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_slli_epi32(gD2, 1), s), gD4);
                        vb7 = _mm256_add_epi32(vb7, _mm256_srli_epi32(_mm256_mullo_epi32(lapV2, lapV2), 9));
                    }
                }
            }
            cnt_g += 8;
            if (++vec_iters == 256) {
                sum_g += (int64_t)hsum_u32_avx2(vsum); vsum = _mm256_setzero_si256();
                b0 += (int64_t)hsum_u32_avx2(vb0); vb0 = _mm256_setzero_si256();
                b1 += (int64_t)hsum_u32_avx2(vb1); vb1 = _mm256_setzero_si256();
                b2 += (int64_t)hsum_u32_avx2(vb2); vb2 = _mm256_setzero_si256();
                b3 += (int64_t)hsum_u32_avx2(vb3); vb3 = _mm256_setzero_si256();
                b4 += (int64_t)hsum_u32_avx2(vb4); vb4 = _mm256_setzero_si256();
                b5 += (int64_t)hsum_u32_avx2(vb5); vb5 = _mm256_setzero_si256();
                b6 += (int64_t)hsum_u32_avx2(vb6); vb6 = _mm256_setzero_si256();
                b7 += (int64_t)hsum_u32_avx2(vb7); vb7 = _mm256_setzero_si256();
                vec_iters = 0;
            }
        }
        if (vec_iters > 0) {
            int32_t rm = hmax_epi32_avx2(vmax);
            if (rm > max_g) max_g = rm;
            sum_g += (int64_t)hsum_u32_avx2(vsum);
            b0 += (int64_t)hsum_u32_avx2(vb0); b1 += (int64_t)hsum_u32_avx2(vb1);
            b2 += (int64_t)hsum_u32_avx2(vb2); b3 += (int64_t)hsum_u32_avx2(vb3);
            b4 += (int64_t)hsum_u32_avx2(vb4); b5 += (int64_t)hsum_u32_avx2(vb5);
            b6 += (int64_t)hsum_u32_avx2(vb6); b7 += (int64_t)hsum_u32_avx2(vb7);
        } else if (x > px0) {
            int32_t rm = hmax_epi32_avx2(vmax);
            if (rm > max_g) max_g = rm;
        }
        if (x < px1) {
            cdaf_cell_scalar_tail(raw, src_w, is_16bit, step_px, ob_g, x, px1,
                row_off, row_off2, row_off4, row_off8, has_d1, has_d2, has_d4,
                &max_g, &sum_g, &cnt_g, &b0, &b1, &b2, &b3, &b4, &b5, &b6, &b7);
        }
    }

    *out_max_g = max_g;
    *out_sum_g = sum_g;
    *out_cnt_g = cnt_g;
    *out_edge  = b0 + b4;
    out_bands8[0] = b0; out_bands8[1] = b1; out_bands8[2] = b2; out_bands8[3] = b3;
    out_bands8[4] = b4; out_bands8[5] = b5; out_bands8[6] = b6; out_bands8[7] = b7;
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static inline __m512i cdaf_load16_avx512(
    const uint8_t* row_ptr, int32_t x, int32_t is_16bit, int32_t step_px,
    __m512i m_ffff, __m512i m_ff, __m512i idx_s4
) {
    if (is_16bit) {
        const uint8_t* p = row_ptr + (size_t)x * 2u;
        if (step_px == 2) {
            __m512i v = _mm512_loadu_si512((const void*)p);
            return _mm512_srli_epi32(_mm512_and_si512(v, m_ffff), 2);
        } else {
            __m512i a = _mm512_loadu_si512((const void*)p);
            __m512i b = _mm512_loadu_si512((const void*)(p + 64u));
            __m512i v = _mm512_permutex2var_epi32(a, idx_s4, b);
            return _mm512_srli_epi32(_mm512_and_si512(v, m_ffff), 2);
        }
    } else {
        const uint8_t* p = row_ptr + (size_t)x;
        if (step_px == 2) {
            __m256i raw32 = _mm256_loadu_si256((const __m256i*)p);
            __m512i v = _mm512_cvtepu16_epi32(raw32);
            return _mm512_slli_epi32(_mm512_and_si512(v, m_ff), 6);
        } else {
            __m512i v = _mm512_loadu_si512((const void*)p);
            return _mm512_slli_epi32(_mm512_and_si512(v, m_ff), 6);
        }
    }
}

FUJI_AVX512_TARGET
static void cdaf_cell_avx512(
    const uint8_t* raw, int32_t src_w, int32_t src_h, int32_t is_16bit, int32_t step_px, int32_t ob_g,
    int32_t py0, int32_t py1, int32_t px0, int32_t px1,
    int32_t* out_max_g, int64_t* out_sum_g, int32_t* out_cnt_g, int64_t* out_edge, int64_t* out_bands8
) {
    const __m512i m_ffff = _mm512_set1_epi32(0xFFFF);
    const __m512i m_ff   = _mm512_set1_epi32(0xFF);
    const __m512i idx_s4 = _mm512_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30);
    const __m512i v_obg  = _mm512_set1_epi32(ob_g);
    const __m512i v_maxc = _mm512_set1_epi32(0xFFFF);
    const int32_t x_vec_span = 16 * step_px;
    const int32_t x_safe_max = src_w - (8 + x_vec_span);
    const int32_t x_limit = (px1 - x_vec_span < x_safe_max) ? (px1 - x_vec_span) : x_safe_max;

    int32_t max_g = 0;
    int64_t sum_g = 0;
    int32_t cnt_g = 0;
    int64_t b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0, b7 = 0;

    for (int32_t y = py0; y < py1; y += step_px) {
        const size_t row_off = (size_t)y * (size_t)src_w;
        const int32_t has_d1 = (y + 2 < src_h);
        const int32_t has_d2 = has_d1 && (y + 4 < src_h);
        const int32_t has_d4 = has_d2 && (y + 8 < src_h);
        const size_t row_off2 = has_d1 ? (size_t)(y + 2) * (size_t)src_w : 0u;
        const size_t row_off4 = has_d2 ? (size_t)(y + 4) * (size_t)src_w : 0u;
        const size_t row_off8 = has_d4 ? (size_t)(y + 8) * (size_t)src_w : 0u;
        const size_t elem_sz = is_16bit ? 2u : 1u;
        const uint8_t* r0 = raw + row_off * elem_sz;
        const uint8_t* r2 = raw + row_off2 * elem_sz;
        const uint8_t* r4 = raw + row_off4 * elem_sz;
        const uint8_t* r8 = raw + row_off8 * elem_sz;

        __m512i vmax = _mm512_set1_epi32(max_g);
        __m512i vsum = _mm512_setzero_si512();
        __m512i vb0 = _mm512_setzero_si512(), vb1 = _mm512_setzero_si512();
        __m512i vb2 = _mm512_setzero_si512(), vb3 = _mm512_setzero_si512();
        __m512i vb4 = _mm512_setzero_si512(), vb5 = _mm512_setzero_si512();
        __m512i vb6 = _mm512_setzero_si512(), vb7 = _mm512_setzero_si512();
        int32_t vec_iters = 0;

        int32_t x = px0;
        for (; x <= x_limit; x += x_vec_span) {
            __m512i s   = cdaf_load16_avx512(r0, x,     is_16bit, step_px, m_ffff, m_ff, idx_s4);
            __m512i v14 = _mm512_min_epi32(_mm512_add_epi32(s, v_obg), v_maxc);
            vmax = _mm512_max_epi32(vmax, v14);
            vsum = _mm512_add_epi32(vsum, v14);

            __m512i gR1 = cdaf_load16_avx512(r0, x + 2, is_16bit, step_px, m_ffff, m_ff, idx_s4);
            __m512i gR2 = cdaf_load16_avx512(r0, x + 4, is_16bit, step_px, m_ffff, m_ff, idx_s4);
            __m512i gR4 = cdaf_load16_avx512(r0, x + 8, is_16bit, step_px, m_ffff, m_ff, idx_s4);

            __m512i dH1  = _mm512_sub_epi32(gR1, s);
            __m512i dH2  = _mm512_sub_epi32(gR2, s);
            __m512i lap1 = _mm512_sub_epi32(_mm512_sub_epi32(_mm512_slli_epi32(gR1, 1), s), gR2);
            __m512i lap2 = _mm512_sub_epi32(_mm512_sub_epi32(_mm512_slli_epi32(gR2, 1), s), gR4);

            vb0 = _mm512_add_epi32(vb0, _mm512_srli_epi32(_mm512_mullo_epi32(dH1, dH1), 10));
            vb1 = _mm512_add_epi32(vb1, _mm512_srli_epi32(_mm512_mullo_epi32(dH2, dH2), 10));
            vb2 = _mm512_add_epi32(vb2, _mm512_srli_epi32(_mm512_mullo_epi32(lap1, lap1), 9));
            vb3 = _mm512_add_epi32(vb3, _mm512_srli_epi32(_mm512_mullo_epi32(lap2, lap2), 9));

            if (has_d1) {
                __m512i gD1 = cdaf_load16_avx512(r2, x, is_16bit, step_px, m_ffff, m_ff, idx_s4);
                __m512i dV1 = _mm512_sub_epi32(gD1, s);
                vb4 = _mm512_add_epi32(vb4, _mm512_srli_epi32(_mm512_mullo_epi32(dV1, dV1), 10));
                if (has_d2) {
                    __m512i gD2 = cdaf_load16_avx512(r4, x, is_16bit, step_px, m_ffff, m_ff, idx_s4);
                    __m512i dV2 = _mm512_sub_epi32(gD2, s);
                    __m512i lapV1 = _mm512_sub_epi32(_mm512_sub_epi32(_mm512_slli_epi32(gD1, 1), s), gD2);
                    vb5 = _mm512_add_epi32(vb5, _mm512_srli_epi32(_mm512_mullo_epi32(dV2, dV2), 10));
                    vb6 = _mm512_add_epi32(vb6, _mm512_srli_epi32(_mm512_mullo_epi32(lapV1, lapV1), 9));
                    if (has_d4) {
                        __m512i gD4 = cdaf_load16_avx512(r8, x, is_16bit, step_px, m_ffff, m_ff, idx_s4);
                        __m512i lapV2 = _mm512_sub_epi32(_mm512_sub_epi32(_mm512_slli_epi32(gD2, 1), s), gD4);
                        vb7 = _mm512_add_epi32(vb7, _mm512_srli_epi32(_mm512_mullo_epi32(lapV2, lapV2), 9));
                    }
                }
            }
            cnt_g += 16;
            if (++vec_iters == 256) {
                sum_g += (int64_t)hsum_u32_avx512(vsum); vsum = _mm512_setzero_si512();
                b0 += (int64_t)hsum_u32_avx512(vb0); vb0 = _mm512_setzero_si512();
                b1 += (int64_t)hsum_u32_avx512(vb1); vb1 = _mm512_setzero_si512();
                b2 += (int64_t)hsum_u32_avx512(vb2); vb2 = _mm512_setzero_si512();
                b3 += (int64_t)hsum_u32_avx512(vb3); vb3 = _mm512_setzero_si512();
                b4 += (int64_t)hsum_u32_avx512(vb4); vb4 = _mm512_setzero_si512();
                b5 += (int64_t)hsum_u32_avx512(vb5); vb5 = _mm512_setzero_si512();
                b6 += (int64_t)hsum_u32_avx512(vb6); vb6 = _mm512_setzero_si512();
                b7 += (int64_t)hsum_u32_avx512(vb7); vb7 = _mm512_setzero_si512();
                vec_iters = 0;
            }
        }
        if (vec_iters > 0) {
            int32_t rm = hmax_epi32_avx512(vmax);
            if (rm > max_g) max_g = rm;
            sum_g += (int64_t)hsum_u32_avx512(vsum);
            b0 += (int64_t)hsum_u32_avx512(vb0); b1 += (int64_t)hsum_u32_avx512(vb1);
            b2 += (int64_t)hsum_u32_avx512(vb2); b3 += (int64_t)hsum_u32_avx512(vb3);
            b4 += (int64_t)hsum_u32_avx512(vb4); b5 += (int64_t)hsum_u32_avx512(vb5);
            b6 += (int64_t)hsum_u32_avx512(vb6); b7 += (int64_t)hsum_u32_avx512(vb7);
        } else if (x > px0) {
            int32_t rm = hmax_epi32_avx512(vmax);
            if (rm > max_g) max_g = rm;
        }
        if (x < px1) {
            cdaf_cell_scalar_tail(raw, src_w, is_16bit, step_px, ob_g, x, px1,
                row_off, row_off2, row_off4, row_off8, has_d1, has_d2, has_d4,
                &max_g, &sum_g, &cnt_g, &b0, &b1, &b2, &b3, &b4, &b5, &b6, &b7);
        }
    }

    *out_max_g = max_g;
    *out_sum_g = sum_g;
    *out_cnt_g = cnt_g;
    *out_edge  = b0 + b4;
    out_bands8[0] = b0; out_bands8[1] = b1; out_bands8[2] = b2; out_bands8[3] = b3;
    out_bands8[4] = b4; out_bands8[5] = b5; out_bands8[6] = b6; out_bands8[7] = b7;
}
#endif
#endif

static void bayer_cdaf_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const bayer_cdaf_ctx* c = (const bayer_cdaf_ctx*)vctx;
    const int32_t c0 = (task_idx * c->num_cells) / num_tasks;
    const int32_t c1 = ((task_idx + 1) * c->num_cells) / num_tasks;
    for (int32_t idx = c0; idx < c1; ++idx) {
        const int32_t py0 = c->af_rects[idx * 4 + 0];
        const int32_t py1 = c->af_rects[idx * 4 + 1];
        const int32_t px0 = c->af_rects[idx * 4 + 2];
        const int32_t px1 = c->af_rects[idx * 4 + 3];
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
        if (c->simd_level >= FUJI_ISP_SIMD_AVX512 && (c->step_px == 2 || c->step_px == 4)) {
            cdaf_cell_avx512(c->raw, c->src_w, c->src_h, c->is_16bit, c->step_px, c->ob_g,
                py0, py1, px0, px1,
                &c->out_max_g[idx], &c->out_sum_g[idx], &c->out_cnt_g[idx], &c->out_edge[idx], &c->out_bands[idx * 8]);
            continue;
        }
#endif
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2 && (c->step_px == 2 || c->step_px == 4)) {
            cdaf_cell_avx2(c->raw, c->src_w, c->src_h, c->is_16bit, c->step_px, c->ob_g,
                py0, py1, px0, px1,
                &c->out_max_g[idx], &c->out_sum_g[idx], &c->out_cnt_g[idx], &c->out_edge[idx], &c->out_bands[idx * 8]);
            continue;
        }
#endif
        int32_t max_g = 0, cnt_g = 0;
        int64_t sum_g = 0;
        int64_t b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0, b7 = 0;
        for (int32_t y = py0; y < py1; y += c->step_px) {
            const size_t row_off = (size_t)y * (size_t)c->src_w;
            const int32_t has_d1 = (y + 2 < c->src_h);
            const int32_t has_d2 = has_d1 && (y + 4 < c->src_h);
            const int32_t has_d4 = has_d2 && (y + 8 < c->src_h);
            const size_t row_off2 = has_d1 ? (size_t)(y + 2) * (size_t)c->src_w : 0u;
            const size_t row_off4 = has_d2 ? (size_t)(y + 4) * (size_t)c->src_w : 0u;
            const size_t row_off8 = has_d4 ? (size_t)(y + 8) * (size_t)c->src_w : 0u;
            cdaf_cell_scalar_tail(c->raw, c->src_w, c->is_16bit, c->step_px, c->ob_g, px0, px1,
                row_off, row_off2, row_off4, row_off8, has_d1, has_d2, has_d4,
                &max_g, &sum_g, &cnt_g, &b0, &b1, &b2, &b3, &b4, &b5, &b6, &b7);
        }
        c->out_max_g[idx] = max_g;
        c->out_sum_g[idx] = sum_g;
        c->out_cnt_g[idx] = cnt_g;
        c->out_edge[idx]  = b0 + b4;
        c->out_bands[idx * 8 + 0] = b0; c->out_bands[idx * 8 + 1] = b1;
        c->out_bands[idx * 8 + 2] = b2; c->out_bands[idx * 8 + 3] = b3;
        c->out_bands[idx * 8 + 4] = b4; c->out_bands[idx * 8 + 5] = b5;
        c->out_bands[idx * 8 + 6] = b6; c->out_bands[idx * 8 + 7] = b7;
    }
}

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
) {
    if (!raw || !ae_cfg || !out_cell_sum_r || !out_cell_sum_g1 || !out_cell_sum_g2 || !out_cell_sum_b || !out_cell_count) {
        return -1;
    }
    const int32_t src_w     = ae_cfg[0];
    const int32_t src_h     = ae_cfg[1];
    const int32_t is_16bit  = ae_cfg[2];
    const int32_t active_x0 = ae_cfg[3];
    const int32_t active_y0 = ae_cfg[4];
    const int32_t active_w  = ae_cfg[5];
    const int32_t active_h  = ae_cfg[6];
    const int32_t threads   = ae_cfg[7];

    if (src_w < 2 || src_h < 2 || active_x0 < 0 || active_y0 < 0 || active_w < 2 || active_h < 2 ||
        active_x0 + active_w > src_w || active_y0 + active_h > src_h) {
        return -2;
    }

    const int32_t step_quad = (active_w >= 512 && active_h >= 256) ? 2 : 1;
    const int32_t step_px   = step_quad * 2;
    const int32_t n_x = ((active_w - 2) / step_px) + 1;
    const int32_t n_y = ((active_h - 2) / step_px) + 1;

    bayer_ae_ctx ae_ctx;
    ae_ctx.raw          = raw;
    ae_ctx.src_w        = src_w;
    ae_ctx.src_h        = src_h;
    ae_ctx.is_16bit     = is_16bit;
    ae_ctx.active_x0    = active_x0;
    ae_ctx.active_y0    = active_y0;
    ae_ctx.step_px      = step_px;
    ae_ctx.simd_level   = get_simd_level();
    ae_ctx.out_r        = out_cell_sum_r;
    ae_ctx.out_g1       = out_cell_sum_g1;
    ae_ctx.out_g2       = out_cell_sum_g2;
    ae_ctx.out_b        = out_cell_sum_b;
    ae_ctx.out_cnt      = out_cell_count;
    ae_ctx.compute_hist = (out_hist_rggb != NULL) ? 1 : 0;

    int32_t cur_k = 0;
    for (int32_t gx = 0; gx < 16; ++gx) {
        ae_ctx.k_start[gx] = cur_k;
        while (cur_k < n_x) {
            int32_t g = (int32_t)(((int64_t)(cur_k * step_px) * 16LL) / (int64_t)active_w);
            if (g > 15) g = 15;
            if (g != gx) break;
            cur_k++;
        }
        ae_ctx.k_end[gx] = cur_k;
    }
    int32_t cur_ky = 0;
    for (int32_t gy = 0; gy < 16; ++gy) {
        ae_ctx.ky_start[gy] = cur_ky;
        while (cur_ky < n_y) {
            int32_t g = (int32_t)(((int64_t)(cur_ky * step_px) * 16LL) / (int64_t)active_h);
            if (g > 15) g = 15;
            if (g != gy) break;
            cur_ky++;
        }
        ae_ctx.ky_end[gy] = cur_ky;
    }

    const int64_t ae_pixels = (int64_t)active_w * (int64_t)active_h;
    int32_t ae_tasks = (ae_pixels >= 262144LL && threads != 1)
        ? resolve_threads(threads, 16, 2)
        : 1;
    pool_parallel_run(ae_tasks, bayer_ae_grid_worker, &ae_ctx);

    if (out_hist_rggb != NULL) {
        memcpy(out_hist_rggb, ae_ctx.hist_per_thread[0], 1024u * sizeof(int32_t));
        for (int32_t t = 1; t < ae_tasks; ++t) {
            const int32_t* h = ae_ctx.hist_per_thread[t];
            for (int32_t i = 0; i < 1024; ++i) {
                out_hist_rggb[i] += h[i];
            }
        }
    }

    if (af_cfg != NULL) {
        const int32_t af_rows    = af_cfg[0];
        const int32_t af_cols    = af_cfg[1];
        const int32_t af_step_px = af_cfg[2];
        const int32_t ob_g       = af_cfg[3];
        if (af_rows < 1 || af_cols < 1 || af_step_px < 2 || !af_rects ||
            !out_af_max_g || !out_af_sum_g || !out_af_cnt_g || !out_af_edge || !out_af_bands) {
            return -3;
        }
        const int32_t num_cells = af_rows * af_cols;
        bayer_cdaf_ctx cdaf_ctx;
        cdaf_ctx.raw        = raw;
        cdaf_ctx.src_w      = src_w;
        cdaf_ctx.src_h      = src_h;
        cdaf_ctx.is_16bit   = is_16bit;
        cdaf_ctx.step_px    = af_step_px;
        cdaf_ctx.ob_g       = ob_g;
        cdaf_ctx.num_cells  = num_cells;
        cdaf_ctx.simd_level = ae_ctx.simd_level;
        cdaf_ctx.af_rects   = af_rects;
        cdaf_ctx.out_max_g  = out_af_max_g;
        cdaf_ctx.out_sum_g  = out_af_sum_g;
        cdaf_ctx.out_cnt_g  = out_af_cnt_g;
        cdaf_ctx.out_edge   = out_af_edge;
        cdaf_ctx.out_bands  = out_af_bands;

        int32_t cdaf_tasks = (num_cells >= 4 && ae_pixels >= 131072LL && threads != 1)
            ? resolve_threads(threads, num_cells, 4)
            : 1;
        pool_parallel_run(cdaf_tasks, bayer_cdaf_worker, &cdaf_ctx);
    }

    return 0;
}
