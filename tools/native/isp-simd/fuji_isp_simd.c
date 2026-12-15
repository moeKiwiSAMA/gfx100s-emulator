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
#define FUJI_SSE41_TARGET __attribute__((target("sse4.1")))
#else
#define FUJI_X86_64 0
#define FUJI_HAS_AVX512_TARGET 0
#endif

#define FUJI_PI 3.14159265358979323846
#define FUJI_ISP_MAX_THREADS 16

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

static int parse_simd_cap_env(int* out_allow_sse41) {
    const char* env = getenv("FUJI_ISP_SIMD_MAX");
    if (out_allow_sse41) *out_allow_sse41 = 1;
    if (env == NULL || env[0] == '\0') return FUJI_ISP_SIMD_AVX512;
    if (ascii_eq_ci(env, "scalar") || ascii_eq_ci(env, "0")) {
        if (out_allow_sse41) *out_allow_sse41 = 0;
        return FUJI_ISP_SIMD_SCALAR;
    }
    if (ascii_eq_ci(env, "sse2") || ascii_eq_ci(env, "1")) {
        if (out_allow_sse41) *out_allow_sse41 = 0;
        return FUJI_ISP_SIMD_SSE2;
    }
    if (ascii_eq_ci(env, "sse41") || ascii_eq_ci(env, "sse4.1")) {
        if (out_allow_sse41) *out_allow_sse41 = 1;
        return FUJI_ISP_SIMD_SSE2;
    }
    if (ascii_eq_ci(env, "avx2")   || ascii_eq_ci(env, "2")) return FUJI_ISP_SIMD_AVX2;
    if (ascii_eq_ci(env, "avx512") || ascii_eq_ci(env, "3")) return FUJI_ISP_SIMD_AVX512;
    return FUJI_ISP_SIMD_AVX512;
}

static int g_hw_has_sse41 = -1;

#if FUJI_X86_64
static uint64_t read_xcr0(void) {
    uint32_t eax = 0u, edx = 0u;
    __asm__ __volatile__("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0u));
    return ((uint64_t)edx << 32) | (uint64_t)eax;
}

static int detect_hw_simd_level(void) {
    unsigned int eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    g_hw_has_sse41 = 0;
    if (!__get_cpuid(0u, &eax, &ebx, &ecx, &edx)) {
        return FUJI_ISP_SIMD_SCALAR;
    }
    unsigned int max_leaf = eax;
    if (max_leaf < 1u) return FUJI_ISP_SIMD_SCALAR;

    __get_cpuid(1u, &eax, &ebx, &ecx, &edx);
    int has_sse2    = (edx & (1u << 26)) != 0u;
    int has_sse41   = (ecx & (1u << 19)) != 0u;
    int has_osxsave = (ecx & (1u << 27)) != 0u;
    int has_avx     = (ecx & (1u << 28)) != 0u;
    int has_fma     = (ecx & (1u << 12)) != 0u;
    if (!has_sse2) return FUJI_ISP_SIMD_SCALAR;
    g_hw_has_sse41 = has_sse41 ? 1 : 0;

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
    g_hw_has_sse41 = 0;
    return FUJI_ISP_SIMD_SCALAR;
}
#endif

static int g_hw_simd_level = -1;

static int get_simd_level(void) {
    if (g_hw_simd_level < 0) {
        g_hw_simd_level = detect_hw_simd_level();
    }
    int allow_sse41 = 1;
    int cap = parse_simd_cap_env(&allow_sse41);
    (void)allow_sse41;
    return g_hw_simd_level < cap ? g_hw_simd_level : cap;
}

static int get_has_sse41(void) {
    if (g_hw_simd_level < 0) {
        g_hw_simd_level = detect_hw_simd_level();
    }
    int allow_sse41 = 1;
    int cap = parse_simd_cap_env(&allow_sse41);
    return (g_hw_has_sse41 && allow_sse41 && cap >= FUJI_ISP_SIMD_SSE2) ? 1 : 0;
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
        case FUJI_ISP_SIMD_SSE2:   return get_has_sse41() ? "sse4.1-mt" : "sse2-mt";
        default:                   return "scalar-mt";
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_simd_default_threads(void) {
    return detect_default_threads();
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_simd_has_sse41(void) {
    return get_has_sse41();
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
    if (req_threads <= 0 && t > 8) t = 8;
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

static int32_t resolve_threads_heavy(int32_t req_threads, int32_t work_items, int32_t min_items_per_thread) {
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
    int32_t black_level_12, int32_t black_scale_q16,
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

        if (black_level_12 > 0) {
            int32_t sr = r_lin - black_level_12; if (sr < 0) sr = 0;
            int32_t sg = g_lin - black_level_12; if (sg < 0) sg = 0;
            int32_t sb = b_lin - black_level_12; if (sb < 0) sb = 0;
            r_lin = clamp_i32((sr * black_scale_q16 + 32768) >> 16, 0, 4095);
            g_lin = clamp_i32((sg * black_scale_q16 + 32768) >> 16, 0, 4095);
            b_lin = clamp_i32((sb * black_scale_q16 + 32768) >> 16, 0, 4095);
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
    int32_t black_level_12, int32_t black_scale_q16,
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
        isp_process_row_scalar(sp, sc, sn, sy_odd, src_x_map, off_x, end_x, black_level_12, black_scale_q16, gain_r, gain_g, gain_b, unity_gain, has_ccm, ccm, lut_r, lut_g, lut_b, lut3d, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, row_r, row_g, row_b, row_y);
        return;
    }

    const __m256i v_zero  = _mm256_setzero_si256();
    const __m256i v_one   = _mm256_set1_epi32(1);
    const __m256i v_two   = _mm256_set1_epi32(2);
    const __m256i v_4095  = _mm256_set1_epi32(4095);
    const __m256i v_255   = _mm256_set1_epi32(255);
    const __m256i v_512   = _mm256_set1_epi32(512);
    const __m256i v_bl12  = _mm256_set1_epi32(black_level_12);
    const __m256i v_bscl  = _mm256_set1_epi32(black_scale_q16);
    const __m256i v_32768 = _mm256_set1_epi32(32768);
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

        if (black_level_12 > 0) {
            r_lin = _mm256_max_epi32(v_zero, _mm256_sub_epi32(r_lin, v_bl12));
            g_lin = _mm256_max_epi32(v_zero, _mm256_sub_epi32(g_lin, v_bl12));
            b_lin = _mm256_max_epi32(v_zero, _mm256_sub_epi32(b_lin, v_bl12));
            r_lin = _mm256_min_epi32(v_4095, _mm256_srli_epi32(_mm256_add_epi32(_mm256_mullo_epi32(r_lin, v_bscl), v_32768), 16));
            g_lin = _mm256_min_epi32(v_4095, _mm256_srli_epi32(_mm256_add_epi32(_mm256_mullo_epi32(g_lin, v_bscl), v_32768), 16));
            b_lin = _mm256_min_epi32(v_4095, _mm256_srli_epi32(_mm256_add_epi32(_mm256_mullo_epi32(b_lin, v_bscl), v_32768), 16));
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
        isp_process_row_scalar(sp, sc, sn, sy_odd, src_x_map, x, end_x, black_level_12, black_scale_q16, gain_r, gain_g, gain_b, unity_gain, has_ccm, ccm, lut_r, lut_g, lut_b, lut3d, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, row_r, row_g, row_b, row_y);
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
    int32_t black_level_12, int32_t black_scale_q16,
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
        isp_process_row_scalar(sp, sc, sn, sy_odd, src_x_map, off_x, end_x, black_level_12, black_scale_q16, gain_r, gain_g, gain_b, unity_gain, has_ccm, ccm, lut_r, lut_g, lut_b, lut3d, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, row_r, row_g, row_b, row_y);
        return;
    }

    const __m512i v_zero  = _mm512_setzero_si512();
    const __m512i v_one   = _mm512_set1_epi32(1);
    const __m512i v_two   = _mm512_set1_epi32(2);
    const __m512i v_4095  = _mm512_set1_epi32(4095);
    const __m512i v_255   = _mm512_set1_epi32(255);
    const __m512i v_512   = _mm512_set1_epi32(512);
    const __m512i v_bl12  = _mm512_set1_epi32(black_level_12);
    const __m512i v_bscl  = _mm512_set1_epi32(black_scale_q16);
    const __m512i v_32768 = _mm512_set1_epi32(32768);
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

        if (black_level_12 > 0) {
            r_lin = _mm512_max_epi32(v_zero, _mm512_sub_epi32(r_lin, v_bl12));
            g_lin = _mm512_max_epi32(v_zero, _mm512_sub_epi32(g_lin, v_bl12));
            b_lin = _mm512_max_epi32(v_zero, _mm512_sub_epi32(b_lin, v_bl12));
            r_lin = _mm512_min_epi32(v_4095, _mm512_srli_epi32(_mm512_add_epi32(_mm512_mullo_epi32(r_lin, v_bscl), v_32768), 16));
            g_lin = _mm512_min_epi32(v_4095, _mm512_srli_epi32(_mm512_add_epi32(_mm512_mullo_epi32(g_lin, v_bscl), v_32768), 16));
            b_lin = _mm512_min_epi32(v_4095, _mm512_srli_epi32(_mm512_add_epi32(_mm512_mullo_epi32(b_lin, v_bscl), v_32768), 16));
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
        isp_process_row_scalar(sp, sc, sn, sy_odd, src_x_map, x, end_x, black_level_12, black_scale_q16, gain_r, gain_g, gain_b, unity_gain, has_ccm, ccm, lut_r, lut_g, lut_b, lut3d, has_yuv_mat, yuv_mat, yuv_shift, yuv_half, row_r, row_g, row_b, row_y);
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
FUJI_SSE41_TARGET
static void pack_interior_yuv_sse41(
    const uint8_t* row_r, const uint8_t* row_g, const uint8_t* row_b, const uint8_t* row_y,
    int32_t even_start, int32_t even_end,
    int32_t mono_mode, int32_t has_yuv_mat, const int32_t* yuv_mat, int32_t yuv_shift, int32_t yuv_half,
    int32_t is_semi_planar, int32_t is_yyuv422, uint8_t* dst_row, uint8_t* uv_row
) {
    const __m128i ones_8   = _mm_set1_epi8(1);
    const __m128i v_zero   = _mm_setzero_si128();
    const __m128i v_255    = _mm_set1_epi32(255);
    const __m128i v_128    = _mm_set1_epi32(128);
    const __m128i v_u0     = _mm_set1_epi32(has_yuv_mat ? yuv_mat[3] : -43);
    const __m128i v_u1     = _mm_set1_epi32(has_yuv_mat ? yuv_mat[4] : -85);
    const __m128i v_u2     = _mm_set1_epi32(has_yuv_mat ? yuv_mat[5] : 128);
    const __m128i v_v0     = _mm_set1_epi32(has_yuv_mat ? yuv_mat[6] : 128);
    const __m128i v_v1     = _mm_set1_epi32(has_yuv_mat ? yuv_mat[7] : -107);
    const __m128i v_v2     = _mm_set1_epi32(has_yuv_mat ? yuv_mat[8] : -21);
    const __m128i v_half   = _mm_set1_epi32(has_yuv_mat ? yuv_half : 128);
    const int32_t sh       = has_yuv_mat ? yuv_shift : 8;
    const __m128i uv_mono  = _mm_set1_epi8((char)0x80);
    const __m128i pack4    = _mm_setr_epi8(0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);

    int32_t x = even_start;
    for (; x + 16 <= even_end; x += 16) {
        __m128i uv16;
        if (mono_mode) {
            uv16 = uv_mono;
        } else {
            __m128i r16 = _mm_srli_epi16(_mm_maddubs_epi16(_mm_loadu_si128((const __m128i*)(row_r + x)), ones_8), 1);
            __m128i g16 = _mm_srli_epi16(_mm_maddubs_epi16(_mm_loadu_si128((const __m128i*)(row_g + x)), ones_8), 1);
            __m128i b16 = _mm_srli_epi16(_mm_maddubs_epi16(_mm_loadu_si128((const __m128i*)(row_b + x)), ones_8), 1);

            __m128i ar0 = _mm_cvtepu16_epi32(r16);
            __m128i ag0 = _mm_cvtepu16_epi32(g16);
            __m128i ab0 = _mm_cvtepu16_epi32(b16);
            __m128i u0  = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_mullo_epi32(v_u0, ar0), _mm_mullo_epi32(v_u1, ag0)), _mm_add_epi32(_mm_mullo_epi32(v_u2, ab0), v_half)), sh), v_128);
            __m128i v0  = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_mullo_epi32(v_v0, ar0), _mm_mullo_epi32(v_v1, ag0)), _mm_add_epi32(_mm_mullo_epi32(v_v2, ab0), v_half)), sh), v_128);
            u0 = _mm_max_epi32(v_zero, _mm_min_epi32(v_255, u0));
            v0 = _mm_max_epi32(v_zero, _mm_min_epi32(v_255, v0));

            __m128i ar1 = _mm_cvtepu16_epi32(_mm_srli_si128(r16, 8));
            __m128i ag1 = _mm_cvtepu16_epi32(_mm_srli_si128(g16, 8));
            __m128i ab1 = _mm_cvtepu16_epi32(_mm_srli_si128(b16, 8));
            __m128i u1  = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_mullo_epi32(v_u0, ar1), _mm_mullo_epi32(v_u1, ag1)), _mm_add_epi32(_mm_mullo_epi32(v_u2, ab1), v_half)), sh), v_128);
            __m128i v1  = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_mullo_epi32(v_v0, ar1), _mm_mullo_epi32(v_v1, ag1)), _mm_add_epi32(_mm_mullo_epi32(v_v2, ab1), v_half)), sh), v_128);
            u1 = _mm_max_epi32(v_zero, _mm_min_epi32(v_255, u1));
            v1 = _mm_max_epi32(v_zero, _mm_min_epi32(v_255, v1));

            uint64_t u64 = ((uint64_t)(uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi8(u0, pack4))) |
                           (((uint64_t)(uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi8(u1, pack4))) << 32);
            uint64_t v64 = ((uint64_t)(uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi8(v0, pack4))) |
                           (((uint64_t)(uint32_t)_mm_cvtsi128_si32(_mm_shuffle_epi8(v1, pack4))) << 32);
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

static uint64_t isp_af_contrast_row_sse2(const uint8_t* yp1, const uint8_t* yc, const uint8_t* yn1, int32_t x_start, int32_t x_end) {
    __m128i acc = _mm_setzero_si128();
    int32_t x = x_start;
    for (; x + 16 <= x_end; x += 16) {
        __m128i l = _mm_loadu_si128((const __m128i*)(yc + x - 1));
        __m128i r = _mm_loadu_si128((const __m128i*)(yc + x + 1));
        __m128i u = _mm_loadu_si128((const __m128i*)(yp1 + x));
        __m128i d = _mm_loadu_si128((const __m128i*)(yn1 + x));
        acc = _mm_add_epi64(acc, _mm_sad_epu8(l, r));
        acc = _mm_add_epi64(acc, _mm_sad_epu8(u, d));
    }
    uint64_t lanes[2];
    _mm_storeu_si128((__m128i*)lanes, acc);
    uint64_t sum = lanes[0] + lanes[1];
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
    int32_t black_level_12, black_scale_q16;
    int32_t gain_r, gain_g, gain_b, unity_gain;
    int32_t has_ccm, has_yuv_mat, mono_mode;
    int32_t yuv_shift, yuv_half, same_dims;
    int32_t peaking_active, peaking_thr;
    uint8_t hi_y, hi_cb, hi_cr;
    int32_t compute_hist;
    int32_t compute_af;
    int simd_level;
    int has_sse41;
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
                        ctx->black_level_12, ctx->black_scale_q16,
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
                        ctx->black_level_12, ctx->black_scale_q16,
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
                        ctx->black_level_12, ctx->black_scale_q16,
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
                                } else if (ctx->has_sse41) {
                                    pack_interior_yuv_sse41(row_r, row_g, row_b, row_y, even_start, even_end, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, 1, 0, NULL, uv_row);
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
                            } else if (ctx->has_sse41) {
                                pack_interior_yuv_sse41(row_r, row_g, row_b, row_y, even_start, even_end, ctx->mono_mode, ctx->has_yuv_mat, ctx->yuv_mat, ctx->yuv_shift, ctx->yuv_half, 0, ctx->is_yyuv422, dst_row, NULL);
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
                } else if (simd_level >= FUJI_ISP_SIMD_SSE2) {
                    af_sum += isp_af_contrast_row_sse2(yp1, yc, yn1, af_x0, af_x1);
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
    int32_t bl12 = is_16bit ? (((uint32_t)flags >> FUJI_ISP_FLAG_BLACK_LEVEL_SHIFT) & 0xFFFu) : 0;
    if (bl12 > 4094) bl12 = 4094;
    ctx.black_level_12  = bl12;
    ctx.black_scale_q16 = (bl12 > 0)
        ? (int32_t)((4095LL * 65536LL + ((4095 - bl12) >> 1)) / (4095 - bl12))
        : 65536;
    ctx.gain_r          = gain_r;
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
    ctx.has_sse41      = get_has_sse41();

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
    if (disjoint && total_bytes >= 262144LL && height >= 32) {
        int32_t max_t = (total_bytes >= 16777216LL) ? 12 : ((total_bytes >= 4194304LL) ? 8 : 4);
        int32_t ntasks = resolve_threads(max_t, height, 16);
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

/* ========================================================================= */
/* Wave 2 A2: Single-Pass EV Exposure Bayer U16 Scaler (AVX-512/AVX2/Scalar) */
/* ========================================================================= */

static void scale_bayer_u16_ev_scalar(
    const uint8_t* src,
    uint8_t* dst,
    int32_t n,
    int32_t scale_q16,
    int32_t black,
    int32_t max_adu
) {
    const int64_t s64 = (int64_t)scale_q16;
    const int64_t b64 = (int64_t)black;
    const int64_t m64 = (int64_t)max_adu;
    for (int32_t i = 0; i < n; ++i) {
        uint16_t raw_u16;
        memcpy(&raw_u16, src + (size_t)i * 2u, 2u);
        int64_t num = ((int64_t)raw_u16 - b64) * s64 + 32768LL;
        int64_t shifted = num >> 16;
        int64_t v = b64 + shifted;
        if (v < 0) v = 0;
        else if (v > m64) v = m64;
        uint16_t out_u16 = (uint16_t)v;
        memcpy(dst + (size_t)i * 2u, &out_u16, 2u);
    }
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void scale_bayer_u16_ev_avx2(
    const uint8_t* src,
    uint8_t* dst,
    int32_t n,
    int32_t scale_q16,
    int32_t black,
    int32_t max_adu
) {
    const __m256i v_black64 = _mm256_set1_epi64x((int64_t)black);
    const __m256i v_scale64 = _mm256_set1_epi64x((int64_t)scale_q16);
    const __m256i v_half64  = _mm256_set1_epi64x(32768LL);
    const __m256i v_zero64  = _mm256_setzero_si256();
    const __m128i v_zero32  = _mm_setzero_si128();
    const __m128i v_max32   = _mm_set1_epi32(max_adu);

    int32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m128i v16 = _mm_loadu_si128((const __m128i*)(src + (size_t)i * 2u));

        __m256i lo_s64 = _mm256_cvtepu16_epi64(v16);
        __m256i lo_diff = _mm256_sub_epi64(lo_s64, v_black64);
        __m256i lo_num = _mm256_add_epi64(_mm256_mul_epi32(lo_diff, v_scale64), v_half64);
        __m256i lo_sign = _mm256_cmpgt_epi64(v_zero64, lo_num);
        __m256i lo_sh = _mm256_or_si256(_mm256_srli_epi64(lo_num, 16), _mm256_slli_epi64(lo_sign, 48));
        __m256i lo_val = _mm256_add_epi64(lo_sh, v_black64);

        __m256i hi_s64 = _mm256_cvtepu16_epi64(_mm_srli_si128(v16, 8));
        __m256i hi_diff = _mm256_sub_epi64(hi_s64, v_black64);
        __m256i hi_num = _mm256_add_epi64(_mm256_mul_epi32(hi_diff, v_scale64), v_half64);
        __m256i hi_sign = _mm256_cmpgt_epi64(v_zero64, hi_num);
        __m256i hi_sh = _mm256_or_si256(_mm256_srli_epi64(hi_num, 16), _mm256_slli_epi64(hi_sign, 48));
        __m256i hi_val = _mm256_add_epi64(hi_sh, v_black64);

        __m128i lo32 = _mm_castps_si128(_mm_shuffle_ps(
            _mm_castsi128_ps(_mm256_castsi256_si128(lo_val)),
            _mm_castsi128_ps(_mm256_extracti128_si256(lo_val, 1)),
            0x88
        ));
        __m128i hi32 = _mm_castps_si128(_mm_shuffle_ps(
            _mm_castsi128_ps(_mm256_castsi256_si128(hi_val)),
            _mm_castsi128_ps(_mm256_extracti128_si256(hi_val, 1)),
            0x88
        ));
        lo32 = _mm_min_epi32(_mm_max_epi32(lo32, v_zero32), v_max32);
        hi32 = _mm_min_epi32(_mm_max_epi32(hi32, v_zero32), v_max32);
        __m128i out16 = _mm_packus_epi32(lo32, hi32);
        _mm_storeu_si128((__m128i*)(dst + (size_t)i * 2u), out16);
    }
    if (i < n) {
        scale_bayer_u16_ev_scalar(src + (size_t)i * 2u, dst + (size_t)i * 2u, n - i, scale_q16, black, max_adu);
    }
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void scale_bayer_u16_ev_avx512(
    const uint8_t* src,
    uint8_t* dst,
    int32_t n,
    int32_t scale_q16,
    int32_t black,
    int32_t max_adu
) {
    const __m512i v_black64 = _mm512_set1_epi64((int64_t)black);
    const __m512i v_scale64 = _mm512_set1_epi64((int64_t)scale_q16);
    const __m512i v_half64  = _mm512_set1_epi64(32768LL);
    const __m512i v_zero64  = _mm512_setzero_si512();
    const __m512i v_max64   = _mm512_set1_epi64((int64_t)max_adu);

    int32_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v0 = _mm_loadu_si128((const __m128i*)(src + (size_t)i * 2u));
        __m128i v1 = _mm_loadu_si128((const __m128i*)(src + (size_t)(i + 8) * 2u));

        __m512i d0 = _mm512_sub_epi64(_mm512_cvtepu16_epi64(v0), v_black64);
        __m512i d1 = _mm512_sub_epi64(_mm512_cvtepu16_epi64(v1), v_black64);
        __m512i n0 = _mm512_add_epi64(_mm512_mul_epi32(d0, v_scale64), v_half64);
        __m512i n1 = _mm512_add_epi64(_mm512_mul_epi32(d1, v_scale64), v_half64);
        __m512i r0 = _mm512_add_epi64(_mm512_srai_epi64(n0, 16), v_black64);
        __m512i r1 = _mm512_add_epi64(_mm512_srai_epi64(n1, 16), v_black64);
        r0 = _mm512_min_epi64(_mm512_max_epi64(r0, v_zero64), v_max64);
        r1 = _mm512_min_epi64(_mm512_max_epi64(r1, v_zero64), v_max64);

        _mm_storeu_si128((__m128i*)(dst + (size_t)i * 2u), _mm512_cvtepi64_epi16(r0));
        _mm_storeu_si128((__m128i*)(dst + (size_t)(i + 8) * 2u), _mm512_cvtepi64_epi16(r1));
    }
    for (; i + 8 <= n; i += 8) {
        __m128i v0 = _mm_loadu_si128((const __m128i*)(src + (size_t)i * 2u));
        __m512i d0 = _mm512_sub_epi64(_mm512_cvtepu16_epi64(v0), v_black64);
        __m512i n0 = _mm512_add_epi64(_mm512_mul_epi32(d0, v_scale64), v_half64);
        __m512i r0 = _mm512_add_epi64(_mm512_srai_epi64(n0, 16), v_black64);
        r0 = _mm512_min_epi64(_mm512_max_epi64(r0, v_zero64), v_max64);
        _mm_storeu_si128((__m128i*)(dst + (size_t)i * 2u), _mm512_cvtepi64_epi16(r0));
    }
    if (i < n) {
        scale_bayer_u16_ev_scalar(src + (size_t)i * 2u, dst + (size_t)i * 2u, n - i, scale_q16, black, max_adu);
    }
}
#endif
#endif

typedef struct {
    const uint8_t* src;
    uint8_t* dst;
    int32_t sample_count;
    int32_t scale_q16;
    int32_t black;
    int32_t max_adu;
    int32_t simd_level;
} bayer_ev_scale_ctx;

static void bayer_ev_scale_dispatch(
    const uint8_t* src,
    uint8_t* dst,
    int32_t n,
    int32_t scale_q16,
    int32_t black,
    int32_t max_adu,
    int32_t level
) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
    if (level >= FUJI_ISP_SIMD_AVX512) {
        scale_bayer_u16_ev_avx512(src, dst, n, scale_q16, black, max_adu);
        return;
    }
#endif
    if (level >= FUJI_ISP_SIMD_AVX2) {
        scale_bayer_u16_ev_avx2(src, dst, n, scale_q16, black, max_adu);
        return;
    }
#else
    (void)level;
#endif
    scale_bayer_u16_ev_scalar(src, dst, n, scale_q16, black, max_adu);
}

static void bayer_ev_scale_worker(int32_t tid, int32_t nthreads, void* arg) {
    const bayer_ev_scale_ctx* c = (const bayer_ev_scale_ctx*)arg;
    const int32_t start = (int32_t)(((int64_t)c->sample_count * (int64_t)tid) / (int64_t)nthreads);
    const int32_t end   = (int32_t)(((int64_t)c->sample_count * (int64_t)(tid + 1)) / (int64_t)nthreads);
    const int32_t count = end - start;
    if (count > 0) {
        bayer_ev_scale_dispatch(
            c->src + (size_t)start * 2u,
            c->dst + (size_t)start * 2u,
            count,
            c->scale_q16,
            c->black,
            c->max_adu,
            c->simd_level
        );
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_scale_bayer_u16_ev(
    const uint8_t* src,
    uint8_t* dst,
    int32_t sample_count,
    int32_t scale_q16,
    int32_t black,
    int32_t max_adu
) {
    if (!src || !dst || sample_count < 0 || scale_q16 < 0 || black < 0 || max_adu < 0 || max_adu > 65535) {
        return -1;
    }
    if (sample_count == 0) return 0;
    const int32_t level = get_simd_level();
    if (sample_count >= 1048576) {
        bayer_ev_scale_ctx ctx;
        ctx.src = src;
        ctx.dst = dst;
        ctx.sample_count = sample_count;
        ctx.scale_q16 = scale_q16;
        ctx.black = black;
        ctx.max_adu = max_adu;
        ctx.simd_level = level;
        int32_t tasks = resolve_threads(0, sample_count, 262144);
        pool_parallel_run(tasks, bayer_ev_scale_worker, &ctx);
    } else {
        bayer_ev_scale_dispatch(src, dst, sample_count, scale_q16, black, max_adu, level);
    }
    return 0;
}

/* ========================================================================= */
/* Wave 2 S1: 102MP Still Bayer & UYVY422/YYUV422 MT+NT Strip Upscalers      */
/* ========================================================================= */

static void expand_bayer16_row_scalar(
    const uint8_t* src_row,
    const int32_t* src_pair_x,
    int32_t pair_count,
    int32_t shift,
    uint8_t* row_out
) {
    if (shift == 0) {
        for (int32_t p = 0; p < pair_count; ++p) {
            uint32_t pair32;
            memcpy(&pair32, src_row + (size_t)src_pair_x[p] * 2u, 4u);
            memcpy(row_out + (size_t)p * 4u, &pair32, 4u);
        }
    } else {
        for (int32_t p = 0; p < pair_count; ++p) {
            uint32_t pair32;
            memcpy(&pair32, src_row + (size_t)src_pair_x[p] * 2u, 4u);
            uint16_t lo = (uint16_t)((pair32 & 0xFFFFu) >> shift);
            uint16_t hi = (uint16_t)((pair32 >> 16) >> shift);
            uint32_t out32 = (uint32_t)lo | ((uint32_t)hi << 16);
            memcpy(row_out + (size_t)p * 4u, &out32, 4u);
        }
    }
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void expand_bayer16_row_avx2(
    const uint8_t* src_row,
    const int32_t* src_pair_x,
    int32_t pair_count,
    int32_t shift,
    uint8_t* row_out
) {
    int32_t p = 0;
    if (shift == 0) {
        for (; p + 8 <= pair_count; p += 8) {
            __m256i idx = _mm256_loadu_si256((const __m256i*)(src_pair_x + p));
            __m256i v = _mm256_i32gather_epi32((const int*)src_row, idx, 2);
            _mm256_storeu_si256((__m256i*)(row_out + (size_t)p * 4u), v);
        }
    } else {
        __m128i v_shift = _mm_cvtsi32_si128(shift);
        for (; p + 8 <= pair_count; p += 8) {
            __m256i idx = _mm256_loadu_si256((const __m256i*)(src_pair_x + p));
            __m256i v = _mm256_i32gather_epi32((const int*)src_row, idx, 2);
            v = _mm256_srl_epi16(v, v_shift);
            _mm256_storeu_si256((__m256i*)(row_out + (size_t)p * 4u), v);
        }
    }
    if (p < pair_count) {
        expand_bayer16_row_scalar(src_row, src_pair_x + p, pair_count - p, shift, row_out + (size_t)p * 4u);
    }
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void expand_bayer16_row_avx512(
    const uint8_t* src_row,
    const int32_t* src_pair_x,
    int32_t pair_count,
    int32_t shift,
    uint8_t* row_out
) {
    int32_t p = 0;
    if (shift == 0) {
        for (; p + 16 <= pair_count; p += 16) {
            __m512i idx = _mm512_loadu_si512((const void*)(src_pair_x + p));
            __m512i v = _mm512_i32gather_epi32(idx, (const void*)src_row, 2);
            _mm512_storeu_si512((void*)(row_out + (size_t)p * 4u), v);
        }
    } else {
        __m128i v_shift = _mm_cvtsi32_si128(shift);
        for (; p + 16 <= pair_count; p += 16) {
            __m512i idx = _mm512_loadu_si512((const void*)(src_pair_x + p));
            __m512i v = _mm512_i32gather_epi32(idx, (const void*)src_row, 2);
            v = _mm512_srl_epi16(v, v_shift);
            _mm512_storeu_si512((void*)(row_out + (size_t)p * 4u), v);
        }
    }
    if (p < pair_count) {
        expand_bayer16_row_scalar(src_row, src_pair_x + p, pair_count - p, shift, row_out + (size_t)p * 4u);
    }
}
#endif
#endif

static void expand_bayer8_row_scalar(
    const uint8_t* src_row,
    const int32_t* src_pair_x,
    int32_t pair_count,
    int32_t shift,
    uint8_t* row_out
) {
    for (int32_t p = 0; p < pair_count; ++p) {
        int32_t sx = src_pair_x[p];
        uint16_t lo = (uint16_t)(((uint32_t)src_row[sx] * 257u) >> shift);
        uint16_t hi = (uint16_t)(((uint32_t)src_row[sx + 1] * 257u) >> shift);
        uint32_t out32 = (uint32_t)lo | ((uint32_t)hi << 16);
        memcpy(row_out + (size_t)p * 4u, &out32, 4u);
    }
}

typedef struct {
    const uint8_t* src;
    int32_t src_w;
    int32_t src_h;
    int32_t is_16bit;
    int32_t crop_y;
    int32_t crop_h;
    uint8_t* dst;
    int32_t dst_w;
    int32_t frame_h;
    int32_t first_row;
    int32_t rows;
    int32_t dst_stride;
    int32_t shift;
    int32_t simd_level;
    int32_t use_nt;
    const int32_t* src_pair_x;
} still_bayer_upscale_ctx;

static void still_bayer_upscale_worker(int32_t tid, int32_t nthreads, void* arg) {
    const still_bayer_upscale_ctx* c = (const still_bayer_upscale_ctx*)arg;
    const int32_t r0 = (int32_t)(((int64_t)c->rows * (int64_t)tid) / (int64_t)nthreads);
    const int32_t r1 = (int32_t)(((int64_t)c->rows * (int64_t)(tid + 1)) / (int64_t)nthreads);
    if (r0 >= r1) return;

    const int32_t pair_count = c->dst_w >> 1;
    const size_t row_bytes = (size_t)c->dst_w * 2u;
    uint8_t* row_buf = (uint8_t*)malloc(row_bytes * 2u);
    if (!row_buf) return;
    uint8_t* row_cache[2] = { row_buf, row_buf + row_bytes };
    int32_t cached_sy[2] = { -1, -1 };

    const size_t src_row_stride = (size_t)c->src_w * (c->is_16bit ? 2u : 1u);
    const size_t dst_stride = (size_t)c->dst_stride;

    for (int32_t j = r0; j < r1; ++j) {
        const int32_t y = c->first_row + j;
        const int32_t parity = y & 1;
        int32_t sy = c->crop_y + (int32_t)(((int64_t)(y >> 1) * (int64_t)c->crop_h) / (int64_t)c->frame_h) * 2 + parity;
        if (sy < 0) sy = 0;
        else if (sy >= c->src_h) sy = c->src_h - 1;

        if (cached_sy[parity] != sy) {
            const uint8_t* s_row = c->src + (size_t)sy * src_row_stride;
            if (c->is_16bit) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
                if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                    expand_bayer16_row_avx512(s_row, c->src_pair_x, pair_count, c->shift, row_cache[parity]);
                } else
#endif
                if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                    expand_bayer16_row_avx2(s_row, c->src_pair_x, pair_count, c->shift, row_cache[parity]);
                } else
#endif
                {
                    expand_bayer16_row_scalar(s_row, c->src_pair_x, pair_count, c->shift, row_cache[parity]);
                }
            } else {
                expand_bayer8_row_scalar(s_row, c->src_pair_x, pair_count, c->shift, row_cache[parity]);
            }
            cached_sy[parity] = sy;
        }

        uint8_t* d_row = c->dst + (size_t)j * dst_stride;
#if FUJI_X86_64
        if (c->use_nt) {
#if FUJI_HAS_AVX512_TARGET
            if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                copy_bytes_nt_avx512(d_row, row_cache[parity], row_bytes);
                continue;
            }
#endif
            if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                copy_bytes_nt_avx2(d_row, row_cache[parity], row_bytes);
                continue;
            }
        }
#endif
        memcpy(d_row, row_cache[parity], row_bytes);
    }

#if FUJI_X86_64
    if (c->use_nt && c->simd_level >= FUJI_ISP_SIMD_AVX2) {
        _mm_sfence();
    }
#endif
    free(row_buf);
}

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
) {
    if (!src || !dst || src_w < 2 || src_h < 2 || dst_w < 2 || (dst_w & 1) != 0 ||
        frame_h < 2 || first_row < 0 || rows < 1 || first_row > frame_h - rows ||
        dst_stride < dst_w * 2 || dst_bits < 8 || dst_bits > 16 ||
        crop_x < 0 || crop_y < 0 || crop_w < 2 || crop_h < 2 ||
        crop_x + crop_w > src_w || crop_y + crop_h > src_h) {
        return -1;
    }

    const int32_t pair_count = dst_w >> 1;
    int32_t* src_pair_x = (int32_t*)malloc((size_t)pair_count * sizeof(int32_t));
    if (!src_pair_x) return -2;
    const int32_t max_pair_x = src_w - 2;
    for (int32_t p = 0; p < pair_count; ++p) {
        int32_t sx = crop_x + (int32_t)(((int64_t)p * (int64_t)crop_w) / (int64_t)dst_w) * 2;
        if (sx < 0) sx = 0;
        else if (sx > max_pair_x) sx = max_pair_x;
        src_pair_x[p] = sx;
    }

    const int64_t total_out_bytes = (int64_t)rows * (int64_t)dst_w * 2LL;
    still_bayer_upscale_ctx ctx;
    ctx.src = src;
    ctx.src_w = src_w;
    ctx.src_h = src_h;
    ctx.is_16bit = is_16bit ? 1 : 0;
    ctx.crop_y = crop_y;
    ctx.crop_h = crop_h;
    ctx.dst = dst;
    ctx.dst_w = dst_w;
    ctx.frame_h = frame_h;
    ctx.first_row = first_row;
    ctx.rows = rows;
    ctx.dst_stride = dst_stride;
    ctx.shift = 16 - dst_bits;
    ctx.simd_level = get_simd_level();
    ctx.use_nt = (total_out_bytes >= 2LL * 1024LL * 1024LL) ? 1 : 0;
    ctx.src_pair_x = src_pair_x;

    int32_t tasks = (total_out_bytes >= 512LL * 1024LL && rows >= 8 && threads != 1)
        ? resolve_threads(threads, rows, 4)
        : 1;
    pool_parallel_run(tasks, still_bayer_upscale_worker, &ctx);

    free(src_pair_x);
    return 0;
}

static void expand_uyvy_row_scalar(
    const uint8_t* src_row,
    const int32_t* x_pair_idx,
    int32_t pair_count,
    uint8_t* row_out
) {
    for (int32_t p = 0; p < pair_count; ++p) {
        uint32_t word;
        memcpy(&word, src_row + (size_t)x_pair_idx[p] * 4u, 4u);
        memcpy(row_out + (size_t)p * 4u, &word, 4u);
    }
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void expand_uyvy_row_avx2(
    const uint8_t* src_row,
    const int32_t* x_pair_idx,
    int32_t pair_count,
    uint8_t* row_out
) {
    int32_t p = 0;
    for (; p + 8 <= pair_count; p += 8) {
        __m256i idx = _mm256_loadu_si256((const __m256i*)(x_pair_idx + p));
        __m256i v = _mm256_i32gather_epi32((const int*)src_row, idx, 4);
        _mm256_storeu_si256((__m256i*)(row_out + (size_t)p * 4u), v);
    }
    if (p < pair_count) {
        expand_uyvy_row_scalar(src_row, x_pair_idx + p, pair_count - p, row_out + (size_t)p * 4u);
    }
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void expand_uyvy_row_avx512(
    const uint8_t* src_row,
    const int32_t* x_pair_idx,
    int32_t pair_count,
    uint8_t* row_out
) {
    int32_t p = 0;
    for (; p + 16 <= pair_count; p += 16) {
        __m512i idx = _mm512_loadu_si512((const void*)(x_pair_idx + p));
        __m512i v = _mm512_i32gather_epi32(idx, (const void*)src_row, 4);
        _mm512_storeu_si512((void*)(row_out + (size_t)p * 4u), v);
    }
    if (p < pair_count) {
        expand_uyvy_row_scalar(src_row, x_pair_idx + p, pair_count - p, row_out + (size_t)p * 4u);
    }
}
#endif
#endif

typedef struct {
    const uint8_t* src;
    int32_t src_h;
    int32_t src_stride;
    int32_t crop_off_y;
    int32_t crop_h;
    uint8_t* dst;
    int32_t dst_w;
    int32_t dst_h;
    int32_t dst_stride;
    int32_t first_row;
    int32_t frame_h;
    int32_t simd_level;
    int32_t use_nt;
    const int32_t* x_pair_idx;
} still_uyvy_upscale_ctx;

static void still_uyvy_upscale_worker(int32_t tid, int32_t nthreads, void* arg) {
    const still_uyvy_upscale_ctx* c = (const still_uyvy_upscale_ctx*)arg;
    const int32_t y0 = (int32_t)(((int64_t)c->dst_h * (int64_t)tid) / (int64_t)nthreads);
    const int32_t y1 = (int32_t)(((int64_t)c->dst_h * (int64_t)(tid + 1)) / (int64_t)nthreads);
    if (y0 >= y1) return;

    const int32_t pair_count = c->dst_w >> 1;
    const size_t active_row_bytes = (size_t)c->dst_w * 2u;
    const size_t dst_stride = (size_t)c->dst_stride;
    uint8_t* row_buf = (uint8_t*)malloc(dst_stride);
    if (!row_buf) return;
    if (dst_stride > active_row_bytes) {
        memset(row_buf + active_row_bytes, 0, dst_stride - active_row_bytes);
    }

    int32_t last_sy = -1;
    const int32_t last_row_idx = c->dst_h - 1;
    for (int32_t dst_y = y0; dst_y < y1; ++dst_y) {
        int32_t sy = c->crop_off_y + (int32_t)(((int64_t)(c->first_row + dst_y) * (int64_t)c->crop_h) / (int64_t)c->frame_h);
        if (sy < 0) sy = 0;
        else if (sy >= c->src_h) sy = c->src_h - 1;

        if (sy != last_sy) {
            const uint8_t* s_row = c->src + (size_t)sy * (size_t)c->src_stride;
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
            if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                expand_uyvy_row_avx512(s_row, c->x_pair_idx, pair_count, row_buf);
            } else
#endif
            if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                expand_uyvy_row_avx2(s_row, c->x_pair_idx, pair_count, row_buf);
            } else
#endif
            {
                expand_uyvy_row_scalar(s_row, c->x_pair_idx, pair_count, row_buf);
            }
            last_sy = sy;
        }

        const size_t copy_bytes = (dst_y == last_row_idx) ? active_row_bytes : dst_stride;
        uint8_t* d_row = c->dst + (size_t)dst_y * dst_stride;
#if FUJI_X86_64
        if (c->use_nt) {
#if FUJI_HAS_AVX512_TARGET
            if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                copy_bytes_nt_avx512(d_row, row_buf, copy_bytes);
                continue;
            }
#endif
            if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                copy_bytes_nt_avx2(d_row, row_buf, copy_bytes);
                continue;
            }
        }
#endif
        memcpy(d_row, row_buf, copy_bytes);
    }

#if FUJI_X86_64
    if (c->use_nt && c->simd_level >= FUJI_ISP_SIMD_AVX2) {
        _mm_sfence();
    }
#endif
    free(row_buf);
}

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
) {
    if (!src || !dst || src_w < 2 || src_h < 1 || src_stride < src_w * 2 ||
        dst_w < 2 || (dst_w & 1) != 0 || dst_h < 1 || dst_stride < dst_w * 2 ||
        frame_h < dst_h || first_row < 0 || first_row > frame_h - dst_h) {
        return -1;
    }

    const int32_t pair_count = dst_w >> 1;
    const int32_t crop_pair_count = ((crop_w >> 1) > 0) ? (crop_w >> 1) : 1;
    const int32_t crop_pair_off = crop_off_x >> 1;
    const int32_t max_src_pair = ((src_w >> 1) - 1 > 0) ? ((src_w >> 1) - 1) : 0;

    int32_t* x_pair_idx = (int32_t*)malloc((size_t)pair_count * sizeof(int32_t));
    if (!x_pair_idx) return -2;
    for (int32_t p = 0; p < pair_count; ++p) {
        int32_t sp = crop_pair_off + (int32_t)(((int64_t)p * (int64_t)crop_pair_count) / (int64_t)pair_count);
        if (sp < 0) sp = 0;
        else if (sp > max_src_pair) sp = max_src_pair;
        x_pair_idx[p] = sp;
    }

    const int64_t total_out_bytes = (int64_t)dst_h * (int64_t)dst_stride;
    still_uyvy_upscale_ctx ctx;
    ctx.src = src;
    ctx.src_h = src_h;
    ctx.src_stride = src_stride;
    ctx.crop_off_y = crop_off_y;
    ctx.crop_h = crop_h;
    ctx.dst = dst;
    ctx.dst_w = dst_w;
    ctx.dst_h = dst_h;
    ctx.dst_stride = dst_stride;
    ctx.first_row = first_row;
    ctx.frame_h = frame_h;
    ctx.simd_level = get_simd_level();
    ctx.use_nt = (total_out_bytes >= 2LL * 1024LL * 1024LL) ? 1 : 0;
    ctx.x_pair_idx = x_pair_idx;

    int32_t tasks = (total_out_bytes >= 512LL * 1024LL && dst_h >= 8 && threads != 1)
        ? resolve_threads(threads, dst_h, 4)
        : 1;
    pool_parallel_run(tasks, still_uyvy_upscale_worker, &ctx);

    free(x_pair_idx);
    return 0;
}

/* ========================================================================= */
/* Wave 2 M1: Mali-V61 HEVC (H.265 Main/Main 10 CABAC + PCM + Skip) Encoder  */
/* ========================================================================= */

static inline int32_t hevc_ashr_i32(int32_t v, int32_t shift) {
    return (v >= 0) ? (v >> shift) : -(((-v) + (1 << shift) - 1) >> shift);
}

static inline int32_t hevc_rounded_div(int32_t value, int32_t divisor) {
    return (value < 0) ? -((-value + divisor / 2) / divisor) : (value + divisor / 2) / divisor;
}

static const int32_t HEVC_BASIS8[8] = { 89, 75, 50, 18, -18, -50, -75, -89 };

enum {
    HEVC_CTX_SPLIT_CU = 0,
    HEVC_CTX_PREV_INTRA = 1,
    HEVC_CTX_CHROMA_MODE = 2,
    HEVC_CTX_CBF_CHROMA = 3,
    HEVC_CTX_CBF_LUMA = 4,
    HEVC_CTX_LAST_X_Y = 5,
    HEVC_CTX_LAST_Y_Y = 6,
    HEVC_CTX_LAST_X_C = 7,
    HEVC_CTX_LAST_Y_C = 8,
    HEVC_CTX_GREATER1_Y = 9,
    HEVC_CTX_GREATER1_C = 10,
    HEVC_CTX_GREATER2_Y = 11,
    HEVC_CTX_GREATER2_C = 12,
    HEVC_CTX_SPLIT_TRANSFORM = 13,
    HEVC_CTX_CBF_CHROMA_CHILD = 14,
    HEVC_CTX_CBF_LUMA_CHILD = 15,
    HEVC_CTX_LAST_X_8 = 16,
    HEVC_CTX_LAST_Y_8 = 17,
    HEVC_CTX_SIG_DC = 18,
    HEVC_CTX_SIG_AC = 19,
    HEVC_CTX_GREATER1_0 = 20,
    HEVC_CTX_GREATER1_2 = 21,
    HEVC_CTX_GREATER1_3 = 22,
    HEVC_CTX_SKIP = 23,
    HEVC_CTX_PRED_MODE = 26
};

static const uint8_t HEVC_INTRA_INIT[23] = {
    139, 184, 63, 94, 141, 125, 125, 108, 108, 92, 179, 138, 152,
    138, 138, 111, 125, 125, 111, 125, 140, 137, 138
};

static const uint8_t HEVC_PREDICTIVE_INIT[27] = {
    107, 154, 152, 149, 111, 125, 125, 108, 108, 196, 194, 107, 107,
    138, 107, 153, 110, 110, 155, 183, 154, 196, 167, 197, 185, 201, 149
};

static const uint8_t HEVC_NEXT_LPS_STATE[64] = {
    0, 0, 1, 2, 2, 4, 4, 5, 6, 7, 8, 9, 9, 11, 11, 12,
    13, 13, 15, 15, 16, 16, 18, 18, 19, 19, 21, 21, 22, 22, 23, 24,
    24, 25, 26, 26, 27, 27, 28, 29, 29, 30, 30, 30, 31, 32, 32, 33,
    33, 33, 34, 34, 35, 35, 35, 36, 36, 36, 37, 37, 37, 38, 38, 63
};

static const uint8_t HEVC_LPS_RANGE[256] = {
    128, 176, 208, 240, 128, 167, 197, 227, 128, 158, 187, 216, 123, 150, 178, 205,
    116, 142, 169, 195, 111, 135, 160, 185, 105, 128, 152, 175, 100, 122, 144, 166,
    95, 116, 137, 158, 90, 110, 130, 150, 85, 104, 123, 142, 81, 99, 117, 135,
    77, 94, 111, 128, 73, 89, 105, 122, 69, 85, 100, 116, 66, 80, 95, 110,
    62, 76, 90, 104, 59, 72, 86, 99, 56, 69, 81, 94, 53, 65, 77, 89,
    51, 62, 73, 85, 48, 59, 69, 80, 46, 56, 66, 76, 43, 53, 63, 72,
    41, 50, 59, 69, 39, 48, 56, 65, 37, 45, 54, 62, 35, 43, 51, 59,
    33, 41, 48, 56, 32, 39, 46, 53, 30, 37, 43, 50, 29, 35, 41, 48,
    27, 33, 39, 45, 26, 31, 37, 43, 24, 30, 35, 41, 23, 28, 33, 39,
    22, 27, 32, 37, 21, 26, 30, 35, 20, 24, 29, 33, 19, 23, 27, 31,
    18, 22, 26, 30, 17, 21, 25, 28, 16, 20, 23, 27, 15, 19, 22, 25,
    14, 18, 21, 24, 14, 17, 20, 23, 13, 16, 19, 22, 12, 15, 18, 21,
    12, 14, 17, 20, 11, 14, 16, 19, 11, 13, 15, 18, 10, 12, 15, 17,
    10, 12, 14, 16, 9, 11, 13, 15, 9, 11, 12, 14, 8, 10, 12, 14,
    8, 9, 11, 13, 7, 9, 11, 12, 7, 9, 10, 12, 7, 8, 10, 11,
    6, 8, 9, 11, 6, 7, 9, 10, 6, 7, 8, 9, 2, 2, 2, 2
};

typedef struct {
    h264_bw* bw;
    uint8_t states[27];
    uint64_t low;
    int32_t range;
    int32_t free_bits;
    int32_t pending_byte;
    int32_t pending_count;
} hevc_cabac_t;

static inline void hevc_cabac_restart(hevc_cabac_t* c) {
    c->low = 0ULL;
    c->range = 510;
    c->free_bits = 23;
    c->pending_byte = 0xFF;
    c->pending_count = 0;
}

static void hevc_cabac_init(hevc_cabac_t* c, h264_bw* bw, int predictive) {
    c->bw = bw;
    const uint8_t* init_vals = predictive ? HEVC_PREDICTIVE_INIT : HEVC_INTRA_INIT;
    const int32_t n = predictive ? 27 : 23;
    for (int32_t i = 0; i < n; ++i) {
        int32_t init = (int32_t)init_vals[i];
        int32_t slope = (init / 16) * 5 - 45;
        int32_t intercept = (init % 16) * 8 - 16;
        int32_t p = hevc_ashr_i32(slope * 28, 4) + intercept;
        if (p < 1) p = 1;
        else if (p > 126) p = 126;
        c->states[i] = (uint8_t)((p >= 64) ? (2 * (p - 64) + 1) : (2 * (63 - p)));
    }
    hevc_cabac_restart(c);
}

static inline void hevc_cabac_emit_byte(hevc_cabac_t* c) {
    uint32_t next = (uint32_t)(c->low >> (24 - c->free_bits));
    c->free_bits += 8;
    int32_t keep = 32 - c->free_bits;
    c->low &= (keep == 0) ? 0ULL : ((1ULL << keep) - 1ULL);
    if (next == 255u) {
        c->pending_count++;
        return;
    }
    if (c->pending_count > 0) {
        uint32_t carry = next >> 8;
        bw_write_payload_byte(c->bw, ((uint32_t)c->pending_byte + carry) & 255u);
        uint32_t fill = (carry == 0u) ? 255u : 0u;
        for (int32_t k = 1; k < c->pending_count; ++k) {
            bw_write_payload_byte(c->bw, fill);
        }
    }
    c->pending_byte = (int32_t)(next & 255u);
    c->pending_count = 1;
}

static inline void hevc_cabac_bin(hevc_cabac_t* c, int32_t ctx, int32_t bit) {
    int32_t encoded = (int32_t)c->states[ctx];
    int32_t state = encoded >> 1;
    int32_t mps = encoded & 1;
    int32_t lps = (int32_t)HEVC_LPS_RANGE[4 * state + ((c->range >> 6) & 3)];
    c->range -= lps;
    if (bit == mps) {
        int32_t ns = (state < 62) ? (state + 1) : 62;
        c->states[ctx] = (uint8_t)(2 * ns + mps);
    } else {
        c->low += (uint64_t)c->range;
        c->range = lps;
        c->states[ctx] = (uint8_t)(2 * (int32_t)HEVC_NEXT_LPS_STATE[state] + ((state == 0) ? (1 - mps) : mps));
    }
    if (c->range < 256) {
        int32_t shift = __builtin_clz((uint32_t)c->range) - 23;
        c->range <<= shift;
        c->low <<= shift;
        c->free_bits -= shift;
    }
    if (c->free_bits < 12) hevc_cabac_emit_byte(c);
}

static inline void hevc_cabac_bypass(hevc_cabac_t* c, int32_t bit) {
    c->low = (c->low << 1) + (uint64_t)(bit * c->range);
    c->free_bits--;
    if (c->free_bits < 12) hevc_cabac_emit_byte(c);
}

static inline void hevc_cabac_remaining_level(hevc_cabac_t* c, int32_t value, int32_t rice) {
    int32_t rem = value;
    int32_t prefix = rem >> rice;
    if (prefix > 3) prefix = 3;
    for (int32_t k = 0; k < prefix; ++k) hevc_cabac_bypass(c, 1);
    rem -= prefix << rice;
    int32_t suffix_bits = rice;
    while (rem >= (1 << suffix_bits)) {
        hevc_cabac_bypass(c, 1);
        rem -= 1 << suffix_bits;
        suffix_bits++;
    }
    hevc_cabac_bypass(c, 0);
    for (int32_t i = suffix_bits - 1; i >= 0; --i) {
        hevc_cabac_bypass(c, (rem >> i) & 1);
    }
}

static inline void hevc_cabac_coeff(hevc_cabac_t* c, int32_t level, int chroma) {
    hevc_cabac_bin(c, chroma ? HEVC_CTX_LAST_X_C : HEVC_CTX_LAST_X_Y, 0);
    hevc_cabac_bin(c, chroma ? HEVC_CTX_LAST_Y_C : HEVC_CTX_LAST_Y_Y, 0);
    int32_t mag = (level < 0) ? -level : level;
    hevc_cabac_bin(c, chroma ? HEVC_CTX_GREATER1_C : HEVC_CTX_GREATER1_Y, (mag > 1) ? 1 : 0);
    if (mag > 1) hevc_cabac_bin(c, chroma ? HEVC_CTX_GREATER2_C : HEVC_CTX_GREATER2_Y, (mag > 2) ? 1 : 0);
    hevc_cabac_bypass(c, (level < 0) ? 1 : 0);
    if (mag >= 3) hevc_cabac_remaining_level(c, mag - 3, 0);
}

static inline void hevc_cabac_luma8x8(hevc_cabac_t* c, const int32_t levels[5]) {
    int32_t last = 4;
    while (last >= 0 && levels[last] == 0) last--;
    int32_t last_x = (last == 2 || last == 4) ? 1 : 0;
    int32_t last_y = (last == 1 || last == 4) ? 1 : 0;
    if (last_x) hevc_cabac_bin(c, HEVC_CTX_LAST_X_8, 1);
    hevc_cabac_bin(c, HEVC_CTX_LAST_X_8, 0);
    if (last_y) hevc_cabac_bin(c, HEVC_CTX_LAST_Y_8, 1);
    hevc_cabac_bin(c, HEVC_CTX_LAST_Y_8, 0);
    for (int32_t i = last - 1; i >= 0; --i) {
        hevc_cabac_bin(c, (i == 0) ? HEVC_CTX_SIG_DC : HEVC_CTX_SIG_AC, (levels[i] != 0) ? 1 : 0);
    }
    int32_t greater_ctx = 1;
    int32_t first_large = -1;
    for (int32_t i = last; i >= 0; --i) {
        int32_t mag = (levels[i] < 0) ? -levels[i] : levels[i];
        if (mag == 0) continue;
        int32_t ctx = (greater_ctx == 0) ? HEVC_CTX_GREATER1_0
            : (greater_ctx == 1) ? HEVC_CTX_GREATER1_Y
            : (greater_ctx == 2) ? HEVC_CTX_GREATER1_2
            : HEVC_CTX_GREATER1_3;
        hevc_cabac_bin(c, ctx, (mag > 1) ? 1 : 0);
        if (mag > 1) {
            if (first_large < 0) first_large = i;
            greater_ctx = 0;
        } else if (greater_ctx != 0) {
            greater_ctx = (greater_ctx < 3) ? (greater_ctx + 1) : 3;
        }
    }
    if (first_large >= 0) {
        int32_t fm = (levels[first_large] < 0) ? -levels[first_large] : levels[first_large];
        hevc_cabac_bin(c, HEVC_CTX_GREATER2_Y, (fm > 2) ? 1 : 0);
    }
    for (int32_t i = last; i >= 0; --i) {
        if (levels[i] != 0) hevc_cabac_bypass(c, (levels[i] < 0) ? 1 : 0);
    }
    int32_t rice = 0;
    for (int32_t i = last; i >= 0; --i) {
        int32_t base = (i == first_large) ? 3 : 2;
        int32_t mag = (levels[i] < 0) ? -levels[i] : levels[i];
        if (mag < base) continue;
        hevc_cabac_remaining_level(c, mag - base, rice);
        if (mag > (3 << rice) && rice < 4) rice++;
    }
}

static inline void hevc_cabac_terminate(hevc_cabac_t* c, int last) {
    c->range -= 2;
    if (last) {
        c->low = (c->low + (uint64_t)c->range) << 7;
        c->range = 256;
        c->free_bits -= 7;
    } else if (c->range < 256) {
        c->low <<= 1;
        c->range <<= 1;
        c->free_bits--;
    }
    if (c->free_bits < 12) hevc_cabac_emit_byte(c);
}

static inline void hevc_cabac_finish(hevc_cabac_t* c) {
    uint64_t unit = 1ULL << (32 - c->free_bits);
    uint64_t carry = (c->low >= unit) ? 1ULL : 0ULL;
    if (c->pending_count > 0) {
        bw_write_payload_byte(c->bw, ((uint32_t)c->pending_byte + (uint32_t)carry) & 255u);
        uint32_t fill = (carry == 0ULL) ? 255u : 0u;
        for (int32_t k = 1; k < c->pending_count; ++k) {
            bw_write_payload_byte(c->bw, fill);
        }
    }
    int32_t rem_bits = 24 - c->free_bits;
    if (rem_bits > 0) {
        bw_write_bits(c->bw, (c->low - carry * unit) >> 8, rem_bits);
    }
    bw_write_rbsp_trailing_bits(c->bw);
    bw_flush_whole_bytes(c->bw);
}

typedef struct {
    int32_t* bottom;
    int32_t right[16];
    int32_t ctu_size;
    int32_t scale;
    int luma;
} hevc_ref_edges_t;

static inline void hevc_edges_save(const hevc_ref_edges_t* e, int32_t col, int16_t* dst, int32_t start) {
    const int32_t sz = e->ctu_size;
    const int32_t* b = e->bottom + col * sz;
    for (int32_t i = 0; i < sz; ++i) {
        dst[start + i] = (int16_t)b[i];
        dst[start + sz + i] = (int16_t)e->right[i];
    }
}

static inline void hevc_edges_restore(hevc_ref_edges_t* e, int32_t col, const int16_t* src, int32_t start) {
    const int32_t sz = e->ctu_size;
    int32_t* b = e->bottom + col * sz;
    for (int32_t i = 0; i < sz; ++i) {
        b[i] = (int32_t)src[start + i];
        e->right[i] = (int32_t)src[start + sz + i];
    }
}

static inline void hevc_edges_load_pcm(hevc_ref_edges_t* e, int32_t col, const int16_t* samples, int32_t plane, int32_t shift) {
    const int32_t sz = e->ctu_size;
    int32_t* b = e->bottom + col * sz;
    for (int32_t i = 0; i < sz; ++i) {
        b[i] = ((int32_t)(uint16_t)samples[plane + (sz - 1) * sz + i]) >> shift;
        e->right[i] = ((int32_t)(uint16_t)samples[plane + i * sz + sz - 1]) >> shift;
    }
}

static inline int32_t hevc_edges_predict(const hevc_ref_edges_t* e, int32_t x, int32_t y, int32_t size) {
    const int32_t offset = y % e->ctu_size;
    const int32_t mid = 128 * e->scale;
    int32_t sum = size;
    if (y > 0 && x > 0) {
        const int32_t* b = e->bottom + x;
        const int32_t* r = e->right + offset;
        for (int32_t i = 0; i < size; ++i) sum += b[i] + r[i];
    } else if (y > 0) {
        const int32_t* b = e->bottom + x;
        const int32_t b0 = b[0];
        for (int32_t i = 0; i < size; ++i) sum += b[i] + b0;
    } else if (x > 0) {
        const int32_t* r = e->right + offset;
        const int32_t r0 = r[0];
        for (int32_t i = 0; i < size; ++i) sum += r0 + r[i];
    } else {
        sum += size * 2 * mid;
    }
    return sum / (size * 2);
}

static inline int32_t hevc_edges_encode_dc(hevc_ref_edges_t* e, int32_t x, int32_t y, int32_t size, int32_t target) {
    const int32_t dc = hevc_edges_predict(e, x, y, size);
    const int32_t step = 16 / size;
    const int32_t level = hevc_rounded_div(target * e->scale - dc, step * e->scale);
    const int32_t res = level * step * e->scale;
    const int32_t offset = y % e->ctu_size;
    const int32_t mid = 128 * e->scale;
    const int32_t top_at_right = (y > 0) ? e->bottom[x + size - 1] : ((x > 0) ? e->right[offset] : mid);
    const int32_t left_at_bottom = (x > 0) ? e->right[offset + size - 1] : ((y > 0) ? e->bottom[x] : mid);
    const int32_t max_v = 256 * e->scale - 1;
    for (int32_t i = 0; i < size; ++i) {
        int32_t bp = (e->luma && i == 0) ? ((left_at_bottom + 3 * dc + 2) / 4) : dc;
        int32_t rp = (e->luma && i == 0) ? ((top_at_right + 3 * dc + 2) / 4) : dc;
        int32_t bv = bp + res;
        int32_t rv = rp + res;
        e->bottom[x + i] = clamp_i32(bv, 0, max_v);
        e->right[offset + i] = clamp_i32(rv, 0, max_v);
    }
    return level;
}

static inline void hevc_edges_encode_8x8(
    hevc_ref_edges_t* e, int32_t x, int32_t y,
    const uint8_t* source, int32_t at, int32_t stride, int32_t levels[5]
) {
    const int32_t dc = hevc_edges_predict(e, x, y, 8);
    const int32_t a = (int32_t)source[at];
    const int32_t b = (int32_t)source[at + 1];
    const int32_t c = (int32_t)source[at + stride];
    const int32_t d = (int32_t)source[at + stride + 1];
    levels[0] = hevc_rounded_div((a + b + c + d) * e->scale - 4 * dc, 8 * e->scale);
    levels[1] = hevc_rounded_div((a + b - c - d) * 8, 58);
    levels[2] = hevc_rounded_div((a - b + c - d) * 8, 58);
    levels[3] = 0;
    levels[4] = hevc_rounded_div((a - b - c + d) * 512, 58 * 58);

    const int32_t offset = y % e->ctu_size;
    const int32_t mid = 128 * e->scale;
    const int32_t top_at_right = (y > 0) ? e->bottom[x + 7] : ((x > 0) ? e->right[offset] : mid);
    const int32_t left_at_bottom = (x > 0) ? e->right[offset + 7] : ((y > 0) ? e->bottom[x] : mid);
    const int32_t max_v = 256 * e->scale - 1;
    const int32_t shift = (e->scale == 4) ? 10 : 12;
    const int32_t half = 1 << (shift - 1);
    const int32_t l0 = levels[0], l1 = levels[1], l2 = levels[2], l4 = levels[4];
    const int32_t fy_bot = HEVC_BASIS8[7];
    const int32_t bot_col_dc = 128 * l0 + 2 * fy_bot * l1;
    const int32_t bot_col_ac = 128 * l2 + 2 * fy_bot * l4;
    const int32_t fx_right = HEVC_BASIS8[7];

    for (int32_t i = 0; i < 8; ++i) {
        int32_t bp = (e->luma && i == 0) ? ((left_at_bottom + 3 * dc + 2) / 4) : dc;
        int32_t rp = (e->luma && i == 0) ? ((top_at_right + 3 * dc + 2) / 4) : dc;
        int32_t bres = hevc_ashr_i32(64 * bot_col_dc + HEVC_BASIS8[i] * bot_col_ac + half, shift);
        int32_t fy = HEVC_BASIS8[i];
        int32_t rres = hevc_ashr_i32(64 * (128 * l0 + 2 * fy * l1) + fx_right * (128 * l2 + 2 * fy * l4) + half, shift);
        e->bottom[x + i] = clamp_i32(bp + bres, 0, max_v);
        e->right[offset + i] = clamp_i32(rp + rres, 0, max_v);
    }
}

static int mve_read_y0l2_block_u16(
    const uint64_t* page_ptrs, int32_t page_count, int32_t va_base_off,
    int32_t width, int32_t height, int32_t stride,
    int32_t mb_x, int32_t mb_y, int16_t* pcm10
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
            const uint8_t* rp = mve_get_64b_row(
                page_ptrs, page_count, va_base_off, row_base0 + (uint64_t)y * (uint64_t)stride, scratch
            );
            if (__builtin_expect(!rp, 0)) return 0;
            int16_t* lp0 = pcm10 + y * 32;
            int16_t* lp1 = lp0 + 16;
            int16_t* cbp = pcm10 + 256 + y * 8;
            int16_t* crp = pcm10 + 320 + y * 8;
            for (int32_t x = 0; x < 8; ++x) {
                uint32_t top_w = load_u32_le(rp + x * 8);
                uint32_t bot_w = load_u32_le(rp + x * 8 + 4);
                lp0[x * 2]     = (int16_t)(top_w & 1023u);
                lp0[x * 2 + 1] = (int16_t)((top_w >> 20) & 1023u);
                lp1[x * 2]     = (int16_t)(bot_w & 1023u);
                lp1[x * 2 + 1] = (int16_t)((bot_w >> 20) & 1023u);
                cbp[x]         = (int16_t)((top_w >> 10) & 1023u);
                crp[x]         = (int16_t)((bot_w >> 10) & 1023u);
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
            pcm10[dest + dx] = (int16_t)(pair & 1023u);
            if (dx + 1 < cols) pcm10[dest + dx + 1] = (int16_t)((pair >> 20) & 1023u);
        }
        if (cols < 16) {
            int16_t fill = pcm10[dest + cols - 1];
            for (int32_t dx = cols; dx < 16; ++dx) pcm10[dest + dx] = fill;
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
            pcm10[256 + i] = (int16_t)((top_w >> 10) & 1023u);
            pcm10[320 + i] = (int16_t)((bot_w >> 10) & 1023u);
        }
    }
    return 1;
}

static inline int hevc_matches_pcm(const int16_t* a, const int16_t* b, int bit_depth_10) {
    if (bit_depth_10) {
        return memcmp(a, b, 384u * sizeof(int16_t)) == 0;
    }
    for (int32_t i = 0; i < 384; ++i) {
        if ((((uint16_t)a[i]) >> 2) != (((uint16_t)b[i]) >> 2)) return 0;
    }
    return 1;
}

static inline int hevc_has_unrepresented_detail(
    const int16_t* pixels, int32_t target_y, int32_t target_cb, int32_t target_cr,
    const uint8_t* fine_luma, int32_t origin, int32_t fine_stride
) {
    if (fine_luma != NULL) {
        for (int32_t by = 0; by < 4; ++by) {
            const uint8_t* frow = fine_luma + origin + by * fine_stride;
            for (int32_t bx = 0; bx < 4; ++bx) {
                int32_t s4 = (int32_t)frow[bx] * 4;
                for (int32_t r = 0; r < 4; ++r) {
                    const int16_t* p = pixels + (by * 4 + r) * 16 + bx * 4;
                    for (int32_t c = 0; c < 4; ++c) {
                        int32_t d = (int32_t)p[c] - s4;
                        if (d >= 16 || d <= -16) return 1;
                    }
                }
            }
        }
    } else {
        int32_t s4 = target_y * 4;
        for (int32_t i = 0; i < 256; ++i) {
            int32_t d = (int32_t)pixels[i] - s4;
            if (d >= 16 || d <= -16) return 1;
        }
    }
    const int32_t b4 = target_cb * 4;
    const int32_t r4 = target_cr * 4;
    for (int32_t i = 0; i < 64; ++i) {
        int32_t db = (int32_t)pixels[256 + i] - b4;
        int32_t dr = (int32_t)pixels[320 + i] - r4;
        if (db >= 16 || db <= -16 || dr >= 16 || dr <= -16) return 1;
    }
    return 0;
}

static inline void bw_write_epb_chunk_scalar(h264_bw* bw, const uint8_t* src, int32_t len) {
    uint8_t* dst = bw->buf;
    int32_t wp = bw->pos;
    int32_t z = bw->zeros;
    for (int32_t i = 0; i < len; ++i) {
        uint32_t v = src[i];
        if (__builtin_expect(z == 2 && v <= 3u, 0)) { dst[wp++] = 3u; z = 0; }
        dst[wp++] = (uint8_t)v;
        z = (v == 0u) ? (z + 1) : 0;
    }
    bw->pos = wp;
    bw->zeros = z;
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static inline void bw_write_epb_chunk_avx2(h264_bw* bw, const uint8_t* src, int32_t len) {
    uint8_t* dst = bw->buf;
    int32_t wp = bw->pos;
    int32_t z = bw->zeros;
    const __m256i vzero = _mm256_setzero_si256();
    int32_t i = 0;
    while (i + 32 <= len) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(src + i));
        uint32_t zmask = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vzero));
        if (__builtin_expect(zmask == 0u && z < 2, 1)) {
            _mm256_storeu_si256((__m256i*)(dst + wp), v);
            wp += 32;
            z = 0;
            i += 32;
            continue;
        }
        for (int32_t k = 0; k < 32; ++k) {
            uint32_t b = src[i + k];
            if (__builtin_expect(z == 2 && b <= 3u, 0)) { dst[wp++] = 3u; z = 0; }
            dst[wp++] = (uint8_t)b;
            z = (b == 0u) ? (z + 1) : 0;
        }
        i += 32;
    }
    for (; i < len; ++i) {
        uint32_t b = src[i];
        if (__builtin_expect(z == 2 && b <= 3u, 0)) { dst[wp++] = 3u; z = 0; }
        dst[wp++] = (uint8_t)b;
        z = (b == 0u) ? (z + 1) : 0;
    }
    bw->pos = wp;
    bw->zeros = z;
}

FUJI_AVX2_TARGET
static inline int hevc_has_unrepresented_detail_avx2(
    const int16_t* pixels, int32_t target_y, int32_t target_cb, int32_t target_cr,
    const uint8_t* fine_luma, int32_t origin, int32_t fine_stride
) {
    const __m256i vthr = _mm256_set1_epi16(15);
    if (fine_luma != NULL) {
        for (int32_t by = 0; by < 4; ++by) {
            const uint8_t* frow = fine_luma + origin + by * fine_stride;
            int16_t s0 = (int16_t)(frow[0] * 4);
            int16_t s1 = (int16_t)(frow[1] * 4);
            int16_t s2 = (int16_t)(frow[2] * 4);
            int16_t s3 = (int16_t)(frow[3] * 4);
            __m256i vs = _mm256_setr_epi16(
                s0, s0, s0, s0, s1, s1, s1, s1,
                s2, s2, s2, s2, s3, s3, s3, s3
            );
            const int16_t* base = pixels + by * 64;
            for (int32_t r = 0; r < 4; ++r) {
                __m256i vp = _mm256_loadu_si256((const __m256i*)(base + r * 16));
                __m256i ad = _mm256_abs_epi16(_mm256_sub_epi16(vp, vs));
                if (_mm256_movemask_epi8(_mm256_cmpgt_epi16(ad, vthr)) != 0) return 1;
            }
        }
    } else {
        __m256i vs = _mm256_set1_epi16((int16_t)(target_y * 4));
        for (int32_t i = 0; i < 256; i += 16) {
            __m256i vp = _mm256_loadu_si256((const __m256i*)(pixels + i));
            __m256i ad = _mm256_abs_epi16(_mm256_sub_epi16(vp, vs));
            if (_mm256_movemask_epi8(_mm256_cmpgt_epi16(ad, vthr)) != 0) return 1;
        }
    }
    const __m256i vb = _mm256_set1_epi16((int16_t)(target_cb * 4));
    const __m256i vr = _mm256_set1_epi16((int16_t)(target_cr * 4));
    for (int32_t i = 0; i < 64; i += 16) {
        __m256i pb = _mm256_loadu_si256((const __m256i*)(pixels + 256 + i));
        __m256i pr = _mm256_loadu_si256((const __m256i*)(pixels + 320 + i));
        __m256i ab = _mm256_abs_epi16(_mm256_sub_epi16(pb, vb));
        __m256i ar = _mm256_abs_epi16(_mm256_sub_epi16(pr, vr));
        __m256i any = _mm256_or_si256(_mm256_cmpgt_epi16(ab, vthr), _mm256_cmpgt_epi16(ar, vthr));
        if (_mm256_movemask_epi8(any) != 0) return 1;
    }
    return 0;
}
#endif

static inline void bw_write_hevc_pcm10(h264_bw* bw, const int16_t* pixels, int use_avx2) {
    uint8_t packed[480];
    uint8_t* p = packed;
    for (int32_t i = 0; i < 384; i += 4) {
        uint32_t a  = (uint32_t)(uint16_t)pixels[i];
        uint32_t c1 = (uint32_t)(uint16_t)pixels[i + 1];
        uint32_t c2 = (uint32_t)(uint16_t)pixels[i + 2];
        uint32_t d  = (uint32_t)(uint16_t)pixels[i + 3];
        p[0] = (uint8_t)(a >> 2);
        p[1] = (uint8_t)(((a & 3u) << 6) | (c1 >> 4));
        p[2] = (uint8_t)(((c1 & 15u) << 4) | (c2 >> 6));
        p[3] = (uint8_t)(((c2 & 63u) << 2) | (d >> 8));
        p[4] = (uint8_t)(d & 255u);
        p += 5;
    }
    if (__builtin_expect(bw->pos + 480 + 244 > bw->cap, 0)) {
        for (int32_t i = 0; i < 480; ++i) {
            bw_write_payload_byte(bw, packed[i]);
            if (bw->overflow) return;
        }
        return;
    }
#if FUJI_X86_64
    if (use_avx2) {
        bw_write_epb_chunk_avx2(bw, packed, 480);
        return;
    }
#else
    (void)use_avx2;
#endif
    bw_write_epb_chunk_scalar(bw, packed, 480);
}

static inline void bw_write_hevc_pcm8(h264_bw* bw, const int16_t* pixels, int use_avx2) {
    uint8_t packed[384];
    for (int32_t i = 0; i < 384; ++i) {
        packed[i] = (uint8_t)(((uint32_t)(uint16_t)pixels[i]) >> 2);
    }
    if (__builtin_expect(bw->pos + 384 + 196 > bw->cap, 0)) {
        for (int32_t i = 0; i < 384; ++i) {
            bw_write_payload_byte(bw, packed[i]);
            if (bw->overflow) return;
        }
        return;
    }
#if FUJI_X86_64
    if (use_avx2) {
        bw_write_epb_chunk_avx2(bw, packed, 384);
        return;
    }
#else
    (void)use_avx2;
#endif
    bw_write_epb_chunk_scalar(bw, packed, 384);
}

typedef struct {
    int32_t w, h, cols, rows, fine_stride, bit_depth_10;
    int32_t y0l2_page_count, y0l2_va_base_off, y0l2_stride;
    const uint8_t *mb_y, *mb_cb, *mb_cr, *fine_luma;
    const uint8_t *prev_y, *prev_cb, *prev_cr, *prev_fine;
    const int32_t* prev_pcm_offsets;
    const int16_t* prev_pcm_slab;
    const uint64_t* y0l2_page_ptrs;
    uint8_t* pre_match;
} hevc_prematch_ctx;

static void hevc_prematch_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const hevc_prematch_ctx* c = (const hevc_prematch_ctx*)vctx;
    const int32_t r0 = (int32_t)(((int64_t)task_idx * c->rows) / num_tasks);
    const int32_t r1 = (int32_t)(((int64_t)(task_idx + 1) * c->rows) / num_tasks);
    int16_t pcm_tmp[384];
    for (int32_t row = r0; row < r1; ++row) {
        for (int32_t col = 0; col < c->cols; ++col) {
            const int32_t idx = row * c->cols + col;
            const int32_t poff = c->prev_pcm_offsets[idx];
            if (poff < 0) {
                c->pre_match[idx] = 0u;
                continue;
            }
            int ok = mve_read_y0l2_block_u16(
                c->y0l2_page_ptrs, c->y0l2_page_count, c->y0l2_va_base_off,
                c->w, c->h, c->y0l2_stride, col, row, pcm_tmp
            );
            if (!ok) {
                c->pre_match[idx] = 3u;
            } else {
                c->pre_match[idx] = hevc_matches_pcm(pcm_tmp, c->prev_pcm_slab + poff, c->bit_depth_10) ? 1u : 2u;
            }
        }
    }
}

static inline int hevc_matches_block(
    const uint8_t* mb_y, const uint8_t* mb_cb, const uint8_t* mb_cr, const uint8_t* fine,
    const uint8_t* prev_y, const uint8_t* prev_cb, const uint8_t* prev_cr, const uint8_t* prev_fine,
    int32_t index, int32_t origin, int32_t fine_stride
) {
    int32_t cy = mb_y ? (int32_t)mb_y[index] : -1;
    int32_t py = prev_y ? (int32_t)prev_y[index] : -1;
    if (cy != py) return 0;
    int32_t ccb = mb_cb ? (int32_t)mb_cb[index] : -1;
    int32_t pcb = prev_cb ? (int32_t)prev_cb[index] : -1;
    if (ccb != pcb) return 0;
    int32_t ccr = mb_cr ? (int32_t)mb_cr[index] : -1;
    int32_t pcr = prev_cr ? (int32_t)prev_cr[index] : -1;
    if (ccr != pcr) return 0;
    if (!fine || !prev_fine) return fine == prev_fine;
    for (int32_t line = 0; line < 4; ++line) {
        int32_t s = origin + line * fine_stride;
        if (memcmp(fine + s, prev_fine + s, 4u) != 0) return 0;
    }
    return 1;
}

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
) {
    if (!cfg || !out_nal) return -1;
    h264_enc_tables_ensure();

    const int32_t w = clamp_i32(cfg[0], 16, 4096);
    const int32_t h = clamp_i32(cfg[1], 16, 2160);
    const int32_t poc = cfg[2];
    const int32_t bit_depth_10 = cfg[3] ? 1 : 0;
    const int32_t predictive = cfg[4] ? 1 : 0;
    const int32_t target_bytes = cfg[5];
    const int32_t constant_rate = cfg[6] ? 1 : 0;
    const int32_t pcm_enabled = cfg[7] ? 1 : 0;
    const int32_t y0l2_page_count = cfg[8];
    const int32_t y0l2_va_base_off = cfg[9];
    const int32_t y0l2_stride = cfg[10];
    const int32_t cur_pcm_slab_cap = cfg[11];
    const int32_t out_nal_cap = cfg[12];

    if (predictive && !prev_borders) return -1;
    if (out_nal_cap < 32) return -2;

    const int32_t cols = (w + 15) / 16;
    const int32_t rows = (h + 15) / 16;
    const int32_t total_cus = cols * rows;
    const int32_t fine_stride = cols * 4;
    const int32_t has_y0l2 = (pcm_enabled && y0l2_page_ptrs != NULL && y0l2_page_count > 0 && y0l2_stride > 0) ? 1 : 0;

    if (out_cur_pcm_used) *out_cur_pcm_used = 0;

    /* 1. Build Annex-B HEVC slice NAL header + slice segment header (bit-exact to buildH265Picture) */
    h264_bw bw;
    bw.buf = out_nal;
    bw.cap = out_nal_cap;
    bw.pos = 6;
    bw.overflow = 0;
    bw.bitbuf = 0ULL;
    bw.bits_in_buf = 0;
    bw.zeros = 0;
    out_nal[0] = 0u; out_nal[1] = 0u; out_nal[2] = 0u; out_nal[3] = 1u;
    out_nal[4] = predictive ? 0x02u : 0x26u;
    out_nal[5] = 0x01u;

    bw_write_bit(&bw, 1u); /* first_slice_segment_in_pic_flag */
    if (!predictive) bw_write_bit(&bw, 0u); /* no_output_of_prior_pics_flag */
    bw_write_ue(&bw, 0u); /* slice_pic_parameter_set_id */
    bw_write_ue(&bw, predictive ? 1u : 2u); /* slice_type */
    if (predictive) {
        bw_write_bits(&bw, (uint64_t)(poc & 255), 8);
        bw_write_bit(&bw, 0u);
        bw_write_ue(&bw, 1u);
        bw_write_ue(&bw, 0u);
        bw_write_ue(&bw, 0u);
        bw_write_bit(&bw, 1u);
        bw_write_bit(&bw, 0u);
        bw_write_ue(&bw, 4u);
    }
    bw_write_se(&bw, 2); /* slice_qp_delta = 2 (QP 28) */
    bw_write_rbsp_trailing_bits(&bw);
    bw_flush_whole_bytes(&bw);
    if (bw.overflow) return -2;

    hevc_cabac_t cabac;
    hevc_cabac_init(&cabac, &bw, predictive);

    /* 2. Fast whole-frame unchanged skip when !pcm_enabled and all coarse/fine inputs equal previous */
    int whole_unchanged = 0;
    if (!pcm_enabled && predictive) {
        int eq_y = (mb_y == NULL && prev_y == NULL) || (mb_y && prev_y && memcmp(mb_y, prev_y, (size_t)total_cus) == 0);
        int eq_cb = (mb_cb == NULL && prev_cb == NULL) || (mb_cb && prev_cb && memcmp(mb_cb, prev_cb, (size_t)total_cus) == 0);
        int eq_cr = (mb_cr == NULL && prev_cr == NULL) || (mb_cr && prev_cr && memcmp(mb_cr, prev_cr, (size_t)total_cus) == 0);
        int eq_f = (fine_luma == NULL && prev_fine == NULL) || (fine_luma && prev_fine && memcmp(fine_luma, prev_fine, (size_t)total_cus * 16u) == 0);
        whole_unchanged = eq_y && eq_cb && eq_cr && eq_f;
    }
    if (whole_unchanged) {
        if (cur_borders && cur_borders != prev_borders) {
            memcpy(cur_borders, prev_borders, (size_t)total_cus * 64u * sizeof(int16_t));
        }
        for (int32_t r = 0; r < rows; ++r) {
            for (int32_t c = 0; c < cols; ++c) {
                int32_t ctx = (r > 0 ? 1 : 0) + (c > 0 ? 1 : 0);
                hevc_cabac_bin(&cabac, HEVC_CTX_SPLIT_CU, 0);
                hevc_cabac_bin(&cabac, HEVC_CTX_SKIP + ctx, 1);
                hevc_cabac_terminate(&cabac, (r == rows - 1 && c == cols - 1));
                if (bw.overflow) return -2;
            }
        }
        hevc_cabac_finish(&cabac);
        return bw.overflow ? -2 : bw.pos;
    }

    int32_t cur_pcm_used = 0;
    if (cur_pcm_offsets != NULL) {
        for (int32_t i = 0; i < total_cus; ++i) cur_pcm_offsets[i] = -1;
    }

    uint8_t skipped[256];
    memset(skipped, 0, (size_t)cols);
    int32_t luma_bottom[4096];
    int32_t blue_bottom[2048];
    int32_t red_bottom[2048];
    memset(luma_bottom, 0, (size_t)cols * 16u * sizeof(int32_t));
    memset(blue_bottom, 0, (size_t)cols * 8u * sizeof(int32_t));
    memset(red_bottom, 0, (size_t)cols * 8u * sizeof(int32_t));

    const int32_t scale = bit_depth_10 ? 4 : 1;
    hevc_ref_edges_t luma_e = { luma_bottom, {0}, 16, scale, 1 };
    hevc_ref_edges_t blue_e = { blue_bottom, {0}, 8, scale, 0 };
    hevc_ref_edges_t red_e  = { red_bottom,  {0}, 8, scale, 0 };

    int32_t coeffs[4][5];
    int32_t blue_lv[4];
    int32_t red_lv[4];
    int16_t pcm_samples[384];
    const int32_t block_bytes = bit_depth_10 ? 480 : 384;
    const int32_t pcm_shift = bit_depth_10 ? 0 : 2;
#if FUJI_X86_64
    const int use_avx2 = (get_simd_level() >= FUJI_ISP_SIMD_AVX2) ? 1 : 0;
#else
    const int use_avx2 = 0;
#endif

    uint8_t stack_pre_match[36864];
    uint8_t* heap_pre_match = NULL;
    const uint8_t* pre_match = NULL;
    if (predictive && has_y0l2 && prev_pcm_offsets != NULL && prev_pcm_slab != NULL && total_cus >= 1024) {
        uint8_t* pm = (total_cus <= (int32_t)sizeof(stack_pre_match))
            ? stack_pre_match
            : (heap_pre_match = (uint8_t*)malloc((size_t)total_cus));
        if (pm != NULL) {
            hevc_prematch_ctx pm_ctx = {
                w, h, cols, rows, fine_stride, bit_depth_10,
                y0l2_page_count, y0l2_va_base_off, y0l2_stride,
                mb_y, mb_cb, mb_cr, fine_luma,
                prev_y, prev_cb, prev_cr, prev_fine,
                prev_pcm_offsets, prev_pcm_slab, y0l2_page_ptrs, pm
            };
            int32_t ntasks = resolve_threads(0, rows, 8);
            pool_parallel_run(ntasks, hevc_prematch_worker, &pm_ctx);
            pre_match = pm;
        }
    }

    for (int32_t row = 0; row < rows; ++row) {
        for (int32_t col = 0; col < cols; ++col) {
            const int32_t index = row * cols + col;
            const int32_t origin = row * 4 * fine_stride + col * 4;
            const int32_t prior_pcm_off = (predictive && prev_pcm_offsets != NULL && prev_pcm_slab != NULL)
                ? prev_pcm_offsets[index] : -1;
            const int16_t* prior_pcm = (prior_pcm_off >= 0) ? (prev_pcm_slab + prior_pcm_off) : NULL;
            const int same_samples = predictive && hevc_matches_block(
                mb_y, mb_cb, mb_cr, fine_luma, prev_y, prev_cb, prev_cr, prev_fine, index, origin, fine_stride
            );

            const int64_t budget_here = ((int64_t)target_bytes * (int64_t)(index + 1)) / (int64_t)total_cus;
            const int can_spend = pcm_enabled && ((int64_t)bw.pos + (int64_t)block_bytes + 5LL <= budget_here);

            int have_raw = 0;
            int same_original = 0;
            const uint8_t pm_state = (pre_match != NULL && prior_pcm != NULL) ? pre_match[index] : 0u;
            if (pm_state == 1u) {
                same_original = 1;
            } else if (pm_state == 3u) {
                have_raw = 0;
                same_original = 0;
            } else if (has_y0l2 && (can_spend || (prior_pcm != NULL && pm_state == 0u))) {
                have_raw = mve_read_y0l2_block_u16(
                    y0l2_page_ptrs, y0l2_page_count, y0l2_va_base_off, w, h, y0l2_stride, col, row, pcm_samples
                );
                same_original = (prior_pcm != NULL && have_raw && hevc_matches_pcm(pcm_samples, prior_pcm, bit_depth_10));
            }
            const int32_t target_y = mb_y ? (int32_t)mb_y[index] : 128;
            const int32_t target_cb = mb_cb ? (int32_t)mb_cb[index] : 128;
            const int32_t target_cr = mb_cr ? (int32_t)mb_cr[index] : 128;

            int use_pcm = 0;
            if (can_spend && have_raw && !same_original) {
                if (constant_rate || prior_pcm != NULL || (predictive && !same_samples)) {
                    use_pcm = 1;
                } else {
#if FUJI_X86_64
                    use_pcm = use_avx2
                        ? hevc_has_unrepresented_detail_avx2(pcm_samples, target_y, target_cb, target_cr, fine_luma, origin, fine_stride)
                        : hevc_has_unrepresented_detail(pcm_samples, target_y, target_cb, target_cr, fine_luma, origin, fine_stride);
#else
                    use_pcm = hevc_has_unrepresented_detail(pcm_samples, target_y, target_cb, target_cr, fine_luma, origin, fine_stride);
#endif
                }
            }

            hevc_cabac_bin(&cabac, HEVC_CTX_SPLIT_CU, 0);
            if (predictive) {
                const int skip = !use_pcm && (prior_pcm != NULL ? same_original : same_samples);
                const int32_t ctx = ((col > 0 && skipped[col - 1]) ? 1 : 0) + (skipped[col] ? 1 : 0);
                hevc_cabac_bin(&cabac, HEVC_CTX_SKIP + ctx, skip ? 1 : 0);
                skipped[col] = (uint8_t)skip;
                if (skip) {
                    const int32_t start = index * 64;
                    hevc_edges_restore(&luma_e, col, prev_borders, start);
                    hevc_edges_restore(&blue_e, col, prev_borders, start + 32);
                    hevc_edges_restore(&red_e,  col, prev_borders, start + 48);
                    if (cur_borders) {
                        memcpy(cur_borders + start, prev_borders + start, 64u * sizeof(int16_t));
                    }
                    if (prior_pcm != NULL && cur_pcm_offsets != NULL && cur_pcm_slab != NULL) {
                        if (cur_pcm_used + 384 > cur_pcm_slab_cap) { free(heap_pre_match); return -3; }
                        memcpy(cur_pcm_slab + cur_pcm_used, prior_pcm, 384u * sizeof(int16_t));
                        cur_pcm_offsets[index] = cur_pcm_used;
                        cur_pcm_used += 384;
                    }
                    hevc_cabac_terminate(&cabac, index == total_cus - 1);
                    if (bw.overflow) { free(heap_pre_match); return -2; }
                    continue;
                }
                hevc_cabac_bin(&cabac, HEVC_CTX_PRED_MODE, 1);
            }

            if (pcm_enabled) {
                hevc_cabac_terminate(&cabac, use_pcm);
                if (use_pcm) {
                    if (cur_pcm_offsets != NULL && cur_pcm_slab != NULL) {
                        if (cur_pcm_used + 384 > cur_pcm_slab_cap) { free(heap_pre_match); return -3; }
                        memcpy(cur_pcm_slab + cur_pcm_used, pcm_samples, 384u * sizeof(int16_t));
                        cur_pcm_offsets[index] = cur_pcm_used;
                        cur_pcm_used += 384;
                    }
                    hevc_cabac_finish(&cabac);
                    if (bit_depth_10) {
                        bw_write_hevc_pcm10(&bw, pcm_samples, use_avx2);
                    } else {
                        bw_write_hevc_pcm8(&bw, pcm_samples, use_avx2);
                    }
                    if (bw.overflow) { free(heap_pre_match); return -2; }
                    hevc_cabac_restart(&cabac);
                    hevc_edges_load_pcm(&luma_e, col, pcm_samples, 0, pcm_shift);
                    hevc_edges_load_pcm(&blue_e, col, pcm_samples, 256, pcm_shift);
                    hevc_edges_load_pcm(&red_e,  col, pcm_samples, 320, pcm_shift);
                    if (cur_borders) {
                        const int32_t start = index * 64;
                        hevc_edges_save(&luma_e, col, cur_borders, start);
                        hevc_edges_save(&blue_e, col, cur_borders, start + 32);
                        hevc_edges_save(&red_e,  col, cur_borders, start + 48);
                    }
                    hevc_cabac_terminate(&cabac, index == total_cus - 1);
                    if (bw.overflow) { free(heap_pre_match); return -2; }
                    continue;
                }
            }

            int split = 0;
            if (fine_luma != NULL) {
                split = avc_has_coarse_detail_4x4(fine_luma + origin, fine_stride, target_y);
            }
            hevc_cabac_bin(&cabac, HEVC_CTX_PREV_INTRA, 1);
            hevc_cabac_bypass(&cabac, 1);
            hevc_cabac_bypass(&cabac, 0);
            hevc_cabac_bin(&cabac, HEVC_CTX_CHROMA_MODE, 0);
            hevc_cabac_bin(&cabac, HEVC_CTX_SPLIT_TRANSFORM, split ? 1 : 0);

            if (split && fine_luma != NULL) {
                for (int32_t i = 0; i < 4; ++i) {
                    int32_t dx = (i & 1) * 8;
                    int32_t dy = (i >> 1) * 8;
                    int32_t at = origin + (dy / 4) * fine_stride + (dx / 4);
                    hevc_edges_encode_8x8(&luma_e, col * 16 + dx, row * 16 + dy, fine_luma, at, fine_stride, coeffs[i]);
                    blue_lv[i] = hevc_edges_encode_dc(&blue_e, col * 8 + dx / 2, row * 8 + dy / 2, 4, target_cb);
                    red_lv[i]  = hevc_edges_encode_dc(&red_e,  col * 8 + dx / 2, row * 8 + dy / 2, 4, target_cr);
                }
                int has_blue = (blue_lv[0] | blue_lv[1] | blue_lv[2] | blue_lv[3]) != 0;
                int has_red  = (red_lv[0]  | red_lv[1]  | red_lv[2]  | red_lv[3])  != 0;
                hevc_cabac_bin(&cabac, HEVC_CTX_CBF_CHROMA, has_blue ? 1 : 0);
                hevc_cabac_bin(&cabac, HEVC_CTX_CBF_CHROMA, has_red  ? 1 : 0);
                for (int32_t i = 0; i < 4; ++i) {
                    if (has_blue) hevc_cabac_bin(&cabac, HEVC_CTX_CBF_CHROMA_CHILD, (blue_lv[i] != 0) ? 1 : 0);
                    if (has_red)  hevc_cabac_bin(&cabac, HEVC_CTX_CBF_CHROMA_CHILD, (red_lv[i]  != 0) ? 1 : 0);
                    int has_y = (coeffs[i][0] | coeffs[i][1] | coeffs[i][2] | coeffs[i][4]) != 0;
                    hevc_cabac_bin(&cabac, HEVC_CTX_CBF_LUMA_CHILD, has_y ? 1 : 0);
                    if (has_y) hevc_cabac_luma8x8(&cabac, coeffs[i]);
                    if (blue_lv[i] != 0) hevc_cabac_coeff(&cabac, blue_lv[i], 1);
                    if (red_lv[i]  != 0) hevc_cabac_coeff(&cabac, red_lv[i],  1);
                }
            } else {
                int32_t lv = hevc_edges_encode_dc(&luma_e, col * 16, row * 16, 16, target_y);
                int32_t cbl = hevc_edges_encode_dc(&blue_e, col * 8, row * 8, 8, target_cb);
                int32_t crl = hevc_edges_encode_dc(&red_e,  col * 8, row * 8, 8, target_cr);
                hevc_cabac_bin(&cabac, HEVC_CTX_CBF_CHROMA, (cbl != 0) ? 1 : 0);
                hevc_cabac_bin(&cabac, HEVC_CTX_CBF_CHROMA, (crl != 0) ? 1 : 0);
                hevc_cabac_bin(&cabac, HEVC_CTX_CBF_LUMA, (lv != 0) ? 1 : 0);
                if (lv != 0)  hevc_cabac_coeff(&cabac, lv,  0);
                if (cbl != 0) hevc_cabac_coeff(&cabac, cbl, 1);
                if (crl != 0) hevc_cabac_coeff(&cabac, crl, 1);
            }

            if (cur_borders) {
                const int32_t start = index * 64;
                hevc_edges_save(&luma_e, col, cur_borders, start);
                hevc_edges_save(&blue_e, col, cur_borders, start + 32);
                hevc_edges_save(&red_e,  col, cur_borders, start + 48);
            }
            hevc_cabac_terminate(&cabac, index == total_cus - 1);
            if (bw.overflow) { free(heap_pre_match); return -2; }
        }
    }

    hevc_cabac_finish(&cabac);
    free(heap_pre_match);
    if (bw.overflow) return -2;
    if (out_cur_pcm_used) *out_cur_pcm_used = cur_pcm_used;
    return bw.pos;
}

/* ========================================================================= */
/* 10. Wave 3: RETCH Bilinear Resampler (Tiled Y0L2 / Linear YYUV422 -> YYUV) */
/* ========================================================================= */

static inline int32_t ashr8_i32(int32_t v) {
    return (v >= 0) ? (v >> 8) : -(((-v) + 255) >> 8);
}

static inline void retch_fetch_sample(
    const uint8_t* top_row, const uint8_t* bot_row,
    int32_t tiled, int32_t top_odd, int32_t bot_odd,
    int32_t off_l, int32_t off_r, int32_t sh_l, int32_t sh_r,
    int32_t* y_tl, int32_t* y_tr, int32_t* y_bl, int32_t* y_br,
    int32_t* cb_tl, int32_t* cb_tr, int32_t* cb_bl, int32_t* cb_br,
    int32_t* cr_tl, int32_t* cr_tr, int32_t* cr_bl, int32_t* cr_br
) {
    if (tiled) {
        uint32_t tlw0 = load_u32_le(top_row + off_l), tlw1 = load_u32_le(top_row + off_l + 4);
        uint32_t trw0 = load_u32_le(top_row + off_r), trw1 = load_u32_le(top_row + off_r + 4);
        uint32_t blw0 = load_u32_le(bot_row + off_l), blw1 = load_u32_le(bot_row + off_l + 4);
        uint32_t brw0 = load_u32_le(bot_row + off_r), brw1 = load_u32_le(bot_row + off_r + 4);
        *y_tl  = (int32_t)(((top_odd ? tlw1 : tlw0) >> sh_l) & 255u);
        *y_tr  = (int32_t)(((top_odd ? trw1 : trw0) >> sh_r) & 255u);
        *y_bl  = (int32_t)(((bot_odd ? blw1 : blw0) >> sh_l) & 255u);
        *y_br  = (int32_t)(((bot_odd ? brw1 : brw0) >> sh_r) & 255u);
        *cb_tl = (int32_t)((tlw0 >> 12) & 255u); *cb_tr = (int32_t)((trw0 >> 12) & 255u);
        *cb_bl = (int32_t)((blw0 >> 12) & 255u); *cb_br = (int32_t)((brw0 >> 12) & 255u);
        *cr_tl = (int32_t)((tlw1 >> 12) & 255u); *cr_tr = (int32_t)((trw1 >> 12) & 255u);
        *cr_bl = (int32_t)((blw1 >> 12) & 255u); *cr_br = (int32_t)((brw1 >> 12) & 255u);
    } else {
        *y_tl  = top_row[off_l + sh_l]; *y_tr  = top_row[off_r + sh_r];
        *y_bl  = bot_row[off_l + sh_l]; *y_br  = bot_row[off_r + sh_r];
        *cb_tl = top_row[off_l + 2];    *cb_tr = top_row[off_r + 2];
        *cb_bl = bot_row[off_l + 2];    *cb_br = bot_row[off_r + 2];
        *cr_tl = top_row[off_l + 3];    *cr_tr = top_row[off_r + 3];
        *cr_bl = bot_row[off_l + 3];    *cr_br = bot_row[off_r + 3];
    }
}

static void retch_row_scalar(
    const uint8_t* top_row, const uint8_t* bot_row,
    int32_t tiled, int32_t top_odd, int32_t bot_odd, int32_t fy,
    const int32_t* off_l, const int32_t* off_r, const int32_t* sh_l, const int32_t* sh_r,
    const int32_t* x_fx, int32_t x_start, int32_t dst_w, uint8_t* out
) {
    for (int32_t x = x_start; x < dst_w; x += 2) {
        int32_t y_v[2], cb_v[2], cr_v[2];
        for (int k = 0; k < 2; ++k) {
            int32_t xi = x + k;
            int32_t ytl, ytr, ybl, ybr, cbtl, cbtr, cbbl, cbbr, crtl, crtr, crbl, crbr;
            retch_fetch_sample(top_row, bot_row, tiled, top_odd, bot_odd,
                               off_l[xi], off_r[xi], sh_l[xi], sh_r[xi],
                               &ytl, &ytr, &ybl, &ybr, &cbtl, &cbtr, &cbbl, &cbbr, &crtl, &crtr, &crbl, &crbr);
            int32_t fx = x_fx[xi];
            int32_t yp  = ytl  + ashr8_i32((ytr  - ytl)  * fx + 128);
            int32_t yq  = ybl  + ashr8_i32((ybr  - ybl)  * fx + 128);
            y_v[k]  = yp  + ashr8_i32((yq  - yp)  * fy + 128);
            int32_t cbp = cbtl + ashr8_i32((cbtr - cbtl) * fx + 128);
            int32_t cbq = cbbl + ashr8_i32((cbbr - cbbl) * fx + 128);
            cb_v[k] = cbp + ashr8_i32((cbq - cbp) * fy + 128);
            int32_t crp = crtl + ashr8_i32((crtr - crtl) * fx + 128);
            int32_t crq = crbl + ashr8_i32((crbr - crbl) * fx + 128);
            cr_v[k] = crp + ashr8_i32((crq - crp) * fy + 128);
        }
        uint8_t* p = out + (x << 1);
        p[0] = (uint8_t)y_v[0];
        p[1] = (uint8_t)y_v[1];
        p[2] = (uint8_t)((cb_v[0] + cb_v[1] + 1) >> 1);
        p[3] = (uint8_t)((cr_v[0] + cr_v[1] + 1) >> 1);
    }
}

#if FUJI_X86_64
FUJI_SSE41_TARGET
static void retch_row_sse41(
    const uint8_t* top_row, const uint8_t* bot_row,
    int32_t tiled, int32_t top_odd, int32_t bot_odd, int32_t fy,
    const int32_t* off_l, const int32_t* off_r, const int32_t* sh_l, const int32_t* sh_r,
    const int32_t* x_fx, int32_t dst_w, uint8_t* out
) {
    const __m128i v128 = _mm_set1_epi32(128);
    const __m128i vfy  = _mm_set1_epi32(fy);
    int32_t x = 0;
    for (; x + 4 <= dst_w; x += 4) {
        int32_t ytl[4], ytr[4], ybl[4], ybr[4], ctl[4], ctr[4], cbl[4], cbr[4], rtl[4], rtr[4], rbl[4], rbr[4];
        for (int k = 0; k < 4; ++k) {
            retch_fetch_sample(top_row, bot_row, tiled, top_odd, bot_odd,
                               off_l[x + k], off_r[x + k], sh_l[x + k], sh_r[x + k],
                               &ytl[k], &ytr[k], &ybl[k], &ybr[k],
                               &ctl[k], &ctr[k], &cbl[k], &cbr[k],
                               &rtl[k], &rtr[k], &rbl[k], &rbr[k]);
        }
        __m128i vfx = _mm_loadu_si128((const __m128i*)(x_fx + x));
        #define RETCH_BILIN_SSE41(TL, TR, BL, BR, OUT_ARR) do { \
            __m128i a = _mm_loadu_si128((const __m128i*)(TL)); \
            __m128i b = _mm_loadu_si128((const __m128i*)(TR)); \
            __m128i c = _mm_loadu_si128((const __m128i*)(BL)); \
            __m128i d = _mm_loadu_si128((const __m128i*)(BR)); \
            __m128i p = _mm_add_epi32(a, _mm_srai_epi32(_mm_add_epi32(_mm_mullo_epi32(_mm_sub_epi32(b, a), vfx), v128), 8)); \
            __m128i q = _mm_add_epi32(c, _mm_srai_epi32(_mm_add_epi32(_mm_mullo_epi32(_mm_sub_epi32(d, c), vfx), v128), 8)); \
            __m128i r = _mm_add_epi32(p, _mm_srai_epi32(_mm_add_epi32(_mm_mullo_epi32(_mm_sub_epi32(q, p), vfy), v128), 8)); \
            _mm_storeu_si128((__m128i*)(OUT_ARR), r); \
        } while (0)
        int32_t yv[4], cv[4], rv[4];
        RETCH_BILIN_SSE41(ytl, ytr, ybl, ybr, yv);
        RETCH_BILIN_SSE41(ctl, ctr, cbl, cbr, cv);
        RETCH_BILIN_SSE41(rtl, rtr, rbl, rbr, rv);
        #undef RETCH_BILIN_SSE41
        uint8_t* p = out + (x << 1);
        p[0] = (uint8_t)yv[0]; p[1] = (uint8_t)yv[1]; p[2] = (uint8_t)((cv[0] + cv[1] + 1) >> 1); p[3] = (uint8_t)((rv[0] + rv[1] + 1) >> 1);
        p[4] = (uint8_t)yv[2]; p[5] = (uint8_t)yv[3]; p[6] = (uint8_t)((cv[2] + cv[3] + 1) >> 1); p[7] = (uint8_t)((rv[2] + rv[3] + 1) >> 1);
    }
    if (x < dst_w) {
        retch_row_scalar(top_row, bot_row, tiled, top_odd, bot_odd, fy, off_l, off_r, sh_l, sh_r, x_fx, x, dst_w, out);
    }
}

FUJI_AVX2_TARGET
static void retch_row_avx2(
    const uint8_t* top_row, const uint8_t* bot_row,
    int32_t tiled, int32_t top_odd, int32_t bot_odd, int32_t fy,
    const int32_t* off_l, const int32_t* off_r, const int32_t* sh_l, const int32_t* sh_r,
    const int32_t* x_fx, int32_t dst_w, uint8_t* out
) {
    const __m256i v128 = _mm256_set1_epi32(128);
    const __m256i vfy  = _mm256_set1_epi32(fy);
    int32_t x = 0;
    for (; x + 8 <= dst_w; x += 8) {
        int32_t ytl[8], ytr[8], ybl[8], ybr[8], ctl[8], ctr[8], cbl[8], cbr[8], rtl[8], rtr[8], rbl[8], rbr[8];
        for (int k = 0; k < 8; ++k) {
            retch_fetch_sample(top_row, bot_row, tiled, top_odd, bot_odd,
                               off_l[x + k], off_r[x + k], sh_l[x + k], sh_r[x + k],
                               &ytl[k], &ytr[k], &ybl[k], &ybr[k],
                               &ctl[k], &ctr[k], &cbl[k], &cbr[k],
                               &rtl[k], &rtr[k], &rbl[k], &rbr[k]);
        }
        __m256i vfx = _mm256_loadu_si256((const __m256i*)(x_fx + x));
        #define RETCH_BILIN_AVX2(TL, TR, BL, BR, OUT_ARR) do { \
            __m256i a = _mm256_loadu_si256((const __m256i*)(TL)); \
            __m256i b = _mm256_loadu_si256((const __m256i*)(TR)); \
            __m256i c = _mm256_loadu_si256((const __m256i*)(BL)); \
            __m256i d = _mm256_loadu_si256((const __m256i*)(BR)); \
            __m256i p = _mm256_add_epi32(a, _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(b, a), vfx), v128), 8)); \
            __m256i q = _mm256_add_epi32(c, _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(d, c), vfx), v128), 8)); \
            __m256i r = _mm256_add_epi32(p, _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(q, p), vfy), v128), 8)); \
            _mm256_storeu_si256((__m256i*)(OUT_ARR), r); \
        } while (0)
        int32_t yv[8], cv[8], rv[8];
        RETCH_BILIN_AVX2(ytl, ytr, ybl, ybr, yv);
        RETCH_BILIN_AVX2(ctl, ctr, cbl, cbr, cv);
        RETCH_BILIN_AVX2(rtl, rtr, rbl, rbr, rv);
        #undef RETCH_BILIN_AVX2
        uint8_t* p = out + (x << 1);
        for (int k = 0; k < 4; ++k) {
            p[k * 4 + 0] = (uint8_t)yv[k * 2 + 0];
            p[k * 4 + 1] = (uint8_t)yv[k * 2 + 1];
            p[k * 4 + 2] = (uint8_t)((cv[k * 2 + 0] + cv[k * 2 + 1] + 1) >> 1);
            p[k * 4 + 3] = (uint8_t)((rv[k * 2 + 0] + rv[k * 2 + 1] + 1) >> 1);
        }
    }
    if (x < dst_w) {
        retch_row_scalar(top_row, bot_row, tiled, top_odd, bot_odd, fy, off_l, off_r, sh_l, sh_r, x_fx, x, dst_w, out);
    }
}
#endif

typedef struct {
    const uint8_t* src;
    uint8_t* dst;
    int32_t tiled;
    int32_t src_h;
    int32_t src_stride;
    int32_t dst_w;
    int32_t dst_h;
    int32_t dst_stride;
    int64_t origin_y;
    int64_t step_y;
    const int32_t* off_l;
    const int32_t* off_r;
    const int32_t* sh_l;
    const int32_t* sh_r;
    const int32_t* x_fx;
    int simd_level;
    int has_sse41;
} retch_mt_ctx;

static void retch_mt_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const retch_mt_ctx* c = (const retch_mt_ctx*)vctx;
    const int32_t y0 = (int32_t)(((int64_t)task_idx * c->dst_h) / num_tasks);
    const int32_t y1 = (int32_t)(((int64_t)(task_idx + 1) * c->dst_h) / num_tasks);
    if (y0 >= y1) return;
    const int32_t last_y = c->src_h - 1;
    const int64_t max_y_q16 = (int64_t)last_y << 16;
    const size_t dst_row_bytes = (size_t)c->dst_w * 2u;
    int32_t prev_top = -1, prev_bot = -1, prev_fy = -1;
    const uint8_t* prev_out = NULL;

    for (int32_t y = y0; y < y1; ++y) {
        int64_t sy = c->origin_y + (int64_t)y * c->step_y;
        if (sy < 0) sy = 0;
        if (sy > max_y_q16) sy = max_y_q16;
        const int32_t top = (int32_t)(sy >> 16);
        const int32_t bot = (top < last_y) ? (top + 1) : last_y;
        const int32_t fy  = (int32_t)((sy >> 8) & 255);
        uint8_t* out_row = c->dst + (size_t)y * (size_t)c->dst_stride;
        if (prev_out && top == prev_top && bot == prev_bot && fy == prev_fy) {
            memcpy(out_row, prev_out, dst_row_bytes);
            continue;
        }
        const uint8_t* top_row = c->src + (size_t)(c->tiled ? (top >> 1) : top) * (size_t)c->src_stride;
        const uint8_t* bot_row = c->src + (size_t)(c->tiled ? (bot >> 1) : bot) * (size_t)c->src_stride;
#if FUJI_X86_64
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
            retch_row_avx2(top_row, bot_row, c->tiled, top & 1, bot & 1, fy, c->off_l, c->off_r, c->sh_l, c->sh_r, c->x_fx, c->dst_w, out_row);
        } else if (c->has_sse41) {
            retch_row_sse41(top_row, bot_row, c->tiled, top & 1, bot & 1, fy, c->off_l, c->off_r, c->sh_l, c->sh_r, c->x_fx, c->dst_w, out_row);
        } else
#endif
        {
            retch_row_scalar(top_row, bot_row, c->tiled, top & 1, bot & 1, fy, c->off_l, c->off_r, c->sh_l, c->sh_r, c->x_fx, 0, c->dst_w, out_row);
        }
        prev_top = top; prev_bot = bot; prev_fy = fy; prev_out = out_row;
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_retch_resample_mt(
    const uint8_t* src, uint8_t* dst, int32_t tiled,
    int32_t src_w, int32_t src_h, int32_t src_stride,
    int32_t dst_w, int32_t dst_h, int32_t dst_stride,
    int64_t origin_x, int64_t origin_y, int64_t step_x, int64_t step_y,
    int32_t threads
) {
    if (!src || !dst || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0 || (dst_w & 1) != 0) return -1;
    const int32_t src_row_bytes = ((src_w + 1) / 2) * (tiled ? 8 : 4);
    if (src_stride < src_row_bytes || dst_stride < dst_w * 2 || step_x == 0 || step_y == 0) return -2;

    int32_t stack_tbl[2048 * 5];
    int32_t* tbl = (dst_w <= 2048) ? stack_tbl : (int32_t*)malloc((size_t)dst_w * 5u * sizeof(int32_t));
    if (!tbl) return -3;
    int32_t* off_l = tbl;
    int32_t* off_r = tbl + dst_w;
    int32_t* sh_l  = tbl + dst_w * 2;
    int32_t* sh_r  = tbl + dst_w * 3;
    int32_t* x_fx  = tbl + dst_w * 4;

    const int32_t last_x = src_w - 1;
    const int64_t max_x_q16 = (int64_t)last_x << 16;
    for (int32_t x = 0; x < dst_w; ++x) {
        int64_t sx = origin_x + (int64_t)x * step_x;
        if (sx < 0) sx = 0;
        if (sx > max_x_q16) sx = max_x_q16;
        const int32_t l = (int32_t)(sx >> 16);
        const int32_t r = (l < last_x) ? (l + 1) : last_x;
        if (tiled) {
            off_l[x] = (l >> 1) << 3;
            off_r[x] = (r >> 1) << 3;
            sh_l[x]  = 2 + (l & 1) * 20;
            sh_r[x]  = 2 + (r & 1) * 20;
        } else {
            off_l[x] = (l & ~1) << 1;
            off_r[x] = (r & ~1) << 1;
            sh_l[x]  = l & 1;
            sh_r[x]  = r & 1;
        }
        x_fx[x] = (int32_t)((sx >> 8) & 255);
    }

    retch_mt_ctx ctx;
    ctx.src = src; ctx.dst = dst; ctx.tiled = tiled ? 1 : 0;
    ctx.src_h = src_h; ctx.src_stride = src_stride;
    ctx.dst_w = dst_w; ctx.dst_h = dst_h; ctx.dst_stride = dst_stride;
    ctx.origin_y = origin_y; ctx.step_y = step_y;
    ctx.off_l = off_l; ctx.off_r = off_r; ctx.sh_l = sh_l; ctx.sh_r = sh_r; ctx.x_fx = x_fx;
    ctx.simd_level = get_simd_level();
    ctx.has_sse41  = get_has_sse41();

    int32_t ntasks = 1;
    if ((int64_t)dst_w * (int64_t)dst_h >= 32768 && dst_h >= 16) {
        ntasks = resolve_threads(threads, dst_h, 16);
    }
    pool_parallel_run(ntasks, retch_mt_worker, &ctx);
    if (tbl != stack_tbl) free(tbl);
    return 0;
}

/* ========================================================================= */
/* 11. Wave 3: CpuOpticalPipeline Depth-Aware Disk Bokeh (F32 SIMD MT)       */
/* ========================================================================= */

static inline void bokeh_span_scalar(
    const float* in_r, const float* in_g, const float* in_b,
    const float* d_row, const float* c_row, const float* lut_row,
    int32_t x, float dy_sq, int32_t x_min, int32_t x_max,
    float center_depth, float outer_limit, int32_t is_rgb,
    float* sr, float* sg, float* sb, float* sw
) {
    float ar = *sr, ag = *sg, ab = *sb, aw = *sw;
    for (int32_t nx = x_min; nx <= x_max; ++nx) {
        const float nd = d_row[nx];
        if (nd <= 0.0f) continue;
        const float dist = lut_row ? lut_row[nx] : sqrtf((float)((nx - x) * (nx - x)) + dy_sq);
        if (nd < center_depth && c_row[nx] + 0.5f < dist) continue;
        const float raw_w = outer_limit - dist;
        if (raw_w >= 1.0f) {
            ar += in_r[nx];
            if (is_rgb) { ag += in_g[nx]; ab += in_b[nx]; }
            aw += 1.0f;
        } else if (raw_w > 0.0f) {
            ar += in_r[nx] * raw_w;
            if (is_rgb) { ag += in_g[nx] * raw_w; ab += in_b[nx] * raw_w; }
            aw += raw_w;
        }
    }
    *sr = ar; *sg = ag; *sb = ab; *sw = aw;
}

#if FUJI_X86_64
FUJI_SSE41_TARGET
static void bokeh_span_lut_sse41(
    const float* in_r, const float* in_g, const float* in_b,
    const float* d_row, const float* c_row, const float* lut_row,
    int32_t x_min, int32_t x_max, float center_depth, float outer_limit, int32_t is_rgb,
    float* sr, float* sg, float* sb, float* sw
) {
    const __m128 vzero = _mm_setzero_ps(), vone = _mm_set1_ps(1.0f), vhalf = _mm_set1_ps(0.5f);
    const __m128 vcd = _mm_set1_ps(center_depth), vout = _mm_set1_ps(outer_limit);
    __m128 vr = vzero, vg = vzero, vb = vzero, vw = vzero;
    int32_t nx = x_min;
    for (; nx + 3 <= x_max; nx += 4) {
        __m128 nd   = _mm_loadu_ps(d_row + nx);
        __m128 dist = _mm_loadu_ps(lut_row + nx);
        __m128 ncoc = _mm_loadu_ps(c_row + nx);
        __m128 mpos = _mm_cmpgt_ps(nd, vzero);
        __m128 mfg  = _mm_and_ps(_mm_cmplt_ps(nd, vcd), _mm_cmplt_ps(_mm_add_ps(ncoc, vhalf), dist));
        __m128 mok  = _mm_andnot_ps(mfg, mpos);
        __m128 w    = _mm_and_ps(mok, _mm_min_ps(vone, _mm_max_ps(vzero, _mm_sub_ps(vout, dist))));
        vr = _mm_add_ps(vr, _mm_mul_ps(_mm_loadu_ps(in_r + nx), w));
        if (is_rgb) {
            vg = _mm_add_ps(vg, _mm_mul_ps(_mm_loadu_ps(in_g + nx), w));
            vb = _mm_add_ps(vb, _mm_mul_ps(_mm_loadu_ps(in_b + nx), w));
        }
        vw = _mm_add_ps(vw, w);
    }
    float tr[4], tg[4], tb[4], tw[4];
    _mm_storeu_ps(tr, vr); _mm_storeu_ps(tw, vw);
    *sr += tr[0] + tr[1] + tr[2] + tr[3];
    *sw += tw[0] + tw[1] + tw[2] + tw[3];
    if (is_rgb) {
        _mm_storeu_ps(tg, vg); _mm_storeu_ps(tb, vb);
        *sg += tg[0] + tg[1] + tg[2] + tg[3];
        *sb += tb[0] + tb[1] + tb[2] + tb[3];
    }
    if (nx <= x_max) bokeh_span_scalar(in_r, in_g, in_b, d_row, c_row, lut_row, 0, 0.0f, nx, x_max, center_depth, outer_limit, is_rgb, sr, sg, sb, sw);
}

FUJI_AVX2_TARGET
static void bokeh_span_lut_avx2(
    const float* in_r, const float* in_g, const float* in_b,
    const float* d_row, const float* c_row, const float* lut_row,
    int32_t x_min, int32_t x_max, float center_depth, float outer_limit, int32_t is_rgb,
    float* sr, float* sg, float* sb, float* sw
) {
    const __m256 vzero = _mm256_setzero_ps(), vone = _mm256_set1_ps(1.0f), vhalf = _mm256_set1_ps(0.5f);
    const __m256 vcd = _mm256_set1_ps(center_depth), vout = _mm256_set1_ps(outer_limit);
    __m256 vr = vzero, vg = vzero, vb = vzero, vw = vzero;
    int32_t nx = x_min;
    for (; nx + 7 <= x_max; nx += 8) {
        __m256 nd   = _mm256_loadu_ps(d_row + nx);
        __m256 dist = _mm256_loadu_ps(lut_row + nx);
        __m256 ncoc = _mm256_loadu_ps(c_row + nx);
        __m256 mpos = _mm256_cmp_ps(nd, vzero, _CMP_GT_OQ);
        __m256 mfg  = _mm256_and_ps(_mm256_cmp_ps(nd, vcd, _CMP_LT_OQ), _mm256_cmp_ps(_mm256_add_ps(ncoc, vhalf), dist, _CMP_LT_OQ));
        __m256 mok  = _mm256_andnot_ps(mfg, mpos);
        __m256 w    = _mm256_and_ps(mok, _mm256_min_ps(vone, _mm256_max_ps(vzero, _mm256_sub_ps(vout, dist))));
        vr = _mm256_fmadd_ps(_mm256_loadu_ps(in_r + nx), w, vr);
        if (is_rgb) {
            vg = _mm256_fmadd_ps(_mm256_loadu_ps(in_g + nx), w, vg);
            vb = _mm256_fmadd_ps(_mm256_loadu_ps(in_b + nx), w, vb);
        }
        vw = _mm256_add_ps(vw, w);
    }
    float tr[8], tg[8], tb[8], tw[8];
    _mm256_storeu_ps(tr, vr); _mm256_storeu_ps(tw, vw);
    *sr += (tr[0] + tr[1] + tr[2] + tr[3]) + (tr[4] + tr[5] + tr[6] + tr[7]);
    *sw += (tw[0] + tw[1] + tw[2] + tw[3]) + (tw[4] + tw[5] + tw[6] + tw[7]);
    if (is_rgb) {
        _mm256_storeu_ps(tg, vg); _mm256_storeu_ps(tb, vb);
        *sg += (tg[0] + tg[1] + tg[2] + tg[3]) + (tg[4] + tg[5] + tg[6] + tg[7]);
        *sb += (tb[0] + tb[1] + tb[2] + tb[3]) + (tb[4] + tb[5] + tb[6] + tb[7]);
    }
    if (nx <= x_max) bokeh_span_scalar(in_r, in_g, in_b, d_row, c_row, lut_row, 0, 0.0f, nx, x_max, center_depth, outer_limit, is_rgb, sr, sg, sb, sw);
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void bokeh_pixel_lut_avx512(
    const float* in_r, const float* in_g, const float* in_b,
    const float* depth, const float* coc_map, const float* dist_lut,
    int32_t lut_rad, int32_t lut_stride, int32_t w, int32_t x, int32_t y,
    int32_t ymin, int32_t ymax, float cd, float outer, float outer_sq, int32_t is_rgb,
    float* out_r, float* out_g, float* out_b
) {
    const __m512 vzero = _mm512_setzero_ps(), vone = _mm512_set1_ps(1.0f), vhalf = _mm512_set1_ps(0.5f);
    const __m512 vcd = _mm512_set1_ps(cd), vout = _mm512_set1_ps(outer);
    __m512 vr = vzero, vg = vzero, vb = vzero, vw = vzero;
    for (int32_t ny = ymin; ny <= ymax; ++ny) {
        const int32_t dy = ny - y;
        const float rem_sq = outer_sq - (float)(dy * dy);
        if (rem_sq < 0.0f) continue;
        const int32_t max_dx = (int32_t)sqrtf(rem_sq);
        const int32_t xmin = (x - max_dx > 0) ? (x - max_dx) : 0;
        const int32_t xmax = (x + max_dx < w - 1) ? (x + max_dx) : (w - 1);
        const int32_t nrow = ny * w;
        const float* ir = in_r + nrow;
        const float* ig = is_rgb ? (in_g + nrow) : NULL;
        const float* ib = is_rgb ? (in_b + nrow) : NULL;
        const float* dr = depth + nrow;
        const float* cr = coc_map + nrow;
        const float* lr = dist_lut + (dy + lut_rad) * lut_stride + lut_rad - x;
        int32_t nx = xmin;
        for (; nx + 15 <= xmax; nx += 16) {
            __m512 nd   = _mm512_loadu_ps(dr + nx);
            __m512 dist = _mm512_loadu_ps(lr + nx);
            __m512 ncoc = _mm512_loadu_ps(cr + nx);
            __mmask16 mpos = _mm512_cmp_ps_mask(nd, vzero, _CMP_GT_OQ);
            __mmask16 mfg  = _mm512_cmp_ps_mask(nd, vcd, _CMP_LT_OQ) & _mm512_cmp_ps_mask(_mm512_add_ps(ncoc, vhalf), dist, _CMP_LT_OQ);
            __mmask16 mok  = mpos & (~mfg);
            __m512 ww = _mm512_maskz_min_ps(mok, vone, _mm512_max_ps(vzero, _mm512_sub_ps(vout, dist)));
            vr = _mm512_fmadd_ps(_mm512_loadu_ps(ir + nx), ww, vr);
            if (is_rgb) {
                vg = _mm512_fmadd_ps(_mm512_loadu_ps(ig + nx), ww, vg);
                vb = _mm512_fmadd_ps(_mm512_loadu_ps(ib + nx), ww, vb);
            }
            vw = _mm512_add_ps(vw, ww);
        }
        const int32_t rem = xmax - nx + 1;
        if (rem > 0) {
            const __mmask16 tail = (uint16_t)((1u << rem) - 1u);
            __m512 nd   = _mm512_maskz_loadu_ps(tail, dr + nx);
            __m512 dist = _mm512_maskz_loadu_ps(tail, lr + nx);
            __m512 ncoc = _mm512_maskz_loadu_ps(tail, cr + nx);
            __mmask16 mpos = _mm512_mask_cmp_ps_mask(tail, nd, vzero, _CMP_GT_OQ);
            __mmask16 mfg  = _mm512_mask_cmp_ps_mask(tail, nd, vcd, _CMP_LT_OQ) & _mm512_mask_cmp_ps_mask(tail, _mm512_add_ps(ncoc, vhalf), dist, _CMP_LT_OQ);
            __mmask16 mok  = mpos & (~mfg);
            __m512 ww = _mm512_maskz_min_ps(mok, vone, _mm512_max_ps(vzero, _mm512_sub_ps(vout, dist)));
            vr = _mm512_fmadd_ps(_mm512_maskz_loadu_ps(mok, ir + nx), ww, vr);
            if (is_rgb) {
                vg = _mm512_fmadd_ps(_mm512_maskz_loadu_ps(mok, ig + nx), ww, vg);
                vb = _mm512_fmadd_ps(_mm512_maskz_loadu_ps(mok, ib + nx), ww, vb);
            }
            vw = _mm512_add_ps(vw, ww);
        }
    }
    const float sw = _mm512_reduce_add_ps(vw);
    const int32_t idx = y * w + x;
    if (sw > 0.0f) {
        const float inv_w = 1.0f / sw;
        out_r[idx] = _mm512_reduce_add_ps(vr) * inv_w;
        if (is_rgb) {
            out_g[idx] = _mm512_reduce_add_ps(vg) * inv_w;
            out_b[idx] = _mm512_reduce_add_ps(vb) * inv_w;
        }
    } else {
        out_r[idx] = in_r[idx];
        if (is_rgb) { out_g[idx] = in_g[idx]; out_b[idx] = in_b[idx]; }
    }
}
#endif
#endif

typedef struct {
    const float* in_r;
    const float* in_g;
    const float* in_b;
    const float* depth;
    const float* coc_map;
    const float* dist_lut;
    int32_t dist_lut_radius;
    int32_t width;
    int32_t height;
    float min_bokeh_radius;
    float* out_r;
    float* out_g;
    float* out_b;
    int32_t is_rgb;
    int simd_level;
    int has_sse41;
    int32_t next_row;
} bokeh_mt_ctx;

static void bokeh_mt_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    (void)task_idx;
    (void)num_tasks;
    bokeh_mt_ctx* c = (bokeh_mt_ctx*)vctx;
    const int32_t w = c->width, h = c->height, is_rgb = c->is_rgb;
    const int32_t lut_rad = c->dist_lut_radius;
    const int32_t lut_stride = lut_rad * 2 + 1;

    for (;;) {
        const int32_t y0 = __atomic_fetch_add(&c->next_row, 4, __ATOMIC_RELAXED);
        if (y0 >= h) break;
        const int32_t y1 = (y0 + 4 < h) ? (y0 + 4) : h;
        for (int32_t y = y0; y < y1; ++y) {
            const int32_t row_off = y * w;
            for (int32_t x = 0; x < w; ++x) {
                const int32_t idx = row_off + x;
                const float r = c->coc_map[idx];
                if (r < c->min_bokeh_radius) {
                    c->out_r[idx] = c->in_r[idx];
                    if (is_rgb) { c->out_g[idx] = c->in_g[idx]; c->out_b[idx] = c->in_b[idx]; }
                    continue;
                }
                const float cd = c->depth[idx];
                const int32_t rad_int = (int32_t)ceilf(r);
                const int32_t ymin = (y - rad_int > 0) ? (y - rad_int) : 0;
                const int32_t ymax = (y + rad_int < h - 1) ? (y + rad_int) : (h - 1);
                const float outer = r + 0.5f;
                const float outer_sq = outer * outer;
                const int use_lut = (c->dist_lut != NULL && rad_int <= lut_rad);
#if FUJI_X86_64 && FUJI_HAS_AVX512_TARGET
                if (use_lut && c->simd_level >= FUJI_ISP_SIMD_AVX512) {
                    bokeh_pixel_lut_avx512(
                        c->in_r, c->in_g, c->in_b, c->depth, c->coc_map, c->dist_lut,
                        lut_rad, lut_stride, w, x, y, ymin, ymax, cd, outer, outer_sq, is_rgb,
                        c->out_r, c->out_g, c->out_b
                    );
                    continue;
                }
#endif
                float sr = 0.0f, sg = 0.0f, sb = 0.0f, sw = 0.0f;

                for (int32_t ny = ymin; ny <= ymax; ++ny) {
                    const int32_t dy = ny - y;
                    const float dy_sq = (float)(dy * dy);
                    const float rem_sq = outer_sq - dy_sq;
                    if (rem_sq < 0.0f) continue;
                    const int32_t max_dx = (int32_t)sqrtf(rem_sq);
                    const int32_t xmin = (x - max_dx > 0) ? (x - max_dx) : 0;
                    const int32_t xmax = (x + max_dx < w - 1) ? (x + max_dx) : (w - 1);
                    const int32_t nrow = ny * w;
                    const float* ir = c->in_r + nrow;
                    const float* ig = is_rgb ? (c->in_g + nrow) : NULL;
                    const float* ib = is_rgb ? (c->in_b + nrow) : NULL;
                    const float* dr = c->depth + nrow;
                    const float* cr = c->coc_map + nrow;
                    if (use_lut) {
                        const float* lr = c->dist_lut + (dy + lut_rad) * lut_stride + lut_rad - x;
#if FUJI_X86_64
                        if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                            bokeh_span_lut_avx2(ir, ig, ib, dr, cr, lr, xmin, xmax, cd, outer, is_rgb, &sr, &sg, &sb, &sw);
                        } else if (c->has_sse41) {
                            bokeh_span_lut_sse41(ir, ig, ib, dr, cr, lr, xmin, xmax, cd, outer, is_rgb, &sr, &sg, &sb, &sw);
                        } else
#endif
                        {
                            bokeh_span_scalar(ir, ig, ib, dr, cr, lr, x, dy_sq, xmin, xmax, cd, outer, is_rgb, &sr, &sg, &sb, &sw);
                        }
                    } else {
                        bokeh_span_scalar(ir, ig, ib, dr, cr, NULL, x, dy_sq, xmin, xmax, cd, outer, is_rgb, &sr, &sg, &sb, &sw);
                    }
                }
                if (sw > 0.0f) {
                    const float inv_w = 1.0f / sw;
                    c->out_r[idx] = sr * inv_w;
                    if (is_rgb) { c->out_g[idx] = sg * inv_w; c->out_b[idx] = sb * inv_w; }
                } else {
                    c->out_r[idx] = c->in_r[idx];
                    if (is_rgb) { c->out_g[idx] = c->in_g[idx]; c->out_b[idx] = c->in_b[idx]; }
                }
            }
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_depth_bokeh_f32_mt(
    const float* in_r, const float* in_g, const float* in_b,
    const float* depth, const float* coc_map, const float* dist_lut, int32_t dist_lut_radius,
    int32_t width, int32_t height, float min_bokeh_radius,
    float* out_r, float* out_g, float* out_b, int32_t threads
) {
    if (!in_r || !depth || !coc_map || !out_r || width <= 0 || height <= 0) return -1;
    const int32_t is_rgb = (in_g != NULL && in_b != NULL && out_g != NULL && out_b != NULL) ? 1 : 0;
    bokeh_mt_ctx ctx;
    ctx.in_r = in_r; ctx.in_g = in_g; ctx.in_b = in_b;
    ctx.depth = depth; ctx.coc_map = coc_map;
    ctx.dist_lut = dist_lut; ctx.dist_lut_radius = dist_lut_radius;
    ctx.width = width; ctx.height = height; ctx.min_bokeh_radius = min_bokeh_radius;
    ctx.out_r = out_r; ctx.out_g = out_g; ctx.out_b = out_b;
    ctx.is_rgb = is_rgb;
    ctx.simd_level = get_simd_level();
    ctx.has_sse41  = get_has_sse41();
    ctx.next_row   = 0;
    int32_t ntasks = ((int64_t)width * (int64_t)height >= 4096 && height >= 8) ? resolve_threads_heavy(threads, height, 4) : 1;
    pool_parallel_run(ntasks, bokeh_mt_worker, &ctx);
    return 0;
}

/* ========================================================================= */
/* 12. Wave 3: CpuOpticalPipeline Optical Warp Pass (F32 MT)                 */
/* ========================================================================= */

static inline double warp_catmull(double t_raw) {
    double t = fabs(t_raw);
    if (t <= 1.0) return (1.5 * t - 2.5) * t * t + 1.0;
    if (t < 2.0)  return ((-0.5 * t + 2.5) * t - 4.0) * t + 2.0;
    return 0.0;
}

static inline double warp_sample_plane(
    const float* plane, int32_t w, int32_t h, double sx, double sy, int32_t use_bicubic, int32_t clamp_border
) {
    const double max_x = (double)(w - 1), max_y = (double)(h - 1);
    if (!clamp_border && (sx < -1e-6 || sx > max_x + 1e-6 || sy < -1e-6 || sy > max_y + 1e-6)) return 0.0;
    const double x = sx < 0.0 ? 0.0 : (sx > max_x ? max_x : sx);
    const double y = sy < 0.0 ? 0.0 : (sy > max_y ? max_y : sy);
    const int32_t mw = w - 1, mh = h - 1;
    if (!use_bicubic) {
        int32_t x0 = (int32_t)x, y0 = (int32_t)y;
        if (x0 < 0) x0 = 0; else if (x0 > mw) x0 = mw;
        if (y0 < 0) y0 = 0; else if (y0 > mh) y0 = mh;
        int32_t x1 = (x0 < mw) ? (x0 + 1) : mw;
        int32_t y1 = (y0 < mh) ? (y0 + 1) : mh;
        double fx = x - (double)x0, fy = y - (double)y0;
        const float* r0 = plane + y0 * w;
        const float* r1 = plane + y1 * w;
        double top = (double)r0[x0] + ((double)r0[x1] - (double)r0[x0]) * fx;
        double bot = (double)r1[x0] + ((double)r1[x1] - (double)r1[x0]) * fx;
        return top + (bot - top) * fy;
    }
    int32_t ix = (int32_t)x, iy = (int32_t)y;
    double fx = x - (double)ix, fy = y - (double)iy;
    double wx0 = warp_catmull(1.0 + fx), wx1 = warp_catmull(fx), wx2 = warp_catmull(1.0 - fx), wx3 = warp_catmull(2.0 - fx);
    double wy0 = warp_catmull(1.0 + fy), wy1 = warp_catmull(fy), wy2 = warp_catmull(1.0 - fy), wy3 = warp_catmull(2.0 - fy);
    int32_t cx0 = clamp_i32(ix - 1, 0, mw), cx1 = clamp_i32(ix, 0, mw), cx2 = clamp_i32(ix + 1, 0, mw), cx3 = clamp_i32(ix + 2, 0, mw);
    const float* r0 = plane + clamp_i32(iy - 1, 0, mh) * w;
    const float* r1 = plane + clamp_i32(iy,     0, mh) * w;
    const float* r2 = plane + clamp_i32(iy + 1, 0, mh) * w;
    const float* r3 = plane + clamp_i32(iy + 2, 0, mh) * w;
    double v0 = r0[cx0] * wx0 + r0[cx1] * wx1 + r0[cx2] * wx2 + r0[cx3] * wx3;
    double v1 = r1[cx0] * wx0 + r1[cx1] * wx1 + r1[cx2] * wx2 + r1[cx3] * wx3;
    double v2 = r2[cx0] * wx0 + r2[cx1] * wx1 + r2[cx2] * wx2 + r2[cx3] * wx3;
    double v3 = r3[cx0] * wx0 + r3[cx1] * wx1 + r3[cx2] * wx2 + r3[cx3] * wx3;
    double out = v0 * wy0 + v1 * wy1 + v2 * wy2 + v3 * wy3;
    return out > 0.0 ? out : 0.0;
}

typedef struct {
    const float* src_r; const float* src_g; const float* src_b; const float* src_depth;
    int32_t src_w, src_h;
    float* out_r; float* out_g; float* out_b; float* out_depth;
    int32_t dst_w, dst_h;
    const double* p;
    int32_t flags;
} warp_mt_ctx;

static void warp_mt_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const warp_mt_ctx* c = (const warp_mt_ctx*)vctx;
    const int32_t y_start = (int32_t)(((int64_t)task_idx * c->dst_h) / num_tasks);
    const int32_t y_end   = (int32_t)(((int64_t)(task_idx + 1) * c->dst_h) / num_tasks);
    if (y_start >= y_end) return;

    const double* p = c->p;
    const double dst_cx = p[0], dst_cy = p[1], src_cx = p[2], src_cy = p[3];
    const double inv_half_diag = p[4], norm_to_src = p[5], zoom_norm_to_src = p[6], inv_zoom = p[7];
    const double shift_x = p[8], shift_y = p[9], cos_r = p[10], sin_r = p[11];
    const double k1 = p[12], k2 = p[13], p1 = p[14], p2 = p[15];
    const double inv_ca_r = p[16], inv_ca_b = p[17];
    const double mm_per_px = p[18], ic_rad = p[19], onset_mm = p[20], inv_trans = p[21];
    const double eff_f_sq = p[22], inv_hd_sq = p[23], cos4_pow = p[24], mech_vig = p[25];
    const int32_t has_dist = (c->flags & 1) != 0, has_ca = (c->flags & 2) != 0;
    const int32_t has_vig  = (c->flags & 4) != 0, use_bic = (c->flags & 8) != 0, clamp_b = (c->flags & 16) != 0;
    const int32_t sw = c->src_w, sh = c->src_h, mw = sw - 1, mh = sh - 1, dw = c->dst_w;
    const double smax_x = (double)mw, smax_y = (double)mh;

    int32_t dst_idx = y_start * dw;
    for (int32_t y = y_start; y < y_end; ++y) {
        const double dy_s = ((double)y - dst_cy) - shift_y;
        const double dy_sin = dy_s * sin_r, dy_cos = dy_s * cos_r;
        for (int32_t x = 0; x < dw; ++x, ++dst_idx) {
            const double dx_s = ((double)x - dst_cx) - shift_x;
            const double px = dx_s * cos_r + dy_sin;
            const double py = -dx_s * sin_r + dy_cos;
            const double nx = px * inv_half_diag, ny = py * inv_half_diag;
            double ux = nx, uy = ny;
            if (has_dist) {
                const double r2 = nx * nx + ny * ny;
                const double rf = 1.0 + k1 * r2 + k2 * r2 * r2;
                if (rf <= 1e-4) {
                    c->out_r[dst_idx] = 0.0f; c->out_g[dst_idx] = 0.0f; c->out_b[dst_idx] = 0.0f;
                    if (c->out_depth) c->out_depth[dst_idx] = 0.0f;
                    continue;
                }
                const double inv_rf = 1.0 / rf;
                ux = nx * inv_rf - (2.0 * p1 * nx * ny + p2 * (r2 + 2.0 * nx * nx));
                uy = ny * inv_rf - (p1 * (r2 + 2.0 * ny * ny) + 2.0 * p2 * nx * ny);
            }
            const double sx_g = src_cx + ux * zoom_norm_to_src;
            const double sy_g = src_cy + uy * zoom_norm_to_src;
            double rv, gv, bv;
            if (!has_ca && !use_bic) {
                if (!clamp_b && (sx_g < -1e-6 || sx_g > smax_x + 1e-6 || sy_g < -1e-6 || sy_g > smax_y + 1e-6)) {
                    rv = 0.0; gv = 0.0; bv = 0.0;
                } else {
                    const double cx = sx_g < 0.0 ? 0.0 : (sx_g > smax_x ? smax_x : sx_g);
                    const double cy = sy_g < 0.0 ? 0.0 : (sy_g > smax_y ? smax_y : sy_g);
                    const int32_t x0 = clamp_i32((int32_t)cx, 0, mw);
                    const int32_t y0 = clamp_i32((int32_t)cy, 0, mh);
                    const int32_t x1 = (x0 < mw) ? (x0 + 1) : mw;
                    const int32_t y1 = (y0 < mh) ? (y0 + 1) : mh;
                    const double fx = cx - (double)x0, fy = cy - (double)y0;
                    const int32_t i00 = y0 * sw + x0, i10 = y0 * sw + x1, i01 = y1 * sw + x0, i11 = y1 * sw + x1;
                    double t, b;
                    t = (double)c->src_r[i00] + ((double)c->src_r[i10] - (double)c->src_r[i00]) * fx;
                    b = (double)c->src_r[i01] + ((double)c->src_r[i11] - (double)c->src_r[i01]) * fx;
                    rv = t + (b - t) * fy;
                    t = (double)c->src_g[i00] + ((double)c->src_g[i10] - (double)c->src_g[i00]) * fx;
                    b = (double)c->src_g[i01] + ((double)c->src_g[i11] - (double)c->src_g[i01]) * fx;
                    gv = t + (b - t) * fy;
                    t = (double)c->src_b[i00] + ((double)c->src_b[i10] - (double)c->src_b[i00]) * fx;
                    b = (double)c->src_b[i01] + ((double)c->src_b[i11] - (double)c->src_b[i01]) * fx;
                    bv = t + (b - t) * fy;
                }
            } else if (has_ca) {
                const double zx = ux * inv_zoom, zy = uy * inv_zoom;
                gv = warp_sample_plane(c->src_g, sw, sh, sx_g, sy_g, use_bic, clamp_b);
                rv = warp_sample_plane(c->src_r, sw, sh, src_cx + (zx * inv_ca_r) * norm_to_src, src_cy + (zy * inv_ca_r) * norm_to_src, use_bic, clamp_b);
                bv = warp_sample_plane(c->src_b, sw, sh, src_cx + (zx * inv_ca_b) * norm_to_src, src_cy + (zy * inv_ca_b) * norm_to_src, use_bic, clamp_b);
            } else {
                gv = warp_sample_plane(c->src_g, sw, sh, sx_g, sy_g, 1, clamp_b);
                rv = warp_sample_plane(c->src_r, sw, sh, sx_g, sy_g, 1, clamp_b);
                bv = warp_sample_plane(c->src_b, sw, sh, sx_g, sy_g, 1, clamp_b);
            }
            double vig = 1.0;
            if (has_vig) {
                const double rpx_sq = px * px + py * py;
                const double rmm = sqrt(rpx_sq) * mm_per_px;
                if (rmm >= ic_rad) {
                    vig = 0.0;
                } else {
                    if (rmm > onset_mm) {
                        double t = (rmm - onset_mm) * inv_trans;
                        if (t < 0.0) t = 0.0; else if (t > 1.0) t = 1.0;
                        vig *= (1.0 - t * t * (3.0 - 2.0 * t));
                    }
                    if (cos4_pow > 0.0) {
                        double csq = eff_f_sq / (eff_f_sq + rmm * rmm);
                        if (cos4_pow == 2.0) vig *= csq;
                        else if (cos4_pow == 4.0) vig *= csq * csq;
                        else if (cos4_pow == 1.0) vig *= sqrt(csq);
                        else if (cos4_pow == 3.0) vig *= csq * sqrt(csq);
                        else vig *= pow(csq, cos4_pow * 0.5);
                    }
                    if (mech_vig > 0.0 && inv_hd_sq > 0.0) {
                        double m = 1.0 - mech_vig * rpx_sq * inv_hd_sq;
                        if (m < 0.0) m = 0.0; else if (m > 1.0) m = 1.0;
                        vig *= m;
                    }
                    if (vig < 0.0) vig = 0.0; else if (vig > 1.0) vig = 1.0;
                }
            }
            c->out_r[dst_idx] = (float)(rv * vig);
            c->out_g[dst_idx] = (float)(gv * vig);
            c->out_b[dst_idx] = (float)(bv * vig);
            if (c->out_depth && c->src_depth) {
                if (!clamp_b && (sx_g < -1e-6 || sx_g > smax_x + 1e-6 || sy_g < -1e-6 || sy_g > smax_y + 1e-6)) {
                    c->out_depth[dst_idx] = 0.0f;
                } else {
                    int32_t ix = (sx_g < -0.5) ? 0 : clamp_i32((int32_t)(sx_g + 0.5), 0, mw);
                    int32_t iy = (sy_g < -0.5) ? 0 : clamp_i32((int32_t)(sy_g + 0.5), 0, mh);
                    c->out_depth[dst_idx] = c->src_depth[iy * sw + ix];
                }
            }
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_warp_f32_mt(
    const float* src_r, const float* src_g, const float* src_b, const float* src_depth,
    int32_t src_w, int32_t src_h,
    float* out_r, float* out_g, float* out_b, float* out_depth,
    int32_t dst_w, int32_t dst_h, const double* params, int32_t flags, int32_t threads
) {
    if (!src_r || !src_g || !src_b || !out_r || !out_g || !out_b || !params) return -1;
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return -2;
    warp_mt_ctx ctx = { src_r, src_g, src_b, src_depth, src_w, src_h, out_r, out_g, out_b, out_depth, dst_w, dst_h, params, flags };
    int32_t ntasks = ((int64_t)dst_w * (int64_t)dst_h >= 16384 && dst_h >= 16) ? resolve_threads_heavy(threads, dst_h, 16) : 1;
    pool_parallel_run(ntasks, warp_mt_worker, &ctx);
    return 0;
}

/* ========================================================================= */
/* 13. Wave 3: CMOS CFA Mosaic & Physical Shot/Read Noise Readout (SIMD MT)  */
/* ========================================================================= */

static inline uint64_t mosaic_splitmix64(uint64_t z0) {
    uint64_t z = z0 + 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static inline double mosaic_exact_poisson(double lambda, uint64_t start_key) {
    const double inv_2p53 = 1.0 / 9007199254740992.0;
    const double threshold = exp(-lambda);
    int32_t k = 0;
    double p = 1.0;
    uint64_t key = start_key;
    while (p > threshold && k < 128) {
        double u = ((double)(mosaic_splitmix64(key++) >> 11) + 0.5) * inv_2p53;
        p *= u;
        ++k;
    }
    return (k > 1) ? (double)(k - 1) : 0.0;
}

static inline void mosaic_select_planes(
    const float* r, const float* g, const float* b, int32_t bayer, int32_t y_odd,
    const float** out_even, const float** out_odd
) {
    if (bayer == 0) { *out_even = y_odd ? g : r; *out_odd = y_odd ? b : g; }
    else if (bayer == 1) { *out_even = y_odd ? b : g; *out_odd = y_odd ? g : r; }
    else if (bayer == 2) { *out_even = y_odd ? r : g; *out_odd = y_odd ? g : b; }
    else { *out_even = y_odd ? g : b; *out_odd = y_odd ? r : g; }
}

static void mosaic_row_noiseless_scalar(
    const float* pe, const float* po, uint8_t* dst, int32_t x_start, int32_t width,
    int32_t bps, int32_t max_code, double r2e, double fw, double e2a, double bl
) {
    for (int32_t x = x_start; x < width; x += 2) {
        double l0 = (double)pe[x], l1 = (double)po[x + 1];
        double e0 = (isfinite(l0) && l0 > 0.0) ? (l0 * r2e) : 0.0;
        double e1 = (isfinite(l1) && l1 > 0.0) ? (l1 * r2e) : 0.0;
        if (e0 > fw) e0 = fw;
        if (e1 > fw) e1 = fw;
        int32_t s0 = clamp_i32((int32_t)floor(bl + e0 * e2a + 0.5), 0, max_code);
        int32_t s1 = clamp_i32((int32_t)floor(bl + e1 * e2a + 0.5), 0, max_code);
        if (bps == 1) {
            dst[x] = (uint8_t)s0; dst[x + 1] = (uint8_t)s1;
        } else {
            uint8_t* p = dst + (size_t)x * 2u;
            p[0] = (uint8_t)(s0 & 0xFF); p[1] = (uint8_t)((s0 >> 8) & 0xFF);
            p[2] = (uint8_t)(s1 & 0xFF); p[3] = (uint8_t)((s1 >> 8) & 0xFF);
        }
    }
}

#if FUJI_X86_64
FUJI_SSE41_TARGET
static void mosaic_row_noiseless_sse41(
    const float* pe, const float* po, uint8_t* dst, int32_t width,
    int32_t bps, int32_t max_code, double r2e, double fw, double e2a, double bl
) {
    const __m128d vzero = _mm_setzero_pd(), vinf = _mm_set1_pd(INFINITY);
    const __m128d vr2e = _mm_set1_pd(r2e), vfw = _mm_set1_pd(fw);
    const __m128d ve2a = _mm_set1_pd(e2a), vblh = _mm_set1_pd(bl + 0.5);
    const __m128i izero = _mm_setzero_si128(), imax = _mm_set1_epi32(max_code);
    int32_t x = 0;
    for (; x + 4 <= width; x += 4) {
        __m128 f4 = _mm_blend_ps(_mm_loadu_ps(pe + x), _mm_loadu_ps(po + x), 0xA);
        __m128d d0 = _mm_cvtps_pd(f4);
        __m128d d1 = _mm_cvtps_pd(_mm_movehl_ps(f4, f4));
        d0 = _mm_and_pd(d0, _mm_and_pd(_mm_cmpgt_pd(d0, vzero), _mm_cmplt_pd(d0, vinf)));
        d1 = _mm_and_pd(d1, _mm_and_pd(_mm_cmpgt_pd(d1, vzero), _mm_cmplt_pd(d1, vinf)));
        d0 = _mm_add_pd(vblh, _mm_mul_pd(_mm_min_pd(_mm_mul_pd(d0, vr2e), vfw), ve2a));
        d1 = _mm_add_pd(vblh, _mm_mul_pd(_mm_min_pd(_mm_mul_pd(d1, vr2e), vfw), ve2a));
        __m128i i4 = _mm_unpacklo_epi64(_mm_cvttpd_epi32(d0), _mm_cvttpd_epi32(d1));
        i4 = _mm_max_epi32(izero, _mm_min_epi32(imax, i4));
        int32_t s[4];
        _mm_storeu_si128((__m128i*)s, i4);
        if (bps == 1) {
            dst[x] = (uint8_t)s[0]; dst[x + 1] = (uint8_t)s[1]; dst[x + 2] = (uint8_t)s[2]; dst[x + 3] = (uint8_t)s[3];
        } else {
            uint8_t* p = dst + (size_t)x * 2u;
            for (int k = 0; k < 4; ++k) { p[k * 2] = (uint8_t)(s[k] & 0xFF); p[k * 2 + 1] = (uint8_t)((s[k] >> 8) & 0xFF); }
        }
    }
    if (x < width) mosaic_row_noiseless_scalar(pe, po, dst, x, width, bps, max_code, r2e, fw, e2a, bl);
}

FUJI_AVX2_TARGET
static void mosaic_row_noiseless_avx2(
    const float* pe, const float* po, uint8_t* dst, int32_t width,
    int32_t bps, int32_t max_code, double r2e, double fw, double e2a, double bl
) {
    const __m256d vzero = _mm256_setzero_pd(), vinf = _mm256_set1_pd(INFINITY);
    const __m256d vr2e = _mm256_set1_pd(r2e), vfw = _mm256_set1_pd(fw);
    const __m256d ve2a = _mm256_set1_pd(e2a), vblh = _mm256_set1_pd(bl + 0.5);
    const __m128i izero = _mm_setzero_si128(), imax = _mm_set1_epi32(max_code);
    int32_t x = 0;
    for (; x + 8 <= width; x += 8) {
        __m256 f8 = _mm256_blend_ps(_mm256_loadu_ps(pe + x), _mm256_loadu_ps(po + x), 0xAA);
        __m256d d0 = _mm256_cvtps_pd(_mm256_castps256_ps128(f8));
        __m256d d1 = _mm256_cvtps_pd(_mm256_extractf128_ps(f8, 1));
        d0 = _mm256_and_pd(d0, _mm256_and_pd(_mm256_cmp_pd(d0, vzero, _CMP_GT_OQ), _mm256_cmp_pd(d0, vinf, _CMP_LT_OQ)));
        d1 = _mm256_and_pd(d1, _mm256_and_pd(_mm256_cmp_pd(d1, vzero, _CMP_GT_OQ), _mm256_cmp_pd(d1, vinf, _CMP_LT_OQ)));
        d0 = _mm256_fmadd_pd(_mm256_min_pd(_mm256_mul_pd(d0, vr2e), vfw), ve2a, vblh);
        d1 = _mm256_fmadd_pd(_mm256_min_pd(_mm256_mul_pd(d1, vr2e), vfw), ve2a, vblh);
        __m128i lo = _mm_max_epi32(izero, _mm_min_epi32(imax, _mm256_cvttpd_epi32(d0)));
        __m128i hi = _mm_max_epi32(izero, _mm_min_epi32(imax, _mm256_cvttpd_epi32(d1)));
        if (bps == 1) {
            __m128i p16 = _mm_packus_epi32(lo, hi);
            __m128i p8  = _mm_packus_epi16(p16, p16);
            _mm_storel_epi64((__m128i*)(dst + x), p8);
        } else {
            __m128i p16 = _mm_packus_epi32(lo, hi);
            _mm_storeu_si128((__m128i*)(dst + (size_t)x * 2u), p16);
        }
    }
    if (x < width) mosaic_row_noiseless_scalar(pe, po, dst, x, width, bps, max_code, r2e, fw, e2a, bl);
}
#endif

typedef struct {
    const float* red; const float* green; const float* blue;
    uint8_t* dst;
    int32_t width, height, bayer, bps, max_code, enable_noise;
    uint64_t seed_frame_key;
    double r2e, fw, e2a, rn_scale, bl;
    int simd_level, has_sse41;
} mosaic_mt_ctx;

static void mosaic_mt_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    const mosaic_mt_ctx* c = (const mosaic_mt_ctx*)vctx;
    int32_t y0 = (int32_t)(((int64_t)task_idx * c->height) / num_tasks);
    int32_t y1 = (int32_t)(((int64_t)(task_idx + 1) * c->height) / num_tasks);
    if (task_idx > 0) y0 &= ~1;
    if (task_idx + 1 < num_tasks) y1 &= ~1;
    if (y0 >= y1) return;
    const int32_t w = c->width, bps = c->bps, max_code = c->max_code;
    const double r2e = c->r2e, fw = c->fw, e2a = c->e2a, rn = c->rn_scale, bl = c->bl;

    if (!c->enable_noise) {
        for (int32_t y = y0; y < y1; ++y) {
            const float *pe, *po;
            mosaic_select_planes(c->red + (size_t)y * w, c->green + (size_t)y * w, c->blue + (size_t)y * w, c->bayer, y & 1, &pe, &po);
            uint8_t* row_dst = c->dst + (size_t)y * (size_t)w * (size_t)bps;
#if FUJI_X86_64
            if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
                mosaic_row_noiseless_avx2(pe, po, row_dst, w, bps, max_code, r2e, fw, e2a, bl);
            } else if (c->has_sse41) {
                mosaic_row_noiseless_sse41(pe, po, row_dst, w, bps, max_code, r2e, fw, e2a, bl);
            } else
#endif
            {
                mosaic_row_noiseless_scalar(pe, po, row_dst, 0, w, bps, max_code, r2e, fw, e2a, bl);
            }
        }
        return;
    }

    const double inv_2p53 = 1.0 / 9007199254740992.0;
    const double two_pi = 6.28318530717958647692;
    const uint64_t mix1 = 0xBF58476D1CE4E5B9ULL;
    const uint64_t sfk = c->seed_frame_key;
    int32_t idx = y0 * w;
    size_t out_pos = (size_t)idx * (size_t)bps;
    for (int32_t y = y0; y < y1; ++y) {
        const float *pe, *po;
        mosaic_select_planes(c->red, c->green, c->blue, c->bayer, y & 1, &pe, &po);
        for (int32_t x = 0; x < w; ++x, ++idx) {
            double lin = (double)((x & 1) ? po[idx] : pe[idx]);
            double exp_e = (isfinite(lin) && lin > 0.0) ? (lin * r2e) : 0.0;
            uint64_t bkey = mosaic_splitmix64(sfk ^ ((uint64_t)(int64_t)idx * mix1));
            double u1 = ((double)(mosaic_splitmix64(bkey) >> 11) + 0.5) * inv_2p53;
            double u2 = (double)(mosaic_splitmix64(bkey + 1ULL) >> 11) * inv_2p53;
            double rad = sqrt(-2.0 * log(u1));
            double th  = two_pi * u2;
            double z_shot = rad * cos(th);
            double z_read = rad * sin(th);
            double raw_e = (exp_e <= 0.0) ? 0.0 :
                           (exp_e < 20.0 ? mosaic_exact_poisson(exp_e, bkey + 2ULL) :
                            fmax(0.0, exp_e + z_shot * sqrt(exp_e)));
            double cl_e = (raw_e < fw) ? raw_e : fw;
            double adu = bl + cl_e * e2a + z_read * rn;
            int32_t s = clamp_i32((int32_t)floor(adu + 0.5), 0, max_code);
            if (bps == 1) {
                c->dst[out_pos++] = (uint8_t)s;
            } else {
                c->dst[out_pos++] = (uint8_t)(s & 0xFF);
                c->dst[out_pos++] = (uint8_t)((s >> 8) & 0xFF);
            }
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_mosaic_readout_mt(
    const float* red, const float* green, const float* blue, uint8_t* dst,
    int32_t width, int32_t height, int32_t bayer_pattern, int32_t bytes_per_sample,
    int32_t max_code, int32_t enable_noise, uint64_t seed_frame_key,
    double rad_to_electrons, double full_well, double electron_to_adu,
    double read_noise_adu_scale, double black_level, int32_t threads
) {
    if (!red || !green || !blue || !dst || width < 2 || height < 2 || (width & 1) != 0 || (height & 1) != 0) return -1;
    if (bayer_pattern < 0 || bayer_pattern > 3 || (bytes_per_sample != 1 && bytes_per_sample != 2)) return -2;
    mosaic_mt_ctx ctx = {
        red, green, blue, dst, width, height, bayer_pattern, bytes_per_sample, max_code,
        enable_noise ? 1 : 0, seed_frame_key, rad_to_electrons, full_well, electron_to_adu,
        read_noise_adu_scale, black_level, get_simd_level(), get_has_sse41()
    };
    int32_t ntasks = ((int64_t)width * (int64_t)height >= 16384 && height >= 16) ? resolve_threads_heavy(threads, height, 8) : 1;
    pool_parallel_run(ntasks, mosaic_mt_worker, &ctx);
    return 0;
}

/* ========================================================================= */
/* 14. Wave 3: Fused Face Detector Steps 1-3 (Native Integrals + Haar Scan)  */
/* ========================================================================= */

static inline double face_box_fast(const double* t, int32_t iw, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    int32_t area = (x1 - x0) * (y1 - y0);
    if (area <= 0) return 0.0;
    int32_t r0 = y0 * iw, r1 = y1 * iw;
    return (t[r1 + x1] - t[r0 + x1] - t[r1 + x0] + t[r0 + x0]) / (double)area;
}

static inline double face_box_clamped(const double* t, int32_t iw, int32_t dw, int32_t dh, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    int32_t ax = clamp_i32(x0, 0, dw), ay = clamp_i32(y0, 0, dh);
    int32_t bx = clamp_i32(x1, ax, dw), by = clamp_i32(y1, ay, dh);
    int32_t area = (bx - ax) * (by - ay);
    if (area <= 0) return 0.0;
    int32_t r0 = ay * iw, r1 = by * iw;
    return (t[r1 + bx] - t[r0 + bx] - t[r1 + ax] + t[r0 + ax]) / (double)area;
}

static inline double face_clamp_d(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline void face_push_cand(
    float* geom, int32_t* meta, double* scores, int32_t* count, int32_t max_cands,
    float cx, float cy, float side, int32_t sidx, int32_t roll, double score
) {
    int32_t n = *count;
    if (n >= max_cands) return;
    geom[n * 3 + 0] = cx; geom[n * 3 + 1] = cy; geom[n * 3 + 2] = side;
    meta[n * 2 + 0] = sidx; meta[n * 2 + 1] = roll;
    scores[n] = score;
    *count = n + 1;
}

static double face_score_common(
    double skin_core, double skin_frame, double inv_luma,
    double eye_dip, double bridge_c, double mouth_dip, double top_c, double eye_asym
) {
    double ilc = inv_luma < 1.8 ? inv_luma : 1.8;
    double e1 = eye_dip * inv_luma;   if (e1 > 40.0) e1 = 40.0;
    double e2 = bridge_c * inv_luma;  if (e2 > 35.0) e2 = 35.0;
    double e3 = mouth_dip * inv_luma; if (e3 < 0.0) e3 = 0.0; else if (e3 > 20.0) e3 = 20.0;
    double e4 = top_c * inv_luma;     if (e4 > 25.0) e4 = 25.0;
    return skin_core * 1.8 * ilc + skin_frame * 2.0 * ilc + e1 * 4.5 + e2 * 4.0 + e3 * 2.2 + e4 * 1.0 - eye_asym * 0.45;
}

static void face_eval_portrait_dir(
    const double* iy, const double* iskin, int32_t iw, int32_t dw, int32_t dh,
    int32_t x0, int32_t y0, int32_t sc, float side_px, int32_t sidx, int32_t roll,
    double r_skin_core, double r_frame, double r_luma, double r_inv_luma, double r_skin_min_sub,
    int32_t fx0, int32_t fx1, int32_t fy0, int32_t fy1,
    int32_t ex0, int32_t ex1, int32_t ey0, int32_t ey1,
    int32_t cx0, int32_t cx1, int32_t cy0, int32_t cy1,
    int32_t o42, int32_t o43, int32_t o57, int32_t o58,
    int32_t mx0, int32_t my0, int32_t mx1, int32_t my1,
    int32_t ax0, int32_t ay0, int32_t ax1, int32_t ay1,
    float* out_geom, int32_t* out_meta, double* out_scores, int32_t* cand_cnt, int32_t max_cands
) {
    double skin_fore  = face_box_fast(iskin, iw, fx0, fy0, fx1, fy1);
    double skin_eyes  = face_box_fast(iskin, iw, ex0, ey0, ex1, ey1);
    double skin_cheek = face_box_fast(iskin, iw, cx0, cy0, cx1, cy1);
    double y_fore     = face_box_fast(iy, iw, fx0, fy0, fx1, fy1);
    if (!((skin_fore >= r_skin_min_sub || (y_fore >= 225.0 && skin_fore >= 10.0)) &&
          skin_eyes >= 24.0 * r_luma && skin_cheek >= r_skin_min_sub)) return;
    double y_eyes   = face_box_fast(iy, iw, ex0, ey0, ex1, ey1);
    double y_cheek  = face_box_fast(iy, iw, cx0, cy0, cx1, cy1);
    double eye_dip  = (y_fore < y_cheek ? y_fore : y_cheek) - y_eyes;
    double y_ea     = face_box_fast(iy, iw, ex0, ey0, ex1, y0 + o42);
    double y_br     = face_box_fast(iy, iw, ex0, y0 + o43, ex1, y0 + o57);
    double y_eb     = face_box_fast(iy, iw, ex0, y0 + o58, ex1, ey1);
    double br_c     = y_br - (y_ea + y_eb) * 0.5;
    double br_min_c = y_br - (y_ea > y_eb ? y_ea : y_eb);
    double eye_asym = fabs(y_ea - y_eb);
    double y_mouth  = face_box_fast(iy, iw, mx0, my0, mx1, my1);
    double m_dip    = y_cheek - y_mouth;
    double y_above  = face_box_clamped(iy, iw, dw, dh, ax0, ay0, ax1, ay1);
    double top_c    = y_fore - y_above; if (top_c < 0.0) top_c = 0.0;
    if (eye_dip >= 6.5 * r_luma && br_c >= 4.5 * r_luma &&
        (br_min_c >= 0.0 || br_c >= 10.0 * r_luma) &&
        eye_asym <= 46.0 && m_dip >= -1.0 * r_luma && top_c >= 8.0 * r_luma) {
        double score = face_score_common(r_skin_core, r_frame, r_inv_luma, eye_dip, br_c, m_dip, top_c, eye_asym);
        if (score >= 280.0) {
            face_push_cand(out_geom, out_meta, out_scores, cand_cnt, max_cands,
                           ((float)x0 + (float)sc * 0.5f) * 4.0f, ((float)y0 + (float)sc * 0.5f) * 4.0f,
                           side_px, sidx, roll, score);
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_face_detect_candidates_yyuv422(
    const uint8_t* frame, int32_t frame_len, int32_t width, int32_t height, int32_t stride_bytes,
    const float* skin_norm_lut, const float* skin_high_lut, const float* luma_w_lut,
    const int32_t* half_size_q7, int32_t scale_count, int32_t scale_enable_mask,
    int32_t* out_active_bounds, float* out_cand_geom, int32_t* out_cand_meta, double* out_cand_scores,
    int32_t max_candidates
) {
    if (!frame || !skin_norm_lut || !skin_high_lut || !luma_w_lut || !half_size_q7 ||
        !out_active_bounds || !out_cand_geom || !out_cand_meta || !out_cand_scores) return -1;
    if (width < 64 || height < 64 || stride_bytes < width * 2 || frame_len <= 0 || scale_count <= 0 || max_candidates <= 0) return -2;

    int32_t max_rows = frame_len / stride_bytes;
    if (height < max_rows) max_rows = height;
    if (max_rows < 64) return 0;
    const int32_t dw = width / 4, dh = max_rows / 4;
    if (dw < 16 || dh < 16) return 0;
    const int32_t iw = dw + 1, ih = dh + 1;
    const size_t ncells = (size_t)iw * (size_t)ih;
    double* buf = (double*)malloc(ncells * 3u * sizeof(double));
    if (!buf) return -3;
    double* iy = buf;
    double* iy2 = buf + ncells;
    double* iskin = buf + ncells * 2u;

    int32_t rc = fuji_isp_face_integrals_yyuv422(
        frame, frame_len, width, height, stride_bytes,
        skin_norm_lut, skin_high_lut, luma_w_lut, iy, iy2, iskin, out_active_bounds
    );
    if (rc <= 0) { free(buf); return rc; }

    const int32_t active_top_cell = out_active_bounds[0] / 4;
    const int32_t active_bot_cell = out_active_bounds[1] / 4;
    int32_t cand_cnt = 0;

    for (int32_t sidx = 0; sidx < scale_count; ++sidx) {
        if ((scale_enable_mask & (1 << sidx)) == 0) continue;
        const float side_px = ((float)half_size_q7[sidx] * 2.0f) / 128.0f;
        const int32_t sc = (int32_t)floor((double)(side_px / 4.0f) + 0.5);
        if (sc < 12 || sc > (active_bot_cell - active_top_cell) - 2 || sc > dw - 2) continue;
        const int32_t step = (sc / 9 > 2) ? (sc / 9) : 2;
        const int32_t pad  = ((int32_t)(sc * 0.18) > 2) ? (int32_t)(sc * 0.18) : 2;
        const int32_t o08 = ((int32_t)(sc * 0.08) > 1) ? (int32_t)(sc * 0.08) : 1;
        const int32_t o10 = ((int32_t)(sc * 0.10) > 1) ? (int32_t)(sc * 0.10) : 1;
        const int32_t o16 = (int32_t)(sc * 0.16), o18 = (int32_t)(sc * 0.18), o20 = (int32_t)(sc * 0.20);
        const int32_t o22 = (int32_t)(sc * 0.22), o24 = (int32_t)(sc * 0.24), o28 = (int32_t)(sc * 0.28);
        const int32_t o30 = (int32_t)(sc * 0.30), o33 = (int32_t)(sc * 0.33), o34 = (int32_t)(sc * 0.34);
        const int32_t o42 = (int32_t)(sc * 0.42), o43 = (int32_t)(sc * 0.43), o46 = (int32_t)(sc * 0.46);
        const int32_t o47 = (int32_t)(sc * 0.47), o53 = (int32_t)(sc * 0.53), o54 = (int32_t)(sc * 0.54);
        const int32_t o57 = (int32_t)(sc * 0.57), o58 = (int32_t)(sc * 0.58), o66 = (int32_t)(sc * 0.66);
        const int32_t o67 = (int32_t)(sc * 0.67), o70 = (int32_t)(sc * 0.70), o72 = (int32_t)(sc * 0.72);
        const int32_t o76 = (int32_t)(sc * 0.76), o78 = (int32_t)(sc * 0.78), o80 = (int32_t)(sc * 0.80);
        const int32_t o82 = (int32_t)(sc * 0.82), o84 = (int32_t)(sc * 0.84), o90 = (int32_t)(sc * 0.90), o92 = (int32_t)(sc * 0.92);
        const int32_t core_area = (o78 - o22) * (o84 - o16);
        if (core_area <= 0) continue;
        const double inv_core = 1.0 / (double)core_area;
        const double core_thr = 18.0 * (double)core_area;
        const double rot_thr  = 18.0 * (double)((o84 - o16) * (o78 - o22));

        for (int32_t y0 = active_top_cell + 1; y0 + sc <= active_bot_cell - 1; y0 += step) {
            const int32_t cr0 = (y0 + o16) * iw, cr1 = (y0 + o84) * iw;
            const int32_t rr0 = (y0 + o22) * iw, rr1 = (y0 + o78) * iw;
            for (int32_t x0 = 0; x0 + sc <= dw; x0 += step) {
                const int32_t cx0 = x0 + o22, cx1 = x0 + o78, rx0 = x0 + o16, rx1 = x0 + o84;
                const double sc_sum = iskin[cr1 + cx1] - iskin[cr0 + cx1] - iskin[cr1 + cx0] + iskin[cr0 + cx0];
                const double pr_sum = (sc_sum >= core_thr) ? -1.0 : (iskin[rr1 + rx1] - iskin[rr0 + rx1] - iskin[rr1 + rx0] + iskin[rr0 + rx0]);
                if (sc_sum < core_thr && pr_sum < rot_thr) continue;

                const int32_t cy0 = y0 + o16, cy1 = y0 + o84, ry0 = y0 + o22, ry1 = y0 + o78;
                if (sc_sum >= core_thr) {
                    const double skin_core = sc_sum * inv_core;
                    const int32_t top_y0 = (y0 - pad > active_top_cell) ? (y0 - pad) : active_top_cell;
                    const int32_t lft_x0 = (x0 - pad > 0) ? (x0 - pad) : 0;
                    const int32_t rgt_x1 = (x0 + sc + pad < dw) ? (x0 + sc + pad) : dw;
                    const double s_top = face_box_clamped(iskin, iw, dw, dh, cx0, top_y0, cx1, y0 + o08);
                    const double s_lft = face_box_clamped(iskin, iw, dw, dh, lft_x0, cy0, x0 + o10, cy1);
                    const double s_rgt = face_box_clamped(iskin, iw, dw, dh, x0 + o90, cy0, rgt_x1, cy1);
                    const double s_frm = skin_core - (s_top + s_lft + s_rgt) / 3.0;
                    const double f_flr = (skin_core * 0.48 < 20.0) ? (skin_core * 0.48) : 20.0;
                    const double s_flr = (skin_core * 0.34 < 14.0) ? (skin_core * 0.34) : 14.0;
                    if (s_frm >= f_flr && s_top <= skin_core - s_flr && s_lft <= skin_core - s_flr && s_rgt <= skin_core - s_flr) {
                        const int32_t fx0 = x0 + o24, fx1 = x0 + o76, fy0 = y0 + o10, fy1 = y0 + o28;
                        const int32_t ex0 = x0 + o18, ex1 = x0 + o82, ey0 = y0 + o28, ey1 = y0 + o46;
                        const int32_t kx0 = x0 + o22, kx1 = x0 + o78, ky0 = y0 + o47, ky1 = y0 + o66;
                        const double s_fore = face_box_fast(iskin, iw, fx0, fy0, fx1, fy1);
                        const double s_eyes = face_box_fast(iskin, iw, ex0, ey0, ex1, ey1);
                        const double s_chk  = face_box_fast(iskin, iw, kx0, ky0, kx1, ky1);
                        const double my  = face_box_fast(iy, iw, cx0, cy0, cx1, cy1);
                        const double my2 = face_box_fast(iy2, iw, cx0, cy0, cx1, cy1);
                        const double diff_y = my2 - my * my;
                        const double std_y = sqrt(diff_y > 0.0 ? diff_y : 0.0);
                        const double y_fore = face_box_fast(iy, iw, fx0, fy0, fx1, fy1);
                        const double ls = face_clamp_d(my / 68.0, 0.32, 1.0);
                        const double s_sub = 30.0 * ls;
                        if (skin_core >= 35.0 * ls && (s_fore >= s_sub || (y_fore >= 225.0 && s_fore >= 10.0)) &&
                            s_eyes >= 24.0 * ls && s_chk >= s_sub &&
                            my >= 20.0 && my <= 248.0 && std_y >= 9.0 * ls && std_y <= 92.0) {
                            const double y_eyes = face_box_fast(iy, iw, ex0, ey0, ex1, ey1);
                            const double y_chk  = face_box_fast(iy, iw, kx0, ky0, kx1, ky1);
                            const double e_dip  = (y_fore < y_chk ? y_fore : y_chk) - y_eyes;
                            const double y_le   = face_box_fast(iy, iw, ex0, ey0, x0 + o42, ey1);
                            const double y_br   = face_box_fast(iy, iw, x0 + o43, ey0, x0 + o57, ey1);
                            const double y_re   = face_box_fast(iy, iw, x0 + o58, ey0, ex1, ey1);
                            const double br_c   = y_br - (y_le + y_re) * 0.5;
                            const double br_mc  = y_br - (y_le > y_re ? y_le : y_re);
                            const double e_asym = fabs(y_le - y_re);
                            const double y_mth  = face_box_fast(iy, iw, x0 + o30, y0 + o67, x0 + o70, y0 + o80);
                            const double m_dip  = y_chk - y_mth;
                            const double y_abv  = face_box_clamped(iy, iw, dw, dh, cx0, top_y0, cx1, y0 + o08);
                            const double top_c  = (y_fore > y_abv) ? (y_fore - y_abv) : 0.0;
                            if (e_dip >= 6.5 * ls && br_c >= 4.5 * ls && (br_mc >= 0.0 || br_c >= 10.0 * ls) &&
                                e_asym <= 46.0 && m_dip >= -1.0 * ls && top_c >= 8.0 * ls) {
                                double score = face_score_common(skin_core, s_frm, 1.0 / ls, e_dip, br_c, m_dip, top_c, e_asym);
                                if (score >= 280.0) {
                                    face_push_cand(out_cand_geom, out_cand_meta, out_cand_scores, &cand_cnt, max_candidates,
                                                   ((float)x0 + (float)sc * 0.5f) * 4.0f, ((float)y0 + (float)sc * 0.5f) * 4.0f,
                                                   side_px, sidx, 0, score);
                                }
                            }
                        }
                    }
                }

                const double rs_sum = (pr_sum >= 0.0) ? pr_sum : (iskin[rr1 + rx1] - iskin[rr0 + rx1] - iskin[rr1 + rx0] + iskin[rr0 + rx0]);
                if (rs_sum >= rot_thr) {
                    const double r_sc = rs_sum * inv_core;
                    const int32_t rt_y0 = (y0 - pad > active_top_cell) ? (y0 - pad) : active_top_cell;
                    const int32_t rb_y1 = (y0 + sc + pad < active_bot_cell) ? (y0 + sc + pad) : active_bot_cell;
                    const double r_st = face_box_clamped(iskin, iw, dw, dh, rx0, rt_y0, rx1, y0 + o10);
                    const double r_sb = face_box_clamped(iskin, iw, dw, dh, rx0, y0 + o90, rx1, rb_y1);
                    const double r_sflr = (r_sc * 0.34 < 14.0) ? (r_sc * 0.34) : 14.0;
                    if (r_st <= r_sc - r_sflr && r_sb <= r_sc - r_sflr) {
                        const double r_fflr = (r_sc * 0.48 < 20.0) ? (r_sc * 0.48) : 20.0;
                        const double r_my  = face_box_fast(iy, iw, rx0, ry0, rx1, ry1);
                        const double r_my2 = face_box_fast(iy2, iw, rx0, ry0, rx1, ry1);
                        const double r_dy  = r_my2 - r_my * r_my;
                        const double r_std = sqrt(r_dy > 0.0 ? r_dy : 0.0);
                        const double r_ls  = face_clamp_d(r_my / 68.0, 0.32, 1.0);
                        if (r_sc >= 35.0 * r_ls && r_my >= 20.0 && r_my <= 248.0 && r_std >= 9.0 * r_ls && r_std <= 92.0) {
                            const double r_ils = 1.0 / r_ls, r_sub = 30.0 * r_ls;
                            const int32_t cw_x1 = (x0 + sc + pad < dw) ? (x0 + sc + pad) : dw;
                            const double r_hcw = face_box_clamped(iskin, iw, dw, dh, x0 + o92, ry0, cw_x1, ry1);
                            const double r_fcw = r_sc - (r_hcw + r_st + r_sb) / 3.0;
                            if (r_fcw >= r_fflr && r_hcw <= r_sc - r_sflr) {
                                face_eval_portrait_dir(iy, iskin, iw, dw, dh, x0, y0, sc, side_px, sidx, 3,
                                    r_sc, r_fcw, r_ls, r_ils, r_sub,
                                    x0 + o72, x0 + o90, y0 + o24, y0 + o76, x0 + o54, x0 + o72, y0 + o18, y0 + o82,
                                    x0 + o34, x0 + o53, y0 + o22, y0 + o78, o42, o43, o57, o58,
                                    x0 + o20, y0 + o30, x0 + o33, y0 + o70, x0 + o92, ry0, cw_x1, ry1,
                                    out_cand_geom, out_cand_meta, out_cand_scores, &cand_cnt, max_candidates);
                            }
                            const int32_t ccw_x0 = (x0 - pad > 0) ? (x0 - pad) : 0;
                            const double r_hccw = face_box_clamped(iskin, iw, dw, dh, ccw_x0, ry0, x0 + o08, ry1);
                            const double r_fccw = r_sc - (r_hccw + r_st + r_sb) / 3.0;
                            if (r_fccw >= r_fflr && r_hccw <= r_sc - r_sflr) {
                                face_eval_portrait_dir(iy, iskin, iw, dw, dh, x0, y0, sc, side_px, sidx, 9,
                                    r_sc, r_fccw, r_ls, r_ils, r_sub,
                                    x0 + o10, x0 + o28, y0 + o24, y0 + o76, x0 + o28, x0 + o46, y0 + o18, y0 + o82,
                                    x0 + o47, x0 + o66, y0 + o22, y0 + o78, o42, o43, o57, o58,
                                    x0 + o67, y0 + o30, x0 + o80, y0 + o70, ccw_x0, ry0, x0 + o08, ry1,
                                    out_cand_geom, out_cand_meta, out_cand_scores, &cand_cnt, max_candidates);
                            }
                        }
                    }
                }
            }
        }
    }
    free(buf);
    return cand_cnt;
}

/* ========================================================================= */
/* 15. Wave 4: Shaped / Sparse Pupil-Mask Depth Bokeh (AVX-512/AVX2/Scalar)  */
/* ========================================================================= */

typedef struct {
    const float *in_r, *in_g, *in_b, *depth, *coc_map;
    const int32_t *bin_starts, *bin_counts, *bin_rads;
    int32_t num_bins;
    const int32_t *tap_off, *tap_dx, *tap_dy;
    const float *tap_dist, *tap_w;
    int32_t width, height;
    float scale_r, scale_g, scale_b, max_r;
    float min_bokeh_radius, cats_eye_eff;
    int32_t is_loca;
    float *out_r, *out_g, *out_b;
    int32_t is_rgb;
    int simd_level;
    int32_t next_row;
} sparse_bokeh_ctx;

static inline void sparse_bokeh_eval_interior_scalar(
    const sparse_bokeh_ctx* c, const float* p_r, const float* p_g, const float* p_b, int rgb,
    int32_t center_idx, float center_depth, float coc_scale, float max_r, int is_loca,
    int32_t t_start, int32_t t_cnt, int has_cats, float csx, float csy,
    float outer_lim, float outer_lim_sq, float cat_inner_sq,
    float* sr, float* sg, float* sb, float* sw
) {
    const int32_t* toff = c->tap_off + t_start;
    const float* tdist  = c->tap_dist + t_start;
    const float* tw     = c->tap_w + t_start;
    float ar = 0.0f, ag = 0.0f, ab = 0.0f, aw = 0.0f;
    if (!has_cats) {
        for (int32_t k = 0; k < t_cnt; ++k) {
            int32_t nidx = center_idx + toff[k];
            float nd = c->depth[nidx];
            if (nd > 0.0f) {
                float ncoc = is_loca ? c->coc_map[nidx] * coc_scale : c->coc_map[nidx];
                if (is_loca && ncoc > max_r) ncoc = max_r;
                if (nd >= center_depth || ncoc + 0.5f >= tdist[k]) {
                    float w = tw[k];
                    ar += p_r[nidx] * w;
                    if (rgb) { ag += p_g[nidx] * w; ab += p_b[nidx] * w; }
                    aw += w;
                }
            }
        }
    } else {
        const int32_t* tdx = c->tap_dx + t_start;
        const int32_t* tdy = c->tap_dy + t_start;
        for (int32_t k = 0; k < t_cnt; ++k) {
            float cdx = (float)tdx[k] + csx;
            float cdy = (float)tdy[k] + csy;
            float cdsq = cdx * cdx + cdy * cdy;
            if (cdsq < outer_lim_sq) {
                int32_t nidx = center_idx + toff[k];
                float nd = c->depth[nidx];
                if (nd > 0.0f) {
                    float ncoc = is_loca ? c->coc_map[nidx] * coc_scale : c->coc_map[nidx];
                    if (is_loca && ncoc > max_r) ncoc = max_r;
                    if (nd >= center_depth || ncoc + 0.5f >= tdist[k]) {
                        float w = tw[k];
                        if (cdsq > cat_inner_sq) {
                            float cw = outer_lim - sqrtf(cdsq);
                            if (cw <= 0.0f) continue;
                            if (cw < 1.0f) w *= cw;
                        }
                        ar += p_r[nidx] * w;
                        if (rgb) { ag += p_g[nidx] * w; ab += p_b[nidx] * w; }
                        aw += w;
                    }
                }
            }
        }
    }
    *sr = ar; *sg = ag; *sb = ab; *sw = aw;
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void sparse_bokeh_eval_interior_avx2(
    const sparse_bokeh_ctx* c, const float* p_r, const float* p_g, const float* p_b, int rgb,
    int32_t center_idx, float center_depth, float coc_scale, float max_r, int is_loca,
    int32_t t_start, int32_t t_cnt, int has_cats, float csx, float csy,
    float outer_lim, float outer_lim_sq, float cat_inner_sq,
    float* sr, float* sg, float* sb, float* sw
) {
    const int32_t* toff = c->tap_off + t_start;
    const int32_t* tdx  = c->tap_dx + t_start;
    const int32_t* tdy  = c->tap_dy + t_start;
    const float* tdist  = c->tap_dist + t_start;
    const float* tw     = c->tap_w + t_start;
    const __m256i vcidx = _mm256_set1_epi32(center_idx);
    const __m256 vzero  = _mm256_setzero_ps();
    const __m256 vone   = _mm256_set1_ps(1.0f);
    const __m256 vhalf  = _mm256_set1_ps(0.5f);
    const __m256 vcd    = _mm256_set1_ps(center_depth);
    const __m256 vscale = _mm256_set1_ps(coc_scale);
    const __m256 vmaxr  = _mm256_set1_ps(max_r);
    const __m256 vcsx   = _mm256_set1_ps(csx);
    const __m256 vcsy   = _mm256_set1_ps(csy);
    const __m256 volim  = _mm256_set1_ps(outer_lim);
    const __m256 volsq  = _mm256_set1_ps(outer_lim_sq);
    const __m256 vcinsq = _mm256_set1_ps(cat_inner_sq);

    __m256 vr = vzero, vg = vzero, vb = vzero, vw = vzero;
    int32_t k = 0;
    for (; k + 8 <= t_cnt; k += 8) {
        __m256i voff = _mm256_add_epi32(vcidx, _mm256_loadu_si256((const __m256i*)(toff + k)));
        __m256 vw_k  = _mm256_loadu_ps(tw + k);
        __m256 m_cat = _mm256_castsi256_ps(_mm256_set1_epi32(-1));
        if (has_cats) {
            __m256 fdx = _mm256_add_ps(_mm256_cvtepi32_ps(_mm256_loadu_si256((const __m256i*)(tdx + k))), vcsx);
            __m256 fdy = _mm256_add_ps(_mm256_cvtepi32_ps(_mm256_loadu_si256((const __m256i*)(tdy + k))), vcsy);
            __m256 cdsq = _mm256_fmadd_ps(fdx, fdx, _mm256_mul_ps(fdy, fdy));
            m_cat = _mm256_cmp_ps(cdsq, volsq, _CMP_LT_OQ);
            if (_mm256_movemask_ps(m_cat) == 0) continue;
            __m256 m_ring = _mm256_cmp_ps(cdsq, vcinsq, _CMP_GT_OQ);
            if (_mm256_movemask_ps(m_ring) != 0) {
                __m256 cw = _mm256_max_ps(vzero, _mm256_min_ps(vone, _mm256_sub_ps(volim, _mm256_sqrt_ps(cdsq))));
                vw_k = _mm256_blendv_ps(vw_k, _mm256_mul_ps(vw_k, cw), m_ring);
            }
        }
        __m256 nd   = _mm256_i32gather_ps(c->depth, voff, 4);
        __m256 ncoc = _mm256_i32gather_ps(c->coc_map, voff, 4);
        if (is_loca) ncoc = _mm256_min_ps(_mm256_mul_ps(ncoc, vscale), vmaxr);
        __m256 td   = _mm256_loadu_ps(tdist + k);
        __m256 m_pos = _mm256_cmp_ps(nd, vzero, _CMP_GT_OQ);
        __m256 m_dep = _mm256_or_ps(_mm256_cmp_ps(nd, vcd, _CMP_GE_OQ), _mm256_cmp_ps(_mm256_add_ps(ncoc, vhalf), td, _CMP_GE_OQ));
        __m256 mok = _mm256_and_ps(m_cat, _mm256_and_ps(m_pos, m_dep));
        __m256 w = _mm256_and_ps(vw_k, mok);
        vr = _mm256_fmadd_ps(_mm256_i32gather_ps(p_r, voff, 4), w, vr);
        if (rgb) {
            vg = _mm256_fmadd_ps(_mm256_i32gather_ps(p_g, voff, 4), w, vg);
            vb = _mm256_fmadd_ps(_mm256_i32gather_ps(p_b, voff, 4), w, vb);
        }
        vw = _mm256_add_ps(vw, w);
    }
    float tr[8], tg[8], tb[8], twa[8];
    _mm256_storeu_ps(tr, vr); _mm256_storeu_ps(twa, vw);
    float ar = (tr[0]+tr[1]+tr[2]+tr[3]) + (tr[4]+tr[5]+tr[6]+tr[7]);
    float aw = (twa[0]+twa[1]+twa[2]+twa[3]) + (twa[4]+twa[5]+twa[6]+twa[7]);
    float ag = 0.0f, ab = 0.0f;
    if (rgb) {
        _mm256_storeu_ps(tg, vg); _mm256_storeu_ps(tb, vb);
        ag = (tg[0]+tg[1]+tg[2]+tg[3]) + (tg[4]+tg[5]+tg[6]+tg[7]);
        ab = (tb[0]+tb[1]+tb[2]+tb[3]) + (tb[4]+tb[5]+tb[6]+tb[7]);
    }
    if (k < t_cnt) {
        float rr = 0.0f, rg = 0.0f, rb = 0.0f, rw = 0.0f;
        sparse_bokeh_eval_interior_scalar(c, p_r, p_g, p_b, rgb, center_idx, center_depth, coc_scale, max_r, is_loca,
                                          t_start + k, t_cnt - k, has_cats, csx, csy, outer_lim, outer_lim_sq, cat_inner_sq,
                                          &rr, &rg, &rb, &rw);
        ar += rr; ag += rg; ab += rb; aw += rw;
    }
    *sr = ar; *sg = ag; *sb = ab; *sw = aw;
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void sparse_bokeh_eval_interior_avx512(
    const sparse_bokeh_ctx* c, const float* p_r, const float* p_g, const float* p_b, int rgb,
    int32_t center_idx, float center_depth, float coc_scale, float max_r, int is_loca,
    int32_t t_start, int32_t t_cnt, int has_cats, float csx, float csy,
    float outer_lim, float outer_lim_sq, float cat_inner_sq,
    float* sr, float* sg, float* sb, float* sw
) {
    const int32_t* toff = c->tap_off + t_start;
    const int32_t* tdx  = c->tap_dx + t_start;
    const int32_t* tdy  = c->tap_dy + t_start;
    const float* tdist  = c->tap_dist + t_start;
    const float* tw     = c->tap_w + t_start;
    const __m512i vcidx = _mm512_set1_epi32(center_idx);
    const __m512 vzero  = _mm512_setzero_ps();
    const __m512 vone   = _mm512_set1_ps(1.0f);
    const __m512 vhalf  = _mm512_set1_ps(0.5f);
    const __m512 vcd    = _mm512_set1_ps(center_depth);
    const __m512 vscale = _mm512_set1_ps(coc_scale);
    const __m512 vmaxr  = _mm512_set1_ps(max_r);
    const __m512 vcsx   = _mm512_set1_ps(csx);
    const __m512 vcsy   = _mm512_set1_ps(csy);
    const __m512 volim  = _mm512_set1_ps(outer_lim);
    const __m512 volsq  = _mm512_set1_ps(outer_lim_sq);
    const __m512 vcinsq = _mm512_set1_ps(cat_inner_sq);

    __m512 vr = vzero, vg = vzero, vb = vzero, vw = vzero;
    int32_t k = 0;
    for (; k < t_cnt; k += 16) {
        const int32_t rem = t_cnt - k;
        const __mmask16 lane = (rem >= 16) ? (__mmask16)0xFFFFu : (__mmask16)((1u << rem) - 1u);
        __m512i voff = _mm512_add_epi32(vcidx, _mm512_maskz_loadu_epi32(lane, toff + k));
        __m512 vw_k  = _mm512_maskz_loadu_ps(lane, tw + k);
        __mmask16 m_cat = lane;
        if (has_cats) {
            __m512 fdx = _mm512_add_ps(_mm512_cvtepi32_ps(_mm512_maskz_loadu_epi32(lane, tdx + k)), vcsx);
            __m512 fdy = _mm512_add_ps(_mm512_cvtepi32_ps(_mm512_maskz_loadu_epi32(lane, tdy + k)), vcsy);
            __m512 cdsq = _mm512_fmadd_ps(fdx, fdx, _mm512_mul_ps(fdy, fdy));
            m_cat = _mm512_mask_cmp_ps_mask(lane, cdsq, volsq, _CMP_LT_OQ);
            if (m_cat == 0) continue;
            __mmask16 m_ring = _mm512_mask_cmp_ps_mask(m_cat, cdsq, vcinsq, _CMP_GT_OQ);
            if (m_ring != 0) {
                __m512 cw = _mm512_max_ps(vzero, _mm512_min_ps(vone, _mm512_sub_ps(volim, _mm512_sqrt_ps(cdsq))));
                vw_k = _mm512_mask_mul_ps(vw_k, m_ring, vw_k, cw);
            }
        }
        __m512 nd   = _mm512_mask_i32gather_ps(vzero, m_cat, voff, c->depth, 4);
        __m512 ncoc = _mm512_mask_i32gather_ps(vzero, m_cat, voff, c->coc_map, 4);
        if (is_loca) ncoc = _mm512_min_ps(_mm512_mul_ps(ncoc, vscale), vmaxr);
        __m512 td   = _mm512_maskz_loadu_ps(m_cat, tdist + k);
        __mmask16 m_pos = _mm512_mask_cmp_ps_mask(m_cat, nd, vzero, _CMP_GT_OQ);
        __mmask16 m_dep = _mm512_mask_cmp_ps_mask(m_pos, nd, vcd, _CMP_GE_OQ) |
                          _mm512_mask_cmp_ps_mask(m_pos, _mm512_add_ps(ncoc, vhalf), td, _CMP_GE_OQ);
        if (m_dep == 0) continue;
        __m512 w = _mm512_maskz_mov_ps(m_dep, vw_k);
        vr = _mm512_fmadd_ps(_mm512_mask_i32gather_ps(vzero, m_dep, voff, p_r, 4), w, vr);
        if (rgb) {
            vg = _mm512_fmadd_ps(_mm512_mask_i32gather_ps(vzero, m_dep, voff, p_g, 4), w, vg);
            vb = _mm512_fmadd_ps(_mm512_mask_i32gather_ps(vzero, m_dep, voff, p_b, 4), w, vb);
        }
        vw = _mm512_add_ps(vw, w);
    }
    *sr = _mm512_reduce_add_ps(vr);
    *sw = _mm512_reduce_add_ps(vw);
    if (rgb) {
        *sg = _mm512_reduce_add_ps(vg);
        *sb = _mm512_reduce_add_ps(vb);
    } else {
        *sg = 0.0f; *sb = 0.0f;
    }
}
#endif
#endif

static inline void sparse_bokeh_eval_pixel(
    const sparse_bokeh_ctx* c, const float* p_r, const float* p_g, const float* p_b, int rgb,
    int32_t x, int32_t y, int32_t center_idx, float center_depth, float r, int32_t bin,
    float coc_scale, float max_r, int is_loca, int has_cats, float cats_dir_x, float cats_dir_y,
    float* out_r, float* out_g, float* out_b
) {
    const int32_t t_start = c->bin_starts[bin];
    const int32_t t_cnt   = c->bin_counts[bin];
    if (t_cnt <= 0) {
        *out_r = p_r[center_idx];
        if (rgb) { *out_g = p_g[center_idx]; *out_b = p_b[center_idx]; }
        return;
    }
    const int32_t w = c->width, h = c->height;
    const int32_t rad = c->bin_rads[bin];
    const int interior = (x >= rad && x < w - rad && y >= rad && y < h - rad);
    const float csx = has_cats ? (cats_dir_x * r) : 0.0f;
    const float csy = has_cats ? (cats_dir_y * r) : 0.0f;
    const float outer_lim = r + 0.5f;
    const float outer_lim_sq = outer_lim * outer_lim;
    const float ci = (r - 0.5f > 0.0f) ? (r - 0.5f) : 0.0f;
    const float cat_inner_sq = ci * ci;

    float sr = 0.0f, sg = 0.0f, sb = 0.0f, sw = 0.0f;
    if (interior) {
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
        if (c->simd_level >= FUJI_ISP_SIMD_AVX512) {
            sparse_bokeh_eval_interior_avx512(c, p_r, p_g, p_b, rgb, center_idx, center_depth, coc_scale, max_r, is_loca,
                                              t_start, t_cnt, has_cats, csx, csy, outer_lim, outer_lim_sq, cat_inner_sq, &sr, &sg, &sb, &sw);
        } else
#endif
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2) {
            sparse_bokeh_eval_interior_avx2(c, p_r, p_g, p_b, rgb, center_idx, center_depth, coc_scale, max_r, is_loca,
                                            t_start, t_cnt, has_cats, csx, csy, outer_lim, outer_lim_sq, cat_inner_sq, &sr, &sg, &sb, &sw);
        } else
#endif
        {
            sparse_bokeh_eval_interior_scalar(c, p_r, p_g, p_b, rgb, center_idx, center_depth, coc_scale, max_r, is_loca,
                                              t_start, t_cnt, has_cats, csx, csy, outer_lim, outer_lim_sq, cat_inner_sq, &sr, &sg, &sb, &sw);
        }
    } else {
        const int32_t* tdx = c->tap_dx + t_start;
        const int32_t* tdy = c->tap_dy + t_start;
        const float* tdist = c->tap_dist + t_start;
        const float* tw    = c->tap_w + t_start;
        for (int32_t k = 0; k < t_cnt; ++k) {
            float w_k = tw[k];
            if (has_cats) {
                float cdx = (float)tdx[k] + csx;
                float cdy = (float)tdy[k] + csy;
                float cdsq = cdx * cdx + cdy * cdy;
                if (cdsq >= outer_lim_sq) continue;
                if (cdsq > cat_inner_sq) {
                    float cw = outer_lim - sqrtf(cdsq);
                    if (cw <= 0.0f) continue;
                    if (cw < 1.0f) w_k *= cw;
                }
            }
            int32_t nx = x + tdx[k];
            int32_t ny = y + tdy[k];
            if ((uint32_t)nx < (uint32_t)w && (uint32_t)ny < (uint32_t)h) {
                int32_t nidx = ny * w + nx;
                float nd = c->depth[nidx];
                if (nd > 0.0f) {
                    float ncoc = is_loca ? c->coc_map[nidx] * coc_scale : c->coc_map[nidx];
                    if (is_loca && ncoc > max_r) ncoc = max_r;
                    if (nd >= center_depth || ncoc + 0.5f >= tdist[k]) {
                        sr += p_r[nidx] * w_k;
                        if (rgb) { sg += p_g[nidx] * w_k; sb += p_b[nidx] * w_k; }
                        sw += w_k;
                    }
                }
            }
        }
    }
    if (sw > 0.0f) {
        const float inv_w = 1.0f / sw;
        *out_r = sr * inv_w;
        if (rgb) { *out_g = sg * inv_w; *out_b = sb * inv_w; }
    } else {
        *out_r = p_r[center_idx];
        if (rgb) { *out_g = p_g[center_idx]; *out_b = p_b[center_idx]; }
    }
}

static void sparse_bokeh_mt_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    (void)task_idx;
    (void)num_tasks;
    sparse_bokeh_ctx* c = (sparse_bokeh_ctx*)vctx;
    const int32_t w = c->width, h = c->height, is_rgb = c->is_rgb, is_loca = c->is_loca;
    const int32_t max_bin = c->num_bins - 1;
    const float min_r = c->min_bokeh_radius, max_r = c->max_r;
    const float sc_r = c->scale_r, sc_g = c->scale_g, sc_b = c->scale_b;
    const double half_w = (double)(w - 1) * 0.5;
    const double half_h = (double)(h - 1) * 0.5;
    const double hd = hypot(half_w, half_h);
    const double inv_hd = 1.0 / (hd > 1.0 ? hd : 1.0);
    const double cats_eff = (double)c->cats_eye_eff;
    const int has_any_cats = (cats_eff > 1e-5) ? 1 : 0;

    for (;;) {
        const int32_t y0 = __atomic_fetch_add(&c->next_row, 4, __ATOMIC_RELAXED);
        if (y0 >= h) break;
        const int32_t y1 = (y0 + 4 < h) ? (y0 + 4) : h;
        for (int32_t y = y0; y < y1; ++y) {
            const int32_t row_off = y * w;
            const double cy_norm = ((double)y - half_h) * inv_hd;
            for (int32_t x = 0; x < w; ++x) {
                const int32_t center_idx = row_off + x;
                const float base_c = c->coc_map[center_idx];
                if (!is_loca) {
                    if (base_c < min_r) {
                        c->out_r[center_idx] = c->in_r[center_idx];
                        if (is_rgb) { c->out_g[center_idx] = c->in_g[center_idx]; c->out_b[center_idx] = c->in_b[center_idx]; }
                        continue;
                    }
                    int32_t bin = (int32_t)(base_c * 4.0f + 0.5f);
                    if (bin < 1) bin = 1; else if (bin > max_bin) bin = max_bin;
                    int has_cats = 0; float cdir_x = 0.0f, cdir_y = 0.0f;
                    if (has_any_cats) {
                        const double cx_norm = ((double)x - half_w) * inv_hd;
                        double r_norm = sqrt(cx_norm * cx_norm + cy_norm * cy_norm);
                        if (r_norm > 1.0) r_norm = 1.0;
                        if (r_norm > 0.05) {
                            has_cats = 1;
                            const double fac = cats_eff * r_norm * 0.72;
                            cdir_x = (float)((cx_norm / r_norm) * fac);
                            cdir_y = (float)((cy_norm / r_norm) * fac);
                        }
                    }
                    float orv = 0.0f, ogv = 0.0f, obv = 0.0f;
                    sparse_bokeh_eval_pixel(c, c->in_r, c->in_g, c->in_b, is_rgb, x, y, center_idx, c->depth[center_idx],
                                            base_c, bin, 1.0f, max_r, 0, has_cats, cdir_x, cdir_y, &orv, &ogv, &obv);
                    c->out_r[center_idx] = orv;
                    if (is_rgb) { c->out_g[center_idx] = ogv; c->out_b[center_idx] = obv; }
                } else {
                    float rR = base_c * sc_r; if (rR < 0.0f) rR = 0.0f; else if (rR > max_r) rR = max_r;
                    float rG = base_c * sc_g; if (rG < 0.0f) rG = 0.0f; else if (rG > max_r) rG = max_r;
                    float rB = base_c * sc_b; if (rB < 0.0f) rB = 0.0f; else if (rB > max_r) rB = max_r;
                    float rMax = rR > rG ? rR : rG; if (rB > rMax) rMax = rB;
                    if (rMax < min_r) {
                        c->out_r[center_idx] = c->in_r[center_idx];
                        c->out_g[center_idx] = c->in_g[center_idx];
                        c->out_b[center_idx] = c->in_b[center_idx];
                        continue;
                    }
                    int has_cats = 0; float cdir_x = 0.0f, cdir_y = 0.0f;
                    if (has_any_cats) {
                        const double cx_norm = ((double)x - half_w) * inv_hd;
                        double r_norm = sqrt(cx_norm * cx_norm + cy_norm * cy_norm);
                        if (r_norm > 1.0) r_norm = 1.0;
                        if (r_norm > 0.05) {
                            has_cats = 1;
                            const double fac = cats_eff * r_norm * 0.72;
                            cdir_x = (float)((cx_norm / r_norm) * fac);
                            cdir_y = (float)((cy_norm / r_norm) * fac);
                        }
                    }
                    int32_t binR = (rR >= min_r) ? clamp_i32((int32_t)(rR * 4.0f + 0.5f), 1, max_bin) : 0;
                    int32_t binG = (rG >= min_r) ? clamp_i32((int32_t)(rG * 4.0f + 0.5f), 1, max_bin) : 0;
                    int32_t binB = (rB >= min_r) ? clamp_i32((int32_t)(rB * 4.0f + 0.5f), 1, max_bin) : 0;
                    const float cd = c->depth[center_idx];
                    if (binR > 0 && binR == binG && binG == binB) {
                        float orv = 0.0f, ogv = 0.0f, obv = 0.0f;
                        sparse_bokeh_eval_pixel(c, c->in_r, c->in_g, c->in_b, 1, x, y, center_idx, cd,
                                                rG, binG, sc_g, max_r, 1, has_cats, cdir_x, cdir_y, &orv, &ogv, &obv);
                        c->out_r[center_idx] = orv; c->out_g[center_idx] = ogv; c->out_b[center_idx] = obv;
                    } else {
                        float dummy1 = 0.0f, dummy2 = 0.0f;
                        if (binR > 0) sparse_bokeh_eval_pixel(c, c->in_r, NULL, NULL, 0, x, y, center_idx, cd, rR, binR, sc_r, max_r, 1, has_cats, cdir_x, cdir_y, &c->out_r[center_idx], &dummy1, &dummy2);
                        else c->out_r[center_idx] = c->in_r[center_idx];
                        if (binG > 0) sparse_bokeh_eval_pixel(c, c->in_g, NULL, NULL, 0, x, y, center_idx, cd, rG, binG, sc_g, max_r, 1, has_cats, cdir_x, cdir_y, &c->out_g[center_idx], &dummy1, &dummy2);
                        else c->out_g[center_idx] = c->in_g[center_idx];
                        if (binB > 0) sparse_bokeh_eval_pixel(c, c->in_b, NULL, NULL, 0, x, y, center_idx, cd, rB, binB, sc_b, max_r, 1, has_cats, cdir_x, cdir_y, &c->out_b[center_idx], &dummy1, &dummy2);
                        else c->out_b[center_idx] = c->in_b[center_idx];
                    }
                }
            }
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_sparse_pupil_bokeh_f32_mt(
    const float* in_r, const float* in_g, const float* in_b,
    const float* depth, const float* coc_map,
    const int32_t* bin_starts, const int32_t* bin_counts, const int32_t* bin_rads, int32_t num_bins,
    const int32_t* tap_off, const int32_t* tap_dx, const int32_t* tap_dy,
    const float* tap_dist, const float* tap_w,
    int32_t width, int32_t height,
    float scale_r, float scale_g, float scale_b, float max_r,
    float min_bokeh_radius, float cats_eye_eff, int32_t is_loca,
    float* out_r, float* out_g, float* out_b, int32_t threads
) {
    if (!in_r || !depth || !coc_map || !bin_starts || !bin_counts || !bin_rads ||
        !tap_off || !tap_dx || !tap_dy || !tap_dist || !tap_w || !out_r ||
        num_bins < 2 || width <= 0 || height <= 0) {
        return -1;
    }
    const int32_t is_rgb = (in_g != NULL && in_b != NULL && out_g != NULL && out_b != NULL) ? 1 : 0;
    if (is_loca && !is_rgb) return -2;
    sparse_bokeh_ctx ctx;
    ctx.in_r = in_r; ctx.in_g = in_g; ctx.in_b = in_b;
    ctx.depth = depth; ctx.coc_map = coc_map;
    ctx.bin_starts = bin_starts; ctx.bin_counts = bin_counts; ctx.bin_rads = bin_rads;
    ctx.num_bins = num_bins;
    ctx.tap_off = tap_off; ctx.tap_dx = tap_dx; ctx.tap_dy = tap_dy;
    ctx.tap_dist = tap_dist; ctx.tap_w = tap_w;
    ctx.width = width; ctx.height = height;
    ctx.scale_r = scale_r; ctx.scale_g = scale_g; ctx.scale_b = scale_b; ctx.max_r = max_r;
    ctx.min_bokeh_radius = min_bokeh_radius; ctx.cats_eye_eff = cats_eye_eff;
    ctx.is_loca = is_loca ? 1 : 0;
    ctx.out_r = out_r; ctx.out_g = out_g; ctx.out_b = out_b;
    ctx.is_rgb = is_rgb;
    ctx.simd_level = get_simd_level();
    ctx.next_row = 0;
    int32_t ntasks = ((int64_t)width * (int64_t)height >= 4096 && height >= 8) ? resolve_threads_heavy(threads, height, 4) : 1;
    pool_parallel_run(ntasks, sparse_bokeh_mt_worker, &ctx);
    return 0;
}

/* ========================================================================= */
/* 16. Wave 4: Continuous Shaped Depth Bokeh + LoCA (AVX-512/AVX2/Scalar MT) */
/* ========================================================================= */

typedef struct {
    const float *in_r, *in_g, *in_b, *depth, *coc_base;
    const float *dist_lut, *poly_scale_lut, *radial_lut;
    int32_t dist_lut_radius, dist_lut_stride, radial_mod_steps;
    int32_t width, height;
    float scale_r, scale_g, scale_b, max_r, min_bokeh_radius, cats_eye_eff;
    int32_t is_loca;
    float *out_r, *out_g, *out_b;
    int simd_level;
    int32_t next_row;
} shaped_bokeh_ctx;

static inline void shaped_row_span_scalar(
    const shaped_bokeh_ctx* c, const float* p_r, const float* p_g, const float* p_b, int rgb,
    int32_t n_row, int32_t lut_row, int32_t x, int32_t x_min, int32_t x_max,
    float r, float outer_lim, float outer_lim_sq, float cat_inner_sq,
    float center_depth, float coc_scale, float max_r, int is_loca,
    int has_cats, float csx, float cdy_sq, float inv_rad_scale,
    float* sr, float* sg, float* sb, float* sw
) {
    const float* depth = c->depth + n_row;
    const float* coc   = c->coc_base + n_row;
    const float* dlut  = c->dist_lut + lut_row;
    const float* plut  = c->poly_scale_lut ? (c->poly_scale_lut + lut_row) : NULL;
    const float* rlut  = c->radial_lut;
    const int32_t rsteps = c->radial_mod_steps;
    const float* rr = p_r + n_row;
    const float* rg = rgb ? (p_g + n_row) : NULL;
    const float* rb = rgb ? (p_b + n_row) : NULL;
    float ar = *sr, ag = *sg, ab = *sb, aw = *sw;

    for (int32_t nx = x_min; nx <= x_max; ++nx) {
        float nd = depth[nx];
        if (nd <= 0.0f) continue;
        float dist = dlut[nx];
        if (nd < center_depth) {
            float ncoc = is_loca ? (coc[nx] * coc_scale) : coc[nx];
            if (is_loca && ncoc > max_r) ncoc = max_r;
            if (ncoc + 0.5f < dist) continue;
        }
        float raw_w = plut ? (r * plut[nx] + 0.5f - dist) : (outer_lim - dist);
        if (raw_w <= 0.0f) continue;
        float wf = (raw_w >= 1.0f) ? 1.0f : raw_w;
        if (has_cats) {
            float cdx = (float)(nx - x) + csx;
            float cdsq = cdx * cdx + cdy_sq;
            if (cdsq >= outer_lim_sq) continue;
            if (cdsq > cat_inner_sq) {
                float cw = outer_lim - sqrtf(cdsq);
                if (cw <= 0.0f) continue;
                if (cw < 1.0f) wf *= cw;
            }
        }
        if (rlut != NULL) {
            int32_t uidx = (int32_t)(dist * inv_rad_scale + 0.5f);
            if (uidx < 0) uidx = 0; else if (uidx > rsteps) uidx = rsteps;
            wf *= rlut[uidx];
        }
        ar += rr[nx] * wf;
        if (rgb) { ag += rg[nx] * wf; ab += rb[nx] * wf; }
        aw += wf;
    }
    *sr = ar; *sg = ag; *sb = ab; *sw = aw;
}

#if FUJI_X86_64
FUJI_AVX2_TARGET
static void shaped_row_span_avx2(
    const shaped_bokeh_ctx* c, const float* p_r, const float* p_g, const float* p_b, int rgb,
    int32_t n_row, int32_t lut_row, int32_t x, int32_t x_min, int32_t x_max,
    float r, float outer_lim, float outer_lim_sq, float cat_inner_sq,
    float center_depth, float coc_scale, float max_r, int is_loca,
    int has_cats, float csx, float cdy_sq, float inv_rad_scale,
    float* sr, float* sg, float* sb, float* sw
) {
    const float* depth = c->depth + n_row;
    const float* coc   = c->coc_base + n_row;
    const float* dlut  = c->dist_lut + lut_row;
    const float* plut  = c->poly_scale_lut ? (c->poly_scale_lut + lut_row) : NULL;
    const float* rlut  = c->radial_lut;
    const float* rr = p_r + n_row;
    const float* rg = rgb ? (p_g + n_row) : NULL;
    const float* rb = rgb ? (p_b + n_row) : NULL;

    const __m256 vzero  = _mm256_setzero_ps();
    const __m256 vone   = _mm256_set1_ps(1.0f);
    const __m256 vhalf  = _mm256_set1_ps(0.5f);
    const __m256 vr_rad = _mm256_set1_ps(r);
    const __m256 volim  = _mm256_set1_ps(outer_lim);
    const __m256 volsq  = _mm256_set1_ps(outer_lim_sq);
    const __m256 vcinsq = _mm256_set1_ps(cat_inner_sq);
    const __m256 vcd    = _mm256_set1_ps(center_depth);
    const __m256 vscale = _mm256_set1_ps(coc_scale);
    const __m256 vmaxr  = _mm256_set1_ps(max_r);
    const __m256 vcdysq = _mm256_set1_ps(cdy_sq);
    const __m256 virad  = _mm256_set1_ps(inv_rad_scale);
    const __m256i vrsteps = _mm256_set1_epi32(c->radial_mod_steps);
    const __m256i vizero  = _mm256_setzero_si256();
    const __m256 vstep8   = _mm256_setr_ps(0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f);

    __m256 vr = vzero, vg = vzero, vb = vzero, vw = vzero;
    int32_t nx = x_min;
    for (; nx + 7 <= x_max; nx += 8) {
        __m256 nd   = _mm256_loadu_ps(depth + nx);
        __m256 m_pos = _mm256_cmp_ps(nd, vzero, _CMP_GT_OQ);
        if (_mm256_movemask_ps(m_pos) == 0) continue;
        __m256 dist = _mm256_loadu_ps(dlut + nx);
        __m256 ncoc = _mm256_loadu_ps(coc + nx);
        if (is_loca) ncoc = _mm256_min_ps(_mm256_mul_ps(ncoc, vscale), vmaxr);
        __m256 m_dep = _mm256_or_ps(_mm256_cmp_ps(nd, vcd, _CMP_GE_OQ), _mm256_cmp_ps(_mm256_add_ps(ncoc, vhalf), dist, _CMP_GE_OQ));
        __m256 mok = _mm256_and_ps(m_pos, m_dep);
        if (_mm256_movemask_ps(mok) == 0) continue;

        __m256 raw_w = plut
            ? _mm256_sub_ps(_mm256_fmadd_ps(vr_rad, _mm256_loadu_ps(plut + nx), vhalf), dist)
            : _mm256_sub_ps(volim, dist);
        __m256 m_w = _mm256_cmp_ps(raw_w, vzero, _CMP_GT_OQ);
        mok = _mm256_and_ps(mok, m_w);
        if (_mm256_movemask_ps(mok) == 0) continue;
        __m256 wf = _mm256_min_ps(raw_w, vone);

        if (has_cats) {
            __m256 cdx = _mm256_add_ps(_mm256_set1_ps((float)(nx - x) + csx), vstep8);
            __m256 cdsq = _mm256_fmadd_ps(cdx, cdx, vcdysq);
            __m256 m_cat = _mm256_cmp_ps(cdsq, volsq, _CMP_LT_OQ);
            mok = _mm256_and_ps(mok, m_cat);
            if (_mm256_movemask_ps(mok) == 0) continue;
            __m256 m_ring = _mm256_cmp_ps(cdsq, vcinsq, _CMP_GT_OQ);
            if (_mm256_movemask_ps(m_ring) != 0) {
                __m256 cw = _mm256_max_ps(vzero, _mm256_min_ps(vone, _mm256_sub_ps(volim, _mm256_sqrt_ps(cdsq))));
                wf = _mm256_blendv_ps(wf, _mm256_mul_ps(wf, cw), m_ring);
            }
        }
        if (rlut != NULL) {
            __m256i uidx = _mm256_cvttps_epi32(_mm256_fmadd_ps(dist, virad, vhalf));
            uidx = _mm256_max_epi32(vizero, _mm256_min_epi32(vrsteps, uidx));
            wf = _mm256_mul_ps(wf, _mm256_i32gather_ps(rlut, uidx, 4));
        }
        wf = _mm256_and_ps(wf, mok);
        vr = _mm256_fmadd_ps(_mm256_loadu_ps(rr + nx), wf, vr);
        if (rgb) {
            vg = _mm256_fmadd_ps(_mm256_loadu_ps(rg + nx), wf, vg);
            vb = _mm256_fmadd_ps(_mm256_loadu_ps(rb + nx), wf, vb);
        }
        vw = _mm256_add_ps(vw, wf);
    }

    float tr[8], tg[8], tb[8], twa[8];
    _mm256_storeu_ps(tr, vr); _mm256_storeu_ps(twa, vw);
    *sr += (tr[0]+tr[1]+tr[2]+tr[3]) + (tr[4]+tr[5]+tr[6]+tr[7]);
    *sw += (twa[0]+twa[1]+twa[2]+twa[3]) + (twa[4]+twa[5]+twa[6]+twa[7]);
    if (rgb) {
        _mm256_storeu_ps(tg, vg); _mm256_storeu_ps(tb, vb);
        *sg += (tg[0]+tg[1]+tg[2]+tg[3]) + (tg[4]+tg[5]+tg[6]+tg[7]);
        *sb += (tb[0]+tb[1]+tb[2]+tb[3]) + (tb[4]+tb[5]+tb[6]+tb[7]);
    }
    if (nx <= x_max) {
        shaped_row_span_scalar(c, p_r, p_g, p_b, rgb, n_row, lut_row, x, nx, x_max, r, outer_lim, outer_lim_sq, cat_inner_sq,
                               center_depth, coc_scale, max_r, is_loca, has_cats, csx, cdy_sq, inv_rad_scale, sr, sg, sb, sw);
    }
}

#if FUJI_HAS_AVX512_TARGET
FUJI_AVX512_TARGET
static void shaped_row_span_avx512(
    const shaped_bokeh_ctx* c, const float* p_r, const float* p_g, const float* p_b, int rgb,
    int32_t n_row, int32_t lut_row, int32_t x, int32_t x_min, int32_t x_max,
    float r, float outer_lim, float outer_lim_sq, float cat_inner_sq,
    float center_depth, float coc_scale, float max_r, int is_loca,
    int has_cats, float csx, float cdy_sq, float inv_rad_scale,
    float* sr, float* sg, float* sb, float* sw
) {
    const float* depth = c->depth + n_row;
    const float* coc   = c->coc_base + n_row;
    const float* dlut  = c->dist_lut + lut_row;
    const float* plut  = c->poly_scale_lut ? (c->poly_scale_lut + lut_row) : NULL;
    const float* rlut  = c->radial_lut;
    const float* rr = p_r + n_row;
    const float* rg = rgb ? (p_g + n_row) : NULL;
    const float* rb = rgb ? (p_b + n_row) : NULL;

    const __m512 vzero  = _mm512_setzero_ps();
    const __m512 vone   = _mm512_set1_ps(1.0f);
    const __m512 vhalf  = _mm512_set1_ps(0.5f);
    const __m512 vr_rad = _mm512_set1_ps(r);
    const __m512 volim  = _mm512_set1_ps(outer_lim);
    const __m512 volsq  = _mm512_set1_ps(outer_lim_sq);
    const __m512 vcinsq = _mm512_set1_ps(cat_inner_sq);
    const __m512 vcd    = _mm512_set1_ps(center_depth);
    const __m512 vscale = _mm512_set1_ps(coc_scale);
    const __m512 vmaxr  = _mm512_set1_ps(max_r);
    const __m512 vcdysq = _mm512_set1_ps(cdy_sq);
    const __m512 virad  = _mm512_set1_ps(inv_rad_scale);
    const __m512i vrsteps = _mm512_set1_epi32(c->radial_mod_steps);
    const __m512i vizero  = _mm512_setzero_si512();
    const __m512 vstep16  = _mm512_setr_ps(0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15);

    __m512 vr = vzero, vg = vzero, vb = vzero, vw = vzero;
    for (int32_t nx = x_min; nx <= x_max; nx += 16) {
        const int32_t rem = x_max - nx + 1;
        const __mmask16 lane = (rem >= 16) ? (__mmask16)0xFFFFu : (__mmask16)((1u << rem) - 1u);
        __m512 nd = _mm512_maskz_loadu_ps(lane, depth + nx);
        __mmask16 m = _mm512_mask_cmp_ps_mask(lane, nd, vzero, _CMP_GT_OQ);
        if (m == 0) continue;
        __m512 dist = _mm512_maskz_loadu_ps(m, dlut + nx);
        __m512 ncoc = _mm512_maskz_loadu_ps(m, coc + nx);
        if (is_loca) ncoc = _mm512_min_ps(_mm512_mul_ps(ncoc, vscale), vmaxr);
        m = _mm512_mask_cmp_ps_mask(m, nd, vcd, _CMP_GE_OQ) |
            _mm512_mask_cmp_ps_mask(m, _mm512_add_ps(ncoc, vhalf), dist, _CMP_GE_OQ);
        if (m == 0) continue;

        __m512 raw_w = plut
            ? _mm512_sub_ps(_mm512_fmadd_ps(vr_rad, _mm512_maskz_loadu_ps(m, plut + nx), vhalf), dist)
            : _mm512_sub_ps(volim, dist);
        m = _mm512_mask_cmp_ps_mask(m, raw_w, vzero, _CMP_GT_OQ);
        if (m == 0) continue;
        __m512 wf = _mm512_min_ps(raw_w, vone);

        if (has_cats) {
            __m512 cdx = _mm512_add_ps(_mm512_set1_ps((float)(nx - x) + csx), vstep16);
            __m512 cdsq = _mm512_fmadd_ps(cdx, cdx, vcdysq);
            m = _mm512_mask_cmp_ps_mask(m, cdsq, volsq, _CMP_LT_OQ);
            if (m == 0) continue;
            __mmask16 m_ring = _mm512_mask_cmp_ps_mask(m, cdsq, vcinsq, _CMP_GT_OQ);
            if (m_ring != 0) {
                __m512 cw = _mm512_max_ps(vzero, _mm512_min_ps(vone, _mm512_sub_ps(volim, _mm512_sqrt_ps(cdsq))));
                wf = _mm512_mask_mul_ps(wf, m_ring, wf, cw);
            }
        }
        if (rlut != NULL) {
            __m512i uidx = _mm512_cvttps_epi32(_mm512_fmadd_ps(dist, virad, vhalf));
            uidx = _mm512_max_epi32(vizero, _mm512_min_epi32(vrsteps, uidx));
            wf = _mm512_mul_ps(wf, _mm512_mask_i32gather_ps(vone, m, uidx, rlut, 4));
        }
        wf = _mm512_maskz_mov_ps(m, wf);
        vr = _mm512_fmadd_ps(_mm512_maskz_loadu_ps(m, rr + nx), wf, vr);
        if (rgb) {
            vg = _mm512_fmadd_ps(_mm512_maskz_loadu_ps(m, rg + nx), wf, vg);
            vb = _mm512_fmadd_ps(_mm512_maskz_loadu_ps(m, rb + nx), wf, vb);
        }
        vw = _mm512_add_ps(vw, wf);
    }
    *sr += _mm512_reduce_add_ps(vr);
    *sw += _mm512_reduce_add_ps(vw);
    if (rgb) {
        *sg += _mm512_reduce_add_ps(vg);
        *sb += _mm512_reduce_add_ps(vb);
    }
}
#endif
#endif

static inline void shaped_bokeh_eval_disk(
    const shaped_bokeh_ctx* c, const float* p_r, const float* p_g, const float* p_b, int rgb,
    int32_t x, int32_t y, int32_t center_idx, float center_depth, float r,
    float coc_scale, float max_r, int is_loca, int has_cats, float cats_dir_x, float cats_dir_y,
    float* out_r, float* out_g, float* out_b
) {
    const int32_t w = c->width, h = c->height;
    const int32_t dlut_rad = c->dist_lut_radius;
    const int32_t dlut_str = c->dist_lut_stride;
    const int32_t rad_int = (int32_t)ceilf(r);
    const int32_t y_min = (y - rad_int > 0) ? (y - rad_int) : 0;
    const int32_t y_max = (y + rad_int < h - 1) ? (y + rad_int) : (h - 1);
    const float outer_lim = r + 0.5f;
    const float outer_lim_sq = outer_lim * outer_lim;
    const float ci = (r - 0.5f > 0.0f) ? (r - 0.5f) : 0.0f;
    const float cat_inner_sq = ci * ci;
    const float csx = has_cats ? (cats_dir_x * r) : 0.0f;
    const float csy = has_cats ? (cats_dir_y * r) : 0.0f;
    const float safe_r = (r > 1e-4f) ? r : 1e-4f;
    const float inv_rad_scale = (float)c->radial_mod_steps / safe_r;

    float sr = 0.0f, sg = 0.0f, sb = 0.0f, sw = 0.0f;
    for (int32_t ny = y_min; ny <= y_max; ++ny) {
        const int32_t dy = ny - y;
        const float dyf = (float)dy;
        const float rem_sq = outer_lim_sq - dyf * dyf;
        if (rem_sq < 0.0f) continue;
        const int32_t max_dx = (int32_t)sqrtf(rem_sq);
        const int32_t x_min = (x - max_dx > 0) ? (x - max_dx) : 0;
        const int32_t x_max = (x + max_dx < w - 1) ? (x + max_dx) : (w - 1);
        const int32_t n_row = ny * w;
        const int32_t lut_row = (dy + dlut_rad) * dlut_str + dlut_rad - x;
        const float cdy = dyf + csy;
        const float cdy_sq = cdy * cdy;
#if FUJI_X86_64
#if FUJI_HAS_AVX512_TARGET
        if (c->simd_level >= FUJI_ISP_SIMD_AVX512 && (x_max - x_min) >= 7) {
            shaped_row_span_avx512(c, p_r, p_g, p_b, rgb, n_row, lut_row, x, x_min, x_max, r, outer_lim, outer_lim_sq, cat_inner_sq,
                                   center_depth, coc_scale, max_r, is_loca, has_cats, csx, cdy_sq, inv_rad_scale, &sr, &sg, &sb, &sw);
        } else
#endif
        if (c->simd_level >= FUJI_ISP_SIMD_AVX2 && (x_max - x_min) >= 7) {
            shaped_row_span_avx2(c, p_r, p_g, p_b, rgb, n_row, lut_row, x, x_min, x_max, r, outer_lim, outer_lim_sq, cat_inner_sq,
                                 center_depth, coc_scale, max_r, is_loca, has_cats, csx, cdy_sq, inv_rad_scale, &sr, &sg, &sb, &sw);
        } else
#endif
        {
            shaped_row_span_scalar(c, p_r, p_g, p_b, rgb, n_row, lut_row, x, x_min, x_max, r, outer_lim, outer_lim_sq, cat_inner_sq,
                                   center_depth, coc_scale, max_r, is_loca, has_cats, csx, cdy_sq, inv_rad_scale, &sr, &sg, &sb, &sw);
        }
    }
    if (sw > 0.0f) {
        const float inv_w = 1.0f / sw;
        *out_r = sr * inv_w;
        if (rgb) { *out_g = sg * inv_w; *out_b = sb * inv_w; }
    } else {
        *out_r = p_r[center_idx];
        if (rgb) { *out_g = p_g[center_idx]; *out_b = p_b[center_idx]; }
    }
}

static void shaped_bokeh_mt_worker(int32_t task_idx, int32_t num_tasks, void* vctx) {
    (void)task_idx;
    (void)num_tasks;
    shaped_bokeh_ctx* c = (shaped_bokeh_ctx*)vctx;
    const int32_t w = c->width, h = c->height, is_loca = c->is_loca;
    const float min_r = c->min_bokeh_radius, max_r = c->max_r;
    const float sc_r = c->scale_r, sc_g = c->scale_g, sc_b = c->scale_b;
    const double half_w = (double)(w - 1) * 0.5;
    const double half_h = (double)(h - 1) * 0.5;
    const double hd = hypot(half_w, half_h);
    const double inv_hd = 1.0 / (hd > 1.0 ? hd : 1.0);
    const double cats_eff = (double)c->cats_eye_eff;
    const int has_any_cats = (cats_eff > 1e-5) ? 1 : 0;

    for (;;) {
        const int32_t y0 = __atomic_fetch_add(&c->next_row, 4, __ATOMIC_RELAXED);
        if (y0 >= h) break;
        const int32_t y1 = (y0 + 4 < h) ? (y0 + 4) : h;
        for (int32_t y = y0; y < y1; ++y) {
            const int32_t row_off = y * w;
            const double cy_norm = ((double)y - half_h) * inv_hd;
            for (int32_t x = 0; x < w; ++x) {
                const int32_t center_idx = row_off + x;
                const float base_c = c->coc_base[center_idx];
                if (!is_loca) {
                    if (base_c < min_r) {
                        c->out_r[center_idx] = c->in_r[center_idx];
                        c->out_g[center_idx] = c->in_g[center_idx];
                        c->out_b[center_idx] = c->in_b[center_idx];
                        continue;
                    }
                    int has_cats = 0; float cdir_x = 0.0f, cdir_y = 0.0f;
                    if (has_any_cats) {
                        const double cx_norm = ((double)x - half_w) * inv_hd;
                        double r_norm = sqrt(cx_norm * cx_norm + cy_norm * cy_norm);
                        if (r_norm > 1.0) r_norm = 1.0;
                        if (r_norm > 0.05) {
                            has_cats = 1;
                            const double fac = cats_eff * r_norm * 0.72;
                            cdir_x = (float)((cx_norm / r_norm) * fac);
                            cdir_y = (float)((cy_norm / r_norm) * fac);
                        }
                    }
                    shaped_bokeh_eval_disk(c, c->in_r, c->in_g, c->in_b, 1, x, y, center_idx, c->depth[center_idx],
                                           base_c, 1.0f, max_r, 0, has_cats, cdir_x, cdir_y,
                                           &c->out_r[center_idx], &c->out_g[center_idx], &c->out_b[center_idx]);
                } else {
                    float rR = base_c * sc_r; if (rR < 0.0f) rR = 0.0f; else if (rR > max_r) rR = max_r;
                    float rG = base_c * sc_g; if (rG < 0.0f) rG = 0.0f; else if (rG > max_r) rG = max_r;
                    float rB = base_c * sc_b; if (rB < 0.0f) rB = 0.0f; else if (rB > max_r) rB = max_r;
                    float rMax = rR > rG ? rR : rG; if (rB > rMax) rMax = rB;
                    if (rMax < min_r) {
                        c->out_r[center_idx] = c->in_r[center_idx];
                        c->out_g[center_idx] = c->in_g[center_idx];
                        c->out_b[center_idx] = c->in_b[center_idx];
                        continue;
                    }
                    int has_cats = 0; float cdir_x = 0.0f, cdir_y = 0.0f;
                    if (has_any_cats) {
                        const double cx_norm = ((double)x - half_w) * inv_hd;
                        double r_norm = sqrt(cx_norm * cx_norm + cy_norm * cy_norm);
                        if (r_norm > 1.0) r_norm = 1.0;
                        if (r_norm > 0.05) {
                            has_cats = 1;
                            const double fac = cats_eff * r_norm * 0.72;
                            cdir_x = (float)((cx_norm / r_norm) * fac);
                            cdir_y = (float)((cy_norm / r_norm) * fac);
                        }
                    }
                    const float cd = c->depth[center_idx];
                    if (fabsf(rR - rG) < 0.02f && fabsf(rB - rG) < 0.02f) {
                        shaped_bokeh_eval_disk(c, c->in_r, c->in_g, c->in_b, 1, x, y, center_idx, cd,
                                               rG, sc_g, max_r, 1, has_cats, cdir_x, cdir_y,
                                               &c->out_r[center_idx], &c->out_g[center_idx], &c->out_b[center_idx]);
                    } else {
                        float d1 = 0.0f, d2 = 0.0f;
                        if (rR >= min_r) shaped_bokeh_eval_disk(c, c->in_r, NULL, NULL, 0, x, y, center_idx, cd, rR, sc_r, max_r, 1, has_cats, cdir_x, cdir_y, &c->out_r[center_idx], &d1, &d2);
                        else c->out_r[center_idx] = c->in_r[center_idx];
                        if (rG >= min_r) shaped_bokeh_eval_disk(c, c->in_g, NULL, NULL, 0, x, y, center_idx, cd, rG, sc_g, max_r, 1, has_cats, cdir_x, cdir_y, &c->out_g[center_idx], &d1, &d2);
                        else c->out_g[center_idx] = c->in_g[center_idx];
                        if (rB >= min_r) shaped_bokeh_eval_disk(c, c->in_b, NULL, NULL, 0, x, y, center_idx, cd, rB, sc_b, max_r, 1, has_cats, cdir_x, cdir_y, &c->out_b[center_idx], &d1, &d2);
                        else c->out_b[center_idx] = c->in_b[center_idx];
                    }
                }
            }
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_optics_shaped_bokeh_f32_mt(
    const float* in_r, const float* in_g, const float* in_b,
    const float* depth, const float* coc_base,
    const float* dist_lut, int32_t dist_lut_radius,
    const float* poly_scale_lut, const float* radial_lut, int32_t radial_mod_steps,
    int32_t width, int32_t height,
    float scale_r, float scale_g, float scale_b, float max_r,
    float min_bokeh_radius, float cats_eye_eff, int32_t is_loca,
    float* out_r, float* out_g, float* out_b, int32_t threads
) {
    if (!in_r || !in_g || !in_b || !depth || !coc_base || !dist_lut || !out_r || !out_g || !out_b) return -1;
    if (width <= 0 || height <= 0 || dist_lut_radius < 1) return -2;
    shaped_bokeh_ctx ctx;
    ctx.in_r = in_r; ctx.in_g = in_g; ctx.in_b = in_b;
    ctx.depth = depth; ctx.coc_base = coc_base;
    ctx.dist_lut = dist_lut;
    ctx.dist_lut_radius = dist_lut_radius;
    ctx.dist_lut_stride = dist_lut_radius * 2 + 1;
    ctx.poly_scale_lut = poly_scale_lut;
    ctx.radial_lut = radial_lut;
    ctx.radial_mod_steps = radial_mod_steps;
    ctx.width = width; ctx.height = height;
    ctx.scale_r = scale_r; ctx.scale_g = scale_g; ctx.scale_b = scale_b; ctx.max_r = max_r;
    ctx.min_bokeh_radius = min_bokeh_radius; ctx.cats_eye_eff = cats_eye_eff;
    ctx.is_loca = is_loca ? 1 : 0;
    ctx.out_r = out_r; ctx.out_g = out_g; ctx.out_b = out_b;
    ctx.simd_level = get_simd_level();
    ctx.next_row = 0;
    int32_t ntasks = ((int64_t)width * (int64_t)height >= 4096 && height >= 8) ? resolve_threads_heavy(threads, height, 4) : 1;
    pool_parallel_run(ntasks, shaped_bokeh_mt_worker, &ctx);
    return 0;
}

/* ========================================================================= */
/* Wave 6: Hand-Written x86-64 AVX2 ASM ISP/Scaler/Scanout Wrappers          */
/* ========================================================================= */

#if defined(__x86_64__) && !defined(_WIN32)
#define FUJI_HAS_AVX2_ASM 1
#else
#define FUJI_HAS_AVX2_ASM 0
#endif

static void scalar_yyuv422_downscale_row(
    const uint8_t* src_row0,
    const uint8_t* src_row1,
    uint8_t* dst_row,
    int32_t dst_pairs,
    const int32_t* x_pair_off
) {
    for (int32_t i = 0; i < dst_pairs; ++i) {
        int32_t off = x_pair_off[i];
        const uint8_t* s0 = src_row0 + off;
        const uint8_t* s1 = src_row1 + off;
        uint8_t* d = dst_row + (i << 2);
        d[0] = (uint8_t)((s0[0] + s1[0] + 1) >> 1);
        d[1] = (uint8_t)((s0[1] + s1[1] + 1) >> 1);
        d[2] = (uint8_t)((s0[2] + s1[2] + 1) >> 1);
        d[3] = (uint8_t)((s0[3] + s1[3] + 1) >> 1);
    }
}

static void scalar_nv12_scale_y_row(
    const uint8_t* src_y0,
    const uint8_t* src_y1,
    uint8_t* dst_y,
    int32_t src_w,
    int32_t dst_w,
    int32_t wy_q7
) {
    if (src_w <= 0 || dst_w <= 0) return;
    if (wy_q7 < 0) wy_q7 = 0;
    if (wy_q7 > 128) wy_q7 = 128;
    int32_t cy = 128 - wy_q7;
    uint64_t x_step = (dst_w > 1 && src_w > 1) ? (((uint64_t)(src_w - 1) << 16) / (uint64_t)(dst_w - 1)) : 0ULL;
    uint64_t pos = 0ULL;
    int32_t max_x = src_w - 1;
    for (int32_t dx = 0; dx < dst_w; ++dx) {
        int32_t x0 = (int32_t)(pos >> 16);
        if (x0 > max_x) x0 = max_x;
        int32_t x1 = (x0 + 1 <= max_x) ? (x0 + 1) : max_x;
        int32_t wx = (int32_t)((pos >> 10) & 63ULL);
        int32_t cx = 64 - wx;
        int32_t h0 = (src_y0[x0] * cx + src_y0[x1] * wx + 32) >> 6;
        int32_t h1 = (src_y1[x0] * cx + src_y1[x1] * wx + 32) >> 6;
        dst_y[dx] = (uint8_t)((h0 * cy + h1 * wy_q7 + 64) >> 7);
        pos += x_step;
    }
}

static void scalar_nv12_scale_uv_row(
    const uint8_t* src_uv0,
    const uint8_t* src_uv1,
    uint8_t* dst_uv,
    int32_t src_uv_pairs,
    int32_t dst_uv_pairs,
    int32_t wy_q7
) {
    if (src_uv_pairs <= 0 || dst_uv_pairs <= 0) return;
    if (wy_q7 < 0) wy_q7 = 0;
    if (wy_q7 > 128) wy_q7 = 128;
    int32_t cy = 128 - wy_q7;
    uint64_t x_step = (dst_uv_pairs > 1 && src_uv_pairs > 1)
        ? (((uint64_t)(src_uv_pairs - 1) << 16) / (uint64_t)(dst_uv_pairs - 1)) : 0ULL;
    uint64_t pos = 0ULL;
    int32_t max_p = src_uv_pairs - 1;
    for (int32_t dx = 0; dx < dst_uv_pairs; ++dx) {
        int32_t x0 = (int32_t)(pos >> 16);
        if (x0 > max_p) x0 = max_p;
        int32_t x1 = (x0 + 1 <= max_p) ? (x0 + 1) : max_p;
        int32_t wx = (int32_t)((pos >> 10) & 63ULL);
        int32_t cx = 64 - wx;
        int32_t o0 = x0 << 1, o1 = x1 << 1;
        int32_t hu0 = (src_uv0[o0] * cx + src_uv0[o1] * wx + 32) >> 6;
        int32_t hu1 = (src_uv1[o0] * cx + src_uv1[o1] * wx + 32) >> 6;
        int32_t hv0 = (src_uv0[o0 + 1] * cx + src_uv0[o1 + 1] * wx + 32) >> 6;
        int32_t hv1 = (src_uv1[o0 + 1] * cx + src_uv1[o1 + 1] * wx + 32) >> 6;
        dst_uv[dx << 1]       = (uint8_t)((hu0 * cy + hu1 * wy_q7 + 64) >> 7);
        dst_uv[(dx << 1) + 1] = (uint8_t)((hv0 * cy + hv1 * wy_q7 + 64) >> 7);
        pos += x_step;
    }
}

static void scalar_y0l2_unpack_to_nv12(
    const uint8_t* src_y0l2,
    uint8_t* dst_y0,
    uint8_t* dst_y1,
    uint8_t* dst_uv,
    int32_t tile_count
) {
    for (int32_t t = 0; t < tile_count; ++t) {
        uint32_t w0, w1;
        memcpy(&w0, src_y0l2 + (size_t)t * 8u, 4u);
        memcpy(&w1, src_y0l2 + (size_t)t * 8u + 4u, 4u);
        dst_y0[t * 2]     = (uint8_t)((w0 >> 2) & 0xFFu);
        dst_y0[t * 2 + 1] = (uint8_t)((w0 >> 22) & 0xFFu);
        dst_y1[t * 2]     = (uint8_t)((w1 >> 2) & 0xFFu);
        dst_y1[t * 2 + 1] = (uint8_t)((w1 >> 22) & 0xFFu);
        dst_uv[t * 2]     = (uint8_t)((w0 >> 12) & 0xFFu);
        dst_uv[t * 2 + 1] = (uint8_t)((w1 >> 12) & 0xFFu);
    }
}

static void scalar_bayer14_unpack(
    const uint8_t* src_packed14,
    uint16_t* dst_u16,
    int32_t pixel_count
) {
    int32_t i = 0;
    const uint8_t* s = src_packed14;
    for (; i + 4 <= pixel_count; i += 4, s += 7) {
        dst_u16[i + 0] = (uint16_t)((s[0] | ((uint32_t)s[1] << 8)) & 0x3FFFu);
        dst_u16[i + 1] = (uint16_t)(((s[1] >> 6) | ((uint32_t)s[2] << 2) | ((uint32_t)s[3] << 10)) & 0x3FFFu);
        dst_u16[i + 2] = (uint16_t)(((s[3] >> 4) | ((uint32_t)s[4] << 4) | ((uint32_t)s[5] << 12)) & 0x3FFFu);
        dst_u16[i + 3] = (uint16_t)(((s[5] >> 2) | ((uint32_t)s[6] << 6)) & 0x3FFFu);
    }
    if (i < pixel_count) {
        dst_u16[i++] = (uint16_t)((s[0] | ((uint32_t)s[1] << 8)) & 0x3FFFu);
    }
    if (i < pixel_count) {
        dst_u16[i++] = (uint16_t)(((s[1] >> 6) | ((uint32_t)s[2] << 2) | ((uint32_t)s[3] << 10)) & 0x3FFFu);
    }
    if (i < pixel_count) {
        dst_u16[i++] = (uint16_t)(((s[3] >> 4) | ((uint32_t)s[4] << 4) | ((uint32_t)s[5] << 12)) & 0x3FFFu);
    }
}

static void scalar_yyuv422_to_xrgb8888(
    const uint8_t* src_yyuv,
    uint32_t* dst_xrgb,
    int32_t pixel_count,
    int32_t bt709
) {
    int32_t c_rv = bt709 ? 101 : 90;
    int32_t c_gu = bt709 ? -12 : -22;
    int32_t c_gv = bt709 ? -30 : -46;
    int32_t c_bu = bt709 ? 119 : 113;
    int32_t pairs = pixel_count >> 1;
    for (int32_t p = 0; p < pairs; ++p) {
        int32_t y0 = src_yyuv[p * 4];
        int32_t y1 = src_yyuv[p * 4 + 1];
        int32_t d  = (int32_t)src_yyuv[p * 4 + 2] - 128;
        int32_t e  = (int32_t)src_yyuv[p * 4 + 3] - 128;
        int32_t rd = e * c_rv;
        int32_t gd = d * c_gu + e * c_gv;
        int32_t bd = d * c_bu;
        int32_t y0_64 = (y0 << 6) + 32;
        int32_t y1_64 = (y1 << 6) + 32;
        uint32_t r0 = (uint32_t)clamp_u8_i32((y0_64 + rd) >> 6);
        uint32_t g0 = (uint32_t)clamp_u8_i32((y0_64 + gd) >> 6);
        uint32_t b0 = (uint32_t)clamp_u8_i32((y0_64 + bd) >> 6);
        uint32_t r1 = (uint32_t)clamp_u8_i32((y1_64 + rd) >> 6);
        uint32_t g1 = (uint32_t)clamp_u8_i32((y1_64 + gd) >> 6);
        uint32_t b1 = (uint32_t)clamp_u8_i32((y1_64 + bd) >> 6);
        dst_xrgb[p * 2]     = 0xFF000000u | (r0 << 16) | (g0 << 8) | b0;
        dst_xrgb[p * 2 + 1] = 0xFF000000u | (r1 << 16) | (g1 << 8) | b1;
    }
}

static void scalar_nv12_to_xrgb8888(
    const uint8_t* src_y,
    const uint8_t* src_uv,
    uint32_t* dst_xrgb,
    int32_t pixel_count,
    int32_t bt709
) {
    int32_t c_rv = bt709 ? 101 : 90;
    int32_t c_gu = bt709 ? -12 : -22;
    int32_t c_gv = bt709 ? -30 : -46;
    int32_t c_bu = bt709 ? 119 : 113;
    for (int32_t x = 0; x < pixel_count; ++x) {
        int32_t uv_off = x & ~1;
        int32_t y64 = ((int32_t)src_y[x] << 6) + 32;
        int32_t d = (int32_t)src_uv[uv_off] - 128;
        int32_t e = (int32_t)src_uv[uv_off + 1] - 128;
        uint32_t r = (uint32_t)clamp_u8_i32((y64 + e * c_rv) >> 6);
        uint32_t g = (uint32_t)clamp_u8_i32((y64 + d * c_gu + e * c_gv) >> 6);
        uint32_t b = (uint32_t)clamp_u8_i32((y64 + d * c_bu) >> 6);
        dst_xrgb[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
}

#if !FUJI_HAS_AVX2_ASM
FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_yyuv422_downscale_row(
    const uint8_t* src_row0, const uint8_t* src_row1, uint8_t* dst_row,
    int32_t dst_pairs, const int32_t* x_pair_off
) { scalar_yyuv422_downscale_row(src_row0, src_row1, dst_row, dst_pairs, x_pair_off); }

FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_nv12_scale_y_row(
    const uint8_t* src_y0, const uint8_t* src_y1, uint8_t* dst_y,
    int32_t src_w, int32_t dst_w, int32_t wy_q7
) { scalar_nv12_scale_y_row(src_y0, src_y1, dst_y, src_w, dst_w, wy_q7); }

FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_nv12_scale_uv_row(
    const uint8_t* src_uv0, const uint8_t* src_uv1, uint8_t* dst_uv,
    int32_t src_uv_pairs, int32_t dst_uv_pairs, int32_t wy_q7
) { scalar_nv12_scale_uv_row(src_uv0, src_uv1, dst_uv, src_uv_pairs, dst_uv_pairs, wy_q7); }

FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_y0l2_unpack_to_nv12(
    const uint8_t* src_y0l2, uint8_t* dst_y0, uint8_t* dst_y1, uint8_t* dst_uv, int32_t tile_count
) { scalar_y0l2_unpack_to_nv12(src_y0l2, dst_y0, dst_y1, dst_uv, tile_count); }

FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_bayer14_unpack(
    const uint8_t* src_packed14, uint16_t* dst_u16, int32_t pixel_count
) { scalar_bayer14_unpack(src_packed14, dst_u16, pixel_count); }

FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_yyuv422_to_xrgb8888(
    const uint8_t* src_yyuv, uint32_t* dst_xrgb, int32_t pixel_count, int32_t bt709
) { scalar_yyuv422_to_xrgb8888(src_yyuv, dst_xrgb, pixel_count, bt709); }

FUJI_ISP_SIMD_EXPORT void fuji_isp_avx2_nv12_to_xrgb8888(
    const uint8_t* src_y, const uint8_t* src_uv, uint32_t* dst_xrgb, int32_t pixel_count, int32_t bt709
) { scalar_nv12_to_xrgb8888(src_y, src_uv, dst_xrgb, pixel_count, bt709); }
#endif

typedef struct {
    const uint8_t* src;
    uint8_t* dst;
    const int32_t* x_pair_off;
    int32_t src_h;
    int32_t src_stride;
    int32_t dst_pairs;
    int32_t dst_h;
    int32_t dst_stride;
    int32_t use_asm;
} yyuv_ds_asm_ctx;

static void yyuv_ds_asm_worker(int32_t task_idx, int32_t num_tasks, void* arg) {
    const yyuv_ds_asm_ctx* c = (const yyuv_ds_asm_ctx*)arg;
    int32_t y0 = (int32_t)(((int64_t)c->dst_h * task_idx) / num_tasks);
    int32_t y1 = (int32_t)(((int64_t)c->dst_h * (task_idx + 1)) / num_tasks);
    int32_t max_sy = c->src_h - 1;
    for (int32_t dy = y0; dy < y1; ++dy) {
        int32_t sy0 = (c->dst_h > 1) ? (int32_t)(((int64_t)dy * (c->src_h - 1)) / (c->dst_h - 1)) : 0;
        int32_t sy1 = (sy0 + 1 <= max_sy) ? (sy0 + 1) : max_sy;
        const uint8_t* r0 = c->src + (size_t)sy0 * (size_t)c->src_stride;
        const uint8_t* r1 = c->src + (size_t)sy1 * (size_t)c->src_stride;
        uint8_t* d = c->dst + (size_t)dy * (size_t)c->dst_stride;
        if (c->use_asm) {
            fuji_isp_avx2_yyuv422_downscale_row(r0, r1, d, c->dst_pairs, c->x_pair_off);
        } else {
            scalar_yyuv422_downscale_row(r0, r1, d, c->dst_pairs, c->x_pair_off);
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_downscale_yyuv422_asm_mt(
    const uint8_t* src, int32_t src_w, int32_t src_h, int32_t src_stride,
    uint8_t* dst, int32_t dst_w, int32_t dst_h, int32_t dst_stride, int32_t threads
) {
    if (!src || !dst || src_w < 2 || src_h < 1 || dst_w < 2 || dst_h < 1) return -1;
    int32_t src_pairs = src_w >> 1;
    int32_t dst_pairs = dst_w >> 1;
    if (src_stride < src_pairs * 4 || dst_stride < dst_pairs * 4) return -2;
    int32_t stack_off[2048];
    int32_t* x_pair_off = (dst_pairs <= 2048) ? stack_off : (int32_t*)malloc((size_t)dst_pairs * sizeof(int32_t));
    if (!x_pair_off) return -3;
    for (int32_t p = 0; p < dst_pairs; ++p) {
        int32_t sp = (dst_pairs > 1) ? (int32_t)(((int64_t)p * (src_pairs - 1)) / (dst_pairs - 1)) : 0;
        x_pair_off[p] = sp << 2;
    }
    yyuv_ds_asm_ctx ctx;
    ctx.src = src; ctx.dst = dst; ctx.x_pair_off = x_pair_off;
    ctx.src_h = src_h; ctx.src_stride = src_stride;
    ctx.dst_pairs = dst_pairs; ctx.dst_h = dst_h; ctx.dst_stride = dst_stride;
    ctx.use_asm = (FUJI_HAS_AVX2_ASM && get_simd_level() >= FUJI_ISP_SIMD_AVX2) ? 1 : 0;
    int32_t ntasks = resolve_threads_heavy(threads, dst_h, 32);
    pool_parallel_run(ntasks, yyuv_ds_asm_worker, &ctx);
    if (x_pair_off != stack_off) free(x_pair_off);
    return 0;
}

typedef struct {
    const uint8_t* src_y;
    const uint8_t* src_uv;
    uint8_t* dst_y;
    uint8_t* dst_uv;
    int32_t src_w, src_h, src_y_stride, src_uv_stride;
    int32_t dst_w, dst_h, dst_y_stride, dst_uv_stride;
    int32_t use_asm;
} nv12_scale_ctx;

static void nv12_scale_worker(int32_t task_idx, int32_t num_tasks, void* arg) {
    const nv12_scale_ctx* c = (const nv12_scale_ctx*)arg;
    /* Y plane rows */
    int32_t y0 = (int32_t)(((int64_t)c->dst_h * task_idx) / num_tasks);
    int32_t y1 = (int32_t)(((int64_t)c->dst_h * (task_idx + 1)) / num_tasks);
    uint64_t y_step = (c->dst_h > 1 && c->src_h > 1) ? (((uint64_t)(c->src_h - 1) << 16) / (uint64_t)(c->dst_h - 1)) : 0ULL;
    int32_t max_sy = c->src_h - 1;
    for (int32_t dy = y0; dy < y1; ++dy) {
        uint64_t ypos = (uint64_t)dy * y_step;
        int32_t sy0 = (int32_t)(ypos >> 16);
        if (sy0 > max_sy) sy0 = max_sy;
        int32_t sy1 = (sy0 + 1 <= max_sy) ? (sy0 + 1) : max_sy;
        int32_t wy = (int32_t)((ypos >> 9) & 127ULL);
        const uint8_t* r0 = c->src_y + (size_t)sy0 * (size_t)c->src_y_stride;
        const uint8_t* r1 = c->src_y + (size_t)sy1 * (size_t)c->src_y_stride;
        uint8_t* d = c->dst_y + (size_t)dy * (size_t)c->dst_y_stride;
        if (c->use_asm) {
            fuji_isp_avx2_nv12_scale_y_row(r0, r1, d, c->src_w, c->dst_w, wy);
        } else {
            scalar_nv12_scale_y_row(r0, r1, d, c->src_w, c->dst_w, wy);
        }
    }
    /* UV plane rows */
    int32_t src_uv_h = (c->src_h + 1) >> 1;
    int32_t dst_uv_h = (c->dst_h + 1) >> 1;
    int32_t src_uv_p = (c->src_w + 1) >> 1;
    int32_t dst_uv_p = (c->dst_w + 1) >> 1;
    int32_t u0 = (int32_t)(((int64_t)dst_uv_h * task_idx) / num_tasks);
    int32_t u1 = (int32_t)(((int64_t)dst_uv_h * (task_idx + 1)) / num_tasks);
    uint64_t uv_step = (dst_uv_h > 1 && src_uv_h > 1) ? (((uint64_t)(src_uv_h - 1) << 16) / (uint64_t)(dst_uv_h - 1)) : 0ULL;
    int32_t max_suy = src_uv_h - 1;
    for (int32_t dy = u0; dy < u1; ++dy) {
        uint64_t ypos = (uint64_t)dy * uv_step;
        int32_t sy0 = (int32_t)(ypos >> 16);
        if (sy0 > max_suy) sy0 = max_suy;
        int32_t sy1 = (sy0 + 1 <= max_suy) ? (sy0 + 1) : max_suy;
        int32_t wy = (int32_t)((ypos >> 9) & 127ULL);
        const uint8_t* r0 = c->src_uv + (size_t)sy0 * (size_t)c->src_uv_stride;
        const uint8_t* r1 = c->src_uv + (size_t)sy1 * (size_t)c->src_uv_stride;
        uint8_t* d = c->dst_uv + (size_t)dy * (size_t)c->dst_uv_stride;
        if (c->use_asm) {
            fuji_isp_avx2_nv12_scale_uv_row(r0, r1, d, src_uv_p, dst_uv_p, wy);
        } else {
            scalar_nv12_scale_uv_row(r0, r1, d, src_uv_p, dst_uv_p, wy);
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_scale_nv12_mt(
    const uint8_t* src_y, const uint8_t* src_uv,
    int32_t src_w, int32_t src_h, int32_t src_y_stride, int32_t src_uv_stride,
    uint8_t* dst_y, uint8_t* dst_uv,
    int32_t dst_w, int32_t dst_h, int32_t dst_y_stride, int32_t dst_uv_stride,
    int32_t threads
) {
    if (!src_y || !src_uv || !dst_y || !dst_uv) return -1;
    if (src_w < 2 || src_h < 2 || dst_w < 2 || dst_h < 2) return -2;
    if (src_y_stride < src_w || dst_y_stride < dst_w) return -3;
    if (src_uv_stride < ((src_w + 1) & ~1) || dst_uv_stride < ((dst_w + 1) & ~1)) return -4;
    nv12_scale_ctx ctx;
    ctx.src_y = src_y; ctx.src_uv = src_uv;
    ctx.dst_y = dst_y; ctx.dst_uv = dst_uv;
    ctx.src_w = src_w; ctx.src_h = src_h;
    ctx.src_y_stride = src_y_stride; ctx.src_uv_stride = src_uv_stride;
    ctx.dst_w = dst_w; ctx.dst_h = dst_h;
    ctx.dst_y_stride = dst_y_stride; ctx.dst_uv_stride = dst_uv_stride;
    ctx.use_asm = (FUJI_HAS_AVX2_ASM && get_simd_level() >= FUJI_ISP_SIMD_AVX2) ? 1 : 0;
    int32_t ntasks = resolve_threads_heavy(threads, dst_h, 32);
    pool_parallel_run(ntasks, nv12_scale_worker, &ctx);
    return 0;
}

typedef struct {
    const uint8_t* src_y0l2;
    uint8_t* dst_y;
    uint8_t* dst_uv;
    int32_t src_stride, dst_y_stride, dst_uv_stride;
    int32_t tile_cols, tile_rows;
    int32_t use_asm;
} y0l2_nv12_ctx;

static void y0l2_nv12_worker(int32_t task_idx, int32_t num_tasks, void* arg) {
    const y0l2_nv12_ctx* c = (const y0l2_nv12_ctx*)arg;
    int32_t r0 = (int32_t)(((int64_t)c->tile_rows * task_idx) / num_tasks);
    int32_t r1 = (int32_t)(((int64_t)c->tile_rows * (task_idx + 1)) / num_tasks);
    for (int32_t tr = r0; tr < r1; ++tr) {
        const uint8_t* s = c->src_y0l2 + (size_t)tr * (size_t)c->src_stride;
        uint8_t* dy0 = c->dst_y + (size_t)(tr * 2) * (size_t)c->dst_y_stride;
        uint8_t* dy1 = c->dst_y + (size_t)(tr * 2 + 1) * (size_t)c->dst_y_stride;
        uint8_t* duv = c->dst_uv + (size_t)tr * (size_t)c->dst_uv_stride;
        if (c->use_asm) {
            fuji_isp_avx2_y0l2_unpack_to_nv12(s, dy0, dy1, duv, c->tile_cols);
        } else {
            scalar_y0l2_unpack_to_nv12(s, dy0, dy1, duv, c->tile_cols);
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_y0l2_to_nv12_mt(
    const uint8_t* src_y0l2, int32_t src_stride,
    uint8_t* dst_y, uint8_t* dst_uv,
    int32_t dst_y_stride, int32_t dst_uv_stride,
    int32_t width, int32_t height, int32_t threads
) {
    if (!src_y0l2 || !dst_y || !dst_uv) return -1;
    if (width < 2 || height < 2 || (width & 1) != 0 || (height & 1) != 0) return -2;
    int32_t tile_cols = width >> 1;
    int32_t tile_rows = height >> 1;
    if (src_stride < tile_cols * 8 || dst_y_stride < width || dst_uv_stride < width) return -3;
    y0l2_nv12_ctx ctx;
    ctx.src_y0l2 = src_y0l2; ctx.dst_y = dst_y; ctx.dst_uv = dst_uv;
    ctx.src_stride = src_stride; ctx.dst_y_stride = dst_y_stride; ctx.dst_uv_stride = dst_uv_stride;
    ctx.tile_cols = tile_cols; ctx.tile_rows = tile_rows;
    ctx.use_asm = (FUJI_HAS_AVX2_ASM && get_simd_level() >= FUJI_ISP_SIMD_AVX2) ? 1 : 0;
    int32_t ntasks = resolve_threads_heavy(threads, tile_rows, 32);
    pool_parallel_run(ntasks, y0l2_nv12_worker, &ctx);
    return 0;
}

typedef struct {
    const uint8_t* src;
    uint16_t* dst;
    int32_t total_groups16;
    int32_t rem_pixels;
    int32_t use_asm;
} bayer14_ctx;

static void bayer14_worker(int32_t task_idx, int32_t num_tasks, void* arg) {
    const bayer14_ctx* c = (const bayer14_ctx*)arg;
    int32_t g0 = (int32_t)(((int64_t)c->total_groups16 * task_idx) / num_tasks);
    int32_t g1 = (int32_t)(((int64_t)c->total_groups16 * (task_idx + 1)) / num_tasks);
    int32_t px = (g1 - g0) * 16;
    if (task_idx == num_tasks - 1) px += c->rem_pixels;
    if (px <= 0) return;
    const uint8_t* s = c->src + (size_t)g0 * 28u;
    uint16_t* d = c->dst + (size_t)g0 * 16u;
    if (c->use_asm) {
        fuji_isp_avx2_bayer14_unpack(s, d, px);
    } else {
        scalar_bayer14_unpack(s, d, px);
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_bayer14_unpack_mt(
    const uint8_t* src_packed14, uint16_t* dst_u16, int32_t pixel_count, int32_t threads
) {
    if (!src_packed14 || !dst_u16 || pixel_count <= 0) return -1;
    bayer14_ctx ctx;
    ctx.src = src_packed14; ctx.dst = dst_u16;
    ctx.total_groups16 = pixel_count / 16;
    ctx.rem_pixels = pixel_count % 16;
    ctx.use_asm = (FUJI_HAS_AVX2_ASM && get_simd_level() >= FUJI_ISP_SIMD_AVX2) ? 1 : 0;
    int32_t ntasks = (ctx.total_groups16 >= 512) ? resolve_threads_heavy(threads, ctx.total_groups16, 256) : 1;
    pool_parallel_run(ntasks, bayer14_worker, &ctx);
    return 0;
}

typedef struct {
    const uint8_t* src_y;
    const uint8_t* src_uv;
    uint32_t* dst_xrgb;
    int32_t src_y_stride, src_uv_stride, dst_stride_px;
    int32_t width, height, bt709, is_nv12, use_asm;
} yuv_to_xrgb_ctx;

static void yuv_to_xrgb_worker(int32_t task_idx, int32_t num_tasks, void* arg) {
    const yuv_to_xrgb_ctx* c = (const yuv_to_xrgb_ctx*)arg;
    int32_t y0 = (int32_t)(((int64_t)c->height * task_idx) / num_tasks);
    int32_t y1 = (int32_t)(((int64_t)c->height * (task_idx + 1)) / num_tasks);
    for (int32_t y = y0; y < y1; ++y) {
        uint32_t* d = c->dst_xrgb + (size_t)y * (size_t)c->dst_stride_px;
        if (c->is_nv12) {
            const uint8_t* sy = c->src_y + (size_t)y * (size_t)c->src_y_stride;
            const uint8_t* suv = c->src_uv + (size_t)(y >> 1) * (size_t)c->src_uv_stride;
            if (c->use_asm) {
                fuji_isp_avx2_nv12_to_xrgb8888(sy, suv, d, c->width, c->bt709);
            } else {
                scalar_nv12_to_xrgb8888(sy, suv, d, c->width, c->bt709);
            }
        } else {
            const uint8_t* s = c->src_y + (size_t)y * (size_t)c->src_y_stride;
            if (c->use_asm) {
                fuji_isp_avx2_yyuv422_to_xrgb8888(s, d, c->width, c->bt709);
            } else {
                scalar_yyuv422_to_xrgb8888(s, d, c->width, c->bt709);
            }
        }
    }
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_yyuv422_to_xrgb8888_mt(
    const uint8_t* src_yyuv, int32_t src_stride,
    uint32_t* dst_xrgb, int32_t dst_stride_px,
    int32_t width, int32_t height, int32_t bt709, int32_t threads
) {
    if (!src_yyuv || !dst_xrgb || width < 2 || height < 1) return -1;
    if (src_stride < width * 2 || dst_stride_px < width) return -2;
    yuv_to_xrgb_ctx ctx;
    ctx.src_y = src_yyuv; ctx.src_uv = NULL; ctx.dst_xrgb = dst_xrgb;
    ctx.src_y_stride = src_stride; ctx.src_uv_stride = 0; ctx.dst_stride_px = dst_stride_px;
    ctx.width = width; ctx.height = height; ctx.bt709 = bt709 ? 1 : 0; ctx.is_nv12 = 0;
    ctx.use_asm = (FUJI_HAS_AVX2_ASM && get_simd_level() >= FUJI_ISP_SIMD_AVX2) ? 1 : 0;
    int32_t ntasks = resolve_threads_heavy(threads, height, 128);
    pool_parallel_run(ntasks, yuv_to_xrgb_worker, &ctx);
    return 0;
}

FUJI_ISP_SIMD_EXPORT int32_t fuji_isp_nv12_to_xrgb8888_mt(
    const uint8_t* src_y, const uint8_t* src_uv,
    int32_t src_y_stride, int32_t src_uv_stride,
    uint32_t* dst_xrgb, int32_t dst_stride_px,
    int32_t width, int32_t height, int32_t bt709, int32_t threads
) {
    if (!src_y || !src_uv || !dst_xrgb || width < 2 || height < 2) return -1;
    if (src_y_stride < width || src_uv_stride < ((width + 1) & ~1) || dst_stride_px < width) return -2;
    yuv_to_xrgb_ctx ctx;
    ctx.src_y = src_y; ctx.src_uv = src_uv; ctx.dst_xrgb = dst_xrgb;
    ctx.src_y_stride = src_y_stride; ctx.src_uv_stride = src_uv_stride; ctx.dst_stride_px = dst_stride_px;
    ctx.width = width; ctx.height = height; ctx.bt709 = bt709 ? 1 : 0; ctx.is_nv12 = 1;
    ctx.use_asm = (FUJI_HAS_AVX2_ASM && get_simd_level() >= FUJI_ISP_SIMD_AVX2) ? 1 : 0;
    int32_t ntasks = resolve_threads_heavy(threads, height, 128);
    pool_parallel_run(ntasks, yuv_to_xrgb_worker, &ctx);
    return 0;
}
