#ifndef FUJI_DYNARMIC_MMU_TLB_HPP
#define FUJI_DYNARMIC_MMU_TLB_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

#include <dynarmic/a32_sys/cp15.hpp>
#include "fuji_avx2_asm.h"

namespace Dynarmic::A32Sys {

/* Generic physical memory region permission bitflags */
inline constexpr std::uint32_t PERM_READ  = 1u << 0;
inline constexpr std::uint32_t PERM_WRITE = 1u << 1;
inline constexpr std::uint32_t PERM_EXEC  = 1u << 2;
inline constexpr std::uint32_t PERM_ALL   = PERM_READ | PERM_WRITE | PERM_EXEC;

/* ARMv7-A Short-Descriptor 40-bit physical address limit (Supersection PA[39:0]) */
inline constexpr std::uint64_t PHYS_ADDR_LIMIT = 1ull << 40;
inline constexpr std::uint64_t PHYS_ADDR_32BIT = 0x100000000ull;

/* ARMv7-A Short-Descriptor Fault Status codes (DFSR/IFSR[3:0]) */
inline constexpr std::uint32_t FAULT_NONE                 = 0x00u;
inline constexpr std::uint32_t FAULT_ALIGNMENT            = 0x01u;
inline constexpr std::uint32_t FAULT_SECTION_ACCESS_FLAG  = 0x03u;
inline constexpr std::uint32_t FAULT_SECTION_TRANSLATION  = 0x05u;
inline constexpr std::uint32_t FAULT_PAGE_ACCESS_FLAG     = 0x06u;
inline constexpr std::uint32_t FAULT_PAGE_TRANSLATION     = 0x07u;
inline constexpr std::uint32_t FAULT_SYNC_EXTERNAL_ABORT  = 0x08u;
inline constexpr std::uint32_t FAULT_SECTION_DOMAIN       = 0x09u;
inline constexpr std::uint32_t FAULT_PAGE_DOMAIN          = 0x0Bu;
inline constexpr std::uint32_t FAULT_L1_EXTERNAL_ABORT    = 0x0Cu;
inline constexpr std::uint32_t FAULT_SECTION_PERMISSION   = 0x0Du;
inline constexpr std::uint32_t FAULT_L2_EXTERNAL_ABORT    = 0x0Eu;
inline constexpr std::uint32_t FAULT_PAGE_PERMISSION      = 0x0Fu;

/* ARMv7-A Long-Descriptor (LPAE, TTBCR.EAE == 1) Fault Status codes (DFSR/IFSR: EAE=bit9, STATUS[5:0]) */
inline constexpr std::uint32_t FAULT_LPAE_EAE_BIT            = 1u << 9;
inline constexpr std::uint32_t FAULT_LPAE_TRANSLATION_BASE   = 0x04u; /* | level (1..3) => 0x05..0x07 */
inline constexpr std::uint32_t FAULT_LPAE_ACCESS_FLAG_BASE   = 0x08u; /* | level (1..3) => 0x09..0x0B */
inline constexpr std::uint32_t FAULT_LPAE_PERMISSION_BASE    = 0x0Cu; /* | level (1..3) => 0x0D..0x0F */
inline constexpr std::uint32_t FAULT_LPAE_SYNC_EXTERNAL      = 0x10u; /* not on translation table walk */
inline constexpr std::uint32_t FAULT_LPAE_WALK_EXT_BASE      = 0x14u; /* | level (1..3) => 0x15..0x17 */
inline constexpr std::uint32_t FAULT_LPAE_ALIGNMENT          = 0x21u;

/* Extended CP15 state for VMSAv7 LPAE (64-bit TTBR0/TTBR1/PAR + AMAIR0/AMAIR1). */
struct FujiCp15State : Cp15State {
    std::uint64_t ttbr0_64 = 0u;
    std::uint64_t ttbr1_64 = 0u;
    std::uint64_t par_64 = 0u;
    std::uint32_t amair0 = 0u;
    std::uint32_t amair1 = 0u;

    void reset(std::uint32_t id, std::uint32_t cbar) {
        Cp15State::reset(id, cbar);
        ttbr0_64 = 0u;
        ttbr1_64 = 0u;
        par_64 = 0u;
        amair0 = 0u;
        amair1 = 0u;
    }

    inline bool is_lpae() const {
        return (ttbcr & (1u << 31)) != 0u;
    }

    inline std::uint8_t current_asid() const {
        if (is_lpae()) {
            const std::uint64_t ttbr = ((ttbcr & (1u << 22)) != 0u) ? ttbr1_64 : ttbr0_64;
            return static_cast<std::uint8_t>((ttbr >> 48) & 0xFFu);
        }
        return Cp15State::current_asid();
    }

    inline std::uint32_t alignment_fault_fsr(bool is_write) const {
        const std::uint32_t wnr = is_write ? (1u << 11) : 0u;
        return wnr | (is_lpae() ? (FAULT_LPAE_EAE_BIT | FAULT_LPAE_ALIGNMENT) : FAULT_ALIGNMENT);
    }

    inline std::uint32_t ext_abort_fault_fsr(bool is_write) const {
        const std::uint32_t wnr = is_write ? (1u << 11) : 0u;
        return wnr | (is_lpae() ? (FAULT_LPAE_EAE_BIT | FAULT_LPAE_SYNC_EXTERNAL) : FAULT_SYNC_EXTERNAL_ABORT);
    }

    inline std::uint32_t default_pabt_fsr() const {
        return is_lpae() ? (FAULT_LPAE_EAE_BIT | FAULT_LPAE_TRANSLATION_BASE | 1u) : FAULT_SECTION_TRANSLATION;
    }
};

struct RamRegion {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    std::uint64_t end = 0;
    std::uint8_t* ptr = nullptr;
    std::uint32_t perms = PERM_ALL;
    std::unique_ptr<std::uint8_t[]> owned;
};

struct MmioRegion {
    std::uint32_t base = 0;
    std::uint32_t size = 0;
    std::uint64_t end = 0;
};

class PhysMemoryBus {
public:
    static constexpr std::size_t INVALID_IDX = std::numeric_limits<std::size_t>::max();

    std::int32_t map_ram(std::uint64_t phys_base, std::uint64_t size, void* host_ptr, std::uint32_t perms) {
        if (size == 0 || phys_base >= PHYS_ADDR_LIMIT || size > (PHYS_ADDR_LIMIT - phys_base)) [[unlikely]] {
            return -1;
        }
        const std::uint64_t end = phys_base + size;
        for (const auto& r : ram_regions_) {
            if (phys_base < r.end && end > r.base) [[unlikely]] {
                return -2; /* overlap */
            }
        }
        RamRegion reg;
        reg.base = phys_base;
        reg.size = size;
        reg.end = end;
        reg.perms = perms & PERM_ALL;
        if (host_ptr != nullptr) {
            reg.ptr = static_cast<std::uint8_t*>(host_ptr);
        } else {
            if (size > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) [[unlikely]] {
                return -1;
            }
            reg.owned = std::make_unique<std::uint8_t[]>(static_cast<std::size_t>(size));
            const std::size_t sz_bytes = static_cast<std::size_t>(size);
            const std::size_t qwords = sz_bytes >> 3;
            if (qwords > 0u) {
                fuji_avx2_tlb_flush_all_u64(reinterpret_cast<std::uint64_t*>(reg.owned.get()), qwords);
            }
            if ((sz_bytes & 7u) != 0u) {
                std::memset(reg.owned.get() + (qwords << 3), 0, sz_bytes & 7u);
            }
            reg.ptr = reg.owned.get();
        }
        ram_regions_.push_back(std::move(reg));
        std::sort(ram_regions_.begin(), ram_regions_.end(),
                  [](const RamRegion& a, const RamRegion& b) { return a.base < b.base; });
        last_ram_idx_.store(INVALID_IDX, std::memory_order_relaxed);
        refresh_primary_ram_cache();
        return 0;
    }

    std::int32_t unmap_ram(std::uint64_t phys_base, std::uint64_t size) {
        if (size == 0 || phys_base >= PHYS_ADDR_LIMIT || size > (PHYS_ADDR_LIMIT - phys_base)) [[unlikely]] {
            return -1;
        }
        const std::uint64_t end = phys_base + size;
        auto it = std::remove_if(ram_regions_.begin(), ram_regions_.end(), [&](const RamRegion& r) {
            return r.base == phys_base && r.end == end;
        });
        if (it == ram_regions_.end()) [[unlikely]] return -2;
        ram_regions_.erase(it, ram_regions_.end());
        last_ram_idx_.store(INVALID_IDX, std::memory_order_relaxed);
        refresh_primary_ram_cache();
        return 0;
    }

    std::uint64_t primary_ram_base() const { return primary_ram_base_; }
    std::uint64_t primary_ram_end() const { return primary_ram_end_; }
    std::uint8_t* primary_ram_host() const { return primary_ram_host_; }

    std::int32_t map_mmio(std::uint32_t phys_base, std::uint32_t size) {
        if (size == 0 || (static_cast<std::uint64_t>(phys_base) + size) > PHYS_ADDR_32BIT) [[unlikely]] {
            return -1;
        }
        const std::uint64_t end = static_cast<std::uint64_t>(phys_base) + size;
        MmioRegion reg{phys_base, size, end};
        mmio_regions_.push_back(reg);
        std::sort(mmio_regions_.begin(), mmio_regions_.end(),
                  [](const MmioRegion& a, const MmioRegion& b) { return a.base < b.base; });
        refresh_mmio_bounds();
        return 0;
    }

    std::int32_t unmap_mmio(std::uint32_t phys_base, std::uint32_t size) {
        if (size == 0) [[unlikely]] return -1;
        const std::uint64_t end = static_cast<std::uint64_t>(phys_base) + size;
        auto it = std::remove_if(mmio_regions_.begin(), mmio_regions_.end(), [&](const MmioRegion& r) {
            return r.base == phys_base && r.end == end;
        });
        if (it == mmio_regions_.end()) [[unlikely]] return -2;
        mmio_regions_.erase(it, mmio_regions_.end());
        refresh_mmio_bounds();
        return 0;
    }

    inline const RamRegion* find_ram(std::uint64_t pa, std::uint64_t size) const {
        if (size == 0 || pa >= PHYS_ADDR_LIMIT || size > (PHYS_ADDR_LIMIT - pa)) [[unlikely]] return nullptr;
        const std::uint64_t end = pa + size;
        if (primary_ram_host_ != nullptr && pa >= primary_ram_base_ && end <= primary_ram_end_) [[likely]] {
            return &ram_regions_[primary_ram_idx_];
        }
        const std::size_t cached_ram = last_ram_idx_.load(std::memory_order_relaxed);
        if (cached_ram < ram_regions_.size()) {
            const auto& r = ram_regions_[cached_ram];
            if (pa >= r.base && end <= r.end) [[likely]] return &r;
        }
        std::size_t lo = 0;
        std::size_t hi = ram_regions_.size();
        while (lo < hi) {
            const std::size_t mid = lo + ((hi - lo) >> 1);
            const auto& r = ram_regions_[mid];
            if (pa < r.base) {
                hi = mid;
            } else if (pa >= r.end) {
                lo = mid + 1;
            } else {
                if (end <= r.end) [[likely]] {
                    last_ram_idx_.store(mid, std::memory_order_relaxed);
                    return &r;
                }
                return nullptr;
            }
        }
        return nullptr;
    }

    inline bool is_mmio(std::uint64_t pa) const {
        if (pa >= PHYS_ADDR_32BIT) [[unlikely]] return false;
        const std::uint32_t pa32 = static_cast<std::uint32_t>(pa);
        if (pa32 < mmio_min_base_ || pa >= mmio_max_end_) [[likely]] {
            return false;
        }
        const std::size_t cached_mmio = last_mmio_idx_.load(std::memory_order_relaxed);
        if (cached_mmio < mmio_regions_.size()) {
            const auto& r = mmio_regions_[cached_mmio];
            if (pa32 >= r.base && pa < r.end) [[likely]] return true;
        }
        std::size_t lo = 0;
        std::size_t hi = mmio_regions_.size();
        while (lo < hi) {
            const std::size_t mid = lo + ((hi - lo) >> 1);
            const auto& r = mmio_regions_[mid];
            if (pa32 < r.base) {
                hi = mid;
            } else if (pa >= r.end) {
                lo = mid + 1;
            } else {
                last_mmio_idx_.store(mid, std::memory_order_relaxed);
                return true;
            }
        }
        return false;
    }

    inline bool read_phys_u32(std::uint64_t pa, std::uint32_t& out) const {
        if (pa > (PHYS_ADDR_LIMIT - 4ull)) [[unlikely]] return false;
        const std::uint64_t end = pa + 4ull;
        if (primary_ram_host_ != nullptr && pa >= primary_ram_base_ && end <= primary_ram_end_) [[likely]] {
            std::memcpy(&out, primary_ram_host_ + (pa - primary_ram_base_), 4u);
            return true;
        }
        const auto* r = find_ram(pa, 4u);
        if (!r) [[unlikely]] return false;
        std::memcpy(&out, r->ptr + (pa - r->base), 4u);
        return true;
    }

    inline bool read_phys_u64(std::uint64_t pa, std::uint64_t& out) const {
        if (pa > (PHYS_ADDR_LIMIT - 8ull)) [[unlikely]] return false;
        const std::uint64_t end = pa + 8ull;
        if (primary_ram_host_ != nullptr && pa >= primary_ram_base_ && end <= primary_ram_end_) [[likely]] {
            std::memcpy(&out, primary_ram_host_ + (pa - primary_ram_base_), 8u);
            return true;
        }
        const auto* r = find_ram(pa, 8u);
        if (!r) [[unlikely]] return false;
        std::memcpy(&out, r->ptr + (pa - r->base), 8u);
        return true;
    }

    inline std::int32_t mem_read(std::uint64_t pa, void* dst, std::uint32_t size) const {
        if (size == 0) [[unlikely]] return 0;
        if (pa >= PHYS_ADDR_LIMIT || size > (PHYS_ADDR_LIMIT - pa)) [[unlikely]] return -1;
        const std::uint64_t end = pa + size;
        if (primary_ram_host_ != nullptr && pa >= primary_ram_base_ && end <= primary_ram_end_) [[likely]] {
            if (size >= 64u) {
                fuji_avx2_memcpy(dst, primary_ram_host_ + (pa - primary_ram_base_), size);
            } else {
                std::memcpy(dst, primary_ram_host_ + (pa - primary_ram_base_), size);
            }
            return 0;
        }
        const auto* r = find_ram(pa, size);
        if (!r) [[unlikely]] return -1;
        if (size >= 64u) {
            fuji_avx2_memcpy(dst, r->ptr + (pa - r->base), size);
        } else {
            std::memcpy(dst, r->ptr + (pa - r->base), size);
        }
        return 0;
    }

    inline std::int32_t mem_write(std::uint64_t pa, const void* src, std::uint32_t size) {
        if (size == 0) [[unlikely]] return 0;
        if (pa >= PHYS_ADDR_LIMIT || size > (PHYS_ADDR_LIMIT - pa)) [[unlikely]] return -1;
        const std::uint64_t end = pa + size;
        if (primary_ram_host_ != nullptr && pa >= primary_ram_base_ && end <= primary_ram_end_) [[likely]] {
            if (size >= 64u) {
                fuji_avx2_memcpy(primary_ram_host_ + (pa - primary_ram_base_), src, size);
            } else {
                std::memcpy(primary_ram_host_ + (pa - primary_ram_base_), src, size);
            }
            return 0;
        }
        const auto* r = find_ram(pa, size);
        if (!r) [[unlikely]] return -1;
        if (size >= 64u) {
            fuji_avx2_memcpy(r->ptr + (pa - r->base), src, size);
        } else {
            std::memcpy(r->ptr + (pa - r->base), src, size);
        }
        return 0;
    }

private:
    void refresh_primary_ram_cache() {
        primary_ram_base_ = 0u;
        primary_ram_end_ = 0u;
        primary_ram_host_ = nullptr;
        primary_ram_idx_ = INVALID_IDX;
        std::uint64_t best_size = 0u;
        /* Prefer the largest low-32-bit RAM region so hot page-table walks stay O(1) */
        for (std::size_t i = 0; i < ram_regions_.size(); ++i) {
            const auto& r = ram_regions_[i];
            if (r.base < PHYS_ADDR_32BIT && r.size > best_size) {
                best_size = r.size;
                primary_ram_base_ = r.base;
                primary_ram_end_ = r.end;
                primary_ram_host_ = r.ptr;
                primary_ram_idx_ = i;
            }
        }
        if (primary_ram_host_ == nullptr) {
            for (std::size_t i = 0; i < ram_regions_.size(); ++i) {
                const auto& r = ram_regions_[i];
                if (r.size > best_size) {
                    best_size = r.size;
                    primary_ram_base_ = r.base;
                    primary_ram_end_ = r.end;
                    primary_ram_host_ = r.ptr;
                    primary_ram_idx_ = i;
                }
            }
        }
    }

    void refresh_mmio_bounds() {
        last_mmio_idx_.store(INVALID_IDX, std::memory_order_relaxed);
        if (mmio_regions_.empty()) {
            mmio_min_base_ = 0xFFFFFFFFu;
            mmio_max_end_ = 0u;
            return;
        }
        mmio_min_base_ = mmio_regions_.front().base;
        std::uint64_t max_end = 0u;
        for (const auto& r : mmio_regions_) {
            if (r.end > max_end) max_end = r.end;
        }
        mmio_max_end_ = max_end;
    }

    std::uint64_t primary_ram_base_ = 0u;
    std::uint64_t primary_ram_end_ = 0u;
    std::uint8_t* primary_ram_host_ = nullptr;
    std::size_t primary_ram_idx_ = INVALID_IDX;
    std::uint32_t mmio_min_base_ = 0xFFFFFFFFu;
    std::uint64_t mmio_max_end_ = 0u;
    std::vector<RamRegion> ram_regions_;
    std::vector<MmioRegion> mmio_regions_;
    mutable std::atomic<std::size_t> last_ram_idx_{INVALID_IDX};
    mutable std::atomic<std::size_t> last_mmio_idx_{INVALID_IDX};
};

struct TranslationResult {
    bool ok = false;
    bool is_mmio = false;
    bool is_ram = false;
    bool can_read = false;
    bool can_write = false;
    bool can_exec = false;
    bool device_or_strongly_ordered = false;
    bool is_global = true;
    std::uint8_t asid = 0;
    std::uint64_t phys_addr = 0;
    std::uint32_t fault_status = 0;
    std::uint32_t domain = 0;
    std::uint8_t mair_attr = 0;
    std::uint8_t shareability = 0;
    std::uint8_t* host_page_ptr = nullptr; /* non-null when 4 KiB aligned RAM page */
};

/*
 * 4096-entry direct-mapped software TLB supporting both ARMv7-A Short-Descriptor
 * (40-bit Supersection decoding) and VMSAv7 Long-Descriptor LPAE (TTBCR.EAE == 1,
 * 3-level 64-bit descriptors, 40-bit PA, AF/APTable/XNTable/PXNTable/MAIR0+MAIR1,
 * and 64-bit TTBR[55:48] ASID), paired with Dynarmic's 1M-entry direct page_table.
 */
class ArmMmuTlb {
public:
    static constexpr std::size_t TLB_ENTRIES = 4096;
    static constexpr std::uint32_t TLB_MASK = static_cast<std::uint32_t>(TLB_ENTRIES - 1);
    static constexpr std::size_t PAGE_TABLE_SIZE = 1u << 20;
    static constexpr std::uint32_t LOW_32BIT_PPAGE_LIMIT = 1u << 20;

    static constexpr std::uint8_t FLAG_READ   = 1u << 0;
    static constexpr std::uint8_t FLAG_WRITE  = 1u << 1;
    static constexpr std::uint8_t FLAG_EXEC   = 1u << 2;
    static constexpr std::uint8_t FLAG_RAM    = 1u << 3;
    static constexpr std::uint8_t FLAG_MMIO      = 1u << 4;
    static constexpr std::uint8_t FLAG_DEVICE_SO = 1u << 5;
    static constexpr std::uint8_t FLAG_GLOBAL    = 1u << 6;

    static_assert(PERM_READ == FLAG_READ && PERM_WRITE == FLAG_WRITE && PERM_EXEC == FLAG_EXEC,
                  "PERM_* constants must match TLB FLAG_* permission bits");

    struct TlbEntry {
        std::uint32_t vpage_tag = 0xFFFFFFFFu; /* vpage | (user_mode << 20) */
        std::uint32_t ppage = 0;               /* 28-bit physical 4 KiB page index (pa >> 12) for 40-bit PA */
        std::uint8_t* host_page_ptr = nullptr;
        std::uint8_t flags = 0;
        std::uint8_t asid = 0;
    };

    struct LpaePtWatchMeta {
        std::uint64_t table_base = 0u;
        std::uint32_t table_bytes = 0u;
        std::uint32_t va_base = 0u;
        std::uint32_t slot_span = 0u;
        std::uint8_t level = 0u;
    };

    explicit ArmMmuTlb(bool absolute_offset_pt = false)
        : page_table_(std::make_unique<std::array<std::uint8_t*, PAGE_TABLE_SIZE>>()),
          read_page_table_(std::make_unique<std::array<std::uint8_t*, PAGE_TABLE_SIZE>>()),
          absolute_offset_page_table_(absolute_offset_pt) {
        static_assert(sizeof(std::uint8_t*) == sizeof(std::uint64_t), "64-bit host pointers expected");
        fuji_avx2_tlb_flush_all_u64(reinterpret_cast<std::uint64_t*>(page_table_->data()), PAGE_TABLE_SIZE);
        fuji_avx2_tlb_flush_all_u64(reinterpret_cast<std::uint64_t*>(read_page_table_->data()), PAGE_TABLE_SIZE);
        fuji_avx2_tlb_flush_all_u64(tlb_tags_.data(), TLB_ENTRIES);
        dirty_pages_.reserve(1024);
        watched_l2_pages_.reserve(64);
        watched_pt_list_.reserve(128);
    }

    void set_shared_pt_watch(std::atomic<std::uint8_t>* shared_state, std::uint8_t core_bit) {
        shared_pt_state_ = shared_state;
        core_watch_bit_ = core_bit;
    }

    void set_view_lpae_epoch(const std::atomic<std::uint64_t>* epoch_ptr) {
        view_lpae_epoch_ptr_ = epoch_ptr;
    }

    void set_peer_tlbs(const ArmMmuTlb* const* peers, std::uint32_t count) {
        peer_tlb_count_ = std::min<std::uint32_t>(count, static_cast<std::uint32_t>(peer_tlbs_.size()));
        for (std::uint32_t i = 0u; i < peer_tlb_count_; ++i) {
            peer_tlbs_[i] = peers[i];
        }
    }

    template <typename Fn>
    void set_on_pt_watch(Fn&& fn) {
        on_pt_watch_ = std::forward<Fn>(fn);
    }

    inline void mark_pt_watch_synced_64(std::uint64_t ppage) {
        if (!shared_pt_state_ || ppage >= LOW_32BIT_PPAGE_LIMIT) return;
        const std::uint32_t p32 = static_cast<std::uint32_t>(ppage);
        std::uint8_t cur = shared_pt_state_[p32].load(std::memory_order_relaxed);
        while ((cur & 0x0Fu) != 0u && (cur & 0x80u) == 0u) {
            const std::uint8_t next = static_cast<std::uint8_t>(cur | 0x80u);
            if (shared_pt_state_[p32].compare_exchange_weak(
                    cur, next, std::memory_order_seq_cst, std::memory_order_relaxed)) {
                break;
            }
        }
    }

    void unpublish_phys_page(std::uint32_t ppage) {
        for (std::uint32_t vpage : dirty_pages_) {
            const std::uint32_t idx = vpage & TLB_MASK;
            const std::uint64_t tag64 = tlb_tags_[idx];
            if ((tag64 & (1ull << 21)) == 0ull ||
                (static_cast<std::uint32_t>(tag64) & 0xFFFFFu) != vpage ||
                tlb_[idx].ppage == ppage) {
                (*page_table_)[vpage] = nullptr;
            }
        }
    }

    std::array<std::uint8_t*, PAGE_TABLE_SIZE>* page_table_ptr() { return page_table_.get(); }
    std::array<std::uint8_t*, PAGE_TABLE_SIZE>* read_page_table_ptr() { return read_page_table_.get(); }

    bool absolute_offset_page_table() const { return absolute_offset_page_table_; }

    void set_absolute_offset_page_table(bool enable) {
        if (absolute_offset_page_table_ != enable) {
            flush();
            absolute_offset_page_table_ = enable;
        }
    }

    void set_code_write_watch(bool enable) {
        if (enable && !watched_code_pages_) {
            watched_code_pages_ = std::make_unique<std::array<std::uint64_t, 16384>>();
            watched_code_pages_->fill(0ull);
        }
        code_write_watch_enabled_ = enable;
        if (!enable && watched_code_pages_) {
            watched_code_pages_->fill(0ull);
        }
    }

    inline bool is_watched_code_page(std::uint32_t ppage) const {
        if (!code_write_watch_enabled_ || !watched_code_pages_ || ppage >= LOW_32BIT_PPAGE_LIMIT) [[likely]] {
            return false;
        }
        return ((*watched_code_pages_)[ppage >> 6] & (1ull << (ppage & 63u))) != 0ull;
    }

    void watch_code_page(std::uint32_t ppage) {
        if (!code_write_watch_enabled_ || !watched_code_pages_ || ppage >= LOW_32BIT_PPAGE_LIMIT) return;
        const std::uint64_t bit = 1ull << (ppage & 63u);
        std::uint64_t& word = (*watched_code_pages_)[ppage >> 6];
        if ((word & bit) == 0ull) {
            word |= bit;
            unpublish_phys_page(ppage);
        }
    }

    void unwatch_code_page(std::uint32_t ppage) {
        if (!watched_code_pages_ || ppage >= LOW_32BIT_PPAGE_LIMIT) return;
        (*watched_code_pages_)[ppage >> 6] &= ~(1ull << (ppage & 63u));
    }

    void clear_watched_code_pages() {
        if (watched_code_pages_) {
            fuji_avx2_tlb_flush_all_u64(watched_code_pages_->data(), watched_code_pages_->size());
        }
    }

    inline void invalidate_mru() {
        mru_entry_.vpage_tag = 0xFFFFFFFFu;
        mmio_mru_entry_.vpage_tag = 0xFFFFFFFFu;
    }

    void flush_all() {
        flush();
    }

    void flush_tlb_mappings() {
        invalidate_mru();
        if (dirty_pages_.size() > 16384u) {
            fuji_avx2_tlb_flush_all_u64(reinterpret_cast<std::uint64_t*>(page_table_->data()), PAGE_TABLE_SIZE);
            fuji_avx2_tlb_flush_all_u64(reinterpret_cast<std::uint64_t*>(read_page_table_->data()), PAGE_TABLE_SIZE);
        } else {
            for (std::uint32_t vpage : dirty_pages_) {
                (*page_table_)[vpage] = nullptr;
                (*read_page_table_)[vpage] = nullptr;
            }
        }
        dirty_pages_.clear();
        fuji_avx2_tlb_flush_all_u64(tlb_tags_.data(), TLB_ENTRIES);
    }

    /* Full AVX2 non-temporal clear of TLB tags, direct page tables, and watch bitmaps (for fast engine reset). */
    void flush_full_avx2() {
        invalidate_mru();
        if (!dirty_pages_.empty()) {
            if (dirty_pages_.size() > 16384u) {
                fuji_avx2_tlb_flush_all_u64(reinterpret_cast<std::uint64_t*>(page_table_->data()), PAGE_TABLE_SIZE);
                fuji_avx2_tlb_flush_all_u64(reinterpret_cast<std::uint64_t*>(read_page_table_->data()), PAGE_TABLE_SIZE);
            } else {
                for (std::uint32_t vpage : dirty_pages_) {
                    (*page_table_)[vpage] = nullptr;
                    (*read_page_table_)[vpage] = nullptr;
                }
            }
            dirty_pages_.clear();
        }
        fuji_avx2_tlb_flush_all_u64(tlb_tags_.data(), TLB_ENTRIES);
        clear_watched_code_pages();
        watched_l1_page_ = 0xFFFFFFFFu;
        watched_l2_pages_.clear();
        if (watched_pt_bitmap_ && !watched_pt_list_.empty()) {
            for (std::uint32_t p : watched_pt_list_) {
                (*watched_pt_bitmap_)[p >> 6] = 0ull;
            }
        }
        watched_pt_list_.clear();
        if (has_high_pt_pages_.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lk(high_pt_lock_);
            watched_high_pt_pages_.clear();
            has_high_pt_pages_.store(false, std::memory_order_release);
        }
        ctrl_synced_ = false;
    }

    void flush_tlb_preserving_pt_watch() {
        flush_tlb_mappings();
    }

    void flush() {
        flush_tlb_mappings();
        watched_l1_page_ = 0xFFFFFFFFu;
        watched_l2_pages_.clear();
        if (++lpae_slot_gen_ == 0u) {
            lpae_slot_gen_ = 1u;
            lpae_watch_slots_.fill(LpaeWatchSlot{});
        }
        if (!watched_pt_list_.empty()) {
            if (shared_pt_state_) {
                for (std::uint32_t p : watched_pt_list_) {
                    std::uint8_t cur = shared_pt_state_[p].load(std::memory_order_relaxed);
                    for (;;) {
                        std::uint8_t next = static_cast<std::uint8_t>(cur & ~core_watch_bit_);
                        if ((next & 0x0Fu) == 0u) next = 0u;
                        if (shared_pt_state_[p].compare_exchange_weak(
                                cur, next, std::memory_order_seq_cst, std::memory_order_relaxed)) {
                            break;
                        }
                    }
                }
            }
            if (watched_pt_bitmap_) {
                for (std::uint32_t p : watched_pt_list_) {
                    (*watched_pt_bitmap_)[p >> 6] = 0ull;
                }
            }
            watched_pt_list_.clear();
        }
        if (has_high_pt_pages_.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lk(high_pt_lock_);
            watched_high_pt_pages_.clear();
            has_high_pt_pages_.store(false, std::memory_order_release);
        }
    }

    /* Clear only the direct fastmem fallback page_table_ entries (which lack USR/SVC tag),
     * preserving the USR-tagged tlb_ entries, MRUs, and watched page-table pages. */
    void flush_page_table_only() {
        for (std::uint32_t vpage : dirty_pages_) {
            (*page_table_)[vpage] = nullptr;
            (*read_page_table_)[vpage] = nullptr;
        }
        dirty_pages_.clear();
    }

    /* Preserve global kernel TLB & page_table_ mappings as well as ASID-tagged software TLB
     * entries across TTBR0 / ASID context switches; clear only non-global page_table_ slots. */
    void on_asid_switch(std::uint8_t new_asid) {
        if (mru_entry_.vpage_tag != 0xFFFFFFFFu &&
            (mru_entry_.flags & FLAG_GLOBAL) == 0u && mru_entry_.asid != new_asid) {
            mru_entry_.vpage_tag = 0xFFFFFFFFu;
        }
        if (mmio_mru_entry_.vpage_tag != 0xFFFFFFFFu &&
            (mmio_mru_entry_.flags & FLAG_GLOBAL) == 0u && mmio_mru_entry_.asid != new_asid) {
            mmio_mru_entry_.vpage_tag = 0xFFFFFFFFu;
        }
        std::size_t write_idx = 0u;
        for (std::size_t i = 0u; i < dirty_pages_.size(); ++i) {
            const std::uint32_t vpage = dirty_pages_[i];
            const std::uint64_t tag64 = tlb_tags_[vpage & TLB_MASK];
            if ((tag64 & (1ull << 21)) != 0ull &&
                (static_cast<std::uint32_t>(tag64) & 0xFFFFFu) == vpage &&
                (tag64 & (1ull << 22)) != 0ull) {
                dirty_pages_[write_idx++] = vpage;
            } else {
                (*page_table_)[vpage] = nullptr;
                (*read_page_table_)[vpage] = nullptr;
            }
        }
        dirty_pages_.resize(write_idx);
    }

    void flush_va(std::uint32_t va) {
        const std::uint32_t vpage = va >> 12;
        if ((mru_entry_.vpage_tag & 0xFFFFFu) == vpage) {
            mru_entry_.vpage_tag = 0xFFFFFFFFu;
        }
        if ((mmio_mru_entry_.vpage_tag & 0xFFFFFu) == vpage) {
            mmio_mru_entry_.vpage_tag = 0xFFFFFFFFu;
        }
        (*page_table_)[vpage] = nullptr;
        (*read_page_table_)[vpage] = nullptr;
        const std::uint32_t idx = vpage & TLB_MASK;
        if ((tlb_tags_[idx] & 0xFFFFFull) == vpage) {
            tlb_tags_[idx] = 0ull;
        }
    }

    void flush_asid(std::uint8_t asid) {
        if (mru_entry_.vpage_tag != 0xFFFFFFFFu &&
            (mru_entry_.flags & FLAG_GLOBAL) == 0u && mru_entry_.asid == asid) {
            mru_entry_.vpage_tag = 0xFFFFFFFFu;
        }
        if (mmio_mru_entry_.vpage_tag != 0xFFFFFFFFu &&
            (mmio_mru_entry_.flags & FLAG_GLOBAL) == 0u && mmio_mru_entry_.asid == asid) {
            mmio_mru_entry_.vpage_tag = 0xFFFFFFFFu;
        }
        for (std::uint32_t vpage : dirty_pages_) {
            const std::uint64_t tag64 = tlb_tags_[vpage & TLB_MASK];
            if ((tag64 & (1ull << 21)) == 0ull ||
                (static_cast<std::uint32_t>(tag64) & 0xFFFFFu) != vpage ||
                ((tag64 & (1ull << 22)) == 0ull && static_cast<std::uint8_t>(tag64 >> 24) == asid)) {
                (*page_table_)[vpage] = nullptr;
                (*read_page_table_)[vpage] = nullptr;
            }
        }
        /* Branchless AVX2 masked ASID invalidation across all 4096 TLB entries (4 entries/vector). */
        constexpr std::uint64_t ASID_MASK = (0xFFull << 24) | (1ull << 22) | (1ull << 21);
        const std::uint64_t asid_match = (static_cast<std::uint64_t>(asid) << 24) | (1ull << 21);
        fuji_avx2_tlb_flush_asid(tlb_tags_.data(), nullptr, TLB_ENTRIES, ASID_MASK, asid_match);
    }

    void sync_control_state(const FujiCp15State& cp15) {
        const std::uint32_t mmu_ctrl = cp15.sctlr & ((1u << 29) | (1u << 28) | 1u);
        if (!ctrl_synced_ || mmu_ctrl != synced_mmu_ctrl_ ||
            cp15.ttbr0_64 != synced_ttbr0_64_ || cp15.ttbr1_64 != synced_ttbr1_64_ ||
            cp15.ttbcr != synced_ttbcr_ || cp15.dacr != synced_dacr_ ||
            cp15.prrr != synced_prrr_ || cp15.nmrr != synced_nmrr_) {
            if (ctrl_synced_) {
                flush();
            }
            synced_mmu_ctrl_ = mmu_ctrl;
            synced_ttbr0_64_ = cp15.ttbr0_64;
            synced_ttbr1_64_ = cp15.ttbr1_64;
            synced_ttbcr_ = cp15.ttbcr;
            synced_dacr_ = cp15.dacr;
            synced_prrr_ = cp15.prrr;
            synced_nmrr_ = cp15.nmrr;
            synced_asid_ = cp15.current_asid();
            ctrl_synced_ = true;
            return;
        }
        const std::uint8_t asid = cp15.current_asid();
        if (asid != synced_asid_) {
            invalidate_mru();
            synced_asid_ = asid;
        }
    }

    inline bool is_local_high_pt_page_64(std::uint64_t ppage) const {
        if (!has_high_pt_pages_.load(std::memory_order_acquire)) return false;
        std::lock_guard<std::mutex> lk(high_pt_lock_);
        for (std::uint64_t hp : watched_high_pt_pages_) {
            if (hp == ppage) return true;
        }
        return false;
    }

    inline bool is_watched_pt_page_64(std::uint64_t ppage) const {
        if (ppage < LOW_32BIT_PPAGE_LIMIT) {
            const std::uint32_t p32 = static_cast<std::uint32_t>(ppage);
            if (shared_pt_state_) {
                return (shared_pt_state_[p32].load(std::memory_order_acquire) & core_watch_bit_) != 0u;
            }
            if (watched_pt_bitmap_ && ((*watched_pt_bitmap_)[p32 >> 6] & (1ull << (p32 & 63u))) != 0ull) {
                return true;
            }
            return is_watched_pt_page(p32);
        }
        return is_local_high_pt_page_64(ppage);
    }

    inline bool is_globally_watched_pt_page_64(std::uint64_t ppage) const {
        if (ppage < LOW_32BIT_PPAGE_LIMIT) {
            const std::uint32_t p32 = static_cast<std::uint32_t>(ppage);
            if (shared_pt_state_) {
                return (shared_pt_state_[p32].load(std::memory_order_acquire) & 0x0Fu) != 0u;
            }
            return is_watched_pt_page_64(ppage);
        }
        if (is_local_high_pt_page_64(ppage)) return true;
        for (std::uint32_t i = 0u; i < peer_tlb_count_; ++i) {
            if (peer_tlbs_[i] && peer_tlbs_[i] != this && peer_tlbs_[i]->is_local_high_pt_page_64(ppage)) {
                return true;
            }
        }
        return false;
    }

    inline void watch_pt_page_from_sync(std::uint32_t p32, bool& out_already_synced) {
        if (!shared_pt_state_ || p32 >= LOW_32BIT_PPAGE_LIMIT) {
            out_already_synced = true;
            return;
        }
        const std::uint8_t prev = shared_pt_state_[p32].fetch_or(core_watch_bit_, std::memory_order_seq_cst);
        if (!watched_pt_bitmap_) {
            watched_pt_bitmap_ = std::make_unique<std::array<std::uint64_t, 16384>>();
            watched_pt_bitmap_->fill(0ull);
        }
        const std::uint64_t bit = 1ull << (p32 & 63u);
        std::uint64_t& w = (*watched_pt_bitmap_)[p32 >> 6];
        if ((w & bit) == 0ull) {
            w |= bit;
            watched_pt_list_.push_back(p32);
        }
        if ((prev & core_watch_bit_) == 0u) {
            unpublish_phys_page(p32);
        }
        out_already_synced = (prev & 0x80u) != 0u;
    }

    inline void unwatch_pt_page_from_sync(std::uint32_t p32) {
        if (!shared_pt_state_ || p32 >= LOW_32BIT_PPAGE_LIMIT) return;
        std::uint8_t cur = shared_pt_state_[p32].load(std::memory_order_relaxed);
        while ((cur & core_watch_bit_) != 0u) {
            std::uint8_t next = static_cast<std::uint8_t>(cur & ~core_watch_bit_);
            if ((next & 0x0Fu) == 0u) next = 0u;
            if (shared_pt_state_[p32].compare_exchange_weak(
                    cur, next, std::memory_order_seq_cst, std::memory_order_relaxed)) {
                break;
            }
        }
    }

    void watch_pt_page_64(std::uint64_t ppage, const LpaePtWatchMeta* lpae_meta = nullptr) {
        if (ppage < LOW_32BIT_PPAGE_LIMIT) {
            const std::uint32_t p32 = static_cast<std::uint32_t>(ppage);
            if (shared_pt_state_) {
                const std::uint8_t want_bits = (peer_tlb_count_ > 1u)
                    ? static_cast<std::uint8_t>(core_watch_bit_ | 0x80u)
                    : core_watch_bit_;
                const std::uint8_t cur_state = shared_pt_state_[p32].load(std::memory_order_acquire);
                if (lpae_meta != nullptr) {
                    refresh_lpae_slot_gen();
                    const LpaeWatchSlot& slot = lpae_watch_slots_[p32 & LPAE_WATCH_SLOT_MASK];
                    if ((cur_state & want_bits) == want_bits &&
                        slot.gen == lpae_slot_gen_ &&
                        slot.table_base == lpae_meta->table_base &&
                        slot.va_base == lpae_meta->va_base &&
                        slot.level == lpae_meta->level) [[likely]] {
                        return;
                    }
                } else if ((cur_state & want_bits) == want_bits) [[likely]] {
                    return;
                }
                const std::uint8_t prev = shared_pt_state_[p32].fetch_or(core_watch_bit_, std::memory_order_seq_cst);
                if (!watched_pt_bitmap_) {
                    watched_pt_bitmap_ = std::make_unique<std::array<std::uint64_t, 16384>>();
                    watched_pt_bitmap_->fill(0ull);
                }
                const std::uint64_t bit = 1ull << (p32 & 63u);
                std::uint64_t& w = (*watched_pt_bitmap_)[p32 >> 6];
                if ((w & bit) == 0ull) {
                    w |= bit;
                    watched_pt_list_.push_back(p32);
                }
                if ((prev & core_watch_bit_) == 0u) {
                    unpublish_phys_page(p32);
                }
                const bool already_synced = (prev & 0x80u) != 0u;
                if (on_pt_watch_ && (!already_synced || lpae_meta != nullptr || (prev & core_watch_bit_) == 0u)) {
                    on_pt_watch_(ppage, lpae_meta, already_synced);
                }
                if (lpae_meta != nullptr) {
                    refresh_lpae_slot_gen();
                    lpae_watch_slots_[p32 & LPAE_WATCH_SLOT_MASK] = LpaeWatchSlot{
                        lpae_meta->table_base, lpae_meta->va_base, lpae_slot_gen_, lpae_meta->level};
                }
                return;
            }
            if (!watched_pt_bitmap_) {
                watched_pt_bitmap_ = std::make_unique<std::array<std::uint64_t, 16384>>();
                watched_pt_bitmap_->fill(0ull);
            }
            const std::uint64_t bit = 1ull << (p32 & 63u);
            std::uint64_t& w = (*watched_pt_bitmap_)[p32 >> 6];
            if ((w & bit) == 0ull) {
                w |= bit;
                watched_pt_list_.push_back(p32);
                unpublish_phys_page(p32);
                if (on_pt_watch_) {
                    on_pt_watch_(ppage, lpae_meta, false);
                }
            }
            return;
        }
        bool added = false;
        {
            std::lock_guard<std::mutex> lk(high_pt_lock_);
            for (std::uint64_t hp : watched_high_pt_pages_) {
                if (hp == ppage) return;
            }
            watched_high_pt_pages_.push_back(ppage);
            has_high_pt_pages_.store(true, std::memory_order_release);
            added = true;
        }
        if (added) {
            unpublish_phys_page(static_cast<std::uint32_t>(ppage));
            if (on_pt_watch_) {
                on_pt_watch_(ppage, lpae_meta, false);
            }
        }
    }

    bool is_watched_pt_page(std::uint32_t ppage) const {
        if (ppage >= LOW_32BIT_PPAGE_LIMIT) return false;
        if (shared_pt_state_) {
            return (shared_pt_state_[ppage].load(std::memory_order_acquire) & core_watch_bit_) != 0u;
        }
        if (watched_l1_page_ != 0xFFFFFFFFu && ppage >= watched_l1_page_ && ppage < watched_l1_page_ + 4u) {
            return true;
        }
        for (std::uint32_t lp : watched_l2_pages_) {
            if (lp == ppage) return true;
        }
        return false;
    }

    void watch_pt_pages(std::uint32_t l1_ppage, std::uint32_t l2_ppage) {
        if (watched_l1_page_ != l1_ppage) {
            watched_l1_page_ = l1_ppage;
            for (std::uint32_t i = 0; i < 4u; ++i) {
                watch_pt_page_64(l1_ppage + i);
            }
        }
        if (l2_ppage != 0xFFFFFFFFu) {
            watch_pt_page_64(l2_ppage);
            if (!shared_pt_state_) {
                for (std::uint32_t lp : watched_l2_pages_) {
                    if (lp == l2_ppage) return;
                }
                if (watched_l2_pages_.size() < 256) {
                    watched_l2_pages_.push_back(l2_ppage);
                    unpublish_phys_page(l2_ppage);
                }
            }
        }
    }

    /*
     * Fast-path MMIO translation check avoiding full TranslationResult construction:
     *   - When MMU is disabled (SCTLR.M == 0), checks bus.is_mmio(va) in O(1) for identity PA = VA.
     *   - When MMU is enabled, checks dedicated 1-entry mmio_mru_entry_ (isolated from code/RAM MRU).
     * Returns true and sets out_pa only on a verified, permitted 32-bit MMIO hit.
     */
    inline bool try_translate_identity_mmio(const PhysMemoryBus& bus, const FujiCp15State& cp15,
                                            std::uint32_t va, std::uint32_t access, bool user_mode,
                                            std::uint32_t& out_pa) const {
        if ((cp15.sctlr & 1u) == 0u) {
            if (access != 0u && bus.is_mmio(va)) {
                out_pa = va;
                return true;
            }
            return false;
        }
        const std::uint32_t vpage = va >> 12;
        const std::uint32_t tag = vpage | (user_mode ? (1u << 20) : 0u);
        if (mmio_mru_entry_.vpage_tag == tag &&
            ((mmio_mru_entry_.flags & FLAG_GLOBAL) != 0u || mmio_mru_entry_.asid == cp15.current_asid()) &&
            access != 0u && (mmio_mru_entry_.flags & (FLAG_MMIO | access)) == (FLAG_MMIO | access)) [[likely]] {
            out_pa = (mmio_mru_entry_.ppage << 12) | (va & 0xFFFu);
            return true;
        }
        return false;
    }

    inline TranslationResult translate(const PhysMemoryBus& bus, const FujiCp15State& cp15,
                                       std::uint32_t va, std::uint32_t access, bool user_mode,
                                       bool populate_fast_pt) {
        const std::uint32_t vpage = va >> 12;
        const std::uint32_t tag = vpage | (user_mode ? (1u << 20) : 0u);
        const std::uint8_t cur_asid = cp15.current_asid();

        /* 1-entry MRU micro-TLB fast-check for strong spatial locality */
        if (mru_entry_.vpage_tag == tag &&
            ((mru_entry_.flags & FLAG_GLOBAL) != 0u || mru_entry_.asid == cur_asid)) [[likely]] {
            if (access != 0u && (mru_entry_.flags & access) == access) [[likely]] {
                return build_hit_result(mru_entry_, va);
            }
        }

        /* Dedicated 1-entry MMIO MRU check (prevents code/RAM fetches from evicting hot MMIO pages) */
        if (mmio_mru_entry_.vpage_tag == tag &&
            ((mmio_mru_entry_.flags & FLAG_GLOBAL) != 0u || mmio_mru_entry_.asid == cur_asid)) {
            if (access != 0u && (mmio_mru_entry_.flags & access) == access) {
                return build_hit_result(mmio_mru_entry_, va);
            }
        }

        const std::uint32_t idx = vpage & TLB_MASK;
        const std::uint64_t tag64 = tlb_tags_[idx];
        const std::uint64_t want_tag = static_cast<std::uint64_t>(tag) | (1ull << 21);
        if ((tag64 & 0x3FFFFFull) == want_tag &&
            ((tag64 & (1ull << 22)) != 0ull || static_cast<std::uint8_t>(tag64 >> 24) == cur_asid)) [[likely]] {
            const TlbEntry& cached = tlb_[idx];
            if (access != 0u && (cached.flags & access) == access) [[likely]] {
                if ((cached.flags & FLAG_MMIO) != 0u) {
                    mmio_mru_entry_ = cached;
                } else {
                    mru_entry_ = cached;
                }
                return build_hit_result(cached, va);
            }
        }
        return translate_slow(bus, cp15, va, access, user_mode, populate_fast_pt);
    }

    /* Side-effect-free translation probe (no TLB insertion, no page-table write, no watch mutations)
     * used on TTBR0/ASID switches and aliased ICIMVAU checks. */
    bool probe_translation_no_side_effects(const PhysMemoryBus& bus, const FujiCp15State& cp15,
                                           std::uint32_t va, std::uint32_t access, bool user_mode,
                                           TranslationResult& out) const {
        out = walk_translation(bus, cp15, va, access, user_mode,
                               [](std::uint32_t, std::uint32_t, std::uint64_t, const LpaePtWatchMeta*, bool) {});
        return out.ok;
    }

    std::uint64_t translate_for_ats_64(const PhysMemoryBus& bus, const FujiCp15State& cp15,
                                       std::uint32_t va, std::uint32_t access, bool user_mode) {
        auto res = translate_slow(bus, cp15, va, access, user_mode, false);
        if (cp15.is_lpae()) {
            if (!res.ok) {
                const std::uint64_t fst = static_cast<std::uint64_t>(res.fault_status & 0x3Fu);
                const std::uint64_t ptw = ((fst & 0x3Cu) == FAULT_LPAE_WALK_EXT_BASE) ? (1ull << 8) : 0ull;
                return 1ull | (fst << 1) | ptw | (1ull << 11);
            }
            return (res.phys_addr & 0x000000FFFFFFF000ull)
                 | (1ull << 11)
                 | (static_cast<std::uint64_t>(res.shareability & 3u) << 7)
                 | (static_cast<std::uint64_t>(res.mair_attr) << 56);
        }
        if (!res.ok) {
            return static_cast<std::uint64_t>(1u | ((res.fault_status & 0x3Fu) << 1));
        }
        if (res.phys_addr >= PHYS_ADDR_32BIT) {
            const std::uint32_t pa_hi = static_cast<std::uint32_t>((res.phys_addr >> 32) & 0xFFu);
            return static_cast<std::uint64_t>((static_cast<std::uint32_t>(res.phys_addr) & 0xFF000000u) | (pa_hi << 16) | 2u);
        }
        return static_cast<std::uint64_t>(static_cast<std::uint32_t>(res.phys_addr) & 0xFFFFF000u);
    }

    std::uint32_t translate_for_ats(const PhysMemoryBus& bus, const FujiCp15State& cp15,
                                    std::uint32_t va, std::uint32_t access, bool user_mode) {
        return static_cast<std::uint32_t>(translate_for_ats_64(bus, cp15, va, access, user_mode));
    }

    struct LpaeTtbrSelect {
        bool valid = false;
        bool use_ttbr1 = false;
        std::uint32_t start_level = 1u;
        std::uint32_t entry_count = 4u;
        std::uint32_t va_base = 0u;
        std::uint64_t table_base = 0u;
    };

    static inline LpaeTtbrSelect select_lpae_ttbr(const FujiCp15State& cp15, std::uint32_t va) {
        LpaeTtbrSelect sel;
        const std::uint32_t ttbcr = cp15.ttbcr;
        const std::uint32_t t0sz = ttbcr & 7u;
        const std::uint32_t t1sz = (ttbcr >> 16) & 7u;
        const bool epd0 = (ttbcr & (1u << 7)) != 0u;
        const bool epd1 = (ttbcr & (1u << 23)) != 0u;

        bool chosen_ttbr1 = false;
        if (t1sz > 0u) {
            const std::uint32_t top1 = va >> (32u - t1sz);
            const std::uint32_t all1 = (1u << t1sz) - 1u;
            if (top1 == all1) {
                chosen_ttbr1 = true;
            } else if (t0sz == 0u || (va >> (32u - t0sz)) == 0u) {
                chosen_ttbr1 = false;
            } else {
                sel.valid = false;
                sel.start_level = 1u;
                return sel;
            }
        } else {
            if (t0sz > 0u) {
                chosen_ttbr1 = ((va >> (32u - t0sz)) != 0u);
            } else {
                if (!epd0) {
                    chosen_ttbr1 = false;
                } else if (!epd1) {
                    chosen_ttbr1 = true;
                } else {
                    sel.valid = false;
                    sel.start_level = 1u;
                    return sel;
                }
            }
        }

        const std::uint32_t tsz = chosen_ttbr1 ? t1sz : t0sz;
        const bool epd = chosen_ttbr1 ? epd1 : epd0;
        const std::uint64_t raw_ttbr = chosen_ttbr1 ? cp15.ttbr1_64 : cp15.ttbr0_64;
        const std::uint32_t start_level = (tsz <= 1u) ? 1u : 2u;
        const std::uint32_t bits = (start_level == 1u) ? (2u - tsz) : (11u - tsz);
        const std::uint32_t count = 1u << bits;
        const std::uint64_t align_mask = ~((static_cast<std::uint64_t>(count) << 3u) - 1ull);

        sel.valid = !epd;
        sel.use_ttbr1 = chosen_ttbr1;
        sel.start_level = start_level;
        sel.entry_count = count;
        sel.va_base = chosen_ttbr1
            ? ((tsz == 0u) ? 0u : static_cast<std::uint32_t>(0x100000000ull - (1ull << (32u - tsz))))
            : 0u;
        sel.table_base = raw_ttbr & 0x000000FFFFFFFFFFull & align_mask;
        return sel;
    }

    static inline std::uint8_t lookup_lpae_mair_attr(const FujiCp15State& cp15, std::uint32_t attr_indx) {
        const std::uint32_t idx = attr_indx & 7u;
        const std::uint32_t word = (idx < 4u) ? cp15.prrr : cp15.nmrr;
        return static_cast<std::uint8_t>((word >> ((idx & 3u) * 8u)) & 0xFFu);
    }

    static inline bool is_lpae_device_or_so_attr(std::uint8_t attr) {
        return (attr & 0xF0u) == 0u || (attr & 0x0Fu) == 0u;
    }

    static bool is_device_or_strongly_ordered(const Cp15State& cp15, std::uint32_t tex, bool c, bool b) {
        if ((cp15.sctlr & (1u << 28)) != 0u) {
            /* SCTLR.TRE == 1: PRRR[2*idx+1 : 2*idx]: 0b00 = Strongly-ordered, 0b01 = Device,
             * 0b10 = Normal memory (whether NMRR marks it Cacheable or Non-cacheable). */
            const std::uint32_t idx = ((tex & 1u) << 2) | (c ? 2u : 0u) | (b ? 1u : 0u);
            const std::uint32_t tr = (cp15.prrr >> (idx * 2u)) & 3u;
            return tr == 0u || tr == 1u;
        }
        /* SCTLR.TRE == 0 (ARMv7-A DDI 0406C Table B3-10):
         *   TEX[2] == 1                : Normal memory (outer=TEX[1:0], inner=C:B)
         *   TEX == 0, C == 0, B == 0/1 : Strongly-ordered (B=0) / Shareable Device (B=1)
         *   TEX == 1, C == 0, B == 0   : Normal Outer & Inner Non-cacheable (NOT Device)
         *   TEX == 2, C == 0, B == 0   : Non-shareable Device */
        if ((tex & 4u) != 0u) {
            return false;
        }
        switch (tex & 3u) {
        case 0u: return !c;
        case 2u: return !c && !b;
        default: return false;
        }
    }

private:
    static bool check_ap(std::uint32_t ap2, std::uint32_t ap10, bool afe, bool user_mode, bool is_write) {
        if (afe) {
            if ((ap10 & 1u) == 0u) return false;
            const bool allow_user = (ap10 & 2u) != 0u;
            if (user_mode && !allow_user) return false;
            if (is_write && ap2 != 0u) return false;
            return true;
        }
        const std::uint32_t ap = (ap2 << 2) | (ap10 & 3u);
        switch (ap) {
        case 0u: return false;
        case 1u: return !user_mode;
        case 2u: return !user_mode || !is_write;
        case 3u: return true;
        case 5u: return !user_mode && !is_write;
        case 6u:
        case 7u: return !is_write;
        default: return false;
        }
    }

    std::uint8_t* compute_pt_entry(std::uint32_t vpage, std::uint8_t* host_page_ptr) const {
        if (!absolute_offset_page_table_) {
            return host_page_ptr;
        }
        const std::uintptr_t raw =
            reinterpret_cast<std::uintptr_t>(host_page_ptr) - (static_cast<std::uintptr_t>(vpage) << 12);
        if (raw == 0u) [[unlikely]] {
            return nullptr; /* Guard against accidental nullptr sentinel collision */
        }
        return reinterpret_cast<std::uint8_t*>(raw);
    }

    void publish_fast_pt(std::uint32_t vpage, std::uint8_t* host_page_ptr, bool writable) {
        std::uint8_t* entry = compute_pt_entry(vpage, host_page_ptr);
        if (entry == nullptr) [[unlikely]] return;
        const bool was_clean = ((*page_table_)[vpage] == nullptr) && ((*read_page_table_)[vpage] == nullptr);
        if (was_clean) {
            dirty_pages_.push_back(vpage);
        }
        (*read_page_table_)[vpage] = entry;
        if (writable) {
            (*page_table_)[vpage] = entry;
        }
    }

    template <typename WatchFn>
    TranslationResult walk_translation(const PhysMemoryBus& bus, const FujiCp15State& cp15,
                                       std::uint32_t va, std::uint32_t access, bool user_mode,
                                       WatchFn&& watch_pt) const {
        TranslationResult res;
        const bool is_write = (access == PERM_WRITE);
        const bool is_exec = (access == PERM_EXEC);
        const std::uint32_t wnr_bit = is_write ? (1u << 11) : 0u;
        const bool mmu_on = (cp15.sctlr & 1u) != 0u;
        const bool is_lpae = mmu_on && cp15.is_lpae();

        bool can_r = true;
        bool can_w = true;
        bool can_x = true;
        std::uint64_t pa = static_cast<std::uint64_t>(va);
        bool device_or_so = false;
        bool is_global = true;
        std::uint32_t leaf_level = 3u;
        const std::uint8_t cur_asid = cp15.current_asid();

        if (is_lpae) {
            const auto sel = select_lpae_ttbr(cp15, va);
            if (!sel.valid) {
                res.fault_status = wnr_bit | FAULT_LPAE_EAE_BIT | FAULT_LPAE_TRANSLATION_BASE | sel.start_level;
                return res;
            }
            std::uint64_t table_base = sel.table_base;
            std::uint32_t tbl_bytes = sel.entry_count * 8u;
            std::uint32_t tbl_va_base = sel.va_base;
            std::uint32_t level = sel.start_level;
            std::uint32_t ap_table = 0u;
            std::uint32_t xn_table = 0u;
            std::uint32_t pxn_table = 0u;
            std::uint64_t leaf_desc = 0u;

            for (; level <= 3u; ++level) {
                const std::uint32_t tbl_span = (level == 1u) ? (1u << 30) : ((level == 2u) ? (1u << 21) : 4096u);
                const LpaePtWatchMeta meta{
                    table_base, tbl_bytes, tbl_va_base, tbl_span, static_cast<std::uint8_t>(level)};
                watch_pt(0xFFFFFFFFu, 0xFFFFFFFFu, table_base >> 12, &meta, true);
                std::uint32_t l_idx = 0u;
                if (level == 1u) {
                    l_idx = (va >> 30) & (sel.entry_count - 1u);
                } else if (level == 2u) {
                    const std::uint32_t mask = (sel.start_level == 2u) ? (sel.entry_count - 1u) : 0x1FFu;
                    l_idx = (va >> 21) & mask;
                } else {
                    l_idx = (va >> 12) & 0x1FFu;
                }
                const std::uint64_t desc_addr = table_base + (static_cast<std::uint64_t>(l_idx) << 3);
                std::uint64_t desc = 0u;
                if (!bus.read_phys_u64(desc_addr, desc)) {
                    res.fault_status = wnr_bit | FAULT_LPAE_EAE_BIT | FAULT_LPAE_WALK_EXT_BASE | level;
                    return res;
                }
                const std::uint32_t dtype = static_cast<std::uint32_t>(desc & 3ull);
                if (level < 3u) {
                    if (dtype == 3u) {
                        ap_table  |= static_cast<std::uint32_t>((desc >> 61) & 3ull);
                        xn_table  |= static_cast<std::uint32_t>((desc >> 60) & 1ull);
                        pxn_table |= static_cast<std::uint32_t>((desc >> 59) & 1ull);
                        table_base = desc & 0x000000FFFFFFF000ull;
                        tbl_bytes = 4096u;
                        tbl_va_base = (level == 1u) ? (va & 0xC0000000u) : (va & 0xFFE00000u);
                        continue;
                    }
                    if (dtype == 1u) {
                        leaf_desc = desc;
                        leaf_level = level;
                        break;
                    }
                    res.fault_status = wnr_bit | FAULT_LPAE_EAE_BIT | FAULT_LPAE_TRANSLATION_BASE | level;
                    return res;
                } else {
                    if (dtype == 3u) {
                        leaf_desc = desc;
                        leaf_level = 3u;
                        break;
                    }
                    res.fault_status = wnr_bit | FAULT_LPAE_EAE_BIT | FAULT_LPAE_TRANSLATION_BASE | 3u;
                    return res;
                }
            }

            if (leaf_level == 1u) {
                pa = (leaf_desc & 0x000000FFC0000000ull) | (static_cast<std::uint64_t>(va) & 0x3FFFFFFFull);
            } else if (leaf_level == 2u) {
                pa = (leaf_desc & 0x000000FFFFE00000ull) | (static_cast<std::uint64_t>(va) & 0x001FFFFFull);
            } else {
                pa = (leaf_desc & 0x000000FFFFFFF000ull) | (static_cast<std::uint64_t>(va) & 0x00000FFFull);
            }

            if ((leaf_desc & (1ull << 10)) == 0ull) {
                res.fault_status = wnr_bit | FAULT_LPAE_EAE_BIT | FAULT_LPAE_ACCESS_FLAG_BASE | leaf_level;
                return res;
            }

            const std::uint32_t ap2 = (static_cast<std::uint32_t>((leaf_desc >> 7) & 1ull)) | ((ap_table >> 1) & 1u);
            const std::uint32_t ap1 = (static_cast<std::uint32_t>((leaf_desc >> 6) & 1ull)) & ((ap_table & 1u) ^ 1u);
            can_r = !user_mode || (ap1 != 0u);
            can_w = can_r && (ap2 == 0u);
            const bool xn = ((leaf_desc & (1ull << 54)) != 0ull) || (xn_table != 0u);
            const bool pxn = ((leaf_desc & (1ull << 53)) != 0ull) || (pxn_table != 0u);
            can_x = can_r && !xn && (user_mode || !pxn);

            is_global = ((leaf_desc & (1ull << 11)) == 0ull);
            res.shareability = static_cast<std::uint8_t>((leaf_desc >> 8) & 3ull);
            res.mair_attr = lookup_lpae_mair_attr(cp15, static_cast<std::uint32_t>((leaf_desc >> 2) & 7ull));
            device_or_so = is_lpae_device_or_so_attr(res.mair_attr);

            if ((is_exec && !can_x) || (is_write && !can_w) || (!is_exec && !is_write && !can_r)) {
                res.fault_status = wnr_bit | FAULT_LPAE_EAE_BIT | FAULT_LPAE_PERMISSION_BASE | leaf_level;
                return res;
            }
        } else if (mmu_on) {
            const std::uint32_t ttbcr = cp15.ttbcr;
            const std::uint32_t n = ttbcr & 7u;
            const bool use_ttbr1 = (n > 0u) && ((va >> (32u - n)) != 0u);
            if ((!use_ttbr1 && (ttbcr & (1u << 4)) != 0u) ||
                (use_ttbr1 && (ttbcr & (1u << 5)) != 0u)) {
                res.fault_status = wnr_bit | FAULT_SECTION_TRANSLATION;
                return res;
            }
            const std::uint32_t ttbr = use_ttbr1 ? cp15.ttbr1 : cp15.ttbr0;
            const std::uint32_t ttbr_mask = use_ttbr1 ? 0xFFFFC000u : ((0xFFFFC000u >> n) & 0xFFFFFF80u);
            const std::uint32_t l1_base = ttbr & ttbr_mask;
            const std::uint32_t l1_idx = use_ttbr1 ? (va >> 20) : ((va >> 20) & ((0x1000u >> n) - 1u));
            const std::uint32_t l1_addr = l1_base + (l1_idx << 2);

            std::uint32_t l1 = 0;
            if (!bus.read_phys_u32(l1_addr, l1)) {
                res.fault_status = wnr_bit | FAULT_L1_EXTERNAL_ABORT;
                return res;
            }

            const bool afe = (cp15.sctlr & (1u << 29)) != 0u;
            const std::uint32_t l1_type = l1 & 3u;

            if (l1_type == 0u || l1_type == 3u) {
                res.fault_status = wnr_bit | FAULT_SECTION_TRANSLATION;
                return res;
            }

            if (l1_type == 2u) {
                const bool is_super = (l1 & (1u << 18)) != 0u;
                const std::uint32_t dom = is_super ? 0u : ((l1 >> 5) & 0xFu);
                const std::uint32_t dom_acc = (cp15.dacr >> (dom * 2u)) & 3u;
                res.domain = dom;
                if (dom_acc == 0u || dom_acc == 2u) {
                    res.fault_status = wnr_bit | (dom << 4) | FAULT_SECTION_DOMAIN;
                    return res;
                }
                if (is_super) {
                    /* ARMv7-A DDI 0406C B3.5.1 16 MiB Supersection 40-bit PA:
                     * PA[31:24] = L1[31:24], PA[35:32] = L1[23:20], PA[39:36] = L1[8:5], PA[23:0] = VA[23:0]. */
                    pa = static_cast<std::uint64_t>(l1 & 0xFF000000u)
                       | (static_cast<std::uint64_t>((l1 >> 20) & 0xFu) << 32)
                       | (static_cast<std::uint64_t>((l1 >> 5) & 0xFu) << 36)
                       | static_cast<std::uint64_t>(va & 0x00FFFFFFu);
                } else {
                    pa = static_cast<std::uint64_t>((l1 & 0xFFF00000u) | (va & 0x000FFFFFu));
                }
                is_global = ((l1 & (1u << 17)) == 0u);
                const bool xn = (l1 & (1u << 4)) != 0u;
                const bool pxn = (l1 & 1u) != 0u;
                const std::uint32_t ap2 = (l1 >> 15) & 1u;
                const std::uint32_t ap10 = (l1 >> 10) & 3u;
                const std::uint32_t tex = (l1 >> 12) & 7u;
                const bool c = (l1 & (1u << 3)) != 0u;
                const bool b = (l1 & (1u << 2)) != 0u;
                device_or_so = is_device_or_strongly_ordered(cp15, tex, c, b);

                if (dom_acc == 3u) {
                    can_r = can_w = can_x = true;
                } else {
                    if (afe && (ap10 & 1u) == 0u) {
                        res.fault_status = wnr_bit | (dom << 4) | FAULT_SECTION_ACCESS_FLAG;
                        return res;
                    }
                    can_r = check_ap(ap2, ap10, afe, user_mode, false);
                    can_w = check_ap(ap2, ap10, afe, user_mode, true);
                    can_x = can_r && !(xn || (!user_mode && pxn));
                }
                watch_pt(l1_base >> 12, 0xFFFFFFFFu, 0ull, nullptr, false);

                if ((is_exec && !can_x) || (is_write && !can_w) || (!is_exec && !is_write && !can_r)) {
                    res.fault_status = wnr_bit | (dom << 4) | FAULT_SECTION_PERMISSION;
                    return res;
                }
            } else {
                /* l1_type == 1: Page table */
                const std::uint32_t dom = (l1 >> 5) & 0xFu;
                const std::uint32_t dom_acc = (cp15.dacr >> (dom * 2u)) & 3u;
                res.domain = dom;
                if (dom_acc == 0u || dom_acc == 2u) {
                    res.fault_status = wnr_bit | (dom << 4) | FAULT_PAGE_DOMAIN;
                    return res;
                }
                const bool pxn = (l1 & (1u << 2)) != 0u;
                const std::uint32_t l2_base = l1 & 0xFFFFFC00u;
                const std::uint32_t l2_addr = l2_base + (((va >> 12) & 0xFFu) << 2);
                std::uint32_t l2 = 0;
                if (!bus.read_phys_u32(l2_addr, l2)) {
                    res.fault_status = wnr_bit | (dom << 4) | FAULT_L2_EXTERNAL_ABORT;
                    return res;
                }
                const std::uint32_t l2_type = l2 & 3u;
                if (l2_type == 0u) {
                    res.fault_status = wnr_bit | (dom << 4) | FAULT_PAGE_TRANSLATION;
                    return res;
                }
                const bool is_large = (l2_type == 1u);
                pa = static_cast<std::uint64_t>(
                    is_large ? ((l2 & 0xFFFF0000u) | (va & 0xFFFFu))
                             : ((l2 & 0xFFFFF000u) | (va & 0xFFFu)));
                is_global = ((l2 & (1u << 11)) == 0u);
                const bool xn = is_large ? ((l2 & (1u << 15)) != 0u) : ((l2 & 1u) != 0u);
                const std::uint32_t ap2 = (l2 >> 9) & 1u;
                const std::uint32_t ap10 = (l2 >> 4) & 3u;
                const std::uint32_t tex = is_large ? ((l2 >> 12) & 7u) : ((l2 >> 6) & 7u);
                const bool c = (l2 & (1u << 3)) != 0u;
                const bool b = (l2 & (1u << 2)) != 0u;
                device_or_so = is_device_or_strongly_ordered(cp15, tex, c, b);

                if (dom_acc == 3u) {
                    can_r = can_w = can_x = true;
                } else {
                    if (afe && (ap10 & 1u) == 0u) {
                        res.fault_status = wnr_bit | (dom << 4) | FAULT_PAGE_ACCESS_FLAG;
                        return res;
                    }
                    can_r = check_ap(ap2, ap10, afe, user_mode, false);
                    can_w = check_ap(ap2, ap10, afe, user_mode, true);
                    can_x = can_r && !(xn || (!user_mode && pxn));
                }
                watch_pt(l1_base >> 12, l2_base >> 12, 0ull, nullptr, false);

                if ((is_exec && !can_x) || (is_write && !can_w) || (!is_exec && !is_write && !can_r)) {
                    res.fault_status = wnr_bit | (dom << 4) | FAULT_PAGE_PERMISSION;
                    return res;
                }
            }
        }

        /* Classify physical page (RAM vs MMIO vs unmapped) */
        const std::uint64_t ppage_base = pa & ~0xFFFull;
        const RamRegion* ram = bus.find_ram(ppage_base, 4096u);
        std::uint8_t* host_page_ptr = nullptr;
        bool is_ram = false;
        bool is_mmio = false;
        if (ram != nullptr) {
            is_ram = true;
            host_page_ptr = ram->ptr + (ppage_base - ram->base);
            can_r = can_r && ((ram->perms & PERM_READ) != 0u);
            can_w = can_w && ((ram->perms & PERM_WRITE) != 0u);
            can_x = can_x && ((ram->perms & PERM_EXEC) != 0u);
            if ((is_exec && !can_x) || (is_write && !can_w) || (!is_exec && !is_write && !can_r)) {
                res.fault_status = is_lpae
                    ? (wnr_bit | FAULT_LPAE_EAE_BIT | FAULT_LPAE_PERMISSION_BASE | leaf_level)
                    : (wnr_bit | FAULT_PAGE_PERMISSION);
                return res;
            }
        } else if (bus.is_mmio(pa)) {
            is_mmio = true;
        } else {
            const RamRegion* sub_ram = bus.find_ram(pa, 1u);
            if (sub_ram != nullptr) {
                is_ram = true;
            } else {
                res.fault_status = cp15.ext_abort_fault_fsr(is_write);
                return res;
            }
        }

        res.ok = true;
        res.phys_addr = pa;
        res.is_ram = is_ram;
        res.is_mmio = is_mmio;
        res.can_read = can_r;
        res.can_write = can_w;
        res.can_exec = can_x;
        res.device_or_strongly_ordered = device_or_so;
        res.is_global = is_global;
        res.asid = cur_asid;
        res.host_page_ptr = host_page_ptr;
        return res;
    }

    TranslationResult translate_slow(const PhysMemoryBus& bus, const FujiCp15State& cp15,
                                     std::uint32_t va, std::uint32_t access, bool user_mode,
                                     bool populate_fast_pt) {
        TranslationResult res = walk_translation(
            bus, cp15, va, access, user_mode,
            [this](std::uint32_t l1_pp, std::uint32_t l2_pp, std::uint64_t lpae_pp,
                   const LpaePtWatchMeta* lpae_meta, bool lpae) {
                if (lpae) {
                    watch_pt_page_64(lpae_pp, lpae_meta);
                } else {
                    watch_pt_pages(l1_pp, l2_pp);
                }
            });
        if (!res.ok) {
            return res;
        }
        const std::uint64_t pa = res.phys_addr;
        const bool is_ram = res.is_ram;
        const bool is_mmio = res.is_mmio;
        const bool can_r = res.can_read;
        const bool can_w = res.can_write;
        const bool can_x = res.can_exec;
        const bool device_or_so = res.device_or_strongly_ordered;
        const bool is_global = res.is_global;
        const std::uint8_t cur_asid = res.asid;
        std::uint8_t* const host_page_ptr = res.host_page_ptr;

        /* Cache into 4096-entry direct-mapped software TLB and 1-entry MRU micro-TLB */
        const std::uint32_t vpage = va >> 12;
        const std::uint32_t ppage = static_cast<std::uint32_t>(pa >> 12);
        if (is_ram || is_mmio) [[likely]] {
            const std::uint32_t idx = vpage & TLB_MASK;
            TlbEntry& ent = tlb_[idx];
            ent.vpage_tag = vpage | (user_mode ? (1u << 20) : 0u);
            ent.ppage = ppage;
            ent.host_page_ptr = host_page_ptr;
            ent.flags = static_cast<std::uint8_t>(
                (can_r ? FLAG_READ : 0u) |
                (can_w ? FLAG_WRITE : 0u) |
                (can_x ? FLAG_EXEC : 0u) |
                (is_ram ? FLAG_RAM : 0u) |
                (is_mmio ? FLAG_MMIO : 0u) |
                (device_or_so ? FLAG_DEVICE_SO : 0u) |
                (is_global ? FLAG_GLOBAL : 0u));
            ent.asid = cur_asid;
            tlb_tags_[idx] = static_cast<std::uint64_t>(ent.vpage_tag)
                           | (1ull << 21)
                           | (is_global ? (1ull << 22) : 0ull)
                           | (static_cast<std::uint64_t>(cur_asid) << 24);
            if (is_mmio) {
                mmio_mru_entry_ = ent;
            } else {
                mru_entry_ = ent;
            }
        }

        /* Publish into Dynarmic's 1M-entry fastmem tables:
         *   - read_page_table_ : all readable 4 KiB-aligned RAM pages (including RO .text/.rodata and >4 GiB high DRAM)
         *   - page_table_      : strictly RW non-PT, non-code-watched RAM pages */
        if (populate_fast_pt && is_ram && host_page_ptr != nullptr && can_r) {
            const std::uint64_t ppage64 = pa >> 12;
            const bool allow_write = can_w && !is_globally_watched_pt_page_64(ppage64) && !is_watched_code_page(ppage);
            publish_fast_pt(vpage, host_page_ptr, allow_write);
        }
        return res;
    }

    static inline TranslationResult build_hit_result(const TlbEntry& entry, std::uint32_t va) {
        TranslationResult res;
        res.ok = true;
        res.phys_addr = (static_cast<std::uint64_t>(entry.ppage) << 12) | static_cast<std::uint64_t>(va & 0xFFFu);
        res.can_read = (entry.flags & FLAG_READ) != 0u;
        res.can_write = (entry.flags & FLAG_WRITE) != 0u;
        res.can_exec = (entry.flags & FLAG_EXEC) != 0u;
        res.is_ram = (entry.flags & FLAG_RAM) != 0u;
        res.is_mmio = (entry.flags & FLAG_MMIO) != 0u;
        res.device_or_strongly_ordered = (entry.flags & FLAG_DEVICE_SO) != 0u;
        res.is_global = (entry.flags & FLAG_GLOBAL) != 0u;
        res.asid = entry.asid;
        res.host_page_ptr = entry.host_page_ptr;
        return res;
    }

    struct LpaeWatchSlot {
        std::uint64_t table_base = 0ull;
        std::uint32_t va_base = 0u;
        std::uint32_t gen = 0u;
        std::uint8_t level = 0u;
    };
    static constexpr std::uint32_t LPAE_WATCH_SLOTS = 1024u;
    static constexpr std::uint32_t LPAE_WATCH_SLOT_MASK = LPAE_WATCH_SLOTS - 1u;

    inline void refresh_lpae_slot_gen() {
        if (view_lpae_epoch_ptr_ != nullptr) {
            const std::uint64_t ep = view_lpae_epoch_ptr_->load(std::memory_order_acquire);
            if (ep != cached_view_lpae_epoch_) {
                cached_view_lpae_epoch_ = ep;
                if (++lpae_slot_gen_ == 0u) {
                    lpae_slot_gen_ = 1u;
                    lpae_watch_slots_.fill(LpaeWatchSlot{});
                }
            }
        }
    }

    TlbEntry mru_entry_{};
    TlbEntry mmio_mru_entry_{};
    alignas(32) std::array<std::uint64_t, TLB_ENTRIES> tlb_tags_{};
    std::array<TlbEntry, TLB_ENTRIES> tlb_{};
    std::unique_ptr<std::array<std::uint8_t*, PAGE_TABLE_SIZE>> page_table_;
    std::unique_ptr<std::array<std::uint8_t*, PAGE_TABLE_SIZE>> read_page_table_;
    bool absolute_offset_page_table_ = false;
    bool code_write_watch_enabled_ = false;
    std::unique_ptr<std::array<std::uint64_t, 16384>> watched_code_pages_;
    std::vector<std::uint32_t> dirty_pages_;
    std::uint32_t watched_l1_page_ = 0xFFFFFFFFu;
    std::vector<std::uint32_t> watched_l2_pages_;
    std::unique_ptr<std::array<std::uint64_t, 16384>> watched_pt_bitmap_;
    std::vector<std::uint32_t> watched_pt_list_;
    mutable std::mutex high_pt_lock_;
    std::atomic<bool> has_high_pt_pages_{false};
    std::vector<std::uint64_t> watched_high_pt_pages_;
    std::atomic<std::uint8_t>* shared_pt_state_ = nullptr;
    std::uint8_t core_watch_bit_ = 1u;
    const std::atomic<std::uint64_t>* view_lpae_epoch_ptr_ = nullptr;
    std::uint64_t cached_view_lpae_epoch_ = 0ull;
    std::uint32_t lpae_slot_gen_ = 1u;
    std::array<LpaeWatchSlot, LPAE_WATCH_SLOTS> lpae_watch_slots_{};
    std::array<const ArmMmuTlb*, 4> peer_tlbs_{};
    std::uint32_t peer_tlb_count_ = 0u;
    std::function<void(std::uint64_t, const LpaePtWatchMeta*, bool)> on_pt_watch_;
    bool ctrl_synced_ = false;
    std::uint32_t synced_mmu_ctrl_ = 0u;
    std::uint64_t synced_ttbr0_64_ = 0u;
    std::uint64_t synced_ttbr1_64_ = 0u;
    std::uint32_t synced_ttbcr_ = 0u;
    std::uint32_t synced_dacr_ = 0u;
    std::uint32_t synced_prrr_ = 0u;
    std::uint32_t synced_nmrr_ = 0u;
    std::uint8_t synced_asid_ = 0u;
};

}  // namespace Dynarmic::A32Sys

#endif  /* FUJI_DYNARMIC_MMU_TLB_HPP */
