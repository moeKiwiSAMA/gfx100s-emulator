#include "fuji_dynarmic.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include <dynarmic/frontend/A32/a32_ir_emitter.h>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/arch_version.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <dynarmic/interface/halt_reason.h>
#include <dynarmic/ir/terminal.h>

#include <dynarmic/a32_sys/cp15.hpp>
#include <dynarmic/a32_sys/exceptions.hpp>
#include <dynarmic/a32_sys/gic_v2_fastpath.hpp>
#include "fuji_mmu_tlb.hpp"
#include "fuji_avx2_asm.h"
#include <dynarmic/a32_sys/mmio_fastpath.hpp>

#if !defined(FUJI_HAVE_AVX2_ASM)
extern "C" {
void fuji_avx2_tlb_flush_all_u64(uint64_t* entries, size_t count) {
    if (count != 0u) std::memset(entries, 0, count * sizeof(uint64_t));
}
void fuji_avx2_tlb_flush_asid(uint64_t* tags, uint64_t* vals, size_t count,
                              uint64_t asid_mask, uint64_t asid_match) {
    for (size_t i = 0u; i < count; ++i) {
        if ((tags[i] & asid_mask) == asid_match) {
            tags[i] = 0ull;
            if (vals != nullptr) vals[i] = 0ull;
        }
    }
}
void* fuji_avx2_memcpy(void* dst, const void* src, size_t n) {
    if (n != 0u && dst != src) std::memcpy(dst, src, n);
    return dst;
}
void* fuji_avx2_memset32(void* dst, uint32_t val, size_t count) {
    auto* p = static_cast<uint8_t*>(dst);
    for (size_t i = 0u; i < count; ++i) {
        std::memcpy(p + (i << 2), &val, 4u);
    }
    return dst;
}
void fuji_avx2_copy2d(void* dst, size_t dst_stride, const void* src, size_t src_stride,
                      size_t row_bytes, size_t rows) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t r = 0u; r < rows; ++r) {
        if (row_bytes != 0u) std::memcpy(d, s, row_bytes);
        d += dst_stride;
        s += src_stride;
    }
}
int fuji_avx2_memeq(const void* a, const void* b, size_t n) {
    return (n == 0u || a == b || std::memcmp(a, b, n) == 0) ? 1 : 0;
}
}
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef near
#undef far
#elif defined(__linux__)
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#endif

using namespace Dynarmic::A32Sys;

static_assert(FUJI_DYN_PERM_READ == PERM_READ, "PERM_READ ABI mismatch");
static_assert(FUJI_DYN_PERM_WRITE == PERM_WRITE, "PERM_WRITE ABI mismatch");
static_assert(FUJI_DYN_PERM_EXEC == PERM_EXEC, "PERM_EXEC ABI mismatch");
static_assert(FUJI_DYN_MODE_USR == MODE_USR && FUJI_DYN_MODE_SVC == MODE_SVC &&
              FUJI_DYN_MODE_IRQ == MODE_IRQ && FUJI_DYN_MODE_FIQ == MODE_FIQ &&
              FUJI_DYN_MODE_ABT == MODE_ABT && FUJI_DYN_MODE_UND == MODE_UND &&
              FUJI_DYN_MODE_SYS == MODE_SYS, "ARM mode ABI mismatch");
static_assert(FUJI_DYN_BANKED_SPSR == BANKED_SPSR, "BANKED_SPSR ABI mismatch");
static_assert(FUJI_DYN_TIMER_CHANNELS == TimerShadowBank<FUJI_DYN_TIMER_CHANNELS>::MAX_CHANNELS, "Timer channels mismatch");
static_assert(FUJI_DYN_RO_MMIO_SLOTS == RoMmioShadowTable<FUJI_DYN_RO_MMIO_SLOTS>::CAPACITY, "RO-MMIO slots mismatch");
static_assert(sizeof(FujiDynGicCoreShadow) == sizeof(GicV2CoreShadow), "FujiDynGicCoreShadow size mismatch");
static_assert(sizeof(FujiDynGicShadow) == sizeof(GicV2ShadowState), "FujiDynGicShadow size mismatch");
static_assert(offsetof(FujiDynGicShadow, cores) == offsetof(GicV2ShadowState, cores), "FujiDynGicShadow::cores offset mismatch");

/* ============================================================================
 * DYN-V3 Hardware 4 GiB Fastmem Arena + Async-Signal-Safe JVM SIGSEGV Wrapper
 * ============================================================================ */

namespace {

constexpr uint64_t FASTMEM_ARENA_BYTES = 0x100010000ull; /* 4 GiB + 64 KiB guard (64 KiB gran for Win32 placeholders) */
constexpr uint64_t FASTMEM_RAM_FD_BYTES = 0x200000000ull; /* 8 GiB sparse physical RAM backing (UMC0 + UMC1..3 LPAE) */
#ifdef MADV_HUGEPAGE
constexpr uint32_t THP_MIN_BYTES = 2u * 1024u * 1024u;
#endif

static inline void fuji_cpu_pause() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

#ifdef _WIN32
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x40000000UL
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000UL
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002UL
#endif

struct WinFastmemApis {
    using PFN_VirtualAlloc2 = PVOID (WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
    using PFN_MapViewOfFile3 = PVOID (WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
    using PFN_UnmapViewOfFile2 = BOOL (WINAPI*)(HANDLE, PVOID, ULONG);
    PFN_VirtualAlloc2 virtual_alloc2 = nullptr;
    PFN_MapViewOfFile3 map_view_of_file3 = nullptr;
    PFN_UnmapViewOfFile2 unmap_view_of_file2 = nullptr;
    bool resolved = false;

    bool init() {
        if (resolved) return virtual_alloc2 && map_view_of_file3 && unmap_view_of_file2;
        resolved = true;
        HMODULE kb = GetModuleHandleA("kernelbase.dll");
        if (!kb) kb = LoadLibraryA("kernelbase.dll");
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        auto load_fn = [&](const char* name) -> FARPROC {
            FARPROC p = kb ? GetProcAddress(kb, name) : nullptr;
            if (!p && k32) p = GetProcAddress(k32, name);
            return p;
        };
        virtual_alloc2 = reinterpret_cast<PFN_VirtualAlloc2>(reinterpret_cast<void*>(load_fn("VirtualAlloc2")));
        map_view_of_file3 = reinterpret_cast<PFN_MapViewOfFile3>(reinterpret_cast<void*>(load_fn("MapViewOfFile3")));
        unmap_view_of_file2 = reinterpret_cast<PFN_UnmapViewOfFile2>(reinterpret_cast<void*>(load_fn("UnmapViewOfFile2")));
        return virtual_alloc2 && map_view_of_file3 && unmap_view_of_file2;
    }
};

WinFastmemApis g_win_fm_apis;
#endif

enum FastmemProt : uint8_t {
    FM_NONE = 0,
    FM_RO = 1,
    FM_RW = 2,
    FM_MIXED = 3,
};

#if defined(__linux__)
constexpr size_t MAX_FASTMEM_SLOTS = 64;
std::atomic<uintptr_t> g_fastmem_bases[MAX_FASTMEM_SLOTS]{};
std::mutex g_sig_mutex;
bool g_sig_wrapped = false;
bool g_sig_jvm_captured = false;
uint32_t g_live_sig_engines = 0u;
struct sigaction g_jvm_segv{};
struct sigaction g_dynarmic_segv{};

void fuji_segv_action(int sig, siginfo_t* info, void* uctx) {
    const uintptr_t fault = info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0u;
    if (fault != 0u) {
        for (size_t i = 0; i < MAX_FASTMEM_SLOTS; ++i) {
            const uintptr_t base = g_fastmem_bases[i].load(std::memory_order_acquire);
            if (base != 0u && fault >= base && (fault - base) < FASTMEM_ARENA_BYTES) {
                if ((g_dynarmic_segv.sa_flags & SA_SIGINFO) != 0 && g_dynarmic_segv.sa_sigaction != nullptr) {
                    g_dynarmic_segv.sa_sigaction(sig, info, uctx);
                    return;
                }
                break;
            }
        }
    }
    /* Non-fastmem fault (e.g. HotSpot JVM implicit null-check, safepoint poll, GC barrier):
     * chain silently & lock-free directly to the saved prior handler. */
    if ((g_jvm_segv.sa_flags & SA_SIGINFO) != 0 && g_jvm_segv.sa_sigaction != nullptr) {
        g_jvm_segv.sa_sigaction(sig, info, uctx);
        return;
    }
    if (g_jvm_segv.sa_handler == SIG_IGN) {
        return;
    }
    if (g_jvm_segv.sa_handler != SIG_DFL && g_jvm_segv.sa_handler != nullptr) {
        g_jvm_segv.sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

void fuji_sig_before_jit_create() {
    std::lock_guard<std::mutex> lock(g_sig_mutex);
    if (!g_sig_jvm_captured) {
        if (sigaction(SIGSEGV, nullptr, &g_jvm_segv) == 0) {
            g_sig_jvm_captured = true;
        }
    }
}

void fuji_sig_after_jit_create() {
    std::lock_guard<std::mutex> lock(g_sig_mutex);
    ++g_live_sig_engines;
    if (g_sig_wrapped) return;
    struct sigaction cur{};
    if (sigaction(SIGSEGV, nullptr, &cur) != 0) return;
    if ((cur.sa_flags & SA_SIGINFO) != 0 && cur.sa_sigaction != nullptr &&
        cur.sa_sigaction != g_jvm_segv.sa_sigaction && cur.sa_sigaction != &fuji_segv_action) {
        g_dynarmic_segv = cur;
    }
    if ((g_dynarmic_segv.sa_flags & SA_SIGINFO) != 0 && g_dynarmic_segv.sa_sigaction != nullptr) {
        struct sigaction wrapper{};
        wrapper.sa_sigaction = &fuji_segv_action;
        wrapper.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
        sigemptyset(&wrapper.sa_mask);
        if (sigaction(SIGSEGV, &wrapper, nullptr) == 0) {
            g_sig_wrapped = true;
        }
    }
}

void fuji_sig_on_engine_destroy() {
    std::lock_guard<std::mutex> lock(g_sig_mutex);
    if (g_live_sig_engines > 0u) --g_live_sig_engines;
    if (g_live_sig_engines == 0u && g_sig_wrapped && g_sig_jvm_captured) {
        if (sigaction(SIGSEGV, &g_jvm_segv, nullptr) == 0) {
            g_sig_wrapped = false;
        }
    }
}

int fuji_register_fastmem_slot(uintptr_t base) {
    for (size_t i = 0; i < MAX_FASTMEM_SLOTS; ++i) {
        uintptr_t expected = 0u;
        if (g_fastmem_bases[i].compare_exchange_strong(expected, base, std::memory_order_release)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void fuji_unregister_fastmem_slot(int slot) {
    if (slot >= 0 && static_cast<size_t>(slot) < MAX_FASTMEM_SLOTS) {
        g_fastmem_bases[slot].store(0u, std::memory_order_release);
    }
}

int fuji_create_memfd() {
#if defined(SYS_memfd_create)
    return static_cast<int>(syscall(SYS_memfd_create, "fuji_lpddr4", MFD_CLOEXEC));
#else
    return -1;
#endif
}

void fuji_apply_thp_to_jit_code_caches() {
#ifdef MADV_HUGEPAGE
    FILE* fp = std::fopen("/proc/self/maps", "r");
    if (!fp) return;
    char line[512];
    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        unsigned long long start = 0, end = 0;
        char perms[8]{};
        int consumed = 0;
        if (std::sscanf(line, "%llx-%llx %7s %*x %*x:%*x %*u %n", &start, &end, perms, &consumed) >= 3) {
            const uint64_t len = (end > start) ? (end - start) : 0ull;
            if (len >= 32ull * 1024ull * 1024ull && perms[2] == 'x') {
                const char* tail = line + consumed;
                while (*tail == ' ' || *tail == '\t') ++tail;
                if (*tail == '\0' || *tail == '\n') {
                    (void)madvise(reinterpret_cast<void*>(static_cast<uintptr_t>(start)),
                                  static_cast<size_t>(len), MADV_HUGEPAGE);
                }
            }
        }
    }
    std::fclose(fp);
#endif
}
#endif

struct FastmemRegion {
    uint64_t base = 0u;
    uint64_t size = 0u;
    uint64_t end = 0u;
    uint64_t fm_mapped_size = 0u; /* prefix length mapped into 4 GiB Fastmem views (0 for >= 4 GiB LPAE RAM) */
    uint8_t* host_rw = nullptr;
    uint32_t perms = PERM_ALL;
    bool from_ram_fd = false;
#ifdef _WIN32
    HANDLE map_handle = nullptr;
#endif
};

struct PageWatchBitmap {
    alignas(8) std::array<uint64_t, 16384> words{};
    std::atomic<uint32_t> min_page{0xFFFFFFFFu};
    std::atomic<uint32_t> max_page{0u};

    inline bool mark(uint32_t page) {
        const uint32_t p = page & 0xFFFFFu;
        const uint64_t bit = 1ull << (p & 63u);
        std::atomic_ref<uint64_t> word(words[p >> 6]);
        if ((word.load(std::memory_order_acquire) & bit) != 0ull) [[likely]] {
            return false;
        }
        uint32_t cur_min = min_page.load(std::memory_order_relaxed);
        while (p < cur_min && !min_page.compare_exchange_weak(cur_min, p, std::memory_order_release, std::memory_order_relaxed)) {}
        uint32_t cur_max = max_page.load(std::memory_order_relaxed);
        while (p > cur_max && !max_page.compare_exchange_weak(cur_max, p, std::memory_order_release, std::memory_order_relaxed)) {}
        const uint64_t prev = word.fetch_or(bit, std::memory_order_seq_cst);
        return (prev & bit) == 0ull;
    }

    inline bool contains(uint32_t page) const {
        const uint32_t p = page & 0xFFFFFu;
        return (std::atomic_ref<uint64_t>(const_cast<uint64_t&>(words[p >> 6]))
                    .load(std::memory_order_acquire) & (1ull << (p & 63u))) != 0ull;
    }

    inline bool has_range(uint32_t base, uint32_t size) const {
        if (size == 0u) return false;
        const uint32_t first_p = base >> 12;
        const uint64_t end_addr = static_cast<uint64_t>(base) + size - 1ull;
        const uint32_t last_p = static_cast<uint32_t>(end_addr > 0xFFFFFFFFull ? 0xFFFFFu : (end_addr >> 12));
        const uint32_t min_p = min_page.load(std::memory_order_acquire);
        const uint32_t max_p = max_page.load(std::memory_order_acquire);
        if (last_p < min_p || first_p > max_p) return false;
        const uint32_t w0 = first_p >> 6;
        const uint32_t w1 = last_p >> 6;
        for (uint32_t w = w0; w <= w1; ++w) {
            uint64_t mask = ~0ull;
            if (w == w0) mask &= (~0ull << (first_p & 63u));
            if (w == w1) {
                const uint32_t hi = last_p & 63u;
                if (hi < 63u) mask &= ((1ull << (hi + 1u)) - 1ull);
            }
            const uint64_t val = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(words[w]))
                                     .load(std::memory_order_acquire);
            if ((val & mask) != 0ull) return true;
        }
        return false;
    }

    inline bool has_and_clear_range(uint32_t base, uint32_t size) {
        if (size == 0u) return false;
        const uint32_t first_p = base >> 12;
        const uint64_t end_addr = static_cast<uint64_t>(base) + size - 1ull;
        const uint32_t last_p = static_cast<uint32_t>(end_addr > 0xFFFFFFFFull ? 0xFFFFFu : (end_addr >> 12));
        const uint32_t min_p = min_page.load(std::memory_order_acquire);
        const uint32_t max_p = max_page.load(std::memory_order_acquire);
        if (last_p < min_p || first_p > max_p) return false;
        const uint32_t w0 = first_p >> 6;
        const uint32_t w1 = last_p >> 6;
        bool any = false;
        for (uint32_t w = w0; w <= w1; ++w) {
            uint64_t mask = ~0ull;
            if (w == w0) mask &= (~0ull << (first_p & 63u));
            if (w == w1) {
                const uint32_t hi = last_p & 63u;
                if (hi < 63u) mask &= ((1ull << (hi + 1u)) - 1ull);
            }
            std::atomic_ref<uint64_t> word(words[w]);
            if ((word.load(std::memory_order_acquire) & mask) == 0ull) continue;
            const uint64_t cur = word.fetch_and(~mask, std::memory_order_acq_rel);
            if ((cur & mask) != 0ull) {
                any = true;
            }
        }
        return any;
    }

    inline void clear_all() {
        const uint32_t min_p = min_page.load(std::memory_order_acquire);
        const uint32_t max_p = max_page.load(std::memory_order_acquire);
        if (min_p <= max_p) {
            const uint32_t w0 = min_p >> 6;
            const uint32_t w1 = std::min<uint32_t>(16383u, max_p >> 6);
            fuji_avx2_tlb_flush_all_u64(&words[w0], static_cast<size_t>(w1 - w0 + 1u));
            std::atomic_thread_fence(std::memory_order_release);
        }
        min_page.store(0xFFFFFFFFu, std::memory_order_release);
        max_page.store(0u, std::memory_order_release);
    }
};

struct CodeInvalRange {
    uint32_t va = 0u;
    uint32_t size = 0u;
};

struct FastmemSyncSig {
    alignas(4) uint32_t valid = 0u;
    bool mmu_on = false;
    bool user_mode = false;
    bool strict_align = false;
    uint32_t sctlr_bits = 0u;
    uint64_t ttbr0_64 = 0u;
    uint64_t ttbr1_64 = 0u;
    uint32_t ttbcr = 0u;
    uint32_t dacr = 0u;
    uint32_t prrr = 0u;
    uint32_t nmrr = 0u;
    uint32_t bus_gen = 0u;
};

struct L2TableWatch {
    uint32_t base_1k = 0u; /* ARMv7 1 KiB coarse L2 page table base (phys_addr >> 10) */
    uint32_t sec = 0u;     /* 1 MiB virtual section index (0..4095) */
};

struct LpaeTableWatch {
    uint64_t table_base = 0u;
    uint32_t table_bytes = 0u;
    uint32_t va_base = 0u;
    uint32_t slot_span = 0u; /* 1 GiB (L1), 2 MiB (L2), or 4 KiB (L3) */
    uint8_t level = 0u;
};

struct MixedL2CacheEntry {
    uint32_t sec = 0u;
    std::array<uint8_t, 256> page_prot{};
};

struct FastmemCoreView {
    uint8_t* base = nullptr;
#if defined(__linux__)
    int sig_slot = -1;
#endif
    std::array<uint8_t, 4096> sec_base_prot{};
    std::array<uint64_t, 16384> protected_4k_pages{};
    std::vector<uint32_t> ro_4k_pages;
    std::vector<MixedL2CacheEntry> mixed_l2_cache;
    uint32_t last_l1_page = 0xFFFFFFFFu;
    std::vector<uint32_t> last_l2_pages;
    std::vector<L2TableWatch> last_l2_tables;
    bool l2_tables_complete = false;
    bool last_is_lpae = false;
    std::vector<uint64_t> last_lpae_pt_pages;
    std::vector<LpaeTableWatch> last_lpae_tables;
    std::vector<uint32_t> tracked_low_pt_pages;
    std::vector<uint64_t> high_pt_pages;
    std::atomic<uint64_t> view_lpae_epoch{0u};
    bool lpae_tables_complete = false;
    bool needs_ro_reset = false;
    bool has_mode_sensitive_fm = false;
    alignas(4) uint32_t pt_dirty = 0u;
    FastmemSyncSig sig{};

    inline MixedL2CacheEntry* find_mixed_l2(uint32_t sec) {
        for (auto& e : mixed_l2_cache) {
            if (e.sec == sec) return &e;
        }
        return nullptr;
    }

    inline const MixedL2CacheEntry* find_mixed_l2(uint32_t sec) const {
        for (const auto& e : mixed_l2_cache) {
            if (e.sec == sec) return &e;
        }
        return nullptr;
    }

    inline void erase_mixed_l2(uint32_t sec) {
        for (size_t i = 0; i < mixed_l2_cache.size(); ++i) {
            if (mixed_l2_cache[i].sec == sec) {
                mixed_l2_cache[i] = mixed_l2_cache.back();
                mixed_l2_cache.pop_back();
                return;
            }
        }
    }

    inline bool is_page_protected(uint32_t page) const {
        const uint32_t p = page & 0xFFFFFu;
        return (protected_4k_pages[p >> 6] & (1ull << (p & 63u))) != 0ull;
    }

    inline void mark_page_protected(uint32_t page) {
        const uint32_t p = page & 0xFFFFFu;
        const uint64_t bit = 1ull << (p & 63u);
        uint64_t& w = protected_4k_pages[p >> 6];
        if ((w & bit) == 0ull) {
            w |= bit;
            ro_4k_pages.push_back(p);
        }
    }

    inline void clear_protected_pages_fast() {
        for (uint32_t p : ro_4k_pages) {
            protected_4k_pages[p >> 6] &= ~(1ull << (p & 63u));
        }
        ro_4k_pages.clear();
    }
};

/* Rare-path invalidation telemetry (relaxed atomics, incremented only on JIT-cache wipe / range
 * invalidate / Fastmem resync paths: ZERO cost on the hot JIT execution path). */
std::atomic<uint64_t> g_fastmem_mprotect_calls{0};

struct JitStatsCounters {
    std::atomic<uint64_t> clear_total{0}, clear_iciallu{0}, clear_pt_dirty{0}, clear_sctlr_tlb{0},
        clear_host_api{0}, clear_xcore_apply{0}, invalidate_range_total{0}, fastmem_invalidate_all_total{0},
        fastmem_invalidate_nanos{0}, pt_write_code_dirty_total{0};
    /* 0 = code write / unknown, 1 = page-table write overlapping translated code, 2 = SCTLR/TTBR/CONTEXTIDR */
    std::atomic<uint32_t> last_dirty_cause{0};

    std::atomic<uint64_t>& take_icache_reason_counter() {
        switch (last_dirty_cause.exchange(0u, std::memory_order_relaxed)) {
        case 1u: return clear_pt_dirty;
        case 2u: return clear_sctlr_tlb;
        default: return clear_iciallu;
        }
    }
};

#define FUJI_JIT_CLEAR_CTR(eng, ctr) \
    ((eng)->fastmem.jit_stats.clear_total.fetch_add(1u, std::memory_order_relaxed), \
     (ctr).fetch_add(1u, std::memory_order_relaxed))
#define FUJI_JIT_CLEAR(eng, field) FUJI_JIT_CLEAR_CTR(eng, (eng)->fastmem.jit_stats.field)
#define FUJI_JIT_RANGE(eng) \
    ((eng)->fastmem.jit_stats.invalidate_range_total.fetch_add(1u, std::memory_order_relaxed))

struct FujiFastmemArena {
    JitStatsCounters jit_stats;
    uint32_t num_views = 0u;
    bool dual_view = false;
    uint32_t bus_gen = 0u;
#if defined(__linux__)
    int ram_fd = -1;
    uint64_t ram_fd_bytes = 0u;
#endif
    std::array<FastmemCoreView, FUJI_DYN_MAX_CORES> views{};
    std::vector<FastmemRegion> regions;
    std::unique_ptr<std::array<std::atomic<uint8_t>, (1u << 20)>> arena_pt_watch_mask;
    std::atomic<uint32_t> high_pt_watch_views_mask{0u};
    mutable std::mutex high_pt_lock;

    bool init(uint32_t core_count) {
        const uint32_t clamped = std::max<uint32_t>(1u, std::min<uint32_t>(core_count, FUJI_DYN_MAX_CORES));
        arena_pt_watch_mask = std::make_unique<std::array<std::atomic<uint8_t>, (1u << 20)>>();
        for (auto& a : *arena_pt_watch_mask) {
            a.store(0u, std::memory_order_relaxed);
        }
        high_pt_watch_views_mask.store(0u, std::memory_order_relaxed);
        for (auto& v : views) {
            v.base = nullptr;
#if defined(__linux__)
            v.sig_slot = -1;
#endif
            v.sec_base_prot.fill(FM_NONE);
            v.protected_4k_pages.fill(0ull);
            v.ro_4k_pages.clear();
            v.mixed_l2_cache.clear();
            v.ro_4k_pages.reserve(1024);
            v.last_l1_page = 0xFFFFFFFFu;
            v.last_l2_pages.clear();
            v.last_l2_tables.clear();
            v.l2_tables_complete = false;
            v.last_is_lpae = false;
            v.last_lpae_pt_pages.clear();
            v.last_lpae_tables.clear();
            v.tracked_low_pt_pages.clear();
            v.high_pt_pages.clear();
            v.view_lpae_epoch.store(0u, std::memory_order_relaxed);
            v.lpae_tables_complete = false;
            v.needs_ro_reset = false;
            v.has_mode_sensitive_fm = false;
            v.pt_dirty = false;
            v.sig = FastmemSyncSig{};
        }
#if defined(__linux__)
        ram_fd = fuji_create_memfd();
        if (ram_fd < 0) return false;
        ram_fd_bytes = FASTMEM_RAM_FD_BYTES;
        if (ftruncate(ram_fd, static_cast<off_t>(ram_fd_bytes)) != 0) {
            ram_fd_bytes = 0x100000000ull;
            if (ftruncate(ram_fd, static_cast<off_t>(ram_fd_bytes)) != 0) {
                close(ram_fd);
                ram_fd = -1;
                ram_fd_bytes = 0u;
                return false;
            }
        }
        for (uint32_t i = 0u; i < clamped; ++i) {
            void* p = mmap(nullptr, static_cast<size_t>(FASTMEM_ARENA_BYTES), PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (p == MAP_FAILED) {
                destroy();
                return false;
            }
            views[i].base = static_cast<uint8_t*>(p);
            views[i].sig_slot = fuji_register_fastmem_slot(reinterpret_cast<uintptr_t>(p));
            if (views[i].sig_slot < 0) {
                destroy();
                return false;
            }
            num_views = i + 1u;
        }
        dual_view = true;
        return true;
#elif defined(_WIN32)
        if (!g_win_fm_apis.init()) return false;
        for (uint32_t i = 0u; i < clamped; ++i) {
            void* p = g_win_fm_apis.virtual_alloc2(
                GetCurrentProcess(), nullptr, static_cast<SIZE_T>(FASTMEM_ARENA_BYTES),
                MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0u);
            if (p == nullptr) {
                destroy();
                return false;
            }
            views[i].base = static_cast<uint8_t*>(p);
            num_views = i + 1u;
        }
        dual_view = true;
        return true;
#else
        (void)clamped;
        return false;
#endif
    }

    ~FujiFastmemArena() {
        destroy();
    }

    void destroy() {
#if defined(__linux__)
        for (const auto& r : regions) {
            if (r.host_rw != nullptr) {
                munmap(r.host_rw, r.size);
            }
        }
        regions.clear();
        for (auto& v : views) {
            if (v.sig_slot >= 0) {
                fuji_unregister_fastmem_slot(v.sig_slot);
                v.sig_slot = -1;
            }
            if (v.base != nullptr) {
                munmap(v.base, static_cast<size_t>(FASTMEM_ARENA_BYTES));
                v.base = nullptr;
            }
            v.sig.valid = false;
        }
        if (ram_fd >= 0) {
            close(ram_fd);
            ram_fd = -1;
            ram_fd_bytes = 0u;
        }
#elif defined(_WIN32)
        for (const auto& r : regions) {
            if (r.fm_mapped_size > 0u) {
                for (uint32_t i = 0u; i < num_views; ++i) {
                    if (views[i].base != nullptr && g_win_fm_apis.unmap_view_of_file2 != nullptr) {
                        (void)g_win_fm_apis.unmap_view_of_file2(
                            GetCurrentProcess(), views[i].base + r.base, MEM_PRESERVE_PLACEHOLDER);
                    }
                }
            }
            if (r.host_rw != nullptr) {
                if (r.map_handle != nullptr) {
                    UnmapViewOfFile(r.host_rw);
                } else {
                    VirtualFree(r.host_rw, 0, MEM_RELEASE);
                }
            }
            if (r.map_handle != nullptr) {
                CloseHandle(r.map_handle);
            }
        }
        regions.clear();
        for (uint32_t i = 0u; i < num_views; ++i) {
            if (views[i].base != nullptr) {
                uint8_t* cur = views[i].base;
                uint8_t* const limit = views[i].base + FASTMEM_ARENA_BYTES;
                while (cur < limit) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(cur, &mbi, sizeof(mbi)) == 0 || mbi.RegionSize == 0) break;
                    if (mbi.State == MEM_RESERVE) {
                        (void)VirtualFree(mbi.BaseAddress, 0, MEM_RELEASE);
                    }
                    cur = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
                }
                views[i].base = nullptr;
            }
            views[i].sig.valid = false;
        }
#endif
        num_views = 0u;
        dual_view = false;
        for (auto& v : views) {
            v.tracked_low_pt_pages.clear();
            v.high_pt_pages.clear();
        }
        arena_pt_watch_mask.reset();
        high_pt_watch_views_mask.store(0u, std::memory_order_relaxed);
    }

    inline void set_view_pt_page(uint32_t vidx, FastmemCoreView& v, uint64_t ppage) {
        if (ppage < (1ull << 20)) {
            if (!arena_pt_watch_mask) return;
            const uint32_t p32 = static_cast<uint32_t>(ppage);
            const uint8_t bit = static_cast<uint8_t>(1u << vidx);
            const uint8_t prev = (*arena_pt_watch_mask)[p32].fetch_or(bit, std::memory_order_acq_rel);
            if ((prev & bit) == 0u) {
                v.tracked_low_pt_pages.push_back(p32);
            }
            return;
        }
        std::lock_guard<std::mutex> hlk(high_pt_lock);
        if (std::find(v.high_pt_pages.begin(), v.high_pt_pages.end(), ppage) == v.high_pt_pages.end()) {
            v.high_pt_pages.push_back(ppage);
            high_pt_watch_views_mask.fetch_or(1u << vidx, std::memory_order_acq_rel);
        }
    }

    inline void clear_view_pt_page(uint32_t vidx, FastmemCoreView& v, uint64_t ppage,
                                   std::atomic<uint8_t>* shared_pt_state) {
        if (ppage < (1ull << 20)) {
            if (!arena_pt_watch_mask) return;
            const uint32_t p32 = static_cast<uint32_t>(ppage);
            const uint8_t nbit = static_cast<uint8_t>(~(1u << vidx));
            const uint8_t next = static_cast<uint8_t>(
                (*arena_pt_watch_mask)[p32].fetch_and(nbit, std::memory_order_seq_cst) & nbit);
            for (size_t k = 0u; k < v.tracked_low_pt_pages.size(); ++k) {
                if (v.tracked_low_pt_pages[k] == p32) {
                    v.tracked_low_pt_pages[k] = v.tracked_low_pt_pages.back();
                    v.tracked_low_pt_pages.pop_back();
                    break;
                }
            }
            if (next == 0u && shared_pt_state != nullptr) {
                shared_pt_state[p32].store(0u, std::memory_order_seq_cst);
            }
            return;
        }
        std::lock_guard<std::mutex> hlk(high_pt_lock);
        for (size_t k = 0u; k < v.high_pt_pages.size(); ++k) {
            if (v.high_pt_pages[k] == ppage) {
                v.high_pt_pages[k] = v.high_pt_pages.back();
                v.high_pt_pages.pop_back();
                break;
            }
        }
        if (v.high_pt_pages.empty()) {
            high_pt_watch_views_mask.fetch_and(~(1u << vidx), std::memory_order_acq_rel);
        }
    }

    inline void clear_view_all_pt_pages(uint32_t vidx, FastmemCoreView& v) {
        if (arena_pt_watch_mask) {
            const uint8_t nbit = static_cast<uint8_t>(~(1u << vidx));
            for (uint32_t p32 : v.tracked_low_pt_pages) {
                (*arena_pt_watch_mask)[p32].fetch_and(nbit, std::memory_order_acq_rel);
            }
        }
        v.tracked_low_pt_pages.clear();
        {
            std::lock_guard<std::mutex> hlk(high_pt_lock);
            v.high_pt_pages.clear();
        }
        high_pt_watch_views_mask.fetch_and(~(1u << vidx), std::memory_order_acq_rel);
    }

    inline bool active() const { return num_views > 0u && views[0].base != nullptr; }

    inline uint32_t view_index(uint32_t core) const {
        return (dual_view && core < num_views) ? core : 0u;
    }

    inline uint8_t* core_base(uint32_t core) const {
        if (!active()) return nullptr;
        return views[view_index(core)].base;
    }

    inline void invalidate_core(uint32_t core, bool reset_ro = false) {
        if (!active()) return;
        FastmemCoreView& v = views[view_index(core)];
        std::atomic_ref<uint32_t>(v.sig.valid).store(0u, std::memory_order_release);
        std::atomic_ref<uint32_t>(v.pt_dirty).store(0u, std::memory_order_release);
        if (reset_ro) v.needs_ro_reset = true;
    }

    inline void reset_core_view(uint32_t core) {
        if (!active()) return;
        const uint32_t vidx = view_index(core);
        FastmemCoreView& v = views[vidx];
        std::atomic_ref<uint32_t>(v.sig.valid).store(0u, std::memory_order_release);
        std::atomic_ref<uint32_t>(v.pt_dirty).store(0u, std::memory_order_release);
        v.sig.mmu_on = false;
        v.last_l1_page = 0xFFFFFFFFu;
        v.last_l2_pages.clear();
        v.last_l2_tables.clear();
        v.l2_tables_complete = false;
        v.last_is_lpae = false;
        v.last_lpae_pt_pages.clear();
        v.last_lpae_tables.clear();
        clear_view_all_pt_pages(vidx, v);
        v.view_lpae_epoch.fetch_add(1u, std::memory_order_release);
        v.lpae_tables_complete = false;
        v.needs_ro_reset = true;
    }

    inline void mark_cp15_dirty_from_host(uint32_t core, bool mmu_on) {
        if (!active()) return;
        FastmemCoreView& v = views[view_index(core)];
        std::atomic_ref<uint32_t>(v.sig.valid).store(0u, std::memory_order_release);
        std::atomic_ref<uint32_t>(v.pt_dirty).store(0u, std::memory_order_release);
        v.sig.mmu_on = mmu_on;
        v.l2_tables_complete = false;
        v.lpae_tables_complete = false;
    }

    inline bool needs_resync_on_user_mode_switch(uint32_t core) const {
        if (!active()) return false;
        const FastmemCoreView& v = views[view_index(core)];
        return std::atomic_ref<uint32_t>(const_cast<uint32_t&>(v.sig.valid)).load(std::memory_order_acquire) == 0u ||
               v.has_mode_sensitive_fm;
    }

    inline void invalidate_all(bool reset_ro = false) {
        jit_stats.fastmem_invalidate_all_total.fetch_add(1u, std::memory_order_relaxed);
        for (uint32_t i = 0u; i < num_views; ++i) {
            std::atomic_ref<uint32_t>(views[i].sig.valid).store(0u, std::memory_order_release);
            std::atomic_ref<uint32_t>(views[i].pt_dirty).store(0u, std::memory_order_release);
            if (reset_ro) views[i].needs_ro_reset = true;
        }
    }

    inline bool is_core_synced_fast(uint32_t core, const FujiCp15State& cp15, bool user_mode) const {
        if (!active()) return true;
        const FastmemCoreView& v = views[view_index(core)];
        if (std::atomic_ref<uint32_t>(const_cast<uint32_t&>(v.sig.valid)).load(std::memory_order_acquire) == 0u) {
            return false;
        }
        const bool mmu_on = (cp15.sctlr & 1u) != 0u;
        const bool strict_align = (cp15.sctlr & 2u) != 0u;
        const uint32_t sctlr_bits = cp15.sctlr & ((1u << 29) | (1u << 28) | 3u);
        return v.sig.mmu_on == mmu_on && (!v.has_mode_sensitive_fm || v.sig.user_mode == user_mode) &&
               v.sig.strict_align == strict_align && v.sig.sctlr_bits == sctlr_bits &&
               v.sig.ttbr0_64 == cp15.ttbr0_64 && v.sig.ttbr1_64 == cp15.ttbr1_64 &&
               v.sig.ttbcr == cp15.ttbcr && v.sig.dacr == cp15.dacr &&
               v.sig.prrr == cp15.prrr && v.sig.nmrr == cp15.nmrr &&
               v.sig.bus_gen == bus_gen;
    }

    inline bool is_page_protected(uint32_t core, uint32_t page) const {
        if (!active()) return false;
        return views[view_index(core)].is_page_protected(page);
    }

    inline bool is_watched_pt_page(uint32_t core, uint64_t ppage) const {
        if (!active()) return false;
        const uint32_t vidx = view_index(core);
        if (ppage < (1ull << 20)) {
            if (!arena_pt_watch_mask) return false;
            return ((*arena_pt_watch_mask)[static_cast<uint32_t>(ppage)].load(std::memory_order_acquire) &
                    static_cast<uint8_t>(1u << vidx)) != 0u;
        }
        if ((high_pt_watch_views_mask.load(std::memory_order_acquire) & (1u << vidx)) == 0u) return false;
        std::lock_guard<std::mutex> hlk(high_pt_lock);
        for (uint64_t hp : views[vidx].high_pt_pages) {
            if (hp == ppage) return true;
        }
        return false;
    }

    inline bool is_any_core_watched_pt_page(uint64_t ppage) const {
        if (!active()) return false;
        if (ppage < (1ull << 20)) {
            if (!arena_pt_watch_mask) return false;
            return (*arena_pt_watch_mask)[static_cast<uint32_t>(ppage)].load(std::memory_order_acquire) != 0u;
        }
        if (high_pt_watch_views_mask.load(std::memory_order_acquire) == 0u) return false;
        std::lock_guard<std::mutex> hlk(high_pt_lock);
        for (uint32_t i = 0u; i < num_views; ++i) {
            for (uint64_t hp : views[i].high_pt_pages) {
                if (hp == ppage) return true;
            }
        }
        return false;
    }

    inline bool has_watched_pt_in_range(uint32_t core, uint64_t first_p, uint64_t last_p) const {
        if (!active()) return false;
        const uint32_t vidx = view_index(core);
        const FastmemCoreView& v = views[vidx];
        if (first_p < (1ull << 20) && arena_pt_watch_mask && (last_p - first_p) <= 256ull) {
            const uint32_t l32 = static_cast<uint32_t>(std::min<uint64_t>(last_p, 0xFFFFFull));
            const uint8_t bit = static_cast<uint8_t>(1u << vidx);
            for (uint32_t p = static_cast<uint32_t>(first_p); p <= l32; ++p) {
                if (((*arena_pt_watch_mask)[p].load(std::memory_order_acquire) & bit) != 0u) {
                    return true;
                }
            }
            if (last_p < (1ull << 20)) return false;
        }
        if (v.last_is_lpae) {
            auto it = std::lower_bound(v.last_lpae_pt_pages.begin(), v.last_lpae_pt_pages.end(), first_p);
            return it != v.last_lpae_pt_pages.end() && *it <= last_p;
        }
        if (first_p >= 0x100000ull) return false;
        const uint32_t f32 = static_cast<uint32_t>(first_p);
        const uint32_t l32 = static_cast<uint32_t>(std::min<uint64_t>(last_p, 0xFFFFFull));
        if (v.last_l1_page != 0xFFFFFFFFu && l32 >= v.last_l1_page && f32 <= v.last_l1_page + 3u) {
            return true;
        }
        for (uint32_t l2p : v.last_l2_pages) {
            if (l2p >= f32 && l2p <= l32) return true;
        }
        return false;
    }

    static inline void os_protect_raw(uint8_t* ptr, size_t len, uint8_t prot) {
        if (len == 0u) return;
#if defined(__linux__)
        int p = PROT_NONE;
        if (prot == FM_RO) p = PROT_READ;
        else if (prot == FM_RW) p = PROT_READ | PROT_WRITE;
        g_fastmem_mprotect_calls.fetch_add(1u, std::memory_order_relaxed);
        (void)mprotect(ptr, len, p);
#elif defined(_WIN32)
        DWORD p = PAGE_NOACCESS;
        if (prot == FM_RO) p = PAGE_READONLY;
        else if (prot == FM_RW) p = PAGE_READWRITE;
        DWORD old_p = 0;
        g_fastmem_mprotect_calls.fetch_add(1u, std::memory_order_relaxed);
        (void)VirtualProtect(ptr, len, p, &old_p);
#else
        (void)ptr; (void)len; (void)prot;
#endif
    }

    uint8_t* map_backing64(uint64_t phys_base, uint64_t size, uint32_t perms) {
        if (!active() || size == 0u || (phys_base & 0xFFFull) != 0u || (size & 0xFFFull) != 0u) return nullptr;
        if (phys_base >= PHYS_ADDR_LIMIT || size > (PHYS_ADDR_LIMIT - phys_base)) return nullptr;
        const uint64_t end = phys_base + size;
        for (const auto& r : regions) {
            if (phys_base < r.end && end > r.base) return nullptr;
        }
        const uint64_t fm_mapped = (phys_base < 0x100000000ull)
            ? (std::min<uint64_t>(end, 0x100000000ull) - phys_base)
            : 0ull;
#if defined(__linux__)
        const bool use_ram_fd = (ram_fd >= 0 && end <= ram_fd_bytes);
        if (fm_mapped > 0u && !use_ram_fd) return nullptr;
        void* host_rw = use_ram_fd
            ? mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED,
                   ram_fd, static_cast<off_t>(phys_base))
            : mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (host_rw == MAP_FAILED) return nullptr;
        if (fm_mapped > 0u) {
            const int fm_prot = ((perms & PERM_WRITE) != 0u) ? (PROT_READ | PROT_WRITE)
                              : (((perms & PERM_READ) != 0u) ? PROT_READ : PROT_NONE);
            for (uint32_t i = 0u; i < num_views; ++i) {
                void* fm = mmap(views[i].base + phys_base, static_cast<size_t>(fm_mapped), fm_prot,
                                MAP_SHARED | MAP_FIXED, ram_fd, static_cast<off_t>(phys_base));
                if (fm == MAP_FAILED) {
                    for (uint32_t j = 0u; j < i; ++j) {
                        (void)mmap(views[j].base + phys_base, static_cast<size_t>(fm_mapped), PROT_NONE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
                    }
                    munmap(host_rw, static_cast<size_t>(size));
                    return nullptr;
                }
#ifdef MADV_HUGEPAGE
                if (fm_mapped >= THP_MIN_BYTES) {
                    (void)madvise(fm, static_cast<size_t>(fm_mapped), MADV_HUGEPAGE);
                }
#endif
            }
        }
#ifdef MADV_HUGEPAGE
        if (size >= THP_MIN_BYTES) {
            (void)madvise(host_rw, static_cast<size_t>(size), MADV_HUGEPAGE);
        }
#endif
        FastmemRegion reg{phys_base, size, end, fm_mapped, static_cast<uint8_t*>(host_rw),
                          perms & PERM_ALL, use_ram_fd};
        regions.push_back(reg);
        std::sort(regions.begin(), regions.end(), [](const FastmemRegion& a, const FastmemRegion& b) { return a.base < b.base; });
        if (fm_mapped > 0u) {
            mark_sections_mixed_all(static_cast<uint32_t>(phys_base), static_cast<uint32_t>(fm_mapped));
            ++bus_gen;
            invalidate_all(true);
        }
        return reg.host_rw;
#elif defined(_WIN32)
        if (fm_mapped == 0u) {
            void* host_rw = VirtualAlloc(nullptr, static_cast<SIZE_T>(size), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (host_rw == nullptr) return nullptr;
            FastmemRegion reg{phys_base, size, end, 0ull, static_cast<uint8_t*>(host_rw), perms & PERM_ALL, false, nullptr};
            regions.push_back(reg);
            std::sort(regions.begin(), regions.end(), [](const FastmemRegion& a, const FastmemRegion& b) { return a.base < b.base; });
            return reg.host_rw;
        }
        if (end > 0x100000000ull) return nullptr;
        /* Windows placeholder splitting requires 64 KiB alignment/size */
        if ((phys_base & 0xFFFFu) != 0u || (size & 0xFFFFu) != 0u) return nullptr;
        const DWORD sz32 = static_cast<DWORD>(size);
        HANDLE hmap = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u, sz32, nullptr);
        if (hmap == nullptr) return nullptr;
        void* host_rw = MapViewOfFile(hmap, FILE_MAP_ALL_ACCESS, 0u, 0u, sz32);
        if (host_rw == nullptr) {
            CloseHandle(hmap);
            return nullptr;
        }
        const DWORD fm_prot = ((perms & PERM_WRITE) != 0u) ? PAGE_READWRITE
                            : (((perms & PERM_READ) != 0u) ? PAGE_READONLY : PAGE_NOACCESS);
        uint32_t mapped_views = 0u;
        for (uint32_t i = 0u; i < num_views; ++i) {
            (void)VirtualFree(views[i].base + phys_base, sz32, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
            void* fm = g_win_fm_apis.map_view_of_file3(
                hmap, GetCurrentProcess(), views[i].base + phys_base, 0ull, sz32,
                MEM_REPLACE_PLACEHOLDER, fm_prot, nullptr, 0u);
            if (fm == nullptr) {
                for (uint32_t j = 0u; j < mapped_views; ++j) {
                    (void)g_win_fm_apis.unmap_view_of_file2(
                        GetCurrentProcess(), views[j].base + phys_base, MEM_PRESERVE_PLACEHOLDER);
                }
                UnmapViewOfFile(host_rw);
                CloseHandle(hmap);
                return nullptr;
            }
            ++mapped_views;
        }
        FastmemRegion reg{phys_base, size, end, fm_mapped, static_cast<uint8_t*>(host_rw), perms & PERM_ALL, false, hmap};
        regions.push_back(reg);
        std::sort(regions.begin(), regions.end(), [](const FastmemRegion& a, const FastmemRegion& b) { return a.base < b.base; });
        mark_sections_mixed_all(static_cast<uint32_t>(phys_base), static_cast<uint32_t>(fm_mapped));
        ++bus_gen;
        invalidate_all(true);
        return reg.host_rw;
#else
        (void)perms;
        return nullptr;
#endif
    }

    uint8_t* map_backing(uint32_t phys_base, uint32_t size, uint32_t perms) {
        return map_backing64(static_cast<uint64_t>(phys_base), static_cast<uint64_t>(size), perms);
    }

    bool unmap_backing64(uint64_t phys_base, uint64_t size) {
        if (!active() || size == 0u) return false;
        const uint64_t end = phys_base + size;
        auto it = std::find_if(regions.begin(), regions.end(), [&](const FastmemRegion& r) {
            return r.base == phys_base && r.end == end;
        });
        if (it == regions.end()) return false;
        const uint64_t fm_mapped = it->fm_mapped_size;
#if defined(__linux__)
        if (fm_mapped > 0u) {
            for (uint32_t i = 0u; i < num_views; ++i) {
                (void)mmap(views[i].base + phys_base, static_cast<size_t>(fm_mapped), PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
            }
        }
        if (it->host_rw != nullptr) {
            munmap(it->host_rw, static_cast<size_t>(size));
        }
        if (it->from_ram_fd && ram_fd >= 0) {
            (void)fallocate(ram_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                            static_cast<off_t>(phys_base), static_cast<off_t>(size));
        }
#elif defined(_WIN32)
        if (fm_mapped > 0u) {
            for (uint32_t i = 0u; i < num_views; ++i) {
                (void)g_win_fm_apis.unmap_view_of_file2(
                    GetCurrentProcess(), views[i].base + phys_base, MEM_PRESERVE_PLACEHOLDER);
            }
        }
        if (it->host_rw != nullptr) {
            if (it->map_handle != nullptr) {
                UnmapViewOfFile(it->host_rw);
            } else {
                VirtualFree(it->host_rw, 0, MEM_RELEASE);
            }
        }
        if (it->map_handle != nullptr) {
            CloseHandle(it->map_handle);
        }
#endif
        regions.erase(it);
        if (fm_mapped > 0u) {
            mark_sections_mixed_all(static_cast<uint32_t>(phys_base), static_cast<uint32_t>(fm_mapped));
            ++bus_gen;
            invalidate_all(true);
        }
        return true;
    }

    bool unmap_backing(uint32_t phys_base, uint32_t size) {
        return unmap_backing64(static_cast<uint64_t>(phys_base), static_cast<uint64_t>(size));
    }

    void fast_zero_ram_backings() {
        for (const auto& r : regions) {
            if (!r.host_rw || r.size == 0u) continue;
#if defined(__linux__)
            if (r.from_ram_fd && ram_fd >= 0) {
                if (fallocate(ram_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                              static_cast<off_t>(r.base), static_cast<off_t>(r.size)) == 0) {
                    continue;
                }
            } else if (madvise(r.host_rw, static_cast<size_t>(r.size), MADV_DONTNEED) == 0) {
                continue;
            }
#endif
            const size_t qwords = static_cast<size_t>(r.size >> 3);
            if (qwords > 0u) {
                fuji_avx2_tlb_flush_all_u64(reinterpret_cast<uint64_t*>(r.host_rw), qwords);
            }
            if ((r.size & 7u) != 0u) {
                std::memset(r.host_rw + (qwords << 3), 0, static_cast<size_t>(r.size & 7u));
            }
        }
    }

    uint8_t* find_host_rw64(uint64_t phys_base) const {
        for (const auto& r : regions) {
            if (r.base == phys_base) return r.host_rw;
        }
        return nullptr;
    }

    uint8_t* find_host_rw(uint32_t phys_base) const {
        return find_host_rw64(static_cast<uint64_t>(phys_base));
    }

    void mark_sections_mixed_all(uint32_t start, uint32_t size) {
        if (size == 0u) return;
        const uint32_t s0 = start >> 20;
        const uint32_t s1 = static_cast<uint32_t>((static_cast<uint64_t>(start) + size - 1ull) >> 20);
        for (uint32_t i = 0u; i < num_views; ++i) {
            for (uint32_t s = s0; s <= s1 && s < 4096u; ++s) {
                views[i].sec_base_prot[s] = FM_MIXED;
                views[i].erase_mixed_l2(s);
            }
        }
    }

    void protect_mapped_span_view(const FastmemCoreView& v, uint32_t start, uint32_t len, uint8_t desired_prot) const {
        if (!v.base || len == 0u) return;
        const uint64_t span_s = start;
        const uint64_t span_e = span_s + len;
        for (const auto& r : regions) {
            if (r.fm_mapped_size == 0u) continue;
            const uint64_t r_fm_end = r.base + r.fm_mapped_size;
            if (r_fm_end <= span_s) continue;
            if (r.base >= span_e) break;
            const uint64_t s = std::max<uint64_t>(span_s, r.base);
            const uint64_t e = std::min<uint64_t>(span_e, r_fm_end);
            uint8_t eff = desired_prot;
            if (eff == FM_RW && (r.perms & PERM_WRITE) == 0u) {
                eff = ((r.perms & PERM_READ) != 0u) ? FM_RO : FM_NONE;
            } else if (eff == FM_RO && (r.perms & PERM_READ) == 0u) {
                eff = FM_NONE;
            }
            os_protect_raw(v.base + s, static_cast<size_t>(e - s), eff);
        }
    }

    /* Run-length coalesced mprotect over a sorted list of 4 KiB physical page numbers.
     * Merges contiguous [p, p+1, ..., p+k-1] into 1 mprotect() syscall instead of k syscalls. */
    void protect_sorted_ppages_view(const FastmemCoreView& v, const std::vector<uint32_t>& ppages, uint8_t desired_prot) const {
        if (!v.base || ppages.empty()) return;
        size_t i = 0u;
        const size_t n = ppages.size();
        while (i < n) {
            const uint32_t run_start = ppages[i];
            uint32_t run_end = run_start + 1u;
            ++i;
            while (i < n && ppages[i] <= run_end) {
                if (ppages[i] == run_end) ++run_end;
                ++i;
            }
            protect_mapped_span_view(v, run_start << 12, (run_end - run_start) << 12, desired_prot);
        }
    }

    void protect_pages_ro_all_coalesced(std::vector<uint32_t>& ppages, bool is_identity_va) {
        if (!active() || ppages.empty()) return;
        std::sort(ppages.begin(), ppages.end());
        ppages.erase(std::unique(ppages.begin(), ppages.end()), ppages.end());
        std::vector<uint32_t> to_prot;
        to_prot.reserve(ppages.size());
        for (uint32_t i = 0u; i < num_views; ++i) {
            FastmemCoreView& v = views[i];
            to_prot.clear();
            for (uint32_t ppage : ppages) {
                if (ppage >= (1u << 20)) continue;
                const uint32_t sec = ppage >> 8;
                bool need_prot = (v.sec_base_prot[sec] == FM_RW);
                if (!need_prot && v.sec_base_prot[sec] == FM_MIXED) {
                    if (is_identity_va) {
                        need_prot = true;
                    } else if (const auto* mc = v.find_mixed_l2(sec)) {
                        need_prot = (mc->page_prot[ppage & 0xFFu] == FM_RW);
                    }
                }
                if (need_prot && !v.is_page_protected(ppage)) {
                    to_prot.push_back(ppage);
                    v.mark_page_protected(ppage);
                }
            }
            if (!to_prot.empty()) {
                protect_sorted_ppages_view(v, to_prot, FM_RO);
            }
        }
    }

    inline void protect_page_ro_all(uint32_t ppage, bool is_identity_va) {
        if (!active() || ppage >= (1u << 20)) return;
        const uint32_t va = ppage << 12;
        const uint32_t sec = ppage >> 8;
        for (uint32_t i = 0u; i < num_views; ++i) {
            FastmemCoreView& v = views[i];
            bool need_prot = (v.sec_base_prot[sec] == FM_RW);
            if (!need_prot && v.sec_base_prot[sec] == FM_MIXED) {
                if (is_identity_va) {
                    need_prot = true;
                } else if (const auto* mc = v.find_mixed_l2(sec)) {
                    need_prot = (mc->page_prot[ppage & 0xFFu] == FM_RW);
                }
            }
            if (need_prot && !v.is_page_protected(ppage)) {
                protect_mapped_span_view(v, va, 4096u, FM_RO);
                v.mark_page_protected(ppage);
            }
        }
    }

    inline void on_dynamic_pt_watch(
        uint32_t core, uint64_t ppage64,
        const Dynarmic::A32Sys::ArmMmuTlb::LpaePtWatchMeta* lpae_meta = nullptr) {
        if (!active()) return;
        if (ppage64 < (1ull << 20)) {
            protect_page_ro_all(static_cast<uint32_t>(ppage64), false);
        }
        const uint32_t vidx = view_index(core);
        FastmemCoreView& v = views[vidx];
        if (!v.sig.mmu_on) return;
        const bool already_watched = is_watched_pt_page(core, ppage64);
        if (v.last_is_lpae) {
            bool added_table = false;
            if (lpae_meta != nullptr) {
                bool have_tbl = false;
                for (const auto& existing : v.last_lpae_tables) {
                    if (existing.table_base == lpae_meta->table_base &&
                        existing.va_base == lpae_meta->va_base &&
                        existing.level == lpae_meta->level) {
                        have_tbl = true;
                        break;
                    }
                }
                if (!have_tbl) {
                    v.last_lpae_tables.push_back(LpaeTableWatch{
                        lpae_meta->table_base, lpae_meta->table_bytes,
                        lpae_meta->va_base, lpae_meta->slot_span, lpae_meta->level});
                    added_table = true;
                }
            }
            if (already_watched && !added_table) return;
            if (!already_watched) {
                set_view_pt_page(vidx, v, ppage64);
                auto pos = std::lower_bound(v.last_lpae_pt_pages.begin(), v.last_lpae_pt_pages.end(), ppage64);
                if (pos == v.last_lpae_pt_pages.end() || *pos != ppage64) {
                    v.last_lpae_pt_pages.insert(pos, ppage64);
                }
                if (lpae_meta == nullptr) {
                    v.lpae_tables_complete = false;
                }
            }
        } else {
            if (already_watched) return;
            if (ppage64 < 0x100000ull) {
                const uint32_t p32 = static_cast<uint32_t>(ppage64);
                set_view_pt_page(vidx, v, ppage64);
                if (std::find(v.last_l2_pages.begin(), v.last_l2_pages.end(), p32) == v.last_l2_pages.end()) {
                    v.last_l2_pages.push_back(p32);
                }
                v.l2_tables_complete = false;
            }
        }
        std::atomic_ref<uint32_t>(v.pt_dirty).store(1u, std::memory_order_release);
    }

    inline bool is_pt_dirty(uint32_t core) const {
        if (!active()) return false;
        return std::atomic_ref<uint32_t>(const_cast<uint32_t&>(views[view_index(core)].pt_dirty)).load(std::memory_order_acquire) != 0u;
    }

    inline bool any_pt_dirty() const {
        for (uint32_t i = 0u; i < num_views; ++i) {
            if (std::atomic_ref<uint32_t>(const_cast<uint32_t&>(views[i].pt_dirty)).load(std::memory_order_acquire) != 0u) return true;
        }
        return false;
    }

    struct TargetedInvalList {
        std::array<CodeInvalRange, 256> items{};
        uint32_t count = 0u;
        bool overflow = false;

        uint32_t remaining() const {
            return static_cast<uint32_t>(items.size()) - count;
        }

        void add(uint32_t va, uint32_t size) {
            if (size == 0u || overflow) return;
            if (count > 0u) {
                CodeInvalRange& prev = items[count - 1u];
                if (static_cast<uint64_t>(prev.va) + prev.size == static_cast<uint64_t>(va)) {
                    prev.size += size;
                    return;
                }
            }
            if (count < items.size()) {
                items[count++] = CodeInvalRange{va, size};
            } else {
                overflow = true;
            }
        }
    };

    struct NewPtPagesList {
        std::array<uint64_t, 64> pages{};
        uint32_t count = 0u;
        std::vector<uint64_t> overflow;

        void add(uint64_t ppage) {
            for (uint32_t i = 0u; i < count; ++i) {
                if (pages[i] == ppage) return;
            }
            if (count < pages.size()) {
                pages[count++] = ppage;
                return;
            }
            if (std::find(overflow.begin(), overflow.end(), ppage) == overflow.end()) {
                overflow.push_back(ppage);
            }
        }
    };

    /* O(1) architectural fastpath when guest modifies an active L1/L2 page-table entry:
     * demote ONLY the affected 1 MiB section(s) to FM_NONE and defer full resync until TLBI/CP15.
     * Tracks exact 1 KiB ARMv7 L2 tables (up to 4 share one 4 KiB page) and returns true ONLY if
     * the modified VA range(s) contain translated code pages that require global invalidation
     * (LPAE updates targeted-invalidate via `targeted_inval` without dirtying the whole JIT cache). */
    template <typename BusT, typename HasExecVFn, typename ExecVPageFn, typename HasCodePFn>
    bool on_pt_write_o1(uint32_t writer_core, uint64_t phys_addr, uint32_t write_sz,
                        uint64_t old_val, uint64_t new_val, const FujiCp15State& cp15,
                        const BusT& bus, HasExecVFn&& has_exec_vrange,
                        ExecVPageFn&& has_and_clear_exec_vpage,
                        HasCodePFn&& has_code_prange,
                        TargetedInvalList& targeted_inval,
                        NewPtPagesList& newly_linked_pt_pages,
                        std::atomic<uint8_t>* shared_pt_state = nullptr) {
        (void)cp15;
        (void)writer_core;
        if (!active()) return true;
        const uint32_t wsize = std::max<uint32_t>(write_sz, 1u);
        bool any_active_view = false;
        bool touches_code = false;
        for (uint32_t i = 0u; i < num_views; ++i) {
            FastmemCoreView& v = views[i];
            if (!v.sig.mmu_on) continue;
            any_active_view = true;

            if (v.last_is_lpae) {
                const uint64_t slot_start = phys_addr & ~7ull;
                const uint64_t slot_end = (phys_addr + wsize + 7ull) & ~7ull;
                const bool partial_write = (wsize < 8u) || ((phys_addr & 7ull) != 0ull);
                bool matched_lpae = false;
                std::vector<LpaeTableWatch> pending_new_tables;
                std::vector<LpaeTableWatch> pending_remove_tables;
                std::vector<uint64_t> pending_new_pt_pages;
                auto queue_lpae_child = [&](uint64_t tbase, uint32_t tva, uint32_t tspan, uint8_t tlevel) {
                    for (const auto& existing : v.last_lpae_tables) {
                        if (existing.table_base == tbase && existing.va_base == tva && existing.level == tlevel) return;
                    }
                    for (const auto& queued : pending_new_tables) {
                        if (queued.table_base == tbase && queued.va_base == tva && queued.level == tlevel) return;
                    }
                    pending_new_tables.push_back(LpaeTableWatch{tbase, 4096u, tva, tspan, tlevel});
                    const uint64_t tpp = tbase >> 12;
                    if (tpp < (1ull << 20)) {
                        protect_page_ro_all(static_cast<uint32_t>(tpp), false);
                    }
                    newly_linked_pt_pages.add(tpp);
                    if (!std::binary_search(v.last_lpae_pt_pages.begin(), v.last_lpae_pt_pages.end(), tpp) &&
                        std::find(pending_new_pt_pages.begin(), pending_new_pt_pages.end(), tpp) == pending_new_pt_pages.end()) {
                        pending_new_pt_pages.push_back(tpp);
                    }
                };
                auto scan_l3_exec = [&](uint64_t l3_base, uint32_t l3_va_base) {
                    if (!has_exec_vrange(l3_va_base, 2u << 20)) return;
                    if (const auto* l3_ram = bus.find_ram(l3_base, 4096u)) {
                        const uint64_t* l3_entries = reinterpret_cast<const uint64_t*>(
                            l3_ram->ptr + (l3_base - l3_ram->base));
                        struct LocalRun { uint32_t va; uint32_t size; };
                        std::array<LocalRun, 8> runs{};
                        uint32_t run_count = 0u;
                        bool too_many_runs = false;
                        uint32_t min_va = 0xFFFFFFFFu;
                        uint32_t max_end = 0u;
                        for (uint32_t k = 0u; k < 512u; ++k) {
                            if ((l3_entries[k] & 1ull) == 0ull) continue;
                            const uint32_t page_va = l3_va_base + (k << 12);
                            if (!has_and_clear_exec_vpage(page_va, 4096u)) continue;
                            const uint32_t page_end = page_va + 4096u;
                            if (page_va < min_va) min_va = page_va;
                            if (page_end > max_end) max_end = page_end;
                            if (!too_many_runs) {
                                if (run_count > 0u && runs[run_count - 1u].va + runs[run_count - 1u].size == page_va) {
                                    runs[run_count - 1u].size += 4096u;
                                } else if (run_count < runs.size()) {
                                    runs[run_count++] = LocalRun{page_va, 4096u};
                                } else {
                                    too_many_runs = true;
                                }
                            }
                        }
                        if (min_va < max_end) {
                            if (!too_many_runs && targeted_inval.remaining() >= run_count + 16u) {
                                for (uint32_t r = 0u; r < run_count; ++r) {
                                    targeted_inval.add(runs[r].va, runs[r].size);
                                }
                            } else {
                                targeted_inval.add(min_va, max_end - min_va);
                            }
                            if (targeted_inval.overflow) touches_code = true;
                        }
                    } else if (has_and_clear_exec_vpage(l3_va_base, 2u << 20)) {
                        targeted_inval.add(l3_va_base, 2u << 20);
                        if (targeted_inval.overflow) touches_code = true;
                    }
                };
                auto scan_l2_exec_and_prune = [&](uint64_t l2_base, uint32_t l2_va_base, bool do_inval, bool do_prune) {
                    if (do_prune) {
                        pending_remove_tables.push_back(LpaeTableWatch{l2_base, 4096u, l2_va_base, 1u << 21, 2u});
                    }
                    const bool any_exec = do_inval && has_exec_vrange(l2_va_base, 1u << 30);
                    if (!do_prune && !any_exec) return;
                    if (const auto* l2_ram = bus.find_ram(l2_base, 4096u)) {
                        const uint64_t* l2_entries = reinterpret_cast<const uint64_t*>(
                            l2_ram->ptr + (l2_base - l2_ram->base));
                        for (uint32_t j = 0u; j < 512u; ++j) {
                            const uint64_t l2e = l2_entries[j];
                            const uint32_t l2_dt = static_cast<uint32_t>(l2e & 3ull);
                            if (l2_dt == 0u) continue;
                            const uint64_t l2_va64 = static_cast<uint64_t>(l2_va_base) +
                                (static_cast<uint64_t>(j) << 21);
                            if (l2_va64 >= 0x100000000ull) continue;
                            const uint32_t l2_va = static_cast<uint32_t>(l2_va64);
                            if (l2_dt == 3u) {
                                const uint64_t l3_base = l2e & 0x000000FFFFFFF000ull;
                                if (do_prune) {
                                    pending_remove_tables.push_back(LpaeTableWatch{l3_base, 4096u, l2_va, 4096u, 3u});
                                }
                                if (any_exec) {
                                    scan_l3_exec(l3_base, l2_va);
                                }
                            } else if (any_exec && l2_dt == 1u) {
                                if (has_and_clear_exec_vpage(l2_va, 1u << 21)) {
                                    targeted_inval.add(l2_va, 1u << 21);
                                    if (targeted_inval.overflow) touches_code = true;
                                }
                            }
                        }
                    } else if (any_exec && has_and_clear_exec_vpage(l2_va_base, 1u << 30)) {
                        touches_code = true;
                    }
                };
                for (const auto& t : v.last_lpae_tables) {
                    const uint64_t t_end = t.table_base + t.table_bytes;
                    if (slot_end <= t.table_base || slot_start >= t_end) continue;
                    matched_lpae = true;
                    bool view_fm_affected = false;
                    const uint64_t lo = std::max(slot_start, t.table_base);
                    const uint64_t hi = std::min(slot_end, t_end);
                    for (uint64_t slot_pa = lo; slot_pa < hi; slot_pa += 8ull) {
                        const uint32_t idx = static_cast<uint32_t>((slot_pa - t.table_base) >> 3);
                        const uint64_t va64 = static_cast<uint64_t>(t.va_base) +
                            static_cast<uint64_t>(idx) * static_cast<uint64_t>(t.slot_span);
                        if (va64 >= 0x100000000ull) continue;
                        const uint32_t va_base = static_cast<uint32_t>(va64);
                        if (t.level == 3u) {
                            const uint32_t sec = va_base >> 20;
                            const uint32_t page_in_sec = (va_base >> 12) & 0xFFu;
                            if (v.sec_base_prot[sec] == FM_MIXED) {
                                if (auto* mc = v.find_mixed_l2(sec)) {
                                    if (mc->page_prot[page_in_sec] != FM_NONE) {
                                        mc->page_prot[page_in_sec] = FM_NONE;
                                        protect_mapped_span_view(v, va_base, 4096u, FM_NONE);
                                        view_fm_affected = true;
                                    }
                                } else {
                                    protect_mapped_span_view(v, sec << 20, 1u << 20, FM_NONE);
                                    v.sec_base_prot[sec] = FM_NONE;
                                    view_fm_affected = true;
                                }
                            } else if (v.sec_base_prot[sec] != FM_NONE) {
                                protect_mapped_span_view(v, sec << 20, 1u << 20, FM_NONE);
                                v.sec_base_prot[sec] = FM_NONE;
                                view_fm_affected = true;
                            } else if (has_ram_in_section(sec) &&
                                       (partial_write ||
                                        ((new_val & 3ull) == 3ull &&
                                         (new_val & 0x000000FFFFFFF000ull) == static_cast<uint64_t>(va_base)))) {
                                view_fm_affected = true;
                            }
                            /* Only unmap / PA-remap / NX-or-PXN / AF-or-AP1 revocation on an existing valid PTE
                             * can invalidate live JIT blocks; 0 -> valid demand-paging preserves JIT caches. */
                            const bool was_valid = (old_val & 1ull) != 0ull;
                            if (was_valid &&
                                ((new_val & 1ull) == 0ull ||
                                 ((old_val ^ new_val) & 0x000000FFFFFFF003ull) != 0ull ||
                                 ((new_val & ~old_val) & ((1ull << 54) | (1ull << 53))) != 0ull ||
                                 ((old_val & ~new_val) & ((1ull << 10) | (1ull << 6))) != 0ull)) {
                                if (has_and_clear_exec_vpage(va_base, 4096u)) {
                                    targeted_inval.add(va_base, 4096u);
                                    if (targeted_inval.overflow) touches_code = true;
                                }
                            }
                        } else {
                            const uint32_t s0 = va_base >> 20;
                            const uint32_t s_count = t.slot_span >> 20;
                            const uint32_t s_end = std::min<uint32_t>(4096u, s0 + s_count);
                            bool span_has_ram = false;
                            for (uint32_t s = s0; s < s_end; ++s) {
                                if (v.sec_base_prot[s] != FM_NONE) {
                                    protect_mapped_span_view(v, s << 20, 1u << 20, FM_NONE);
                                    v.sec_base_prot[s] = FM_NONE;
                                    v.erase_mixed_l2(s);
                                    view_fm_affected = true;
                                }
                                if (!span_has_ram && has_ram_in_section(s)) {
                                    span_has_ram = true;
                                }
                            }
                            const uint32_t odt = static_cast<uint32_t>(old_val & 3ull);
                            const uint32_t ndt = static_cast<uint32_t>(new_val & 3ull);
                            if (!view_fm_affected && span_has_ram) {
                                if (partial_write || ndt == 3u) {
                                    view_fm_affected = true;
                                } else if (ndt == 1u) {
                                    const uint64_t bmask = (t.level == 1u) ? 0x000000FFC0000000ull : 0x000000FFFFE00000ull;
                                    if ((new_val & bmask) == static_cast<uint64_t>(va_base)) {
                                        view_fm_affected = true;
                                    }
                                }
                            }
                            const uint64_t old_child = (odt == 3u) ? (old_val & 0x000000FFFFFFF000ull) : 0ull;
                            const uint64_t new_child = (ndt == 3u) ? (new_val & 0x000000FFFFFFF000ull) : 0ull;
                            if (odt != 0u) {
                                if (t.level == 2u) {
                                    if (odt == 3u) {
                                        const bool table_changed = (ndt != 3u) || (new_child != old_child);
                                        const bool perm_tightened = (ndt == 3u) && (new_child == old_child) &&
                                            (((new_val & ~old_val) & ((1ull << 60) | (1ull << 59) | (1ull << 61))) != 0ull);
                                        if (table_changed) {
                                            pending_remove_tables.push_back(LpaeTableWatch{old_child, 4096u, va_base, 4096u, 3u});
                                            scan_l3_exec(old_child, va_base);
                                        } else if (perm_tightened) {
                                            scan_l3_exec(old_child, va_base);
                                        }
                                    } else if (odt == 1u &&
                                               (ndt != 1u ||
                                                ((old_val ^ new_val) & 0x000000FFFFE00003ull) != 0ull ||
                                                ((new_val & ~old_val) & ((1ull << 54) | (1ull << 53))) != 0ull ||
                                                ((old_val & ~new_val) & ((1ull << 10) | (1ull << 6))) != 0ull)) {
                                        if (has_and_clear_exec_vpage(va_base, 1u << 21)) {
                                            targeted_inval.add(va_base, 1u << 21);
                                            if (targeted_inval.overflow) touches_code = true;
                                        }
                                    }
                                } else if (t.level == 1u) {
                                    if (odt == 3u) {
                                        const bool table_changed = (ndt != 3u) || (new_child != old_child);
                                        const bool perm_tightened = (ndt == 3u) && (new_child == old_child) &&
                                            (((new_val & ~old_val) & ((1ull << 60) | (1ull << 59) | (1ull << 61))) != 0ull);
                                        if (table_changed) {
                                            scan_l2_exec_and_prune(old_child, va_base, true, true);
                                        } else if (perm_tightened) {
                                            scan_l2_exec_and_prune(old_child, va_base, true, false);
                                        }
                                    } else if (odt == 1u &&
                                               (ndt != 1u ||
                                                ((old_val ^ new_val) & 0x000000FFC0000003ull) != 0ull ||
                                                ((new_val & ~old_val) & ((1ull << 54) | (1ull << 53))) != 0ull ||
                                                ((old_val & ~new_val) & ((1ull << 10) | (1ull << 6))) != 0ull)) {
                                        if (has_and_clear_exec_vpage(va_base, t.slot_span)) {
                                            touches_code = true;
                                        }
                                    }
                                } else if (has_and_clear_exec_vpage(va_base, t.slot_span)) {
                                    touches_code = true;
                                }
                            }
                            if (ndt == 3u) {
                                const bool new_link = (odt != 3u) || (new_child != old_child);
                                if (t.level == 2u) {
                                    queue_lpae_child(new_child, va_base, 4096u, 3u);
                                    if (new_link) {
                                        scan_l3_exec(new_child, va_base);
                                    }
                                } else if (t.level == 1u) {
                                    queue_lpae_child(new_child, va_base, 1u << 21, 2u);
                                    if (const auto* l2_ram = bus.find_ram(new_child, 4096u)) {
                                        const uint64_t* l2_entries = reinterpret_cast<const uint64_t*>(
                                            l2_ram->ptr + (new_child - l2_ram->base));
                                        for (uint32_t j = 0u; j < 512u; ++j) {
                                            const uint64_t l2e = l2_entries[j];
                                            const uint64_t l2_va64 = static_cast<uint64_t>(va_base) +
                                                (static_cast<uint64_t>(j) << 21);
                                            if (l2_va64 >= 0x100000000ull) continue;
                                            const uint32_t l2_va = static_cast<uint32_t>(l2_va64);
                                            const uint32_t l2_dt = static_cast<uint32_t>(l2e & 3ull);
                                            if (l2_dt == 3u) {
                                                const uint64_t l3_base = l2e & 0x000000FFFFFFF000ull;
                                                queue_lpae_child(l3_base, l2_va, 4096u, 3u);
                                                if (new_link) {
                                                    scan_l3_exec(l3_base, l2_va);
                                                }
                                            } else if (new_link && l2_dt == 1u) {
                                                if (has_and_clear_exec_vpage(l2_va, 1u << 21)) {
                                                    targeted_inval.add(l2_va, 1u << 21);
                                                    if (targeted_inval.overflow) touches_code = true;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (view_fm_affected) {
                        std::atomic_ref<uint32_t>(v.pt_dirty).store(1u, std::memory_order_release);
                    }
                }
                bool any_removed = false;
                if (!pending_remove_tables.empty()) {
                    const size_t before_sz = v.last_lpae_tables.size();
                    v.last_lpae_tables.erase(
                        std::remove_if(v.last_lpae_tables.begin(), v.last_lpae_tables.end(),
                                       [&](const LpaeTableWatch& e) {
                                           for (const auto& rm : pending_remove_tables) {
                                               if (e.table_base == rm.table_base &&
                                                   e.va_base == rm.va_base &&
                                                   e.level == rm.level) {
                                                   return true;
                                               }
                                           }
                                           return false;
                                       }),
                        v.last_lpae_tables.end());
                    any_removed = (v.last_lpae_tables.size() != before_sz);
                }
                if (!pending_new_tables.empty()) {
                    v.last_lpae_tables.insert(
                        v.last_lpae_tables.end(), pending_new_tables.begin(), pending_new_tables.end());
                }
                if (any_removed) {
                    v.view_lpae_epoch.fetch_add(1u, std::memory_order_release);
                    if (v.lpae_tables_complete) {
                        size_t widx = 0u;
                        for (size_t ridx = 0u; ridx < v.last_lpae_pt_pages.size(); ++ridx) {
                            const uint64_t pp = v.last_lpae_pt_pages[ridx];
                            bool kept = false;
                            for (const auto& e : v.last_lpae_tables) {
                                if ((e.table_base >> 12) == pp) {
                                    kept = true;
                                    break;
                                }
                            }
                            if (kept) {
                                v.last_lpae_pt_pages[widx++] = pp;
                            } else {
                                clear_view_pt_page(i, v, pp, shared_pt_state);
                            }
                        }
                        v.last_lpae_pt_pages.resize(widx);
                    }
                }
                if (!pending_new_pt_pages.empty()) {
                    for (uint64_t tpp : pending_new_pt_pages) {
                        set_view_pt_page(i, v, tpp);
                    }
                    v.last_lpae_pt_pages.insert(
                        v.last_lpae_pt_pages.end(), pending_new_pt_pages.begin(), pending_new_pt_pages.end());
                    std::sort(v.last_lpae_pt_pages.begin(), v.last_lpae_pt_pages.end());
                    v.last_lpae_pt_pages.erase(
                        std::unique(v.last_lpae_pt_pages.begin(), v.last_lpae_pt_pages.end()),
                        v.last_lpae_pt_pages.end());
                }
                if (!matched_lpae && !v.lpae_tables_complete &&
                    std::binary_search(v.last_lpae_pt_pages.begin(), v.last_lpae_pt_pages.end(), phys_addr >> 12)) {
                    const uint32_t ndt = static_cast<uint32_t>(new_val & 3ull);
                    const uint32_t odt = static_cast<uint32_t>(old_val & 3ull);
                    if (((odt & 1u) != 0u || ndt == 3u) &&
                        (partial_write ||
                         (ndt == 3u && (new_val & 0x000000FF00000000ull) == 0ull &&
                          has_ram_in_section(static_cast<uint32_t>((new_val >> 20) & 0xFFFull))) ||
                         (odt == 3u && (old_val & 0x000000FF00000000ull) == 0ull &&
                          has_ram_in_section(static_cast<uint32_t>((old_val >> 20) & 0xFFFull))))) {
                        std::atomic_ref<uint32_t>(v.pt_dirty).store(1u, std::memory_order_release);
                    }
                    if (!touches_code && (odt & 1u) != 0u &&
                        (old_val & 0x000000FF00000000ull) == 0ull &&
                        has_code_prange(static_cast<uint32_t>(old_val & 0xFFFFF000ull), 4096u)) {
                        touches_code = true;
                    }
                }
                continue;
            }

            if (phys_addr >= 0x100000000ull) continue;
            const uint32_t pa32 = static_cast<uint32_t>(phys_addr);
            const uint32_t ppage = pa32 >> 12;
            const uint32_t aligned_start = pa32 & ~3u;
            const uint32_t aligned_end = (pa32 + wsize + 3u) & ~3u;
            if (v.last_l1_page != 0xFFFFFFFFu && ppage >= v.last_l1_page && ppage < v.last_l1_page + 4u) {
                std::atomic_ref<uint32_t>(v.pt_dirty).store(1u, std::memory_order_release);
                const uint32_t l1_base = v.last_l1_page << 12;
                for (uint32_t slot_pa = aligned_start; slot_pa < aligned_end; slot_pa += 4u) {
                    const uint32_t s = (slot_pa - l1_base) >> 2;
                    if (s < 4096u) {
                        if (v.sec_base_prot[s] != FM_NONE) {
                            protect_mapped_span_view(v, s << 20, 1u << 20, FM_NONE);
                            v.sec_base_prot[s] = FM_NONE;
                            v.erase_mixed_l2(s);
                        }
                        if (wsize >= 4u && (pa32 & 3u) == 0u && (new_val & 3u) == 1u) {
                            const uint32_t l2_base = static_cast<uint32_t>(new_val) & 0xFFFFFC00u;
                            const uint32_t l2_1k = l2_base >> 10;
                            const uint32_t l2_pp = l2_base >> 12;
                            bool found_tbl = false;
                            for (const auto& t2 : v.last_l2_tables) {
                                if (t2.base_1k == l2_1k && t2.sec == s) {
                                    found_tbl = true;
                                    break;
                                }
                            }
                            if (!found_tbl) {
                                v.last_l2_tables.push_back(L2TableWatch{l2_1k, s});
                            }
                            if (std::find(v.last_l2_pages.begin(), v.last_l2_pages.end(), l2_pp) == v.last_l2_pages.end()) {
                                v.last_l2_pages.push_back(l2_pp);
                                set_view_pt_page(i, v, static_cast<uint64_t>(l2_pp));
                            }
                            protect_page_ro_all(l2_pp, false);
                            newly_linked_pt_pages.add(static_cast<uint64_t>(l2_pp));
                        }
                        if (!touches_code && has_exec_vrange(s << 20, 1u << 20)) {
                            touches_code = true;
                        }
                    }
                }
            } else {
                if (!v.l2_tables_complete) {
                    std::atomic_ref<uint32_t>(v.pt_dirty).store(1u, std::memory_order_release);
                    touches_code = true;
                    continue;
                }
                const bool is_large_page = ((old_val & 3u) == 1u) || ((new_val & 3u) == 1u);
                for (uint32_t slot_pa = aligned_start; slot_pa < aligned_end; slot_pa += 4u) {
                    const uint32_t l2_1k = slot_pa >> 10;
                    const uint32_t l2_idx = (slot_pa & 0x3FFu) >> 2;
                    for (const auto& t : v.last_l2_tables) {
                        if (t.base_1k != l2_1k) continue;
                        std::atomic_ref<uint32_t>(v.pt_dirty).store(1u, std::memory_order_release);
                        if (t.sec < 4096u) {
                            const uint32_t va_page = (t.sec << 20) | (l2_idx << 12);
                            const uint32_t span = is_large_page ? 65536u : 4096u;
                            const uint32_t va_base = is_large_page ? (va_page & ~0xFFFFu) : va_page;
                            if (v.sec_base_prot[t.sec] == FM_MIXED) {
                                if (auto* mc = v.find_mixed_l2(t.sec)) {
                                    const uint32_t idx0 = is_large_page ? (l2_idx & ~15u) : l2_idx;
                                    const uint32_t idx1 = is_large_page ? (idx0 + 16u) : (idx0 + 1u);
                                    bool any_mapped = false;
                                    for (uint32_t k = idx0; k < idx1; ++k) {
                                        if (mc->page_prot[k] != FM_NONE) {
                                            mc->page_prot[k] = FM_NONE;
                                            any_mapped = true;
                                        }
                                    }
                                    if (any_mapped) {
                                        protect_mapped_span_view(v, va_base, span, FM_NONE);
                                    }
                                } else {
                                    protect_mapped_span_view(v, t.sec << 20, 1u << 20, FM_NONE);
                                    v.sec_base_prot[t.sec] = FM_NONE;
                                }
                            } else if (v.sec_base_prot[t.sec] != FM_NONE) {
                                protect_mapped_span_view(v, t.sec << 20, 1u << 20, FM_NONE);
                                v.sec_base_prot[t.sec] = FM_NONE;
                            }
                            if (!touches_code && has_exec_vrange(va_base, span)) {
                                touches_code = true;
                            }
                        }
                    }
                }
            }
        }
        return !any_active_view || touches_code;
    }

    inline bool has_ram_in_section(uint32_t sec) const {
        const uint64_t s0 = static_cast<uint64_t>(sec) << 20;
        const uint64_t s1 = s0 + (1ull << 20);
        for (const auto& r : regions) {
            if (r.fm_mapped_size == 0u) continue;
            const uint64_t r_fm_end = r.base + r.fm_mapped_size;
            if (r_fm_end <= s0) continue;
            if (r.base >= s1) break;
            return true;
        }
        return false;
    }

    void ensure_host_rw_range(uint32_t phys_addr, uint32_t size) {
        if (!active() || dual_view || size == 0u) return;
        /* Single-view (Windows): temporarily restore PAGE_READWRITE on touched pages before host memcpy */
        const uint32_t p0 = phys_addr & ~0xFFFu;
        const uint64_t end_aligned = (static_cast<uint64_t>(phys_addr) + size + 0xFFFu) & ~0xFFFfull;
        const uint32_t len = static_cast<uint32_t>(std::min<uint64_t>(end_aligned, 0x100000000ull) - p0);
        protect_mapped_span_view(views[0], p0, len, FM_RW);
        mark_sections_mixed_all(p0, len);
        invalidate_all(true);
    }

    static bool check_ap_l1(uint32_t ap2, uint32_t ap10, bool afe, bool user_mode, bool is_write) {
        if (afe) {
            if ((ap10 & 1u) == 0u) return false;
            const bool allow_user = (ap10 & 2u) != 0u;
            if (user_mode && !allow_user) return false;
            if (is_write && ap2 != 0u) return false;
            return true;
        }
        const uint32_t ap = (ap2 << 2) | (ap10 & 3u);
        switch (ap) {
        case 1u: return !user_mode;
        case 2u: return !user_mode || !is_write;
        case 3u: return true;
        case 5u: return !user_mode && !is_write;
        case 6u:
        case 7u: return !is_write;
        default: return false;
        }
    }

    void sync_for_core(uint32_t core, const PhysMemoryBus& bus, const FujiCp15State& cp15, bool user_mode,
                       const std::vector<uint32_t>& watched_code_pages, bool force_resync = false,
                       Dynarmic::A32Sys::ArmMmuTlb* core_mmu = nullptr,
                       std::vector<uint32_t>* out_unsynced_pt_pages = nullptr) {
        if (!active()) return;
        const uint32_t vidx = view_index(core);
        FastmemCoreView& v = views[vidx];
        const bool mmu_on = (cp15.sctlr & 1u) != 0u;
        const bool strict_align = (cp15.sctlr & 2u) != 0u;
        const bool is_lpae = mmu_on && cp15.is_lpae();
        const uint32_t sctlr_bits = cp15.sctlr & ((1u << 29) | (1u << 28) | 3u);

        if (!force_resync && std::atomic_ref<uint32_t>(v.sig.valid).load(std::memory_order_acquire) != 0u &&
            v.sig.mmu_on == mmu_on && (!v.has_mode_sensitive_fm || v.sig.user_mode == user_mode) &&
            v.sig.strict_align == strict_align && v.sig.sctlr_bits == sctlr_bits &&
            v.sig.ttbr0_64 == cp15.ttbr0_64 && v.sig.ttbr1_64 == cp15.ttbr1_64 &&
            v.sig.ttbcr == cp15.ttbcr && v.sig.dacr == cp15.dacr &&
            v.sig.prrr == cp15.prrr && v.sig.nmrr == cp15.nmrr &&
            v.sig.bus_gen == bus_gen) [[likely]] {
            return;
        }

        struct SyncTimer {
            std::atomic<uint64_t>& acc;
            std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
            ~SyncTimer() {
                acc.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - t0).count()),
                              std::memory_order_relaxed);
            }
        } sync_timer{jit_stats.fastmem_invalidate_nanos};

        std::array<uint8_t, 4096> desired{};
        desired.fill(FM_NONE);
        uint32_t watched_l1_page = 0xFFFFFFFFu;
        std::vector<uint32_t> watched_l2_pages;
        std::vector<L2TableWatch> watched_l2_tables;
        bool l2_tables_complete = false;
        std::vector<uint64_t> watched_lpae_pt_pages;
        std::vector<LpaeTableWatch> watched_lpae_tables;
        bool lpae_tables_complete = false;
        struct MixedL2Section {
            uint32_t sec;
            std::array<uint8_t, 256> page_prot;
        };
        std::vector<MixedL2Section> mixed_l2_sections;
        bool mode_sensitive_fm = false;

        if (!strict_align) {
            if (!mmu_on) {
                for (const auto& r : regions) {
                    if (r.fm_mapped_size == 0u) continue;
                    const uint32_t s0 = static_cast<uint32_t>(r.base >> 20);
                    const uint32_t s1 = static_cast<uint32_t>((r.base + r.fm_mapped_size - 1ull) >> 20);
                    const uint8_t rp = ((r.perms & PERM_WRITE) != 0u) ? FM_RW
                                     : (((r.perms & PERM_READ) != 0u) ? FM_RO : FM_NONE);
                    for (uint32_t s = s0; s <= s1 && s < 4096u; ++s) {
                        desired[s] = std::max(desired[s], rp);
                    }
                }
            } else if (is_lpae) {
                const uint32_t ttbcr = cp15.ttbcr;
                const uint32_t t0sz = ttbcr & 7u;
                const uint32_t t1sz = (ttbcr >> 16) & 7u;
                const bool epd0 = (ttbcr & (1u << 7)) != 0u;
                const bool epd1 = (ttbcr & (1u << 23)) != 0u;

                const uint64_t t1_lo = (t1sz > 0u)
                    ? (0x100000000ull - (1ull << (32u - t1sz)))
                    : (t0sz > 0u ? (1ull << (32u - t0sz)) : 0ull);
                const uint64_t t0_hi_raw = (t0sz == 0u) ? 0x100000000ull : (1ull << (32u - t0sz));
                const uint64_t t0_hi = (t1sz > 0u) ? std::min<uint64_t>(t0_hi_raw, t1_lo) : t0_hi_raw;

                struct TtbrSpan {
                    bool active;
                    uint64_t lo;
                    uint64_t hi;
                    uint64_t ttbr64;
                    uint32_t tsz;
                    bool is_ttbr1;
                };
                const TtbrSpan spans[2] = {
                    { !epd0 && t0_hi > 0ull, 0ull, t0_hi, cp15.ttbr0_64, t0sz, false },
                    { !epd1 && !(t0sz == 0u && t1sz == 0u && !epd0), t1_lo, 0x100000000ull, cp15.ttbr1_64, t1sz, true },
                };

                auto lpae_leaf_prot = [&](uint64_t leaf, uint32_t ap_table) -> uint8_t {
                    if ((leaf & (1ull << 10)) == 0ull) return FM_NONE;
                    const uint8_t attr = ArmMmuTlb::lookup_lpae_mair_attr(
                        cp15, static_cast<uint32_t>((leaf >> 2) & 7ull));
                    if (ArmMmuTlb::is_lpae_device_or_so_attr(attr)) return FM_NONE;
                    const uint32_t ap2 = static_cast<uint32_t>((leaf >> 7) & 1ull) | ((ap_table >> 1) & 1u);
                    const uint32_t ap1 = static_cast<uint32_t>((leaf >> 6) & 1ull) & ((ap_table & 1u) ^ 1u);
                    const uint8_t svc_p = (ap2 == 0u) ? FM_RW : FM_RO;
                    const uint8_t usr_p = (ap1 != 0u) ? svc_p : static_cast<uint8_t>(FM_NONE);
                    if (svc_p != usr_p) mode_sensitive_fm = true;
                    return user_mode ? usr_p : svc_p;
                };

                auto read_table_entry = [&](uint64_t base, uint32_t idx, const RamRegion* ram, uint64_t& out) -> bool {
                    if (ram != nullptr) {
                        std::memcpy(&out, ram->ptr + (base - ram->base) + (static_cast<uint64_t>(idx) << 3), 8u);
                        return true;
                    }
                    return bus.read_phys_u64(base + (static_cast<uint64_t>(idx) << 3), out);
                };

                auto walk_l2_table = [&](uint64_t l2_base, uint32_t l2_count, uint32_t l2_va_base,
                                         uint32_t ap_t1, uint64_t span_lo, uint64_t span_hi) {
                    watched_lpae_pt_pages.push_back(l2_base >> 12);
                    watched_lpae_tables.push_back(
                        LpaeTableWatch{l2_base, l2_count * 8u, l2_va_base, 1u << 21, 2u});
                    const RamRegion* l2_ram = bus.find_ram(l2_base, static_cast<uint64_t>(l2_count) * 8ull);
                    for (uint32_t j = 0u; j < l2_count; ++j) {
                        const uint64_t va_j = static_cast<uint64_t>(l2_va_base) + (static_cast<uint64_t>(j) << 21);
                        if ((va_j + (1ull << 21)) <= span_lo || va_j >= span_hi) continue;
                        uint64_t l2 = 0ull;
                        if (!read_table_entry(l2_base, j, l2_ram, l2)) continue;
                        const uint32_t dt = static_cast<uint32_t>(l2 & 3ull);
                        const uint32_t s_even = static_cast<uint32_t>(va_j >> 20);
                        if (dt == 1u) {
                            if ((l2 & 0x000000FFFFE00000ull) == va_j &&
                                (has_ram_in_section(s_even) || has_ram_in_section(s_even + 1u))) {
                                const uint8_t p = lpae_leaf_prot(l2, ap_t1);
                                if (p != FM_NONE) {
                                    if (has_ram_in_section(s_even)) desired[s_even] = p;
                                    if (has_ram_in_section(s_even + 1u)) desired[s_even + 1u] = p;
                                }
                            }
                        } else if (dt == 3u) {
                            const uint64_t l3_base = l2 & 0x000000FFFFFFF000ull;
                            const uint32_t ap_t2 = ap_t1 | static_cast<uint32_t>((l2 >> 61) & 3ull);
                            watched_lpae_pt_pages.push_back(l3_base >> 12);
                            watched_lpae_tables.push_back(
                                LpaeTableWatch{l3_base, 4096u, static_cast<uint32_t>(va_j), 4096u, 3u});
                            const bool has_h0 = has_ram_in_section(s_even);
                            const bool has_h1 = has_ram_in_section(s_even + 1u);
                            if (!has_h0 && !has_h1) continue;
                            const RamRegion* l3_ram = bus.find_ram(l3_base, 4096ull);
                            const uint8_t* l3_ptr = (l3_ram != nullptr) ? (l3_ram->ptr + (l3_base - l3_ram->base)) : nullptr;
                            for (uint32_t half = 0u; half < 2u; ++half) {
                                const uint32_t sec = s_even + half;
                                if ((half == 0u && !has_h0) || (half == 1u && !has_h1)) continue;
                                std::array<uint8_t, 256> pprot{};
                                pprot.fill(FM_NONE);
                                uint8_t first_p = FM_NONE;
                                bool uniform = true;
                                const uint32_t base_idx = half * 256u;
                                const uint64_t sec_va_base = static_cast<uint64_t>(sec) << 20;
                                for (uint32_t k = 0u; k < 256u; ++k) {
                                    uint64_t l3 = 0ull;
                                    uint8_t ep = FM_NONE;
                                    bool ok3 = false;
                                    if (l3_ptr != nullptr) {
                                        std::memcpy(&l3, l3_ptr + ((base_idx + k) << 3), 8u);
                                        ok3 = true;
                                    } else {
                                        ok3 = bus.read_phys_u64(l3_base + (static_cast<uint64_t>(base_idx + k) << 3), l3);
                                    }
                                    if (ok3 && (l3 & 3ull) == 3ull) {
                                        const uint64_t page_va = sec_va_base + (static_cast<uint64_t>(k) << 12);
                                        if ((l3 & 0x000000FFFFFFF000ull) == page_va) {
                                            ep = lpae_leaf_prot(l3, ap_t2);
                                        }
                                    }
                                    pprot[k] = ep;
                                    if (k == 0u) first_p = ep;
                                    else if (ep != first_p) uniform = false;
                                }
                                if (uniform) {
                                    desired[sec] = first_p;
                                } else {
                                    desired[sec] = FM_MIXED;
                                    mixed_l2_sections.push_back(MixedL2Section{sec, pprot});
                                }
                            }
                        }
                    }
                };

                for (const auto& sp : spans) {
                    if (!sp.active) continue;
                    const uint32_t start_level = (sp.tsz <= 1u) ? 1u : 2u;
                    const uint32_t bits = (start_level == 1u) ? (2u - sp.tsz) : (11u - sp.tsz);
                    const uint32_t count = 1u << bits;
                    const uint64_t align_mask = ~((static_cast<uint64_t>(count) << 3u) - 1ull);
                    const uint64_t root_base = sp.ttbr64 & 0x000000FFFFFFFFFFull & align_mask;
                    const uint32_t va_base_idx0 = (start_level == 1u)
                        ? ((sp.is_ttbr1 && sp.tsz == 1u) ? 0x80000000u : 0u)
                        : static_cast<uint32_t>(sp.lo);
                    if (start_level == 2u) {
                        walk_l2_table(root_base, count, va_base_idx0, 0u, sp.lo, sp.hi);
                    } else {
                        watched_lpae_pt_pages.push_back(root_base >> 12);
                        watched_lpae_tables.push_back(
                            LpaeTableWatch{root_base, count * 8u, va_base_idx0, 1u << 30, 1u});
                        const RamRegion* l1_ram = bus.find_ram(root_base, static_cast<uint64_t>(count) * 8ull);
                        for (uint32_t i = 0u; i < count; ++i) {
                            const uint64_t va_i = static_cast<uint64_t>(va_base_idx0) +
                                (static_cast<uint64_t>(i) << 30);
                            if ((va_i + (1ull << 30)) <= sp.lo || va_i >= sp.hi) continue;
                            uint64_t l1 = 0ull;
                            if (!read_table_entry(root_base, i, l1_ram, l1)) continue;
                            const uint32_t dt = static_cast<uint32_t>(l1 & 3ull);
                            if (dt == 1u) {
                                if ((l1 & 0x000000FFC0000000ull) == va_i) {
                                    const uint32_t s0 = static_cast<uint32_t>(va_i >> 20);
                                    bool any_ram_1g = false;
                                    for (uint32_t k = 0u; k < 1024u; ++k) {
                                        if (has_ram_in_section(s0 + k)) { any_ram_1g = true; break; }
                                    }
                                    if (any_ram_1g) {
                                        const uint8_t p = lpae_leaf_prot(l1, 0u);
                                        if (p != FM_NONE) {
                                            for (uint32_t k = 0u; k < 1024u; ++k) {
                                                if (has_ram_in_section(s0 + k)) desired[s0 + k] = p;
                                            }
                                        }
                                    }
                                }
                            } else if (dt == 3u) {
                                const uint64_t l2_base = l1 & 0x000000FFFFFFF000ull;
                                const uint32_t ap_t1 = static_cast<uint32_t>((l1 >> 61) & 3ull);
                                walk_l2_table(l2_base, 512u, static_cast<uint32_t>(va_i), ap_t1, sp.lo, sp.hi);
                            }
                        }
                    }
                }
                std::sort(watched_lpae_pt_pages.begin(), watched_lpae_pt_pages.end());
                watched_lpae_pt_pages.erase(
                    std::unique(watched_lpae_pt_pages.begin(), watched_lpae_pt_pages.end()),
                    watched_lpae_pt_pages.end());
                lpae_tables_complete = true;
            } else {
                const uint32_t ttbcr = cp15.ttbcr;
                const uint32_t n = ttbcr & 7u;
                const bool afe = (cp15.sctlr & (1u << 29)) != 0u;
                const uint32_t ttbr0_mask = (0xFFFFC000u >> n) & 0xFFFFFF80u;
                watched_l1_page = (cp15.ttbr0 & ttbr0_mask) >> 12;

                /* Scan ALL 4096 L1 entries so every active 1 KiB L2 table (including MMIO/non-identity
                 * sections) is tracked with exact (base_1k, sec) granularity. */
                auto record_l2_table = [&](uint32_t l2_base, uint32_t sec_idx) {
                    watched_l2_tables.push_back(L2TableWatch{l2_base >> 10, sec_idx});
                    const uint32_t l2_pp = l2_base >> 12;
                    if (std::find(watched_l2_pages.begin(), watched_l2_pages.end(), l2_pp) == watched_l2_pages.end()) {
                        watched_l2_pages.push_back(l2_pp);
                    }
                };
                if (n == 0u && (ttbcr & (1u << 4)) == 0u) {
                    const uint32_t l1_base = cp15.ttbr0 & ttbr0_mask;
                    if (const auto* l1_ram = bus.find_ram(l1_base, 16384u)) {
                        const uint32_t* l1_words = reinterpret_cast<const uint32_t*>(l1_ram->ptr + (l1_base - l1_ram->base));
                        for (uint32_t s = 0u; s < 4096u; ++s) {
                            const uint32_t l1 = l1_words[s];
                            if ((l1 & 3u) == 1u) {
                                record_l2_table(l1 & 0xFFFFFC00u, s);
                            }
                        }
                        l2_tables_complete = true;
                    }
                }
                if (!l2_tables_complete) {
                    for (uint32_t s = 0u; s < 4096u; ++s) {
                        const uint32_t va = s << 20;
                        const bool use_ttbr1 = (n > 0u) && ((va >> (32u - n)) != 0u);
                        if ((!use_ttbr1 && (ttbcr & (1u << 4)) != 0u) ||
                            (use_ttbr1 && (ttbcr & (1u << 5)) != 0u)) {
                            continue;
                        }
                        const uint32_t ttbr = use_ttbr1 ? cp15.ttbr1 : cp15.ttbr0;
                        const uint32_t ttbr_mask = use_ttbr1 ? 0xFFFFC000u : ttbr0_mask;
                        const uint32_t l1_base = ttbr & ttbr_mask;
                        const uint32_t l1_idx = use_ttbr1 ? s : (s & ((0x1000u >> n) - 1u));
                        uint32_t l1 = 0u;
                        if (bus.read_phys_u32(l1_base + (l1_idx << 2), l1) && (l1 & 3u) == 1u) {
                            record_l2_table(l1 & 0xFFFFFC00u, s);
                        }
                    }
                    l2_tables_complete = true;
                }

                /* Walk ONLY sections overlapping mapped <4 GiB Fastmem RAM to compute section/page protections */
                for (const auto& r : regions) {
                    if (r.fm_mapped_size == 0u) continue;
                    const uint32_t s0 = static_cast<uint32_t>(r.base >> 20);
                    const uint32_t s1 = static_cast<uint32_t>((r.base + r.fm_mapped_size - 1ull) >> 20);
                    for (uint32_t s = s0; s <= s1 && s < 4096u; ++s) {
                        const uint32_t va = s << 20;
                        const bool use_ttbr1 = (n > 0u) && ((va >> (32u - n)) != 0u);
                        if ((!use_ttbr1 && (ttbcr & (1u << 4)) != 0u) ||
                            (use_ttbr1 && (ttbcr & (1u << 5)) != 0u)) {
                            continue;
                        }
                        const uint32_t ttbr = use_ttbr1 ? cp15.ttbr1 : cp15.ttbr0;
                        const uint32_t ttbr_mask = use_ttbr1 ? 0xFFFFC000u : ttbr0_mask;
                        const uint32_t l1_base = ttbr & ttbr_mask;
                        const uint32_t l1_idx = use_ttbr1 ? s : (s & ((0x1000u >> n) - 1u));
                        uint32_t l1 = 0u;
                        if (!bus.read_phys_u32(l1_base + (l1_idx << 2), l1)) continue;
                        const uint32_t l1_type = l1 & 3u;
                        if (l1_type == 1u) {
                            const uint32_t l2_base = l1 & 0xFFFFFC00u;
                            const uint32_t dom = (l1 >> 5) & 0xFu;
                            const uint32_t dom_acc = (cp15.dacr >> (dom * 2u)) & 3u;
                            if (dom_acc == 0u || dom_acc == 2u) continue;
                            std::array<uint8_t, 256> pprot{};
                            pprot.fill(FM_NONE);
                            uint8_t first_p = FM_NONE;
                            bool uniform = true;
                            for (uint32_t idx = 0u; idx < 256u; ++idx) {
                                uint32_t l2 = 0u;
                                if (!bus.read_phys_u32(l2_base + (idx << 2), l2)) {
                                    if (idx == 0u) first_p = FM_NONE; else if (FM_NONE != first_p) uniform = false;
                                    continue;
                                }
                                const uint32_t l2_type = l2 & 3u;
                                const uint32_t page_va = va + (idx << 12);
                                uint8_t ep = FM_NONE;
                                if (l2_type >= 2u) {
                                    /* 4 KiB Small Page */
                                    const uint32_t tex = (l2 >> 6) & 7u;
                                    const bool c = (l2 & (1u << 3)) != 0u;
                                    const bool b = (l2 & (1u << 2)) != 0u;
                                    if ((l2 & 0xFFFFF000u) == page_va &&
                                        !ArmMmuTlb::is_device_or_strongly_ordered(cp15, tex, c, b)) {
                                        if (dom_acc == 3u) {
                                            ep = FM_RW;
                                        } else {
                                            const uint32_t ap2 = (l2 >> 9) & 1u;
                                            const uint32_t ap10 = (l2 >> 4) & 3u;
                                            if (!afe || (ap10 & 1u) != 0u) {
                                                const bool sr = check_ap_l1(ap2, ap10, afe, false, false);
                                                const bool sw = check_ap_l1(ap2, ap10, afe, false, true);
                                                const bool ur = check_ap_l1(ap2, ap10, afe, true, false);
                                                const bool uw = check_ap_l1(ap2, ap10, afe, true, true);
                                                const uint8_t sp = sr ? (sw ? FM_RW : FM_RO) : FM_NONE;
                                                const uint8_t up = ur ? (uw ? FM_RW : FM_RO) : FM_NONE;
                                                if (sp != up) mode_sensitive_fm = true;
                                                ep = user_mode ? up : sp;
                                            }
                                        }
                                    }
                                } else if (l2_type == 1u) {
                                    /* 64 KiB Large Page */
                                    const uint32_t tex = (l2 >> 12) & 7u;
                                    const bool c = (l2 & (1u << 3)) != 0u;
                                    const bool b = (l2 & (1u << 2)) != 0u;
                                    if ((l2 & 0xFFFF0000u) == (page_va & 0xFFFF0000u) &&
                                        !ArmMmuTlb::is_device_or_strongly_ordered(cp15, tex, c, b)) {
                                        if (dom_acc == 3u) {
                                            ep = FM_RW;
                                        } else {
                                            const uint32_t ap2 = (l2 >> 9) & 1u;
                                            const uint32_t ap10 = (l2 >> 4) & 3u;
                                            if (!afe || (ap10 & 1u) != 0u) {
                                                const bool sr = check_ap_l1(ap2, ap10, afe, false, false);
                                                const bool sw = check_ap_l1(ap2, ap10, afe, false, true);
                                                const bool ur = check_ap_l1(ap2, ap10, afe, true, false);
                                                const bool uw = check_ap_l1(ap2, ap10, afe, true, true);
                                                const uint8_t sp = sr ? (sw ? FM_RW : FM_RO) : FM_NONE;
                                                const uint8_t up = ur ? (uw ? FM_RW : FM_RO) : FM_NONE;
                                                if (sp != up) mode_sensitive_fm = true;
                                                ep = user_mode ? up : sp;
                                            }
                                        }
                                    }
                                }
                                pprot[idx] = ep;
                                if (idx == 0u) first_p = ep;
                                else if (ep != first_p) uniform = false;
                            }
                            if (uniform) {
                                desired[s] = first_p;
                            } else {
                                desired[s] = FM_MIXED;
                                mixed_l2_sections.push_back(MixedL2Section{s, pprot});
                            }
                            continue;
                        }
                        if (l1_type != 2u) continue;
                        const bool is_super = (l1 & (1u << 18)) != 0u;
                        const uint64_t pa_sec = is_super
                            ? (static_cast<uint64_t>(l1 & 0xFF000000u)
                               | (static_cast<uint64_t>((l1 >> 20) & 0xFu) << 32)
                               | (static_cast<uint64_t>((l1 >> 5) & 0xFu) << 36)
                               | static_cast<uint64_t>(va & 0x00F00000u))
                            : static_cast<uint64_t>(l1 & 0xFFF00000u);
                        if (pa_sec != static_cast<uint64_t>(va)) {
                            /* Non-identity or >4 GiB 40-bit Supersection virtual mapping (e.g. 4K/capture pool):
                             * keep FM_NONE so Dynarmic falls back cleanly to mmu.page_table! */
                            continue;
                        }
                        const uint32_t sec_tex = (l1 >> 12) & 7u;
                        const bool sec_c = (l1 & (1u << 3)) != 0u;
                        const bool sec_b = (l1 & (1u << 2)) != 0u;
                        if (ArmMmuTlb::is_device_or_strongly_ordered(cp15, sec_tex, sec_c, sec_b)) {
                            continue;
                        }
                        const uint32_t dom = is_super ? 0u : ((l1 >> 5) & 0xFu);
                        const uint32_t dom_acc = (cp15.dacr >> (dom * 2u)) & 3u;
                        if (dom_acc == 0u || dom_acc == 2u) continue;
                        bool can_r = false;
                        bool can_w = false;
                        if (dom_acc == 3u) {
                            can_r = true;
                            can_w = true;
                        } else {
                            const uint32_t ap2 = (l1 >> 15) & 1u;
                            const uint32_t ap10 = (l1 >> 10) & 3u;
                            if (afe && (ap10 & 1u) == 0u) continue;
                            const bool sr = check_ap_l1(ap2, ap10, afe, false, false);
                            const bool sw = check_ap_l1(ap2, ap10, afe, false, true);
                            const bool ur = check_ap_l1(ap2, ap10, afe, true, false);
                            const bool uw = check_ap_l1(ap2, ap10, afe, true, true);
                            if (sr != ur || (sr && sw != uw)) mode_sensitive_fm = true;
                            can_r = user_mode ? ur : sr;
                            can_w = user_mode ? uw : sw;
                        }
                        if (!can_r) continue;
                        desired[s] = can_w ? FM_RW : FM_RO;
                    }
                }
            }
        }

        if (v.needs_ro_reset) {
            if (!v.ro_4k_pages.empty()) {
                std::vector<uint32_t> rw_restore_pages;
                rw_restore_pages.reserve(v.ro_4k_pages.size());
                for (uint32_t ppage : v.ro_4k_pages) {
                    const uint32_t sec = ppage >> 8;
                    if (v.sec_base_prot[sec] == FM_RW && desired[sec] == FM_RW) {
                        rw_restore_pages.push_back(ppage);
                    } else if (v.sec_base_prot[sec] == FM_MIXED && desired[sec] == FM_MIXED) {
                        if (const auto* mc = v.find_mixed_l2(sec)) {
                            if (mc->page_prot[ppage & 0xFFu] == FM_RW) {
                                rw_restore_pages.push_back(ppage);
                            }
                        }
                    }
                }
                if (!rw_restore_pages.empty()) {
                    std::sort(rw_restore_pages.begin(), rw_restore_pages.end());
                    protect_sorted_ppages_view(v, rw_restore_pages, FM_RW);
                }
            }
            v.clear_protected_pages_fast();
            v.needs_ro_reset = false;
        }

        /* Coalesce ONLY changed uniform 1 MiB sections into minimal mprotect/VirtualProtect calls */
        std::array<uint8_t, 4096> sec_changed{};
        sec_changed.fill(0u);
        uint32_t s = 0u;
        while (s < 4096u) {
            if (desired[s] == FM_MIXED || v.sec_base_prot[s] == desired[s]) {
                ++s;
                continue;
            }
            const uint8_t target = desired[s];
            uint32_t e = s + 1u;
            while (e < 4096u && desired[e] != FM_MIXED && v.sec_base_prot[e] != desired[e] && desired[e] == target) {
                ++e;
            }
            protect_mapped_span_view(v, s << 20, (e - s) << 20, target);
            for (uint32_t k = s; k < e; ++k) {
                if (v.sec_base_prot[k] == FM_MIXED) v.erase_mixed_l2(k);
                v.sec_base_prot[k] = target;
                sec_changed[k] = 1u;
            }
            s = e;
        }

        /* Apply mixed L2 4 KiB sections with per-section page_prot caching: skip unchanged pages
         * completely (0 mprotect calls when unchanged, minimal changed sub-runs otherwise). */
        struct MixedL2Delta {
            uint32_t sec;
            std::array<uint64_t, 4> dirty_bits{};
        };
        std::vector<MixedL2Delta> mixed_l2_deltas;
        for (const auto& ml2 : mixed_l2_sections) {
            const uint32_t sec = ml2.sec;
            MixedL2CacheEntry* cached = (v.sec_base_prot[sec] == FM_MIXED) ? v.find_mixed_l2(sec) : nullptr;
            if (cached != nullptr) {
                if (cached->page_prot == ml2.page_prot) {
                    continue;
                }
                MixedL2Delta delta{sec, {}};
                uint32_t idx = 0u;
                while (idx < 256u) {
                    if (cached->page_prot[idx] == ml2.page_prot[idx]) {
                        ++idx;
                        continue;
                    }
                    const uint8_t p = ml2.page_prot[idx];
                    uint32_t end_idx = idx + 1u;
                    while (end_idx < 256u &&
                           cached->page_prot[end_idx] != ml2.page_prot[end_idx] &&
                           ml2.page_prot[end_idx] == p) {
                        ++end_idx;
                    }
                    protect_mapped_span_view(v, (sec << 20) + (idx << 12), (end_idx - idx) << 12, p);
                    for (uint32_t k = idx; k < end_idx; ++k) {
                        cached->page_prot[k] = p;
                        delta.dirty_bits[k >> 6] |= (1ull << (k & 63u));
                    }
                    idx = end_idx;
                }
                mixed_l2_deltas.push_back(delta);
            } else {
                uint32_t idx = 0u;
                while (idx < 256u) {
                    const uint8_t p = ml2.page_prot[idx];
                    uint32_t end_idx = idx + 1u;
                    while (end_idx < 256u && ml2.page_prot[end_idx] == p) {
                        ++end_idx;
                    }
                    protect_mapped_span_view(v, (sec << 20) + (idx << 12), (end_idx - idx) << 12, p);
                    idx = end_idx;
                }
                if (auto* existing = v.find_mixed_l2(sec)) {
                    existing->page_prot = ml2.page_prot;
                } else {
                    v.mixed_l2_cache.push_back(MixedL2CacheEntry{sec, ml2.page_prot});
                }
                v.sec_base_prot[sec] = FM_MIXED;
                sec_changed[sec] = 1u;
            }
        }

        if (!strict_align) {
            auto mixed_page_rewritten = [&](uint32_t sec, uint32_t idx) -> bool {
                if (sec_changed[sec] != 0u) return true;
                for (const auto& d : mixed_l2_deltas) {
                    if (d.sec == sec) {
                        return (d.dirty_bits[idx >> 6] & (1ull << (idx & 63u))) != 0ull;
                    }
                }
                return false;
            };
            auto underlying_is_rw = [&](uint32_t ppage) -> bool {
                const uint32_t sec = ppage >> 8;
                if (desired[sec] == FM_RW) return true;
                if (desired[sec] == FM_MIXED) {
                    if (const auto* mc = v.find_mixed_l2(sec)) {
                        return mc->page_prot[ppage & 0xFFu] == FM_RW;
                    }
                }
                return false;
            };
            std::vector<uint32_t> target_ro;
            target_ro.reserve(watched_code_pages.size() + 32u);
            for (uint32_t ppage : watched_code_pages) {
                if (ppage < (1u << 20) && underlying_is_rw(ppage)) {
                    target_ro.push_back(ppage);
                }
            }
            if (mmu_on) {
                if (is_lpae) {
                    for (uint64_t ppage : watched_lpae_pt_pages) {
                        if (ppage < (1ull << 20) && underlying_is_rw(static_cast<uint32_t>(ppage))) {
                            target_ro.push_back(static_cast<uint32_t>(ppage));
                        }
                    }
                } else if (watched_l1_page != 0xFFFFFFFFu) {
                    for (uint32_t i = 0u; i < 4u; ++i) {
                        const uint32_t p = watched_l1_page + i;
                        if (p < (1u << 20) && underlying_is_rw(p)) target_ro.push_back(p);
                    }
                    for (uint32_t ppage : watched_l2_pages) {
                        if (ppage < (1u << 20) && underlying_is_rw(ppage)) target_ro.push_back(ppage);
                    }
                }
            }
            if (num_views > 1u) {
                const uint32_t self_idx = view_index(core);
                for (uint32_t j = 0u; j < num_views; ++j) {
                    if (j == self_idx) continue;
                    const FastmemCoreView& pv = views[j];
                    if (!pv.sig.mmu_on) continue;
                    if (pv.last_is_lpae) {
                        for (uint64_t ppage : pv.last_lpae_pt_pages) {
                            if (ppage < (1ull << 20) && underlying_is_rw(static_cast<uint32_t>(ppage))) {
                                target_ro.push_back(static_cast<uint32_t>(ppage));
                            }
                        }
                    } else if (pv.last_l1_page != 0xFFFFFFFFu) {
                        for (uint32_t i = 0u; i < 4u; ++i) {
                            const uint32_t p = pv.last_l1_page + i;
                            if (p < (1u << 20) && underlying_is_rw(p)) target_ro.push_back(p);
                        }
                        for (uint32_t ppage : pv.last_l2_pages) {
                            if (ppage < (1u << 20) && underlying_is_rw(ppage)) target_ro.push_back(ppage);
                        }
                    }
                }
            }
            std::sort(target_ro.begin(), target_ro.end());
            target_ro.erase(std::unique(target_ro.begin(), target_ro.end()), target_ro.end());

            if (!v.ro_4k_pages.empty()) {
                std::vector<uint32_t> kept_ro;
                std::vector<uint32_t> unprot_rw;
                kept_ro.reserve(v.ro_4k_pages.size());
                for (uint32_t ppage : v.ro_4k_pages) {
                    const uint32_t sec = ppage >> 8;
                    const uint32_t idx = ppage & 0xFFu;
                    const bool still_target = std::binary_search(target_ro.begin(), target_ro.end(), ppage);
                    if (!still_target || !underlying_is_rw(ppage)) {
                        if (underlying_is_rw(ppage) && !mixed_page_rewritten(sec, idx)) {
                            unprot_rw.push_back(ppage);
                        }
                        v.protected_4k_pages[ppage >> 6] &= ~(1ull << (ppage & 63u));
                    } else {
                        kept_ro.push_back(ppage);
                    }
                }
                if (!unprot_rw.empty()) {
                    std::sort(unprot_rw.begin(), unprot_rw.end());
                    protect_sorted_ppages_view(v, unprot_rw, FM_RW);
                }
                v.ro_4k_pages.swap(kept_ro);
            }
            {
                std::vector<uint32_t> newly_ro;
                newly_ro.reserve(target_ro.size());
                for (uint32_t ppage : target_ro) {
                    const uint32_t sec = ppage >> 8;
                    const uint32_t idx = ppage & 0xFFu;
                    if (!v.is_page_protected(ppage) || mixed_page_rewritten(sec, idx)) {
                        newly_ro.push_back(ppage);
                        v.mark_page_protected(ppage);
                    }
                }
                if (!newly_ro.empty()) {
                    /* target_ro is already sorted & unique */
                    protect_sorted_ppages_view(v, newly_ro, FM_RO);
                }
            }
        } else {
            v.clear_protected_pages_fast();
        }

        v.last_l1_page = watched_l1_page;
        v.last_l2_pages = std::move(watched_l2_pages);
        v.last_l2_tables = std::move(watched_l2_tables);
        v.l2_tables_complete = l2_tables_complete;
        v.last_is_lpae = is_lpae;
        v.last_lpae_pt_pages = std::move(watched_lpae_pt_pages);
        v.last_lpae_tables = std::move(watched_lpae_tables);
        v.lpae_tables_complete = lpae_tables_complete;
        v.has_mode_sensitive_fm = mode_sensitive_fm;

        {
            std::vector<uint32_t> new_low_pt;
            std::vector<uint64_t> new_high_pt;
            if (mmu_on) {
                if (is_lpae) {
                    new_low_pt.reserve(v.last_lpae_pt_pages.size());
                    for (uint64_t ppage : v.last_lpae_pt_pages) {
                        if (ppage < (1ull << 20)) new_low_pt.push_back(static_cast<uint32_t>(ppage));
                        else new_high_pt.push_back(ppage);
                    }
                } else if (v.last_l1_page != 0xFFFFFFFFu) {
                    new_low_pt.reserve(v.last_l2_pages.size() + 4u);
                    for (uint32_t i = 0u; i < 4u; ++i) {
                        if (v.last_l1_page + i < (1u << 20)) new_low_pt.push_back(v.last_l1_page + i);
                    }
                    for (uint32_t ppage : v.last_l2_pages) {
                        if (ppage < (1u << 20)) new_low_pt.push_back(ppage);
                    }
                }
                std::sort(new_low_pt.begin(), new_low_pt.end());
                new_low_pt.erase(std::unique(new_low_pt.begin(), new_low_pt.end()), new_low_pt.end());
            }
            const uint8_t vbit = static_cast<uint8_t>(1u << vidx);
            std::vector<uint32_t> old_tracked = std::move(v.tracked_low_pt_pages);
            v.tracked_low_pt_pages = new_low_pt;
            for (uint32_t np : new_low_pt) {
                if (arena_pt_watch_mask) {
                    (*arena_pt_watch_mask)[np].fetch_or(vbit, std::memory_order_acq_rel);
                }
                if (dual_view && core_mmu != nullptr) {
                    bool already_synced = true;
                    core_mmu->watch_pt_page_from_sync(np, already_synced);
                    if (!already_synced && out_unsynced_pt_pages != nullptr) {
                        out_unsynced_pt_pages->push_back(np);
                    }
                }
            }
            {
                std::lock_guard<std::mutex> hlk(high_pt_lock);
                v.high_pt_pages = std::move(new_high_pt);
                if (v.high_pt_pages.empty()) {
                    high_pt_watch_views_mask.fetch_and(~(1u << vidx), std::memory_order_acq_rel);
                } else {
                    high_pt_watch_views_mask.fetch_or(1u << vidx, std::memory_order_acq_rel);
                }
            }
            for (uint32_t old_p : old_tracked) {
                if (!std::binary_search(new_low_pt.begin(), new_low_pt.end(), old_p)) {
                    if (arena_pt_watch_mask) {
                        (*arena_pt_watch_mask)[old_p].fetch_and(static_cast<uint8_t>(~vbit), std::memory_order_acq_rel);
                    }
                    if (dual_view && core_mmu != nullptr) {
                        core_mmu->unwatch_pt_page_from_sync(old_p);
                    }
                }
            }
            v.view_lpae_epoch.fetch_add(1u, std::memory_order_release);
        }
        if (mmu_on && num_views > 1u) {
            std::vector<uint32_t> peer_pt_pages;
            if (is_lpae) {
                peer_pt_pages.reserve(v.last_lpae_pt_pages.size());
                for (uint64_t ppage : v.last_lpae_pt_pages) {
                    if (ppage < (1ull << 20)) peer_pt_pages.push_back(static_cast<uint32_t>(ppage));
                }
            } else if (v.last_l1_page != 0xFFFFFFFFu) {
                peer_pt_pages.reserve(v.last_l2_pages.size() + 4u);
                for (uint32_t i = 0u; i < 4u; ++i) {
                    if (v.last_l1_page + i < (1u << 20)) peer_pt_pages.push_back(v.last_l1_page + i);
                }
                for (uint32_t ppage : v.last_l2_pages) {
                    if (ppage < (1u << 20)) peer_pt_pages.push_back(ppage);
                }
            }
            if (!peer_pt_pages.empty()) {
                protect_pages_ro_all_coalesced(peer_pt_pages, false);
            }
        }
        std::atomic_ref<uint32_t>(v.pt_dirty).store(0u, std::memory_order_release);
        v.sig.mmu_on = mmu_on;
        v.sig.user_mode = user_mode;
        v.sig.strict_align = strict_align;
        v.sig.sctlr_bits = sctlr_bits;
        v.sig.ttbr0_64 = cp15.ttbr0_64;
        v.sig.ttbr1_64 = cp15.ttbr1_64;
        v.sig.ttbcr = cp15.ttbcr;
        v.sig.dacr = cp15.dacr;
        v.sig.prrr = cp15.prrr;
        v.sig.nmrr = cp15.nmrr;
        v.sig.bus_gen = bus_gen;
        std::atomic_ref<uint32_t>(v.sig.valid).store(1u, std::memory_order_release);
    }
};

}  // namespace

struct CoreState;

struct RoMmioRange {
    uint32_t phys_base = 0u;
    uint32_t size = 0u;
    const uint8_t* host_ptr = nullptr; /* nullptr => constant zero range */
};

struct HighRamBacking {
    uint64_t phys_base = 0u;
    uint64_t size = 0u;
    uint8_t* ptr = nullptr;
};

static uint8_t* alloc_demand_zero_ram(uint64_t size) {
    if (size == 0u) return nullptr;
#if defined(__linux__)
    void* p = mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return nullptr;
#ifdef MADV_HUGEPAGE
    if (size >= THP_MIN_BYTES) {
        (void)madvise(p, static_cast<size_t>(size), MADV_HUGEPAGE);
    }
#endif
    return static_cast<uint8_t*>(p);
#elif defined(_WIN32)
    void* p = VirtualAlloc(nullptr, static_cast<SIZE_T>(size), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return static_cast<uint8_t*>(p);
#else
    return nullptr;
#endif
}

static void free_demand_zero_ram(uint8_t* ptr, uint64_t size) {
    if (!ptr || size == 0u) return;
#if defined(__linux__)
    munmap(ptr, static_cast<size_t>(size));
#elif defined(_WIN32)
    (void)size;
    VirtualFree(ptr, 0, MEM_RELEASE);
#else
    (void)ptr;
    (void)size;
#endif
}

struct FujiDynEngine {
    uint32_t num_cores = 1;
    uint32_t cbar_base = 0xFFFF0000u;
    PhysMemoryBus bus;
    FujiFastmemArena fastmem;
    std::vector<HighRamBacking> high_ram_backings;
    std::unique_ptr<Dynarmic::ExclusiveMonitor> exclusive_monitor;

    ~FujiDynEngine();

    FujiDynMmioReadFn mmio_read_cb = nullptr;
    FujiDynMmioWriteFn mmio_write_cb = nullptr;
    void* mmio_user = nullptr;

    uint32_t auto_excp_mask = 0u;
    uint32_t cpu_profile = FUJI_CPU_PROFILE_DEFAULT;
    bool trap_thumb = false;
    std::atomic<uint64_t> wfi_skips_total{0u};
    std::atomic<uint64_t> wfi_skipped_ticks_total{0u};
    uint64_t last_run_wfi_skips = 0u;
    uint64_t last_run_wfi_skipped_ticks = 0u;
    std::atomic<uint32_t> wfe_event_mask{0u};
    std::atomic<uint32_t> active_core{0u};
    std::atomic<uint64_t> current_vtick{0u};
    uint32_t vtick_divider = 1u;   /* CPU instructions per 1 virtual 54 MHz timer tick (>= 1) */
    uint32_t vtick_shift = 0u;     /* Non-zero when vtick_divider is a power of 2 (> 1) */
    uint32_t vtick_mask = 0u;      /* (vtick_divider - 1) when vtick_shift > 0 */
    uint32_t vtick_subticks = 0u;  /* Fractional instruction carry in [0, vtick_divider - 1] */
    std::atomic<bool> in_cluster_fast{false};
    std::atomic<bool> host_halt_requested{false};
    std::atomic<uint32_t> cluster_runnable_mask{0u};
    std::atomic<uint32_t> cluster_wfe_waiting_mask{0u};
    std::atomic<uint32_t> cluster_wfi_waiting_mask{0u};
    std::atomic<uint32_t> cluster_sev_seen_mask{0u};
    std::atomic<uint32_t> cluster_irq_woken_mask{0u};

    /* Multi-core host-threaded SMP synchronization & persistent worker pool.
     * Cache-line isolate hot cross-core locks & atomics to eliminate dual-socket / SMP false sharing. */
    alignas(64) mutable std::mutex gic_lock;
    alignas(64) mutable std::mutex timer_lock;
    alignas(64) mutable std::mutex ro_mmio_lock;
    alignas(64) mutable std::mutex meta_lock;
    std::atomic<bool> smp_host_threads{false};
    alignas(64) std::atomic<bool> mt_epoch_active{false};
    alignas(64) std::atomic<bool> mt_epoch_stop_requested{false};
    std::atomic<uint32_t> mt_halt_core{0xFFFFFFFFu};
    std::atomic<uint64_t> active_epoch_end_vtick{std::numeric_limits<uint64_t>::max()};

    struct alignas(64) MtMmioRequest {
        std::atomic<uint32_t> state{0u}; /* 0=idle, 1=pending, 2=done */
        std::atomic<uint32_t> parked{0u};
        bool is_write = false;
        uint32_t phys_addr = 0u;
        uint32_t size = 0u;
        uint64_t write_val = 0u;
        uint64_t read_result = 0u;
        uint32_t pc = 0u;
        uint32_t cpsr = 0u;
    };
    struct alignas(64) PaddedWorkerGen {
        std::atomic<uint64_t> value{0u};
        std::atomic<uint64_t> entered{0u};
    };
    std::array<MtMmioRequest, FUJI_DYN_MAX_CORES> mt_mmio_reqs{};
    alignas(64) std::atomic<uint32_t> mt_mmio_pending_mask{0u};
    std::mutex mt_pool_mutex;
    std::array<std::condition_variable, FUJI_DYN_MAX_CORES> mt_worker_wake_cv;
    std::condition_variable mt_owner_cv;
    std::array<std::condition_variable, FUJI_DYN_MAX_CORES> mt_mmio_done_cv;
    std::array<PaddedWorkerGen, FUJI_DYN_MAX_CORES> mt_worker_gen{};
    alignas(64) std::atomic<uint32_t> mt_epoch_mask{0u};
    uint64_t mt_epoch_budget = 0u;
    uint64_t mt_epoch_total_cap = 0u;
    uint64_t mt_epoch_base_vtick = 0u;
    uint32_t mt_epoch_base_subticks = 0u;
    alignas(64) std::atomic<uint32_t> mt_workers_remaining{0u};
    alignas(64) std::atomic<uint32_t> mt_workers_parked_mask{0u};
    alignas(64) std::atomic<uint32_t> mt_owner_parked{0u};
    alignas(64) std::atomic<bool> mt_shutdown{false};
    std::array<std::thread, FUJI_DYN_MAX_CORES> mt_workers{};
    bool mt_workers_started = false;
    bool mt_owner_in_mmio_cb = false;
    struct alignas(64) PaddedCoreMmioEma {
        std::atomic<uint32_t> rate{0u};
    };
    uint32_t mt_owner_core = 0u;
    uint32_t mt_ema_epoch_counter = 0u;
    std::array<PaddedCoreMmioEma, FUJI_DYN_MAX_CORES> core_mmio_ema{};
    bool mt_diag_enabled = (std::getenv("FUJI_MT_DIAG") != nullptr);
    struct MtDiagStats {
        std::atomic<uint64_t> active_hist[5]{};
        std::atomic<uint64_t> core_exec[4]{};
        std::atomic<uint64_t> worker_mmio_r{0};
        std::atomic<uint64_t> worker_mmio_w{0};
        std::atomic<uint64_t> core0_mmio_r{0};
        std::atomic<uint64_t> core0_mmio_w{0};
        std::atomic<uint64_t> userdef2_r_halts{0};
        std::atomic<uint64_t> userdef2_w_halts{0};
        std::atomic<uint64_t> owner_parks{0};
        std::atomic<uint64_t> worker_parks{0};
        std::atomic<uint64_t> mt_core0_ns{0};
        std::atomic<uint64_t> mt_wait_ns{0};
        std::atomic<uint64_t> st_exec_ns{0};
        std::atomic<uint64_t> mt_epochs{0};
        std::atomic<uint64_t> mt_total_cap_short{0};
    } mt_diag{};

    inline bool mt_should_stop_epoch() const {
        return host_halt_requested.load(std::memory_order_acquire) ||
               mt_epoch_stop_requested.load(std::memory_order_acquire);
    }

    inline void bump_stat(uint64_t& field) {
        if (mt_epoch_active.load(std::memory_order_relaxed)) {
            std::atomic_ref<uint64_t>(field).fetch_add(1u, std::memory_order_relaxed);
        } else {
            ++field;
        }
    }

    inline void advance_vtick_max(uint64_t cand) {
        uint64_t cur = current_vtick.load(std::memory_order_relaxed);
        while (cand > cur && !current_vtick.compare_exchange_weak(
                                 cur, cand, std::memory_order_release, std::memory_order_relaxed)) {}
    }

    void ensure_mt_workers_started();
    void shutdown_mt_workers();
    void mt_worker_loop(uint32_t worker_core_id);
    uint64_t live_vtick(CoreState* caller = nullptr);
    void drain_worker_mmio_requests();
    uint64_t submit_worker_mmio_request(uint32_t worker_core_id, bool is_write, uint32_t phys_addr,
                                        uint32_t size, uint64_t write_val, uint32_t pc, uint32_t cpsr);
    void halt_other_active_cores_mt(uint32_t except_core, Dynarmic::HaltReason hr);
    void request_mt_epoch_stop(uint32_t triggering_core);
    bool finish_broadcast_xcore_mt(uint32_t sender_core, CoreState* self, bool defer_wait,
                                 uint32_t prev_self_active, uint32_t active_wait_mask, uint32_t wait_ops);
    bool broadcast_xcore_op_mt(uint32_t sender_core, uint32_t op_mask);
    bool broadcast_xcore_ranges_inval_mt(uint32_t sender_core, const CodeInvalRange* ranges,
                                         uint32_t range_count, uint32_t extra_ops);
    bool broadcast_xcore_range_inval_mt(uint32_t sender_core, uint32_t va, uint32_t size, uint32_t extra_ops);
    void wait_for_xcore_peers_mt(uint32_t sender_core, uint32_t active_wait_mask, uint32_t wait_ops);

    /* Shared off-heap live-state buffer written before MMIO upcalls & on run/CPSR updates */
    FujiDynLiveState* live_state = nullptr;

    /* Native C++ GICv2 fastpath operating in-place on shared FujiDynGicShadow */
    GicV2Fastpath gic_fastpath;

    /* Native C++ soc-timer read shadow (0xFFF3C000..0xFFF3C04F) + V3 inline comparator IRQ auto-raise */
    TimerShadowBank<FUJI_DYN_TIMER_CHANNELS> timer_bank;
    uint32_t shared_timer_base = 0u;
    const FujiDynTimerShadow* shared_timer_shadow = nullptr;
    FujiDynTimerShadow* rw_timer_shadow = nullptr;
    FujiDynTimerIrqShadow* timer_irq_shadow = nullptr;

    inline bool try_gic_v3_read(uint32_t core, uint32_t phys_addr, uint32_t sz, uint32_t& out_val) {
        if (!gic_fastpath.is_active()) return false;
        if (gic_fastpath.try_read(core, phys_addr, sz, out_val)) return true;

        /* DYN-V3 inline GICD_ICFGR (0xC00..0xC7C) read fastpath */
        GicV2ShadowState* sp = gic_fastpath.shadow();
        if (!sp || core >= sp->core_count || sz != 4u) return false;
        const uint32_t dist_off = phys_addr - gic_fastpath.gicd_base();
        if (dist_off >= 0xC00u && dist_off < 0xC80u && (dist_off & 3u) == 0u) {
            const uint32_t first = ((dist_off - 0xC00u) >> 2) * 16u;
            uint32_t edge16 = 0u;
            if (first < 32u) {
                edge16 = (sp->cores[core].local_edge >> first) & 0xFFFFu;
            } else {
                const uint32_t w = first >> 6;
                const uint32_t sh = first & 63u;
                edge16 = static_cast<uint32_t>((sp->shared_edge[w] >> sh) & 0xFFFFull);
            }
            uint32_t current = 0u;
            while (edge16 != 0u) {
                const uint32_t b = static_cast<uint32_t>(std::countr_zero(edge16));
                edge16 &= (edge16 - 1u);
                current |= (2u << (b * 2u));
            }
            out_val = current;
            ++sp->fast_hits;
            return true;
        }
        return false;
    }

    inline bool try_gic_v3_write(uint32_t core, uint32_t phys_addr, uint32_t sz, uint32_t val) {
        if (!gic_fastpath.is_active()) return false;
        if (gic_fastpath.try_write(core, phys_addr, sz, val)) return true;

        /* DYN-V3 inline GICD_ITARGETSR (0x800..0x9FF), GICD_ICFGR (0xC00..0xC7F),
         * GICD_ISENABLER/ICENABLER/ISPENDR/ICPENDR (0x100..0x2BC),
         * GICD_SGIR (0xF00), and GICD_CPENDSGIR (0xF10..0xF1C) fastpath */
        GicV2ShadowState* sp = gic_fastpath.shadow();
        if (!sp || core >= sp->core_count) return false;
        const uint32_t dist_off = phys_addr - gic_fastpath.gicd_base();
        if (dist_off >= 0x800u && dist_off < 0xA00u) {
            if ((sz != 1u && sz != 2u && sz != 4u) || (dist_off & (sz - 1u)) != 0u) return false;
            const uint32_t first = dist_off - 0x800u;
            if (first + sz > 512u) return false;
            const uint32_t field_mask = (1u << sp->core_count) - 1u;
            uint32_t refresh_mask = 0u;
            bool changed = false;
            for (uint32_t i = 0u; i < sz; ++i) {
                const uint32_t irq = first + i;
                if (irq >= 32u) {
                    const uint32_t idx = irq - 32u;
                    const uint8_t next_t = static_cast<uint8_t>((val >> (i * 8u)) & field_mask);
                    const uint8_t old_t = sp->shared_targets[idx];
                    if (next_t != old_t) {
                        sp->shared_targets[idx] = next_t;
                        const uint32_t w = irq >> 6;
                        const uint64_t bit = 1ull << (irq & 63u);
                        for (uint32_t c = 0u; c < GIC_V2_MAX_CORES; ++c) {
                            if ((next_t & (1u << c)) != 0u) sp->target_core_bits[c][w] |= bit;
                            else sp->target_core_bits[c][w] &= ~bit;
                        }
                        sp->dirty_spi_mask |= (1u << 3);
                        refresh_mask |= static_cast<uint32_t>(old_t | next_t);
                        changed = true;
                    }
                }
            }
            if (changed) {
                ++sp->native_seq;
                if (refresh_mask != 0u) {
                    GicV2Fastpath::refresh_mask_pending(*sp, refresh_mask);
                }
            }
            ++sp->fast_hits;
            return true;
        }
        if (sz != 4u) return false;
        if (dist_off >= 0xC00u && dist_off < 0xC80u && (dist_off & 3u) == 0u) {
            if ((val & 0x55555555u) != 0u) return false;
            const uint32_t first = ((dist_off - 0xC00u) >> 2) * 16u;
            uint32_t new_edge16 = 0u;
            for (uint32_t b = 0u; b < 16u; ++b) {
                if ((val & (2u << (b * 2u))) != 0u) new_edge16 |= (1u << b);
            }
            if (first < 32u) {
                GicV2CoreShadow& c = sp->cores[core];
                const uint32_t old_edge16 = (c.local_edge >> first) & 0xFFFFu;
                const uint32_t diff16 = new_edge16 ^ old_edge16;
                if (diff16 != 0u) {
                    const uint32_t act16 = (c.local_active >> first) & 0xFFFFu;
                    if (act16 != 0u) return false; /* Match GicFactory active-config check */
                    c.local_edge = (c.local_edge & ~(0xFFFFu << first)) | (new_edge16 << first);
                    c.dirty_flag = 1u;
                    ++sp->native_seq;
                    GicV2Fastpath::refresh_core_pending(*sp, core);
                }
            } else {
                const uint32_t w = first >> 6;
                const uint32_t sh = first & 63u;
                const uint32_t old_edge16 = static_cast<uint32_t>((sp->shared_edge[w] >> sh) & 0xFFFFull);
                const uint32_t diff16 = new_edge16 ^ old_edge16;
                if (diff16 != 0u) {
                    const uint32_t act16 = static_cast<uint32_t>((sp->shared_active[w] >> sh) & 0xFFFFull);
                    if (act16 != 0u) {
                        const uint32_t en16 = static_cast<uint32_t>((sp->shared_enabled[w] >> sh) & 0xFFFFull);
                        const uint32_t pend16 = static_cast<uint32_t>((sp->shared_pending[w] >> sh) & 0xFFFFull);
                        const uint32_t lvl16 = static_cast<uint32_t>((sp->shared_levels[w] >> sh) & 0xFFFFull);
                        if ((diff16 & (act16 | en16 | pend16 | lvl16)) != 0u) return false;
                    }
                    sp->shared_edge[w] = (sp->shared_edge[w] & ~(0xFFFFull << sh)) |
                                         (static_cast<uint64_t>(new_edge16) << sh);
                    sp->dirty_spi_mask |= (1u << 4);
                    uint32_t refresh_mask = 0u;
                    uint32_t d = diff16;
                    while (d != 0u) {
                        const uint32_t b = static_cast<uint32_t>(std::countr_zero(d));
                        d &= (d - 1u);
                        refresh_mask |= static_cast<uint32_t>(sp->shared_targets[first + b - 32u]);
                    }
                    ++sp->native_seq;
                    if (refresh_mask != 0u) {
                        GicV2Fastpath::refresh_mask_pending(*sp, refresh_mask);
                    }
                }
            }
            ++sp->fast_hits;
            return true;
        }
        if (dist_off < 0x1000u && (dist_off & 3u) == 0u) {
            const uint32_t start = dist_off & 0xF80u;
            if ((start == 0x100u || start == 0x180u || start == 0x200u || start == 0x280u) &&
                dist_off < start + 64u) {
                const uint32_t first = (dist_off - start) << 3;
                const bool is_enable = (start == 0x100u || start == 0x180u);
                const bool set_val = (start == 0x100u || start == 0x200u);
                uint32_t bits = val;
                if (first == 0u) bits &= 0xFFFF0000u; /* SGI 0..15 ignored per GicFactory.kt */
                if (bits != 0u) {
                    if (first == 0u) {
                        GicV2CoreShadow& c = sp->cores[core];
                        uint32_t& target_word = is_enable ? c.local_enabled : c.local_pending;
                        const uint32_t next_word = set_val ? (target_word | bits) : (target_word & ~bits);
                        if (next_word != target_word) {
                            target_word = next_word;
                            c.dirty_flag = 1u;
                            ++sp->native_seq;
                            GicV2Fastpath::refresh_core_pending(*sp, core);
                        }
                    } else {
                        const uint32_t w = first >> 6;
                        const uint32_t sh = first & 32u;
                        const uint64_t mask64 = static_cast<uint64_t>(bits) << sh;
                        uint64_t& target_word = is_enable ? sp->shared_enabled[w] : sp->shared_pending[w];
                        const uint64_t next_word = set_val ? (target_word | mask64) : (target_word & ~mask64);
                        if (next_word != target_word) {
                            uint64_t diff = next_word ^ target_word;
                            target_word = next_word;
                            sp->dirty_spi_mask |= is_enable ? (1u << 2) : GIC_V2_DIRTY_SPI_PEND_ACT;
                            uint32_t refresh_mask = 0u;
                            while (diff != 0ull) {
                                const uint32_t b = static_cast<uint32_t>(std::countr_zero(diff));
                                diff &= (diff - 1ull);
                                const uint32_t irq = (w << 6) | b;
                                if (irq >= 32u) {
                                    refresh_mask |= static_cast<uint32_t>(sp->shared_targets[irq - 32u]);
                                }
                            }
                            ++sp->native_seq;
                            if (refresh_mask != 0u) {
                                GicV2Fastpath::refresh_mask_pending(*sp, refresh_mask);
                            }
                        }
                    }
                }
                ++sp->fast_hits;
                return true;
            }
        }
        if (sp->core_count <= 1u) return false;
        if (dist_off == 0xF00u) {
            const uint32_t filter = (val >> 24) & 3u;
            if ((val & ~0x03FF000Fu) != 0u || filter == 3u) return false;
            const uint32_t line = val & 0xFu;
            const uint32_t all_cores = (1u << sp->core_count) - 1u;
            uint32_t target_mask = 0u;
            if (filter == 0u) {
                target_mask = (val >> 16) & all_cores;
            } else if (filter == 1u) {
                target_mask = all_cores & ~(1u << core);
            } else {
                target_mask = 1u << core;
            }
            if (target_mask != 0u) {
                for (uint32_t tc = 0u; tc < sp->core_count; ++tc) {
                    if ((target_mask & (1u << tc)) != 0u) {
                        sp->cores[tc].sgi_senders[line] |= static_cast<uint8_t>(1u << core);
                        sp->cores[tc].local_pending |= (1u << line);
                        sp->cores[tc].dirty_flag = 1u;
                    }
                }
                ++sp->native_seq;
                GicV2Fastpath::refresh_mask_pending(*sp, target_mask);
            }
            ++sp->fast_hits;
            return true;
        }
        if (dist_off >= 0xF10u && dist_off <= 0xF1Cu && (dist_off & 3u) == 0u) {
            const uint32_t base_sgi = ((dist_off - 0xF10u) >> 2) * 4u;
            GicV2CoreShadow& c = sp->cores[core];
            bool changed = false;
            for (uint32_t b = 0u; b < 4u; ++b) {
                const uint32_t clear_mask = (val >> (b * 8u)) & 0xFFu;
                if (clear_mask != 0u) {
                    const uint32_t sgi = base_sgi + b;
                    const uint8_t next_senders = static_cast<uint8_t>(c.sgi_senders[sgi] & ~clear_mask);
                    if (next_senders != c.sgi_senders[sgi]) {
                        c.sgi_senders[sgi] = next_senders;
                        if (next_senders == 0u) {
                            c.local_pending &= ~(1u << sgi);
                        }
                        changed = true;
                    }
                }
            }
            if (changed) {
                c.dirty_flag = 1u;
                ++sp->native_seq;
                GicV2Fastpath::refresh_core_pending(*sp, core);
            }
            ++sp->fast_hits;
            return true;
        }
        return false;
    }

    inline bool inline_timer_irq_active() const {
        return rw_timer_shadow != nullptr && rw_timer_shadow->active != 0u &&
               timer_irq_shadow != nullptr && (timer_irq_shadow->active & 1u) != 0u &&
               gic_fastpath.is_active();
    }

    inline uint64_t earliest_inline_timer_deadline() const {
        if (!inline_timer_irq_active()) return std::numeric_limits<uint64_t>::max();
        uint64_t earliest = std::numeric_limits<uint64_t>::max();
        const FujiDynTimerShadow* ts = rw_timer_shadow;
        const FujiDynTimerIrqShadow* is = timer_irq_shadow;
        const GicV2ShadowState* gic = gic_fastpath.shadow();
        for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) {
            const FujiDynTimerChannel& ch = ts->channels[i];
            if (ch.has_deadline == 0u) continue;
            /* Unrouted or GIC-masked channels (e.g. Linux ch3 lockless sched_clock) cannot wake
             * WFI and wrap silently in try_fire_inline_timers without shortening epochs. */
            const int32_t irq = is->irq_routes[i];
            if (irq < 32 || irq >= static_cast<int32_t>(GIC_V2_MAX_IRQS)) continue;
            if (gic != nullptr) {
                const uint32_t w = static_cast<uint32_t>(irq) >> 6;
                const uint64_t bit = 1ull << (static_cast<uint32_t>(irq) & 63u);
                if ((gic->shared_enabled[w] & bit) == 0ull) continue;
            }
            if (ch.deadline < earliest) {
                earliest = ch.deadline;
            }
        }
        return earliest;
    }

    /* Fires all due soc-timer channels directly into GicV2Fastpath (zero Java upcalls).
     * Unrouted or GIC-masked channels (e.g. Linux ch3 lockless sched_clock) wrap silently in C++.
     * Returns: >0 count of fired IRQ channels, 0 if none fired, -1 if an enabled unqualified channel needs Java. */
    inline int32_t try_fire_inline_timers(uint64_t now_tick) {
        if (!inline_timer_irq_active()) return 0;
        FujiDynTimerShadow* ts = rw_timer_shadow;
        FujiDynTimerIrqShadow* is = timer_irq_shadow;
        GicV2ShadowState* gic = gic_fastpath.shadow();
        if (!gic) return 0;

        /* Preflight all due channels before mutating any state (bit-exact to TimerFactory.beforeInstruction) */
        uint32_t due_mask = 0u;
        uint32_t silent_wrap_mask = 0u;
        for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) {
            const FujiDynTimerChannel& ch = ts->channels[i];
            if (ch.has_deadline == 0u || now_tick < ch.deadline) continue;
            const int32_t irq = is->irq_routes[i];
            if (irq < 32 || irq >= static_cast<int32_t>(GIC_V2_MAX_IRQS)) {
                silent_wrap_mask |= (1u << i);
                continue;
            }
            const uint32_t w = static_cast<uint32_t>(irq) >> 6;
            const uint64_t bit = 1ull << (static_cast<uint32_t>(irq) & 63u);
            if ((gic->shared_enabled[w] & bit) == 0ull) {
                silent_wrap_mask |= (1u << i);
                continue;
            }
            if ((gic->shared_edge[w] & bit) == 0ull || (gic->shared_levels[w] & bit) != 0ull) {
                return -1;
            }
            due_mask |= (1u << i);
        }
        if (due_mask == 0u && silent_wrap_mask == 0u) return 0;

        if (silent_wrap_mask != 0u) {
            for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) {
                if ((silent_wrap_mask & (1u << i)) == 0u) continue;
                FujiDynTimerChannel& ch = ts->channels[i];
                const uint64_t period = (ch.reload & 0xFFFFFFFFull) + 1ull;
                const uint64_t count = ((now_tick - ch.deadline) / period) + 1ull;
                ch.deadline += count * period;
                is->fired_periods[i] += count;
            }
            is->dirty = 1u;
            is->last_fire_tick = now_tick;
        }
        if (due_mask == 0u) return 0;

        uint32_t refresh_cores = 0u;
        int32_t fired = 0;
        for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) {
            if ((due_mask & (1u << i)) == 0u) continue;
            FujiDynTimerChannel& ch = ts->channels[i];
            const uint64_t period = (ch.reload & 0xFFFFFFFFull) + 1ull;
            const uint64_t count = ((now_tick - ch.deadline) / period) + 1ull;
            ch.deadline += count * period;
            is->fired_periods[i] += count;

            const uint32_t irq = static_cast<uint32_t>(is->irq_routes[i]);
            const uint32_t w = irq >> 6;
            const uint64_t bit = 1ull << (irq & 63u);
            gic->shared_pending[w] |= bit;
            gic->dirty_spi_mask |= GIC_V2_DIRTY_SPI_PEND_ACT;
            refresh_cores |= static_cast<uint32_t>(gic->shared_targets[irq - 32u]);
            ++fired;
        }
        is->dirty = 1u;
        is->last_fire_tick = now_tick;
        ++gic->native_seq;
        if (refresh_cores != 0u) {
            GicV2Fastpath::refresh_mask_pending(*gic, refresh_cores);
        }
        return fired;
    }

    /* Native C++ open-addressed RO/retained 32-bit MMIO shadow cache via dynarmic::a32_sys */
    RoMmioShadowTable<FUJI_DYN_RO_MMIO_SLOTS> ro_mmio;
    std::atomic<bool> ro_mmio_nonempty{false};

    /* Contiguous read-only MMIO range fastpaths (e.g. soc-isp 56 KiB stats/result surfaces) */
    std::array<RoMmioRange, FUJI_DYN_RO_MMIO_RANGES> ro_ranges{};
    uint32_t ro_range_count = 0u;
    std::atomic<uint32_t> ro_range_min_addr{0xFFFFFFFFu};
    std::atomic<uint64_t> ro_range_max_end{0u};

    /* Lock-free page-indexed MMIO shadow fastpath (per-register read-valid bitmap, ~10-20 ns) */
    static constexpr uint32_t MMIO_SHADOW_PAGE_TABLE_SIZE = 256u;
    static constexpr uint32_t MMIO_SHADOW_PAGE_TABLE_MASK = MMIO_SHADOW_PAGE_TABLE_SIZE - 1u;
    struct MmioShadowPage {
        std::atomic<uint32_t> active{0u};
        uint32_t phys_page_base = 0u;
        uint32_t word_count = 0u;
        uint32_t flags = 0u;
        const uint32_t* words_ptr = nullptr;
        const uint64_t* valid_bitmap_ptr = nullptr;
        std::unique_ptr<std::array<uint32_t, 1024>> owned_words;
        std::unique_ptr<std::array<uint64_t, 16>> owned_bitmap;
    };
    std::array<MmioShadowPage, MMIO_SHADOW_PAGE_TABLE_SIZE> mmio_shadow_pages{};
    std::atomic<uint32_t> mmio_shadow_page_count{0u};
    std::atomic<uint32_t> mmio_shadow_min_addr{0xFFFFFFFFu};
    std::atomic<uint64_t> mmio_shadow_max_end{0u};

    static inline uint32_t hash_mmio_shadow_page(uint32_t page_base) {
        return ((page_base >> 12) * 2654435761u) & MMIO_SHADOW_PAGE_TABLE_MASK;
    }

    inline void recompute_mmio_shadow_bounds() {
        uint32_t cnt = 0u;
        uint32_t mn = 0xFFFFFFFFu;
        uint64_t mx = 0u;
        for (const auto& sp : mmio_shadow_pages) {
            if (sp.active.load(std::memory_order_acquire) == 0u) continue;
            ++cnt;
            if (sp.phys_page_base < mn) mn = sp.phys_page_base;
            const uint64_t e = static_cast<uint64_t>(sp.phys_page_base) + (static_cast<uint64_t>(sp.word_count) << 2);
            if (e > mx) mx = e;
        }
        mmio_shadow_min_addr.store(mn, std::memory_order_release);
        mmio_shadow_max_end.store(mx, std::memory_order_release);
        mmio_shadow_page_count.store(cnt, std::memory_order_release);
    }

    inline bool try_read_mmio_shadow_page(uint32_t phys_addr, uint32_t sz, uint32_t& out_val) const {
        if (mmio_shadow_page_count.load(std::memory_order_relaxed) == 0u) [[likely]] return false;
        const uint32_t mn = mmio_shadow_min_addr.load(std::memory_order_relaxed);
        const uint64_t mx = mmio_shadow_max_end.load(std::memory_order_relaxed);
        if (phys_addr < mn || (static_cast<uint64_t>(phys_addr) + sz) > mx) [[likely]] return false;
        const uint32_t page = phys_addr & ~0xFFFu;
        const uint32_t off = phys_addr & 0xFFFu;
        if (((off & 3u) + sz) > 4u) return false; /* cross-word unaligned read falls through */
        const uint32_t word_idx = off >> 2;
        uint32_t idx = hash_mmio_shadow_page(page);
        for (uint32_t probe = 0u; probe < MMIO_SHADOW_PAGE_TABLE_SIZE; ++probe) {
            const MmioShadowPage& sp = mmio_shadow_pages[idx];
            const uint32_t st = sp.active.load(std::memory_order_acquire);
            if (st == 0u) return false;
            if (st == 1u && sp.phys_page_base == page) {
                if (word_idx >= sp.word_count || !sp.words_ptr || !sp.valid_bitmap_ptr) return false;
                const uint64_t bm = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(sp.valid_bitmap_ptr[word_idx >> 6]))
                                        .load(std::memory_order_acquire);
                if ((bm & (1ull << (word_idx & 63u))) == 0ull) return false;
                const uint32_t raw = std::atomic_ref<uint32_t>(const_cast<uint32_t&>(sp.words_ptr[word_idx]))
                                         .load(std::memory_order_acquire);
                const uint32_t shifted = raw >> ((off & 3u) * 8u);
                out_val = (sz == 4u) ? shifted : ((sz == 2u) ? (shifted & 0xFFFFu) : (shifted & 0xFFu));
                return true;
            }
            idx = (idx + 1u) & MMIO_SHADOW_PAGE_TABLE_MASK;
        }
        return false;
    }

    /* Returns: 0 = pass through to JVM upcall, 1 = drop silently, 2 = trap with DABT permission fault. */
    inline uint32_t check_write_mmio_shadow_page(uint32_t phys_addr, uint32_t sz) const {
        if (mmio_shadow_page_count.load(std::memory_order_relaxed) == 0u) [[likely]] return 0u;
        const uint32_t mn = mmio_shadow_min_addr.load(std::memory_order_relaxed);
        const uint64_t mx = mmio_shadow_max_end.load(std::memory_order_relaxed);
        if (phys_addr < mn || (static_cast<uint64_t>(phys_addr) + sz) > mx) [[likely]] return 0u;
        const uint32_t page = phys_addr & ~0xFFFu;
        uint32_t idx = hash_mmio_shadow_page(page);
        for (uint32_t probe = 0u; probe < MMIO_SHADOW_PAGE_TABLE_SIZE; ++probe) {
            const MmioShadowPage& sp = mmio_shadow_pages[idx];
            const uint32_t st = sp.active.load(std::memory_order_acquire);
            if (st == 0u) return 0u;
            if (st == 1u && sp.phys_page_base == page) {
                if ((sp.flags & FUJI_DYN_MMIO_SHADOW_FLAG_WRITE_TRAP) != 0u) return 2u;
                if ((sp.flags & FUJI_DYN_MMIO_SHADOW_FLAG_WRITE_DROP) != 0u) return 1u;
                return 0u;
            }
            idx = (idx + 1u) & MMIO_SHADOW_PAGE_TABLE_MASK;
        }
        return 0u;
    }

    /* QSPI/ROM Read-Only Aperture Guard (e.g. 0xFFFD8000 QSPI NOR XIP backing + strict RO drop/trap) */
    static constexpr uint32_t MAX_RO_APERTURES = 16u;
    struct RoAperture {
        uint32_t phys_base = 0u;
        uint32_t size = 0u;
        const uint8_t* backing_ptr = nullptr;
        uint32_t write_policy = FUJI_DYN_RO_APERTURE_WRITE_DROP;
    };
    std::array<RoAperture, MAX_RO_APERTURES> ro_apertures{};
    std::atomic<uint32_t> ro_aperture_count{0u};
    std::atomic<uint32_t> ro_aperture_min_addr{0xFFFFFFFFu};
    std::atomic<uint64_t> ro_aperture_max_end{0u};

    inline void recompute_ro_aperture_bounds(uint32_t cnt) {
        uint32_t mn = 0xFFFFFFFFu;
        uint64_t mx = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            if (ro_apertures[i].phys_base < mn) mn = ro_apertures[i].phys_base;
            const uint64_t e = static_cast<uint64_t>(ro_apertures[i].phys_base) + ro_apertures[i].size;
            if (e > mx) mx = e;
        }
        ro_aperture_min_addr.store(mn, std::memory_order_release);
        ro_aperture_max_end.store(mx, std::memory_order_release);
        ro_aperture_count.store(cnt, std::memory_order_release);
    }

    template <typename T>
    inline bool try_read_ro_aperture(uint32_t phys_addr, T& out_val) const {
        const uint32_t cnt = ro_aperture_count.load(std::memory_order_acquire);
        if (cnt == 0u) [[likely]] return false;
        const uint32_t mn = ro_aperture_min_addr.load(std::memory_order_relaxed);
        const uint64_t mx = ro_aperture_max_end.load(std::memory_order_relaxed);
        constexpr uint32_t sz = sizeof(T);
        if (phys_addr < mn || (static_cast<uint64_t>(phys_addr) + sz) > mx) [[likely]] return false;
        for (uint32_t i = 0u; i < cnt; ++i) {
            const RoAperture& a = ro_apertures[i];
            const uint32_t off = phys_addr - a.phys_base;
            if (phys_addr >= a.phys_base && off < a.size && sz <= (a.size - off)) {
                if (a.backing_ptr == nullptr) {
                    out_val = 0;
                } else {
                    std::memcpy(&out_val, a.backing_ptr + off, sz);
                }
                return true;
            }
        }
        return false;
    }

    /* Returns: 0 = not in aperture or WRITE_UPCALL, 1 = WRITE_DROP, 2 = WRITE_TRAP (DABT permission fault). */
    inline uint32_t check_write_ro_aperture(uint32_t phys_addr, uint32_t sz) const {
        const uint32_t cnt = ro_aperture_count.load(std::memory_order_acquire);
        if (cnt == 0u) [[likely]] return 0u;
        const uint32_t mn = ro_aperture_min_addr.load(std::memory_order_relaxed);
        const uint64_t mx = ro_aperture_max_end.load(std::memory_order_relaxed);
        if (phys_addr < mn || (static_cast<uint64_t>(phys_addr) + sz) > mx) [[likely]] return 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            const RoAperture& a = ro_apertures[i];
            const uint64_t a_end = static_cast<uint64_t>(a.phys_base) + a.size;
            if (phys_addr < a_end && (static_cast<uint64_t>(phys_addr) + sz) > a.phys_base) {
                if (a.write_policy == FUJI_DYN_RO_APERTURE_WRITE_DROP) return 1u;
                if (a.write_policy == FUJI_DYN_RO_APERTURE_WRITE_TRAP) return 2u;
                return 0u;
            }
        }
        return 0u;
    }

    inline bool is_gic_addr(uint32_t phys_addr) const {
        if (!gic_fastpath.is_active()) return false;
        const uint32_t page = phys_addr & ~0xFFFu;
        return page == gic_fastpath.gicd_base() || page == gic_fastpath.gicc_base();
    }

    inline bool is_timer_addr(uint32_t phys_addr) const {
        if (shared_timer_shadow != nullptr) {
            return (phys_addr - shared_timer_base) < 0x50u;
        }
        return timer_bank.is_active() && (phys_addr - timer_bank.phys_base()) < 0x50u;
    }

    inline bool may_hit_ro_range(uint32_t phys_addr, uint32_t sz = 1u) const {
        const uint32_t mn = ro_range_min_addr.load(std::memory_order_relaxed);
        const uint64_t mx = ro_range_max_end.load(std::memory_order_relaxed);
        return mx != 0u && phys_addr < mx && (static_cast<uint64_t>(phys_addr) + sz) > mn;
    }

    /* Generic declarative live MMIO read/write-mirror banks (component-declared, zero peripheral logic in C++) */
    struct MmioMirrorBank {
        uint32_t phys_base = 0u;
        uint32_t window_size = 0u;
        FujiDynMmioMirrorHeader* header = nullptr;
        FujiDynMmioMirrorSlot* slots = nullptr;
        FujiDynMmioRwControl* rw_control = nullptr;
        uint32_t slot_count = 0u;
    };
    struct FlatMmioMirrorEntry {
        uint32_t phys_addr = 0u;
        uint16_t bank_idx = 0u;
        uint8_t  slot_idx = 0u;
        uint8_t  width_bytes = 0u; /* 0 == empty */
    };
    static_assert(sizeof(FlatMmioMirrorEntry) == 8, "FlatMmioMirrorEntry must stay 8 bytes (8 entries/cache line)");
    static constexpr uint32_t MMIO_MIRROR_TABLE_SIZE = 32768u;
    static constexpr uint32_t MMIO_MIRROR_TABLE_MASK = MMIO_MIRROR_TABLE_SIZE - 1u;
    std::array<MmioMirrorBank, FUJI_DYN_MMIO_MIRROR_MAX_BANKS> mmio_mirror_banks{};
    uint32_t mmio_mirror_bank_count = 0u;
    std::array<FlatMmioMirrorEntry, MMIO_MIRROR_TABLE_SIZE> mmio_mirror_table{};
    uint32_t mmio_mirror_slot_total = 0u;
    uint32_t mmio_mirror_min_addr = 0xFFFFFFFFu;
    uint64_t mmio_mirror_max_end = 0u;

    static inline uint32_t hash_mmio_mirror_addr(uint32_t pa) {
        return ((pa ^ (pa >> 12)) * 2654435761u) >> 17;
    }

    void rebuild_mmio_mirror_table() {
        mmio_mirror_table.fill(FlatMmioMirrorEntry{});
        mmio_mirror_slot_total = 0u;
        uint32_t mn = 0xFFFFFFFFu;
        uint64_t mx = 0u;
        for (uint32_t b = 0u; b < mmio_mirror_bank_count; ++b) {
            const MmioMirrorBank& bank = mmio_mirror_banks[b];
            if (!bank.header || !bank.slots) continue;
            for (uint32_t s = 0u; s < bank.slot_count; ++s) {
                const FujiDynMmioMirrorSlot& slot = bank.slots[s];
                if (slot.width_bytes != 1u && slot.width_bytes != 2u && slot.width_bytes != 4u) continue;
                if (static_cast<uint64_t>(slot.offset) + slot.width_bytes > bank.window_size) continue;
                const uint64_t pa64 = static_cast<uint64_t>(bank.phys_base) + slot.offset;
                if (pa64 >= 0x100000000ull) continue;
                const uint32_t pa = static_cast<uint32_t>(pa64);
                uint32_t idx = hash_mmio_mirror_addr(pa) & MMIO_MIRROR_TABLE_MASK;
                for (uint32_t probe = 0u; probe < MMIO_MIRROR_TABLE_SIZE; ++probe) {
                    FlatMmioMirrorEntry& e = mmio_mirror_table[idx];
                    if (e.width_bytes == 0u || e.phys_addr == pa) {
                        const bool is_new = (e.width_bytes == 0u);
                        e.phys_addr = pa;
                        e.bank_idx = static_cast<uint16_t>(b);
                        e.slot_idx = static_cast<uint8_t>(s);
                        e.width_bytes = static_cast<uint8_t>(slot.width_bytes);
                        if (is_new) ++mmio_mirror_slot_total;
                        if (pa < mn) mn = pa;
                        if (pa64 + slot.width_bytes > mx) mx = pa64 + slot.width_bytes;
                        break;
                    }
                    idx = (idx + 1u) & MMIO_MIRROR_TABLE_MASK;
                }
            }
        }
        mmio_mirror_min_addr = mn;
        mmio_mirror_max_end = mx;
    }

    inline bool try_read_mmio_mirror(uint32_t phys_addr, uint32_t sz, uint32_t& out_val,
                                     uint32_t& timed_poll_counter, bool& needs_tick_flush,
                                     CoreState* caller = nullptr) {
        if (mmio_mirror_slot_total == 0u ||
            phys_addr < mmio_mirror_min_addr ||
            static_cast<uint64_t>(phys_addr) >= mmio_mirror_max_end) [[likely]] {
            return false;
        }
        uint32_t idx = hash_mmio_mirror_addr(phys_addr) & MMIO_MIRROR_TABLE_MASK;
        for (uint32_t probe = 0u; probe < MMIO_MIRROR_TABLE_SIZE; ++probe) {
            const FlatMmioMirrorEntry& e = mmio_mirror_table[idx];
            if (e.width_bytes == 0u) return false;
            if (e.phys_addr == phys_addr) {
                if (e.width_bytes != sz) return false;
                const MmioMirrorBank& bank = mmio_mirror_banks[e.bank_idx];
                const uint64_t valid_bit = 1ull << e.slot_idx;
                uint32_t* const value_ptr = &bank.slots[e.slot_idx].value;
                FujiDynMmioRwControl* const rw_control = bank.rw_control;
                const uint64_t mask = std::atomic_ref<uint64_t>(bank.header->valid_mask).load(std::memory_order_acquire);
                if ((mask & valid_bit) == 0ull) return false;
                if (rw_control != nullptr) {
                    const uint64_t tmask = std::atomic_ref<uint64_t>(rw_control->timed_mask).load(std::memory_order_acquire);
                    if ((tmask & valid_bit) != 0ull) {
                        const uint64_t deadline = std::atomic_ref<uint64_t>(rw_control->timed_until_vtick).load(std::memory_order_acquire);
                        const uint64_t now = live_vtick(caller);
                        if (now >= deadline) {
                            const uint32_t upcall = std::atomic_ref<uint32_t>(rw_control->timed_upcall_on_expire).load(std::memory_order_acquire);
                            if (upcall != 0u) return false;
                            out_val = std::atomic_ref<uint32_t>(rw_control->timed_expired_value).load(std::memory_order_acquire);
                            return true;
                        }
#if !defined(__x86_64__) && !defined(_M_X64)
                        /* Fallback for backends without CurrentRunTicks(): flush block-linked ticks via UserDefined2. */
                        const uint64_t rem = deadline - now;
                        const uint32_t stride_mask = (rem > 64u) ? 7u : 0u;
                        if (((++timed_poll_counter) & stride_mask) == 0u) {
                            needs_tick_flush = true;
                        }
#else
                        (void)timed_poll_counter;
#endif
                    }
                    if (valid_bit == 1ull &&
                        (std::atomic_ref<uint32_t>(rw_control->rw_flags).load(std::memory_order_acquire) &
                         FUJI_DYN_MMIO_RW_FLAG_READ_CLEAR_BIT0_SLOT0) != 0u) {
                        uint32_t old = std::atomic_ref<uint32_t>(*value_ptr).load(std::memory_order_acquire);
                        if ((old & 1u) != 0u) {
                            old = std::atomic_ref<uint32_t>(*value_ptr).fetch_and(~1u, std::memory_order_acq_rel);
                            if ((old & 1u) != 0u) {
                                std::atomic_ref<uint64_t>(rw_control->dirty_mask).fetch_or(1ull, std::memory_order_release);
                            }
                        }
                        out_val = old;
                        return true;
                    }
                }
                out_val = std::atomic_ref<uint32_t>(*value_ptr).load(std::memory_order_acquire);
                return true;
            }
            idx = (idx + 1u) & MMIO_MIRROR_TABLE_MASK;
        }
        return false;
    }

    inline bool try_write_mmio_mirror(uint32_t phys_addr, uint32_t sz, uint32_t val, CoreState* caller = nullptr) {
        if (mmio_mirror_slot_total == 0u ||
            phys_addr < mmio_mirror_min_addr ||
            static_cast<uint64_t>(phys_addr) >= mmio_mirror_max_end) [[likely]] {
            return false;
        }
        uint32_t idx = hash_mmio_mirror_addr(phys_addr) & MMIO_MIRROR_TABLE_MASK;
        for (uint32_t probe = 0u; probe < MMIO_MIRROR_TABLE_SIZE; ++probe) {
            const FlatMmioMirrorEntry& e = mmio_mirror_table[idx];
            if (e.width_bytes == 0u) return false;
            if (e.phys_addr == phys_addr) {
                if (e.width_bytes != sz) return false;
                const MmioMirrorBank& bank = mmio_mirror_banks[e.bank_idx];
                FujiDynMmioRwControl* const rw_control = bank.rw_control;
                if (rw_control == nullptr) return false;
                const uint64_t valid_bit = 1ull << e.slot_idx;
                uint32_t* const value_ptr = &bank.slots[e.slot_idx].value;
                const uint32_t rw_flags = std::atomic_ref<uint32_t>(rw_control->rw_flags).load(std::memory_order_acquire);
                if ((rw_flags & FUJI_DYN_MMIO_RW_FLAG_IDEMPOTENT_DMA_MUX) != 0u && sz == 4u) {
                    if ((val & ~0x01013F3Fu) != 0u) return false;
                    const uint64_t vmask = std::atomic_ref<uint64_t>(bank.header->valid_mask).load(std::memory_order_acquire);
                    if ((vmask & valid_bit) == 0ull) return false;
                    const uint32_t cur = std::atomic_ref<uint32_t>(*value_ptr).load(std::memory_order_acquire);
                    const bool lo_chg = ((val & 0x00010000u) != 0u) && (((cur ^ val) & 0x0000003Fu) != 0u);
                    const bool hi_chg = ((val & 0x01000000u) != 0u) && (((cur ^ val) & 0x00003F00u) != 0u);
                    if (!lo_chg && !hi_chg) return true;
                    const uint64_t wmask_mux = std::atomic_ref<uint64_t>(rw_control->writable_mask).load(std::memory_order_acquire);
                    const uint32_t lane_shift = static_cast<uint32_t>(e.slot_idx) << 1;
                    if (lo_chg && (wmask_mux & (1ull << lane_shift)) == 0ull) return false;
                    if (hi_chg && (wmask_mux & (1ull << (lane_shift + 1u))) == 0ull) return false;
                    uint32_t next = cur;
                    if (lo_chg) next = (next & ~0x0000003Fu) | (val & 0x0000003Fu);
                    if (hi_chg) next = (next & ~0x00003F00u) | (val & 0x00003F00u);
                    std::atomic_ref<uint32_t>(*value_ptr).store(next, std::memory_order_release);
                    std::atomic_ref<uint64_t>(rw_control->dirty_mask).fetch_or(valid_bit, std::memory_order_release);
                    return true;
                }
                const uint64_t wmask = std::atomic_ref<uint64_t>(rw_control->writable_mask).load(std::memory_order_acquire);
                if ((wmask & valid_bit) == 0ull) return false;
                if ((rw_flags & FUJI_DYN_MMIO_RW_FLAG_DMA_IDLE_CHANNEL_FASTPATH) != 0u && sz == 4u) {
                    const uint32_t reg_off = phys_addr & 0xFFFu;
                    if (reg_off == 0x30u) {
                        /* Channel is guaranteed idle with r[12]==0 && !pending whenever Java sets slot 9 writable. */
                        return true;
                    }
                    if (reg_off == 0x28u) {
                        if (val != 0u && val != 1u && val != 0x00201011u && val != 0x00200011u && val != 0x01100001u) {
                            return false;
                        }
                        std::atomic_ref<uint32_t>(*value_ptr).store(val, std::memory_order_release);
                        std::atomic_ref<uint64_t>(rw_control->dirty_mask).fetch_or(valid_bit, std::memory_order_release);
                        return true;
                    }
                }
                if ((rw_flags & FUJI_DYN_MMIO_RW_FLAG_SPI_IDLE_NOOP) != 0u && sz == 4u) {
                    const uint32_t reg_off = phys_addr & 0x3Fu;
                    if (reg_off == 0x04u) {
                        return val == std::atomic_ref<uint32_t>(*value_ptr).load(std::memory_order_acquire);
                    }
                    if (reg_off == 0x14u) {
                        return std::atomic_ref<uint32_t>(*value_ptr).load(std::memory_order_acquire) == 0u;
                    }
                    if (reg_off == 0x20u) {
                        return (val & ~3u) == 0u;
                    }
                    if (reg_off == 0x24u) {
                        return val == 0u && std::atomic_ref<uint32_t>(*value_ptr).load(std::memory_order_acquire) == 0u;
                    }
                }
                if ((rw_flags & FUJI_DYN_MMIO_RW_FLAG_BLOCK_WRITE_WHILE_TIMED_BUSY) != 0u) {
                    const uint64_t tmask = std::atomic_ref<uint64_t>(rw_control->timed_mask).load(std::memory_order_acquire);
                    if (tmask != 0ull) {
                        const uint64_t deadline = std::atomic_ref<uint64_t>(rw_control->timed_until_vtick).load(std::memory_order_acquire);
                        if (live_vtick(caller) < deadline) return false;
                        const uint32_t upcall = std::atomic_ref<uint32_t>(rw_control->timed_upcall_on_expire).load(std::memory_order_acquire);
                        if (upcall != 0u) return false;
                    }
                }
                const uint32_t vmax = std::atomic_ref<uint32_t>(rw_control->write_value_max).load(std::memory_order_relaxed);
                if ((rw_flags & FUJI_DYN_MMIO_RW_FLAG_WRITE_ALLOWED_BITMASK) != 0u) {
                    if ((val & ~vmax) != 0u) return false;
                } else if (vmax != 0u && val > vmax) {
                    return false;
                }
                const uint32_t masked_val = (sz == 4u) ? val : ((sz == 2u) ? (val & 0xFFFFu) : (val & 0xFFu));
                std::atomic_ref<uint32_t>(*value_ptr).store(masked_val, std::memory_order_release);
                std::atomic_ref<uint64_t>(rw_control->dirty_mask).fetch_or(valid_bit, std::memory_order_release);
                return true;
            }
            idx = (idx + 1u) & MMIO_MIRROR_TABLE_MASK;
        }
        return false;
    }

    inline void recompute_ro_range_bounds() {
        uint32_t mn = 0xFFFFFFFFu;
        uint64_t mx = 0u;
        for (uint32_t i = 0; i < ro_range_count; ++i) {
            if (ro_ranges[i].phys_base < mn) mn = ro_ranges[i].phys_base;
            uint64_t e = static_cast<uint64_t>(ro_ranges[i].phys_base) + ro_ranges[i].size;
            if (e > mx) mx = e;
        }
        ro_range_min_addr.store(mn, std::memory_order_release);
        ro_range_max_end.store(mx, std::memory_order_release);
    }

    /* Cumulative MMIO fastpath vs upcall stats */
    MmioFastpathStats mmio_stats;

    bool has_tracepoints = false;
    std::unordered_set<uint32_t> tracepoints;

    // Mixed code/data pages are common in the firmware (e.g. ThreadX globals beside
    // the exception vectors). Keep the page-level write trap, but dirty the JIT only
    // when a store overlaps a word the translator has actually fetched.
    struct FetchedWords {
        using Section = std::array<std::atomic<uint64_t>, 4096>; // 1 MiB, one bit per ARM word
        std::array<std::atomic<Section*>, 4096> sections{};

        ~FetchedWords() {
            for (auto& slot : sections) delete slot.load(std::memory_order_relaxed);
        }

        void clear_all_fast() {
            for (auto& slot : sections) {
                auto* section = slot.load(std::memory_order_relaxed);
                if (section != nullptr) {
                    fuji_avx2_tlb_flush_all_u64(reinterpret_cast<uint64_t*>(section->data()), section->size());
                }
            }
        }

        void record(uint32_t physical) {
            auto& slot = sections[physical >> 20];
            auto* section = slot.load(std::memory_order_acquire);
            if (!section) {
                auto candidate = std::make_unique<Section>();
                if (slot.compare_exchange_strong(section, candidate.get(), std::memory_order_acq_rel)) {
                    section = candidate.release();
                }
            }
            const uint32_t word = (physical & 0xfffffu) >> 2;
            const uint64_t bit = uint64_t{1} << (word & 63u);
            auto& bits = (*section)[word >> 6];
            if (!(bits.load(std::memory_order_relaxed) & bit)) bits.fetch_or(bit, std::memory_order_release);
        }

        bool overlaps(uint32_t physical, uint32_t size) const {
            const uint64_t end = static_cast<uint64_t>(physical) + size;
            for (uint64_t address = physical & ~uint32_t{3}; address < end && address < PHYS_ADDR_32BIT; address += 4) {
                const auto* section = sections[address >> 20].load(std::memory_order_acquire);
                if (!section) continue;
                const uint32_t word = static_cast<uint32_t>((address & 0xfffffu) >> 2);
                if ((*section)[word >> 6].load(std::memory_order_acquire) & (uint64_t{1} << (word & 63u))) return true;
            }
            return false;
        }
    } fetched_words;

    /* 128 KiB 4 KiB-page bitmaps: combined code_pages + separated virt/phys executed instruction pages */
    PageWatchBitmap code_pages_bitmap;
    PageWatchBitmap code_pages_rewatch;
    PageWatchBitmap exec_vpages;
    PageWatchBitmap exec_ppages;
    std::vector<uint32_t> watched_code_pages;
    std::atomic<bool> code_pages_dirty{false};

    struct PhysExecAliasEntry {
        uint32_t vpages[4]{};
        uint8_t count = 0u;
        bool overflow = false;
    };
    std::mutex exec_alias_lock;
    std::unordered_map<uint32_t, PhysExecAliasEntry> phys_exec_aliases;
    std::atomic<uint32_t> phys_exec_epoch{1u};

    std::mutex smc_dirty_lock;
    std::unordered_set<uint32_t> smc_dirty_ppages;
    bool smc_dirty_global = false;

    inline void record_phys_exec_alias(uint32_t ppage, uint32_t vpage) {
        std::lock_guard<std::mutex> lk(exec_alias_lock);
        PhysExecAliasEntry& e = phys_exec_aliases[ppage];
        for (uint8_t i = 0u; i < e.count; ++i) {
            if (e.vpages[i] == vpage) return;
        }
        if (e.count < 4u) {
            e.vpages[e.count++] = vpage;
        } else {
            e.overflow = true;
        }
    }

    inline bool pop_phys_exec_aliases(uint32_t ppage, PhysExecAliasEntry& out) {
        std::lock_guard<std::mutex> lk(exec_alias_lock);
        auto it = phys_exec_aliases.find(ppage);
        if (it == phys_exec_aliases.end()) {
            out = PhysExecAliasEntry{};
            return false;
        }
        out = it->second;
        phys_exec_aliases.erase(it);
        phys_exec_epoch.fetch_add(1u, std::memory_order_release);
        return true;
    }

    inline void mark_smc_dirty_page(uint32_t ppage) {
        std::lock_guard<std::mutex> lk(smc_dirty_lock);
        smc_dirty_ppages.insert(ppage);
        code_pages_dirty.store(true, std::memory_order_release);
    }

    inline void mark_smc_dirty_global() {
        std::lock_guard<std::mutex> lk(smc_dirty_lock);
        smc_dirty_global = true;
        code_pages_dirty.store(true, std::memory_order_release);
    }

    inline void clear_smc_dirty_page(uint32_t ppage) {
        if (!code_pages_dirty.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(smc_dirty_lock);
        if (smc_dirty_ppages.erase(ppage) > 0u && smc_dirty_ppages.empty() && !smc_dirty_global) {
            code_pages_dirty.store(false, std::memory_order_release);
        }
    }

    inline bool mark_code_page(uint32_t addr) {
        const uint32_t page = addr >> 12;
        if (code_pages_bitmap.mark(page)) {
            watched_code_pages.push_back(page);
            return true;
        }
        return false;
    }

    inline bool is_code_page(uint32_t page) const {
        return code_pages_bitmap.contains(page);
    }

    inline bool has_code_pages(uint32_t base, uint32_t size) const {
        return code_pages_bitmap.has_range(base, size);
    }

    bool write_overlaps_code(uint32_t address, uint32_t size) const {
        if (!has_code_pages(address, size)) return false;
        if (!exec_ppages.has_range(address, size)) return false;
        // On a single shared host/guest view, a host write can make the whole page writable.
        if (fastmem.active() && !fastmem.dual_view) return true;
        return fetched_words.overlaps(address, size);
    }

    inline void clear_exec_tracking() {
        exec_vpages.clear_all();
        exec_ppages.clear_all();
        std::lock_guard<std::mutex> lk(exec_alias_lock);
        phys_exec_aliases.clear();
        phys_exec_epoch.fetch_add(1u, std::memory_order_release);
    }

    inline void clear_code_pages() {
        for (uint32_t page : watched_code_pages) {
            std::atomic_ref<uint64_t>(code_pages_bitmap.words[page >> 6])
                .fetch_and(~(1ull << (page & 63u)), std::memory_order_release);
        }
        watched_code_pages.clear();
        code_pages_bitmap.min_page.store(0xFFFFFFFFu, std::memory_order_release);
        code_pages_bitmap.max_page.store(0u, std::memory_order_release);
        code_pages_rewatch.clear_all();
        clear_exec_tracking();
        {
            std::lock_guard<std::mutex> lk(smc_dirty_lock);
            smc_dirty_ppages.clear();
            smc_dirty_global = false;
            code_pages_dirty.store(false, std::memory_order_release);
        }
    }

    inline bool has_and_clear_code_pages(uint32_t base, uint32_t size,
                                         std::vector<uint32_t>* out_alias_vpages = nullptr,
                                         bool* out_alias_overflow = nullptr) {
        const bool any_v = exec_vpages.has_and_clear_range(base, size);
        const bool any_p = exec_ppages.has_and_clear_range(base, size);
        const bool any_c = code_pages_bitmap.has_and_clear_range(base, size);
        code_pages_rewatch.has_and_clear_range(base, size);
        if (any_p && size > 0u) {
            const uint32_t first_p = base >> 12;
            const uint64_t end_addr = static_cast<uint64_t>(base) + size - 1ull;
            const uint32_t last_p = static_cast<uint32_t>(end_addr > 0xFFFFFFFFull ? 0xFFFFFu : (end_addr >> 12));
            std::lock_guard<std::mutex> lk(exec_alias_lock);
            auto record_aliases = [&](const PhysExecAliasEntry& e) {
                if (out_alias_overflow != nullptr && e.overflow) *out_alias_overflow = true;
                if (out_alias_vpages != nullptr) {
                    for (uint8_t k = 0u; k < e.count; ++k) {
                        const uint32_t vp = e.vpages[k];
                        if (std::find(out_alias_vpages->begin(), out_alias_vpages->end(), vp) == out_alias_vpages->end()) {
                            out_alias_vpages->push_back(vp);
                        }
                    }
                }
            };
            if (last_p - first_p <= 32u) {
                for (uint32_t p = first_p; p <= last_p; ++p) {
                    auto it = phys_exec_aliases.find(p);
                    if (it != phys_exec_aliases.end()) {
                        record_aliases(it->second);
                        phys_exec_aliases.erase(it);
                    }
                }
            } else {
                for (auto it = phys_exec_aliases.begin(); it != phys_exec_aliases.end();) {
                    if (it->first >= first_p && it->first <= last_p) {
                        record_aliases(it->second);
                        it = phys_exec_aliases.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            phys_exec_epoch.fetch_add(1u, std::memory_order_release);
        }
        if (any_c && !watched_code_pages.empty()) {
            const uint32_t first_p = base >> 12;
            const uint64_t end_addr = static_cast<uint64_t>(base) + size - 1ull;
            const uint32_t last_p = static_cast<uint32_t>(end_addr > 0xFFFFFFFFull ? 0xFFFFFu : (end_addr >> 12));
            watched_code_pages.erase(
                std::remove_if(watched_code_pages.begin(), watched_code_pages.end(),
                               [&](uint32_t p) { return p >= first_p && p <= last_p; }),
                watched_code_pages.end());
        }
        return any_c || any_v || any_p;
    }

    std::unique_ptr<std::array<std::atomic<uint8_t>, (1u << 20)>> shared_pt_watch_state;
    std::vector<std::unique_ptr<CoreState>> cores;

    inline bool try_read_shared_timer32(uint32_t phys_addr, uint64_t now_tick,
                                        uint32_t& out_val, bool& needs_tick_flush) const {
        const FujiDynTimerShadow* sh = shared_timer_shadow;
        if (!sh || sh->active == 0u) [[unlikely]] return false;
        const uint32_t offset = phys_addr - shared_timer_base;
        if (offset >= 0x50u || (offset & 3u) != 0u) [[unlikely]] return false;
        if (offset == 0u) {
            uint32_t bits = 0u;
            for (uint32_t i = 0; i < FUJI_DYN_TIMER_CHANNELS; ++i) {
                if (sh->channels[i].enabled != 0u) bits |= (1u << i);
            }
            out_val = bits;
            needs_tick_flush = false;
            return true;
        }
        if (offset >= 0x10u) [[likely]] {
            const uint32_t rel = offset - 0x10u;
            const uint32_t ch_idx = rel >> 3;
            const uint32_t reg_off = rel & 7u;
            if (ch_idx < FUJI_DYN_TIMER_CHANNELS) [[likely]] {
                const FujiDynTimerChannel& ch = sh->channels[ch_idx];
                if (reg_off == 0u) [[likely]] {
                    if (ch.has_deadline == 0u) [[unlikely]] {
                        out_val = static_cast<uint32_t>(ch.stored);
                        needs_tick_flush = false;
                    } else if (now_tick < ch.deadline) [[likely]] {
                        out_val = static_cast<uint32_t>(ch.deadline - now_tick - 1ull);
                        needs_tick_flush = true;
                    } else {
                        const uint64_t relv = ch.reload & 0xFFFFFFFFull;
                        const uint64_t period = relv + 1ull;
                        out_val = static_cast<uint32_t>(relv - ((now_tick - ch.deadline) % period));
                        needs_tick_flush = true;
                    }
                    return true;
                } else if (reg_off == 4u) {
                    out_val = static_cast<uint32_t>(ch.reload);
                    needs_tick_flush = false;
                    return true;
                }
            }
        }
        return false;
    }

    static inline uint64_t timer_channel_value_u64(const FujiDynTimerChannel& ch, uint64_t now_tick) {
        if (ch.has_deadline == 0u) [[unlikely]] {
            return ch.stored;
        }
        if (now_tick < ch.deadline) [[likely]] {
            return ch.deadline - now_tick - 1ull;
        }
        const uint64_t relv = ch.reload & 0xFFFFFFFFull;
        const uint64_t period = relv + 1ull;
        return relv - ((now_tick - ch.deadline) % period);
    }

    /* Native C++ soc-timer aligned u32 write fastpath (mirrors TimerFactory.Timer.access bit-exactly).
     * Requires inline_timer_irq_active() so rw_timer_shadow (shared with Java) owns live deadlines.
     * Falls back to Java (return false) for ch6 disable events, blind multi-channel disables with ch7,
     * repeated non-ch6 disables before Java pull, overflow edges, or unmodeled/misaligned offsets. */
    inline bool try_write_shared_timer32(uint32_t phys_addr, uint64_t now_tick, uint32_t val,
                                         bool& need_resched, uint64_t& out_new_deadline) {
        need_resched = false;
        out_new_deadline = std::numeric_limits<uint64_t>::max();
        if (!inline_timer_irq_active()) [[unlikely]] return false;
        FujiDynTimerShadow* ts = rw_timer_shadow;
        FujiDynTimerIrqShadow* is = timer_irq_shadow;
        if (ts != shared_timer_shadow) [[unlikely]] return false;
        const uint32_t offset = phys_addr - shared_timer_base;
        if (offset >= 0x50u || (offset & 3u) != 0u) [[unlikely]] return false;
        constexpr uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());

        if (offset == 0u) {
            if ((val & ~0x00FF00FFu) != 0u) return false;
            const uint32_t write_mask = (val >> 16) & 0xFFu;
            const uint32_t enable_bits = val & 0xFFu;
            uint32_t disabled_mask = 0u;
            uint64_t p_stored[FUJI_DYN_TIMER_CHANNELS]{};
            uint64_t p_deadline[FUJI_DYN_TIMER_CHANNELS]{};
            uint32_t p_enabled[FUJI_DYN_TIMER_CHANNELS]{};
            uint32_t p_has_deadline[FUJI_DYN_TIMER_CHANNELS]{};
            uint64_t min_armed = std::numeric_limits<uint64_t>::max();
            bool any_armed = false;
            for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) {
                if ((write_mask & (1u << i)) == 0u) continue;
                const bool next_en = (enable_bits & (1u << i)) != 0u;
                const FujiDynTimerChannel& ch = ts->channels[i];
                const uint64_t v = timer_channel_value_u64(ch, now_tick);
                p_stored[i] = v;
                if (next_en) {
                    if (v >= kMaxI64 || now_tick > kMaxI64 - (v + 1ull)) return false;
                    const uint64_t dl = now_tick + v + 1ull;
                    p_enabled[i] = 1u;
                    p_has_deadline[i] = 1u;
                    p_deadline[i] = dl;
                    if (dl < min_armed) min_armed = dl;
                    any_armed = true;
                } else {
                    p_enabled[i] = 0u;
                    p_has_deadline[i] = 0u;
                    p_deadline[i] = 0ull;
                    if (ch.enabled != 0u) disabled_mask |= (1u << i);
                }
            }
            if ((disabled_mask & (1u << 6)) != 0u) return false;
            if ((disabled_mask & 0x80u) != 0u && (disabled_mask & 0x7Fu) != 0u) return false;
            uint32_t res = ts->reserved;
            const uint32_t prev_dis = (res >> 24) & 0xFFu;
            if ((prev_dis & disabled_mask) != 0u) return false;
            for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) {
                if ((write_mask & (1u << i)) == 0u) continue;
                ts->channels[i].stored = p_stored[i];
                ts->channels[i].enabled = p_enabled[i];
                ts->channels[i].has_deadline = p_has_deadline[i];
                ts->channels[i].deadline = p_deadline[i];
            }
            ts->reserved = (res & 0xFF0000FFu) | 3u | (write_mask << 8) | (enable_bits << 16) | ((prev_dis | disabled_mask) << 24);
            is->dirty = 1u;
            if (any_armed) {
                need_resched = true;
                out_new_deadline = min_armed;
            }
            return true;
        }
        if (offset >= 0x10u) [[likely]] {
            const uint32_t rel = offset - 0x10u;
            const uint32_t ch_idx = rel >> 3;
            const uint32_t reg_off = rel & 7u;
            if (ch_idx < FUJI_DYN_TIMER_CHANNELS) [[likely]] {
                FujiDynTimerChannel& ch = ts->channels[ch_idx];
                if (reg_off == 0u) [[likely]] {
                    const uint64_t word = static_cast<uint64_t>(val);
                    if (ch.enabled != 0u) {
                        if (now_tick > kMaxI64 - (word + 1ull)) return false;
                        const uint64_t dl = now_tick + word + 1ull;
                        ch.deadline = dl;
                        ch.has_deadline = 1u;
                        need_resched = true;
                        out_new_deadline = dl;
                    } else {
                        ch.has_deadline = 0u;
                        ch.deadline = 0ull;
                    }
                    ch.stored = word;
                    ts->reserved |= 1u;
                    is->dirty = 1u;
                    return true;
                } else if (reg_off == 4u) {
                    ch.reload = static_cast<uint64_t>(val);
                    ts->reserved |= 1u;
                    is->dirty = 1u;
                    return true;
                }
            }
        }
        return false;
    }

    template <typename T>
    inline bool try_read_ro_range(uint32_t phys_addr, T& out_val) const {
        if (!may_hit_ro_range(phys_addr, sizeof(T))) [[likely]] return false;
        const uint32_t cnt = ro_range_count;
        constexpr uint32_t sz = sizeof(T);
        for (uint32_t i = 0; i < cnt; ++i) {
            const RoMmioRange& r = ro_ranges[i];
            const uint32_t off = phys_addr - r.phys_base;
            if (phys_addr >= r.phys_base && off < r.size && sz <= (r.size - off)) {
                if (r.host_ptr == nullptr) {
                    out_val = 0;
                } else {
                    std::memcpy(&out_val, r.host_ptr + off, sz);
                }
                return true;
            }
        }
        return false;
    }

    inline void invalidate_ro_ranges_covering(uint32_t phys_addr, uint32_t sz) {
        if (!may_hit_ro_range(phys_addr, sz)) [[likely]] return;
        const uint64_t w_end = static_cast<uint64_t>(phys_addr) + sz;
        bool changed = false;
        for (uint32_t i = 0; i < ro_range_count; ) {
            const RoMmioRange& r = ro_ranges[i];
            const uint64_t r_end = static_cast<uint64_t>(r.phys_base) + r.size;
            if (phys_addr < r_end && w_end > r.phys_base) {
                ro_ranges[i] = ro_ranges[--ro_range_count];
                changed = true;
            } else {
                ++i;
            }
        }
        if (changed) recompute_ro_range_bounds();
    }
};

struct CoreState final : public Dynarmic::A32::UserCallbacks {
    FujiDynEngine* engine = nullptr;
    uint32_t core_id = 0;

    FujiCp15State cp15;
    BankedRegs banked;
    ArmMmuTlb mmu;

    struct FujiCp15Coprocessor final : public Dynarmic::A32::Coprocessor {
        ArmCp15Coprocessor inner;
        CoreState* owner = nullptr;
        uint32_t nop_sink = 0u;
        uint32_t mpidr_val = 0u;
        struct AtsNode {
            CoreState* owner = nullptr;
            uint8_t opc2 = 0u;
        };
        std::array<AtsNode, 4> ats_nodes{};

        FujiCp15Coprocessor(CoreState* core, FujiCp15State& st, Cp15HostHooks hooks)
            : inner(st, std::move(hooks)), owner(core), mpidr_val(st.mpidr()) {
            for (uint32_t i = 0u; i < 4u; ++i) {
                ats_nodes[i] = AtsNode{core, static_cast<uint8_t>(i)};
            }
        }

        static std::uint64_t tlb_va_local_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            const uint32_t va = val & ~0xFFFu;
            c->mmu.flush_va(va);
            if (c->engine->fastmem.is_pt_dirty(c->core_id)) {
                c->invalidate_fastmem_local();
            }
            if (c->engine->exec_vpages.has_and_clear_range(va, 4096u)) {
                c->remove_ng_code_vpage(va >> 12);
                c->request_jit_inval(va, 4096u);
            }
            return 0;
        }
        static std::uint64_t tlb_va_all_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            const uint32_t va = val & ~0xFFFu;
            const bool code_affected = c->engine->exec_vpages.has_and_clear_range(va, 4096u);
            if (c->engine->mt_epoch_active.load(std::memory_order_acquire)) {
                c->mmu.flush_va(va);
                bool pt_was_dirty = false;
                std::vector<uint32_t> unsynced_pt_pages;
                {
                    std::lock_guard<std::mutex> lk(c->engine->meta_lock);
                    pt_was_dirty = c->engine->fastmem.any_pt_dirty();
                    if (pt_was_dirty) {
                        c->engine->fastmem.invalidate_all();
                        c->engine->fastmem.sync_for_core(
                            c->core_id, c->engine->bus, c->cp15, c->is_user_mode(),
                            c->engine->watched_code_pages, true, &c->mmu, &unsynced_pt_pages);
                    }
                }
                for (auto& cc : c->engine->cores) {
                    if (cc && cc.get() != c) {
                        cc->enqueue_tlb_va(va);
                        for (uint32_t p32 : unsynced_pt_pages) {
                            cc->enqueue_pt_unpublish(p32);
                        }
                    }
                }
                const uint32_t ops = XCORE_TLB_FLUSH_VA |
                    (pt_was_dirty ? XCORE_FASTMEM_RESYNC : 0u) |
                    (!unsynced_pt_pages.empty() ? XCORE_PT_WATCH_SYNC : 0u);
                bool synced = true;
                if (code_affected) {
                    c->remove_ng_code_vpage(va >> 12);
                    c->request_jit_inval(va, 4096u);
                    synced = c->engine->broadcast_xcore_range_inval_mt(c->core_id, va, 4096u, ops);
                } else {
                    synced = c->engine->broadcast_xcore_op_mt(c->core_id, ops);
                }
                if (!unsynced_pt_pages.empty()) {
                    if (synced) {
                        for (uint32_t p32 : unsynced_pt_pages) c->mmu.mark_pt_watch_synced_64(p32);
                    } else {
                        for (uint32_t p32 : unsynced_pt_pages) c->deferred_pt_watch_sync_pages.push_back(p32);
                    }
                }
                return 0;
            }
            const bool pt_was_dirty = c->engine->fastmem.any_pt_dirty();
            for (auto& cc : c->engine->cores) {
                if (cc) {
                    cc->mmu.flush_va(va);
                    if (pt_was_dirty) cc->invalidate_fastmem_local();
                    if (code_affected) {
                        cc->remove_ng_code_vpage(va >> 12);
                        cc->request_jit_inval(va, 4096u);
                    }
                }
            }
            if (pt_was_dirty) {
                c->sync_fastmem_safe(true);
            }
            return 0;
        }
        static std::uint64_t tlb_asid_local_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            const uint8_t asid = static_cast<uint8_t>(val & 0xFFu);
            c->mmu.flush_asid(asid);
            if ((c->has_non_global_pages && c->engine->fastmem.is_core_synced_fast(c->core_id, c->cp15, c->is_user_mode()) == false) ||
                c->engine->fastmem.is_pt_dirty(c->core_id)) {
                c->invalidate_fastmem_local();
            }
            c->invalidate_ng_code_for_asid(asid);
            return 0;
        }
        static std::uint64_t tlb_asid_all_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            const uint8_t asid = static_cast<uint8_t>(val & 0xFFu);
            if (c->engine->mt_epoch_active.load(std::memory_order_acquire)) {
                c->mmu.flush_asid(asid);
                bool pt_was_dirty = false;
                std::vector<uint32_t> unsynced_pt_pages;
                {
                    std::lock_guard<std::mutex> lk(c->engine->meta_lock);
                    pt_was_dirty = c->engine->fastmem.any_pt_dirty();
                    if (pt_was_dirty) {
                        c->engine->fastmem.invalidate_all();
                        c->engine->fastmem.sync_for_core(
                            c->core_id, c->engine->bus, c->cp15, c->is_user_mode(),
                            c->engine->watched_code_pages, true, &c->mmu, &unsynced_pt_pages);
                    }
                }
                c->invalidate_ng_code_for_asid(asid);
                for (auto& cc : c->engine->cores) {
                    if (cc && cc.get() != c) {
                        cc->enqueue_tlb_asid(asid);
                        for (uint32_t p32 : unsynced_pt_pages) {
                            cc->enqueue_pt_unpublish(p32);
                        }
                    }
                }
                const uint32_t ops = XCORE_TLB_FLUSH_ASID |
                    (pt_was_dirty ? XCORE_FASTMEM_RESYNC : 0u) |
                    (!unsynced_pt_pages.empty() ? XCORE_PT_WATCH_SYNC : 0u);
                const bool synced = c->engine->broadcast_xcore_op_mt(c->core_id, ops);
                if (!unsynced_pt_pages.empty()) {
                    if (synced) {
                        for (uint32_t p32 : unsynced_pt_pages) c->mmu.mark_pt_watch_synced_64(p32);
                    } else {
                        for (uint32_t p32 : unsynced_pt_pages) c->deferred_pt_watch_sync_pages.push_back(p32);
                    }
                }
                return 0;
            }
            const bool pt_was_dirty = c->engine->fastmem.any_pt_dirty();
            for (auto& cc : c->engine->cores) {
                if (cc) {
                    cc->mmu.flush_asid(asid);
                    if (pt_was_dirty) cc->invalidate_fastmem_local();
                    cc->invalidate_ng_code_for_asid(asid);
                }
            }
            if (pt_was_dirty) {
                c->sync_fastmem_safe(true);
            }
            return 0;
        }
        static std::uint64_t ttbr0_write_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            const uint64_t val64 = static_cast<uint64_t>(val);
            if (c->cp15.ttbr0_64 == val64 && c->cp15.ttbr0 == val) return 0;
            const uint8_t old_asid = c->cp15.current_asid();
            c->cp15.ttbr0_64 = val64;
            c->cp15.ttbr0 = val;
            const uint8_t new_asid = c->cp15.current_asid();
            if (old_asid != new_asid) {
                c->mmu.on_asid_switch(new_asid);
            } else {
                c->mmu.flush();
            }
            c->sync_fastmem_safe(false);
            c->invalidate_ng_code_on_asid_or_ttbr_change();
            return 0;
        }
        static std::uint64_t ttbr1_write_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            const uint64_t val64 = static_cast<uint64_t>(val);
            if (c->cp15.ttbr1_64 == val64 && c->cp15.ttbr1 == val) return 0;
            c->cp15.ttbr1_64 = val64;
            c->cp15.ttbr1 = val;
            c->mmu.flush();
            c->sync_fastmem_safe(false);
            if ((c->cp15.sctlr & 1u) != 0u) {
                c->request_jit_clear();
            }
            return 0;
        }
        static std::uint64_t ttbcr_write_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            const uint32_t prev = c->cp15.ttbcr;
            c->cp15.ttbcr = val;
            if (prev == val) return 0;
            c->mmu.flush();
            c->invalidate_fastmem_local();
            c->sync_fastmem_safe(true);
            if ((c->cp15.sctlr & 1u) != 0u) {
                c->request_jit_clear();
            }
            return 0;
        }
        static std::uint64_t par32_write_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            c->cp15.par_64 = static_cast<uint64_t>(val);
            c->cp15.par = val;
            return 0;
        }
        static std::uint64_t ats1c_cb(void* arg, std::uint32_t va, std::uint32_t) {
            const auto* node = static_cast<const AtsNode*>(arg);
            CoreState* c = node->owner;
            const uint32_t access = (node->opc2 & 1u) ? PERM_WRITE : PERM_READ;
            const bool usr = (node->opc2 >= 2u);
            const uint64_t p64 = c->mmu.translate_for_ats_64(c->engine->bus, c->cp15, va, access, usr);
            c->cp15.par_64 = p64;
            c->cp15.par = static_cast<uint32_t>(p64);
            return 0;
        }
        static std::uint64_t ttbr0_64_write_cb(void* arg, std::uint32_t lo, std::uint32_t hi) {
            auto* c = static_cast<CoreState*>(arg);
            const uint64_t val = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
            if (c->cp15.ttbr0_64 == val && c->cp15.ttbr0 == lo) return 0;
            const uint8_t old_asid = c->cp15.current_asid();
            c->cp15.ttbr0_64 = val;
            c->cp15.ttbr0 = lo;
            const uint8_t new_asid = c->cp15.current_asid();
            if (old_asid != new_asid) {
                c->mmu.on_asid_switch(new_asid);
            } else {
                c->mmu.flush();
            }
            c->sync_fastmem_safe(false);
            c->invalidate_ng_code_on_asid_or_ttbr_change();
            return 0;
        }
        static std::uint64_t ttbr1_64_write_cb(void* arg, std::uint32_t lo, std::uint32_t hi) {
            auto* c = static_cast<CoreState*>(arg);
            const uint64_t val = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
            if (c->cp15.ttbr1_64 == val && c->cp15.ttbr1 == lo) return 0;
            c->cp15.ttbr1_64 = val;
            c->cp15.ttbr1 = lo;
            c->mmu.flush();
            c->sync_fastmem_safe(false);
            if ((c->cp15.sctlr & 1u) != 0u) {
                c->request_jit_clear();
            }
            return 0;
        }
        static std::uint64_t par_64_write_cb(void* arg, std::uint32_t lo, std::uint32_t hi) {
            auto* c = static_cast<CoreState*>(arg);
            const uint64_t val = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
            c->cp15.par_64 = val;
            c->cp15.par = lo;
            return 0;
        }
        static std::uint64_t ttbr0_64_read_cb(void* arg, std::uint32_t, std::uint32_t) {
            return static_cast<const CoreState*>(arg)->cp15.ttbr0_64;
        }
        static std::uint64_t ttbr1_64_read_cb(void* arg, std::uint32_t, std::uint32_t) {
            return static_cast<const CoreState*>(arg)->cp15.ttbr1_64;
        }
        static std::uint64_t par_64_read_cb(void* arg, std::uint32_t, std::uint32_t) {
            return static_cast<const CoreState*>(arg)->cp15.par_64;
        }
        static std::uint64_t contextidr_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            const uint8_t old_asid = c->cp15.current_asid();
            c->cp15.contextidr = val;
            const uint8_t new_asid = c->cp15.current_asid();
            if (old_asid != new_asid) {
                c->mmu.on_asid_switch(new_asid);
                if (c->has_non_global_pages && !c->cp15.is_lpae()) {
                    c->sync_fastmem_safe(false);
                }
                c->invalidate_ng_code_on_asid_or_ttbr_change();
            }
            return 0;
        }
        static std::uint64_t sctlr_write_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            const uint32_t prev = c->cp15.sctlr;
            c->cp15.sctlr = val;
            if (prev == val) return 0;
            constexpr uint32_t MMU_BITS = (1u << 29) | (1u << 28) | 3u; /* AFE, TRE, A, M */
            if (((prev ^ val) & MMU_BITS) != 0u) {
                c->mmu.flush();
                c->has_non_global_pages = false;
                c->mmu_ctrl_changed = true;
                if (((prev ^ val) & 1u) != 0u && c->jit) {
                    c->clear_jit_cache(c->engine->fastmem.jit_stats.clear_sctlr_tlb);
                    if (c->engine->num_cores == 1u) {
                        c->engine->clear_code_pages();
                        c->engine->fastmem.invalidate_all(true);
                    }
                }
                c->sync_fastmem_safe(false);
            }
            return 0;
        }
        static std::uint64_t cpacr_write_cb(void* arg, std::uint32_t val, std::uint32_t) {
            auto* c = static_cast<CoreState*>(arg);
            if (c->is_user_mode()) {
                c->raise_sync_undef_from_callback(c->jit->Regs()[15] - 4u);
                return 0;
            }
            if (c->engine->cpu_profile == FUJI_CPU_PROFILE_SPX4_STRICT) {
                /* Cortex-A7 VFPv4-D16 (no NEON, no D16-D31): ASEDIS (bit31) & D32DIS (bit30) RAO/WI */
                val |= (1u << 31) | (1u << 30);
            }
            c->cp15.cpacr = val;
            c->sync_vfp_enable_state();
            return 0;
        }

        std::optional<Callback> CompileInternalOperation(
            bool two, unsigned opc1, Dynarmic::A32::CoprocReg crd, Dynarmic::A32::CoprocReg crn,
            Dynarmic::A32::CoprocReg crm, unsigned opc2) override {
            return inner.CompileInternalOperation(two, opc1, crd, crn, crm, opc2);
        }

        CallbackOrAccessOneWord CompileSendOneWord(
            bool two, unsigned opc1, Dynarmic::A32::CoprocReg crn,
            Dynarmic::A32::CoprocReg crm, unsigned opc2) override {
            const uint32_t n = static_cast<uint32_t>(crn);
            const uint32_t m = static_cast<uint32_t>(crm);
            if (!two && opc1 == 0u && n == 1u && m == 0u && opc2 == 0u) {
                /* SCTLR: only flush TLB/Fastmem when MMU-affecting bits (M/A/TRE/AFE) actually change */
                return Callback{&sctlr_write_cb, owner};
            }
            if (!two && opc1 == 0u && n == 1u && m == 0u && opc2 == 2u) {
                /* CPACR: sync CP10/CP11 VFP/ASIMD access permissions into JIT LocationDescriptor */
                return Callback{&cpacr_write_cb, owner};
            }
            if (opc1 == 0u && n == 2u && m == 0u) {
                if (opc2 == 0u) return Callback{&ttbr0_write_cb, owner};
                if (opc2 == 1u) return Callback{&ttbr1_write_cb, owner};
                if (opc2 == 2u) return Callback{&ttbcr_write_cb, owner};
            }
            /* Direct inline pointer fastpaths for side-effect-free CP15 registers (CGO 2024
             * Coordination Elimination: Jinhu Jiang et al., "A System-Level Dynamic Binary
             * Translator using Automatically-Learned Translation Rules", IEEE/ACM CGO 2024).
             * Compiles MCR directly to a single x86-64 `mov [addr], reg` without C++ callback
             * spills on every RTOS context switch (TPIDRPRW/TPIDRURW) or fault/timer setup. */
            if (!two && opc1 == 0u) {
                if (n == 1u && m == 0u && opc2 == 1u) return &owner->cp15.actlr;
                if (n == 1u && m == 1u) {
                    if (opc2 == 0u) return &owner->cp15.scr;
                    if (opc2 == 1u) return &owner->cp15.sder;
                    if (opc2 == 2u) return &owner->cp15.nsacr;
                }
                if (n == 5u) {
                    if (m == 0u && opc2 == 0u) return &owner->cp15.dfsr;
                    if (m == 0u && opc2 == 1u) return &owner->cp15.ifsr;
                    if (m == 1u && opc2 == 0u) return &owner->cp15.adfsr;
                    if (m == 1u && opc2 == 1u) return &owner->cp15.aifsr;
                }
                if (n == 6u && m == 0u) {
                    if (opc2 == 0u) return &owner->cp15.dfar;
                    if (opc2 == 2u) return &owner->cp15.ifar;
                }
                if (n == 7u && m == 4u && opc2 == 0u) return Callback{&par32_write_cb, owner};
                if (n == 7u && m == 8u && opc2 <= 3u) return Callback{&ats1c_cb, &ats_nodes[opc2]};
                if (n == 10u && m == 3u) {
                    if (opc2 == 0u) return &owner->cp15.amair0;
                    if (opc2 == 1u) return &owner->cp15.amair1;
                }
                if (n == 13u && m == 0u) {
                    if (opc2 == 0u) return &owner->cp15.fcseidr;
                    if (opc2 == 2u) return &owner->cp15.tpidrurw;
                    if (opc2 == 3u) return &owner->cp15.tpidruro;
                    if (opc2 == 4u) return &owner->cp15.tpidrprw;
                }
                if (n == 14u) {
                    if (m == 0u && opc2 == 0u) return &owner->cp15.cntfrq;
                    if (m == 1u && opc2 == 0u) return &owner->cp15.cntkctl;
                }
            }
            if (opc1 == 0u && n == 7u) {
                /* Coherent-JIT architectural NOPs: D-cache maintenance (c6/c10/c14), CP15 ISB/BPIALL* */
                if (m == 6u || m == 10u || m == 14u ||
                    (m == 5u && (opc2 == 4u || opc2 == 6u || opc2 == 7u)) ||
                    (m == 1u && opc2 == 6u)) {
                    return &nop_sink;
                }
            } else if (opc1 == 0u && n == 8u) {
                const bool all_cores = (m == 3u);
                if (opc2 == 1u || opc2 == 3u || opc2 == 5u || opc2 == 7u) {
                    return Callback{all_cores ? &tlb_va_all_cb : &tlb_va_local_cb, owner};
                }
                if (opc2 == 2u) {
                    return Callback{all_cores ? &tlb_asid_all_cb : &tlb_asid_local_cb, owner};
                }
            } else if (opc1 == 0u && n == 13u && m == 0u && opc2 == 1u) {
                /* CONTEXTIDR: ARMv7-A ASID switch does NOT flush global TLB entries */
                return Callback{&contextidr_cb, owner};
            }
            return inner.CompileSendOneWord(two, opc1, crn, crm, opc2);
        }

        CallbackOrAccessTwoWords CompileSendTwoWords(
            bool two, unsigned opc, Dynarmic::A32::CoprocReg crm) override {
            const uint32_t m = static_cast<uint32_t>(crm);
            if (!two) {
                if (m == 2u && opc == 0u) return Callback{&ttbr0_64_write_cb, owner};
                if (m == 2u && opc == 1u) return Callback{&ttbr1_64_write_cb, owner};
                if (m == 7u && opc == 0u) return Callback{&par_64_write_cb, owner};
            }
            return inner.CompileSendTwoWords(two, opc, crm);
        }

        CallbackOrAccessOneWord CompileGetOneWord(
            bool two, unsigned opc1, Dynarmic::A32::CoprocReg crn,
            Dynarmic::A32::CoprocReg crm, unsigned opc2) override {
            const uint32_t n = static_cast<uint32_t>(crn);
            const uint32_t m = static_cast<uint32_t>(crm);
            if (opc1 == 0u) {
                if (n == 0u && m == 0u) {
                    if (opc2 == 0u) return &owner->cp15.midr;
                    if (opc2 == 5u) return &mpidr_val;
                } else if (n == 1u && m == 0u) {
                    if (opc2 == 0u) return &owner->cp15.sctlr;
                    if (opc2 == 1u) return &owner->cp15.actlr;
                    if (opc2 == 2u) return &owner->cp15.cpacr;
                } else if (n == 2u && m == 0u) {
                    if (opc2 == 0u) return &owner->cp15.ttbr0;
                    if (opc2 == 1u) return &owner->cp15.ttbr1;
                    if (opc2 == 2u) return &owner->cp15.ttbcr;
                } else if (n == 3u && m == 0u && opc2 == 0u) {
                    return &owner->cp15.dacr;
                } else if (n == 5u) {
                    if (m == 0u && opc2 == 0u) return &owner->cp15.dfsr;
                    if (m == 0u && opc2 == 1u) return &owner->cp15.ifsr;
                    if (m == 1u && opc2 == 0u) return &owner->cp15.adfsr;
                    if (m == 1u && opc2 == 1u) return &owner->cp15.aifsr;
                } else if (n == 6u && m == 0u) {
                    if (opc2 == 0u) return &owner->cp15.dfar;
                    if (opc2 == 2u) return &owner->cp15.ifar;
                } else if (n == 7u && m == 4u && opc2 == 0u) {
                    return &owner->cp15.par;
                } else if (n == 10u && m == 2u) {
                    if (opc2 == 0u) return &owner->cp15.prrr;
                    if (opc2 == 1u) return &owner->cp15.nmrr;
                } else if (n == 10u && m == 3u) {
                    if (opc2 == 0u) return &owner->cp15.amair0;
                    if (opc2 == 1u) return &owner->cp15.amair1;
                } else if (n == 12u && m == 0u && opc2 == 0u) {
                    return &owner->cp15.vbar;
                } else if (n == 13u && m == 0u) {
                    if (opc2 == 0u) return &owner->cp15.fcseidr;
                    if (opc2 == 1u) return &owner->cp15.contextidr;
                } else if (n == 14u) {
                    if (m == 0u && opc2 == 0u) return &owner->cp15.cntfrq;
                    if (m == 1u && opc2 == 0u) return &owner->cp15.cntkctl;
                }
            }
            return inner.CompileGetOneWord(two, opc1, crn, crm, opc2);
        }

        CallbackOrAccessTwoWords CompileGetTwoWords(
            bool two, unsigned opc, Dynarmic::A32::CoprocReg crm) override {
            const uint32_t m = static_cast<uint32_t>(crm);
            if (!two) {
                if (m == 2u && opc == 0u) return Callback{&ttbr0_64_read_cb, owner};
                if (m == 2u && opc == 1u) return Callback{&ttbr1_64_read_cb, owner};
                if (m == 7u && opc == 0u) return Callback{&par_64_read_cb, owner};
            }
            return inner.CompileGetTwoWords(two, opc, crm);
        }

        std::optional<Callback> CompileLoadWords(
            bool two, bool long_transfer, Dynarmic::A32::CoprocReg crd, std::optional<std::uint8_t> option) override {
            return inner.CompileLoadWords(two, long_transfer, crd, option);
        }

        std::optional<Callback> CompileStoreWords(
            bool two, bool long_transfer, Dynarmic::A32::CoprocReg crd, std::optional<std::uint8_t> option) override {
            return inner.CompileStoreWords(two, long_transfer, crd, option);
        }

        std::uint64_t read_64(std::uint32_t opc1, std::uint32_t crm) const {
            if (crm == 2u && opc1 == 0u) return owner->cp15.ttbr0_64;
            if (crm == 2u && opc1 == 1u) return owner->cp15.ttbr1_64;
            if (crm == 7u && opc1 == 0u) return owner->cp15.par_64;
            return inner.read_64(opc1, crm);
        }
        void write_64(std::uint32_t opc1, std::uint32_t crm, std::uint64_t val) {
            if (crm == 2u && opc1 == 0u) {
                ttbr0_64_write_cb(owner, static_cast<uint32_t>(val), static_cast<uint32_t>(val >> 32));
                return;
            }
            if (crm == 2u && opc1 == 1u) {
                ttbr1_64_write_cb(owner, static_cast<uint32_t>(val), static_cast<uint32_t>(val >> 32));
                return;
            }
            if (crm == 7u && opc1 == 0u) {
                par_64_write_cb(owner, static_cast<uint32_t>(val), static_cast<uint32_t>(val >> 32));
                return;
            }
            inner.write_64(opc1, crm, val);
        }
    };

    /* CP14 (ThumbEE TEECR/TEEHBR + Debug RAZ/WI): Cortex-A7 ID_PFR0 advertises State3=1 (ThumbEE),
     * so standard ARMv7 Linux kernels execute mcr/mrc p14, 6, ... in __errata_finish (proc-v7.S). */
    class FujiCp14Coprocessor final : public Dynarmic::A32::Coprocessor {
    public:
        uint32_t teecr = 0u;
        uint32_t teehbr = 0u;

        std::optional<Callback> CompileInternalOperation(
            bool, unsigned, Dynarmic::A32::CoprocReg, Dynarmic::A32::CoprocReg,
            Dynarmic::A32::CoprocReg, unsigned) override {
            return Callback{&nop_cb, nullptr};
        }

        CallbackOrAccessOneWord CompileSendOneWord(
            bool two, unsigned opc1, Dynarmic::A32::CoprocReg crn,
            Dynarmic::A32::CoprocReg crm, unsigned opc2) override {
            if (!two && opc1 == 6u && static_cast<uint32_t>(crm) == 0u && opc2 == 0u) {
                if (static_cast<uint32_t>(crn) == 0u) return &teecr;
                if (static_cast<uint32_t>(crn) == 1u) return &teehbr;
            }
            return Callback{&nop_cb, nullptr};
        }

        CallbackOrAccessTwoWords CompileSendTwoWords(bool, unsigned, Dynarmic::A32::CoprocReg) override {
            return Callback{&nop_cb, nullptr};
        }

        CallbackOrAccessOneWord CompileGetOneWord(
            bool two, unsigned opc1, Dynarmic::A32::CoprocReg crn,
            Dynarmic::A32::CoprocReg crm, unsigned opc2) override {
            if (!two && opc1 == 6u && static_cast<uint32_t>(crm) == 0u && opc2 == 0u) {
                if (static_cast<uint32_t>(crn) == 0u) return &teecr;
                if (static_cast<uint32_t>(crn) == 1u) return &teehbr;
            }
            return Callback{&zero_cb, nullptr};
        }

        CallbackOrAccessTwoWords CompileGetTwoWords(bool, unsigned, Dynarmic::A32::CoprocReg) override {
            return Callback{&zero_cb, nullptr};
        }

        std::optional<Callback> CompileLoadWords(
            bool, bool, Dynarmic::A32::CoprocReg, std::optional<std::uint8_t>) override {
            return std::nullopt;
        }

        std::optional<Callback> CompileStoreWords(
            bool, bool, Dynarmic::A32::CoprocReg, std::optional<std::uint8_t>) override {
            return std::nullopt;
        }

    private:
        static std::uint64_t zero_cb(void*, std::uint32_t, std::uint32_t) { return 0; }
        static std::uint64_t nop_cb(void*, std::uint32_t, std::uint32_t) { return 0; }
    };

    /* CP10 VFP system registers (FPEXC, FPSID, MVFR0, MVFR1) with ARMv7-A PL1 & CPACR checks
     * and live JIT LocationDescriptor FPEXC.EN synchronization for RTOS lazy VFP context switching. */
    class FujiVfpSystemCoprocessor final : public Dynarmic::A32::Coprocessor {
    public:
        struct Node {
            CoreState* owner = nullptr;
            uint8_t rt = 0;
            uint8_t crn = 0;
        };

        explicit FujiVfpSystemCoprocessor(CoreState* c) : owner(c) {
            for (uint32_t crn = 0; crn < 16u; ++crn) {
                write_nodes[crn] = Node{c, 0u, static_cast<uint8_t>(crn)};
                for (uint32_t rt = 0; rt < 16u; ++rt) {
                    read_nodes[crn][rt] = Node{c, static_cast<uint8_t>(rt), static_cast<uint8_t>(crn)};
                }
            }
        }

        std::optional<Callback> CompileInternalOperation(
            bool two, unsigned opc1, Dynarmic::A32::CoprocReg crd, Dynarmic::A32::CoprocReg crn,
            Dynarmic::A32::CoprocReg crm, unsigned opc2) override {
            if (!two && opc1 == 7u && static_cast<uint32_t>(crm) == 0u && opc2 == 0u) {
                const uint32_t rt = static_cast<uint32_t>(crd) & 0xFu;
                const uint32_t reg = static_cast<uint32_t>(crn) & 0xFu;
                return Callback{&vmrs_cb, &read_nodes[reg][rt]};
            }
            return std::nullopt;
        }

        CallbackOrAccessOneWord CompileSendOneWord(
            bool two, unsigned opc1, Dynarmic::A32::CoprocReg crn,
            Dynarmic::A32::CoprocReg crm, unsigned opc2) override {
            if (!two && opc1 == 7u && static_cast<uint32_t>(crm) == 0u && opc2 == 0u) {
                const uint32_t reg = static_cast<uint32_t>(crn) & 0xFu;
                return Callback{&vmsr_cb, &write_nodes[reg]};
            }
            return std::monostate{};
        }

        CallbackOrAccessTwoWords CompileSendTwoWords(bool, unsigned, Dynarmic::A32::CoprocReg) override {
            return std::monostate{};
        }

        CallbackOrAccessOneWord CompileGetOneWord(
            bool two, unsigned opc1, Dynarmic::A32::CoprocReg crn,
            Dynarmic::A32::CoprocReg crm, unsigned opc2) override {
            if (!two && opc1 == 7u && static_cast<uint32_t>(crm) == 0u && opc2 == 0u) {
                switch (static_cast<uint32_t>(crn)) {
                case 0u: return &owner->cp15.fpsid;
                case 6u: return &owner->cp15.mvfr1;
                case 7u: return &owner->cp15.mvfr0;
                case 8u: return &owner->cp15.fpexc;
                default: return Callback{&zero_cb, nullptr};
                }
            }
            return std::monostate{};
        }

        CallbackOrAccessTwoWords CompileGetTwoWords(bool, unsigned, Dynarmic::A32::CoprocReg) override {
            return std::monostate{};
        }

        std::optional<Callback> CompileLoadWords(
            bool, bool, Dynarmic::A32::CoprocReg, std::optional<std::uint8_t>) override {
            return std::nullopt;
        }

        std::optional<Callback> CompileStoreWords(
            bool, bool, Dynarmic::A32::CoprocReg, std::optional<std::uint8_t>) override {
            return std::nullopt;
        }

    private:
        static std::uint64_t zero_cb(void*, std::uint32_t, std::uint32_t) { return 0; }

        static std::uint64_t vmsr_cb(void* arg, std::uint32_t val, std::uint32_t) {
            const auto* n = static_cast<const Node*>(arg);
            CoreState* c = n->owner;
            const uint32_t mode = c->jit->Cpsr() & CPSR_M_MASK;
            if (mode == FUJI_DYN_MODE_USR || !c->cpacr_allows_cp10(mode)) {
                c->raise_sync_undef_from_callback(c->jit->Regs()[15] - 4u);
                return 0;
            }
            if (n->crn == 8u) {
                c->cp15.fpexc = val;
                c->sync_vfp_enable_state_for_mode(mode);
            }
            return 0;
        }

        static std::uint64_t vmrs_cb(void* arg, std::uint32_t, std::uint32_t) {
            const auto* n = static_cast<const Node*>(arg);
            CoreState* c = n->owner;
            const uint32_t mode = c->jit->Cpsr() & CPSR_M_MASK;
            if (mode == FUJI_DYN_MODE_USR || !c->cpacr_allows_cp10(mode)) {
                c->raise_sync_undef_from_callback(c->jit->Regs()[15] - 4u);
                return 0;
            }
            uint32_t val = 0u;
            switch (n->crn) {
            case 0u: val = c->cp15.fpsid; break;
            case 6u: val = c->cp15.mvfr1; break;
            case 7u: val = c->cp15.mvfr0; break;
            case 8u: val = c->cp15.fpexc; break;
            default: val = 0u; break;
            }
            if (n->rt < 15u) {
                c->jit->Regs()[n->rt] = val;
            } else {
                c->jit->SetCpsr((c->jit->Cpsr() & 0x0FFFFFFFu) | (val & 0xF0000000u));
            }
            return 0;
        }

        CoreState* owner = nullptr;
        std::array<Node, 16> write_nodes{};
        std::array<std::array<Node, 16>, 16> read_nodes{};
    };

    std::shared_ptr<FujiCp15Coprocessor> cp15_coproc;
    std::shared_ptr<FujiCp14Coprocessor> cp14_coproc;
    std::shared_ptr<FujiVfpSystemCoprocessor> cp10_coproc;
    std::unique_ptr<Dynarmic::A32::Jit> jit;
    PrivMemCallbacks priv_mem_cbs;
    PageWatchBitmap compiled_vpages;
    struct NgCodeEntry {
        uint32_t vpage = 0u;
        uint64_t ppage = 0u;
        uint8_t asid = 0u;
        uint8_t user_exec = 0u;
    };
    static constexpr size_t MAX_NG_CODE_ENTRIES = 8192u;
    std::vector<NgCodeEntry> ng_code_vpages;
    std::unordered_map<uint32_t, uint32_t> ng_code_vpage_to_idx;
    uint32_t last_ng_vpage = 0xFFFFFFFFu;
    uint64_t last_ng_ppage = 0xFFFFFFFFFFFFFFFFull;
    uint8_t last_ng_asid = 0xFFu;
    uint8_t last_ng_user = 0xFFu;
    bool has_non_global_pages = false;
    bool has_non_global_code_pages = false;
    bool ng_code_vpages_overflow = false;
    struct AliasCacheSlot {
        uint32_t ppage = 0xFFFFFFFFu;
        uint32_t vpage = 0xFFFFFFFFu;
    };
    static constexpr uint32_t ALIAS_CACHE_SIZE = 16u;
    std::array<AliasCacheSlot, ALIAS_CACHE_SIZE> alias_cache{};
    uint32_t alias_cache_epoch = 0u;

    /* Per-run execution state */
    static constexpr uint32_t XCORE_TLB_FLUSH_ALL      = 1u << 0;
    static constexpr uint32_t XCORE_ICACHE_CLEAR       = 1u << 1;
    static constexpr uint32_t XCORE_FASTMEM_RESYNC     = 1u << 2;
    static constexpr uint32_t XCORE_CODE_WATCH_SYNC    = 1u << 3;
    static constexpr uint32_t XCORE_IRQ_CHECK          = 1u << 4;
    static constexpr uint32_t XCORE_TLB_FLUSH_VA       = 1u << 5;
    static constexpr uint32_t XCORE_TLB_FLUSH_ASID     = 1u << 6;
    static constexpr uint32_t XCORE_CLEAR_WATCHED_CODE = 1u << 7;
    static constexpr uint32_t XCORE_BARRIER_ACK        = 1u << 8;
    static constexpr uint32_t XCORE_PT_WATCH_SYNC      = 1u << 9;

    uint64_t run_budget = 0;
    uint64_t run_executed = 0;
    uint64_t run_base_vtick = 0;
    uint32_t run_base_subticks = 0;
    uint64_t run_translated_fetches = 0;
    uint64_t run_fast_mmio_hits = 0;
    uint64_t run_timer_fast_hits = 0;
    uint64_t run_ro_mmio_fast_hits = 0;
    uint32_t run_timed_mirror_polls = 0;
    uint32_t run_mmio_write_upcalls = 0;
    uint32_t run_mmio_read_upcalls = 0;
    alignas(4) uint32_t irq_pending = 0;
    alignas(64) std::atomic<uint32_t> pending_xcore_ops{0u};
    alignas(64) std::atomic<uint32_t> xcore_in_progress{0u};
    alignas(64) std::atomic<uint32_t> mt_core_active{0u};
    alignas(64) std::atomic<uint64_t> mt_exec_atomic{0u};
    uint32_t no_xcore_wait_depth = 0u;
    uint32_t deferred_xcore_wait_mask = 0u;
    uint32_t deferred_xcore_wait_ops = 0u;
    std::vector<uint64_t> deferred_pt_watch_sync_pages;
    std::mutex xcore_lock;
    std::array<uint32_t, 64> pending_tlb_vas{};
    uint32_t pending_tlb_va_count = 0u;
    bool pending_tlb_va_overflow = false;
    std::array<uint64_t, 4> pending_asid_bits{};
    std::vector<uint32_t> pending_watch_pages;
    std::vector<uint32_t> pending_pt_unpublish_pages;
    bool pending_pt_unpublish_overflow = false;

    bool stop_latched = false;
    bool dabt_latched = false;
    bool deferred_stop_pending = false;
    uint32_t stop_reason = FUJI_DYN_STOP_QUANTUM;
    uint32_t stop_insn = 0;
    uint32_t fault_addr = 0;
    uint32_t fault_status = 0;
    uint32_t svc_imm = 0;
    uint32_t last_pabt_fsr = 0;
    bool resume_from_tracepoint = false;
    uint32_t resume_tp_pc = 0;
    bool bypass_tp_once = false;
    uint32_t bypass_tp_pc = 0;
    bool in_mmio_callback = false;
    bool mmu_ctrl_changed = false;
    bool pending_jit_clear = false;

    inline void invalidate_fastmem_local() {
        if (!engine->fastmem.active()) return;
        if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(engine->meta_lock);
            engine->fastmem.invalidate_core(core_id);
        } else {
            engine->fastmem.invalidate_core(core_id);
        }
    }

    inline void clear_ng_code_vpages() {
        ng_code_vpages.clear();
        ng_code_vpage_to_idx.clear();
        ng_code_vpages_overflow = false;
        has_non_global_code_pages = false;
        last_ng_vpage = 0xFFFFFFFFu;
        last_ng_ppage = 0xFFFFFFFFFFFFFFFFull;
        last_ng_asid = 0xFFu;
        last_ng_user = 0xFFu;
    }

    inline void record_ng_code_vpage(uint32_t vpage, uint64_t ppage, uint8_t asid, uint8_t usr) {
        if (vpage == last_ng_vpage && ppage == last_ng_ppage &&
            asid == last_ng_asid && usr == last_ng_user) [[likely]] {
            return;
        }
        has_non_global_code_pages = true;
        last_ng_vpage = vpage;
        last_ng_ppage = ppage;
        last_ng_asid = asid;
        last_ng_user = usr;
        if (ng_code_vpages_overflow) return;
        auto it = ng_code_vpage_to_idx.find(vpage);
        if (it != ng_code_vpage_to_idx.end()) {
            NgCodeEntry& e = ng_code_vpages[it->second];
            e.ppage = ppage;
            e.asid = asid;
            e.user_exec = usr;
            return;
        }
        if (ng_code_vpages.size() >= MAX_NG_CODE_ENTRIES) {
            ng_code_vpages_overflow = true;
            return;
        }
        ng_code_vpage_to_idx[vpage] = static_cast<uint32_t>(ng_code_vpages.size());
        ng_code_vpages.push_back(NgCodeEntry{vpage, ppage, asid, usr});
    }

    inline void remove_ng_code_vpage(uint32_t vpage) {
        if (!has_non_global_code_pages || ng_code_vpages.empty()) return;
        auto it = ng_code_vpage_to_idx.find(vpage);
        if (it == ng_code_vpage_to_idx.end()) return;
        const uint32_t idx = it->second;
        ng_code_vpage_to_idx.erase(it);
        const uint32_t last_idx = static_cast<uint32_t>(ng_code_vpages.size() - 1u);
        if (idx != last_idx) {
            ng_code_vpages[idx] = ng_code_vpages[last_idx];
            ng_code_vpage_to_idx[ng_code_vpages[idx].vpage] = idx;
        }
        ng_code_vpages.pop_back();
        if (last_ng_vpage == vpage) last_ng_vpage = 0xFFFFFFFFu;
        if (ng_code_vpages.empty() && !ng_code_vpages_overflow) {
            has_non_global_code_pages = false;
        }
    }

    inline uint32_t ttbr0_span_limit() const {
        if ((cp15.sctlr & 1u) == 0u) return 0u;
        if (cp15.is_lpae()) {
            const uint32_t t0sz = cp15.ttbcr & 7u;
            const uint32_t t1sz = (cp15.ttbcr >> 16) & 7u;
            const uint64_t raw = (t0sz == 0u) ? 0x100000000ull : (1ull << (32u - t0sz));
            const uint64_t lim = (t1sz > 0u)
                ? std::min<uint64_t>(raw, 0x100000000ull - (1ull << (32u - t1sz)))
                : raw;
            return static_cast<uint32_t>(std::min<uint64_t>(lim, 0xFFFFFFFFull));
        }
        const uint32_t n = cp15.ttbcr & 7u;
        return (n == 0u) ? 0xFFFFFFFFu : static_cast<uint32_t>(1ull << (32u - n));
    }

    inline void invalidate_coalesced_vpages(std::vector<uint32_t>& vpages) {
        if (vpages.empty()) return;
        std::sort(vpages.begin(), vpages.end());
        size_t idx = 0u;
        while (idx < vpages.size()) {
            const uint32_t start_vp = vpages[idx];
            uint32_t prev_vp = start_vp;
            ++idx;
            while (idx < vpages.size() && (vpages[idx] == prev_vp || vpages[idx] == prev_vp + 1u)) {
                prev_vp = vpages[idx];
                ++idx;
            }
            const uint64_t span = static_cast<uint64_t>(prev_vp - start_vp + 1u) << 12;
            const uint32_t size = (span >= 0x100000000ull) ? 0xFFFFFFFFu : static_cast<uint32_t>(span);
            request_jit_inval(start_vp << 12, size);
        }
    }

    void invalidate_ng_code_for_asid(uint8_t asid) {
        if (!has_non_global_code_pages) return;
        if (ng_code_vpages_overflow) {
            const uint32_t span = ttbr0_span_limit();
            if (span > 0u) request_jit_inval(0u, span);
            clear_ng_code_vpages();
            return;
        }
        std::vector<uint32_t> inval_vps;
        size_t i = 0u;
        while (i < ng_code_vpages.size()) {
            if (ng_code_vpages[i].asid == asid) {
                const uint32_t vp = ng_code_vpages[i].vpage;
                if (compiled_vpages.contains(vp)) {
                    inval_vps.push_back(vp);
                }
                if (last_ng_vpage == vp) last_ng_vpage = 0xFFFFFFFFu;
                ng_code_vpage_to_idx.erase(vp);
                const size_t last_idx = ng_code_vpages.size() - 1u;
                if (i != last_idx) {
                    ng_code_vpages[i] = ng_code_vpages[last_idx];
                    ng_code_vpage_to_idx[ng_code_vpages[i].vpage] = static_cast<uint32_t>(i);
                }
                ng_code_vpages.pop_back();
            } else {
                ++i;
            }
        }
        invalidate_coalesced_vpages(inval_vps);
        if (ng_code_vpages.empty()) {
            has_non_global_code_pages = false;
        }
    }

    void invalidate_ng_code_on_asid_or_ttbr_change() {
        if (!has_non_global_code_pages) return;
        if (ng_code_vpages_overflow) {
            const uint32_t span = ttbr0_span_limit();
            if (span > 0u) request_jit_inval(0u, span);
            clear_ng_code_vpages();
            return;
        }
        std::vector<uint32_t> inval_vps;
        size_t i = 0u;
        while (i < ng_code_vpages.size()) {
            const NgCodeEntry e = ng_code_vpages[i];
            Dynarmic::A32Sys::TranslationResult tr;
            const bool mapped = mmu.probe_translation_no_side_effects(
                engine->bus, cp15, e.vpage << 12, FUJI_DYN_PERM_EXEC, e.user_exec != 0u, tr);
            const uint64_t new_pp = mapped ? (tr.phys_addr >> 12) : 0xFFFFFFFFFFFFFFFFull;
            if (!mapped || !tr.is_ram || new_pp != e.ppage) {
                if (compiled_vpages.contains(e.vpage)) {
                    inval_vps.push_back(e.vpage);
                }
                if (last_ng_vpage == e.vpage) last_ng_vpage = 0xFFFFFFFFu;
                ng_code_vpage_to_idx.erase(e.vpage);
                const size_t last_idx = ng_code_vpages.size() - 1u;
                if (i != last_idx) {
                    ng_code_vpages[i] = ng_code_vpages[last_idx];
                    ng_code_vpage_to_idx[ng_code_vpages[i].vpage] = static_cast<uint32_t>(i);
                }
                ng_code_vpages.pop_back();
            } else {
                ++i;
            }
        }
        invalidate_coalesced_vpages(inval_vps);
        if (ng_code_vpages.empty()) {
            has_non_global_code_pages = false;
        }
    }

    inline void enqueue_tlb_va(uint32_t va) {
        std::lock_guard<std::mutex> lk(xcore_lock);
        if (pending_tlb_va_overflow) return;
        for (uint32_t i = 0u; i < pending_tlb_va_count; ++i) {
            if (pending_tlb_vas[i] == va) return;
        }
        if (pending_tlb_va_count >= pending_tlb_vas.size()) {
            pending_tlb_va_count = 0u;
            pending_tlb_va_overflow = true;
            return;
        }
        pending_tlb_vas[pending_tlb_va_count++] = va;
    }

    inline void enqueue_pt_unpublish(uint32_t ppage) {
        std::lock_guard<std::mutex> lk(xcore_lock);
        if (pending_pt_unpublish_overflow) return;
        for (uint32_t p : pending_pt_unpublish_pages) {
            if (p == ppage) return;
        }
        if (pending_pt_unpublish_pages.size() >= 256u) {
            pending_pt_unpublish_pages.clear();
            pending_pt_unpublish_overflow = true;
            return;
        }
        pending_pt_unpublish_pages.push_back(ppage);
    }

    inline void enqueue_tlb_asid(uint8_t asid) {
        std::lock_guard<std::mutex> lk(xcore_lock);
        pending_asid_bits[asid >> 6] |= (1ull << (asid & 63u));
    }

    inline void request_jit_clear() {
        pending_jit_clear = true;
        if (jit && jit->IsExecuting()) {
            jit->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
        }
    }

    inline void clear_jit_cache(std::atomic<uint64_t>& ctr) {
        if (jit) {
            (FUJI_JIT_CLEAR_CTR(engine, ctr), jit->ClearCache());
        }
        compiled_vpages.clear_all();
        clear_ng_code_vpages();
        mmu.clear_watched_code_pages();
    }

    inline void request_jit_inval(uint32_t va, uint32_t sz) {
        if (jit && sz > 0u && compiled_vpages.has_and_clear_range(va, sz)) {
            (FUJI_JIT_RANGE(engine), jit->InvalidateCacheRange(va, sz));
        }
    }

    inline void drain_pending_jit_inval() {
        if (pending_jit_clear) {
            pending_jit_clear = false;
            if (jit) {
                clear_jit_cache(engine->fastmem.jit_stats.clear_sctlr_tlb);
            }
        }
    }

    inline void enqueue_unsynced_pt_pages_to_peers(const std::vector<uint32_t>& unsynced_pt_pages) {
        for (uint32_t p32 : unsynced_pt_pages) {
            for (auto& cc : engine->cores) {
                if (cc && cc.get() != this) {
                    cc->enqueue_pt_unpublish(p32);
                }
            }
        }
    }

    inline void finish_unsynced_pt_watch(const std::vector<uint32_t>& unsynced_pt_pages) {
        if (unsynced_pt_pages.empty()) return;
        if (engine->num_cores <= 1u) {
            for (uint32_t p32 : unsynced_pt_pages) {
                mmu.mark_pt_watch_synced_64(p32);
            }
            return;
        }
        if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
            enqueue_unsynced_pt_pages_to_peers(unsynced_pt_pages);
            const bool synced = engine->broadcast_xcore_op_mt(core_id, XCORE_PT_WATCH_SYNC);
            if (synced) {
                for (uint32_t p32 : unsynced_pt_pages) {
                    mmu.mark_pt_watch_synced_64(p32);
                }
            } else {
                for (uint32_t p32 : unsynced_pt_pages) {
                    deferred_pt_watch_sync_pages.push_back(p32);
                }
            }
            return;
        }
        for (uint32_t p32 : unsynced_pt_pages) {
            for (auto& cc : engine->cores) {
                if (cc && cc.get() != this) {
                    cc->mmu.unpublish_phys_page(p32);
                }
            }
            mmu.mark_pt_watch_synced_64(p32);
        }
    }

    inline uint32_t load_irq_pending() const {
        return std::atomic_ref<uint32_t>(const_cast<uint32_t&>(irq_pending)).load(std::memory_order_acquire);
    }

    inline void store_irq_pending(uint32_t v) {
        std::atomic_ref<uint32_t>(irq_pending).store(v, std::memory_order_release);
    }

    inline void sync_fastmem_safe(bool force_resync) {
        if (!engine->fastmem.active()) return;
        const bool usr = is_user_mode();
        if (!force_resync && engine->fastmem.is_core_synced_fast(core_id, cp15, usr)) [[likely]] {
            return;
        }
        std::vector<uint32_t> unsynced_pt_pages;
        if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(engine->meta_lock);
            engine->fastmem.sync_for_core(
                core_id, engine->bus, cp15, usr, engine->watched_code_pages, force_resync, &mmu, &unsynced_pt_pages);
        } else {
            engine->fastmem.sync_for_core(
                core_id, engine->bus, cp15, usr, engine->watched_code_pages, force_resync, &mmu, &unsynced_pt_pages);
        }
        finish_unsynced_pt_watch(unsynced_pt_pages);
    }

    void process_pending_xcore_ops(bool allow_fastmem_sync = true) {
        if (pending_xcore_ops.load(std::memory_order_acquire) == 0u) [[likely]] return;
        xcore_in_progress.store(1u, std::memory_order_seq_cst);
        for (;;) {
            const uint32_t ops = pending_xcore_ops.exchange(0u, std::memory_order_seq_cst);
            if (ops == 0u) {
                xcore_in_progress.store(0u, std::memory_order_seq_cst);
                if (pending_xcore_ops.load(std::memory_order_seq_cst) == 0u) {
                    break;
                }
                xcore_in_progress.store(1u, std::memory_order_seq_cst);
                continue;
            }
            if ((ops & XCORE_TLB_FLUSH_ALL) != 0u) {
                {
                    std::lock_guard<std::mutex> lk(xcore_lock);
                    pending_tlb_va_count = 0u;
                    pending_tlb_va_overflow = false;
                }
                mmu.flush();
                has_non_global_pages = false;
            } else if ((ops & XCORE_TLB_FLUSH_VA) != 0u) {
                std::array<uint32_t, 64> local_vas{};
                uint32_t count = 0u;
                bool overflow = false;
                {
                    std::lock_guard<std::mutex> lk(xcore_lock);
                    overflow = pending_tlb_va_overflow;
                    pending_tlb_va_overflow = false;
                    count = pending_tlb_va_count;
                    for (uint32_t i = 0u; i < count; ++i) {
                        local_vas[i] = pending_tlb_vas[i];
                    }
                    pending_tlb_va_count = 0u;
                }
                if (overflow) {
                    mmu.flush();
                    has_non_global_pages = false;
                } else {
                    for (uint32_t i = 0u; i < count; ++i) {
                        mmu.flush_va(local_vas[i]);
                    }
                }
            }
            if ((ops & XCORE_TLB_FLUSH_ASID) != 0u) {
                std::array<uint64_t, 4> local_bits{};
                {
                    std::lock_guard<std::mutex> lk(xcore_lock);
                    local_bits = pending_asid_bits;
                    pending_asid_bits.fill(0ull);
                }
                for (uint32_t w = 0u; w < 4u; ++w) {
                    uint64_t mask = local_bits[w];
                    while (mask != 0ull) {
                        const uint32_t bit = static_cast<uint32_t>(std::countr_zero(mask));
                        const uint8_t asid = static_cast<uint8_t>((w << 6) | bit);
                        mmu.flush_asid(asid);
                        invalidate_ng_code_for_asid(asid);
                        mask &= (mask - 1ull);
                    }
                }
            }
            if ((ops & XCORE_ICACHE_CLEAR) != 0u) {
                clear_jit_cache(engine->fastmem.jit_stats.clear_xcore_apply);
            } else if ((ops & XCORE_CLEAR_WATCHED_CODE) != 0u) {
                clear_ng_code_vpages();
                mmu.clear_watched_code_pages();
            }
            if ((ops & XCORE_CODE_WATCH_SYNC) != 0u) {
                std::vector<uint32_t> pages;
                {
                    std::lock_guard<std::mutex> lk(engine->meta_lock);
                    pages.swap(pending_watch_pages);
                }
                for (uint32_t ppage : pages) {
                    if (engine->is_code_page(ppage)) {
                        mmu.watch_code_page(ppage);
                    } else {
                        mmu.unwatch_code_page(ppage);
                    }
                }
            }
            if ((ops & XCORE_PT_WATCH_SYNC) != 0u) {
                std::vector<uint32_t> pt_pages;
                bool pt_overflow = false;
                {
                    std::lock_guard<std::mutex> lk(xcore_lock);
                    pt_overflow = pending_pt_unpublish_overflow;
                    pending_pt_unpublish_overflow = false;
                    pt_pages.swap(pending_pt_unpublish_pages);
                }
                if (pt_overflow) {
                    mmu.flush_page_table_only();
                } else {
                    for (uint32_t ppage : pt_pages) {
                        mmu.unpublish_phys_page(ppage);
                    }
                }
            }
            if ((ops & XCORE_FASTMEM_RESYNC) != 0u) {
                if (allow_fastmem_sync) {
                    sync_fastmem_safe(true);
                } else {
                    engine->fastmem.invalidate_core(core_id);
                }
            }
            if ((ops & XCORE_IRQ_CHECK) != 0u) {
                if (jit && load_irq_pending() != 0u && (jit->Cpsr() & CPSR_I_BIT) == 0u) {
                    latch_stop(FUJI_DYN_STOP_IRQ);
                }
            }
        }
    }

    /* Dekker-ordered restore of mt_core_active with x-core queue drain before returning to JIT. */
    inline void restore_mt_active_and_drain(uint32_t prev_active, bool allow_fastmem_sync = true) {
        while (pending_xcore_ops.load(std::memory_order_seq_cst) != 0u) {
            process_pending_xcore_ops(allow_fastmem_sync);
        }
        mt_core_active.store(prev_active, std::memory_order_seq_cst);
        if (prev_active != 0u && pending_xcore_ops.load(std::memory_order_seq_cst) != 0u) {
            process_pending_xcore_ops(allow_fastmem_sync);
        }
        if ((stop_latched || pending_xcore_ops.load(std::memory_order_relaxed) != 0u) &&
            jit && jit->IsExecuting()) {
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
        }
    }

    struct DeferXcoreWaitGuard {
        CoreState* self;
        explicit DeferXcoreWaitGuard(CoreState* c) : self(c) {
            if (self) ++self->no_xcore_wait_depth;
        }
        ~DeferXcoreWaitGuard() {
            if (self && self->no_xcore_wait_depth > 0u) --self->no_xcore_wait_depth;
        }
    };

    inline void flush_deferred_xcore_wait() {
        if (deferred_xcore_wait_mask == 0u && deferred_pt_watch_sync_pages.empty()) return;
        const uint32_t wait_mask = deferred_xcore_wait_mask;
        const uint32_t wait_ops = deferred_xcore_wait_ops;
        deferred_xcore_wait_mask = 0u;
        deferred_xcore_wait_ops = 0u;
        if (wait_mask != 0u && engine->mt_epoch_active.load(std::memory_order_acquire)) {
            MtLockInactiveGuard inact(this, true);
            engine->wait_for_xcore_peers_mt(core_id, wait_mask, wait_ops);
        }
        if (!deferred_pt_watch_sync_pages.empty()) {
            for (uint64_t ppage64 : deferred_pt_watch_sync_pages) {
                mmu.mark_pt_watch_synced_64(ppage64);
            }
            deferred_pt_watch_sync_pages.clear();
        }
    }

    inline void publish_live_state() const {
        if (engine->mt_epoch_active.load(std::memory_order_relaxed) && core_id != engine->mt_owner_core) {
            /* In MT mode only the owner thread writes live_state (worker MMIO proxies write it on owner thread). */
            return;
        }
        FujiDynLiveState* ls = engine->live_state;
        if (!ls) return;
        const uint32_t cpsr = jit->Cpsr();
        ls->current_vtick = engine->live_vtick(const_cast<CoreState*>(this));
        ls->current_pc = jit->Regs()[15];
        ls->current_cpsr = cpsr;
        ls->active_core = core_id;
        ls->cpsr_by_core[core_id] = cpsr;
        ls->valid_mask |= (1u << core_id);
    }

    inline void sync_fastmem_on_user_mode_switch(bool user_mode) {
        if (!engine->fastmem.needs_resync_on_user_mode_switch(core_id)) [[likely]] return;
        std::vector<uint32_t> unsynced_pt_pages;
        if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(engine->meta_lock);
            engine->fastmem.invalidate_core(core_id);
            engine->fastmem.sync_for_core(
                core_id, engine->bus, cp15, user_mode, engine->watched_code_pages,
                false, &mmu, &unsynced_pt_pages);
        } else {
            engine->fastmem.invalidate_core(core_id);
            engine->fastmem.sync_for_core(
                core_id, engine->bus, cp15, user_mode, engine->watched_code_pages,
                false, &mmu, &unsynced_pt_pages);
        }
        finish_unsynced_pt_watch(unsynced_pt_pages);
    }

    static void on_mode_switch_cb(void* user, uint32_t old_mode, uint32_t new_mode) {
        auto* c = static_cast<CoreState*>(user);
        c->banked.switch_mode(old_mode, new_mode, c->jit->Regs());
        c->sync_vfp_enable_state_for_mode(new_mode);
        if ((old_mode == FUJI_DYN_MODE_USR) != (new_mode == FUJI_DYN_MODE_USR)) {
            c->mmu.flush_page_table_only();
            c->sync_fastmem_on_user_mode_switch(new_mode == FUJI_DYN_MODE_USR);
        }
    }

    static uint32_t on_get_spsr_cb(void* user, uint32_t mode) {
        auto* c = static_cast<CoreState*>(user);
        return c->banked.get_spsr(mode);
    }

    static void on_set_spsr_cb(void* user, uint32_t mode, uint32_t value) {
        auto* c = static_cast<CoreState*>(user);
        c->banked.set_spsr(mode, value);
    }

    static void on_irq_unmasked_cb(void* user) {
        auto* c = static_cast<CoreState*>(user);
        c->latch_stop(FUJI_DYN_STOP_IRQ);
    }

    inline bool sync_gic_irq_pending_all_locked(uint32_t& out_woken_mask) const {
        out_woken_mask = 0u;
        if (!engine->gic_fastpath.is_active()) return false;
        bool other_core_woken = false;
        const bool in_cluster = engine->in_cluster_fast.load(std::memory_order_acquire);
        const uint32_t runnable_snap = engine->cluster_runnable_mask.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < engine->num_cores; ++i) {
            if (engine->cores[i]) {
                const uint32_t prev = engine->cores[i]->load_irq_pending();
                const uint32_t next = engine->gic_fastpath.core_has_pending(i) ? 1u : 0u;
                engine->cores[i]->store_irq_pending(next);
                if (in_cluster && i != core_id && next != 0u) {
                    if ((runnable_snap & (1u << i)) == 0u || prev == 0u) {
                        engine->cluster_irq_woken_mask.fetch_or(1u << i, std::memory_order_acq_rel);
                        out_woken_mask |= (1u << i);
                        other_core_woken = true;
                    }
                }
            }
        }
        return other_core_woken;
    }

    inline bool sync_gic_irq_pending_all() const {
        uint32_t woken_mask = 0u;
        if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
            bool any = false;
            {
                std::lock_guard<std::mutex> lk(engine->gic_lock);
                any = sync_gic_irq_pending_all_locked(woken_mask);
            }
            if (any) {
                notify_mt_irq_targets(woken_mask);
            }
            return any;
        }
        return sync_gic_irq_pending_all_locked(woken_mask);
    }

    inline void notify_mt_irq_targets(uint32_t woken_mask) const {
        const uint32_t active_mask = engine->mt_epoch_mask.load(std::memory_order_acquire);
        bool woke_sleeping = false;
        for (uint32_t i = 0; i < engine->num_cores; ++i) {
            const uint32_t bit = 1u << i;
            if ((woken_mask & bit) == 0u || i == core_id) continue;
            if ((active_mask & bit) != 0u) {
                if (engine->cores[i]) {
                    engine->cores[i]->pending_xcore_ops.fetch_or(XCORE_IRQ_CHECK, std::memory_order_acq_rel);
                    if (engine->cores[i]->jit) {
                        engine->cores[i]->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
                    }
                }
            } else {
                woke_sleeping = true;
            }
        }
        if (woke_sleeping) {
            /* Sleeping WFI/WFE core received an IRQ/SGI: end current epoch promptly so it wakes immediately */
            engine->request_mt_epoch_stop(core_id);
        }
    }

    CoreState(FujiDynEngine* eng, uint32_t id) : engine(eng), core_id(id) {
        cp15.reset(id, eng->cbar_base);
        banked.reset();
        mmu.set_absolute_offset_page_table(true);
        mmu.set_code_write_watch(true);

        Cp15HostHooks hooks;
        hooks.on_tlb_flush = [this](bool all_cores) {
            if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
                bool pt_was_dirty = false;
                std::vector<uint32_t> unsynced_pt_pages;
                {
                    std::lock_guard<std::mutex> lk(engine->meta_lock);
                    pt_was_dirty = all_cores ? engine->fastmem.any_pt_dirty() : engine->fastmem.is_pt_dirty(core_id);
                    mmu.flush();
                    has_non_global_pages = false;
                    if (all_cores && pt_was_dirty) {
                        engine->fastmem.invalidate_all();
                    }
                    engine->fastmem.sync_for_core(
                        core_id, engine->bus, cp15, is_user_mode(), engine->watched_code_pages,
                        pt_was_dirty, &mmu, &unsynced_pt_pages);
                }
                if (all_cores) {
                    enqueue_unsynced_pt_pages_to_peers(unsynced_pt_pages);
                    const uint32_t ops = XCORE_TLB_FLUSH_ALL |
                        (pt_was_dirty ? XCORE_FASTMEM_RESYNC : 0u) |
                        (!unsynced_pt_pages.empty() ? XCORE_PT_WATCH_SYNC : 0u);
                    const bool synced = engine->broadcast_xcore_op_mt(core_id, ops);
                    if (!unsynced_pt_pages.empty()) {
                        if (synced) {
                            for (uint32_t p32 : unsynced_pt_pages) mmu.mark_pt_watch_synced_64(p32);
                        } else {
                            for (uint32_t p32 : unsynced_pt_pages) deferred_pt_watch_sync_pages.push_back(p32);
                        }
                    }
                } else {
                    finish_unsynced_pt_watch(unsynced_pt_pages);
                }
                return;
            }
            const bool pt_was_dirty = all_cores
                ? engine->fastmem.any_pt_dirty()
                : engine->fastmem.is_pt_dirty(core_id);
            if (all_cores) {
                for (auto& c : engine->cores) {
                    if (c) {
                        c->mmu.flush();
                        c->has_non_global_pages = false;
                    }
                }
                if (pt_was_dirty) {
                    engine->fastmem.invalidate_all();
                }
            } else {
                mmu.flush();
                has_non_global_pages = false;
            }
            /* Only resync Fastmem if CP15 MMU controls actually changed or PT pages were modified */
            std::vector<uint32_t> unsynced_pt_pages;
            engine->fastmem.sync_for_core(
                core_id, engine->bus, cp15, is_user_mode(), engine->watched_code_pages,
                pt_was_dirty, &mmu, &unsynced_pt_pages);
            finish_unsynced_pt_watch(unsynced_pt_pages);
        };
        hooks.on_icache_invalidate = [this](bool all_cores) {
            /* Smart ICIALLU/ICIALLUIS retention: skip wiping 4x 64 MiB JIT caches when
             * zero translated code pages were modified and no MMU remapping occurred. */
            if (!engine->code_pages_dirty.load(std::memory_order_acquire)) {
                return;
            }
            std::atomic<uint64_t>& _icache_clr = engine->fastmem.jit_stats.take_icache_reason_counter();
            if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
                if (all_cores) {
                    {
                        std::lock_guard<std::mutex> lk(engine->meta_lock);
                        if (!engine->code_pages_dirty.load(std::memory_order_acquire)) return;
                        engine->clear_code_pages();
                        engine->fastmem.invalidate_all(true);
                    }
                    clear_jit_cache(_icache_clr);
                    engine->broadcast_xcore_op_mt(core_id, XCORE_ICACHE_CLEAR | XCORE_FASTMEM_RESYNC);
                } else if (jit) {
                    clear_jit_cache(_icache_clr);
                }
                return;
            }
            if (all_cores) {
                for (auto& c : engine->cores) {
                    if (c) {
                        c->clear_jit_cache(_icache_clr);
                    }
                }
                engine->clear_code_pages();
                engine->fastmem.invalidate_all(true);
            } else if (jit) {
                clear_jit_cache(_icache_clr);
                if (engine->num_cores == 1u) {
                    engine->clear_code_pages();
                    engine->fastmem.invalidate_all(true);
                }
            }
        };
        hooks.on_icache_invalidate_range = [this](uint32_t mva, uint32_t size) {
            if (size == 0u) return;
            const uint32_t p_base = mva & ~0xFFFu;
            const uint64_t end_raw = static_cast<uint64_t>(mva) + size;
            const uint64_t p_end = std::min<uint64_t>(0x100000000ull, (end_raw + 0xFFFull) & ~0xFFFull);
            const uint32_t p_size = (p_end > p_base) ? static_cast<uint32_t>(p_end - p_base) : 4096u;
            const bool mt = engine->mt_epoch_active.load(std::memory_order_acquire);
            auto inval_ranges_all_cores = [this, mt](const CodeInvalRange* ranges, uint32_t count) {
                if (count == 0u) return;
                for (uint32_t r = 0u; r < count; ++r) {
                    request_jit_inval(ranges[r].va, ranges[r].size);
                }
                if (engine->num_cores > 1u) {
                    if (mt) {
                        engine->broadcast_xcore_ranges_inval_mt(core_id, ranges, count, 0u);
                    } else {
                        for (auto& c : engine->cores) {
                            if (c && c.get() != this) {
                                for (uint32_t r = 0u; r < count; ++r) {
                                    c->request_jit_inval(ranges[r].va, ranges[r].size);
                                }
                            }
                        }
                    }
                }
            };
            auto full_icache_clear_all_cores = [this, mt](bool inval_fastmem) {
                if (mt) {
                    {
                        std::lock_guard<std::mutex> lk(engine->meta_lock);
                        engine->clear_code_pages();
                        if (inval_fastmem) engine->fastmem.invalidate_all(true);
                    }
                    clear_jit_cache(engine->fastmem.jit_stats.clear_iciallu);
                    if (engine->num_cores > 1u) {
                        engine->broadcast_xcore_op_mt(
                            core_id,
                            inval_fastmem ? (XCORE_ICACHE_CLEAR | XCORE_FASTMEM_RESYNC) : XCORE_ICACHE_CLEAR);
                    }
                } else {
                    engine->clear_code_pages();
                    if (inval_fastmem) engine->fastmem.invalidate_all(true);
                    for (auto& c : engine->cores) {
                        if (c) c->clear_jit_cache(engine->fastmem.jit_stats.clear_iciallu);
                    }
                }
            };

            const bool hit_v = engine->exec_vpages.has_and_clear_range(p_base, p_size);
            if ((p_end - p_base) > (64ull << 12)) {
                if (!hit_v && engine->exec_ppages.has_range(0u, 0xFFFFFFFFu)) {
                    full_icache_clear_all_cores(false);
                    return;
                }
                if (hit_v) {
                    const CodeInvalRange r{p_base, p_size};
                    inval_ranges_all_cores(&r, 1u);
                }
                return;
            }
            std::vector<CodeInvalRange> pending_invals;
            if (hit_v) {
                pending_invals.push_back(CodeInvalRange{p_base, p_size});
            }
            for (uint64_t va_cur = p_base; va_cur < p_end; va_cur += 4096ull) {
                Dynarmic::A32Sys::TranslationResult tr;
                const uint32_t probe_va = (va_cur == p_base && mva >= p_base && mva < p_end)
                    ? mva : static_cast<uint32_t>(va_cur);
                if (!mmu.probe_translation_no_side_effects(
                        engine->bus, cp15, probe_va, FUJI_DYN_PERM_READ, is_user_mode(), tr) ||
                    !tr.is_ram || tr.phys_addr >= 0x100000000ull) {
                    continue;
                }
                const uint32_t pa_base = static_cast<uint32_t>(tr.phys_addr) & ~0xFFFu;
                const uint32_t pa_page = pa_base >> 12;
                const bool hit_p = engine->exec_ppages.has_and_clear_range(pa_base, 4096u);
                if (!hit_p) {
                    if (hit_v) {
                        engine->clear_smc_dirty_page(pa_page);
                    }
                    continue;
                }
                FujiDynEngine::PhysExecAliasEntry aliases{};
                const bool had_aliases = engine->pop_phys_exec_aliases(pa_page, aliases);
                if ((had_aliases && aliases.overflow) || (!hit_v && !had_aliases)) {
                    if (!pending_invals.empty()) {
                        inval_ranges_all_cores(pending_invals.data(), static_cast<uint32_t>(pending_invals.size()));
                    }
                    full_icache_clear_all_cores(true);
                    return;
                }
                if (had_aliases) {
                    for (uint8_t k = 0u; k < aliases.count; ++k) {
                        const uint32_t alias_va = aliases.vpages[k] << 12;
                        if (hit_v && alias_va >= p_base && static_cast<uint64_t>(alias_va) < p_end) {
                            continue;
                        }
                        (void)engine->exec_vpages.has_and_clear_range(alias_va, 4096u);
                        pending_invals.push_back(CodeInvalRange{alias_va, 4096u});
                    }
                }
                engine->clear_smc_dirty_page(pa_page);
            }
            if (!pending_invals.empty()) {
                inval_ranges_all_cores(pending_invals.data(), static_cast<uint32_t>(pending_invals.size()));
            }
        };
        hooks.on_mmu_control_changed = [this]() {
            mmu_ctrl_changed = true;
            if ((cp15.sctlr & 2u) != 0u) {
                mmu.flush();
            }
            /* Fast-path no-op when only non-MMU SCTLR bits (e.g. C/I/Z cache toggles) changed */
            sync_fastmem_safe(false);
        };
        hooks.get_virtual_tick = [this]() -> uint64_t {
            return engine->live_vtick(this);
        };
        hooks.translate_for_ats = [this](uint32_t va, uint32_t access, bool user_mode) -> uint32_t {
            const uint64_t p64 = mmu.translate_for_ats_64(engine->bus, cp15, va, access, user_mode);
            cp15.par_64 = p64;
            cp15.par = static_cast<uint32_t>(p64);
            return static_cast<uint32_t>(p64);
        };

        cp15_coproc = std::make_shared<FujiCp15Coprocessor>(this, cp15, std::move(hooks));
        cp14_coproc = std::make_shared<FujiCp14Coprocessor>();
        cp10_coproc = std::make_shared<FujiVfpSystemCoprocessor>(this);
        priv_mem_cbs.read32 = [this](uint32_t va, bool& faulted) -> uint32_t {
            uint32_t v = mem_read_impl<uint32_t>(va);
            faulted = dabt_latched;
            return v;
        };
        priv_mem_cbs.write32 = [this](uint32_t va, uint32_t val, bool& faulted) {
            mem_write_impl<uint32_t>(va, val);
            faulted = dabt_latched;
        };

        Dynarmic::A32::UserConfig conf;
        conf.callbacks = this;
        conf.processor_id = id;
        conf.global_monitor = eng->exclusive_monitor.get();
        conf.arch_version = Dynarmic::A32::ArchVersion::v7;
        /* Full safe optimizations including BlockLinking (moeKiwiSAMA/dynarmic a32-soc-jit natively
         * fuses halt_reason == 0 && cycles_remaining > 0 at every LinkBlock/RSB/FastDispatch boundary). */
        conf.optimizations = Dynarmic::all_safe_optimizations;
        conf.page_table = mmu.page_table_ptr();
        conf.absolute_offset_page_table = true;
        /* DYN-V3: Hardware 4 GiB Fastmem (single-instruction direct RAM access; MMIO/non-identity/watched
         * pages fault once via PROT_NONE/PROT_READ and recompile cleanly to page_table).
         * When Fastmem occupies r13, keep read_page_table null so LDM/POP uses r14 directly in 1 instruction
         * without spilling a scratch GPR to load a 64-bit read_page_table immediate. */
        if (eng->fastmem.active()) {
            conf.fastmem_pointer = reinterpret_cast<uintptr_t>(eng->fastmem.core_base(id));
            conf.read_page_table = nullptr;
            conf.recompile_on_fastmem_failure = true;
            /* Inline hardware LOCK CMPXCHG for 8/16/32-bit LDREX/STREX on Fastmem RAM (64-bit
             * exclusive accesses stay on the checked callback path via detect_misaligned_access_via_page_table).
             * Watched code/PT pages are PROT_READ and fault cleanly into exclusive_write_fallbacks. */
            conf.fastmem_exclusive_access = true;
            conf.recompile_on_exclusive_fastmem_failure = true;
        } else {
            conf.read_page_table = mmu.read_page_table_ptr();
        }
        // Unaligned doublewords depend on guest memory attributes and SCTLR.A. Route
        // them through the memory callback before the host performs an unaligned load/store.
        conf.detect_misaligned_access_via_page_table = 64;
        conf.only_detect_misalignment_via_page_table_on_page_boundary = false;
        conf.coprocessors[10] = cp10_coproc;
        conf.coprocessors[14] = cp14_coproc;
        conf.coprocessors[15] = cp15_coproc;
        conf.hook_hint_instructions = true;
        conf.hook_isb = false;
        conf.define_unpredictable_behaviour = true;
        // Preserve the faulting guest PC and register state when a memory callback takes
        // a synchronous abort in the middle of a translated block.
        conf.check_halt_on_memory_access = true;
        conf.enable_cycle_counting = true;
        conf.always_little_endian = true;
        conf.enable_system_mode = true;
        conf.irq_pending_ptr = &irq_pending;
        conf.system_callbacks_user = this;
        conf.on_mode_switch = &CoreState::on_mode_switch_cb;
        conf.on_get_spsr = &CoreState::on_get_spsr_cb;
        conf.on_set_spsr = &CoreState::on_set_spsr_cb;
        conf.on_irq_unmasked = &CoreState::on_irq_unmasked_cb;
        conf.code_cache_size = 64 * 1024 * 1024;

        jit = std::make_unique<Dynarmic::A32::Jit>(conf);
        reset_arch_state();
    }

    void apply_cpu_profile_cp15() {
        if (engine->cpu_profile == FUJI_CPU_PROFILE_SPX4_STRICT) {
            /* Real SPX4 Cortex-A7 VFPv4-D16: D0-D15 only (MVFR0[3:0]=1), NO ASIMD/NEON (MVFR1=0x11000011) */
            cp15.mvfr0 = 0x10110221u;
            cp15.mvfr1 = 0x11000011u;
            cp15.cpacr |= (1u << 31) | (1u << 30);
        } else {
            cp15.mvfr0 = 0x10110222u;
            cp15.mvfr1 = 0x11111111u;
            cp15.cpacr &= ~((1u << 31) | (1u << 30));
        }
    }

    void reset_arch_state() {
        cp15.reset(core_id, engine->cbar_base);
        apply_cpu_profile_cp15();
        if (cp15_coproc) cp15_coproc->mpidr_val = cp15.mpidr();
        if (cp14_coproc) { cp14_coproc->teecr = 0u; cp14_coproc->teehbr = 0u; }
        banked.reset();
        mmu.flush();
        has_non_global_pages = false;
        clear_ng_code_vpages();
        alias_cache_epoch = 0u;
        {
            std::lock_guard<std::mutex> lk(xcore_lock);
            pending_tlb_va_count = 0u;
            pending_tlb_va_overflow = false;
            pending_asid_bits.fill(0ull);
            pending_pt_unpublish_pages.clear();
            pending_pt_unpublish_overflow = false;
        }
        pending_xcore_ops.store(0u, std::memory_order_release);
        xcore_in_progress.store(0u, std::memory_order_release);
        no_xcore_wait_depth = 0u;
        deferred_xcore_wait_mask = 0u;
        deferred_xcore_wait_ops = 0u;
        deferred_pt_watch_sync_pages.clear();
        jit->Reset();
        jit->Regs().fill(0);
        jit->ExtRegs().fill(0);
        jit->SetCpsr(FUJI_DYN_MODE_SVC | CPSR_I_BIT | CPSR_F_BIT);
        jit->SetFpscr(0);
        sync_vfp_enable_state();
        jit->ClearExclusiveState();
        resume_from_tracepoint = false;
        resume_tp_pc = 0u;
        bypass_tp_once = false;
        bypass_tp_pc = 0u;
        deferred_stop_pending = false;
        pending_jit_clear = false;
        last_pabt_fsr = 0u;
        mt_exec_atomic.store(0u, std::memory_order_release);
        publish_live_state();
    }

    inline bool is_user_mode() const {
        return (jit->Cpsr() & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
    }

    inline bool should_auto_deliver_dabt() const {
        const uint32_t m = engine->auto_excp_mask;
        return (m & FUJI_DYN_AUTO_EXCP_DABT) != 0u ||
               ((m & FUJI_DYN_AUTO_EXCP_USR_DABT) != 0u && is_user_mode());
    }

    inline bool cpacr_allows_cp10(uint32_t mode) const {
        const uint32_t cp10 = (cp15.cpacr >> 20) & 3u;
        if (cp10 == 3u) return true;
        if (cp10 == 1u) return mode != FUJI_DYN_MODE_USR;
        return false;
    }

    inline void sync_vfp_enable_state_for_mode(uint32_t mode) {
        if (!jit) return;
        const bool en = ((cp15.fpexc & 0x40000000u) != 0u) && cpacr_allows_cp10(mode);
        const bool strict_spx4 = (engine->cpu_profile == FUJI_CPU_PROFILE_SPX4_STRICT);
        const bool asimd_dis = strict_spx4 || ((cp15.cpacr & (1u << 31)) != 0u);
        const bool d32_dis = strict_spx4 || ((cp15.cpacr & (1u << 30)) != 0u);
        jit->SetFpexcEn(en);
        jit->SetAsimdDis(asimd_dis);
        jit->SetD32Dis(d32_dis);
        jit->SetTrapThumb(engine->trap_thumb);
    }

    inline void sync_vfp_enable_state() {
        if (!jit) return;
        sync_vfp_enable_state_for_mode(jit->Cpsr() & CPSR_M_MASK);
    }

    inline void raise_sync_undef_from_callback(uint32_t fault_pc) {
        stop_insn = peek_code_u32(fault_pc).value_or(0u);
        jit->Regs()[15] = fault_pc;
        if ((engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_UNDEF) != 0u) {
            deliver_undef_internal();
            return;
        }
        latch_stop(FUJI_DYN_STOP_FAULT_UNDEF);
    }

    inline void latch_stop(uint32_t reason, Dynarmic::HaltReason hr = Dynarmic::HaltReason::UserDefined1) {
        if (!stop_latched) {
            stop_latched = true;
            stop_reason = reason;
        }
        if (jit->IsExecuting()) {
            jit->HaltExecution(hr);
        }
    }

    inline void latch_dabt(uint32_t va, uint32_t fsr) {
        dabt_latched = true;
        if (!stop_latched) {
            stop_latched = true;
            stop_reason = FUJI_DYN_STOP_FAULT_DABT;
            fault_addr = va;
            fault_status = fsr;
        }
        if (jit->IsExecuting()) {
            jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
        }
    }

    /* ---- Translation-time hooks ---- */

    bool PreCodeReadHook(bool is_thumb, Dynarmic::A32::VAddr pc, Dynarmic::A32::IREmitter& ir) override {
        compiled_vpages.mark(pc >> 12);
        if (engine->has_tracepoints && !(bypass_tp_once && pc == bypass_tp_pc) && engine->tracepoints.count(pc) != 0) {
            ir.SetTerm(Dynarmic::IR::Term::Interpret(ir.current_location));
            return false;
        }
        /* With conf.enable_system_mode = true, A32 privileged instructions (CPS, MSR/MRS CPSR/SPSR,
         * S=1 Rd=15 eret, LDM_eret, VMSR/VMRS CP10) are compiled natively in x64 JIT, while SRS/RFE/
         * LDM_usr/STM_usr automatically emit InterpretThisInstruction() in Dynarmic's A32 frontend.
         * Only Thumb privileged instructions still require translation-time interception. */
        if (is_thumb) {
            if (engine->trap_thumb) {
                return true; /* Let TranslateThumb emit architectural UNDEF with exact PC/stop_insn */
            }
            auto maybe_hw1 = peek_code_u16(pc);
            if (maybe_hw1.has_value()) {
                uint16_t hw1 = *maybe_hw1;
                uint16_t hw2 = 0;
                if ((hw1 >> 11) >= 0x1Du) {
                    auto maybe_hw2 = peek_code_u16(pc + 2u);
                    if (maybe_hw2.has_value()) hw2 = *maybe_hw2;
                }
                if (thumb_needs_privileged_fallback(hw1, hw2)) {
                    ir.SetTerm(Dynarmic::IR::Term::Interpret(ir.current_location));
                    return false;
                }
            }
        }
        return true;
    }

    std::optional<std::uint32_t> peek_code_u32(uint32_t va) {
        auto tr = mmu.translate(engine->bus, cp15, va, FUJI_DYN_PERM_EXEC, is_user_mode(), true);
        if (!tr.ok || !tr.is_ram) return std::nullopt;
        if (!tr.is_global) {
            has_non_global_pages = true;
            has_non_global_code_pages = true;
        }
        uint32_t word = 0;
        if (tr.host_page_ptr != nullptr && (va & 0xFFFu) <= 4092u) {
            std::memcpy(&word, tr.host_page_ptr + (va & 0xFFFu), 4u);
            return word;
        }
        if (engine->bus.read_phys_u32(tr.phys_addr, word)) return word;
        return std::nullopt;
    }

    std::optional<std::uint16_t> peek_code_u16(uint32_t va) {
        auto tr = mmu.translate(engine->bus, cp15, va, FUJI_DYN_PERM_EXEC, is_user_mode(), true);
        if (!tr.ok || !tr.is_ram) return std::nullopt;
        if (!tr.is_global) {
            has_non_global_pages = true;
            has_non_global_code_pages = true;
        }
        uint16_t hw = 0;
        if (tr.host_page_ptr != nullptr && (va & 0xFFFu) <= 4094u) {
            std::memcpy(&hw, tr.host_page_ptr + (va & 0xFFFu), 2u);
            return hw;
        }
        if (engine->bus.mem_read(tr.phys_addr, &hw, 2u) == 0) return hw;
        return std::nullopt;
    }

    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A32::VAddr vaddr) override {
        const uint32_t vp = vaddr >> 12;
        compiled_vpages.mark(vp);
        const bool usr = is_user_mode();
        auto tr = mmu.translate(engine->bus, cp15, vaddr, FUJI_DYN_PERM_EXEC, usr, true);
        if (!tr.ok || !tr.is_ram) {
            last_pabt_fsr = tr.ok ? cp15.ext_abort_fault_fsr(false) : tr.fault_status;
            return std::nullopt;
        }
        engine->exec_vpages.mark(vp);
        if (!tr.is_global) {
            has_non_global_pages = true;
            record_ng_code_vpage(vp, tr.phys_addr >> 12, cp15.current_asid(), usr ? 1u : 0u);
        }
        if (tr.phys_addr < 0x100000000ull) {
            const uint32_t pa32 = static_cast<uint32_t>(tr.phys_addr);
            const uint32_t ppage = pa32 >> 12;
            const uint32_t ep = engine->phys_exec_epoch.load(std::memory_order_acquire);
            if (alias_cache_epoch != ep) [[unlikely]] {
                alias_cache.fill(AliasCacheSlot{});
                alias_cache_epoch = ep;
            }
            AliasCacheSlot& slot = alias_cache[(ppage ^ vp) & (ALIAS_CACHE_SIZE - 1u)];
            if (slot.ppage != ppage || slot.vpage != vp) [[unlikely]] {
                engine->record_phys_exec_alias(ppage, vp);
                slot.ppage = ppage;
                slot.vpage = vp;
            }
            engine->exec_ppages.mark(ppage);
            engine->fetched_words.record(pa32);
            if (!engine->is_code_page(ppage) ||
                engine->code_pages_rewatch.has_and_clear_range(ppage << 12, 4096u) ||
                !mmu.is_watched_code_page(ppage)) {
                if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
                    bool newly_armed = false;
                    {
                        std::lock_guard<std::mutex> lk(engine->meta_lock);
                        const bool marked_bm = engine->mark_code_page(pa32);
                        newly_armed = marked_bm || !mmu.is_watched_code_page(ppage);
                        if (newly_armed) {
                            engine->fastmem.protect_page_ro_all(ppage, pa32 == vaddr);
                            for (auto& cc : engine->cores) {
                                if (cc && cc.get() != this) {
                                    if (std::find(cc->pending_watch_pages.begin(), cc->pending_watch_pages.end(), ppage) ==
                                        cc->pending_watch_pages.end()) {
                                        cc->pending_watch_pages.push_back(ppage);
                                    }
                                    cc->pending_xcore_ops.fetch_or(XCORE_CODE_WATCH_SYNC, std::memory_order_release);
                                }
                            }
                        }
                    }
                    if (newly_armed) {
                        mmu.watch_code_page(ppage);
                        if (engine->num_cores > 1u) {
                            engine->broadcast_xcore_op_mt(core_id, XCORE_CODE_WATCH_SYNC);
                        }
                    }
                } else {
                    const bool marked_bm = engine->mark_code_page(pa32);
                    if (marked_bm || !mmu.is_watched_code_page(ppage)) {
                        for (auto& cc : engine->cores) {
                            if (cc) cc->mmu.watch_code_page(ppage);
                        }
                        engine->fastmem.protect_page_ro_all(ppage, pa32 == vaddr);
                    }
                }
            }
        }
        if ((cp15.sctlr & 1u) != 0u) {
            ++run_translated_fetches;
        }
        uint32_t word = 0;
        if (tr.host_page_ptr != nullptr && (vaddr & 0xFFFu) <= 4092u) {
            std::memcpy(&word, tr.host_page_ptr + (vaddr & 0xFFFu), 4u);
            return word;
        }
        if (engine->bus.read_phys_u32(tr.phys_addr, word)) return word;
        last_pabt_fsr = cp15.ext_abort_fault_fsr(false);
        return std::nullopt;
    }

    /* ---- Data memory callbacks ---- */

    struct MtLockInactiveGuard {
        CoreState* self;
        uint32_t prev_active;
        explicit MtLockInactiveGuard(CoreState* c, bool active_mt)
            : self(active_mt ? c : nullptr),
              prev_active(active_mt ? c->mt_core_active.exchange(0u, std::memory_order_acq_rel) : 0u) {}
        ~MtLockInactiveGuard() {
            if (self) {
                self->restore_mt_active_and_drain(prev_active);
            }
        }
    };

    template <typename T>
    inline T dispatch_mmio_read(uint32_t va, uint32_t phys_addr) {
        constexpr uint32_t sz = sizeof(T);
        const bool mt = engine->mt_epoch_active.load(std::memory_order_acquire);
        /* 1. Native C++ GICv2 fastpath (GICC_IAR/HPPIR/CTLR/PMR/BPR, GICD_IPRIORITYR/TYPER/bitmaps):
         *    Pre-filter by GICD/GICC 4 KiB pages so non-GIC accesses NEVER touch gic_lock in SMP-MT! */
        if constexpr (sz <= 4u) {
            if (engine->is_gic_addr(phys_addr)) {
                uint32_t gic_val = 0u;
                bool gic_hit = false;
                bool other_woken = false;
                uint32_t woken_mask = 0u;
                if (mt) {
                    MtLockInactiveGuard inact(this, true);
                    std::lock_guard<std::mutex> lk(engine->gic_lock);
                    gic_hit = engine->try_gic_v3_read(core_id, phys_addr, sz, gic_val);
                    if (gic_hit) {
                        other_woken = sync_gic_irq_pending_all_locked(woken_mask);
                    }
                } else {
                    gic_hit = engine->try_gic_v3_read(core_id, phys_addr, sz, gic_val);
                    if (gic_hit) {
                        other_woken = sync_gic_irq_pending_all_locked(woken_mask);
                    }
                }
                if (gic_hit) {
                    ++run_ro_mmio_fast_hits;
                    ++run_fast_mmio_hits;
                    if (mt && other_woken) {
                        notify_mt_irq_targets(woken_mask);
                    }
                    if (load_irq_pending() != 0u && (jit->Cpsr() & CPSR_I_BIT) == 0u) {
                        latch_stop(FUJI_DYN_STOP_IRQ);
                    } else if (!mt && other_woken) {
                        latch_stop(FUJI_DYN_STOP_MMIO_HALT);
                    }
                    return static_cast<T>(gic_val);
                }
            }
        }
        /* 2. Generic declarative live MMIO read-mirror bank (1/2/4-byte exact width, 100% lock-free,
         *    ZERO mutex locks, ZERO JVM upcalls, ZERO owner-thread proxy round-trips under 4-core SMP-MT!) */
        if constexpr (sz <= 4u) {
            uint32_t mirror_val = 0u;
            bool needs_tick_flush = false;
            if (engine->try_read_mmio_mirror(phys_addr, sz, mirror_val, run_timed_mirror_polls, needs_tick_flush, this)) {
                ++run_ro_mmio_fast_hits;
                ++run_fast_mmio_hits;
                if (needs_tick_flush && !stop_latched && jit->IsExecuting()) {
                    jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
                }
                return static_cast<T>(mirror_val);
            }
            /* 2.2 Lock-free page-indexed MMIO shadow fastpath (per-register read-valid bitmap) */
            if (engine->try_read_mmio_shadow_page(phys_addr, sz, mirror_val)) {
                ++run_ro_mmio_fast_hits;
                ++run_fast_mmio_hits;
                return static_cast<T>(mirror_val);
            }
        }
        /* 2.3 QSPI/ROM Read-Only Aperture fastpath (e.g. 0xFFFD8000, lock-free 1/2/4/8B read) */
        {
            T ap_val = 0;
            if (engine->try_read_ro_aperture<T>(phys_addr, ap_val)) {
                ++run_ro_mmio_fast_hits;
                ++run_fast_mmio_hits;
                return ap_val;
            }
        }
        /* 2.5 Fast contiguous read-only MMIO range hit (supports 1/2/4/8-byte reads, ZERO upcalls / ZERO halts)
         *     Pre-filtered by atomic bounding box so out-of-range reads never touch ro_mmio_lock. */
        if (engine->may_hit_ro_range(phys_addr, sz)) {
            T range_val = 0;
            bool range_hit = false;
            if (mt) {
                std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
                range_hit = engine->try_read_ro_range<T>(phys_addr, range_val);
            } else {
                range_hit = engine->try_read_ro_range<T>(phys_addr, range_val);
            }
            if (range_hit) {
                ++run_ro_mmio_fast_hits;
                ++run_fast_mmio_hits;
                return range_val;
            }
        }
        /* 3. Split 64-bit LDRD/VLDM MMIO reads into two aligned 32-bit accesses via dynarmic::a32_sys */
        if constexpr (sz == 8u) {
            return static_cast<T>(MmioWidthSplitter::read64(
                va,
                [this](uint32_t a) { return mem_read_impl<uint32_t>(a); },
                dabt_latched,
                mt ? nullptr : &engine->mmio_stats));
        }
        if constexpr (sz == 4u) {
            uint32_t fast_val = 0u;
            bool needs_tick_flush = false;
            if (engine->is_timer_addr(phys_addr)) {
                const uint64_t now_vtick = engine->live_vtick(this);
                bool timer_hit = false;
                if (mt) {
                    MtLockInactiveGuard inact(this, true);
                    std::lock_guard<std::mutex> lk(engine->timer_lock);
                    timer_hit = engine->shared_timer_shadow != nullptr
                        ? engine->try_read_shared_timer32(phys_addr, now_vtick, fast_val, needs_tick_flush)
                        : engine->timer_bank.try_read32(phys_addr, now_vtick, fast_val, needs_tick_flush);
                } else {
                    timer_hit = engine->shared_timer_shadow != nullptr
                        ? engine->try_read_shared_timer32(phys_addr, now_vtick, fast_val, needs_tick_flush)
                        : engine->timer_bank.try_read32(phys_addr, now_vtick, fast_val, needs_tick_flush);
                }
                if (timer_hit) {
                    ++run_timer_fast_hits;
                    ++run_fast_mmio_hits;
                    if (needs_tick_flush && !stop_latched && jit->IsExecuting()) {
                        jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
                    }
                    return static_cast<T>(fast_val);
                }
            }
            if (engine->ro_mmio_nonempty.load(std::memory_order_relaxed)) {
                bool ro_hit = false;
                if (mt) {
                    std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
                    ro_hit = engine->ro_mmio.lookup(phys_addr, fast_val);
                } else {
                    ro_hit = engine->ro_mmio.lookup(phys_addr, fast_val);
                }
                if (ro_hit) {
                    ++run_ro_mmio_fast_hits;
                    ++run_fast_mmio_hits;
                    return static_cast<T>(fast_val);
                }
            }
        }
        T result = 0;
        if (engine->mmio_read_cb) {
            if (mt) {
                engine->core_mmio_ema[core_id].rate.fetch_add(1u, std::memory_order_relaxed);
            }
            if (mt && core_id != engine->mt_owner_core) {
                if (engine->mt_diag_enabled) engine->mt_diag.worker_mmio_r.fetch_add(1u, std::memory_order_relaxed);
                /* Proxy non-fastpath MMIO read strictly onto owner thread (emulation-owner) */
                const uint64_t r = engine->submit_worker_mmio_request(
                    core_id, false, phys_addr, sz, 0u, jit->Regs()[15], jit->Cpsr());
                result = static_cast<T>(r);
                if (engine->host_halt_requested.load(std::memory_order_acquire)) {
                    latch_stop(FUJI_DYN_STOP_MMIO_HALT);
                } else if (load_irq_pending() != 0u && (jit->Cpsr() & CPSR_I_BIT) == 0u) {
                    latch_stop(FUJI_DYN_STOP_IRQ);
                }
            } else if (mt) {
                if (engine->mt_diag_enabled) engine->mt_diag.core0_mmio_r.fetch_add(1u, std::memory_order_relaxed);
                engine->drain_worker_mmio_requests();
                engine->active_core.store(core_id, std::memory_order_release);
                engine->bump_stat(engine->mmio_stats.upcall_reads);
                publish_live_state();
                uint32_t woken_mask = 0u;
                bool any_woken = false;
                {
                    MtLockInactiveGuard inact(this, true);
                    std::lock_guard<std::mutex> gic_lk(engine->gic_lock);
                    std::unique_lock<std::mutex> timer_lk(engine->timer_lock, std::defer_lock);
                    if (engine->is_timer_addr(phys_addr)) timer_lk.lock();
                    engine->mt_owner_in_mmio_cb = true;
                    in_mmio_callback = true;
                    uint64_t r = engine->mmio_read_cb(engine->mmio_user, phys_addr, sz);
                    in_mmio_callback = false;
                    engine->mt_owner_in_mmio_cb = false;
                    result = static_cast<T>(r);
                    any_woken = sync_gic_irq_pending_all_locked(woken_mask);
                }
                if (any_woken) {
                    notify_mt_irq_targets(woken_mask);
                }
                if (engine->host_halt_requested.load(std::memory_order_acquire)) {
                    latch_stop(FUJI_DYN_STOP_MMIO_HALT);
                }
            } else {
                engine->bump_stat(engine->mmio_stats.upcall_reads);
                publish_live_state();
                in_mmio_callback = true;
                uint64_t r = engine->mmio_read_cb(engine->mmio_user, phys_addr, sz);
                in_mmio_callback = false;
                result = static_cast<T>(r);
                if (sync_gic_irq_pending_all()) {
                    latch_stop(FUJI_DYN_STOP_MMIO_HALT);
                }
            }
        }
        if (!stop_latched && ((++run_mmio_read_upcalls) & 15u) == 0u && jit->IsExecuting()) {
            if (engine->mt_diag_enabled) engine->mt_diag.userdef2_r_halts.fetch_add(1u, std::memory_order_relaxed);
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
        }
        return result;
    }

    template <typename T>
    inline void dispatch_mmio_write(uint32_t va, uint32_t phys_addr, T val) {
        constexpr uint32_t sz = sizeof(T);
        const bool mt = engine->mt_epoch_active.load(std::memory_order_acquire);
        /* 1. Native C++ GICv2 V3 write fastpath (GICC_EOIR/CTLR/PMR/BPR, GICD_IPRIORITYR,
         *    GICD_SGIR 0xF00, GICD_CPENDSGIR 0xF10..0xF1C): pre-filtered by GICD/GICC pages! */
        if constexpr (sz <= 4u) {
            if (engine->is_gic_addr(phys_addr)) {
                bool gic_hit = false;
                bool other_woken = false;
                uint32_t woken_mask = 0u;
                if (mt) {
                    MtLockInactiveGuard inact(this, true);
                    std::lock_guard<std::mutex> lk(engine->gic_lock);
                    gic_hit = engine->try_gic_v3_write(core_id, phys_addr, sz, static_cast<uint32_t>(val));
                    if (gic_hit) {
                        other_woken = sync_gic_irq_pending_all_locked(woken_mask);
                    }
                } else {
                    gic_hit = engine->try_gic_v3_write(core_id, phys_addr, sz, static_cast<uint32_t>(val));
                    if (gic_hit) {
                        other_woken = sync_gic_irq_pending_all_locked(woken_mask);
                    }
                }
                if (gic_hit) {
                    ++run_ro_mmio_fast_hits;
                    ++run_fast_mmio_hits;
                    if (engine->ro_mmio_nonempty.load(std::memory_order_relaxed)) {
                        if (mt) {
                            std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
                            if (!engine->ro_mmio.empty()) {
                                engine->ro_mmio.remove(phys_addr & ~3u);
                                engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_relaxed);
                            }
                        } else if (!engine->ro_mmio.empty()) {
                            engine->ro_mmio.remove(phys_addr & ~3u);
                            engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_relaxed);
                        }
                    }
                    if (mt && other_woken) {
                        notify_mt_irq_targets(woken_mask);
                    }
                    if (load_irq_pending() != 0u && (jit->Cpsr() & CPSR_I_BIT) == 0u) {
                        latch_stop(FUJI_DYN_STOP_IRQ);
                    } else if (!mt && other_woken) {
                        latch_stop(FUJI_DYN_STOP_MMIO_HALT);
                    }
                    return;
                }
            }
        }
        /* 2. Split 64-bit STRD/VSTM MMIO writes into two aligned 32-bit accesses via dynarmic::a32_sys */
        if constexpr (sz == 8u) {
            MmioWidthSplitter::write64(
                va,
                static_cast<uint64_t>(val),
                [this](uint32_t a, uint32_t v) { mem_write_impl<uint32_t>(a, v); },
                dabt_latched,
                mt ? nullptr : &engine->mmio_stats);
            return;
        }
        /* 2.3 QSPI/ROM Read-Only Aperture write guard (drop or strict DABT trap) */
        {
            const uint32_t ap_act = engine->check_write_ro_aperture(phys_addr, sz);
            if (ap_act == 1u) {
                ++run_ro_mmio_fast_hits;
                ++run_fast_mmio_hits;
                return;
            }
            if (ap_act == 2u) {
                const uint32_t fsr = cp15.is_lpae()
                    ? ((1u << 11) | FAULT_LPAE_EAE_BIT | FAULT_LPAE_PERMISSION_BASE | 3u)
                    : ((1u << 11) | FAULT_PAGE_PERMISSION);
                latch_dabt(va, fsr);
                return;
            }
        }
        /* 2.4 Lock-free page-indexed MMIO shadow write guard (optional RO drop/trap; default upcalls to JVM) */
        if constexpr (sz <= 4u) {
            const uint32_t sh_act = engine->check_write_mmio_shadow_page(phys_addr, sz);
            if (sh_act == 1u) {
                ++run_ro_mmio_fast_hits;
                ++run_fast_mmio_hits;
                return;
            }
            if (sh_act == 2u) {
                const uint32_t fsr = cp15.is_lpae()
                    ? ((1u << 11) | FAULT_LPAE_EAE_BIT | FAULT_LPAE_PERMISSION_BASE | 3u)
                    : ((1u << 11) | FAULT_PAGE_PERMISSION);
                latch_dabt(va, fsr);
                return;
            }
        }
        /* 2.5 Generic declarative passive RW MMIO write-mirror (lock-free, ZERO JVM upcalls,
         *     ZERO Dynarmic exit, ZERO owner-thread proxy round-trips under 4-core SMP-MT!) */
        if constexpr (sz <= 4u) {
            if (engine->try_write_mmio_mirror(phys_addr, sz, static_cast<uint32_t>(val), this)) {
                ++run_ro_mmio_fast_hits;
                ++run_fast_mmio_hits;
                return;
            }
        }
        /* 2.6 Native C++ soc-timer aligned u32 write fastpath (mirrors TimerFactory.Timer.access) */
        if constexpr (sz == 4u) {
            if (engine->is_timer_addr(phys_addr) && engine->inline_timer_irq_active()) {
                const uint64_t now_vtick = engine->live_vtick(this);
                bool timer_hit = false;
                bool need_resched = false;
                uint64_t new_dl = std::numeric_limits<uint64_t>::max();
                if (mt) {
                    MtLockInactiveGuard inact(this, true);
                    std::lock_guard<std::mutex> lk(engine->timer_lock);
                    timer_hit = engine->try_write_shared_timer32(phys_addr, now_vtick, static_cast<uint32_t>(val), need_resched, new_dl);
                } else {
                    timer_hit = engine->try_write_shared_timer32(phys_addr, now_vtick, static_cast<uint32_t>(val), need_resched, new_dl);
                }
                if (timer_hit) {
                    ++run_timer_fast_hits;
                    ++run_fast_mmio_hits;
                    if (need_resched) {
                        const uint64_t end_vt = engine->active_epoch_end_vtick.load(std::memory_order_acquire);
                        const uint64_t horizon = (now_vtick <= std::numeric_limits<uint64_t>::max() - 256ull)
                            ? (now_vtick + 256ull)
                            : std::numeric_limits<uint64_t>::max();
                        if (new_dl <= horizon || new_dl < end_vt) {
                            if (mt) {
                                engine->request_mt_epoch_stop(core_id);
                            }
                            latch_stop(FUJI_DYN_STOP_QUANTUM);
                        }
                    }
                    return;
                }
            }
        }
        if (mt && engine->mmio_write_cb) {
            engine->core_mmio_ema[core_id].rate.fetch_add(1u, std::memory_order_relaxed);
        }
        if (mt && core_id != engine->mt_owner_core) {
            if (engine->mmio_write_cb) {
                if (engine->mt_diag_enabled) engine->mt_diag.worker_mmio_w.fetch_add(1u, std::memory_order_relaxed);
                /* Owner thread invalidates ro_mmio/ro_ranges and runs mmio_write_cb strictly on owner thread */
                (void)engine->submit_worker_mmio_request(
                    core_id, true, phys_addr, sz, static_cast<uint64_t>(val), jit->Regs()[15], jit->Cpsr());
                if (engine->host_halt_requested.load(std::memory_order_acquire)) {
                    latch_stop(FUJI_DYN_STOP_MMIO_HALT);
                } else if (load_irq_pending() != 0u && (jit->Cpsr() & CPSR_I_BIT) == 0u) {
                    latch_stop(FUJI_DYN_STOP_IRQ);
                }
            } else if (engine->ro_mmio_nonempty.load(std::memory_order_relaxed) ||
                       engine->may_hit_ro_range(phys_addr, sz)) {
                std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
                if (!engine->ro_mmio.empty()) {
                    engine->ro_mmio.remove(phys_addr & ~3u);
                    engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_relaxed);
                }
                if (engine->ro_range_count != 0u) engine->invalidate_ro_ranges_covering(phys_addr, sz);
            }
            if (!stop_latched && ((++run_mmio_write_upcalls) & 15u) == 0u && jit->IsExecuting()) {
                if (engine->mt_diag_enabled) engine->mt_diag.userdef2_w_halts.fetch_add(1u, std::memory_order_relaxed);
                jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
            }
            return;
        }
        /* Any MMIO write invalidates any cached RO-MMIO slot or RO range covering this word */
        if (engine->ro_mmio_nonempty.load(std::memory_order_relaxed) ||
            engine->may_hit_ro_range(phys_addr, sz)) {
            if (mt) {
                std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
                if (!engine->ro_mmio.empty()) {
                    engine->ro_mmio.remove(phys_addr & ~3u);
                    engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_relaxed);
                }
                if (engine->ro_range_count != 0u) engine->invalidate_ro_ranges_covering(phys_addr, sz);
            } else {
                if (!engine->ro_mmio.empty()) {
                    engine->ro_mmio.remove(phys_addr & ~3u);
                    engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_relaxed);
                }
                if (engine->ro_range_count != 0u) {
                    engine->invalidate_ro_ranges_covering(phys_addr, sz);
                }
            }
        }
        if (engine->mmio_write_cb) {
            if (mt) {
                if (engine->mt_diag_enabled) engine->mt_diag.core0_mmio_w.fetch_add(1u, std::memory_order_relaxed);
                engine->drain_worker_mmio_requests();
                engine->active_core.store(core_id, std::memory_order_release);
                engine->bump_stat(engine->mmio_stats.upcall_writes);
                publish_live_state();
                uint32_t woken_mask = 0u;
                bool any_woken = false;
                {
                    MtLockInactiveGuard inact(this, true);
                    std::lock_guard<std::mutex> gic_lk(engine->gic_lock);
                    std::unique_lock<std::mutex> timer_lk(engine->timer_lock, std::defer_lock);
                    if (engine->is_timer_addr(phys_addr)) timer_lk.lock();
                    engine->mt_owner_in_mmio_cb = true;
                    in_mmio_callback = true;
                    engine->mmio_write_cb(engine->mmio_user, phys_addr, sz, static_cast<uint64_t>(val));
                    in_mmio_callback = false;
                    engine->mt_owner_in_mmio_cb = false;
                    any_woken = sync_gic_irq_pending_all_locked(woken_mask);
                }
                if (any_woken) {
                    notify_mt_irq_targets(woken_mask);
                }
                if (engine->host_halt_requested.load(std::memory_order_acquire)) {
                    latch_stop(FUJI_DYN_STOP_MMIO_HALT);
                }
            } else {
                engine->bump_stat(engine->mmio_stats.upcall_writes);
                publish_live_state();
                in_mmio_callback = true;
                engine->mmio_write_cb(engine->mmio_user, phys_addr, sz, static_cast<uint64_t>(val));
                in_mmio_callback = false;
                if (sync_gic_irq_pending_all()) {
                    latch_stop(FUJI_DYN_STOP_MMIO_HALT);
                }
            }
        }
        if (!stop_latched && ((++run_mmio_write_upcalls) & 15u) == 0u && jit->IsExecuting()) {
            if (engine->mt_diag_enabled) engine->mt_diag.userdef2_w_halts.fetch_add(1u, std::memory_order_relaxed);
            jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
        }
    }

    template <typename T>
    bool data_alignment_fault(uint32_t va, bool strict_align, uint32_t access) {
        if constexpr (sizeof(T) == 1) return false;
        if ((va & (sizeof(T) - 1u)) == 0u) return false;
        if (strict_align) return true;
        if constexpr (sizeof(T) == 8) {
            if ((va & 3u) != 0u) return true;
            // ARMv7-A A3.2.1: With SCTLR.A == 0, word-aligned (va & 7 == 4) 64-bit accesses
            // are allowed on Normal memory (both Cacheable and Non-Cacheable) and fault only
            // on Device or Strongly-Ordered memory.
            DeferXcoreWaitGuard defer_wait(this);
            const auto tr = mmu.translate(engine->bus, cp15, va, access, is_user_mode(), false);
            if (tr.ok && (tr.device_or_strongly_ordered || tr.is_mmio)) {
                return true;
            }
            if (((va & 0xFFFu) + sizeof(T)) > 4096u) {
                const auto tr2 = mmu.translate(engine->bus, cp15, va + 4u, access, is_user_mode(), false);
                if (tr2.ok && (tr2.device_or_strongly_ordered || tr2.is_mmio)) {
                    return true;
                }
            }
            return false;
        }
        return false;
    }

    template <typename T>
    T mem_read_impl(uint32_t va, bool force_user = false) {
        if (dabt_latched) return 0;
        /* Dynarmic holds ExclusiveMonitor::lock across MemoryRead* during LDREX fastmem fallbacks;
         * defer any peer spin-wait until block exit so peer LDREX/STREX SpinLocks cannot deadlock. */
        DeferXcoreWaitGuard defer_wait(this);
        constexpr uint32_t sz = sizeof(T);
        const bool strict_align = (cp15.sctlr & 2u) != 0u;
        if (data_alignment_fault<T>(va, strict_align, FUJI_DYN_PERM_READ)) [[unlikely]] {
            latch_dabt(va, cp15.alignment_fault_fsr(false));
            return 0;
        }
        if (sz > 1u && ((va & 0xFFFu) + sz) > 4096u) {
            uint8_t buf[8]{};
            for (uint32_t i = 0; i < sz; ++i) {
                buf[i] = mem_read_impl<uint8_t>(va + i, force_user);
                if (dabt_latched) return 0;
            }
            T val = 0;
            std::memcpy(&val, buf, sz);
            return val;
        }

        const bool usr = force_user || is_user_mode();
        uint32_t fast_mmio_pa = 0u;
        if (mmu.try_translate_identity_mmio(engine->bus, cp15, va, FUJI_DYN_PERM_READ, usr, fast_mmio_pa)) {
            return dispatch_mmio_read<T>(va, fast_mmio_pa);
        }

        auto tr = mmu.translate(engine->bus, cp15, va, FUJI_DYN_PERM_READ, usr, !strict_align);
        if (!tr.ok) {
            latch_dabt(va, tr.fault_status);
            return 0;
        }
        if (!tr.is_global) has_non_global_pages = true;
        if (tr.is_ram) {
            T val = 0;
            if (tr.host_page_ptr != nullptr) {
                std::memcpy(&val, tr.host_page_ptr + (va & 0xFFFu), sz);
                return val;
            }
            if (engine->bus.mem_read(tr.phys_addr, &val, sz) == 0) return val;
            latch_dabt(va, cp15.ext_abort_fault_fsr(false));
            return 0;
        }
        if (tr.is_mmio) {
            return dispatch_mmio_read<T>(va, static_cast<uint32_t>(tr.phys_addr));
        }
        latch_dabt(va, cp15.ext_abort_fault_fsr(false));
        return 0;
    }

    void handle_watched_pt_write(uint64_t phys_addr, uint32_t sz, uint64_t old_pt_word, uint64_t new_pt_word) {
        mmu.flush_tlb_preserving_pt_watch();
        auto has_exec_v = [&](uint32_t va_base, uint32_t span) {
            return engine->exec_vpages.has_range(va_base, span);
        };
        auto has_and_clear_exec = [&](uint32_t va_base, uint32_t span) {
            return engine->exec_vpages.has_and_clear_range(va_base, span);
        };
        auto has_code_p = [&](uint32_t pa_base, uint32_t span) {
            return engine->exec_ppages.has_range(pa_base, span);
        };
        FujiFastmemArena::TargetedInvalList targeted_inval;
        FujiFastmemArena::NewPtPagesList newly_linked_pt_pages;
        std::atomic<uint8_t>* shared_pt_state = engine->shared_pt_watch_state
            ? engine->shared_pt_watch_state->data()
            : nullptr;
        bool touches_code = false;
        if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(engine->meta_lock);
            touches_code = engine->fastmem.on_pt_write_o1(
                core_id, phys_addr, sz, old_pt_word, new_pt_word, cp15,
                engine->bus, has_exec_v, has_and_clear_exec, has_code_p,
                targeted_inval, newly_linked_pt_pages, shared_pt_state);
        } else {
            touches_code = engine->fastmem.on_pt_write_o1(
                core_id, phys_addr, sz, old_pt_word, new_pt_word, cp15,
                engine->bus, has_exec_v, has_and_clear_exec, has_code_p,
                targeted_inval, newly_linked_pt_pages, shared_pt_state);
        }
        for (uint32_t idx = 0u; idx < newly_linked_pt_pages.count; ++idx) {
            mmu.watch_pt_page_64(newly_linked_pt_pages.pages[idx]);
        }
        for (uint64_t extra_pp : newly_linked_pt_pages.overflow) {
            mmu.watch_pt_page_64(extra_pp);
        }
        if (targeted_inval.count > 0u) {
            for (uint32_t idx = 0u; idx < targeted_inval.count; ++idx) {
                request_jit_inval(targeted_inval.items[idx].va, targeted_inval.items[idx].size);
            }
            if (engine->num_cores > 1u) {
                if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
                    engine->broadcast_xcore_ranges_inval_mt(
                        core_id, targeted_inval.items.data(), targeted_inval.count, 0u);
                } else {
                    for (auto& cc : engine->cores) {
                        if (cc && cc.get() != this) {
                            for (uint32_t idx = 0u; idx < targeted_inval.count; ++idx) {
                                cc->request_jit_inval(targeted_inval.items[idx].va, targeted_inval.items[idx].size);
                            }
                        }
                    }
                }
            }
        }
        if (touches_code) {
            engine->fastmem.jit_stats.pt_write_code_dirty_total.fetch_add(1u, std::memory_order_relaxed);
            engine->fastmem.jit_stats.last_dirty_cause.store(1u, std::memory_order_relaxed);
            engine->mark_smc_dirty_global();
        }
    }

    template <typename T>
    void mem_write_impl(uint32_t va, T val, bool force_user = false) {
        if (dabt_latched) return;
        constexpr uint32_t sz = sizeof(T);
        const bool strict_align = (cp15.sctlr & 2u) != 0u;
        if (data_alignment_fault<T>(va, strict_align, FUJI_DYN_PERM_WRITE)) [[unlikely]] {
            latch_dabt(va, cp15.alignment_fault_fsr(true));
            return;
        }
        if (sz > 1u && ((va & 0xFFFu) + sz) > 4096u) {
            uint8_t buf[8]{};
            std::memcpy(buf, &val, sz);
            for (uint32_t i = 0; i < sz; ++i) {
                mem_write_impl<uint8_t>(va + i, buf[i], force_user);
                if (dabt_latched) return;
            }
            return;
        }

        const bool usr = force_user || is_user_mode();
        uint32_t fast_mmio_pa = 0u;
        if (mmu.try_translate_identity_mmio(engine->bus, cp15, va, FUJI_DYN_PERM_WRITE, usr, fast_mmio_pa)) {
            dispatch_mmio_write<T>(va, fast_mmio_pa, val);
            return;
        }

        auto tr = mmu.translate(engine->bus, cp15, va, FUJI_DYN_PERM_WRITE, usr, !strict_align);
        if (!tr.ok) {
            latch_dabt(va, tr.fault_status);
            return;
        }
        if (!tr.is_global) has_non_global_pages = true;
        if (tr.is_ram) {
            const bool is_low32 = tr.phys_addr < 0x100000000ull;
            uint64_t old_pt_word = 0ull;
            bool have_old_pt_word = false;
            const uint64_t wr_ppage64 = tr.phys_addr >> 12;
            const bool watched_pt = mmu.is_globally_watched_pt_page_64(wr_ppage64) ||
                engine->fastmem.is_any_core_watched_pt_page(wr_ppage64);
            if (watched_pt && is_low32) {
                mmu.unpublish_phys_page(static_cast<uint32_t>(wr_ppage64));
            }
            if (tr.host_page_ptr != nullptr) {
                if (is_low32 && !engine->fastmem.dual_view &&
                    engine->fastmem.is_page_protected(core_id, static_cast<uint32_t>(tr.phys_addr >> 12))) {
                    engine->fastmem.ensure_host_rw_range(static_cast<uint32_t>(tr.phys_addr), sz);
                }
                auto* ptr = tr.host_page_ptr + (va & 0xFFFu);
                bool stored = false;
                if constexpr (sizeof(T) == sizeof(uint32_t)) {
                    if (watched_pt && engine->fastmem.dual_view &&
                        (reinterpret_cast<uintptr_t>(ptr) % std::atomic_ref<uint32_t>::required_alignment) == 0) {
                        std::atomic_ref<uint32_t> word(*reinterpret_cast<uint32_t*>(ptr));
                        uint32_t expected = static_cast<uint32_t>(val);
                        if (word.compare_exchange_strong(
                                expected, static_cast<uint32_t>(val),
                                std::memory_order_acq_rel, std::memory_order_acquire)) {
                            return;
                        }
                        if (cp15.is_lpae()) {
                            (void)engine->bus.read_phys_u64(tr.phys_addr & ~7ull, old_pt_word);
                        } else {
                            old_pt_word = expected;
                        }
                        have_old_pt_word = true;
                        word.store(static_cast<uint32_t>(val), std::memory_order_release);
                        stored = true;
                    }
                } else if constexpr (sizeof(T) == sizeof(uint64_t)) {
                    if (watched_pt && engine->fastmem.dual_view &&
                        (reinterpret_cast<uintptr_t>(ptr) % std::atomic_ref<uint64_t>::required_alignment) == 0) {
                        std::atomic_ref<uint64_t> word(*reinterpret_cast<uint64_t*>(ptr));
                        uint64_t expected = static_cast<uint64_t>(val);
                        if (word.compare_exchange_strong(
                                expected, static_cast<uint64_t>(val),
                                std::memory_order_acq_rel, std::memory_order_acquire)) {
                            return;
                        }
                        old_pt_word = expected;
                        have_old_pt_word = true;
                        word.store(static_cast<uint64_t>(val), std::memory_order_release);
                        stored = true;
                    }
                }
                if (!stored) {
                    if (watched_pt && !have_old_pt_word) {
                        if (cp15.is_lpae()) {
                            (void)engine->bus.read_phys_u64(tr.phys_addr & ~7ull, old_pt_word);
                        } else {
                            uint32_t tmp32 = 0u;
                            (void)engine->bus.read_phys_u32(tr.phys_addr & ~3ull, tmp32);
                            old_pt_word = tmp32;
                        }
                        have_old_pt_word = true;
                    }
                    std::memcpy(ptr, &val, sz);
                }
            } else {
                if (watched_pt) {
                    if (cp15.is_lpae()) {
                        (void)engine->bus.read_phys_u64(tr.phys_addr & ~7ull, old_pt_word);
                    } else {
                        uint32_t tmp32 = 0u;
                        (void)engine->bus.read_phys_u32(tr.phys_addr & ~3ull, tmp32);
                        old_pt_word = tmp32;
                    }
                    have_old_pt_word = true;
                }
                if (engine->bus.mem_write(tr.phys_addr, &val, sz) != 0) {
                    latch_dabt(va, cp15.ext_abort_fault_fsr(true));
                    return;
                }
            }
            if (watched_pt) {
                uint64_t new_pt_word = static_cast<uint64_t>(val);
                if (cp15.is_lpae() && sz < 8u) {
                    (void)engine->bus.read_phys_u64(tr.phys_addr & ~7ull, new_pt_word);
                }
                if (!have_old_pt_word || old_pt_word != new_pt_word) {
                    handle_watched_pt_write(tr.phys_addr, sz, old_pt_word, new_pt_word);
                }
            }
            if (is_low32) {
                const uint32_t pa32 = static_cast<uint32_t>(tr.phys_addr);
                const uint32_t ppage = pa32 >> 12;
                if (engine->write_overlaps_code(pa32, sz)) {
                    engine->mark_smc_dirty_page(ppage);
                    mmu.unwatch_code_page(ppage);
                    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
                        engine->code_pages_rewatch.mark(ppage);
                    } else {
                        for (auto& cc : engine->cores) {
                            if (cc && cc.get() != this) cc->mmu.unwatch_code_page(ppage);
                        }
                    }
                }
            }
            return;
        }
        if (tr.is_mmio) {
            dispatch_mmio_write<T>(va, static_cast<uint32_t>(tr.phys_addr), val);
            return;
        }
        latch_dabt(va, cp15.ext_abort_fault_fsr(true));
    }

    template <typename T>
    bool mem_write_exclusive_impl(uint32_t va, T val, T expected) {
        if (dabt_latched) return false;
        /* MemoryWriteExclusive* always executes while ExclusiveMonitor::lock is held. */
        DeferXcoreWaitGuard defer_wait(this);
        constexpr uint32_t sz = sizeof(T);
        const bool strict_align = (cp15.sctlr & 2u) != 0u;
        if constexpr (sz == 8u) {
            /* ARMv7-A A3.2.1: 64-bit exclusive store (STREXD) unconditionally requires
             * 8-byte alignment even when SCTLR.A == 0. */
            if ((va & 7u) != 0u) [[unlikely]] {
                latch_dabt(va, cp15.alignment_fault_fsr(true));
                return false;
            }
        } else if constexpr (sz > 1u) {
            if (strict_align && (va & (sz - 1u)) != 0u) [[unlikely]] {
                latch_dabt(va, cp15.alignment_fault_fsr(true));
                return false;
            }
        }
        auto tr = mmu.translate(engine->bus, cp15, va, FUJI_DYN_PERM_WRITE, is_user_mode(), !strict_align);
        if (!tr.ok || !tr.is_ram) {
            if (!tr.ok) latch_dabt(va, tr.fault_status);
            return false;
        }
        uint8_t* ptr = nullptr;
        if (tr.host_page_ptr != nullptr && ((va & 0xFFFu) + sz) <= 4096u) {
            ptr = tr.host_page_ptr + (va & 0xFFFu);
        } else {
            const auto* ram = engine->bus.find_ram(tr.phys_addr, sz);
            if (!ram) return false;
            ptr = ram->ptr + (tr.phys_addr - ram->base);
        }
        const bool is_low32 = tr.phys_addr < 0x100000000ull;
        if (is_low32 && !engine->fastmem.dual_view &&
            engine->fastmem.is_page_protected(core_id, static_cast<uint32_t>(tr.phys_addr >> 12))) {
            engine->fastmem.ensure_host_rw_range(static_cast<uint32_t>(tr.phys_addr), sz);
        }
        if ((reinterpret_cast<uintptr_t>(ptr) & (alignof(T) - 1u)) == 0u) [[likely]] {
            T cur = expected;
            if (!std::atomic_ref<T>(*reinterpret_cast<T*>(ptr))
                     .compare_exchange_strong(cur, val, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return false;
            }
        } else {
            T current = 0;
            std::memcpy(&current, ptr, sz);
            if (current != expected) {
                return false;
            }
            std::memcpy(ptr, &val, sz);
        }
        const uint64_t wr_ppage64 = tr.phys_addr >> 12;
        if (mmu.is_globally_watched_pt_page_64(wr_ppage64) || engine->fastmem.is_any_core_watched_pt_page(wr_ppage64)) {
            if (is_low32) {
                mmu.unpublish_phys_page(static_cast<uint32_t>(wr_ppage64));
            }
            uint64_t old_pt_word = static_cast<uint64_t>(expected);
            uint64_t new_pt_word = static_cast<uint64_t>(val);
            if (cp15.is_lpae() && sz < 8u) {
                (void)engine->bus.read_phys_u64(tr.phys_addr & ~7ull, new_pt_word);
                old_pt_word = new_pt_word;
                const uint32_t byte_off = static_cast<uint32_t>(tr.phys_addr & 7ull);
                std::memcpy(reinterpret_cast<uint8_t*>(&old_pt_word) + byte_off, &expected, sz);
            }
            handle_watched_pt_write(tr.phys_addr, sz, old_pt_word, new_pt_word);
        }
        if (is_low32) {
            const uint32_t pa32 = static_cast<uint32_t>(tr.phys_addr);
            const uint32_t ppage = pa32 >> 12;
            if (engine->write_overlaps_code(pa32, sz)) {
                engine->mark_smc_dirty_page(ppage);
                mmu.unwatch_code_page(ppage);
                if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
                    engine->code_pages_rewatch.mark(ppage);
                } else {
                    for (auto& cc : engine->cores) {
                        if (cc && cc.get() != this) cc->mmu.unwatch_code_page(ppage);
                    }
                }
            }
        }
        return true;
    }

    std::uint8_t  MemoryRead8(Dynarmic::A32::VAddr vaddr) override  { return mem_read_impl<uint8_t>(vaddr); }
    std::uint16_t MemoryRead16(Dynarmic::A32::VAddr vaddr) override { return mem_read_impl<uint16_t>(vaddr); }
    std::uint32_t MemoryRead32(Dynarmic::A32::VAddr vaddr) override { return mem_read_impl<uint32_t>(vaddr); }
    std::uint64_t MemoryRead64(Dynarmic::A32::VAddr vaddr) override { return mem_read_impl<uint64_t>(vaddr); }

    void MemoryWrite8(Dynarmic::A32::VAddr vaddr, std::uint8_t value) override   { mem_write_impl<uint8_t>(vaddr, value); }
    void MemoryWrite16(Dynarmic::A32::VAddr vaddr, std::uint16_t value) override { mem_write_impl<uint16_t>(vaddr, value); }
    void MemoryWrite32(Dynarmic::A32::VAddr vaddr, std::uint32_t value) override { mem_write_impl<uint32_t>(vaddr, value); }
    void MemoryWrite64(Dynarmic::A32::VAddr vaddr, std::uint64_t value) override { mem_write_impl<uint64_t>(vaddr, value); }

    bool MemoryWriteExclusive8(Dynarmic::A32::VAddr vaddr, std::uint8_t value, std::uint8_t expected) override {
        return mem_write_exclusive_impl<uint8_t>(vaddr, value, expected);
    }
    bool MemoryWriteExclusive16(Dynarmic::A32::VAddr vaddr, std::uint16_t value, std::uint16_t expected) override {
        return mem_write_exclusive_impl<uint16_t>(vaddr, value, expected);
    }
    bool MemoryWriteExclusive32(Dynarmic::A32::VAddr vaddr, std::uint32_t value, std::uint32_t expected) override {
        return mem_write_exclusive_impl<uint32_t>(vaddr, value, expected);
    }
    bool MemoryWriteExclusive64(Dynarmic::A32::VAddr vaddr, std::uint64_t value, std::uint64_t expected) override {
        return mem_write_exclusive_impl<uint64_t>(vaddr, value, expected);
    }

    /* ---- Privileged instruction & tracepoint fallback ---- */

    void InterpreterFallback(Dynarmic::A32::VAddr pc, size_t num_instructions) override {
        for (size_t step = 0; step < num_instructions && !stop_latched && deferred_xcore_wait_mask == 0u; ++step) {
            const uint32_t cur_pc = (step == 0) ? pc : jit->Regs()[15];
            if (engine->has_tracepoints && !(bypass_tp_once && cur_pc == bypass_tp_pc) && engine->tracepoints.count(cur_pc) != 0) {
                jit->Regs()[15] = cur_pc;
                resume_from_tracepoint = true;
                resume_tp_pc = cur_pc;
                latch_stop(FUJI_DYN_STOP_TRACEPOINT);
                return;
            }

            uint32_t cpsr = jit->Cpsr();
            const bool was_irq_masked = (cpsr & CPSR_I_BIT) != 0u;
            const bool was_user = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
            const bool is_thumb = (cpsr & CPSR_T_BIT) != 0u;

            bool handled = false;
            bool mode_changed = false;
            bool faulted = false;
            uint32_t raw_insn = 0;

            if (!is_thumb) {
                auto maybe_w = peek_code_u32(cur_pc);
                if (!maybe_w.has_value()) {
                    fault_addr = cur_pc;
                    fault_status = last_pabt_fsr ? last_pabt_fsr : cp15.default_pabt_fsr();
                    jit->Regs()[15] = cur_pc;
                    latch_stop(FUJI_DYN_STOP_FAULT_PABT, Dynarmic::HaltReason::MemoryAbort);
                    return;
                }
                raw_insn = *maybe_w;
                const bool is_a32_vfp_sys = ((raw_insn >> 28) != 0xFu) && ((raw_insn & 0x0FE00FFFu) == 0x0EE00A10u);
                if (is_a32_vfp_sys && arm_cond_passed(raw_insn >> 28, cpsr) &&
                    (was_user || !cpacr_allows_cp10(cpsr & CPSR_M_MASK))) {
                    handled = false;
                } else {
                    handled = execute_privileged_a32(cur_pc, raw_insn, jit->Regs(), cpsr, banked, cp15, priv_mem_cbs, mode_changed, faulted);
                }
            } else {
                auto maybe_h1 = peek_code_u16(cur_pc);
                if (!maybe_h1.has_value()) {
                    fault_addr = cur_pc;
                    fault_status = last_pabt_fsr ? last_pabt_fsr : cp15.default_pabt_fsr();
                    jit->Regs()[15] = cur_pc;
                    latch_stop(FUJI_DYN_STOP_FAULT_PABT, Dynarmic::HaltReason::MemoryAbort);
                    return;
                }
                uint16_t hw1 = *maybe_h1;
                uint16_t hw2 = 0;
                if ((hw1 >> 11) >= 0x1Du) {
                    auto maybe_h2 = peek_code_u16(cur_pc + 2u);
                    if (maybe_h2.has_value()) hw2 = *maybe_h2;
                }
                raw_insn = (static_cast<uint32_t>(hw1) << 16) | hw2;
                const bool is_t32_vfp_sys = ((hw1 & 0xFFE0u) == 0xEEE0u) && ((hw2 & 0x0FFFu) == 0x0A10u);
                if (is_t32_vfp_sys && (was_user || !cpacr_allows_cp10(cpsr & CPSR_M_MASK))) {
                    handled = false;
                } else {
                    handled = execute_privileged_thumb(cur_pc, hw1, hw2, jit->Regs(), cpsr, banked, cp15, priv_mem_cbs, mode_changed, faulted);
                }
            }

            if (faulted) {
                jit->Regs()[15] = cur_pc;
                return;
            }
            if (!handled) {
                stop_insn = raw_insn;
                jit->Regs()[15] = cur_pc;
                if ((engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_UNDEF) != 0u) {
                    deliver_undef_internal();
                    return;
                }
                latch_stop(FUJI_DYN_STOP_FAULT_UNDEF);
                return;
            }

            jit->SetCpsr(cpsr);
            sync_vfp_enable_state();
            const bool is_user_now = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
            if (is_user_now != was_user) {
                mmu.flush_page_table_only();
                sync_fastmem_on_user_mode_switch(is_user_now);
            }

            AddTicks(1);

            /* If IRQ just became unmasked while irq_pending != 0, stop immediately so IRQ delivers cleanly */
            if (load_irq_pending() != 0u && was_irq_masked && (cpsr & CPSR_I_BIT) == 0u) {
                latch_stop(FUJI_DYN_STOP_IRQ);
                return;
            }
        }
    }

    /* ---- SVC & Exception callbacks ---- */

    void CallSVC(std::uint32_t swi) override {
        svc_imm = swi;
        if ((engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_SVC) != 0u) {
            uint32_t cpsr = jit->Cpsr();
            bool was_user = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
            uint32_t lr_val = jit->Regs()[15]; /* Dynarmic already advanced PC past SVC */
            enter_exception_mode(jit->Regs(), cpsr, banked, cp15,
                                 FUJI_DYN_MODE_SVC, CPSR_I_BIT, lr_val, 0x08u);
            jit->SetCpsr(cpsr);
            sync_vfp_enable_state();
            jit->ClearExclusiveState();
            if (was_user) {
                mmu.flush_page_table_only();
                sync_fastmem_on_user_mode_switch(false);
            }
            return;
        }
        latch_stop(FUJI_DYN_STOP_SVC);
    }

    void ExceptionRaised(Dynarmic::A32::VAddr pc, Dynarmic::A32::Exception exception) override {
        using Exc = Dynarmic::A32::Exception;
        switch (exception) {
        case Exc::WaitForInterrupt:
            if (load_irq_pending() == 0u) {
                if (stop_latched && stop_reason == FUJI_DYN_STOP_MMIO_HALT &&
                    !engine->host_halt_requested.load(std::memory_order_acquire)) {
                    stop_reason = FUJI_DYN_STOP_WFI;
                } else {
                    latch_stop(FUJI_DYN_STOP_WFI);
                }
            }
            break;

        case Exc::WaitForEvent: {
            const uint32_t bit = 1u << core_id;
            const uint32_t prev = engine->wfe_event_mask.fetch_and(~bit, std::memory_order_acq_rel);
            if ((prev & bit) != 0u) {
                /* Event consumed */
            } else if (load_irq_pending() == 0u) {
                if (stop_latched && stop_reason == FUJI_DYN_STOP_MMIO_HALT &&
                    !engine->host_halt_requested.load(std::memory_order_acquire)) {
                    stop_reason = FUJI_DYN_STOP_WFE;
                } else {
                    latch_stop(FUJI_DYN_STOP_WFE);
                }
            }
            break;
        }

        case Exc::SendEvent:
            engine->wfe_event_mask.fetch_or((1u << engine->num_cores) - 1u, std::memory_order_release);
            if (engine->in_cluster_fast.load(std::memory_order_acquire)) {
                engine->cluster_sev_seen_mask.fetch_or(1u << core_id, std::memory_order_acq_rel);
                if ((engine->cluster_wfe_waiting_mask.load(std::memory_order_acquire) & ~(1u << core_id)) != 0u) {
                    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
                        engine->request_mt_epoch_stop(core_id);
                    } else {
                        latch_stop(FUJI_DYN_STOP_SEV);
                    }
                }
            } else {
                latch_stop(FUJI_DYN_STOP_SEV);
            }
            break;

        case Exc::SendEventLocal:
            engine->wfe_event_mask.fetch_or(1u << core_id, std::memory_order_release);
            break;

        case Exc::Yield:
        case Exc::PreloadData:
        case Exc::PreloadDataWithIntentToWrite:
        case Exc::PreloadInstruction:
            break;

        case Exc::NoExecuteFault: {
            jit->Regs()[15] = pc;
            fault_addr = pc;
            fault_status = last_pabt_fsr ? last_pabt_fsr : cp15.default_pabt_fsr();
            /* Evict ONLY the cached NoExecuteFault stub block at pc without marking global
             * code_pages_dirty, so Linux ELF text page faults do not poison subsequent ICIALLUIS. */
            request_jit_inval(pc & ~3u, 8u);
            if ((engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_PABT) != 0u) {
                deliver_pabt_internal(fault_addr, fault_status);
                return;
            }
            latch_stop(FUJI_DYN_STOP_FAULT_PABT, Dynarmic::HaltReason::MemoryAbort);
            break;
        }

        case Exc::UndefinedInstruction:
        case Exc::UnpredictableInstruction:
        case Exc::DecodeError:
        case Exc::Breakpoint: {
            auto maybe_w = peek_code_u32(pc);
            stop_insn = maybe_w.value_or(0u);
            if (exception == Exc::UndefinedInstruction && maybe_w.has_value() &&
                try_emulate_arm_unpriv_ldst(pc, *maybe_w)) {
                return;
            }
            jit->Regs()[15] = pc;
            if ((engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_UNDEF) != 0u) {
                deliver_undef_internal();
                return;
            }
            latch_stop(FUJI_DYN_STOP_FAULT_UNDEF);
            break;
        }
        }
    }

    static bool arm_cond_passed(uint32_t cond, uint32_t cpsr) {
        const bool N = ((cpsr >> 31) & 1u) != 0u;
        const bool Z = ((cpsr >> 30) & 1u) != 0u;
        const bool C = ((cpsr >> 29) & 1u) != 0u;
        const bool V = ((cpsr >> 28) & 1u) != 0u;
        switch (cond & 0xFu) {
        case 0x0: return Z;
        case 0x1: return !Z;
        case 0x2: return C;
        case 0x3: return !C;
        case 0x4: return N;
        case 0x5: return !N;
        case 0x6: return V;
        case 0x7: return !V;
        case 0x8: return C && !Z;
        case 0x9: return !C || Z;
        case 0xA: return N == V;
        case 0xB: return N != V;
        case 0xC: return !Z && (N == V);
        case 0xD: return Z || (N != V);
        case 0xE: return true;
        default:  return false;
        }
    }

    /* Emulate ARMv7-A unprivileged load/store instructions (LDRT/STRT/LDRBT/STRBT/
     * LDRHT/STRHT/LDRSBT/LDRSHT), which Dynarmic A32 frontend stubs as UndefinedInstruction.
     * Used by Linux ARM __clear_user_std (strbtne) and uaccess helpers. */
    bool try_emulate_arm_unpriv_ldst(uint32_t pc, uint32_t w) {
        const uint32_t cpsr = jit->Cpsr();
        if ((cpsr & (1u << 5)) != 0u) return false; /* Thumb state */
        const uint32_t cond = (w >> 28) & 0xFu;
        if (cond == 0xFu) return false;

        const bool is_std_imm = (w & 0x0F200000u) == 0x04200000u; /* LDRT/STRT/LDRBT/STRBT A1 */
        const bool is_std_reg = (w & 0x0F200010u) == 0x06200000u; /* LDRT/STRT/LDRBT/STRBT A2 */
        const bool is_extra   = (w & 0x0F200090u) == 0x00200090u && ((w >> 5) & 3u) != 0u; /* LDRHT/STRHT/LDRSBT/LDRSHT */
        if (!is_std_imm && !is_std_reg && !is_extra) return false;

        if (!arm_cond_passed(cond, cpsr)) {
            jit->Regs()[15] = pc + 4u;
            return true;
        }

        const uint32_t rn = (w >> 16) & 0xFu;
        const uint32_t rt = (w >> 12) & 0xFu;
        if (rn == 15u || rt == 15u) return false;
        const bool U = ((w >> 23) & 1u) != 0u;
        const bool L = ((w >> 20) & 1u) != 0u;

        uint32_t offset = 0u;
        if (is_std_imm) {
            offset = w & 0xFFFu;
        } else if (is_std_reg) {
            const uint32_t rm = w & 0xFu;
            if (rm == 15u) return false;
            const uint32_t val = jit->Regs()[rm];
            const uint32_t stype = (w >> 5) & 3u;
            const uint32_t shift_n = (w >> 7) & 0x1Fu;
            switch (stype) {
            case 0u: offset = val << shift_n; break;
            case 1u: offset = (shift_n == 0u) ? 0u : (val >> shift_n); break;
            case 2u: offset = (shift_n == 0u) ? static_cast<uint32_t>(static_cast<int32_t>(val) >> 31)
                                              : static_cast<uint32_t>(static_cast<int32_t>(val) >> shift_n); break;
            case 3u:
                if (shift_n == 0u) {
                    const uint32_t carry = (cpsr >> 29) & 1u;
                    offset = (carry << 31) | (val >> 1);
                } else {
                    offset = (val >> shift_n) | (val << (32u - shift_n));
                }
                break;
            }
        } else {
            /* Extra unprivileged halfword/signed-byte: bit22=1 imm8, bit22=0 reg Rm */
            if (((w >> 22) & 1u) != 0u) {
                offset = ((w >> 4) & 0xF0u) | (w & 0xFu);
            } else {
                const uint32_t rm = w & 0xFu;
                if (rm == 15u) return false;
                offset = jit->Regs()[rm];
            }
        }

        const uint32_t addr = jit->Regs()[rn];
        const uint32_t new_rn = U ? (addr + offset) : (addr - offset);
        /* Point PC at the faulting instruction in case mem_*_impl latches a Data Abort. */
        jit->Regs()[15] = pc;

        uint32_t loaded = 0u;
        if (is_std_imm || is_std_reg) {
            const bool B = ((w >> 22) & 1u) != 0u;
            if (L) {
                loaded = B ? static_cast<uint32_t>(mem_read_impl<uint8_t>(addr, true))
                           : mem_read_impl<uint32_t>(addr, true);
            } else {
                const uint32_t val = jit->Regs()[rt];
                if (B) mem_write_impl<uint8_t>(addr, static_cast<uint8_t>(val & 0xFFu), true);
                else   mem_write_impl<uint32_t>(addr, val, true);
            }
        } else {
            const uint32_t op2 = (w >> 5) & 3u; /* 1=H, 2=SB, 3=SH */
            if (!L) {
                if (op2 != 1u) return false; /* Only STRHT exists for L=0 */
                mem_write_impl<uint16_t>(addr, static_cast<uint16_t>(jit->Regs()[rt] & 0xFFFFu), true);
            } else if (op2 == 1u) {
                loaded = static_cast<uint32_t>(mem_read_impl<uint16_t>(addr, true));
            } else if (op2 == 2u) {
                loaded = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(mem_read_impl<uint8_t>(addr, true))));
            } else {
                loaded = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(mem_read_impl<uint16_t>(addr, true))));
            }
        }

        if (dabt_latched || stop_latched) {
            return true; /* Data Abort latched at PC=pc */
        }
        jit->Regs()[rn] = new_rn;
        if (L && rt != rn) {
            jit->Regs()[rt] = loaded;
        }
        jit->Regs()[15] = pc + 4u;
        return true;
    }

    /* ---- Timing callbacks ---- */

    void AddTicks(std::uint64_t ticks) override {
        run_executed += ticks;
        if (engine->mt_epoch_active.load(std::memory_order_relaxed)) {
            /* Epoch budget is already <= safe_total_cap / active_count, so core-local run_budget
             * strictly bounds total epoch execution without cross-core atomic fetch_add contention. */
            mt_exec_atomic.store(run_executed, std::memory_order_relaxed);
            return;
        }
        const uint32_t div = engine->vtick_divider;
        if (div <= 1u) {
            engine->current_vtick.store(run_base_vtick + run_executed, std::memory_order_release);
        } else if (engine->vtick_shift != 0u) {
            const uint64_t total = static_cast<uint64_t>(run_base_subticks) + run_executed;
            engine->current_vtick.store(run_base_vtick + (total >> engine->vtick_shift), std::memory_order_release);
            engine->vtick_subticks = static_cast<uint32_t>(total & engine->vtick_mask);
        } else {
            const uint64_t total = static_cast<uint64_t>(run_base_subticks) + run_executed;
            engine->current_vtick.store(run_base_vtick + (total / div), std::memory_order_release);
            engine->vtick_subticks = static_cast<uint32_t>(total % div);
        }
    }

    std::uint64_t GetTicksRemaining() override {
        if (stop_latched || run_executed >= run_budget) return 0;
        return run_budget - run_executed;
    }

    /* ---- Architectural exception delivery helpers ---- */

    inline void sync_fastmem_after_user_exception(bool was_user) {
        if (!was_user) return;
        mmu.flush_page_table_only();
        sync_fastmem_on_user_mode_switch(false);
    }

    int32_t deliver_irq_internal() {
        uint32_t cpsr = jit->Cpsr();
        bool was_user = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
        if (!deliver_irq(jit->Regs(), cpsr, banked, cp15)) return -1; /* IRQ masked */
        jit->SetCpsr(cpsr);
        sync_vfp_enable_state();
        engine->exclusive_monitor->ClearProcessor(core_id);
        jit->ClearExclusiveState();
        sync_fastmem_after_user_exception(was_user);
        publish_live_state();
        return 0;
    }

    int32_t deliver_irq_internal_mt() {
        uint32_t cpsr = jit->Cpsr();
        bool was_user = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
        if (!deliver_irq(jit->Regs(), cpsr, banked, cp15)) return -1; /* IRQ masked */
        jit->SetCpsr(cpsr);
        sync_vfp_enable_state();
        engine->exclusive_monitor->ClearProcessor(core_id);
        jit->ClearExclusiveState();
        sync_fastmem_after_user_exception(was_user);
        return 0;
    }

    int32_t deliver_fiq_internal() {
        uint32_t cpsr = jit->Cpsr();
        bool was_user = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
        if (!deliver_fiq(jit->Regs(), cpsr, banked, cp15)) return -1;
        jit->SetCpsr(cpsr);
        sync_vfp_enable_state();
        jit->ClearExclusiveState();
        sync_fastmem_after_user_exception(was_user);
        publish_live_state();
        return 0;
    }

    int32_t deliver_svc_internal() {
        uint32_t cpsr = jit->Cpsr();
        bool was_user = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
        uint32_t lr_val = jit->Regs()[15];
        deliver_svc(jit->Regs(), cpsr, banked, cp15, lr_val);
        jit->SetCpsr(cpsr);
        sync_vfp_enable_state();
        jit->ClearExclusiveState();
        sync_fastmem_after_user_exception(was_user);
        publish_live_state();
        return 0;
    }

    int32_t deliver_undef_internal() {
        uint32_t cpsr = jit->Cpsr();
        bool was_user = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
        deliver_undef(jit->Regs(), cpsr, banked, cp15);
        jit->SetCpsr(cpsr);
        sync_vfp_enable_state();
        jit->ClearExclusiveState();
        sync_fastmem_after_user_exception(was_user);
        publish_live_state();
        return 0;
    }

    int32_t deliver_pabt_internal(uint32_t far, uint32_t fsr) {
        uint32_t cpsr = jit->Cpsr();
        bool was_user = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
        deliver_pabt(jit->Regs(), cpsr, banked, cp15, far, fsr);
        jit->SetCpsr(cpsr);
        sync_vfp_enable_state();
        jit->ClearExclusiveState();
        sync_fastmem_after_user_exception(was_user);
        publish_live_state();
        return 0;
    }

    /* ARMv7-A Base Restored Data Abort Model (ARM DDI 0406C §B1.9.7):
     * Dynarmic's A32 GetAddress() updates Rn before calling MemoryRead/MemoryWrite.
     * When a writeback load/store faults (e.g. Linux demand paging in __clear_user_std),
     * restore Rn to its pre-instruction value before delivering DABT so retrying the
     * faulting instruction does not double-increment Rn. */
    void rollback_base_reg_on_dabt(uint32_t fault_pc, uint32_t cpsr) {
        if ((cpsr & CPSR_T_BIT) != 0u) return;
        auto maybe_w = peek_code_u32(fault_pc);
        if (!maybe_w.has_value()) return;
        const uint32_t w = *maybe_w;
        const uint32_t cond = (w >> 28) & 0xFu;
        if (cond == 0xFu) return;

        const bool P = ((w >> 24) & 1u) != 0u;
        const bool U = ((w >> 23) & 1u) != 0u;
        const bool W = ((w >> 21) & 1u) != 0u;
        /* Only post-indexed (P=0, W=0) and pre-indexed writeback (P=1, W=1) go through
         * Dynarmic GetAddress() writeback; (P=0, W=1) unprivileged *T is handled by
         * try_emulate_arm_unpriv_ldst which defers Rn update until after memory access. */
        if (P != W) return;

        const uint32_t rn = (w >> 16) & 0xFu;
        if (rn == 15u) return;

        uint32_t offset = 0u;
        if ((w & 0x0E000000u) == 0x04000000u) {
            offset = w & 0xFFFu;
        } else if ((w & 0x0E000010u) == 0x06000000u) {
            const uint32_t rm = w & 0xFu;
            if (rm == 15u || rm == rn) return;
            const uint32_t val = jit->Regs()[rm];
            const uint32_t stype = (w >> 5) & 3u;
            const uint32_t shift_n = (w >> 7) & 0x1Fu;
            switch (stype) {
            case 0u: offset = val << shift_n; break;
            case 1u: offset = (shift_n == 0u) ? 0u : (val >> shift_n); break;
            case 2u: offset = (shift_n == 0u) ? static_cast<uint32_t>(static_cast<int32_t>(val) >> 31)
                                              : static_cast<uint32_t>(static_cast<int32_t>(val) >> shift_n); break;
            case 3u:
                if (shift_n == 0u) {
                    const uint32_t carry = (cpsr >> 29) & 1u;
                    offset = (carry << 31) | (val >> 1);
                } else {
                    offset = (val >> shift_n) | (val << (32u - shift_n));
                }
                break;
            }
        } else if ((w & 0x0E000090u) == 0x00000090u && ((w >> 5) & 3u) != 0u) {
            if (((w >> 22) & 1u) != 0u) {
                offset = ((w >> 4) & 0xF0u) | (w & 0xFu);
            } else {
                const uint32_t rm = w & 0xFu;
                if (rm == 15u || rm == rn) return;
                offset = jit->Regs()[rm];
            }
        } else {
            return;
        }

        auto& regs = jit->Regs();
        regs[rn] = U ? (regs[rn] - offset) : (regs[rn] + offset);
    }

    int32_t deliver_dabt_internal(uint32_t far, uint32_t fsr) {
        uint32_t cpsr = jit->Cpsr();
        bool was_user = (cpsr & CPSR_M_MASK) == FUJI_DYN_MODE_USR;
        rollback_base_reg_on_dabt(jit->Regs()[15], cpsr);
        deliver_dabt(jit->Regs(), cpsr, banked, cp15, far, fsr);
        jit->SetCpsr(cpsr);
        sync_vfp_enable_state();
        jit->ClearExclusiveState();
        sync_fastmem_after_user_exception(was_user);
        publish_live_state();
        return 0;
    }
};

static inline CoreState* get_core(FujiDynEngine* engine, uint32_t core) {
    if (!engine || core >= engine->num_cores) return nullptr;
    return engine->cores[core].get();
}

static void execute_core_mt_epoch(FujiDynEngine* engine, CoreState* c,
                                  uint64_t budget, uint64_t base_vtick, uint32_t base_subticks) {
    struct ActiveGuard {
        CoreState* core;
        ~ActiveGuard() {
            core->mt_core_active.store(0u, std::memory_order_release);
        }
    } active_guard{c};
    c->mt_core_active.store(1u, std::memory_order_seq_cst);

    c->run_budget = budget;
    c->run_executed = 0u;
    c->mt_exec_atomic.store(0u, std::memory_order_release);
    c->run_base_vtick = base_vtick;
    c->run_base_subticks = base_subticks;
    c->run_translated_fetches = 0u;
    c->run_fast_mmio_hits = 0u;
    c->run_timer_fast_hits = 0u;
    c->run_ro_mmio_fast_hits = 0u;
    c->run_mmio_write_upcalls = 0u;
    c->run_mmio_read_upcalls = 0u;
    if (c->deferred_stop_pending) {
        c->deferred_stop_pending = false;
        c->stop_latched = true;
        c->dabt_latched = (c->stop_reason == FUJI_DYN_STOP_FAULT_DABT);
        engine->request_mt_epoch_stop(c->core_id);
        return;
    }
    c->stop_latched = false;
    c->dabt_latched = false;
    c->stop_reason = FUJI_DYN_STOP_QUANTUM;
    c->stop_insn = 0u;
    c->fault_addr = 0u;
    c->fault_status = 0u;
    c->svc_imm = 0u;
    c->mmu_ctrl_changed = false;

    auto consume_auto_irq = [&]() {
        if (c->stop_latched && c->stop_reason == FUJI_DYN_STOP_IRQ &&
            (engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_IRQ) != 0u &&
            engine->gic_fastpath.is_active() && c->run_budget > 0u) {
            if (c->load_irq_pending() != 0u && (c->jit->Cpsr() & CPSR_I_BIT) == 0u) {
                c->deliver_irq_internal_mt();
            }
            c->stop_latched = false;
            c->stop_reason = FUJI_DYN_STOP_QUANTUM;
        }
    };

    c->process_pending_xcore_ops();
    consume_auto_irq();
    if (c->stop_latched) {
        return;
    }

    if (c->load_irq_pending() != 0u && (c->jit->Cpsr() & CPSR_I_BIT) == 0u) {
        if ((engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_IRQ) != 0u && engine->gic_fastpath.is_active() && budget > 0u) {
            c->deliver_irq_internal_mt();
        } else {
            c->stop_latched = true;
            c->stop_reason = FUJI_DYN_STOP_IRQ;
            return;
        }
    }

    if (budget == 0u) {
        return;
    }

    if (c->resume_from_tracepoint) {
        const uint32_t cur_pc = c->jit->Regs()[15];
        c->resume_from_tracepoint = false;
        if (engine->has_tracepoints && cur_pc == c->resume_tp_pc && engine->tracepoints.count(cur_pc) != 0) {
            c->jit->ClearHalt(Dynarmic::HaltReason::UserDefined1 |
                              Dynarmic::HaltReason::UserDefined2 |
                              Dynarmic::HaltReason::MemoryAbort);
            c->bypass_tp_once = true;
            c->bypass_tp_pc = cur_pc;
            (FUJI_JIT_RANGE(engine), c->jit->InvalidateCacheRange(cur_pc, 4u));
            c->jit->Step();
            c->bypass_tp_once = false;
            (FUJI_JIT_RANGE(engine), c->jit->InvalidateCacheRange(cur_pc, 4u));
            c->process_pending_xcore_ops();
            c->flush_deferred_xcore_wait();
            if (c->stop_latched && c->stop_reason == FUJI_DYN_STOP_FAULT_DABT &&
                c->should_auto_deliver_dabt()) {
                c->deliver_dabt_internal(c->fault_addr, c->fault_status);
                c->stop_latched = false;
                c->dabt_latched = false;
                c->stop_reason = FUJI_DYN_STOP_QUANTUM;
            }
        }
    }

    while (!c->stop_latched && c->run_executed < c->run_budget && !engine->mt_should_stop_epoch()) {
        c->process_pending_xcore_ops();
        consume_auto_irq();
        if (c->stop_latched) break;
        c->sync_fastmem_safe(false);
        c->jit->ClearHalt(Dynarmic::HaltReason::UserDefined1 |
                          Dynarmic::HaltReason::UserDefined2 |
                          Dynarmic::HaltReason::MemoryAbort);
        if (c->core_id == engine->mt_owner_core) {
            if (engine->mt_mmio_pending_mask.load(std::memory_order_seq_cst) != 0u) {
                engine->drain_worker_mmio_requests();
            }
            if (c->pending_xcore_ops.load(std::memory_order_seq_cst) != 0u) {
                c->process_pending_xcore_ops();
                consume_auto_irq();
            }
            if (c->stop_latched || c->run_executed >= c->run_budget || engine->mt_should_stop_epoch()) {
                break;
            }
        } else {
            if (c->pending_xcore_ops.load(std::memory_order_seq_cst) != 0u) {
                c->process_pending_xcore_ops();
                consume_auto_irq();
            }
            if (c->stop_latched || engine->mt_should_stop_epoch()) {
                break;
            }
        }
        if (c->load_irq_pending() != 0u && (c->jit->Cpsr() & CPSR_I_BIT) == 0u) {
            if ((engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_IRQ) != 0u && engine->gic_fastpath.is_active()) {
                c->deliver_irq_internal_mt();
            } else {
                c->stop_latched = true;
                c->stop_reason = FUJI_DYN_STOP_IRQ;
                engine->request_mt_epoch_stop(c->core_id);
                break;
            }
        }

        Dynarmic::HaltReason hr = c->jit->Run();
        c->drain_pending_jit_inval();
        c->flush_deferred_xcore_wait();

        if (c->core_id == engine->mt_owner_core && engine->mt_mmio_pending_mask.load(std::memory_order_acquire) != 0u) {
            engine->drain_worker_mmio_requests();
        }
        c->process_pending_xcore_ops();
        c->flush_deferred_xcore_wait();

        if (c->stop_latched) {
            if (c->stop_reason == FUJI_DYN_STOP_FAULT_DABT &&
                c->should_auto_deliver_dabt()) {
                c->deliver_dabt_internal(c->fault_addr, c->fault_status);
                c->stop_latched = false;
                c->dabt_latched = false;
                c->stop_reason = FUJI_DYN_STOP_QUANTUM;
                continue;
            }
            if (c->stop_reason == FUJI_DYN_STOP_IRQ &&
                (engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_IRQ) != 0u &&
                engine->gic_fastpath.is_active()) {
                if (c->load_irq_pending() != 0u && (c->jit->Cpsr() & CPSR_I_BIT) == 0u) {
                    c->deliver_irq_internal_mt();
                }
                c->stop_latched = false;
                c->stop_reason = FUJI_DYN_STOP_QUANTUM;
                continue;
            }
            if (c->stop_reason != FUJI_DYN_STOP_WFI && c->stop_reason != FUJI_DYN_STOP_WFE) {
                /* Host-visible stop (IRQ, fault, SVC, tracepoint, MMIO halt): wrap up epoch promptly */
                engine->request_mt_epoch_stop(c->core_id);
            }
            break;
        }
        if (Dynarmic::Has(hr, Dynarmic::HaltReason::CacheInvalidation) ||
            Dynarmic::Has(hr, Dynarmic::HaltReason::UserDefined2)) {
            continue;
        }
        if (c->run_executed >= c->run_budget || engine->mt_should_stop_epoch()) {
            c->stop_reason = FUJI_DYN_STOP_QUANTUM;
            break;
        }
        if (hr != Dynarmic::HaltReason{}) {
            c->stop_reason = FUJI_DYN_STOP_HALT;
            break;
        }
    }
}

FujiDynEngine::~FujiDynEngine() {
    if (mt_diag_enabled) {
        std::fprintf(stderr,
            "[MT-DIAG] smp=%d epochs=%llu shortCap=%llu activeHist=[1:%llu,2:%llu,3:%llu,4:%llu] "
            "coreExec=[%llu,%llu,%llu,%llu] workerMMIO(R=%llu,W=%llu) core0MMIO(R=%llu,W=%llu) "
            "ud2Halts(R=%llu,W=%llu) parks(owner=%llu,worker=%llu) ns(mtC0=%.1fms,mtWait=%.1fms,st=%.1fms)\n",
            smp_host_threads.load() ? 1 : 0,
            (unsigned long long)mt_diag.mt_epochs.load(),
            (unsigned long long)mt_diag.mt_total_cap_short.load(),
            (unsigned long long)mt_diag.active_hist[1].load(),
            (unsigned long long)mt_diag.active_hist[2].load(),
            (unsigned long long)mt_diag.active_hist[3].load(),
            (unsigned long long)mt_diag.active_hist[4].load(),
            (unsigned long long)mt_diag.core_exec[0].load(),
            (unsigned long long)mt_diag.core_exec[1].load(),
            (unsigned long long)mt_diag.core_exec[2].load(),
            (unsigned long long)mt_diag.core_exec[3].load(),
            (unsigned long long)mt_diag.worker_mmio_r.load(),
            (unsigned long long)mt_diag.worker_mmio_w.load(),
            (unsigned long long)mt_diag.core0_mmio_r.load(),
            (unsigned long long)mt_diag.core0_mmio_w.load(),
            (unsigned long long)mt_diag.userdef2_r_halts.load(),
            (unsigned long long)mt_diag.userdef2_w_halts.load(),
            (unsigned long long)mt_diag.owner_parks.load(),
            (unsigned long long)mt_diag.worker_parks.load(),
            mt_diag.mt_core0_ns.load() / 1e6,
            mt_diag.mt_wait_ns.load() / 1e6,
            mt_diag.st_exec_ns.load() / 1e6);
    }
    shutdown_mt_workers();
    for (const auto& hb : high_ram_backings) {
        free_demand_zero_ram(hb.ptr, hb.size);
    }
    high_ram_backings.clear();
}

void FujiDynEngine::ensure_mt_workers_started() {
    if (mt_workers_started || num_cores <= 1u) return;
    mt_shutdown.store(false, std::memory_order_release);
    for (uint32_t i = 0u; i < FUJI_DYN_MAX_CORES; ++i) {
        mt_worker_gen[i].value.store(0u, std::memory_order_release);
        mt_worker_gen[i].entered.store(0u, std::memory_order_release);
    }
    for (uint32_t i = 0u; i < num_cores; ++i) {
        mt_workers[i] = std::thread(&FujiDynEngine::mt_worker_loop, this, i);
    }
    mt_workers_started = true;
}

void FujiDynEngine::shutdown_mt_workers() {
    if (!mt_workers_started) return;
    {
        std::lock_guard<std::mutex> lk(mt_pool_mutex);
        mt_shutdown.store(true, std::memory_order_release);
    }
    for (uint32_t i = 0u; i < num_cores; ++i) {
        mt_worker_wake_cv[i].notify_one();
    }
    for (uint32_t i = 0u; i < num_cores; ++i) {
        if (mt_workers[i].joinable()) {
            mt_workers[i].join();
        }
    }
    mt_workers_started = false;
    mt_shutdown.store(false, std::memory_order_release);
}

void FujiDynEngine::mt_worker_loop(uint32_t worker_core_id) {
    uint64_t seen_gen = 0u;
    const uint32_t my_bit = 1u << worker_core_id;
    constexpr uint32_t BUSY_SPIN_ITERS = 30000u;
    constexpr uint32_t IDLE_SPIN_ITERS = 4000u;
    uint32_t spin_iters = IDLE_SPIN_ITERS;
    for (;;) {
        uint64_t cur_gen = mt_worker_gen[worker_core_id].value.load(std::memory_order_acquire);
        if (cur_gen == seen_gen && !mt_shutdown.load(std::memory_order_acquire)) {
            for (uint32_t spin = 0u; spin < spin_iters; ++spin) {
                fuji_cpu_pause();
                cur_gen = mt_worker_gen[worker_core_id].value.load(std::memory_order_acquire);
                if (cur_gen != seen_gen || mt_shutdown.load(std::memory_order_acquire)) break;
            }
        }
        if (cur_gen == seen_gen && !mt_shutdown.load(std::memory_order_acquire)) {
            if (mt_diag_enabled) mt_diag.worker_parks.fetch_add(1u, std::memory_order_relaxed);
            std::unique_lock<std::mutex> lk(mt_pool_mutex);
            mt_workers_parked_mask.fetch_or(my_bit, std::memory_order_seq_cst);
            mt_worker_wake_cv[worker_core_id].wait(lk, [&]() {
                return mt_worker_gen[worker_core_id].value.load(std::memory_order_seq_cst) != seen_gen ||
                       mt_shutdown.load(std::memory_order_acquire);
            });
            mt_workers_parked_mask.fetch_and(~my_bit, std::memory_order_relaxed);
            cur_gen = mt_worker_gen[worker_core_id].value.load(std::memory_order_acquire);
        }
        if (mt_shutdown.load(std::memory_order_acquire)) {
            return;
        }
        seen_gen = cur_gen;
        /* Contention-free per-worker epoch-entry stamp on this worker's private cache line
         * (replaces shared-line mt_epoch_workers_entered.fetch_add LOCK XADD). */
        mt_worker_gen[worker_core_id].entered.store(cur_gen, std::memory_order_release);
        if (auto* c = get_core(this, worker_core_id)) {
            execute_core_mt_epoch(this, c, mt_epoch_budget, mt_epoch_base_vtick, mt_epoch_base_subticks);
            const bool short_or_idle = (c->run_executed < 256u) ||
                (c->stop_latched && (c->stop_reason == FUJI_DYN_STOP_WFI || c->stop_reason == FUJI_DYN_STOP_WFE));
            spin_iters = short_or_idle ? IDLE_SPIN_ITERS : BUSY_SPIN_ITERS;
        }
        const uint32_t prev = mt_workers_remaining.fetch_sub(1u, std::memory_order_seq_cst);
        if (prev == 1u && mt_owner_parked.load(std::memory_order_seq_cst) != 0u) {
            std::lock_guard<std::mutex> lk(mt_pool_mutex);
            mt_owner_cv.notify_one();
        }
    }
}

void FujiDynEngine::halt_other_active_cores_mt(uint32_t except_core, Dynarmic::HaltReason hr) {
    const uint32_t mask = mt_epoch_mask.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < num_cores; ++i) {
        if (i != except_core && (mask & (1u << i)) != 0u && cores[i] && cores[i]->jit) {
            cores[i]->jit->HaltExecution(hr);
        }
    }
}

void FujiDynEngine::request_mt_epoch_stop(uint32_t triggering_core) {
    mt_epoch_stop_requested.store(true, std::memory_order_release);
    halt_other_active_cores_mt(triggering_core, Dynarmic::HaltReason::UserDefined2);
}

uint64_t FujiDynEngine::live_vtick(CoreState* caller) {
    if (!mt_epoch_active.load(std::memory_order_acquire)) {
        const uint32_t ac = active_core.load(std::memory_order_acquire);
        if (ac < num_cores && cores[ac] && cores[ac]->jit && cores[ac]->jit->IsExecuting()) {
            const CoreState* c = cores[ac].get();
            const uint64_t live_ticks = c->jit->CurrentRunTicks();
            if (live_ticks != 0u) {
                const uint64_t total_exec = c->run_executed + live_ticks;
                uint64_t cand = c->run_base_vtick;
                if (vtick_divider <= 1u) {
                    cand = c->run_base_vtick + total_exec;
                } else if (vtick_shift != 0u) {
                    cand = c->run_base_vtick + ((static_cast<uint64_t>(c->run_base_subticks) + total_exec) >> vtick_shift);
                } else {
                    cand = c->run_base_vtick + ((static_cast<uint64_t>(c->run_base_subticks) + total_exec) / vtick_divider);
                }
                advance_vtick_max(cand);
            }
        }
        return current_vtick.load(std::memory_order_acquire);
    }
    if (caller && caller->jit && caller->jit->IsExecuting()) {
        const uint64_t live_ticks = caller->jit->CurrentRunTicks();
        if (live_ticks != 0u) {
            caller->mt_exec_atomic.store(caller->run_executed + live_ticks, std::memory_order_relaxed);
        }
    }
    const uint32_t mask = mt_epoch_mask.load(std::memory_order_acquire);
    uint64_t sum = 0u;
    for (uint32_t i = 0u; i < num_cores; ++i) {
        if ((mask & (1u << i)) != 0u && cores[i]) {
            sum += cores[i]->mt_exec_atomic.load(std::memory_order_relaxed);
        }
    }
    uint64_t cand = mt_epoch_base_vtick;
    if (vtick_divider <= 1u) {
        cand = mt_epoch_base_vtick + sum;
    } else if (vtick_shift != 0u) {
        cand = mt_epoch_base_vtick + ((static_cast<uint64_t>(mt_epoch_base_subticks) + sum) >> vtick_shift);
    } else {
        cand = mt_epoch_base_vtick + ((static_cast<uint64_t>(mt_epoch_base_subticks) + sum) / vtick_divider);
    }
    advance_vtick_max(cand);
    return current_vtick.load(std::memory_order_acquire);
}

void FujiDynEngine::wait_for_xcore_peers_mt(uint32_t sender_core, uint32_t active_wait_mask, uint32_t wait_ops) {
    /* Synchronously wait for all active peer cores to exit JIT and finish processing
     * pending cross-core invalidations (including while xcore_in_progress == 1). */
    while (active_wait_mask != 0u) {
        if (sender_core == mt_owner_core && !mt_owner_in_mmio_cb &&
            mt_mmio_pending_mask.load(std::memory_order_acquire) != 0u) {
            drain_worker_mmio_requests();
        }
        bool all_flushed = true;
        for (uint32_t i = 0u; i < num_cores; ++i) {
            if ((active_wait_mask & (1u << i)) == 0u || !cores[i]) continue;
            if (cores[i]->mt_core_active.load(std::memory_order_seq_cst) != 0u &&
                ((cores[i]->pending_xcore_ops.load(std::memory_order_seq_cst) & wait_ops) != 0u ||
                 cores[i]->xcore_in_progress.load(std::memory_order_seq_cst) != 0u)) {
                if (cores[i]->jit) {
                    cores[i]->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
                }
                all_flushed = false;
            }
        }
        if (all_flushed) break;
        fuji_cpu_pause();
    }
}

bool FujiDynEngine::finish_broadcast_xcore_mt(uint32_t sender_core, CoreState* self, bool defer_wait,
                                                uint32_t prev_self_active, uint32_t active_wait_mask, uint32_t wait_ops) {
    if (defer_wait) {
        if (active_wait_mask != 0u) {
            self->deferred_xcore_wait_mask |= active_wait_mask;
            self->deferred_xcore_wait_ops |= wait_ops;
            if (self->jit) {
                self->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
            }
            return false;
        }
        return true;
    }
    wait_for_xcore_peers_mt(sender_core, active_wait_mask, wait_ops);
    if (self) {
        self->restore_mt_active_and_drain(prev_self_active);
    }
    return true;
}

bool FujiDynEngine::broadcast_xcore_op_mt(uint32_t sender_core, uint32_t op_mask) {
    CoreState* self = get_core(this, sender_core);
    const bool defer_wait = (self != nullptr && self->no_xcore_wait_depth > 0u);
    const uint32_t prev_self_active = (!defer_wait && self)
        ? self->mt_core_active.exchange(0u, std::memory_order_acq_rel)
        : 0u;
    const uint32_t epoch_mask = mt_epoch_mask.load(std::memory_order_acquire);
    uint32_t active_wait_mask = 0u;
    for (uint32_t i = 0u; i < num_cores; ++i) {
        if (i == sender_core || !cores[i]) continue;
        const bool is_active = (epoch_mask & (1u << i)) != 0u;
        uint32_t peer_ops = op_mask;
        if (!is_active && (op_mask & CoreState::XCORE_ICACHE_CLEAR) != 0u && cores[i]->jit) {
            cores[i]->clear_jit_cache(fastmem.jit_stats.clear_xcore_apply);
            peer_ops = op_mask & ~CoreState::XCORE_ICACHE_CLEAR;
        }
        if (peer_ops != 0u) {
            cores[i]->pending_xcore_ops.fetch_or(peer_ops, std::memory_order_seq_cst);
        }
        if (is_active && cores[i]->jit) {
            active_wait_mask |= (1u << i);
            cores[i]->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
        }
    }
    return finish_broadcast_xcore_mt(sender_core, self, defer_wait, prev_self_active, active_wait_mask, op_mask);
}

bool FujiDynEngine::broadcast_xcore_ranges_inval_mt(uint32_t sender_core, const CodeInvalRange* ranges,
                                                    uint32_t range_count, uint32_t extra_ops) {
    if (range_count == 0u && extra_ops == 0u) return true;
    CoreState* self = get_core(this, sender_core);
    const bool defer_wait = (self != nullptr && self->no_xcore_wait_depth > 0u);
    const uint32_t prev_self_active = (!defer_wait && self)
        ? self->mt_core_active.exchange(0u, std::memory_order_acq_rel)
        : 0u;
    const uint32_t epoch_mask = mt_epoch_mask.load(std::memory_order_acquire);
    const uint32_t wait_ops = extra_ops | CoreState::XCORE_BARRIER_ACK;
    uint32_t active_wait_mask = 0u;
    for (uint32_t i = 0u; i < num_cores; ++i) {
        if (i == sender_core || !cores[i]) continue;
        bool peer_hit_jit = false;
        if (cores[i]->jit) {
            for (uint32_t r = 0u; r < range_count; ++r) {
                const uint32_t va = ranges[r].va;
                const uint32_t sz = ranges[r].size;
                if (sz > 0u && cores[i]->compiled_vpages.has_and_clear_range(va, sz)) {
                    (FUJI_JIT_RANGE(this), cores[i]->jit->InvalidateCacheRange(va, sz));
                    peer_hit_jit = true;
                }
            }
        }
        const uint32_t peer_ops = extra_ops | (peer_hit_jit ? CoreState::XCORE_BARRIER_ACK : 0u);
        if (peer_ops == 0u) continue;
        if ((epoch_mask & (1u << i)) != 0u) {
            cores[i]->pending_xcore_ops.fetch_or(peer_ops, std::memory_order_seq_cst);
            active_wait_mask |= (1u << i);
            if (cores[i]->jit) {
                cores[i]->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
            }
        } else if (extra_ops != 0u) {
            cores[i]->pending_xcore_ops.fetch_or(extra_ops, std::memory_order_release);
        }
    }
    return finish_broadcast_xcore_mt(sender_core, self, defer_wait, prev_self_active, active_wait_mask, wait_ops);
}

bool FujiDynEngine::broadcast_xcore_range_inval_mt(uint32_t sender_core, uint32_t va, uint32_t size, uint32_t extra_ops) {
    const CodeInvalRange single{va, size};
    return broadcast_xcore_ranges_inval_mt(sender_core, &single, size > 0u ? 1u : 0u, extra_ops);
}

uint64_t FujiDynEngine::submit_worker_mmio_request(uint32_t worker_core_id, bool is_write,
                                                   uint32_t phys_addr, uint32_t size,
                                                   uint64_t write_val, uint32_t pc, uint32_t cpsr) {
    CoreState* wc = get_core(this, worker_core_id);
    if (wc) {
        wc->mt_core_active.store(0u, std::memory_order_release);
    }
    MtMmioRequest& req = mt_mmio_reqs[worker_core_id];
    req.is_write = is_write;
    req.phys_addr = phys_addr;
    req.size = size;
    req.write_val = write_val;
    req.read_result = 0u;
    req.pc = pc;
    req.cpsr = cpsr;
    req.state.store(1u, std::memory_order_release);
    /* seq_cst fetch_or pairs with owner core's ClearHalt + seq_cst load(mt_mmio_pending_mask) */
    mt_mmio_pending_mask.fetch_or(1u << worker_core_id, std::memory_order_seq_cst);
    const uint32_t oc_id = mt_owner_core;
    if (oc_id < num_cores && cores[oc_id] && cores[oc_id]->jit) {
        cores[oc_id]->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
    }
    if (mt_owner_parked.load(std::memory_order_seq_cst) != 0u) {
        std::lock_guard<std::mutex> lk(mt_pool_mutex);
        mt_owner_cv.notify_one();
    }
    /* Hybrid spin-wait before parking for low-latency owner MMIO handoff.
     * Dekker seq_cst req.parked lets drain_worker_mmio_requests() skip mt_pool_mutex + notify_one()
     * on the common fast-path where the worker is still spinning. */
    for (uint32_t spin = 0u; spin < 8000u; ++spin) {
        if (req.state.load(std::memory_order_acquire) == 2u) break;
        fuji_cpu_pause();
    }
    if (req.state.load(std::memory_order_acquire) != 2u) {
        std::unique_lock<std::mutex> lk(mt_pool_mutex);
        req.parked.store(1u, std::memory_order_seq_cst);
        mt_mmio_done_cv[worker_core_id].wait(lk, [&]() {
            return req.state.load(std::memory_order_seq_cst) == 2u;
        });
        req.parked.store(0u, std::memory_order_relaxed);
    }
    const uint64_t result = req.read_result;
    req.state.store(0u, std::memory_order_release);
    if (wc) {
        wc->restore_mt_active_and_drain(1u);
    }
    return result;
}

void FujiDynEngine::drain_worker_mmio_requests() {
    if (mt_mmio_pending_mask.load(std::memory_order_acquire) == 0u) return;
    const uint32_t oc_id = mt_owner_core;
    CoreState* oc = get_core(this, oc_id);
    const uint32_t prev_oc_active = oc ? oc->mt_core_active.exchange(0u, std::memory_order_acq_rel) : 0u;
    struct DrainGuard {
        CoreState* oc;
        uint32_t prev;
        ~DrainGuard() {
            if (oc) {
                oc->restore_mt_active_and_drain(prev);
            }
        }
    } drain_guard{oc, prev_oc_active};
    for (;;) {
        uint32_t pending = mt_mmio_pending_mask.exchange(0u, std::memory_order_acq_rel);
        if (pending == 0u) return;
        for (uint32_t k = 0u; k < num_cores; ++k) {
            if (k == oc_id || (pending & (1u << k)) == 0u) continue;
            MtMmioRequest& req = mt_mmio_reqs[k];
            if (req.state.load(std::memory_order_acquire) != 1u) continue;
            CoreState* wc = get_core(this, k);
            active_core.store(k, std::memory_order_release);
            if (live_state) {
                live_state->current_vtick = live_vtick();
                live_state->current_pc = req.pc;
                live_state->current_cpsr = req.cpsr;
                live_state->active_core = k;
                live_state->cpsr_by_core[k] = req.cpsr;
                live_state->valid_mask |= (1u << k);
            }
            uint32_t woken_mask = 0u;
            bool any_woken = false;
            if (req.is_write) {
                if (ro_mmio_nonempty.load(std::memory_order_relaxed) ||
                    may_hit_ro_range(req.phys_addr, req.size)) {
                    std::lock_guard<std::mutex> lk(ro_mmio_lock);
                    if (!ro_mmio.empty()) {
                        ro_mmio.remove(req.phys_addr & ~3u);
                        ro_mmio_nonempty.store(!ro_mmio.empty(), std::memory_order_relaxed);
                    }
                    if (ro_range_count != 0u) invalidate_ro_ranges_covering(req.phys_addr, req.size);
                }
                if (mmio_write_cb) {
                    bump_stat(mmio_stats.upcall_writes);
                    std::lock_guard<std::mutex> gic_lk(gic_lock);
                    std::unique_lock<std::mutex> timer_lk(timer_lock, std::defer_lock);
                    if (is_timer_addr(req.phys_addr)) timer_lk.lock();
                    mt_owner_in_mmio_cb = true;
                    if (wc) wc->in_mmio_callback = true;
                    mmio_write_cb(mmio_user, req.phys_addr, req.size, req.write_val);
                    if (wc) wc->in_mmio_callback = false;
                    mt_owner_in_mmio_cb = false;
                    if (wc) any_woken = wc->sync_gic_irq_pending_all_locked(woken_mask);
                }
            } else {
                if (mmio_read_cb) {
                    bump_stat(mmio_stats.upcall_reads);
                    std::lock_guard<std::mutex> gic_lk(gic_lock);
                    std::unique_lock<std::mutex> timer_lk(timer_lock, std::defer_lock);
                    if (is_timer_addr(req.phys_addr)) timer_lk.lock();
                    mt_owner_in_mmio_cb = true;
                    if (wc) wc->in_mmio_callback = true;
                    req.read_result = mmio_read_cb(mmio_user, req.phys_addr, req.size);
                    if (wc) wc->in_mmio_callback = false;
                    mt_owner_in_mmio_cb = false;
                    if (wc) any_woken = wc->sync_gic_irq_pending_all_locked(woken_mask);
                }
            }
            if (wc && any_woken) {
                wc->notify_mt_irq_targets(woken_mask);
            }
            active_core.store(oc_id, std::memory_order_release);
            req.state.store(2u, std::memory_order_seq_cst);
            if (req.parked.load(std::memory_order_seq_cst) != 0u) {
                std::lock_guard<std::mutex> lk(mt_pool_mutex);
                mt_mmio_done_cv[k].notify_one();
            }
        }
    }
}

/* ============================================================================
 * C ABI Implementation
 * ============================================================================ */

extern "C" {

FUJI_DYN_EXPORT uint32_t fuji_dyn_abi_version(void) {
    return FUJI_DYN_ABI_VERSION;
}

FUJI_DYN_EXPORT FujiDynEngine* fuji_dyn_create(uint32_t num_cores, uint32_t cbar_base) {
    if (num_cores == 0u || num_cores > FUJI_DYN_MAX_CORES) return nullptr;
    auto engine = std::make_unique<FujiDynEngine>();
    engine->num_cores = num_cores;
    engine->cbar_base = cbar_base;
    if (const char* prof_env = std::getenv("FUJI_CPU_PROFILE")) {
        if (std::strcmp(prof_env, "spx4_strict") == 0 ||
            std::strcmp(prof_env, "SPX4_STRICT") == 0 ||
            std::strcmp(prof_env, "1") == 0) {
            engine->cpu_profile = FUJI_CPU_PROFILE_SPX4_STRICT;
        }
    }
    engine->exclusive_monitor = std::make_unique<Dynarmic::ExclusiveMonitor>(num_cores);
    engine->fastmem.init(num_cores);
#if defined(__linux__)
    fuji_sig_before_jit_create();
#endif
    engine->shared_pt_watch_state = std::make_unique<std::array<std::atomic<uint8_t>, (1u << 20)>>();
    engine->cores.resize(num_cores);
    // Construct Core 0 on caller thread first so Dynarmic's global signal handler singleton
    // initializes single-threaded, then construct remaining cores in parallel.
    engine->cores[0] = std::make_unique<CoreState>(engine.get(), 0u);
    if (num_cores > 1u) {
        std::vector<std::thread> init_threads;
        init_threads.reserve(num_cores - 1u);
        for (uint32_t i = 1u; i < num_cores; ++i) {
            init_threads.emplace_back([eng = engine.get(), i]() {
                eng->cores[i] = std::make_unique<CoreState>(eng, i);
            });
        }
        for (auto& t : init_threads) {
            t.join();
        }
    }
    {
        std::array<const ArmMmuTlb*, FUJI_DYN_MAX_CORES> peer_mmus{};
        for (uint32_t i = 0; i < num_cores; ++i) {
            peer_mmus[i] = &engine->cores[i]->mmu;
        }
        for (uint32_t i = 0; i < num_cores; ++i) {
            CoreState* cs = engine->cores[i].get();
            cs->mmu.set_shared_pt_watch(engine->shared_pt_watch_state->data(), static_cast<uint8_t>(1u << i));
            if (engine->fastmem.active()) {
                cs->mmu.set_view_lpae_epoch(&engine->fastmem.views[engine->fastmem.view_index(i)].view_lpae_epoch);
            }
            cs->mmu.set_peer_tlbs(peer_mmus.data(), num_cores);
            cs->mmu.set_on_pt_watch(
                [eng = engine.get(), cs](uint64_t ppage64,
                                           const Dynarmic::A32Sys::ArmMmuTlb::LpaePtWatchMeta* lpae_meta,
                                           bool already_synced) {
                if (eng->fastmem.active()) {
                    if (eng->mt_epoch_active.load(std::memory_order_acquire)) {
                        std::lock_guard<std::mutex> lk(eng->meta_lock);
                        eng->fastmem.on_dynamic_pt_watch(cs->core_id, ppage64, lpae_meta);
                    } else {
                        eng->fastmem.on_dynamic_pt_watch(cs->core_id, ppage64, lpae_meta);
                    }
                }
                if (already_synced || eng->num_cores <= 1u) return;
                const uint32_t p32 = static_cast<uint32_t>(ppage64);
                bool synced = true;
                if (eng->mt_epoch_active.load(std::memory_order_acquire)) {
                    for (auto& cc : eng->cores) {
                        if (cc && cc.get() != cs) {
                            cc->enqueue_pt_unpublish(p32);
                        }
                    }
                    synced = eng->broadcast_xcore_op_mt(cs->core_id, CoreState::XCORE_PT_WATCH_SYNC);
                    if (!synced) {
                        cs->deferred_pt_watch_sync_pages.push_back(ppage64);
                    }
                } else {
                    for (auto& cc : eng->cores) {
                        if (cc && cc.get() != cs) {
                            cc->mmu.unpublish_phys_page(p32);
                        }
                    }
                }
                if (synced) {
                    cs->mmu.mark_pt_watch_synced_64(ppage64);
                }
            });
        }
    }
#if defined(__linux__)
    fuji_sig_after_jit_create();
    fuji_apply_thp_to_jit_code_caches();
#endif
    return engine.release();
}

FUJI_DYN_EXPORT void fuji_dyn_destroy(FujiDynEngine* engine) {
    if (!engine) return;
    delete engine;
#if defined(__linux__)
    fuji_sig_on_engine_destroy();
#endif
}

FUJI_DYN_EXPORT void fuji_dyn_reset_core(FujiDynEngine* engine, uint32_t core) {
    if (auto* c = get_core(engine, core)) {
        c->reset_arch_state();
        engine->fastmem.reset_core_view(core);
    }
}

FUJI_DYN_EXPORT int32_t fuji_dyn_map_ram(FujiDynEngine* engine, uint32_t phys_base, uint32_t size, void* host_ptr, uint32_t perms) {
    if (!engine) return -1;
    void* effective_ptr = host_ptr;
    bool fastmem_backed = false;
    if (effective_ptr == nullptr) {
        if (!engine->fastmem.active()) return -3;
        uint8_t* fm_rw = engine->fastmem.map_backing(phys_base, size, perms);
        if (fm_rw == nullptr) return -3;
        effective_ptr = fm_rw;
        fastmem_backed = true;
    }
    int32_t rc = engine->bus.map_ram(phys_base, size, effective_ptr, perms);
    if (rc == 0) {
        for (auto& c : engine->cores) {
            if (c) c->mmu.flush();
        }
        engine->fastmem.invalidate_all();
    } else if (fastmem_backed) {
        engine->fastmem.unmap_backing(phys_base, size);
    }
    return rc;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_unmap_ram(FujiDynEngine* engine, uint32_t phys_base, uint32_t size) {
    if (!engine) return -1;
    int32_t rc = engine->bus.unmap_ram(phys_base, size);
    if (rc == 0) {
        engine->fastmem.unmap_backing(phys_base, size);
        for (auto& c : engine->cores) {
            if (c) {
                c->mmu.flush();
                c->clear_jit_cache(engine->fastmem.jit_stats.clear_host_api);
            }
        }
        engine->fastmem.invalidate_all(true);
    }
    return rc;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_map_ram64(FujiDynEngine* engine, uint64_t phys_base, uint64_t size, void* host_ptr, uint32_t perms) {
    if (!engine || size == 0u || phys_base >= PHYS_ADDR_LIMIT || size > (PHYS_ADDR_LIMIT - phys_base)) return -1;
    if (phys_base < PHYS_ADDR_32BIT && (phys_base + size) <= PHYS_ADDR_32BIT) {
        return fuji_dyn_map_ram(engine, static_cast<uint32_t>(phys_base), static_cast<uint32_t>(size), host_ptr, perms);
    }
    void* effective_ptr = host_ptr;
    uint8_t* owned_ptr = nullptr;
    bool fastmem_backed = false;
    if (effective_ptr == nullptr) {
        if (engine->fastmem.active() && (phys_base & 0xFFFull) == 0u && (size & 0xFFFull) == 0u) {
            uint8_t* fm_rw = engine->fastmem.map_backing64(phys_base, size, perms);
            if (fm_rw != nullptr) {
                effective_ptr = fm_rw;
                fastmem_backed = true;
            }
        }
        if (effective_ptr == nullptr) {
            if (phys_base < PHYS_ADDR_32BIT) return -1;
            owned_ptr = alloc_demand_zero_ram(size);
            if (owned_ptr == nullptr) return -3;
            effective_ptr = owned_ptr;
        }
    } else if (phys_base < PHYS_ADDR_32BIT) {
        return -1; /* Caller-owned pointer cannot straddle 4 GiB Fastmem boundary */
    }
    const int32_t rc = engine->bus.map_ram(phys_base, size, effective_ptr, perms);
    if (rc == 0) {
        if (owned_ptr != nullptr) {
            engine->high_ram_backings.push_back(HighRamBacking{phys_base, size, owned_ptr});
        }
        for (auto& c : engine->cores) {
            if (c) c->mmu.flush();
        }
        if (phys_base < PHYS_ADDR_32BIT) {
            engine->fastmem.invalidate_all();
        }
    } else {
        if (fastmem_backed) engine->fastmem.unmap_backing64(phys_base, size);
        if (owned_ptr != nullptr) free_demand_zero_ram(owned_ptr, size);
    }
    return rc;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_unmap_ram64(FujiDynEngine* engine, uint64_t phys_base, uint64_t size) {
    if (!engine || size == 0u || phys_base >= PHYS_ADDR_LIMIT || size > (PHYS_ADDR_LIMIT - phys_base)) return -1;
    if (phys_base < PHYS_ADDR_32BIT && (phys_base + size) <= PHYS_ADDR_32BIT) {
        return fuji_dyn_unmap_ram(engine, static_cast<uint32_t>(phys_base), static_cast<uint32_t>(size));
    }
    const int32_t rc = engine->bus.unmap_ram(phys_base, size);
    if (rc == 0) {
        (void)engine->fastmem.unmap_backing64(phys_base, size);
        for (auto it = engine->high_ram_backings.begin(); it != engine->high_ram_backings.end(); ++it) {
            if (it->phys_base == phys_base && it->size == size) {
                free_demand_zero_ram(it->ptr, it->size);
                engine->high_ram_backings.erase(it);
                break;
            }
        }
        for (auto& c : engine->cores) {
            if (c) {
                c->mmu.flush();
                c->clear_jit_cache(engine->fastmem.jit_stats.clear_host_api);
            }
        }
        if (phys_base < PHYS_ADDR_32BIT) {
            engine->fastmem.invalidate_all(true);
        }
    }
    return rc;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_map_mmio(FujiDynEngine* engine, uint32_t phys_base, uint32_t size) {
    if (!engine) return -1;
    int32_t rc = engine->bus.map_mmio(phys_base, size);
    if (rc == 0) {
        for (auto& c : engine->cores) {
            if (c) c->mmu.flush();
        }
        engine->fastmem.invalidate_all();
    }
    return rc;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_unmap_mmio(FujiDynEngine* engine, uint32_t phys_base, uint32_t size) {
    if (!engine) return -1;
    int32_t rc = engine->bus.unmap_mmio(phys_base, size);
    if (rc == 0) {
        for (auto& c : engine->cores) {
            if (c) c->mmu.flush();
        }
        engine->fastmem.invalidate_all();
    }
    return rc;
}

FUJI_DYN_EXPORT void fuji_dyn_set_mmio_callbacks(FujiDynEngine* engine, FujiDynMmioReadFn read_cb, FujiDynMmioWriteFn write_cb, void* user) {
    if (!engine) return;
    engine->mmio_read_cb = read_cb;
    engine->mmio_write_cb = write_cb;
    engine->mmio_user = user;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_mem_read(FujiDynEngine* engine, uint32_t phys_addr, void* dst, uint32_t size) {
    if (!engine || (!dst && size > 0)) return -1;
    if (!engine->fastmem.dual_view && engine->fastmem.active() && size > 0u) {
        engine->fastmem.ensure_host_rw_range(phys_addr, size);
    }
    return engine->bus.mem_read(phys_addr, dst, size);
}

FUJI_DYN_EXPORT int32_t fuji_dyn_mem_write(FujiDynEngine* engine, uint32_t phys_addr, const void* src, uint32_t size) {
    if (!engine || (!src && size > 0)) return -1;
    if (!engine->fastmem.dual_view && engine->fastmem.active() && size > 0u) {
        engine->fastmem.ensure_host_rw_range(phys_addr, size);
    }
    int32_t rc = engine->bus.mem_write(phys_addr, src, size);
    if (rc == 0 && size > 0) {
        const bool mt = engine->mt_epoch_active.load(std::memory_order_acquire);
        if (engine->has_code_pages(phys_addr, size)) {
            engine->mark_smc_dirty_global();
        }
        const uint32_t caller_core = engine->mt_owner_in_mmio_cb
            ? engine->mt_owner_core
            : engine->active_core.load(std::memory_order_acquire);
        for (auto& c : engine->cores) {
            if (!c) continue;
            if ((c->cp15.sctlr & 1u) != 0u) {
                /* Check if host write touched active page tables */
                uint32_t first_p = phys_addr >> 12;
                uint32_t last_p = (phys_addr + size - 1u) >> 12;
                auto check_range_touches_pt = [&](const CoreState* cc) -> bool {
                    if (cc->cp15.is_lpae()) {
                        const uint64_t t0p = (cc->cp15.ttbr0_64 & 0xFFFFFFFFFFull) >> 12;
                        const uint64_t t1p = (cc->cp15.ttbr1_64 & 0xFFFFFFFFFFull) >> 12;
                        if ((first_p <= t0p && t0p <= last_p) || (first_p <= t1p && t1p <= last_p)) {
                            return true;
                        }
                    } else {
                        const uint32_t n = cc->cp15.ttbcr & 7u;
                        const uint32_t ttbr0_mask = (0xFFFFC000u >> n) & 0xFFFFFF80u;
                        const uint32_t l1_p = (cc->cp15.ttbr0 & ttbr0_mask) >> 12;
                        if (last_p >= l1_p && first_p <= l1_p + 3u) return true;
                    }
                    if (engine->fastmem.has_watched_pt_in_range(cc->core_id, first_p, last_p)) {
                        return true;
                    }
                    if (!engine->fastmem.active()) return true;
                    return false;
                };
                bool touched_pt = false;
                if (mt) {
                    const bool is_stopped_caller = (c->core_id == caller_core && engine->mt_owner_in_mmio_cb);
                    {
                        std::lock_guard<std::mutex> lk(engine->meta_lock);
                        touched_pt = check_range_touches_pt(c.get());
                        if (!touched_pt && is_stopped_caller && (last_p - first_p) <= 64u) {
                            for (uint32_t p = first_p; p <= last_p; ++p) {
                                if (c->mmu.is_watched_pt_page_64(p)) { touched_pt = true; break; }
                            }
                        }
                        if (touched_pt) {
                            engine->fastmem.invalidate_core(c->core_id);
                            if (!is_stopped_caller) {
                                c->pending_xcore_ops.fetch_or(
                                    CoreState::XCORE_TLB_FLUSH_ALL | CoreState::XCORE_FASTMEM_RESYNC,
                                    std::memory_order_acq_rel);
                                if (c->jit) c->jit->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
                            }
                        }
                    }
                    if (touched_pt && is_stopped_caller) {
                        c->mmu.flush();
                    }
                    continue;
                }
                if (last_p - first_p <= 64u) {
                    for (uint32_t p = first_p; p <= last_p; ++p) {
                        if (c->mmu.is_watched_pt_page_64(p)) { touched_pt = true; break; }
                    }
                    if (!touched_pt) {
                        touched_pt = engine->fastmem.has_watched_pt_in_range(c->core_id, first_p, last_p);
                    }
                } else {
                    touched_pt = check_range_touches_pt(c.get());
                }
                if (touched_pt) {
                    c->mmu.flush();
                    engine->fastmem.invalidate_core(c->core_id);
                }
            }
        }
    }
    return rc;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_mem_read64(FujiDynEngine* engine, uint64_t phys_addr, void* dst, uint32_t size) {
    if (!engine || (!dst && size > 0)) return -1;
    if (phys_addr < PHYS_ADDR_32BIT && (phys_addr + size) <= PHYS_ADDR_32BIT) {
        return fuji_dyn_mem_read(engine, static_cast<uint32_t>(phys_addr), dst, size);
    }
    return engine->bus.mem_read(phys_addr, dst, size);
}

FUJI_DYN_EXPORT int32_t fuji_dyn_mem_write64(FujiDynEngine* engine, uint64_t phys_addr, const void* src, uint32_t size) {
    if (!engine || (!src && size > 0)) return -1;
    if (phys_addr < PHYS_ADDR_32BIT && (phys_addr + size) <= PHYS_ADDR_32BIT) {
        return fuji_dyn_mem_write(engine, static_cast<uint32_t>(phys_addr), src, size);
    }
    const int32_t rc = engine->bus.mem_write(phys_addr, src, size);
    if (rc == 0 && size > 0u) {
        const uint64_t first_p = phys_addr >> 12;
        const uint64_t last_p = (phys_addr + size - 1ull) >> 12;
        for (auto& c : engine->cores) {
            if (!c || (c->cp15.sctlr & 1u) == 0u) continue;
            bool touched_pt = false;
            if (last_p - first_p <= 64ull) {
                for (uint64_t p = first_p; p <= last_p; ++p) {
                    if (c->mmu.is_watched_pt_page_64(p)) { touched_pt = true; break; }
                }
            } else {
                touched_pt = true;
            }
            if (touched_pt) {
                c->mmu.flush();
            }
        }
    }
    return rc;
}

FUJI_DYN_EXPORT void fuji_dyn_invalidate_range(FujiDynEngine* engine, uint32_t phys_base, uint32_t size) {
    if (!engine || size == 0) return;
    if (!engine->has_code_pages(phys_base, size) &&
        !engine->exec_vpages.has_range(phys_base, size) &&
        !engine->exec_ppages.has_range(phys_base, size)) {
        return;
    }
    std::vector<uint32_t> alias_vpages;
    bool alias_overflow = false;
    auto collect_aliases_and_clear = [&]() -> bool {
        if (!engine->has_and_clear_code_pages(phys_base, size, &alias_vpages, &alias_overflow)) {
            return false;
        }
        engine->fastmem.invalidate_all(true);
        return true;
    };
    const uint64_t end_phys = static_cast<uint64_t>(phys_base) + size;
    auto alias_outside_phys = [&](uint32_t vp) {
        const uint32_t ava = vp << 12;
        return ava < phys_base || static_cast<uint64_t>(ava) >= end_phys;
    };

    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lk(engine->meta_lock);
            if (!collect_aliases_and_clear()) return;
            if (alias_overflow || alias_vpages.size() > 64u) {
                engine->clear_code_pages();
            }
        }
        const uint32_t caller = engine->mt_owner_in_mmio_cb
            ? engine->mt_owner_core
            : engine->active_core.load(std::memory_order_acquire);
        if (alias_overflow || alias_vpages.size() > 64u) {
            if (auto* cc = get_core(engine, caller)) {
                cc->clear_jit_cache(engine->fastmem.jit_stats.clear_host_api);
                cc->pending_xcore_ops.fetch_or(CoreState::XCORE_FASTMEM_RESYNC, std::memory_order_acq_rel);
            }
            engine->broadcast_xcore_op_mt(caller, CoreState::XCORE_ICACHE_CLEAR | CoreState::XCORE_FASTMEM_RESYNC);
            return;
        }
        std::vector<CodeInvalRange> ranges;
        ranges.reserve(1u + alias_vpages.size());
        ranges.push_back(CodeInvalRange{phys_base, size});
        for (uint32_t avp : alias_vpages) {
            if (!alias_outside_phys(avp)) continue;
            const uint32_t ava = avp << 12;
            (void)engine->exec_vpages.has_and_clear_range(ava, 4096u);
            ranges.push_back(CodeInvalRange{ava, 4096u});
        }
        if (auto* cc = get_core(engine, caller)) {
            for (const auto& r : ranges) {
                cc->request_jit_inval(r.va, r.size);
            }
            cc->pending_xcore_ops.fetch_or(CoreState::XCORE_FASTMEM_RESYNC, std::memory_order_acq_rel);
        }
        engine->broadcast_xcore_ranges_inval_mt(
            caller, ranges.data(), static_cast<uint32_t>(ranges.size()), CoreState::XCORE_FASTMEM_RESYNC);
        return;
    }
    if (!collect_aliases_and_clear()) return;
    if (alias_overflow || alias_vpages.size() > 64u) {
        engine->clear_code_pages();
        for (auto& c : engine->cores) {
            if (c) c->clear_jit_cache(engine->fastmem.jit_stats.clear_host_api);
        }
        return;
    }
    for (uint32_t avp : alias_vpages) {
        if (!alias_outside_phys(avp)) continue;
        (void)engine->exec_vpages.has_and_clear_range(avp << 12, 4096u);
    }
    for (auto& c : engine->cores) {
        if (!c || !c->jit) continue;
        c->request_jit_inval(phys_base, size);
        for (uint32_t avp : alias_vpages) {
            if (!alias_outside_phys(avp)) continue;
            c->request_jit_inval(avp << 12, 4096u);
        }
    }
}

FUJI_DYN_EXPORT int32_t fuji_dyn_get_jit_stats(FujiDynEngine* engine, FujiDynJitStats* out) {
    if (!engine || !out) return -1;
    const JitStatsCounters& s = engine->fastmem.jit_stats;
    std::memset(out, 0, sizeof(*out));
    out->jit_clear_total = s.clear_total.load(std::memory_order_relaxed);
    out->jit_clear_iciallu = s.clear_iciallu.load(std::memory_order_relaxed);
    out->jit_clear_pt_dirty = s.clear_pt_dirty.load(std::memory_order_relaxed);
    out->jit_clear_sctlr_tlb = s.clear_sctlr_tlb.load(std::memory_order_relaxed);
    out->jit_clear_host_api = s.clear_host_api.load(std::memory_order_relaxed);
    out->jit_clear_xcore_apply = s.clear_xcore_apply.load(std::memory_order_relaxed);
    out->jit_invalidate_range_total = s.invalidate_range_total.load(std::memory_order_relaxed);
    out->fastmem_invalidate_all_total = s.fastmem_invalidate_all_total.load(std::memory_order_relaxed);
    out->fastmem_mprotect_calls = g_fastmem_mprotect_calls.load(std::memory_order_relaxed);
    out->fastmem_invalidate_nanos = s.fastmem_invalidate_nanos.load(std::memory_order_relaxed);
    out->pt_write_code_dirty_total = s.pt_write_code_dirty_total.load(std::memory_order_relaxed);
    return 0;
}

FUJI_DYN_EXPORT void fuji_dyn_clear_cache(FujiDynEngine* engine) {
    if (!engine) return;
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lk(engine->meta_lock);
            engine->clear_code_pages();
            engine->fastmem.invalidate_all(true);
        }
        const uint32_t caller = engine->mt_owner_in_mmio_cb
            ? engine->mt_owner_core
            : engine->active_core.load(std::memory_order_acquire);
        if (auto* cc = get_core(engine, caller)) {
            cc->clear_jit_cache(engine->fastmem.jit_stats.clear_host_api);
            cc->pending_xcore_ops.fetch_or(CoreState::XCORE_FASTMEM_RESYNC, std::memory_order_acq_rel);
        }
        engine->broadcast_xcore_op_mt(caller, CoreState::XCORE_ICACHE_CLEAR | CoreState::XCORE_FASTMEM_RESYNC);
        return;
    }
    engine->clear_code_pages();
    engine->fastmem.invalidate_all(true);
    for (auto& c : engine->cores) {
        if (c) c->clear_jit_cache(engine->fastmem.jit_stats.clear_host_api);
    }
}

FUJI_DYN_EXPORT void fuji_dyn_flush_tlb(FujiDynEngine* engine, uint32_t core) {
    if (!engine) return;
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        const uint32_t caller = engine->mt_owner_in_mmio_cb
            ? engine->mt_owner_core
            : engine->active_core.load(std::memory_order_acquire);
        if (core == 0xFFFFFFFFu) {
            if (auto* cc = get_core(engine, caller)) {
                cc->pending_xcore_ops.fetch_or(CoreState::XCORE_TLB_FLUSH_ALL, std::memory_order_acq_rel);
            }
            engine->broadcast_xcore_op_mt(caller, CoreState::XCORE_TLB_FLUSH_ALL);
        } else if (auto* c = get_core(engine, core)) {
            c->pending_xcore_ops.fetch_or(CoreState::XCORE_TLB_FLUSH_ALL, std::memory_order_acq_rel);
            if (c->jit) c->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
        }
        return;
    }
    if (core == 0xFFFFFFFFu) {
        for (auto& c : engine->cores) {
            if (c) c->mmu.flush();
        }
    } else if (auto* c = get_core(engine, core)) {
        c->mmu.flush();
    }
}

FUJI_DYN_EXPORT int32_t fuji_dyn_translate(FujiDynEngine* engine, uint32_t core, uint32_t va, uint32_t access, uint32_t* out_pa) {
    auto* c = get_core(engine, core);
    if (!c || !out_pa) return -1;
    auto tr = c->mmu.translate(engine->bus, c->cp15, va, access, c->is_user_mode(), false);
    if (!tr.ok) {
        *out_pa = tr.fault_status;
        return -static_cast<int32_t>(tr.fault_status ? tr.fault_status : 1u);
    }
    *out_pa = static_cast<uint32_t>(tr.phys_addr);
    return 0;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_translate64(FujiDynEngine* engine, uint32_t core, uint32_t va, uint32_t access, uint64_t* out_pa) {
    auto* c = get_core(engine, core);
    if (!c || !out_pa) return -1;
    auto tr = c->mmu.translate(engine->bus, c->cp15, va, access, c->is_user_mode(), false);
    if (!tr.ok) {
        *out_pa = tr.fault_status;
        return -static_cast<int32_t>(tr.fault_status ? tr.fault_status : 1u);
    }
    *out_pa = tr.phys_addr;
    return 0;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_run_fast(FujiDynEngine* engine, uint32_t core,
                                          uint64_t max_ticks, uint64_t current_vtick,
                                          uint32_t irq_pending, FujiDynRunResult* out) {
    auto* c = get_core(engine, core);
    if (!c || !out) return -1;

    std::memset(out, 0, sizeof(FujiDynRunResult));
    engine->active_core.store(core, std::memory_order_release);
    if (current_vtick != engine->current_vtick.load(std::memory_order_acquire)) {
        engine->vtick_subticks = 0u;
    }
    engine->current_vtick.store(current_vtick, std::memory_order_release);

    c->run_budget = max_ticks;
    c->run_executed = 0;
    c->run_base_vtick = current_vtick;
    c->run_base_subticks = engine->vtick_subticks;
    c->run_translated_fetches = 0;
    c->run_fast_mmio_hits = 0;
    c->run_timer_fast_hits = 0;
    c->run_ro_mmio_fast_hits = 0;
    c->run_mmio_write_upcalls = 0;
    c->run_mmio_read_upcalls = 0;
    const uint32_t effective_irq = engine->gic_fastpath.is_active()
        ? (engine->gic_fastpath.core_has_pending(core) ? 1u : 0u)
        : irq_pending;
    c->store_irq_pending(effective_irq);
    if (c->deferred_stop_pending) {
        c->deferred_stop_pending = false;
        c->publish_live_state();
        out->executed_ticks = 0u;
        out->virtual_tick = current_vtick;
        out->stop_pc = c->jit->Regs()[15];
        out->stop_cpsr = c->jit->Cpsr();
        out->stop_reason = c->stop_reason;
        out->stop_insn = c->stop_insn;
        out->fault_addr = c->fault_addr;
        out->fault_status = c->fault_status;
        out->svc_imm = c->svc_imm;
        return 0;
    }
    c->stop_latched = false;
    c->dabt_latched = false;
    c->stop_reason = FUJI_DYN_STOP_QUANTUM;
    c->stop_insn = 0;
    c->fault_addr = 0;
    c->fault_status = 0;
    c->svc_imm = 0;
    c->mmu_ctrl_changed = false;
    c->process_pending_xcore_ops();
    if (c->stop_latched && c->stop_reason == FUJI_DYN_STOP_IRQ &&
        (engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_IRQ) != 0u &&
        engine->gic_fastpath.is_active() && max_ticks > 0u) {
        c->stop_latched = false;
        c->stop_reason = FUJI_DYN_STOP_QUANTUM;
    }

    /* Immediate unmasked IRQ check before executing any instruction */
    if (effective_irq != 0u && (c->jit->Cpsr() & CPSR_I_BIT) == 0u) {
        if ((engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_IRQ) != 0u && engine->gic_fastpath.is_active() && max_ticks > 0u) {
            c->deliver_irq_internal();
        } else {
            out->executed_ticks = 0;
            out->virtual_tick = current_vtick;
            out->stop_pc = c->jit->Regs()[15];
            out->stop_cpsr = c->jit->Cpsr();
            out->stop_reason = FUJI_DYN_STOP_IRQ;
            return 0;
        }
    }

    if (max_ticks == 0u) {
        out->executed_ticks = 0;
        out->virtual_tick = current_vtick;
        out->stop_pc = c->jit->Regs()[15];
        out->stop_cpsr = c->jit->Cpsr();
        out->stop_reason = FUJI_DYN_STOP_QUANTUM;
        return 0;
    }

    /* Resume past a previously hit tracepoint by JIT single-stepping 1 instruction cleanly (#769) */
    if (c->resume_from_tracepoint) {
        const uint32_t cur_pc = c->jit->Regs()[15];
        c->resume_from_tracepoint = false;
        if (engine->has_tracepoints && cur_pc == c->resume_tp_pc && engine->tracepoints.count(cur_pc) != 0) {
            c->jit->ClearHalt(Dynarmic::HaltReason::UserDefined1 |
                              Dynarmic::HaltReason::UserDefined2 |
                              Dynarmic::HaltReason::MemoryAbort);
            c->bypass_tp_once = true;
            c->bypass_tp_pc = cur_pc;
            (FUJI_JIT_RANGE(engine), c->jit->InvalidateCacheRange(cur_pc, 4u));
            c->jit->Step();
            c->bypass_tp_once = false;
            (FUJI_JIT_RANGE(engine), c->jit->InvalidateCacheRange(cur_pc, 4u));
            c->process_pending_xcore_ops();
            c->flush_deferred_xcore_wait();
            if (c->stop_latched && c->stop_reason == FUJI_DYN_STOP_FAULT_DABT &&
                c->should_auto_deliver_dabt()) {
                c->deliver_dabt_internal(c->fault_addr, c->fault_status);
                c->stop_latched = false;
                c->dabt_latched = false;
                c->stop_reason = FUJI_DYN_STOP_QUANTUM;
            }
        }
    }

    while (!c->stop_latched && c->run_executed < c->run_budget) {
        c->sync_fastmem_safe(false);
        c->jit->ClearHalt(Dynarmic::HaltReason::UserDefined1 |
                          Dynarmic::HaltReason::UserDefined2 |
                          Dynarmic::HaltReason::MemoryAbort);
        Dynarmic::HaltReason hr = c->jit->Run();
        c->drain_pending_jit_inval();
        c->flush_deferred_xcore_wait();

        if (c->stop_latched) {
            if (c->stop_reason == FUJI_DYN_STOP_FAULT_DABT &&
                c->should_auto_deliver_dabt()) {
                c->deliver_dabt_internal(c->fault_addr, c->fault_status);
                c->stop_latched = false;
                c->dabt_latched = false;
                c->stop_reason = FUJI_DYN_STOP_QUANTUM;
                continue;
            }
            if (c->stop_reason == FUJI_DYN_STOP_IRQ &&
                (engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_IRQ) != 0u &&
                engine->gic_fastpath.is_active()) {
                if (c->load_irq_pending() != 0u && (c->jit->Cpsr() & CPSR_I_BIT) == 0u) {
                    c->deliver_irq_internal();
                }
                c->stop_latched = false;
                c->stop_reason = FUJI_DYN_STOP_QUANTUM;
                continue;
            }
            break;
        }
        if (Dynarmic::Has(hr, Dynarmic::HaltReason::CacheInvalidation) ||
            Dynarmic::Has(hr, Dynarmic::HaltReason::UserDefined2)) {
            /* Cache invalidation (MMU/ICIALLU) or MMIO tick-flush yield: seamlessly resume */
            continue;
        }
        if (c->run_executed >= c->run_budget) {
            c->stop_reason = FUJI_DYN_STOP_QUANTUM;
            break;
        }
        if (hr != Dynarmic::HaltReason{}) {
            c->stop_reason = FUJI_DYN_STOP_HALT;
            break;
        }
    }

    c->publish_live_state();
    engine->mmio_stats.timer_fast_hits += c->run_timer_fast_hits;
    engine->mmio_stats.ro_mmio_fast_hits += c->run_ro_mmio_fast_hits;
    out->executed_ticks = c->run_executed;
    out->virtual_tick = engine->current_vtick.load(std::memory_order_acquire);
    out->stop_pc = c->jit->Regs()[15];
    out->stop_cpsr = c->jit->Cpsr();
    out->stop_reason = c->stop_latched ? c->stop_reason : static_cast<uint32_t>(FUJI_DYN_STOP_QUANTUM);
    out->stop_insn = c->stop_insn;
    out->fault_addr = c->fault_addr;
    out->fault_status = c->fault_status;
    out->svc_imm = c->svc_imm;
    out->translated_fetches = c->run_translated_fetches;
    out->fast_mmio_hits = c->run_fast_mmio_hits;
    return 0;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_notify_other_deadline(FujiDynEngine* engine, uint64_t next_other_deadline) {
    if (!engine) return 0;
    if (engine->timer_irq_shadow) {
        engine->timer_irq_shadow->next_other_deadline = next_other_deadline;
    }
    if (next_other_deadline == std::numeric_limits<uint64_t>::max()) return 0;
    const uint64_t cur_vtick = engine->live_vtick();
    const uint64_t end_vtick = engine->active_epoch_end_vtick.load(std::memory_order_acquire);
    if (next_other_deadline <= cur_vtick) {
        fuji_dyn_halt_run(engine);
        return 1;
    }
    if (next_other_deadline < end_vtick) {
        if (engine->inline_timer_irq_active()) {
            if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
                /* Wrap up only the current MT epoch cleanly; fuji_dyn_run_cluster_fast re-caps
                 * the next epoch to next_other_deadline inside C++ without a premature Java exit. */
                engine->request_mt_epoch_stop(engine->active_core.load(std::memory_order_acquire));
                return 0;
            }
            const uint32_t ac = engine->active_core.load(std::memory_order_acquire);
            if (ac < engine->num_cores && engine->cores[ac]) {
                CoreState* c = engine->cores[ac].get();
                if (next_other_deadline > c->run_base_vtick) {
                    const uint64_t dt = next_other_deadline - c->run_base_vtick;
                    const uint64_t div = engine->vtick_divider;
                    const uint64_t target_exec = (div <= 1u)
                        ? dt
                        : (dt > (std::numeric_limits<uint64_t>::max() / div)
                            ? std::numeric_limits<uint64_t>::max()
                            : (dt * div > c->run_base_subticks ? (dt * div - c->run_base_subticks) : 0u));
                    if (target_exec < c->run_budget) {
                        c->run_budget = target_exec;
                        engine->active_epoch_end_vtick.store(next_other_deadline, std::memory_order_release);
                        const uint64_t done = c->run_executed + (c->jit ? c->jit->CurrentRunTicks() : 0u);
                        if (done >= c->run_budget) {
                            fuji_dyn_halt_run(engine);
                            return 1;
                        }
                        if (c->jit && c->jit->IsExecuting()) {
                            c->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
                        }
                        return 0;
                    }
                }
            }
        }
        fuji_dyn_halt_run(engine);
        return 1;
    }
    return 0;
}

FUJI_DYN_EXPORT void fuji_dyn_halt_run(FujiDynEngine* engine) {
    if (!engine) return;
    engine->host_halt_requested.store(true, std::memory_order_release);
    const uint32_t cur = engine->active_core.load(std::memory_order_acquire);
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        engine->mt_halt_core.store(cur, std::memory_order_release);
        engine->mt_epoch_stop_requested.store(true, std::memory_order_release);
        for (uint32_t i = 0u; i < engine->num_cores; ++i) {
            if (engine->cores[i] && engine->cores[i]->jit) {
                engine->cores[i]->jit->HaltExecution(Dynarmic::HaltReason::UserDefined1);
            }
        }
        return;
    }
    if (auto* c = get_core(engine, cur)) {
        c->latch_stop(c->in_mmio_callback ? FUJI_DYN_STOP_MMIO_HALT : FUJI_DYN_STOP_HALT);
    }
}

FUJI_DYN_EXPORT void fuji_dyn_set_irq_pending(FujiDynEngine* engine, uint32_t core, uint32_t pending) {
    auto* c = get_core(engine, core);
    if (!c) return;
    c->store_irq_pending(pending);
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        if (pending != 0u) {
            c->pending_xcore_ops.fetch_or(CoreState::XCORE_IRQ_CHECK, std::memory_order_acq_rel);
            if (c->jit) c->jit->HaltExecution(Dynarmic::HaltReason::UserDefined2);
        }
        return;
    }
    if (pending != 0u && c->jit->IsExecuting() && (c->jit->Cpsr() & CPSR_I_BIT) == 0u) {
        c->latch_stop(FUJI_DYN_STOP_IRQ);
    }
}

FUJI_DYN_EXPORT int32_t fuji_dyn_deliver_irq(FujiDynEngine* engine, uint32_t core) {
    auto* c = get_core(engine, core);
    return c ? c->deliver_irq_internal() : -1;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_deliver_fiq(FujiDynEngine* engine, uint32_t core) {
    auto* c = get_core(engine, core);
    return c ? c->deliver_fiq_internal() : -1;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_deliver_svc(FujiDynEngine* engine, uint32_t core) {
    auto* c = get_core(engine, core);
    return c ? c->deliver_svc_internal() : -1;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_deliver_undef(FujiDynEngine* engine, uint32_t core) {
    auto* c = get_core(engine, core);
    return c ? c->deliver_undef_internal() : -1;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_deliver_pabt(FujiDynEngine* engine, uint32_t core, uint32_t far, uint32_t fsr) {
    auto* c = get_core(engine, core);
    return c ? c->deliver_pabt_internal(far, fsr) : -1;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_deliver_dabt(FujiDynEngine* engine, uint32_t core, uint32_t far, uint32_t fsr) {
    auto* c = get_core(engine, core);
    return c ? c->deliver_dabt_internal(far, fsr) : -1;
}

FUJI_DYN_EXPORT void fuji_dyn_set_auto_exceptions(FujiDynEngine* engine, uint32_t enable_mask) {
    if (engine) engine->auto_excp_mask = enable_mask;
}

FUJI_DYN_EXPORT void fuji_dyn_set_wfe_event_mask(FujiDynEngine* engine, uint32_t mask) {
    if (engine) engine->wfe_event_mask.store(mask & 0xFu, std::memory_order_release);
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_wfe_event_mask(FujiDynEngine* engine) {
    return engine ? (engine->wfe_event_mask.load(std::memory_order_acquire) & 0xFu) : 0u;
}

FUJI_DYN_EXPORT void fuji_dyn_set_tracepoints(FujiDynEngine* engine, const uint32_t* pcs, uint32_t count) {
    if (!engine) return;
    engine->tracepoints.clear();
    if (pcs && count > 0) {
        for (uint32_t i = 0; i < count; ++i) {
            engine->tracepoints.insert(pcs[i]);
        }
    }
    engine->has_tracepoints = !engine->tracepoints.empty();
    for (auto& c : engine->cores) {
        if (c && c->jit) (FUJI_JIT_CLEAR(engine, clear_host_api), c->jit->ClearCache());
    }
}

FUJI_DYN_EXPORT void fuji_dyn_set_cntfrq(FujiDynEngine* engine, uint32_t freq_hz) {
    if (!engine) return;
    for (auto& c : engine->cores) {
        if (c) c->cp15.cntfrq = freq_hz;
    }
}

FUJI_DYN_EXPORT void fuji_dyn_set_vtick_divider(FujiDynEngine* engine, uint32_t divider) {
    if (!engine) return;
    const uint32_t d = (divider < 1u) ? 1u : divider;
    engine->vtick_divider = d;
    engine->vtick_subticks = 0u;
    if (d > 1u && (d & (d - 1u)) == 0u) {
        uint32_t sh = 0u;
        uint32_t tmp = d;
        while (tmp > 1u) { tmp >>= 1u; ++sh; }
        engine->vtick_shift = sh;
        engine->vtick_mask = d - 1u;
    } else {
        engine->vtick_shift = 0u;
        engine->vtick_mask = 0u;
    }
}

FUJI_DYN_EXPORT void fuji_dyn_clear_exclusive(FujiDynEngine* engine, uint32_t core) {
    if (!engine) return;
    if (core == 0xFFFFFFFFu) {
        engine->exclusive_monitor->Clear();
        for (auto& c : engine->cores) {
            if (c && c->jit) c->jit->ClearExclusiveState();
        }
    } else if (auto* c = get_core(engine, core)) {
        engine->exclusive_monitor->ClearProcessor(core);
        c->jit->ClearExclusiveState();
    }
}

/* ---- Register & CP15 accessors ---- */

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_reg(FujiDynEngine* engine, uint32_t core, uint32_t reg) {
    auto* c = get_core(engine, core);
    if (!c || reg >= 16u) return 0u;
    return c->jit->Regs()[reg];
}

FUJI_DYN_EXPORT void fuji_dyn_set_reg(FujiDynEngine* engine, uint32_t core, uint32_t reg, uint32_t value) {
    auto* c = get_core(engine, core);
    if (!c || reg >= 16u) return;
    c->jit->Regs()[reg] = value;
}

FUJI_DYN_EXPORT void fuji_dyn_get_regs(FujiDynEngine* engine, uint32_t core, uint32_t out_regs[16]) {
    auto* c = get_core(engine, core);
    if (!c || !out_regs) return;
    const auto& r = c->jit->Regs();
    std::memcpy(out_regs, r.data(), 16u * sizeof(uint32_t));
}

FUJI_DYN_EXPORT void fuji_dyn_set_regs(FujiDynEngine* engine, uint32_t core, const uint32_t in_regs[16]) {
    auto* c = get_core(engine, core);
    if (!c || !in_regs) return;
    auto& r = c->jit->Regs();
    std::memcpy(r.data(), in_regs, 16u * sizeof(uint32_t));
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_cpsr(FujiDynEngine* engine, uint32_t core) {
    auto* c = get_core(engine, core);
    return c ? c->jit->Cpsr() : 0u;
}

FUJI_DYN_EXPORT void fuji_dyn_set_cpsr(FujiDynEngine* engine, uint32_t core, uint32_t value) {
    auto* c = get_core(engine, core);
    if (!c) return;
    uint32_t old_cpsr = c->jit->Cpsr();
    uint32_t old_mode = old_cpsr & CPSR_M_MASK;
    uint32_t new_mode = value & CPSR_M_MASK;
    if (is_valid_arm_mode(new_mode) && new_mode != old_mode) {
        c->banked.switch_mode(old_mode, new_mode, c->jit->Regs());
        if ((old_mode == FUJI_DYN_MODE_USR) != (new_mode == FUJI_DYN_MODE_USR)) {
            c->mmu.flush();
            engine->fastmem.invalidate_core(core);
        }
    }
    c->jit->SetCpsr(value);
    c->sync_vfp_enable_state();
    c->publish_live_state();
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_spsr(FujiDynEngine* engine, uint32_t core) {
    auto* c = get_core(engine, core);
    if (!c) return 0u;
    return c->banked.get_spsr(c->jit->Cpsr() & CPSR_M_MASK);
}

FUJI_DYN_EXPORT void fuji_dyn_set_spsr(FujiDynEngine* engine, uint32_t core, uint32_t value) {
    auto* c = get_core(engine, core);
    if (!c) return;
    c->banked.set_spsr(c->jit->Cpsr() & CPSR_M_MASK, value);
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_banked_reg(FujiDynEngine* engine, uint32_t core, uint32_t mode, uint32_t reg) {
    auto* c = get_core(engine, core);
    if (!c) return 0u;
    return c->banked.get_banked(c->jit->Cpsr() & CPSR_M_MASK, c->jit->Regs(), mode, reg);
}

FUJI_DYN_EXPORT void fuji_dyn_set_banked_reg(FujiDynEngine* engine, uint32_t core, uint32_t mode, uint32_t reg, uint32_t value) {
    auto* c = get_core(engine, core);
    if (!c) return;
    c->banked.set_banked(c->jit->Cpsr() & CPSR_M_MASK, c->jit->Regs(), mode, reg, value);
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_cp15(FujiDynEngine* engine, uint32_t core, uint32_t opc1, uint32_t crn, uint32_t crm, uint32_t opc2) {
    auto* c = get_core(engine, core);
    if (!c) return 0u;
    if (opc1 == 0u && crn == 10u && crm == 3u) {
        if (opc2 == 0u) return c->cp15.amair0;
        if (opc2 == 1u) return c->cp15.amair1;
    }
    Cp15HostHooks hooks;
    hooks.get_virtual_tick = [engine]() -> uint64_t { return engine->current_vtick.load(std::memory_order_acquire); };
    return cp15_read_reg(c->cp15, hooks, opc1, crn, crm, opc2);
}

FUJI_DYN_EXPORT void fuji_dyn_set_cp15(FujiDynEngine* engine, uint32_t core, uint32_t opc1, uint32_t crn, uint32_t crm, uint32_t opc2, uint32_t value) {
    auto* c = get_core(engine, core);
    if (!c) return;
    if (opc1 == 0u && crn == 2u && crm == 0u) {
        if (opc2 == 0u) c->cp15.ttbr0_64 = static_cast<uint64_t>(value);
        else if (opc2 == 1u) c->cp15.ttbr1_64 = static_cast<uint64_t>(value);
    } else if (opc1 == 0u && crn == 7u && crm == 4u && opc2 == 0u) {
        c->cp15.par_64 = static_cast<uint64_t>(value);
    } else if (opc1 == 0u && crn == 10u && crm == 3u) {
        if (opc2 == 0u) { c->cp15.amair0 = value; return; }
        if (opc2 == 1u) { c->cp15.amair1 = value; return; }
    }
    Cp15HostHooks hooks;
    hooks.on_tlb_flush = [engine, c](bool all_cores) {
        if (all_cores) {
            for (auto& cc : engine->cores) if (cc) cc->mmu.flush();
        } else {
            c->mmu.flush();
        }
    };
    hooks.on_icache_invalidate = [engine, c](bool all_cores) {
        if (all_cores) {
            for (auto& cc : engine->cores) if (cc && cc->jit) (FUJI_JIT_CLEAR(engine, clear_host_api), cc->jit->ClearCache());
        } else if (c->jit) {
            (FUJI_JIT_CLEAR(engine, clear_host_api), c->jit->ClearCache());
        }
    };
    hooks.get_virtual_tick = [engine]() -> uint64_t { return engine->current_vtick.load(std::memory_order_acquire); };
    hooks.translate_for_ats = [engine, c](uint32_t va, uint32_t access, bool user_mode) -> uint32_t {
        const uint64_t p64 = c->mmu.translate_for_ats_64(engine->bus, c->cp15, va, access, user_mode);
        c->cp15.par_64 = p64;
        c->cp15.par = static_cast<uint32_t>(p64);
        return static_cast<uint32_t>(p64);
    };
    cp15_write_reg(c->cp15, hooks, opc1, crn, crm, opc2, value, false);
    if (engine->cpu_profile == FUJI_CPU_PROFILE_SPX4_STRICT &&
        opc1 == 0u && crn == 1u && crm == 0u && opc2 == 2u) {
        c->cp15.cpacr |= (1u << 31) | (1u << 30);
    }
    c->sync_vfp_enable_state();
    engine->fastmem.mark_cp15_dirty_from_host(core, (c->cp15.sctlr & 1u) != 0u);
}

FUJI_DYN_EXPORT uint64_t fuji_dyn_get_cp15_64(FujiDynEngine* engine, uint32_t core, uint32_t opc1, uint32_t crm) {
    auto* c = get_core(engine, core);
    return c ? c->cp15_coproc->read_64(opc1, crm) : 0u;
}

FUJI_DYN_EXPORT void fuji_dyn_set_cp15_64(FujiDynEngine* engine, uint32_t core, uint32_t opc1, uint32_t crm, uint64_t value) {
    if (auto* c = get_core(engine, core)) {
        c->cp15_coproc->write_64(opc1, crm, value);
    }
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_ext_reg(FujiDynEngine* engine, uint32_t core, uint32_t index) {
    auto* c = get_core(engine, core);
    if (!c) return 0u;
    if (index < 64u) return c->jit->ExtRegs()[index];
    if (index == FUJI_DYN_EXT_FPSCR) return c->jit->Fpscr();
    if (index == FUJI_DYN_EXT_FPEXC) return c->cp15.fpexc;
    return 0u;
}

FUJI_DYN_EXPORT void fuji_dyn_set_ext_reg(FujiDynEngine* engine, uint32_t core, uint32_t index, uint32_t value) {
    auto* c = get_core(engine, core);
    if (!c) return;
    if (index < 64u) {
        c->jit->ExtRegs()[index] = value;
    } else if (index == FUJI_DYN_EXT_FPSCR) {
        c->jit->SetFpscr(value);
    } else if (index == FUJI_DYN_EXT_FPEXC) {
        c->cp15.fpexc = value;
        c->sync_vfp_enable_state();
    }
}

FUJI_DYN_EXPORT uint64_t fuji_dyn_get_dreg(FujiDynEngine* engine, uint32_t core, uint32_t d_index) {
    auto* c = get_core(engine, core);
    if (!c || d_index >= 32u) return 0u;
    const auto& ext = c->jit->ExtRegs();
    return static_cast<uint64_t>(ext[d_index * 2u]) | (static_cast<uint64_t>(ext[d_index * 2u + 1u]) << 32);
}

FUJI_DYN_EXPORT void fuji_dyn_set_dreg(FujiDynEngine* engine, uint32_t core, uint32_t d_index, uint64_t value) {
    auto* c = get_core(engine, core);
    if (!c || d_index >= 32u) return;
    auto& ext = c->jit->ExtRegs();
    ext[d_index * 2u] = static_cast<uint32_t>(value);
    ext[d_index * 2u + 1u] = static_cast<uint32_t>(value >> 32);
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_fpscr(FujiDynEngine* engine, uint32_t core) {
    auto* c = get_core(engine, core);
    return c ? c->jit->Fpscr() : 0u;
}

FUJI_DYN_EXPORT void fuji_dyn_set_fpscr(FujiDynEngine* engine, uint32_t core, uint32_t value) {
    if (auto* c = get_core(engine, core)) c->jit->SetFpscr(value);
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_fpexc(FujiDynEngine* engine, uint32_t core) {
    auto* c = get_core(engine, core);
    return c ? c->cp15.fpexc : 0u;
}

FUJI_DYN_EXPORT void fuji_dyn_set_fpexc(FujiDynEngine* engine, uint32_t core, uint32_t value) {
    if (auto* c = get_core(engine, core)) {
        c->cp15.fpexc = value;
        c->sync_vfp_enable_state();
    }
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_current_pc(FujiDynEngine* engine, uint32_t core) {
    auto* c = get_core(engine, core);
    return c ? c->jit->Regs()[15] : 0u;
}

FUJI_DYN_EXPORT uint64_t fuji_dyn_get_current_vtick(FujiDynEngine* engine) {
    return engine ? engine->live_vtick() : 0u;
}

/* ---- Native C++ MMIO Read Fastpaths ---- */

FUJI_DYN_EXPORT void fuji_dyn_set_timer_shadow(FujiDynEngine* engine, uint32_t phys_base, const FujiDynTimerShadow* shadow) {
    if (!engine) return;
    std::unique_lock<std::mutex> lk(engine->timer_lock, std::defer_lock);
    if (engine->mt_epoch_active.load(std::memory_order_acquire) && !engine->mt_owner_in_mmio_cb) lk.lock();
    if (!shadow) {
        engine->timer_bank.disable();
        return;
    }
    engine->timer_bank.configure(phys_base, shadow->active != 0u);
    for (uint32_t i = 0; i < FUJI_DYN_TIMER_CHANNELS; ++i) {
        TimerShadowChannel ch;
        ch.stored = shadow->channels[i].stored;
        ch.reload = shadow->channels[i].reload;
        ch.deadline = shadow->channels[i].deadline;
        ch.enabled = shadow->channels[i].enabled;
        ch.has_deadline = shadow->channels[i].has_deadline;
        engine->timer_bank.set_channel(i, ch);
    }
}

FUJI_DYN_EXPORT void fuji_dyn_set_timer_shadow_ptr(FujiDynEngine* engine, uint32_t phys_base, const FujiDynTimerShadow* shared_shadow) {
    if (!engine) return;
    std::unique_lock<std::mutex> lk(engine->timer_lock, std::defer_lock);
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) lk.lock();
    engine->shared_timer_base = phys_base;
    engine->shared_timer_shadow = shared_shadow;
}

FUJI_DYN_EXPORT void fuji_dyn_clear_timer_shadow(FujiDynEngine* engine) {
    if (!engine) return;
    std::unique_lock<std::mutex> lk(engine->timer_lock, std::defer_lock);
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) lk.lock();
    engine->timer_bank.reset();
    engine->shared_timer_base = 0u;
    engine->shared_timer_shadow = nullptr;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_set_ro_mmio_word(FujiDynEngine* engine, uint32_t phys_addr, uint32_t value) {
    if (!engine) return -1;
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
        const int32_t rc = engine->ro_mmio.insert(phys_addr, value);
        engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_release);
        return rc;
    }
    const int32_t rc = engine->ro_mmio.insert(phys_addr, value);
    engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_release);
    return rc;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_set_ro_mmio_batch(FujiDynEngine* engine, const uint32_t* addrs, const uint32_t* vals, uint32_t count) {
    if (!engine || (!addrs && count > 0u) || (!vals && count > 0u)) return -1;
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
        int32_t inserted = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (engine->ro_mmio.insert(addrs[i], vals[i]) == 0) ++inserted;
        }
        engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_release);
        return inserted;
    }
    int32_t inserted = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (engine->ro_mmio.insert(addrs[i], vals[i]) == 0) ++inserted;
    }
    engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_release);
    return inserted;
}

FUJI_DYN_EXPORT void fuji_dyn_remove_ro_mmio_word(FujiDynEngine* engine, uint32_t phys_addr) {
    if (!engine) return;
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
        engine->ro_mmio.remove(phys_addr);
        engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_release);
        return;
    }
    engine->ro_mmio.remove(phys_addr);
    engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_release);
}

FUJI_DYN_EXPORT void fuji_dyn_clear_ro_mmio_range(FujiDynEngine* engine, uint32_t phys_base, uint32_t size) {
    if (!engine) return;
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
        engine->ro_mmio.clear_range(phys_base, size);
        engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_release);
        return;
    }
    engine->ro_mmio.clear_range(phys_base, size);
    engine->ro_mmio_nonempty.store(!engine->ro_mmio.empty(), std::memory_order_release);
}

FUJI_DYN_EXPORT void fuji_dyn_clear_ro_mmio(FujiDynEngine* engine) {
    if (!engine) return;
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
        engine->ro_mmio.clear_all();
        engine->ro_mmio_nonempty.store(false, std::memory_order_release);
        return;
    }
    engine->ro_mmio.clear_all();
    engine->ro_mmio_nonempty.store(false, std::memory_order_release);
}

FUJI_DYN_EXPORT int32_t fuji_dyn_add_ro_mmio_range(FujiDynEngine* engine, uint32_t phys_base, uint32_t size, const uint8_t* host_ptr) {
    if (!engine || size == 0u) return -1;
    std::unique_lock<std::mutex> lk(engine->ro_mmio_lock, std::defer_lock);
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) lk.lock();
    for (uint32_t i = 0; i < engine->ro_range_count; ++i) {
        if (engine->ro_ranges[i].phys_base == phys_base && engine->ro_ranges[i].size == size) {
            engine->ro_ranges[i].host_ptr = host_ptr;
            return 0;
        }
    }
    if (engine->ro_range_count >= FUJI_DYN_RO_MMIO_RANGES) return -2;
    engine->ro_ranges[engine->ro_range_count++] = RoMmioRange{phys_base, size, host_ptr};
    engine->recompute_ro_range_bounds();
    return 0;
}

FUJI_DYN_EXPORT void fuji_dyn_clear_ro_mmio_ranges(FujiDynEngine* engine) {
    if (!engine) return;
    std::unique_lock<std::mutex> lk(engine->ro_mmio_lock, std::defer_lock);
    if (engine->mt_epoch_active.load(std::memory_order_acquire)) lk.lock();
    engine->ro_range_count = 0u;
    engine->ro_range_min_addr.store(0xFFFFFFFFu, std::memory_order_release);
    engine->ro_range_max_end.store(0u, std::memory_order_release);
}

FUJI_DYN_EXPORT void fuji_dyn_set_live_state_buf(FujiDynEngine* engine, FujiDynLiveState* buf) {
    if (!engine) return;
    engine->live_state = buf;
    if (buf) {
        std::memset(buf, 0, sizeof(FujiDynLiveState));
        const uint32_t act = engine->active_core.load(std::memory_order_acquire);
        buf->current_vtick = engine->current_vtick.load(std::memory_order_acquire);
        buf->active_core = act;
        for (uint32_t i = 0; i < engine->num_cores; ++i) {
            if (engine->cores[i]) {
                buf->cpsr_by_core[i] = engine->cores[i]->jit->Cpsr();
                buf->valid_mask |= (1u << i);
            }
        }
        if (auto* c = get_core(engine, act)) {
            buf->current_pc = c->jit->Regs()[15];
            buf->current_cpsr = c->jit->Cpsr();
        }
    }
}

FUJI_DYN_EXPORT int32_t fuji_dyn_run_cluster_fast(FujiDynEngine* engine, const FujiDynClusterRequest* req, FujiDynClusterResult* out) {
    if (!engine || !req || !out) return -1;
    std::memset(out, 0, sizeof(FujiDynClusterResult));
    const uint32_t ncores = engine->num_cores;
    const uint32_t valid_cores_mask = (1u << ncores) - 1u;
    uint32_t runnable = req->runnable_mask & valid_cores_mask;
    const uint32_t init_irq_mask = req->irq_pending_mask & valid_cores_mask;
    if (!engine->gic_fastpath.is_active()) {
        for (uint32_t i = 0; i < ncores; ++i) {
            if (engine->cores[i]) {
                engine->cores[i]->store_irq_pending(((init_irq_mask & (1u << i)) != 0u) ? 1u : 0u);
            }
        }
    }
    const uint32_t quantum = req->quantum ? req->quantum : 1024u;
    uint32_t core = (req->start_core < ncores) ? req->start_core : 0u;
    uint32_t used = (req->start_used < quantum) ? req->start_used : 0u;
    uint64_t vtick = req->start_vtick;
    if (vtick != engine->current_vtick.load(std::memory_order_acquire)) {
        engine->current_vtick.store(vtick, std::memory_order_release);
        engine->vtick_subticks = 0u;
    }
    uint64_t remaining_total = req->max_total_ticks;

    engine->in_cluster_fast.store(true, std::memory_order_release);
    engine->host_halt_requested.store(false, std::memory_order_release);
    engine->cluster_runnable_mask.store(runnable, std::memory_order_release);
    engine->cluster_wfe_waiting_mask.store((req->wfe_waiting_mask & valid_cores_mask) & ~runnable, std::memory_order_release);
    engine->cluster_wfi_waiting_mask.store(((req->wfe_waiting_mask >> 4) & valid_cores_mask) & ~runnable, std::memory_order_release);
    engine->cluster_sev_seen_mask.store(0u, std::memory_order_release);
    engine->cluster_irq_woken_mask.store(0u, std::memory_order_release);
    struct ClusterGuard {
        FujiDynEngine* eng;
        FujiDynClusterResult* res;
        ~ClusterGuard() {
            res->sev_mask |= eng->cluster_sev_seen_mask.load(std::memory_order_acquire);
            eng->mt_epoch_active.store(false, std::memory_order_release);
            eng->mt_epoch_mask.store(0u, std::memory_order_release);
            eng->in_cluster_fast.store(false, std::memory_order_release);
            eng->host_halt_requested.store(false, std::memory_order_release);
            eng->cluster_runnable_mask.store(0u, std::memory_order_release);
            eng->cluster_wfe_waiting_mask.store(0u, std::memory_order_release);
            eng->cluster_wfi_waiting_mask.store(0u, std::memory_order_release);
            eng->cluster_sev_seen_mask.store(0u, std::memory_order_release);
            eng->cluster_irq_woken_mask.store(0u, std::memory_order_release);
        }
    } cluster_guard{engine, out};

    out->virtual_tick = vtick;
    out->active_core = core;
    out->active_used = used;

    auto pick_next = [&](uint32_t cur) -> int32_t {
        for (uint32_t d = 1; d <= ncores; ++d) {
            uint32_t cand = (cur + d) % ncores;
            if ((runnable & (1u << cand)) != 0u) return static_cast<int32_t>(cand);
        }
        return -1;
    };

    auto apply_inline_irq_wakeups = [&]() -> uint32_t {
        if (!engine->gic_fastpath.is_active()) return 0u;
        uint32_t woken_any = 0u;
        uint32_t wfi_wait = engine->cluster_wfi_waiting_mask.load(std::memory_order_acquire);
        uint32_t wfe_wait = engine->cluster_wfe_waiting_mask.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < ncores; ++i) {
            const uint32_t bit = 1u << i;
            const bool pend = engine->gic_fastpath.core_has_pending(i);
            if (engine->cores[i]) engine->cores[i]->store_irq_pending(pend ? 1u : 0u);
            if (pend && ((wfi_wait | wfe_wait) & bit) != 0u) {
                runnable |= bit;
                engine->cluster_runnable_mask.store(runnable, std::memory_order_release);
                if ((wfi_wait & bit) != 0u) {
                    wfi_wait &= ~bit;
                    engine->cluster_wfi_waiting_mask.store(wfi_wait, std::memory_order_release);
                    out->wfi_entered_mask &= ~bit;
                    out->wfi_woken_mask |= bit;
                }
                if ((wfe_wait & bit) != 0u) {
                    wfe_wait &= ~bit;
                    engine->cluster_wfe_waiting_mask.store(wfe_wait, std::memory_order_release);
                    out->wfe_entered_mask &= ~bit;
                }
                woken_any |= bit;
            }
        }
        engine->cluster_irq_woken_mask.store(0u, std::memory_order_release);
        return woken_any;
    };

    engine->last_run_wfi_skips = 0u;
    engine->last_run_wfi_skipped_ticks = 0u;
    uint32_t wfi_skips_this_call = 0u;
    constexpr uint32_t MAX_INLINE_WFI_SKIPS_PER_CALL = 256u;
    auto try_inline_wfi_fastforward = [&]() -> bool {
        if (!engine->inline_timer_irq_active()) return false;
        for (;;) {
            const uint64_t next_dl = engine->earliest_inline_timer_deadline();
            if (next_dl == std::numeric_limits<uint64_t>::max()) return false;
            const uint64_t other_dl = engine->timer_irq_shadow->next_other_deadline;
            if (next_dl <= vtick) {
                /* Deadline was already reached/overshot within the preceding block or MT epoch
                 * (e.g., Core writes short reload/load before WFI under vtick_divider > 1):
                 * fire inline at current vtick without advancing virtual time or checking active bit1. */
                if (other_dl != std::numeric_limits<uint64_t>::max() && vtick >= other_dl) return false;
                const int32_t fired = engine->try_fire_inline_timers(vtick);
                if (fired <= 0) return false;
                return apply_inline_irq_wakeups() != 0u;
            }
            if (wfi_skips_this_call >= MAX_INLINE_WFI_SKIPS_PER_CALL) return false;
            if ((engine->timer_irq_shadow->active & 2u) == 0u) return false;
            if (next_dl > other_dl) return false;
            const uint64_t delta_ticks = next_dl - vtick;
            vtick = next_dl;
            out->virtual_tick = vtick;
            engine->current_vtick.store(vtick, std::memory_order_release);
            engine->vtick_subticks = 0u;
            ++engine->timer_irq_shadow->inline_wfi_skips;
            ++wfi_skips_this_call;
            ++engine->last_run_wfi_skips;
            engine->last_run_wfi_skipped_ticks += delta_ticks;
            engine->wfi_skips_total.fetch_add(1u, std::memory_order_relaxed);
            engine->wfi_skipped_ticks_total.fetch_add(delta_ticks, std::memory_order_relaxed);
            const int32_t fired = engine->try_fire_inline_timers(vtick);
            if (fired < 0) return false;
            if (apply_inline_irq_wakeups() != 0u) return true;
            /* No waiting core woke yet (e.g., silent wrap or unrouted/masked target); retry next timer deadline if earlier than external event. */
            if (fired == 0) return false;
        }
    };

    if (runnable == 0u) {
        if (!try_inline_wfi_fastforward()) {
            out->stop_reason = FUJI_DYN_STOP_ALL_WAITING;
            return 0;
        }
    }

    if ((runnable & (1u << core)) == 0u) {
        int32_t nxt = pick_next(core);
        if (nxt < 0) {
            out->stop_reason = FUJI_DYN_STOP_ALL_WAITING;
            return 0;
        }
        core = static_cast<uint32_t>(nxt);
        used = 0u;
        ++out->switches;
    }

    const bool mt_enabled = engine->smp_host_threads.load(std::memory_order_acquire) && ncores > 1u;
    if (mt_enabled) {
        engine->ensure_mt_workers_started();
    }

    while (remaining_total > 0u && runnable != 0u) {
        /* Inline soc-timer comparator & non-timer peripheral deadline check before each quantum / epoch */
        if (engine->inline_timer_irq_active()) {
            const uint64_t other_dl = engine->timer_irq_shadow->next_other_deadline;
            if (other_dl != std::numeric_limits<uint64_t>::max() && vtick >= other_dl) {
                out->stop_reason = FUJI_DYN_STOP_QUANTUM;
                return 0;
            }
            const int32_t fired = engine->try_fire_inline_timers(vtick);
            if (fired < 0) {
                out->stop_reason = FUJI_DYN_STOP_QUANTUM;
                return 0;
            }
            if (fired > 0) {
                apply_inline_irq_wakeups();
            }
        }

        const bool single_runnable = (runnable & (runnable - 1u)) == 0u;
        const uint32_t active_count = static_cast<uint32_t>(std::popcount(runnable));
        if (engine->mt_diag_enabled && active_count <= 4u) {
            engine->mt_diag.active_hist[active_count].fetch_add(1u, std::memory_order_relaxed);
        }

        /* ============================================================================
         * Multi-Core Host-Threaded Parallel Epoch Path (active_count >= 2 && mt_enabled)
         * Single-active-core execution bypasses this completely with zero overhead!
         * ============================================================================ */
        uint64_t mt_total_cap = remaining_total;
        if (mt_enabled && active_count >= 2u && engine->inline_timer_irq_active()) {
            uint64_t next_dl = engine->earliest_inline_timer_deadline();
            const uint64_t other_dl = engine->timer_irq_shadow->next_other_deadline;
            if (other_dl < next_dl) next_dl = other_dl;
            if (next_dl != std::numeric_limits<uint64_t>::max() && next_dl > vtick) {
                const uint64_t until_dl = next_dl - vtick;
                const uint64_t div = engine->vtick_divider;
                const uint64_t until_insns = (div <= 1u)
                    ? until_dl
                    : (until_dl > (std::numeric_limits<uint64_t>::max() / div)
                        ? std::numeric_limits<uint64_t>::max()
                        : (until_dl * div - engine->vtick_subticks));
                if (until_insns < mt_total_cap) mt_total_cap = until_insns;
            }
        }
        const uint64_t mt_min_cap = ((engine->mt_workers_parked_mask.load(std::memory_order_relaxed) & runnable) == 0u)
            ? (static_cast<uint64_t>(active_count) * 64u)
            : (static_cast<uint64_t>(active_count) * 384u);
        if (mt_enabled && active_count >= 2u && mt_total_cap < mt_min_cap && engine->mt_diag_enabled) {
            engine->mt_diag.mt_total_cap_short.fetch_add(1u, std::memory_order_relaxed);
        }
        if (mt_enabled && active_count >= 2u && mt_total_cap >= mt_min_cap) {
            if (engine->mt_diag_enabled) engine->mt_diag.mt_epochs.fetch_add(1u, std::memory_order_relaxed);
            const uint32_t epoch_mask = runnable;
            /* Dynamic Owner-Core Affinity: run the runnable core with the highest recent
             * MMIO upcall rate directly on the JVM Owner thread so it incurs ZERO proxy
             * round-trips and ZERO cross-core HaltExecution interrupts! */
            if ((++engine->mt_ema_epoch_counter & 127u) == 0u) {
                for (uint32_t i = 0u; i < ncores; ++i) {
                    const uint32_t v = engine->core_mmio_ema[i].rate.load(std::memory_order_relaxed);
                    engine->core_mmio_ema[i].rate.store(v >> 1, std::memory_order_relaxed);
                }
            }
            uint32_t owner_core = static_cast<uint32_t>(std::countr_zero(epoch_mask));
            uint32_t best_mmio = engine->core_mmio_ema[owner_core].rate.load(std::memory_order_relaxed);
            for (uint32_t i = 0u; i < ncores; ++i) {
                if ((epoch_mask & (1u << i)) == 0u) continue;
                const uint32_t rate = engine->core_mmio_ema[i].rate.load(std::memory_order_relaxed);
                if (rate > best_mmio) {
                    best_mmio = rate;
                    owner_core = i;
                }
            }
            engine->mt_owner_core = owner_core;
            const uint64_t mt_epoch_cap = std::min<uint64_t>(static_cast<uint64_t>(quantum) * 64u, 65536u);
            const uint64_t overshoot_margin = static_cast<uint64_t>(active_count) * 32u;
            const uint64_t safe_total_cap = (mt_total_cap > overshoot_margin)
                ? (mt_total_cap - overshoot_margin)
                : mt_total_cap;
            uint64_t epoch_budget = std::min<uint64_t>(
                mt_epoch_cap,
                safe_total_cap / static_cast<uint64_t>(active_count));
            if (epoch_budget == 0u) epoch_budget = 1u;

            /* Sync IRQ lines & Fastmem views on owner thread while workers are quiescent */
            for (uint32_t i = 0u; i < ncores; ++i) {
                if ((epoch_mask & (1u << i)) == 0u || !engine->cores[i]) continue;
                CoreState* c = engine->cores[i].get();
                c->mt_exec_atomic.store(0u, std::memory_order_release);
                if (engine->gic_fastpath.is_active()) {
                    c->store_irq_pending(engine->gic_fastpath.core_has_pending(i) ? 1u : 0u);
                }
                c->process_pending_xcore_ops();
                c->sync_fastmem_safe(false);
            }

            const uint64_t epoch_start_vtick = vtick;
            const uint32_t epoch_start_subticks = engine->vtick_subticks;
            const uint32_t worker_mask = epoch_mask & ~(1u << owner_core);
            const uint32_t worker_count = static_cast<uint32_t>(std::popcount(worker_mask));

            engine->mt_epoch_stop_requested.store(false, std::memory_order_release);
            engine->mt_halt_core.store(0xFFFFFFFFu, std::memory_order_release);
            engine->mt_mmio_pending_mask.store(0u, std::memory_order_release);
            engine->mt_epoch_budget = epoch_budget;
            engine->mt_epoch_total_cap = safe_total_cap;
            engine->mt_epoch_base_vtick = epoch_start_vtick;
            engine->mt_epoch_base_subticks = epoch_start_subticks;
            {
                const uint64_t div_mt = engine->vtick_divider;
                const uint64_t max_mt_insns = std::min<uint64_t>(
                    safe_total_cap,
                    epoch_budget * static_cast<uint64_t>(active_count));
                const uint64_t max_mt_vticks = (div_mt <= 1u)
                    ? max_mt_insns
                    : ((static_cast<uint64_t>(epoch_start_subticks) + max_mt_insns + div_mt - 1u) / div_mt);
                const uint64_t bound = (max_mt_vticks <= std::numeric_limits<uint64_t>::max() - epoch_start_vtick)
                    ? (epoch_start_vtick + max_mt_vticks)
                    : std::numeric_limits<uint64_t>::max();
                engine->active_epoch_end_vtick.store(bound, std::memory_order_release);
            }
            engine->mt_epoch_mask.store(epoch_mask, std::memory_order_release);
            engine->mt_workers_remaining.store(worker_count, std::memory_order_release);
            engine->mt_epoch_active.store(true, std::memory_order_release);

            /* Single-fence Dekker epoch publish (CGO 2024 Coordination Elimination):
             * Only the owner thread mutates mt_worker_gen[i].value, so plain release stores
             * followed by a single seq_cst fence before reading mt_workers_parked_mask replace
             * N per-core LOCK XADDs while preserving exact Dekker wakeup safety. */
            uint64_t target_gen[FUJI_DYN_MAX_CORES]{};
            for (uint32_t i = 0u; i < ncores; ++i) {
                if ((worker_mask & (1u << i)) != 0u) {
                    const uint64_t next_gen = engine->mt_worker_gen[i].value.load(std::memory_order_relaxed) + 1u;
                    target_gen[i] = next_gen;
                    engine->mt_worker_gen[i].value.store(next_gen, std::memory_order_release);
                }
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const uint32_t need_wake = engine->mt_workers_parked_mask.load(std::memory_order_relaxed) & worker_mask;
            if (need_wake != 0u) {
                {
                    std::lock_guard<std::mutex> lk(engine->mt_pool_mutex);
                    for (uint32_t i = 0u; i < ncores; ++i) {
                        if ((need_wake & (1u << i)) != 0u) {
                            engine->mt_worker_wake_cv[i].notify_one();
                        }
                    }
                }
                /* Start barrier ONLY for condvar-parked workers: do not let owner core run ahead
                 * while a worker is still waking from futex/condvar park, while skipping all
                 * start-barrier waiting & shared-counter contention when workers are spinning hot. */
                for (uint32_t spin = 0u; ; ++spin) {
                    bool all_entered = true;
                    for (uint32_t i = 0u; i < ncores; ++i) {
                        if ((need_wake & (1u << i)) != 0u &&
                            engine->mt_worker_gen[i].entered.load(std::memory_order_acquire) < target_gen[i]) {
                            all_entered = false;
                            break;
                        }
                    }
                    if (all_entered) break;
                    if (spin < 4096u) {
                        fuji_cpu_pause();
                    } else {
                        std::this_thread::yield();
                    }
                }
            }

            /* Run highest-MMIO runnable core directly on owner thread so its MMIO upcalls have zero handoff latency */
            const auto mt_t0 = engine->mt_diag_enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if ((epoch_mask & (1u << owner_core)) != 0u && engine->cores[owner_core]) {
                engine->active_core.store(owner_core, std::memory_order_release);
                execute_core_mt_epoch(engine, engine->cores[owner_core].get(), epoch_budget,
                                      epoch_start_vtick, epoch_start_subticks);
            }
            const auto mt_t1 = engine->mt_diag_enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (engine->mt_diag_enabled) {
                engine->mt_diag.mt_core0_ns.fetch_add(
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(mt_t1 - mt_t0).count()),
                    std::memory_order_relaxed);
            }

            /* Wait for worker cores while serving all proxied MMIO upcalls on owner thread */
            for (;;) {
                if (engine->mt_mmio_pending_mask.load(std::memory_order_acquire) != 0u) {
                    engine->drain_worker_mmio_requests();
                }
                if (engine->mt_workers_remaining.load(std::memory_order_acquire) == 0u) {
                    break;
                }
                bool woke = false;
                for (uint32_t spin = 0u; spin < 12000u; ++spin) {
                    if (engine->mt_mmio_pending_mask.load(std::memory_order_acquire) != 0u ||
                        engine->mt_workers_remaining.load(std::memory_order_acquire) == 0u) {
                        woke = true;
                        break;
                    }
                    fuji_cpu_pause();
                }
                if (woke) continue;
                if (engine->mt_diag_enabled) engine->mt_diag.owner_parks.fetch_add(1u, std::memory_order_relaxed);
                std::unique_lock<std::mutex> lk(engine->mt_pool_mutex);
                engine->mt_owner_parked.store(1u, std::memory_order_seq_cst);
                engine->mt_owner_cv.wait(lk, [&]() {
                    return engine->mt_workers_remaining.load(std::memory_order_seq_cst) == 0u ||
                           engine->mt_mmio_pending_mask.load(std::memory_order_seq_cst) != 0u;
                });
                engine->mt_owner_parked.store(0u, std::memory_order_relaxed);
            }
            engine->drain_worker_mmio_requests();
            if (engine->mt_diag_enabled) {
                const auto mt_t2 = std::chrono::steady_clock::now();
                engine->mt_diag.mt_wait_ns.fetch_add(
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(mt_t2 - mt_t1).count()),
                    std::memory_order_relaxed);
            }
            engine->active_epoch_end_vtick.store(std::numeric_limits<uint64_t>::max(), std::memory_order_release);
            engine->mt_epoch_active.store(false, std::memory_order_release);
            engine->mt_epoch_mask.store(0u, std::memory_order_release);

            /* All workers are now quiescent: flush any deferred cross-core TLB/ICache ops on all cores */
            const bool auto_irq_post =
                (engine->auto_excp_mask & FUJI_DYN_AUTO_EXCP_IRQ) != 0u && engine->gic_fastpath.is_active();
            for (uint32_t i = 0u; i < ncores; ++i) {
                if (engine->cores[i]) {
                    CoreState* pc = engine->cores[i].get();
                    pc->process_pending_xcore_ops((epoch_mask & (1u << i)) != 0u);
                    if (auto_irq_post && pc->stop_latched && pc->stop_reason == FUJI_DYN_STOP_IRQ) {
                        pc->stop_latched = false;
                        pc->stop_reason = FUJI_DYN_STOP_QUANTUM;
                    }
                }
            }

            /* Aggregate executed instructions & advance virtual clock with exact sum_exec/vtick_divider
             * parity to single-threaded round-robin (preserves calibrated firmware timer/I2C/BUG-29 timing). */
            uint64_t sum_exec = 0u;
            for (uint32_t i = 0u; i < ncores; ++i) {
                if ((epoch_mask & (1u << i)) == 0u || !engine->cores[i]) continue;
                const CoreState* c = engine->cores[i].get();
                sum_exec += c->run_executed;
                out->core_executed[i] += c->run_executed;
                if (engine->mt_diag_enabled && i < 4u) engine->mt_diag.core_exec[i].fetch_add(c->run_executed, std::memory_order_relaxed);
                out->translated_fetches += c->run_translated_fetches;
                out->fast_mmio_hits += c->run_fast_mmio_hits;
                engine->mmio_stats.timer_fast_hits += c->run_timer_fast_hits;
                engine->mmio_stats.ro_mmio_fast_hits += c->run_ro_mmio_fast_hits;
            }
            out->total_executed += sum_exec;
            remaining_total = (sum_exec >= remaining_total) ? 0u : (remaining_total - sum_exec);

            const uint32_t div = engine->vtick_divider;
            uint64_t next_vtick = epoch_start_vtick;
            if (div <= 1u) {
                next_vtick = epoch_start_vtick + sum_exec;
                engine->vtick_subticks = 0u;
            } else if (engine->vtick_shift != 0u) {
                const uint64_t tot = static_cast<uint64_t>(epoch_start_subticks) + sum_exec;
                next_vtick = epoch_start_vtick + (tot >> engine->vtick_shift);
                engine->vtick_subticks = static_cast<uint32_t>(tot & engine->vtick_mask);
            } else {
                const uint64_t tot = static_cast<uint64_t>(epoch_start_subticks) + sum_exec;
                next_vtick = epoch_start_vtick + (tot / div);
                engine->vtick_subticks = static_cast<uint32_t>(tot % div);
            }
            const uint64_t observed_vtick = engine->current_vtick.load(std::memory_order_acquire);
            if (observed_vtick > next_vtick) next_vtick = observed_vtick;
            vtick = next_vtick;
            engine->current_vtick.store(vtick, std::memory_order_release);
            out->virtual_tick = vtick;

            /* Drain inline GIC IRQ wakeups & SEV wakeups before evaluating WFI/WFE sleeps */
            if (engine->cluster_irq_woken_mask.load(std::memory_order_acquire) != 0u) {
                apply_inline_irq_wakeups();
            }
            const uint32_t sev_seen = engine->cluster_sev_seen_mask.exchange(0u, std::memory_order_acq_rel);
            if (sev_seen != 0u) {
                out->sev_mask |= sev_seen;
                const uint32_t wfe_wait = engine->cluster_wfe_waiting_mask.load(std::memory_order_acquire);
                const uint32_t woken = wfe_wait & ~((std::popcount(sev_seen) == 1) ? sev_seen : 0u);
                if (woken != 0u) {
                    runnable |= woken;
                    engine->cluster_runnable_mask.store(runnable, std::memory_order_release);
                    out->wfe_entered_mask &= ~woken;
                    engine->cluster_wfe_waiting_mask.store(wfe_wait & ~woken, std::memory_order_release);
                    engine->wfe_event_mask.fetch_and(~woken, std::memory_order_acq_rel);
                }
            }

            /* Apply per-core WFI/WFE sleep transitions and locate highest-priority host-visible stop */
            int32_t fault_core = -1;
            int32_t irq_core = -1;
            int32_t halt_core = -1;
            const bool host_halted = engine->host_halt_requested.load(std::memory_order_acquire);
            const uint32_t req_halt_core = engine->mt_halt_core.load(std::memory_order_acquire);

            for (uint32_t i = 0u; i < ncores; ++i) {
                const uint32_t bit = 1u << i;
                if ((epoch_mask & bit) == 0u || !engine->cores[i]) continue;
                CoreState* c = engine->cores[i].get();
                const uint32_t sr = c->stop_latched ? c->stop_reason : static_cast<uint32_t>(FUJI_DYN_STOP_QUANTUM);
                if (sr == FUJI_DYN_STOP_WFI) {
                    const uint32_t pend = engine->gic_fastpath.is_active()
                        ? (engine->gic_fastpath.core_has_pending(i) ? 1u : 0u)
                        : c->load_irq_pending();
                    if (pend == 0u) {
                        out->wfi_entered_mask |= bit;
                        engine->cluster_wfi_waiting_mask.fetch_or(bit, std::memory_order_acq_rel);
                        runnable &= ~bit;
                        engine->cluster_runnable_mask.store(runnable, std::memory_order_release);
                    }
                } else if (sr == FUJI_DYN_STOP_WFE) {
                    const uint32_t pend = engine->gic_fastpath.is_active()
                        ? (engine->gic_fastpath.core_has_pending(i) ? 1u : 0u)
                        : c->load_irq_pending();
                    const uint32_t ev = engine->wfe_event_mask.fetch_and(~bit, std::memory_order_acq_rel);
                    if (pend == 0u && (ev & bit) == 0u) {
                        out->wfe_entered_mask |= bit;
                        engine->cluster_wfe_waiting_mask.fetch_or(bit, std::memory_order_release);
                        runnable &= ~bit;
                        engine->cluster_runnable_mask.store(runnable, std::memory_order_release);
                    }
                } else if (sr == FUJI_DYN_STOP_FAULT_DABT || sr == FUJI_DYN_STOP_FAULT_PABT ||
                           sr == FUJI_DYN_STOP_FAULT_UNDEF || sr == FUJI_DYN_STOP_SVC ||
                           sr == FUJI_DYN_STOP_TRACEPOINT) {
                    if (fault_core < 0) {
                        fault_core = static_cast<int32_t>(i);
                    } else {
                        c->deferred_stop_pending = true;
                    }
                } else if (sr == FUJI_DYN_STOP_IRQ) {
                    if (irq_core < 0) irq_core = static_cast<int32_t>(i);
                } else if (sr == FUJI_DYN_STOP_MMIO_HALT || sr == FUJI_DYN_STOP_HALT) {
                    if (halt_core < 0 || i == req_halt_core) halt_core = static_cast<int32_t>(i);
                }
            }

            if (host_halted && halt_core < 0) {
                if (req_halt_core < ncores && (epoch_mask & (1u << req_halt_core)) != 0u) {
                    halt_core = static_cast<int32_t>(req_halt_core);
                } else {
                    halt_core = static_cast<int32_t>(std::countr_zero(epoch_mask));
                }
            }

            int32_t stop_core_idx = -1;
            uint32_t terminal_reason = FUJI_DYN_STOP_QUANTUM;
            if (fault_core >= 0) {
                stop_core_idx = fault_core;
                terminal_reason = engine->cores[stop_core_idx]->stop_reason;
            } else if (irq_core >= 0) {
                stop_core_idx = irq_core;
                terminal_reason = FUJI_DYN_STOP_IRQ;
            } else if (host_halted && halt_core >= 0) {
                stop_core_idx = halt_core;
                const CoreState* hc = engine->cores[stop_core_idx].get();
                terminal_reason = (hc->stop_latched && hc->stop_reason == FUJI_DYN_STOP_HALT)
                    ? static_cast<uint32_t>(FUJI_DYN_STOP_HALT)
                    : static_cast<uint32_t>(FUJI_DYN_STOP_MMIO_HALT);
            }

            /* Publish fresh CPSR/PC state for live_state buffer */
            if (engine->live_state) {
                for (uint32_t i = 0u; i < ncores; ++i) {
                    if (engine->cores[i]) {
                        engine->live_state->cpsr_by_core[i] = engine->cores[i]->jit->Cpsr();
                        engine->live_state->valid_mask |= (1u << i);
                    }
                }
            }

            if (stop_core_idx >= 0) {
                const uint32_t sc = static_cast<uint32_t>(stop_core_idx);
                CoreState* c = engine->cores[sc].get();
                engine->active_core.store(sc, std::memory_order_release);
                c->publish_live_state();
                out->active_core = sc;
                out->active_used = 0u;
                out->stop_pc = c->jit->Regs()[15];
                out->stop_cpsr = c->jit->Cpsr();
                out->stop_insn = c->stop_insn;
                out->fault_addr = c->fault_addr;
                out->fault_status = c->fault_status;
                out->svc_imm = c->svc_imm;
                out->stop_reason = terminal_reason;
                return 0;
            }

            if (runnable == 0u) {
                if (try_inline_wfi_fastforward()) {
                    int32_t nxt = pick_next(core);
                    if (nxt >= 0) {
                        core = static_cast<uint32_t>(nxt);
                        used = 0u;
                        out->active_core = core;
                        out->active_used = used;
                        ++out->switches;
                        continue;
                    }
                }
                out->stop_reason = FUJI_DYN_STOP_ALL_WAITING;
                return 0;
            }

            int32_t nxt = pick_next(core);
            if (nxt >= 0) {
                if (static_cast<uint32_t>(nxt) != core) ++out->switches;
                core = static_cast<uint32_t>(nxt);
                used = 0u;
                out->active_core = core;
                out->active_used = used;
                if (engine->cores[core]) {
                    engine->active_core.store(core, std::memory_order_release);
                    out->stop_pc = engine->cores[core]->jit->Regs()[15];
                    out->stop_cpsr = engine->cores[core]->jit->Cpsr();
                }
            }
            continue;
        }

        /* ============================================================================
         * Single-Threaded / Single-Active-Core Fast Bypass (zero worker/barrier overhead)
         * ============================================================================ */
        uint64_t slice_budget = single_runnable
            ? remaining_total
            : std::min<uint64_t>(remaining_total, static_cast<uint64_t>(quantum - used));
        if (engine->inline_timer_irq_active()) {
            uint64_t next_dl = engine->earliest_inline_timer_deadline();
            const uint64_t other_dl = engine->timer_irq_shadow->next_other_deadline;
            if (other_dl < next_dl) next_dl = other_dl;
            if (next_dl != std::numeric_limits<uint64_t>::max() && next_dl > vtick) {
                const uint64_t until_timer = next_dl - vtick;
                const uint64_t div = engine->vtick_divider;
                const uint64_t until_insns = (div <= 1u)
                    ? until_timer
                    : (until_timer > (std::numeric_limits<uint64_t>::max() / div)
                        ? std::numeric_limits<uint64_t>::max()
                        : (until_timer * div - engine->vtick_subticks));
                if (until_insns < slice_budget) slice_budget = until_insns;
            }
        }
        if (slice_budget == 0u) slice_budget = 1u;
        {
            const uint64_t div_st = engine->vtick_divider;
            const uint64_t max_st_vticks = (div_st <= 1u)
                ? slice_budget
                : ((static_cast<uint64_t>(engine->vtick_subticks) + slice_budget + div_st - 1u) / div_st);
            const uint64_t bound = (max_st_vticks <= std::numeric_limits<uint64_t>::max() - vtick)
                ? (vtick + max_st_vticks)
                : std::numeric_limits<uint64_t>::max();
            engine->active_epoch_end_vtick.store(bound, std::memory_order_release);
        }

        FujiDynRunResult rr{};
        const uint32_t core_irq = engine->gic_fastpath.is_active()
            ? (engine->gic_fastpath.core_has_pending(core) ? 1u : 0u)
            : (engine->cores[core] ? engine->cores[core]->load_irq_pending() : 0u);
        const auto st_t0 = engine->mt_diag_enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        int32_t rc = fuji_dyn_run_fast(engine, core, slice_budget, vtick, core_irq, &rr);
        if (engine->mt_diag_enabled) {
            const auto st_t1 = std::chrono::steady_clock::now();
            engine->mt_diag.st_exec_ns.fetch_add(
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(st_t1 - st_t0).count()),
                std::memory_order_relaxed);
            if (core < 4u) engine->mt_diag.core_exec[core].fetch_add(rr.executed_ticks, std::memory_order_relaxed);
        }
        engine->active_epoch_end_vtick.store(std::numeric_limits<uint64_t>::max(), std::memory_order_release);
        if (rc != 0) return rc;

        out->total_executed += rr.executed_ticks;
        out->core_executed[core] += rr.executed_ticks;
        out->translated_fetches += rr.translated_fetches;
        out->fast_mmio_hits += rr.fast_mmio_hits;
        vtick = rr.virtual_tick;
        out->virtual_tick = vtick;
        remaining_total = (rr.executed_ticks >= remaining_total) ? 0u : (remaining_total - rr.executed_ticks);
        used = single_runnable
            ? static_cast<uint32_t>((used + rr.executed_ticks) % quantum)
            : ((used + rr.executed_ticks >= quantum) ? quantum : static_cast<uint32_t>(used + rr.executed_ticks));

        out->active_core = core;
        out->active_used = used;
        out->stop_pc = rr.stop_pc;
        out->stop_cpsr = rr.stop_cpsr;
        out->stop_insn = rr.stop_insn;
        out->fault_addr = rr.fault_addr;
        out->fault_status = rr.fault_status;
        out->svc_imm = rr.svc_imm;

        /* Always drain inline GICD_SGIR / SPI wakeups before processing WFI/WFE/MMIO_HALT
         * (covers same-block [STR GICD_SGIR; WFI] sequences cleanly!). */
        const uint32_t inline_woken = (engine->cluster_irq_woken_mask.load(std::memory_order_acquire) != 0u)
            ? apply_inline_irq_wakeups()
            : 0u;
        if (rr.stop_reason == FUJI_DYN_STOP_MMIO_HALT &&
            !engine->host_halt_requested.load(std::memory_order_acquire) &&
            inline_woken != 0u) {
            if (remaining_total > 0u) {
                int32_t nxt = pick_next(core);
                if (nxt >= 0 && static_cast<uint32_t>(nxt) != core) {
                    core = static_cast<uint32_t>(nxt);
                    used = 0u;
                    out->active_core = core;
                    out->active_used = used;
                    ++out->switches;
                }
                continue;
            }
        }

        if (rr.stop_reason == FUJI_DYN_STOP_WFI) {
            out->wfi_entered_mask |= (1u << core);
            engine->cluster_wfi_waiting_mask.fetch_or(1u << core, std::memory_order_acq_rel);
            runnable &= ~(1u << core);
            engine->cluster_runnable_mask.store(runnable, std::memory_order_release);
            if (runnable == 0u) {
                if (try_inline_wfi_fastforward()) {
                    int32_t nxt = pick_next(core);
                    if (nxt >= 0) {
                        core = static_cast<uint32_t>(nxt);
                        used = 0u;
                        out->active_core = core;
                        out->active_used = used;
                        ++out->switches;
                        continue;
                    }
                }
                out->stop_reason = FUJI_DYN_STOP_ALL_WAITING;
                return 0;
            }
            if (remaining_total == 0u) {
                out->stop_reason = FUJI_DYN_STOP_QUANTUM;
                return 0;
            }
            int32_t nxt = pick_next(core);
            core = static_cast<uint32_t>(nxt);
            used = 0u;
            out->active_core = core;
            out->active_used = used;
            ++out->switches;
            continue;
        }
        if (rr.stop_reason == FUJI_DYN_STOP_WFE) {
            out->wfe_entered_mask |= (1u << core);
            engine->cluster_wfe_waiting_mask.fetch_or(1u << core, std::memory_order_acq_rel);
            runnable &= ~(1u << core);
            engine->cluster_runnable_mask.store(runnable, std::memory_order_release);
            if (runnable == 0u) {
                if (try_inline_wfi_fastforward()) {
                    int32_t nxt = pick_next(core);
                    if (nxt >= 0) {
                        core = static_cast<uint32_t>(nxt);
                        used = 0u;
                        out->active_core = core;
                        out->active_used = used;
                        ++out->switches;
                        continue;
                    }
                }
                out->stop_reason = FUJI_DYN_STOP_ALL_WAITING;
                return 0;
            }
            if (remaining_total == 0u) {
                out->stop_reason = FUJI_DYN_STOP_QUANTUM;
                return 0;
            }
            int32_t nxt = pick_next(core);
            core = static_cast<uint32_t>(nxt);
            used = 0u;
            out->active_core = core;
            out->active_used = used;
            ++out->switches;
            continue;
        }
        if (rr.stop_reason == FUJI_DYN_STOP_SEV) {
            out->sev_mask |= (1u << core);
            const uint32_t wfe_wait = engine->cluster_wfe_waiting_mask.load(std::memory_order_acquire);
            const uint32_t woken = wfe_wait & ~(1u << core);
            if (woken != 0u) {
                runnable |= woken;
                engine->cluster_runnable_mask.store(runnable, std::memory_order_release);
                out->wfe_entered_mask &= ~woken;
                engine->cluster_wfe_waiting_mask.store(wfe_wait & ~woken, std::memory_order_release);
                engine->wfe_event_mask.fetch_and(~woken, std::memory_order_acq_rel);
            }
        } else if (rr.stop_reason != FUJI_DYN_STOP_QUANTUM) {
            out->stop_reason = rr.stop_reason;
            return 0;
        }
        if (remaining_total == 0u) {
            out->stop_reason = FUJI_DYN_STOP_QUANTUM;
            return 0;
        }
        if (used >= quantum) {
            int32_t nxt = pick_next(core);
            if (nxt >= 0 && static_cast<uint32_t>(nxt) != core) {
                core = static_cast<uint32_t>(nxt);
                used = 0u;
                out->active_core = core;
                out->active_used = used;
                ++out->switches;
            } else {
                used = 0u;
                out->active_used = used;
            }
        }
    }

    out->stop_reason = (runnable == 0u) ? FUJI_DYN_STOP_ALL_WAITING : FUJI_DYN_STOP_QUANTUM;
    return 0;
}

FUJI_DYN_EXPORT void fuji_dyn_set_smp_host_threads(FujiDynEngine* engine, uint32_t enabled) {
    if (!engine) return;
    const bool want = (enabled != 0u) && (engine->num_cores > 1u);
    engine->smp_host_threads.store(want, std::memory_order_release);
    if (want) {
        engine->ensure_mt_workers_started();
    } else {
        engine->shutdown_mt_workers();
    }
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_smp_host_threads(FujiDynEngine* engine) {
    if (!engine) return 0u;
    return engine->smp_host_threads.load(std::memory_order_acquire) ? 1u : 0u;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_register_mmio_rw_mirror(FujiDynEngine* engine, uint32_t phys_base, uint32_t window_size, const void* mirror_block, FujiDynMmioRwControl* rw_control) {
    if (!engine || window_size == 0u || !mirror_block) return -1;
    if ((reinterpret_cast<uintptr_t>(mirror_block) & 7u) != 0u) return -1;
    if (rw_control != nullptr && (reinterpret_cast<uintptr_t>(rw_control) & 7u) != 0u) return -1;
    auto* header = const_cast<FujiDynMmioMirrorHeader*>(reinterpret_cast<const FujiDynMmioMirrorHeader*>(mirror_block));
    const uint32_t slot_count = header->slot_count;
    if (slot_count == 0u || slot_count > FUJI_DYN_MMIO_MIRROR_MAX_SLOTS) return -1;
    auto* slots = reinterpret_cast<FujiDynMmioMirrorSlot*>(reinterpret_cast<uint8_t*>(header) + sizeof(FujiDynMmioMirrorHeader));
    for (uint32_t s = 0u; s < slot_count; ++s) {
        const uint32_t w = slots[s].width_bytes;
        if (w != 1u && w != 2u && w != 4u) return -1;
        if ((slots[s].offset & (w - 1u)) != 0u) return -1;
        if (static_cast<uint64_t>(slots[s].offset) + w > window_size) return -1;
    }
    /* Update existing bank at phys_base if present */
    for (uint32_t i = 0u; i < engine->mmio_mirror_bank_count; ++i) {
        if (engine->mmio_mirror_banks[i].phys_base == phys_base) {
            engine->mmio_mirror_banks[i] = FujiDynEngine::MmioMirrorBank{phys_base, window_size, header, slots, rw_control, slot_count};
            engine->rebuild_mmio_mirror_table();
            return 0;
        }
    }
    if (engine->mmio_mirror_bank_count >= FUJI_DYN_MMIO_MIRROR_MAX_BANKS) return -2;
    if (engine->mmio_mirror_slot_total + slot_count >= FujiDynEngine::MMIO_MIRROR_TABLE_SIZE) return -2;
    engine->mmio_mirror_banks[engine->mmio_mirror_bank_count++] =
        FujiDynEngine::MmioMirrorBank{phys_base, window_size, header, slots, rw_control, slot_count};
    engine->rebuild_mmio_mirror_table();
    return 0;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_register_mmio_mirror(FujiDynEngine* engine, uint32_t phys_base, uint32_t window_size, const void* mirror_block) {
    return fuji_dyn_register_mmio_rw_mirror(engine, phys_base, window_size, mirror_block, nullptr);
}

FUJI_DYN_EXPORT int32_t fuji_dyn_unregister_mmio_mirror(FujiDynEngine* engine, uint32_t phys_base) {
    if (!engine) return -1;
    for (uint32_t i = 0u; i < engine->mmio_mirror_bank_count; ++i) {
        if (engine->mmio_mirror_banks[i].phys_base == phys_base) {
            engine->mmio_mirror_banks[i] = engine->mmio_mirror_banks[--engine->mmio_mirror_bank_count];
            engine->mmio_mirror_banks[engine->mmio_mirror_bank_count] = FujiDynEngine::MmioMirrorBank{};
            engine->rebuild_mmio_mirror_table();
            return 0;
        }
    }
    return -1;
}

FUJI_DYN_EXPORT void fuji_dyn_clear_mmio_mirrors(FujiDynEngine* engine) {
    if (!engine) return;
    engine->mmio_mirror_bank_count = 0u;
    engine->mmio_mirror_banks.fill(FujiDynEngine::MmioMirrorBank{});
    engine->mmio_mirror_table.fill(FujiDynEngine::FlatMmioMirrorEntry{});
    engine->mmio_mirror_slot_total = 0u;
    engine->mmio_mirror_min_addr = 0xFFFFFFFFu;
    engine->mmio_mirror_max_end = 0u;
}

FUJI_DYN_EXPORT void fuji_dyn_set_gic_shadow_ptr(FujiDynEngine* engine, uint32_t gicd_base, uint32_t gicc_base, FujiDynGicShadow* shared_shadow) {
    if (!engine) return;
    engine->gic_fastpath.configure(gicd_base, gicc_base, reinterpret_cast<GicV2ShadowState*>(shared_shadow));
    if (engine->gic_fastpath.is_active()) {
        for (uint32_t i = 0; i < engine->num_cores; ++i) {
            if (engine->cores[i]) {
                engine->cores[i]->irq_pending = engine->gic_fastpath.core_has_pending(i) ? 1u : 0u;
            }
        }
    }
}

FUJI_DYN_EXPORT void fuji_dyn_clear_gic_shadow(FujiDynEngine* engine) {
    if (!engine) return;
    engine->gic_fastpath.clear();
}

FUJI_DYN_EXPORT void fuji_dyn_set_timer_irq_shadow_ptr(FujiDynEngine* engine, FujiDynTimerShadow* rw_timer_shadow, FujiDynTimerIrqShadow* irq_shadow) {
    if (!engine) return;
    engine->rw_timer_shadow = rw_timer_shadow;
    engine->timer_irq_shadow = irq_shadow;
}

FUJI_DYN_EXPORT void fuji_dyn_clear_timer_irq_shadow(FujiDynEngine* engine) {
    if (!engine) return;
    engine->rw_timer_shadow = nullptr;
    engine->timer_irq_shadow = nullptr;
}

FUJI_DYN_EXPORT uintptr_t fuji_dyn_get_fastmem_base(FujiDynEngine* engine) {
    if (!engine || !engine->fastmem.active()) return 0u;
    return reinterpret_cast<uintptr_t>(engine->fastmem.core_base(0u));
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_fastmem_is_dual_view(FujiDynEngine* engine) {
    if (!engine || !engine->fastmem.active()) return 0u;
    return engine->fastmem.dual_view ? 1u : 0u;
}

FUJI_DYN_EXPORT void* fuji_dyn_get_ram_host_ptr(FujiDynEngine* engine, uint32_t phys_base) {
    if (!engine) return nullptr;
    return engine->fastmem.find_host_rw(phys_base);
}

FUJI_DYN_EXPORT void fuji_dyn_get_mmio_stats(FujiDynEngine* engine, FujiDynMmioStats* out) {
    if (!engine || !out) return;
    out->timer_fast_hits = engine->mmio_stats.timer_fast_hits;
    out->ro_mmio_fast_hits = engine->mmio_stats.ro_mmio_fast_hits;
    out->upcall_reads = engine->mmio_stats.upcall_reads;
    out->upcall_writes = engine->mmio_stats.upcall_writes;
}

FUJI_DYN_EXPORT void fuji_dyn_reset_mmio_stats(FujiDynEngine* engine) {
    if (!engine) return;
    engine->mmio_stats.reset();
}

/* ---- Hand-Written x86-64 AVX2/BMI2 ASM Kernel C-API Exports ---- */

FUJI_DYN_EXPORT void fuji_dyn_avx2_tlb_flush_all_u64(uint64_t* entries, size_t count) {
    if (!entries || count == 0u) return;
    fuji_avx2_tlb_flush_all_u64(entries, count);
}

FUJI_DYN_EXPORT void fuji_dyn_avx2_tlb_flush_asid(uint64_t* tags, uint64_t* vals, size_t count,
                                                  uint64_t asid_mask, uint64_t asid_match) {
    if (!tags || count == 0u) return;
    fuji_avx2_tlb_flush_asid(tags, vals, count, asid_mask, asid_match);
}

FUJI_DYN_EXPORT void* fuji_dyn_avx2_memcpy(void* dst, const void* src, size_t n) {
    if (!dst || !src || n == 0u) return dst;
    return fuji_avx2_memcpy(dst, src, n);
}

FUJI_DYN_EXPORT void* fuji_dyn_avx2_memset32(void* dst, uint32_t val, size_t count) {
    if (!dst || count == 0u) return dst;
    return fuji_avx2_memset32(dst, val, count);
}

FUJI_DYN_EXPORT void fuji_dyn_avx2_copy2d(void* dst, size_t dst_stride, const void* src, size_t src_stride,
                                          size_t row_bytes, size_t rows) {
    if (!dst || !src || row_bytes == 0u || rows == 0u) return;
    fuji_avx2_copy2d(dst, dst_stride, src, src_stride, row_bytes, rows);
}

FUJI_DYN_EXPORT int32_t fuji_dyn_avx2_memeq(const void* a, const void* b, size_t n) {
    if (n == 0u || a == b) return 1;
    if (!a || !b) return 0;
    return static_cast<int32_t>(fuji_avx2_memeq(a, b, n));
}

/* ---- Fast Engine Reset (< 1 ms without recreating mmap arenas or JIT pools) ---- */

FUJI_DYN_EXPORT int32_t fuji_dyn_fast_reset(FujiDynEngine* engine) {
    if (!engine) return -1;
    engine->host_halt_requested.store(false, std::memory_order_release);
    engine->in_cluster_fast.store(false, std::memory_order_release);
    engine->active_core.store(0u, std::memory_order_release);
    engine->current_vtick.store(0u, std::memory_order_release);
    engine->vtick_subticks = 0u;
    engine->wfe_event_mask.store(0u, std::memory_order_release);
    engine->cluster_runnable_mask.store(0u, std::memory_order_release);
    engine->cluster_wfe_waiting_mask.store(0u, std::memory_order_release);
    engine->cluster_wfi_waiting_mask.store(0u, std::memory_order_release);
    engine->cluster_sev_seen_mask.store(0u, std::memory_order_release);
    engine->cluster_irq_woken_mask.store(0u, std::memory_order_release);
    engine->last_run_wfi_skips = 0u;
    engine->last_run_wfi_skipped_ticks = 0u;
    engine->wfi_skips_total.store(0u, std::memory_order_relaxed);
    engine->wfi_skipped_ticks_total.store(0u, std::memory_order_relaxed);
    engine->mmio_stats.reset();

    /* Reset RAM contents via sparse punch-hole / MADV_DONTNEED / AVX2 NT zeroing without destroying mmap arenas */
    engine->fastmem.fast_zero_ram_backings();
    for (const auto& hb : engine->high_ram_backings) {
        if (!hb.ptr || hb.size == 0u) continue;
#if defined(__linux__)
        if (madvise(hb.ptr, static_cast<size_t>(hb.size), MADV_DONTNEED) == 0) continue;
#endif
        const size_t qw = static_cast<size_t>(hb.size >> 3);
        if (qw > 0u) fuji_avx2_tlb_flush_all_u64(reinterpret_cast<uint64_t*>(hb.ptr), qw);
        if ((hb.size & 7u) != 0u) std::memset(hb.ptr + (qw << 3), 0, static_cast<size_t>(hb.size & 7u));
    }

    /* Fast clear code/exec tracking bitmaps & fetched-word arrays via AVX2 */
    engine->clear_code_pages();
    engine->fetched_words.clear_all_fast();
    if (engine->shared_pt_watch_state) {
        fuji_avx2_tlb_flush_all_u64(
            reinterpret_cast<uint64_t*>(engine->shared_pt_watch_state->data()),
            engine->shared_pt_watch_state->size() / sizeof(uint64_t));
    }
    if (engine->fastmem.arena_pt_watch_mask) {
        fuji_avx2_tlb_flush_all_u64(
            reinterpret_cast<uint64_t*>(engine->fastmem.arena_pt_watch_mask->data()),
            engine->fastmem.arena_pt_watch_mask->size() / sizeof(uint64_t));
    }
    engine->fastmem.high_pt_watch_views_mask.store(0u, std::memory_order_release);

    /* Reset every core's architectural state, TLB (AVX2), Fastmem view, exclusive monitor, and JIT cache pointer */
    for (uint32_t i = 0u; i < engine->num_cores; ++i) {
        if (engine->exclusive_monitor) {
            engine->exclusive_monitor->ClearProcessor(i);
        }
        if (auto* c = engine->cores[i].get()) {
            c->mmu.flush_full_avx2();
            c->reset_arch_state();
            c->clear_jit_cache(engine->fastmem.jit_stats.clear_host_api);
            c->store_irq_pending(0u);
        }
        engine->fastmem.reset_core_view(i);
    }
    return 0;
}

/* ---- Native WFI / IdleClock Fast Time-Skip Telemetry ---- */

FUJI_DYN_EXPORT int32_t fuji_dyn_get_wfi_stats(FujiDynEngine* engine, FujiDynWfiStats* out) {
    if (!engine || !out) return -1;
    out->wfi_skips_total = engine->wfi_skips_total.load(std::memory_order_relaxed);
    out->wfi_skipped_ticks_total = engine->wfi_skipped_ticks_total.load(std::memory_order_relaxed);
    out->last_run_wfi_skips = engine->last_run_wfi_skips;
    out->last_run_wfi_skipped_ticks = engine->last_run_wfi_skipped_ticks;
    return 0;
}

FUJI_DYN_EXPORT void fuji_dyn_reset_wfi_stats(FujiDynEngine* engine) {
    if (!engine) return;
    engine->wfi_skips_total.store(0u, std::memory_order_relaxed);
    engine->wfi_skipped_ticks_total.store(0u, std::memory_order_relaxed);
    engine->last_run_wfi_skips = 0u;
    engine->last_run_wfi_skipped_ticks = 0u;
}

/* ---- Lock-Free Page-Indexed MMIO Shadow Fastpaths & QSPI/ROM RO Aperture Guard ---- */

FUJI_DYN_EXPORT int32_t fuji_dyn_mmio_shadow_register_page(
    FujiDynEngine* engine, uint32_t phys_page_base,
    const uint32_t* words_buf, const uint64_t* read_valid_bitmap,
    uint32_t word_count, uint32_t flags) {
    if (!engine || (phys_page_base & 0xFFFu) != 0u || word_count == 0u || word_count > 1024u) return -1;
    if ((words_buf != nullptr) != (read_valid_bitmap != nullptr)) return -1;
    std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
    uint32_t idx = FujiDynEngine::hash_mmio_shadow_page(phys_page_base);
    uint32_t first_free = FujiDynEngine::MMIO_SHADOW_PAGE_TABLE_SIZE;
    for (uint32_t probe = 0u; probe < FujiDynEngine::MMIO_SHADOW_PAGE_TABLE_SIZE; ++probe) {
        auto& sp = engine->mmio_shadow_pages[idx];
        const uint32_t st = sp.active.load(std::memory_order_acquire);
        if (st == 1u && sp.phys_page_base == phys_page_base) {
            first_free = idx;
            break;
        }
        if (st != 1u && first_free == FujiDynEngine::MMIO_SHADOW_PAGE_TABLE_SIZE) {
            first_free = idx;
            if (st == 0u) break;
        }
        idx = (idx + 1u) & FujiDynEngine::MMIO_SHADOW_PAGE_TABLE_MASK;
    }
    if (first_free >= FujiDynEngine::MMIO_SHADOW_PAGE_TABLE_SIZE) return -2;
    auto& slot = engine->mmio_shadow_pages[first_free];
    slot.active.store(2u, std::memory_order_release); /* tombstone while updating */
    slot.phys_page_base = phys_page_base;
    slot.word_count = word_count;
    slot.flags = flags;
    if (words_buf != nullptr) {
        slot.owned_words.reset();
        slot.owned_bitmap.reset();
        slot.words_ptr = words_buf;
        slot.valid_bitmap_ptr = read_valid_bitmap;
    } else {
        if (!slot.owned_words) slot.owned_words = std::make_unique<std::array<uint32_t, 1024>>();
        if (!slot.owned_bitmap) slot.owned_bitmap = std::make_unique<std::array<uint64_t, 16>>();
        fuji_avx2_tlb_flush_all_u64(reinterpret_cast<uint64_t*>(slot.owned_words->data()), 512u);
        fuji_avx2_tlb_flush_all_u64(slot.owned_bitmap->data(), 16u);
        slot.words_ptr = slot.owned_words->data();
        slot.valid_bitmap_ptr = slot.owned_bitmap->data();
    }
    slot.active.store(1u, std::memory_order_release);
    engine->recompute_mmio_shadow_bounds();
    return 0;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_mmio_shadow_update_word(
    FujiDynEngine* engine, uint32_t phys_addr, uint32_t value, uint32_t valid) {
    if (!engine || (phys_addr & 3u) != 0u) return -1;
    const uint32_t page = phys_addr & ~0xFFFu;
    const uint32_t word_idx = (phys_addr & 0xFFFu) >> 2;
    uint32_t idx = FujiDynEngine::hash_mmio_shadow_page(page);
    for (uint32_t probe = 0u; probe < FujiDynEngine::MMIO_SHADOW_PAGE_TABLE_SIZE; ++probe) {
        auto& sp = engine->mmio_shadow_pages[idx];
        const uint32_t st = sp.active.load(std::memory_order_acquire);
        if (st == 0u) return -2;
        if (st == 1u && sp.phys_page_base == page) {
            if (word_idx >= sp.word_count || !sp.words_ptr || !sp.valid_bitmap_ptr) return -1;
            auto* wptr = const_cast<uint32_t*>(sp.words_ptr);
            auto* bptr = const_cast<uint64_t*>(sp.valid_bitmap_ptr);
            const uint64_t bit = 1ull << (word_idx & 63u);
            if (valid != 0u) {
                std::atomic_ref<uint32_t>(wptr[word_idx]).store(value, std::memory_order_release);
                std::atomic_ref<uint64_t>(bptr[word_idx >> 6]).fetch_or(bit, std::memory_order_release);
            } else {
                std::atomic_ref<uint64_t>(bptr[word_idx >> 6]).fetch_and(~bit, std::memory_order_release);
            }
            return 0;
        }
        idx = (idx + 1u) & FujiDynEngine::MMIO_SHADOW_PAGE_TABLE_MASK;
    }
    return -2;
}

FUJI_DYN_EXPORT int32_t fuji_dyn_mmio_shadow_unregister_page(FujiDynEngine* engine, uint32_t phys_page_base) {
    if (!engine || (phys_page_base & 0xFFFu) != 0u) return -1;
    std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
    uint32_t idx = FujiDynEngine::hash_mmio_shadow_page(phys_page_base);
    for (uint32_t probe = 0u; probe < FujiDynEngine::MMIO_SHADOW_PAGE_TABLE_SIZE; ++probe) {
        auto& sp = engine->mmio_shadow_pages[idx];
        const uint32_t st = sp.active.load(std::memory_order_acquire);
        if (st == 0u) return -2;
        if (st == 1u && sp.phys_page_base == phys_page_base) {
            sp.active.store(2u, std::memory_order_release); /* tombstone preserves probe chain */
            sp.words_ptr = nullptr;
            sp.valid_bitmap_ptr = nullptr;
            sp.owned_words.reset();
            sp.owned_bitmap.reset();
            engine->recompute_mmio_shadow_bounds();
            return 0;
        }
        idx = (idx + 1u) & FujiDynEngine::MMIO_SHADOW_PAGE_TABLE_MASK;
    }
    return -2;
}

FUJI_DYN_EXPORT void fuji_dyn_mmio_shadow_clear(FujiDynEngine* engine) {
    if (!engine) return;
    std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
    for (auto& sp : engine->mmio_shadow_pages) {
        sp.active.store(0u, std::memory_order_release);
        sp.phys_page_base = 0u;
        sp.word_count = 0u;
        sp.flags = 0u;
        sp.words_ptr = nullptr;
        sp.valid_bitmap_ptr = nullptr;
        sp.owned_words.reset();
        sp.owned_bitmap.reset();
    }
    engine->recompute_mmio_shadow_bounds();
}

FUJI_DYN_EXPORT int32_t fuji_dyn_set_ro_aperture(
    FujiDynEngine* engine, uint32_t phys_base, uint32_t size,
    const uint8_t* backing_ptr, uint32_t write_policy) {
    if (!engine || size == 0u || (static_cast<uint64_t>(phys_base) + size) > PHYS_ADDR_32BIT) return -1;
    if (write_policy > FUJI_DYN_RO_APERTURE_WRITE_UPCALL) return -1;
    std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
    uint32_t cnt = engine->ro_aperture_count.load(std::memory_order_acquire);
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (engine->ro_apertures[i].phys_base == phys_base && engine->ro_apertures[i].size == size) {
            engine->ro_apertures[i].backing_ptr = backing_ptr;
            engine->ro_apertures[i].write_policy = write_policy;
            engine->recompute_ro_aperture_bounds(cnt);
            return 0;
        }
    }
    if (cnt >= FujiDynEngine::MAX_RO_APERTURES) return -2;
    engine->ro_apertures[cnt] = FujiDynEngine::RoAperture{phys_base, size, backing_ptr, write_policy};
    engine->recompute_ro_aperture_bounds(cnt + 1u);
    return 0;
}

FUJI_DYN_EXPORT void fuji_dyn_clear_ro_apertures(FujiDynEngine* engine) {
    if (!engine) return;
    std::lock_guard<std::mutex> lk(engine->ro_mmio_lock);
    engine->recompute_ro_aperture_bounds(0u);
}

/* ---- Opt-In Real-Silicon SPX4 Strict CPU Profile & Thumb Execution Trap ---- */

FUJI_DYN_EXPORT int32_t fuji_dyn_set_cpu_profile(FujiDynEngine* engine, uint32_t profile) {
    if (!engine) return -1;
    if (profile != FUJI_CPU_PROFILE_DEFAULT && profile != FUJI_CPU_PROFILE_SPX4_STRICT) return -1;
    engine->cpu_profile = profile;
    for (auto& c : engine->cores) {
        if (c) {
            c->apply_cpu_profile_cp15();
            c->sync_vfp_enable_state();
        }
    }
    return 0;
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_cpu_profile(FujiDynEngine* engine) {
    return engine ? engine->cpu_profile : FUJI_CPU_PROFILE_DEFAULT;
}

FUJI_DYN_EXPORT void fuji_dyn_set_trap_thumb(FujiDynEngine* engine, uint32_t enabled) {
    if (!engine) return;
    engine->trap_thumb = (enabled != 0u);
    for (auto& c : engine->cores) {
        if (c) c->sync_vfp_enable_state();
    }
}

FUJI_DYN_EXPORT uint32_t fuji_dyn_get_trap_thumb(FujiDynEngine* engine) {
    return (engine && engine->trap_thumb) ? 1u : 0u;
}

/* ---- 8 GiB LPAE Sparse Physical Backing API ---- */

FUJI_DYN_EXPORT void* fuji_dyn_map_backing64(FujiDynEngine* engine, uint64_t phys_addr, uint64_t size, uint32_t perms) {
    if (!engine || size == 0u || (phys_addr & 0xFFFull) != 0u || (size & 0xFFFull) != 0u) return nullptr;
    if (phys_addr >= PHYS_ADDR_LIMIT || size > (PHYS_ADDR_LIMIT - phys_addr)) return nullptr;
    uint8_t* ptr = nullptr;
    bool fastmem_backed = false;
    if (engine->fastmem.active()) {
        ptr = engine->fastmem.map_backing64(phys_addr, size, perms);
        if (ptr != nullptr) fastmem_backed = true;
    }
    if (ptr == nullptr) {
        if (phys_addr < PHYS_ADDR_32BIT) return nullptr;
        ptr = alloc_demand_zero_ram(size);
        if (ptr == nullptr) return nullptr;
    }
    const int32_t rc = engine->bus.map_ram(phys_addr, size, ptr, perms);
    if (rc != 0) {
        if (fastmem_backed) engine->fastmem.unmap_backing64(phys_addr, size);
        else free_demand_zero_ram(ptr, size);
        return nullptr;
    }
    if (!fastmem_backed) {
        engine->high_ram_backings.push_back(HighRamBacking{phys_addr, size, ptr});
    }
    for (auto& c : engine->cores) {
        if (c) c->mmu.flush();
    }
    if (phys_addr < PHYS_ADDR_32BIT) {
        engine->fastmem.invalidate_all();
    }
    return ptr;
}

FUJI_DYN_EXPORT void* fuji_dyn_map_backing(FujiDynEngine* engine, uint32_t phys_addr, uint32_t size, uint32_t perms) {
    return fuji_dyn_map_backing64(engine, static_cast<uint64_t>(phys_addr), static_cast<uint64_t>(size), perms);
}

FUJI_DYN_EXPORT int32_t fuji_dyn_unmap_backing64(FujiDynEngine* engine, uint64_t phys_addr, uint64_t size) {
    return fuji_dyn_unmap_ram64(engine, phys_addr, size);
}

FUJI_DYN_EXPORT void* fuji_dyn_get_ram_host_ptr64(FujiDynEngine* engine, uint64_t phys_base) {
    if (!engine) return nullptr;
    if (void* p = engine->fastmem.find_host_rw64(phys_base)) return p;
    for (const auto& hb : engine->high_ram_backings) {
        if (hb.phys_base == phys_base) return hb.ptr;
    }
    return nullptr;
}

} /* extern "C" */
