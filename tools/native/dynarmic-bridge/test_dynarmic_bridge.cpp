#include "fuji_dynarmic.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__,    \
                         (msg));                                              \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

struct TestMmioState {
    uint32_t last_read_addr = 0;
    uint32_t last_write_addr = 0;
    uint64_t last_write_val = 0;
    uint32_t read_count = 0;
    uint32_t write_count = 0;
    uint32_t halt_on_write_addr = 0;
    uint64_t read_vticks[8]{};
    uint32_t last_read_sizes[8]{};
    uint32_t last_write_sizes[8]{};
    uint32_t last_write_addrs[8]{};
    uint64_t last_write_vals[8]{};
    FujiDynEngine* engine = nullptr;
};

static uint64_t test_mmio_read(void* user, uint32_t phys_addr, uint32_t size) {
    auto* st = static_cast<TestMmioState*>(user);
    st->last_read_addr = phys_addr;
    if (st->read_count < 8) {
        st->last_read_sizes[st->read_count] = size;
        if (st->engine) st->read_vticks[st->read_count] = fuji_dyn_get_current_vtick(st->engine);
    }
    st->read_count++;
    return 0xCAFE0000u | (phys_addr & 0xFFFFu);
}

static void test_mmio_write(void* user, uint32_t phys_addr, uint32_t size, uint64_t val) {
    auto* st = static_cast<TestMmioState*>(user);
    st->last_write_addr = phys_addr;
    st->last_write_val = val;
    if (st->write_count < 8) {
        st->last_write_sizes[st->write_count] = size;
        st->last_write_addrs[st->write_count] = phys_addr;
        st->last_write_vals[st->write_count] = val;
    }
    st->write_count++;
    if (st->halt_on_write_addr != 0 && phys_addr == st->halt_on_write_addr && st->engine) {
        fuji_dyn_halt_run(st->engine);
    }
}

static void write_u32(FujiDynEngine* eng, uint32_t pa, uint32_t val) {
    CHECK(fuji_dyn_mem_write(eng, pa, &val, 4) == 0, "write_u32 failed");
}

static uint32_t read_u32(FujiDynEngine* eng, uint32_t pa) {
    uint32_t v = 0;
    CHECK(fuji_dyn_mem_read(eng, pa, &v, 4) == 0, "read_u32 failed");
    return v;
}

static void test_arm32_and_thumb2(FujiDynEngine* eng) {
    /* ARM32 loop: r0 = sum(1..100) = 5050, then BX r2 to Thumb-2 helper that adds 1000 -> 6050, BX lr -> WFI */
    const uint32_t code_base = 0x00010000u;
    const uint32_t thumb_base = 0x00010100u;
    const uint32_t arm_code[] = {
        0xE3A00000u, /* mov r0, #0 */
        0xE3A01064u, /* mov r1, #100 */
        /* loop (pc = +8): */
        0xE0800001u, /* add r0, r0, r1 */
        0xE2511001u, /* subs r1, r1, #1 */
        0x1AFFFFFCu, /* bne loop (-16 -> +8) */
        0xE59F2008u, /* ldr r2, [pc, #8] -> +0x24 = thumb_base | 1 */
        0xE12FFF32u, /* blx r2 */
        0xE320F003u, /* wfi */
        0xEAFFFFFEu, /* b . */
        thumb_base | 1u,
    };
    for (size_t i = 0; i < sizeof(arm_code) / 4; ++i) {
        write_u32(eng, code_base + static_cast<uint32_t>(i * 4), arm_code[i]);
    }
    /* Thumb-2 helper:
     *   F200 30E8 : addw r0, r0, #1000 (0x3E8 = i:imm3:imm8 = 0:011:11101000 -> hw1=0xF200, hw2=0x30E8)
     *   4770      : bx lr
     */
    const uint16_t thumb_code[] = {0xF200u, 0x30E8u, 0x4770u, 0xBF00u};
    CHECK(fuji_dyn_mem_write(eng, thumb_base, thumb_code, sizeof(thumb_code)) == 0, "write thumb");

    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 15, code_base);
    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 10000, 0, 0, &res) == 0, "run_fast arm32+thumb2");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "expected STOP_WFI");
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 6050u, "ARM32+Thumb-2 sum != 6050");
    std::printf("  [PASS] 1. ARM32 + Thumb-2 interworking (r0=%u, ticks=%llu)\n",
                fuji_dyn_get_reg(eng, 0, 0), static_cast<unsigned long long>(res.executed_ticks));
}

static void test_vfpv4_and_neon(FujiDynEngine* eng) {
    /* VFPv4 double add + NEON VADD.I32 q0, q1, q2 + VMRS r0, FPEXC */
    const uint32_t base = 0x00011000u;
    const uint32_t code[] = {
        0xEE310B02u, /* vadd.f64 d0, d1, d2 */
        0xF2220844u, /* vadd.i32 q0, q1, q2 -> overwrites d0,d1; wait use q3=q1+q2! */
        0xEEF80A10u, /* vmrs r0, fpexc */
        0xE320F003u, /* wfi */
    };
    /* Fix NEON op to vadd.i32 q3 (d6,d7), q1 (d2,d3), q2 (d4,d5):
     * 1111 0010 0 D 10 Vn Vd 1000 N Q M 0 Vm
     * D=0, Vn=2 (q1), Vd=6 (q3), N=0, Q=1, M=0, Vm=4 (q2) -> 0xF2226844
     */
    uint32_t patched[4];
    std::memcpy(patched, code, sizeof(code));
    patched[1] = 0xF2226844u; /* vadd.i32 q3, q1, q2 */
    CHECK(fuji_dyn_mem_write(eng, base, patched, sizeof(patched)) == 0, "write vfp/neon");

    fuji_dyn_reset_core(eng, 0);
    /* d1 = 1.5, d2 = 2.25 -> d0 = 3.75 (0x400E000000000000) */
    uint64_t f1 = 0, f2 = 0, fexp = 0;
    double a = 1.5, b = 2.25, exp = 3.75;
    std::memcpy(&f1, &a, 8);
    std::memcpy(&f2, &b, 8);
    std::memcpy(&fexp, &exp, 8);
    fuji_dyn_set_dreg(eng, 0, 1, f1);
    fuji_dyn_set_dreg(eng, 0, 2, f2);
    /* q1 = {10, 20, 30, 40}, q2 = {1, 2, 3, 4} -> q3 (d6,d7) = {11, 22, 33, 44} */
    fuji_dyn_set_dreg(eng, 0, 2, (20ull << 32) | 10ull);
    fuji_dyn_set_dreg(eng, 0, 3, (40ull << 32) | 30ull);
    fuji_dyn_set_dreg(eng, 0, 4, (2ull << 32) | 1ull);
    fuji_dyn_set_dreg(eng, 0, 5, (4ull << 32) | 3ull);
    /* Re-run d0 = d8 + d9 so q1 doesn't collide with d2 */
    patched[0] = 0xEE380B09u; /* vadd.f64 d0, d8, d9 */
    CHECK(fuji_dyn_mem_write(eng, base, patched, sizeof(patched)) == 0, "write vfp/neon 2");
    fuji_dyn_invalidate_range(eng, base, sizeof(patched));
    fuji_dyn_set_dreg(eng, 0, 8, f1);
    fuji_dyn_set_dreg(eng, 0, 9, f2);
    fuji_dyn_set_reg(eng, 0, 15, base);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, 0, 0, &res) == 0, "run vfp/neon");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "vfp/neon WFI");
    CHECK(fuji_dyn_get_dreg(eng, 0, 0) == fexp, "VFPv4 vadd.f64 mismatch");
    CHECK(fuji_dyn_get_dreg(eng, 0, 6) == ((22ull << 32) | 11ull), "NEON q3 low mismatch");
    CHECK(fuji_dyn_get_dreg(eng, 0, 7) == ((44ull << 32) | 33ull), "NEON q3 high mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 0x40000000u, "VMRS FPEXC mismatch");
    std::printf("  [PASS] 2. VFPv4 (f64) + NEON (vadd.i32 q3) + VMRS FPEXC\n");
}

static void test_cp15_and_4core_mpidr(FujiDynEngine* eng) {
    const uint32_t base = 0x00012000u;
    const uint32_t code[] = {
        0xEE100F10u, /* mrc p15, 0, r0, c0, c0, 0 (MIDR) */
        0xEE101FB0u, /* mrc p15, 0, r1, c0, c0, 5 (MPIDR) */
        0xEE9F2F10u, /* mrc p15, 4, r2, c15, c0, 0 (CBAR) */
        0xEE0D3F50u, /* mcr p15, 0, r3, c13, c0, 2 (TPIDRURW) */
        0xEE1D4F50u, /* mrc p15, 0, r4, c13, c0, 2 (TPIDRURW) */
        0xEC565F0Eu, /* mrrc p15, 0, r5, r6, c14 (CNTPCT) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, base, code, sizeof(code)) == 0, "write cp15");

    for (uint32_t core = 0; core < 4; ++core) {
        fuji_dyn_reset_core(eng, core);
        fuji_dyn_set_reg(eng, core, 3, 0x12340000u + core);
        fuji_dyn_set_reg(eng, core, 15, base);
        FujiDynRunResult res{};
        CHECK(fuji_dyn_run_fast(eng, core, 1000, 100000ull + core, 0, &res) == 0, "run cp15");
        CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "cp15 WFI");
        CHECK(fuji_dyn_get_reg(eng, core, 0) == 0x410FC075u, "MIDR mismatch");
        CHECK(fuji_dyn_get_reg(eng, core, 1) == (0x80000000u | core), "MPIDR mismatch");
        CHECK(fuji_dyn_get_reg(eng, core, 2) == 0xFFFF0000u, "CBAR mismatch");
        CHECK(fuji_dyn_get_reg(eng, core, 4) == (0x12340000u + core), "TPIDRURW mismatch");
    }
    std::printf("  [PASS] 3. 4-Core CP15 (MIDR/MPIDR/CBAR/TPIDRURW/CNTPCT)\n");
}

static void test_mmu_short_descriptor(FujiDynEngine* eng) {
    /* L1 table at PA 0x00080000 (16 KiB), L2 table at PA 0x00084000 (1 KiB) */
    const uint32_t l1_base = 0x00080000u;
    const uint32_t l2_base = 0x00084000u;
    std::vector<uint8_t> zeros(0x5000, 0);
    CHECK(fuji_dyn_mem_write(eng, l1_base, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero pt");

    /* Identity map 0x00000000..0x000FFFFF (1 MiB section, AP=11 RWX, dom=0) */
    write_u32(eng, l1_base + (0x000u << 2), 0x00000000u | (3u << 10) | 2u);
    /* Map VA 0x80000000 -> PA 0x00100000 (1 MiB section, AP=11 RWX) */
    write_u32(eng, l1_base + (0x800u << 2), 0x00100000u | (3u << 10) | 2u);
    /* Map VA 0x90000000 via L2 table at l2_base */
    write_u32(eng, l1_base + (0x900u << 2), l2_base | 1u);
    /* L2[1]: VA 0x90001000 -> PA 0x00102000 (4 KiB small page, AP=11 RW, XN=1) */
    write_u32(eng, l2_base + (1u << 2), 0x00102000u | (3u << 4) | 2u | 1u /* XN */);
    /* L2[2]: VA 0x90002000 -> PA 0x00103000 (4 KiB small page, AP2=1, AP10=01 -> RO!) */
    write_u32(eng, l2_base + (2u << 2), 0x00103000u | (1u << 9) | (1u << 4) | 2u);

    write_u32(eng, 0x00100040u, 0xDEADBEEFu);
    write_u32(eng, 0x00102008u, 0x11223344u);

    /* Enable MMU via guest CP15 MCR, read VA 0x80000040 & VA 0x90001008, write VA 0x80000044 */
    const uint32_t base = 0x00013000u;
    const uint32_t code[] = {
        0xEE020F10u, /* mcr p15, 0, r0, c2, c0, 0 (TTBR0) */
        0xEE031F10u, /* mcr p15, 0, r1, c3, c0, 0 (DACR) */
        0xEE112F10u, /* mrc p15, 0, r2, c1, c0, 0 (SCTLR) */
        0xE3822001u, /* orr r2, r2, #1 (MMU enable) */
        0xEE012F10u, /* mcr p15, 0, r2, c1, c0, 0 (SCTLR) */
        0xE5934040u, /* ldr r4, [r3, #0x40] (VA 0x80000040 -> 0xDEADBEEF) */
        0xE5834044u, /* str r4, [r3, #0x44] (VA 0x80000044 -> PA 0x00100044) */
        0xE5956008u, /* ldr r6, [r5, #8]    (VA 0x90001008 -> 0x11223344) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, base, code, sizeof(code)) == 0, "write mmu code");

    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 0, l1_base);
    fuji_dyn_set_reg(eng, 0, 1, 0x55555555u); /* All Client domains */
    fuji_dyn_set_reg(eng, 0, 3, 0x80000000u);
    fuji_dyn_set_reg(eng, 0, 5, 0x90001000u);
    fuji_dyn_set_reg(eng, 0, 15, base);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 10000, 0, 0, &res) == 0, "run mmu");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "mmu WFI");
    CHECK(fuji_dyn_get_reg(eng, 0, 4) == 0xDEADBEEFu, "L1 section read mismatch");
    CHECK(read_u32(eng, 0x00100044u) == 0xDEADBEEFu, "L1 section write mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 6) == 0x11223344u, "L2 small page read mismatch");

    uint32_t pa = 0;
    CHECK(fuji_dyn_translate(eng, 0, 0x90001008u, FUJI_DYN_PERM_READ, &pa) == 0 && pa == 0x00102008u, "translate L2 R");
    CHECK(fuji_dyn_translate(eng, 0, 0x90001008u, FUJI_DYN_PERM_EXEC, &pa) < 0, "translate L2 XN should fail");
    CHECK(fuji_dyn_translate(eng, 0, 0x90002000u, FUJI_DYN_PERM_WRITE, &pa) < 0, "translate L2 RO write should fail");
    std::printf("  [PASS] 4. ARMv7 Short-Descriptor MMU (L1 section, L2 page, XN, RO, fastmem)\n");
}

static void test_exclusive_4core(FujiDynEngine* eng) {
    /* Core 0: LDREX r1, [r0]; WFI; STREX r2, r3, [r0]; WFI */
    /* Core 1: LDREX r1, [r0]; STREX r2, r3, [r0]; WFI (interferes with Core 0!) */
    const uint32_t shared_pa = 0x00110000u;
    write_u32(eng, shared_pa, 0x00000001u);

    const uint32_t c0_base = 0x00014000u;
    const uint32_t c0_code[] = {
        0xE1901F9Fu, /* ldrex r1, [r0] */
        0xE320F003u, /* wfi */
        0xE1802F93u, /* strex r2, r3, [r0] */
        0xE320F003u, /* wfi */
    };
    const uint32_t c1_base = 0x00014100u;
    const uint32_t c1_code[] = {
        0xE1901F9Fu, /* ldrex r1, [r0] */
        0xE1802F93u, /* strex r2, r3, [r0] */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, c0_base, c0_code, sizeof(c0_code)) == 0, "write c0 excl");
    CHECK(fuji_dyn_mem_write(eng, c1_base, c1_code, sizeof(c1_code)) == 0, "write c1 excl");

    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_reset_core(eng, 1);
    fuji_dyn_set_reg(eng, 0, 0, shared_pa);
    fuji_dyn_set_reg(eng, 0, 3, 0xAAAA0000u);
    fuji_dyn_set_reg(eng, 0, 15, c0_base);
    fuji_dyn_set_reg(eng, 1, 0, shared_pa);
    fuji_dyn_set_reg(eng, 1, 3, 0xBBBB0000u);
    fuji_dyn_set_reg(eng, 1, 15, c1_base);

    FujiDynRunResult r0{}, r1{};
    /* Step 1: Core 0 LDREX -> WFI */
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, 0, 0, &r0) == 0 && r0.stop_reason == FUJI_DYN_STOP_WFI, "c0 ldrex");
    CHECK(fuji_dyn_get_reg(eng, 0, 1) == 1u, "c0 ldrex val");
    /* Step 2: Core 1 LDREX + STREX succeeds (r2 == 0), invalidating Core 0's monitor */
    CHECK(fuji_dyn_run_fast(eng, 1, 1000, 10, 0, &r1) == 0 && r1.stop_reason == FUJI_DYN_STOP_WFI, "c1 strex");
    CHECK(fuji_dyn_get_reg(eng, 1, 2) == 0u, "c1 strex should succeed");
    CHECK(read_u32(eng, shared_pa) == 0xBBBB0000u, "c1 wrote shared_pa");
    /* Step 3: Core 0 STREX MUST FAIL (r2 == 1) */
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, 20, 0, &r0) == 0 && r0.stop_reason == FUJI_DYN_STOP_WFI, "c0 strex");
    CHECK(fuji_dyn_get_reg(eng, 0, 2) == 1u, "c0 strex must fail after c1 write");
    CHECK(read_u32(eng, shared_pa) == 0xBBBB0000u, "shared_pa unchanged");
    std::printf("  [PASS] 5. 4-Core ExclusiveMonitor (LDREX/STREX cross-core invalidation)\n");
}

static void test_banked_svc_irq_mmio(FujiDynEngine* eng, TestMmioState* mmio) {
    /* Vector table at VBAR = 0x00020000:
     * +0x08 (SVC): b svc_handler (+0x100)
     * +0x18 (IRQ): b irq_handler (+0x200)
     */
    const uint32_t vbar = 0x00020000u;
    write_u32(eng, vbar + 0x08u, 0xEA00003Cu); /* b 0x00020100: (0x100 - 0x08 - 8)/4 = 0x3C */
    write_u32(eng, vbar + 0x18u, 0xEA000078u); /* b 0x00020200: (0x200 - 0x18 - 8)/4 = 0x78 */

    /* SVC handler at 0x00020100: add r0, r0, #7; movs pc, lr */
    const uint32_t svc_handler[] = {
        0xE2800007u, /* add r0, r0, #7 */
        0xE1B0F00Eu, /* movs pc, lr (exception return!) */
    };
    CHECK(fuji_dyn_mem_write(eng, vbar + 0x100u, svc_handler, sizeof(svc_handler)) == 0, "write svc handler");

    /* IRQ handler at 0x00020200: write 0x55AA1234 to MMIO 0x40000010, then subs pc, lr, #4 */
    const uint32_t irq_handler[] = {
        0xE59F1008u, /* ldr r1, [pc, #8] -> +0x10 = 0x40000010 */
        0xE59F2008u, /* ldr r2, [pc, #8] -> +0x14 = 0x55AA1234 */
        0xE5812000u, /* str r2, [r1] */
        0xE25EF004u, /* subs pc, lr, #4 (IRQ exception return!) */
        0x40000010u,
        0x55AA1234u,
    };
    CHECK(fuji_dyn_mem_write(eng, vbar + 0x200u, irq_handler, sizeof(irq_handler)) == 0, "write irq handler");

    /* Main program at 0x00015000:
     *   msr cpsr_c, #0xD2 (IRQ mode, I=1, F=1) -> mov sp, #0x00040000
     *   msr cpsr_c, #0x5F (SYS mode, I=0, F=1) -> mov sp, #0x00050000
     *   mov r0, #100
     *   svc #0x2A
     *   wfi
     */
    const uint32_t main_base = 0x00015000u;
    const uint32_t main_code[] = {
        0xE321F0D2u, /* msr cpsr_c, #0xD2 (IRQ) */
        0xE3A0D701u, /* mov sp, #0x40000 */
        0xE321F05Fu, /* msr cpsr_c, #0x5F (SYS, IRQ unmasked!) */
        0xE3A0D805u, /* mov sp, #0x50000 */
        0xE3A00064u, /* mov r0, #100 */
        0xEF00002Au, /* svc #0x2A */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, main_base, main_code, sizeof(main_code)) == 0, "write main");

    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_cp15(eng, 0, 0, 12, 0, 0, vbar); /* VBAR = 0x00020000 */
    fuji_dyn_set_cp15(eng, 0, 0, 1, 0, 0, 0x00C50878u & ~(1u << 13)); /* SCTLR.V = 0 */
    fuji_dyn_set_reg(eng, 0, 15, main_base);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, 0, 0, &res) == 0, "run to svc");
    CHECK(res.stop_reason == FUJI_DYN_STOP_SVC && res.svc_imm == 0x2Au, "expected STOP_SVC #0x2A");
    CHECK(fuji_dyn_get_banked_reg(eng, 0, FUJI_DYN_MODE_IRQ, FUJI_DYN_BANKED_SP) == 0x40000u, "banked SP_irq mismatch");
    CHECK(fuji_dyn_get_banked_reg(eng, 0, FUJI_DYN_MODE_SYS, FUJI_DYN_BANKED_SP) == 0x50000u, "banked SP_sys mismatch");

    /* Deliver SVC -> runs handler -> MOVS pc, lr returns to WFI */
    CHECK(fuji_dyn_deliver_svc(eng, 0) == 0, "deliver_svc");
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, res.virtual_tick, 0, &res) == 0, "run after svc");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "expected WFI after SVC return");
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 107u, "SVC handler r0 != 107");
    CHECK((fuji_dyn_get_cpsr(eng, 0) & 0x1Fu) == FUJI_DYN_MODE_SYS, "mode not restored to SYS");

    /* Deliver IRQ -> IRQ handler writes MMIO 0x40000010 = 0x55AA1234 -> SUBS pc, lr, #4 returns */
    uint32_t saved_pc = fuji_dyn_get_reg(eng, 0, 15);
    write_u32(eng, saved_pc, 0xE320F003u); /* wfi right after return */
    fuji_dyn_invalidate_range(eng, saved_pc, 4);
    CHECK(fuji_dyn_deliver_irq(eng, 0) == 0, "deliver_irq");
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, res.virtual_tick, 0, &res) == 0, "run irq");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "expected WFI after IRQ return");
    CHECK(mmio->write_count >= 1 && mmio->last_write_addr == 0x40000010u && mmio->last_write_val == 0x55AA1234u,
          "IRQ MMIO write mismatch");
    CHECK((fuji_dyn_get_cpsr(eng, 0) & 0x1Fu) == FUJI_DYN_MODE_SYS, "IRQ return mode mismatch");
    std::printf("  [PASS] 6. Banked modes + MSR/CPS + SVC + IRQ + MMIO + MOVS/SUBS exception return\n");
}

static void test_mmio_halt_same_block_and_vtick(FujiDynEngine* eng, TestMmioState* mmio) {
    /* 1. Verify MMIO write triggering fuji_dyn_halt_run() does NOT drop a subsequent RAM store
     *    in the SAME basic block (even on an uncached cold RAM page via slow mem_write_impl). */
    const uint32_t base = 0x00017000u;
    const uint32_t cold_ram = 0x00180000u; /* distinct 4KiB page not yet in page_table */
    write_u32(eng, cold_ram, 0u);
    const uint32_t code1[] = {
        0xE5801000u, /* str r1, [r0] (MMIO 0x40000020 -> triggers fuji_dyn_halt_run!) */
        0xE5823000u, /* str r3, [r2] (cold RAM write in SAME basic block: MUST NOT BE DROPPED!) */
        0xE5924000u, /* ldr r4, [r2] (cold RAM read in SAME basic block: MUST SEE r3!) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, base, code1, sizeof(code1)) == 0, "write mmio halt test");
    fuji_dyn_reset_core(eng, 0);
    mmio->halt_on_write_addr = 0x40000020u;
    fuji_dyn_set_reg(eng, 0, 0, 0x40000020u);
    fuji_dyn_set_reg(eng, 0, 1, 0x10201011u);
    fuji_dyn_set_reg(eng, 0, 2, cold_ram);
    fuji_dyn_set_reg(eng, 0, 3, 0xABCD9876u);
    fuji_dyn_set_reg(eng, 0, 15, base);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, 100, 0, &res) == 0, "run mmio halt test");
    mmio->halt_on_write_addr = 0;
    CHECK(res.stop_reason == FUJI_DYN_STOP_MMIO_HALT, "expected STOP_MMIO_HALT");
    CHECK(read_u32(eng, cold_ram) == 0xABCD9876u, "post-MMIO-halt RAM store in same block was dropped!");
    CHECK(fuji_dyn_get_reg(eng, 0, 4) == 0xABCD9876u, "post-MMIO-halt RAM load in same block was dropped!");

    /* 2. Verify consecutive MMIO reads across basic blocks observe advancing virtual_tick */
    const uint32_t base2 = 0x00017100u;
    const uint32_t code2[] = {
        0xE5901000u, /* ldr r1, [r0] (MMIO read #1) */
        0xE2822001u, /* add r2, r2, #1 */
        0xE3520003u, /* cmp r2, #3 */
        0x1AFFFFFBu, /* bne base2 (3 iterations -> 3 MMIO reads across separate blocks) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, base2, code2, sizeof(code2)) == 0, "write vtick test");
    fuji_dyn_reset_core(eng, 0);
    mmio->read_count = 0;
    fuji_dyn_set_reg(eng, 0, 0, 0x40000030u);
    fuji_dyn_set_reg(eng, 0, 2, 0u);
    fuji_dyn_set_reg(eng, 0, 15, base2);

    CHECK(fuji_dyn_run_fast(eng, 0, 1000, 5000, 0, &res) == 0, "run vtick test");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "vtick test WFI");
    CHECK(mmio->read_count == 3u, "expected 3 MMIO reads");
    CHECK(mmio->read_vticks[1] > mmio->read_vticks[0] && mmio->read_vticks[2] > mmio->read_vticks[1],
          "virtual_tick did not advance between consecutive MMIO reads!");
    std::printf("  [PASS] 7. Post-MMIO-halt same-block RAM integrity + live MMIO virtual_tick (%llu -> %llu -> %llu)\n",
                static_cast<unsigned long long>(mmio->read_vticks[0]),
                static_cast<unsigned long long>(mmio->read_vticks[1]),
                static_cast<unsigned long long>(mmio->read_vticks[2]));
}

static void test_timer_ro_mmio_and_64bit_split(FujiDynEngine* eng, TestMmioState* mmio) {
    const uint32_t timer_base = 0x40001000u;
    CHECK(fuji_dyn_map_mmio(eng, timer_base, 0x1000u) == 0, "map timer mmio");

    FujiDynTimerShadow shadow{};
    shadow.active = 1u;
    shadow.channels[0].stored = 0x12345678ull;
    shadow.channels[0].reload = 0x00001000ull;
    shadow.channels[0].enabled = 0u;
    shadow.channels[0].has_deadline = 0u;
    shadow.channels[7].stored = 1000ull;
    shadow.channels[7].reload = 999ull;
    shadow.channels[7].deadline = 6000ull;
    shadow.channels[7].enabled = 1u;
    shadow.channels[7].has_deadline = 1u;
    fuji_dyn_set_timer_shadow(eng, timer_base, &shadow);
    fuji_dyn_reset_mmio_stats(eng);

    /* Read ctrl(0x00), ch0 val(0x10), ch0 reload(0x14), then loop 3x reading ch7(0x48) into RAM */
    const uint32_t base = 0x00018000u;
    const uint32_t out_buf = 0x00190000u;
    const uint32_t code1[] = {
        0xE5901000u, /* ldr r1, [r0, #0x00] -> ctrl == 0x80 */
        0xE5902010u, /* ldr r2, [r0, #0x10] -> ch0 stored == 0x12345678 */
        0xE5903014u, /* ldr r3, [r0, #0x14] -> ch0 reload == 0x1000 */
        0xE3A05000u, /* mov r5, #0 */
        /* loop (+0x10): */
        0xE5906048u, /* ldr r6, [r0, #0x48] -> ch7 live value(now) */
        0xE4846004u, /* str r6, [r4], #4 */
        0xE2855001u, /* add r5, r5, #1 */
        0xE3550003u, /* cmp r5, #3 */
        0x1AFFFFFAu, /* bne loop (-24 -> +0x10) */
        0xE5801000u, /* str r1, [r0, #0x00] -> write MUST hit upcall! */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, base, code1, sizeof(code1)) == 0, "write timer fastpath test");
    fuji_dyn_reset_core(eng, 0);
    mmio->read_count = 0;
    mmio->write_count = 0;
    fuji_dyn_set_reg(eng, 0, 0, timer_base);
    fuji_dyn_set_reg(eng, 0, 4, out_buf);
    fuji_dyn_set_reg(eng, 0, 15, base);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 5000, 5000ull, 0, &res) == 0, "run timer fastpath");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "timer fastpath WFI");
    CHECK(fuji_dyn_get_reg(eng, 0, 1) == 0x80u, "timer ctrl mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 2) == 0x12345678u, "timer ch0 stored mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 3) == 0x00001000u, "timer ch0 reload mismatch");
    uint32_t v0 = read_u32(eng, out_buf + 0);
    uint32_t v1 = read_u32(eng, out_buf + 4);
    uint32_t v2 = read_u32(eng, out_buf + 8);
    CHECK(v0 == 999u && v1 < v0 && v2 < v1, "timer ch7 live countdown did not advance strictly");
    CHECK(mmio->read_count == 0u, "timer fastpath should produce ZERO FFM read upcalls");
    CHECK(mmio->write_count == 1u && mmio->last_write_addr == timer_base, "timer write must hit upcall");

    /* Verify wrap formula when now >= deadline (now=6005, deadline=6000, reload=999 -> 999 - 5 = 994) */
    const uint32_t base_wrap = 0x00018100u;
    const uint32_t code_wrap[] = {
        0xE5907048u, /* ldr r7, [r0, #0x48] */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, base_wrap, code_wrap, sizeof(code_wrap)) == 0, "write timer wrap");
    fuji_dyn_set_reg(eng, 0, 15, base_wrap);
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, 6005ull, 0, &res) == 0, "run timer wrap");
    CHECK(fuji_dyn_get_reg(eng, 0, 7) == 994u, "timer wrap formula mismatch");

    FujiDynMmioStats stats{};
    fuji_dyn_get_mmio_stats(eng, &stats);
    CHECK(stats.timer_fast_hits == 7u && stats.upcall_reads == 0u && stats.upcall_writes == 1u, "timer stats mismatch");
    fuji_dyn_clear_timer_shadow(eng);

    /* Part 2: RO-MMIO shadow cache + write auto-invalidation + 64-bit LDRD/STRD split in C++ */
    CHECK(fuji_dyn_set_ro_mmio_word(eng, 0x40000100u, 0xDEADC0DEu) == 0, "set ro 0x100");
    CHECK(fuji_dyn_set_ro_mmio_word(eng, 0x40000104u, 0xBEEF4242u) == 0, "set ro 0x104");
    fuji_dyn_reset_mmio_stats(eng);
    mmio->read_count = 0;
    mmio->write_count = 0;

    const uint32_t base_ro = 0x00018200u;
    const uint32_t code_ro[] = {
        0xE5901000u, /* ldr r1, [r0, #0x00] -> RO hit 0xDEADC0DE */
        0xE5902004u, /* ldr r2, [r0, #0x04] -> RO hit 0xBEEF4242 */
        0xE5801000u, /* str r1, [r0, #0x00] -> invalidates 0x100 + write upcall */
        0xE5903000u, /* ldr r3, [r0, #0x00] -> MISS, read upcall 0xCAFE0100 */
        0xE5904004u, /* ldr r4, [r0, #0x04] -> still RO hit 0xBEEF4242 */
        0xE1C560F0u, /* strd r6, r7, [r5]   -> splits into 2x 32-bit writes to 0x40000200 & 0x204 */
        0xE1C580D0u, /* ldrd r8, r9, [r5]   -> splits into 2x 32-bit reads  of 0x40000200 & 0x204 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, base_ro, code_ro, sizeof(code_ro)) == 0, "write ro+64bit test");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 0, 0x40000100u);
    fuji_dyn_set_reg(eng, 0, 5, 0x40000200u);
    fuji_dyn_set_reg(eng, 0, 6, 0x11112222u);
    fuji_dyn_set_reg(eng, 0, 7, 0x33334444u);
    fuji_dyn_set_reg(eng, 0, 15, base_ro);

    CHECK(fuji_dyn_run_fast(eng, 0, 5000, 0, 0, &res) == 0, "run ro+64bit");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "ro+64bit WFI");
    CHECK(fuji_dyn_get_reg(eng, 0, 1) == 0xDEADC0DEu, "RO hit #1 mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 2) == 0xBEEF4242u, "RO hit #2 mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 3) == 0xCAFE0100u, "post-write RO invalidation missed");
    CHECK(fuji_dyn_get_reg(eng, 0, 4) == 0xBEEF4242u, "untouched RO slot #2 mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 8) == 0xCAFE0200u, "LDRD split lo mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 9) == 0xCAFE0204u, "LDRD split hi mismatch");
    CHECK(mmio->write_count == 3u && mmio->last_write_sizes[1] == 4u && mmio->last_write_sizes[2] == 4u &&
          mmio->last_write_addrs[1] == 0x40000200u && mmio->last_write_vals[1] == 0x11112222u &&
          mmio->last_write_addrs[2] == 0x40000204u && mmio->last_write_vals[2] == 0x33334444u,
          "STRD 64-bit MMIO split mismatch");
    CHECK(mmio->read_count == 3u && mmio->last_read_sizes[1] == 4u && mmio->last_read_sizes[2] == 4u,
          "LDRD 64-bit MMIO split size mismatch");

    fuji_dyn_get_mmio_stats(eng, &stats);
    CHECK(stats.ro_mmio_fast_hits == 3u && res.fast_mmio_hits == 3u &&
          stats.upcall_reads == 3u && stats.upcall_writes == 3u, "RO-MMIO stats mismatch");
    fuji_dyn_clear_ro_mmio(eng);
    CHECK(fuji_dyn_unmap_mmio(eng, timer_base, 0x1000u) == 0, "unmap timer mmio");
    std::printf("  [PASS] 8. Native C++ soc-timer fastpath (%u->%u->%u, wrap=994) + RO-MMIO shadow + 64-bit LDRD/STRD split\n",
                v0, v1, v2);
}

static void test_ro_ranges_live_state_shared_timer_and_batch(FujiDynEngine* eng, TestMmioState* mmio) {
    /* 1. Shared live-state buffer + RO ranges (zero & buffer) + batch RO + shared timer ptr */
    FujiDynLiveState ls{};
    fuji_dyn_set_live_state_buf(eng, &ls);

    const uint32_t ro_zero_base = 0x40004000u;
    const uint32_t ro_buf_base  = 0x40005000u;
    const uint32_t timer_base   = 0x40006000u;
    uint32_t ro_buf[4] = {0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u};
    CHECK(fuji_dyn_add_ro_mmio_range(eng, ro_zero_base, 0x1000u, nullptr) == 0, "add zero ro range");
    CHECK(fuji_dyn_add_ro_mmio_range(eng, ro_buf_base, sizeof(ro_buf), reinterpret_cast<const uint8_t*>(ro_buf)) == 0, "add buf ro range");

    uint32_t b_addrs[2] = {0x40007000u, 0x40007004u};
    uint32_t b_vals[2]  = {0xA1B2C3D4u, 0xE5F60718u};
    CHECK(fuji_dyn_set_ro_mmio_batch(eng, b_addrs, b_vals, 2u) == 2, "set ro batch");

    FujiDynTimerShadow shared_tmr{};
    shared_tmr.active = 1u;
    shared_tmr.channels[2].stored = 42u;
    shared_tmr.channels[2].reload = 500u;
    shared_tmr.channels[2].deadline = 10000ull;
    shared_tmr.channels[2].enabled = 1u;
    shared_tmr.channels[2].has_deadline = 1u;
    fuji_dyn_set_timer_shadow_ptr(eng, timer_base, &shared_tmr);
    fuji_dyn_reset_mmio_stats(eng);
    mmio->read_count = 0;
    mmio->write_count = 0;

    const uint32_t code_base = 0x00019000u;
    const uint32_t code[] = {
        0xE5901000u, /* ldr r1, [r0]       -> ro_zero == 0 */
        0xE5922004u, /* ldr r2, [r2, #4]   -> ro_buf[1] == 0x55667788 */
        0xE5933000u, /* ldr r3, [r3]       -> batch[0] == 0xA1B2C3D4 */
        0xE5945020u, /* ldr r5, [r4, #0x20]-> shared_tmr ch2 = 10000 - 9000 - 1 = 999 */
        0xE5966000u, /* ldr r6, [r6]       -> normal MMIO upcall (populates live_state) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, code_base, code, sizeof(code)) == 0, "write range test");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 0, ro_zero_base + 0x100u);
    fuji_dyn_set_reg(eng, 0, 2, ro_buf_base);
    fuji_dyn_set_reg(eng, 0, 3, b_addrs[0]);
    fuji_dyn_set_reg(eng, 0, 4, timer_base);
    fuji_dyn_set_reg(eng, 0, 6, 0x40000040u);
    fuji_dyn_set_reg(eng, 0, 15, code_base);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 5000, 9000ull, 0, &res) == 0, "run range test");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "range test WFI");
    CHECK(fuji_dyn_get_reg(eng, 0, 1) == 0u, "zero range read != 0");
    CHECK(fuji_dyn_get_reg(eng, 0, 2) == 0x55667788u, "buf range read mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 3) == 0xA1B2C3D4u, "batch ro read mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 5) == 999u, "shared timer ptr read mismatch");
    CHECK(mmio->read_count == 1u, "expected exactly 1 normal MMIO read upcall");
    CHECK(ls.active_core == 0u && ls.current_vtick >= 9000ull && (ls.valid_mask & 1u) != 0u, "live_state mismatch");

    fuji_dyn_clear_ro_mmio_ranges(eng);
    fuji_dyn_clear_ro_mmio(eng);
    fuji_dyn_clear_timer_shadow(eng);
    fuji_dyn_set_live_state_buf(eng, nullptr);
    std::printf("  [PASS] 9. Native RO-MMIO ranges (zero+buf), batch RO, shared timer ptr & live_state\n");
}

static void test_cluster_batch_and_tracepoint_fix(FujiDynEngine* eng) {
    /* Part A: 2 runnable cores compute in parallel round-robin inside C++, both enter WFI -> STOP_ALL_WAITING */
    const uint32_t c0_code_base = 0x0001A000u;
    const uint32_t c1_code_base = 0x0001A100u;
    const uint32_t loop_code[] = {
        0xE3A00000u, /* mov r0, #0 */
        0xE3A01C06u, /* mov r1, #1536 (exceeds 1024 quantum -> forces native switch!) */
        0xE2800001u, /* add r0, r0, #1 */
        0xE2511001u, /* subs r1, r1, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, c0_code_base, loop_code, sizeof(loop_code)) == 0, "write c0 cluster code");
    CHECK(fuji_dyn_mem_write(eng, c1_code_base, loop_code, sizeof(loop_code)) == 0, "write c1 cluster code");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_reset_core(eng, 1);
    fuji_dyn_set_reg(eng, 0, 15, c0_code_base);
    fuji_dyn_set_reg(eng, 1, 15, c1_code_base);

    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 100000ull;
    creq.start_vtick = 1000ull;
    creq.runnable_mask = 0x3u; /* cores 0 & 1 runnable, cores 2 & 3 waiting */
    creq.irq_pending_mask = 0u;
    creq.start_core = 0u;
    creq.start_used = 0u;
    creq.quantum = 1024u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "run_cluster_fast");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "expected STOP_ALL_WAITING");
    CHECK(cres.wfi_entered_mask == 0x3u, "expected both cores 0 & 1 to enter WFI");
    CHECK(cres.switches >= 2u, "expected native core switches across quanta");
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 1536u && fuji_dyn_get_reg(eng, 1, 0) == 1536u, "cluster loop result mismatch");

    /* Part B: #769 Tracepoint regression — non-privileged ARM32 instruction in a loop fires 3x cleanly, 0 UNDEF */
    const uint32_t tp_base = 0x0001A200u;
    const uint32_t tp_code[] = {
        0xE3A00000u, /* +0x00: mov r0, #0 */
        0xE3A01003u, /* +0x04: mov r1, #3 */
        0xE2800001u, /* +0x08: add r0, r0, #1  <-- TRACEPOINT PC (non-privileged!) */
        0xE2511001u, /* +0x0C: subs r1, r1, #1 */
        0x1AFFFFFCu, /* +0x10: bne +0x08 */
        0xE320F003u, /* +0x14: wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, tp_base, tp_code, sizeof(tp_code)) == 0, "write tp code");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 15, tp_base);
    uint32_t tp_pc = tp_base + 8u;
    fuji_dyn_set_tracepoints(eng, &tp_pc, 1u);

    int tp_hits = 0;
    FujiDynRunResult res{};
    for (int iter = 0; iter < 10; ++iter) {
        CHECK(fuji_dyn_run_fast(eng, 0, 1000, 0, 0, &res) == 0, "run tp");
        if (res.stop_reason == FUJI_DYN_STOP_TRACEPOINT) {
            CHECK(res.stop_pc == tp_pc, "wrong tracepoint PC");
            ++tp_hits;
        } else if (res.stop_reason == FUJI_DYN_STOP_WFI) {
            break;
        } else {
            CHECK(false, "unexpected stop_reason during tracepoint test (e.g. #769 UNDEF)");
        }
    }
    fuji_dyn_set_tracepoints(eng, nullptr, 0u);
    CHECK(tp_hits == 3 && fuji_dyn_get_reg(eng, 0, 0) == 3u, "expected 3 tracepoint hits and r0 == 3");
    std::printf("  [PASS] 10. Native 4-core cluster batch (switches=%u, wfi=0x%x) + #769 tracepoint fix (hits=%d)\n",
                cres.switches, cres.wfi_entered_mask, tp_hits);
}

static void test_gic_v2_shadow_sev_elision_and_smart_iciallu(FujiDynEngine* eng, TestMmioState* mmio) {
    /* Part A: Native GicV2Fastpath (GICC_IAR, GICC_EOIR, GICD_IPRIORITYR, live irq_pending + CPSIE i) */
    const uint32_t gicd_base = 0x40008000u;
    const uint32_t gicc_base = 0x40009000u;
    FujiDynGicShadow gic{};
    gic.active = 1u;
    gic.core_count = 4u;
    gic.dist_ctrl = 1u;
    for (uint32_t c = 0; c < 4u; ++c) {
        gic.cores[c].cpu_ctrl = 1u;
        gic.cores[c].pmr = 0xF0u;
        gic.cores[c].bpr = 0u;
        gic.cores[c].local_enabled = 0x0000FFFFu;
    }
    const uint32_t spi = 42u;
    gic.shared_enabled[spi >> 6] |= (1ull << (spi & 63u));
    gic.shared_pending[spi >> 6] |= (1ull << (spi & 63u));
    gic.shared_priority[spi - 32u] = 0x40u;
    gic.shared_targets[spi - 32u] = 0x01u;
    gic.target_core_bits[0][spi >> 6] |= (1ull << (spi & 63u));
    gic.cores[0].irq_pending = 1u;

    fuji_dyn_set_gic_shadow_ptr(eng, gicd_base, gicc_base, &gic);
    fuji_dyn_reset_mmio_stats(eng);
    mmio->read_count = 0u;
    mmio->write_count = 0u;

    /* Core 0 reads GICC_IAR (ack 42), writes GICD_IPRIORITYR[42]=0x20, writes GICC_EOIR (42), then WFI */
    const uint32_t gic_code_base = 0x0001B000u;
    const uint32_t gic_code[] = {
        0xE590100Cu, /* ldr r1, [r0, #0x0C]  ; GICC_IAR -> 42 */
        0xE3A03020u, /* mov r3, #0x20 */
        0xE5C2342Au, /* strb r3, [r2, #0x42A]; GICD_IPRIORITYR[42] = 0x20 */
        0xE5D2442Au, /* ldrb r4, [r2, #0x42A]; read back -> 0x20 */
        0xE5801010u, /* str r1, [r0, #0x10]  ; GICC_EOIR = 42 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, gic_code_base, gic_code, sizeof(gic_code)) == 0, "write gic code");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 0, gicc_base);
    fuji_dyn_set_reg(eng, 0, 2, gicd_base);
    fuji_dyn_set_reg(eng, 0, 15, gic_code_base);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 5000, 0, 0, &res) == 0, "run gic shadow");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "gic shadow WFI");
    CHECK(fuji_dyn_get_reg(eng, 0, 1) == spi, "GICC_IAR ack != 42");
    CHECK(fuji_dyn_get_reg(eng, 0, 4) == 0x20u, "GICD_IPRIORITYR readback != 0x20");
    CHECK(gic.cores[0].irq_pending == 0u && gic.cores[0].active_stack_size == 0u, "GIC shadow post-EOIR mismatch");
    CHECK(gic.native_seq >= 3u && gic.fast_hits >= 4u, "GIC shadow seq/hits mismatch");
    CHECK(mmio->read_count == 0u && mmio->write_count == 0u, "GIC shadow should incur ZERO MMIO upcalls");

    /* Part B: CPSIE i native JIT unmask triggers immediate STOP_IRQ when GIC shadow irq_pending == 1 */
    gic.shared_pending[spi >> 6] |= (1ull << (spi & 63u));
    gic.cores[0].irq_pending = 1u;
    const uint32_t cpsie_base = 0x0001B100u;
    const uint32_t cpsie_code[] = {
        0xF10C0080u, /* cpsid i */
        0xE3A05077u, /* mov r5, #0x77 */
        0xF1080080u, /* cpsie i -> immediately stops with STOP_IRQ! */
        0xE3A05099u, /* mov r5, #0x99 (must NOT execute before IRQ) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, cpsie_base, cpsie_code, sizeof(cpsie_code)) == 0, "write cpsie code");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 15, cpsie_base);
    CHECK(fuji_dyn_run_fast(eng, 0, 5000, 0, 1, &res) == 0, "run cpsie");
    CHECK(res.stop_reason == FUJI_DYN_STOP_IRQ, "expected STOP_IRQ on native JIT CPSIE i");
    CHECK(fuji_dyn_get_reg(eng, 0, 5) == 0x77u, "instruction after CPSIE i should not execute before IRQ");
    fuji_dyn_clear_gic_shadow(eng);

    /* Part C: Inline SEV elision inside fuji_dyn_run_cluster_fast (100 SEVs without exiting to host) */
    const uint32_t sev_base = 0x0001B200u;
    const uint32_t sev_code[] = {
        0xE3A00064u, /* mov r0, #100 */
        0xE320F004u, /* sev */
        0xE2500001u, /* subs r0, r0, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, sev_base, sev_code, sizeof(sev_code)) == 0, "write sev code");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 15, sev_base);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 50000ull;
    creq.start_vtick = 0ull;
    creq.runnable_mask = 0x1u;
    creq.irq_pending_mask = 0u;
    creq.start_core = 0u;
    creq.start_used = 0u;
    creq.quantum = 1024u;
    creq.wfe_waiting_mask = 0u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "run cluster sev elision");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "expected STOP_ALL_WAITING after 100 elided SEVs");
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 0u && (cres.sev_mask & 1u) != 0u, "SEV loop did not complete cleanly");

    /* Part D: Smart ICIALLU dirty-code retention — guest self-modifying code + ICIALLU observes patched insn */
    const uint32_t smc_base = 0x0001B300u;
    const uint32_t smc_code[] = {
        0xE3A00011u, /* +0x00: mov r0, #0x11 (patched to mov r0, #0x22!) */
        0xE12FFF1Eu, /* +0x04: bx lr */
        /* driver @ +0x08: */
        0xEBFFFFFCu, /* +0x08: bl +0x00 -> r0 = 0x11 */
        0xE1A04000u, /* +0x0C: mov r4, r0 */
        0xE5812000u, /* +0x10: str r2, [r1] (writes 0xE3A00022 to +0x00!) */
        0xEE070F15u, /* +0x14: mcr p15, 0, r0, c7, c5, 0 (ICIALLU) */
        0xEBFFFFF8u, /* +0x18: bl +0x00 -> r0 = 0x22 */
        0xE320F003u, /* +0x1C: wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, smc_base, smc_code, sizeof(smc_code)) == 0, "write smc code");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 1, smc_base);
    fuji_dyn_set_reg(eng, 0, 2, 0xE3A00022u); /* mov r0, #0x22 */
    fuji_dyn_set_reg(eng, 0, 15, smc_base + 8u);
    CHECK(fuji_dyn_run_fast(eng, 0, 5000, 0, 0, &res) == 0, "run smc iciallu");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "smc WFI");
    CHECK(fuji_dyn_get_reg(eng, 0, 4) == 0x11u && fuji_dyn_get_reg(eng, 0, 0) == 0x22u,
          "smart ICIALLU failed to flush dirty self-modified code page");

    // ThreadX counters and instructions share a 4 KiB page. A cached block must
    // survive ICIALLUIS after a counter write and observe later instruction writes.
    const uint32_t mixed = 0x0001C800u;
    const uint32_t table = 0x00080000u;
    const uint32_t counter_code[] = {
        0xE3A03007u, // mov r3, #7
        0xE12FFF1Eu, // bx lr
        0xE5812000u, // str r2, [r1]
        0xEE070F11u, // mcr p15, 0, r0, c7, c1, 0 (ICIALLUIS)
        0xF57FF06Fu, // isb
        0xEBFFFFF9u, // bl mixed
        0xE320F003u, // wfi
    };
    fuji_dyn_reset_core(eng, 0);
    write_u32(eng, table, (3u << 10) | 2u);
    CHECK(fuji_dyn_mem_write(eng, mixed, counter_code, sizeof(counter_code)) == 0, "write mixed code/data test");
    fuji_dyn_set_cp15(eng, 0, 0, 2, 0, 0, table);
    fuji_dyn_set_cp15(eng, 0, 0, 3, 0, 0, 3u);
    fuji_dyn_set_cp15(eng, 0, 0, 1, 0, 0, fuji_dyn_get_cp15(eng, 0, 0, 1, 0, 0) | 1u);
    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_reg(eng, 0, 1, mixed + 0x100u);
    for (uint32_t value = 1; value <= 3; ++value) {
        fuji_dyn_set_reg(eng, 0, 2, value);
        fuji_dyn_set_reg(eng, 0, 15, mixed + 8u);
        CHECK(fuji_dyn_run_fast(eng, 0, 5000, 0, 0, &res) == 0 && res.stop_reason == FUJI_DYN_STOP_WFI,
              "run mixed code/data test");
        CHECK(read_u32(eng, mixed + 0x100u) == value, "counter store missing");
        if (value == 3u) CHECK(res.translated_fetches == 0, "data store flushed a warm instruction block");
    }
    fuji_dyn_set_reg(eng, 0, 1, mixed);
    fuji_dyn_set_reg(eng, 0, 2, 0xE3A03009u); // mov r3, #9
    fuji_dyn_set_reg(eng, 0, 15, mixed + 8u);
    CHECK(fuji_dyn_run_fast(eng, 0, 5000, 0, 0, &res) == 0 && fuji_dyn_get_reg(eng, 0, 3) == 9u,
          "code store after same-page data writes must invalidate the warm block");

    // Reinstalling an identical page-table descriptor must retain the warm code.
    // A changed descriptor for the same executed section still requires invalidation.
    if (fuji_dyn_fastmem_is_dual_view(eng)) {
        const uint32_t descriptor = read_u32(eng, table);
        fuji_dyn_set_reg(eng, 0, 1, table);
        fuji_dyn_set_reg(eng, 0, 2, descriptor);
        for (unsigned pass = 0; pass < 2; ++pass) {
            fuji_dyn_set_reg(eng, 0, 15, mixed + 8u);
            CHECK(fuji_dyn_run_fast(eng, 0, 5000, 0, 0, &res) == 0 && res.stop_reason == FUJI_DYN_STOP_WFI,
                  "run unchanged page-table descriptor store");
        }
        CHECK(res.translated_fetches == 0, "identical page-table descriptor flushed a warm block");
        fuji_dyn_set_reg(eng, 0, 2, descriptor ^ 4u); // change section memory attributes
        fuji_dyn_set_reg(eng, 0, 15, mixed + 8u);
        CHECK(fuji_dyn_run_fast(eng, 0, 5000, 0, 0, &res) == 0 && res.stop_reason == FUJI_DYN_STOP_WFI,
              "run changed descriptor store");
        CHECK(read_u32(eng, table) == (descriptor ^ 4u) && res.translated_fetches != 0,
              "changed page-table descriptor must invalidate translated code");
    }

    std::printf("  [PASS] 11. DYNARMIC-V2: GicV2Fastpath (0 upcalls) + native CPSIE IRQ + cluster SEV elision + smart ICIALLU\n");
}

static void test_dyn_v3_fastmem_sgir_timer_and_alignment(FujiDynEngine* eng, TestMmioState* mmio) {
    /* Part A: Hardware 4 GiB Fastmem arena active + direct host pointer match */
    const uintptr_t fm_base = fuji_dyn_get_fastmem_base(eng);
    CHECK(fm_base != 0u, "DYN-V3 hardware Fastmem arena should be active");
    void* host_rw = fuji_dyn_get_ram_host_ptr(eng, 0x00000000u);
    CHECK(host_rw != nullptr, "expected host RW pointer for Fastmem-backed RAM");

    /* Part B: SCTLR.A == 1 traps unaligned 32-bit load with FAULT_ALIGNMENT (0x01), while SCTLR.A == 0 succeeds */
    const uint32_t align_code_base = 0x0001C000u;
    const uint32_t align_data_pa = 0x0001C800u;
    write_u32(eng, align_data_pa, 0x44332211u);
    write_u32(eng, align_data_pa + 4u, 0x88776655u);
    const uint32_t align_code[] = {
        0xE5901001u, /* ldr r1, [r0, #1] -> unaligned! succeeds when SCTLR.A=0 (0x55443322), DABT when SCTLR.A=1 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, align_code_base, align_code, sizeof(align_code)) == 0, "write align code");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 0, align_data_pa);
    fuji_dyn_set_reg(eng, 0, 15, align_code_base);
    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, 0, 0, &res) == 0, "run unaligned SCTLR.A=0");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "expected WFI with SCTLR.A=0");
    CHECK(fuji_dyn_get_reg(eng, 0, 1) == 0x55443322u, "unaligned LDR mismatch with SCTLR.A=0");

    /* Now enable SCTLR.A = 1 (bit 1) -> must fault with FAULT_ALIGNMENT (0x01) */
    fuji_dyn_reset_core(eng, 0);
    const uint32_t sctlr0 = fuji_dyn_get_cp15(eng, 0, 0, 1, 0, 0);
    fuji_dyn_set_cp15(eng, 0, 0, 1, 0, 0, sctlr0 | 2u);
    fuji_dyn_set_reg(eng, 0, 0, align_data_pa);
    fuji_dyn_set_reg(eng, 0, 15, align_code_base);
    CHECK(fuji_dyn_run_fast(eng, 0, 1000, 0, 0, &res) == 0, "run unaligned SCTLR.A=1");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && (res.fault_status & 0xFu) == 0x1u,
          "expected FAULT_ALIGNMENT DABT when SCTLR.A=1");
    fuji_dyn_reset_core(eng, 0);

    /* Part C: Inline GICD_SGIR (0xF00) waking Core 1 from WFI inside fuji_dyn_run_cluster_fast (0 upcalls!) */
    const uint32_t gicd_base = 0x40008000u;
    const uint32_t gicc_base = 0x40009000u;
    FujiDynGicShadow gic{};
    gic.active = 1u;
    gic.core_count = 4u;
    gic.dist_ctrl = 1u;
    for (uint32_t c = 0; c < 4u; ++c) {
        gic.cores[c].cpu_ctrl = 1u;
        gic.cores[c].pmr = 0xF0u;
        gic.cores[c].bpr = 0u;
        gic.cores[c].local_enabled = 0x0000FFFFu;
        for (uint32_t i = 0; i < 32u; ++i) gic.cores[c].local_priority[i] = 0x40u;
    }
    const uint32_t timer_spi = 48u;
    gic.shared_enabled[timer_spi >> 6] |= (1ull << (timer_spi & 63u));
    gic.shared_edge[timer_spi >> 6] |= (1ull << (timer_spi & 63u));
    gic.shared_priority[timer_spi - 32u] = 0x40u;
    gic.shared_targets[timer_spi - 32u] = 0x01u; /* target Core 0 */
    gic.target_core_bits[0][timer_spi >> 6] |= (1ull << (timer_spi & 63u));

    fuji_dyn_set_gic_shadow_ptr(eng, gicd_base, gicc_base, &gic);
    mmio->read_count = 0u;
    mmio->write_count = 0u;

    /* Core 0 writes GICD_SGIR (target Core 1, SGI #3: 0x00020003) then WFI.
     * Core 1 wakes inline inside fuji_dyn_run_cluster_fast, acks GICC_IAR, EOIs, sets r7=0xBEEF, then WFI! */
    const uint32_t sgi_c0_base = 0x0001C200u;
    const uint32_t sgi_c1_base = 0x0001C300u;
    const uint32_t sgi_c0_code[] = {
        0xE5801F00u, /* str r1, [r0, #0xF00] ; GICD_SGIR -> wake Core 1 with SGI #3 */
        0xE320F003u, /* wfi */
    };
    const uint32_t sgi_c1_code[] = {
        0xE590200Cu, /* ldr r2, [r0, #0x0C]  ; GICC_IAR -> 3 | (0 << 10) = 3 */
        0xE5802010u, /* str r2, [r0, #0x10]  ; GICC_EOIR */
        0xE3A070EFu, /* mov r7, #0xEF */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, sgi_c0_base, sgi_c0_code, sizeof(sgi_c0_code)) == 0, "write sgi c0");
    CHECK(fuji_dyn_mem_write(eng, sgi_c1_base, sgi_c1_code, sizeof(sgi_c1_code)) == 0, "write sgi c1");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_reset_core(eng, 1);
    fuji_dyn_set_reg(eng, 0, 0, gicd_base);
    fuji_dyn_set_reg(eng, 0, 1, 0x00020003u); /* targetList=bit1 (Core 1), SGI=3 */
    fuji_dyn_set_reg(eng, 0, 15, sgi_c0_base);
    fuji_dyn_set_reg(eng, 1, 0, gicc_base);
    fuji_dyn_set_reg(eng, 1, 15, sgi_c1_base);

    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 20000ull;
    creq.start_vtick = 1000ull;
    creq.runnable_mask = 0x1u; /* Core 0 runnable, Core 1 parked in WFI (bit 4+1 = bit 5) */
    creq.irq_pending_mask = 0u;
    creq.start_core = 0u;
    creq.start_used = 0u;
    creq.quantum = 1024u;
    creq.wfe_waiting_mask = (1u << 5); /* Core 1 in WFI */
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "run cluster inline SGIR");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "expected STOP_ALL_WAITING after inline SGI wakeup");
    CHECK((cres.wfi_woken_mask & 0x2u) != 0u, "expected Core 1 in wfi_woken_mask");
    CHECK(fuji_dyn_get_reg(eng, 1, 2) == 3u && fuji_dyn_get_reg(eng, 1, 7) == 0xEFu,
          "Core 1 did not execute inline SGI handler");
    CHECK(mmio->read_count == 0u && mmio->write_count == 0u, "inline SGIR+IAR+EOIR must incur 0 MMIO upcalls");

    /* Part D: Inline soc-timer comparator IRQ auto-raise + WFI fast-forward inside fuji_dyn_run_cluster_fast */
    FujiDynTimerShadow tsh{};
    tsh.active = 1u;
    tsh.channels[7].enabled = 1u;
    tsh.channels[7].has_deadline = 1u;
    tsh.channels[7].reload = 4999ull; /* period = 5000 */
    tsh.channels[7].deadline = 6000ull;
    FujiDynTimerIrqShadow tirq{};
    tirq.active = 3u; /* bit0=inline fire, bit1=allow WFI fast-forward */
    for (uint32_t i = 0; i < FUJI_DYN_TIMER_CHANNELS; ++i) tirq.irq_routes[i] = -1;
    tirq.irq_routes[7] = static_cast<int32_t>(timer_spi);
    tirq.next_other_deadline = 100000ull;
    fuji_dyn_set_timer_shadow_ptr(eng, 0x40004000u, &tsh);
    fuji_dyn_set_timer_irq_shadow_ptr(eng, &tsh, &tirq);

    /* Core 0 executes WFI at vtick=1000 -> C++ fast-forwards to 6000, fires SPI 48, wakes Core 0,
     * Core 0 acks SPI 48 (GICC_IAR), EOIs, sets r6=0x55, then WFI! */
    const uint32_t tmr_code_base = 0x0001C400u;
    const uint32_t tmr_code[] = {
        0xE320F003u, /* wfi (parks at vtick~1001, C++ jumps to 6000 and fires SPI 48!) */
        0xE590200Cu, /* ldr r2, [r0, #0x0C] ; GICC_IAR -> 48 */
        0xE5802010u, /* str r2, [r0, #0x10] ; GICC_EOIR */
        0xE3A06055u, /* mov r6, #0x55 */
        0xE320F003u, /* wfi (second WFI -> next deadline 11000) */
    };
    CHECK(fuji_dyn_mem_write(eng, tmr_code_base, tmr_code, sizeof(tmr_code)) == 0, "write inline timer code");
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 0, gicc_base);
    fuji_dyn_set_reg(eng, 0, 15, tmr_code_base);
    /* Prevent second WFI from fast-forwarding by capping next_other_deadline at 7000 */
    tirq.next_other_deadline = 7000ull;
    FujiDynClusterRequest treq{};
    treq.max_total_ticks = 10000ull;
    treq.start_vtick = 1000ull;
    treq.runnable_mask = 0x1u;
    treq.quantum = 1024u;
    FujiDynClusterResult tres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &treq, &tres) == 0, "run cluster inline timer");
    CHECK(tres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "expected STOP_ALL_WAITING after inline timer wakeup");
    CHECK(tres.virtual_tick >= 6000ull && tirq.inline_wfi_skips == 1ull && tirq.fired_periods[7] == 1ull,
          "expected exactly 1 inline WFI fast-forward and 1 timer expiry");
    CHECK(tsh.channels[7].deadline == 11000ull, "expected timer ch7 deadline advanced to 11000");
    CHECK(fuji_dyn_get_reg(eng, 0, 2) == timer_spi && fuji_dyn_get_reg(eng, 0, 6) == 0x55u,
          "Core 0 did not ack/handle inline timer SPI 48");
    CHECK(mmio->read_count == 0u && mmio->write_count == 0u, "inline timer+WFI+GIC must incur 0 MMIO upcalls");

    fuji_dyn_clear_timer_irq_shadow(eng);
    fuji_dyn_clear_timer_shadow(eng);
    fuji_dyn_clear_gic_shadow(eng);

#ifdef _WIN32
    /* Part D (Win64 #1155): Validate OsZeroRamAllocator VirtualAlloc(MEM_RESERVE|MEM_COMMIT) large zero-RAM allocation */
    const SIZE_T win_ram_bytes = 512ull * 1024ull * 1024ull;
    uint8_t* win_ram = static_cast<uint8_t*>(VirtualAlloc(nullptr, win_ram_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(win_ram != nullptr, "Win64 VirtualAlloc(512 MiB) failed");
    CHECK(win_ram[0] == 0u && win_ram[win_ram_bytes - 1u] == 0u, "Win64 VirtualAlloc memory not zero-initialized");
    win_ram[0x1234] = 0xA5u;
    CHECK(win_ram[0x1234] == 0xA5u, "Win64 VirtualAlloc read/write failed");
    CHECK(VirtualFree(win_ram, 0, MEM_RELEASE) != 0, "Win64 VirtualFree failed");
#endif

    std::printf("  [PASS] 12. DYN-V3: 4 GiB Hardware Fastmem (base=0x%llx, dualView=%u) + SCTLR.A + inline SGIR & Timer WFI (0 upcalls)\n",
                static_cast<unsigned long long>(fm_base), fuji_dyn_fastmem_is_dual_view(eng));
}

static void test_vtick_divider_and_subtick_carry(FujiDynEngine* eng) {
    /* Simple 2-instruction ARM32 countdown loop: subs r0, r0, #1; bne loop; wfi */
    const uint32_t base = 0x00015800u;
    const uint32_t code[] = {
        0xE2500001u, /* subs r0, r0, #1 */
        0x1AFFFFFDu, /* bne -4 (base) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, base, code, sizeof(code)) == 0, "write vtick div code");

    /* 1. Power-of-2 divider = 8 with fractional carry across slices */
    fuji_dyn_set_vtick_divider(eng, 8u);
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 0, 50u); /* 50 * 2 = 100 insns + 1 wfi = 101 insns -> 12 ticks (rem 5) */
    fuji_dyn_set_reg(eng, 0, 15, base);
    FujiDynRunResult r1{};
    CHECK(fuji_dyn_run_fast(eng, 0, 1000u, 1000u, 0u, &r1) == 0, "run div=8 #1");
    CHECK(r1.stop_reason == FUJI_DYN_STOP_WFI, "div=8 WFI #1");
    CHECK(r1.executed_ticks > 0u, "div=8 executed > 0");
    const uint64_t expected_vtick1 = 1000u + (r1.executed_ticks / 8u);
    CHECK(r1.virtual_tick == expected_vtick1, "div=8 vtick #1 mismatch");

    /* Run a second slice starting from r1.virtual_tick so fractional subticks carry over */
    fuji_dyn_set_reg(eng, 0, 0, 10u);
    fuji_dyn_set_reg(eng, 0, 15, base);
    FujiDynRunResult r2{};
    CHECK(fuji_dyn_run_fast(eng, 0, 1000u, r1.virtual_tick, 0u, &r2) == 0, "run div=8 #2");
    CHECK(r2.stop_reason == FUJI_DYN_STOP_WFI, "div=8 WFI #2");
    const uint64_t expected_vtick2 = 1000u + ((r1.executed_ticks + r2.executed_ticks) / 8u);
    CHECK(r2.virtual_tick == expected_vtick2, "div=8 fractional carry mismatch");

    /* 2. External IdleClock jump resets fractional subticks cleanly */
    fuji_dyn_set_reg(eng, 0, 0, 20u);
    fuji_dyn_set_reg(eng, 0, 15, base);
    FujiDynRunResult r3{};
    const uint64_t jumped = r2.virtual_tick + 54000u;
    CHECK(fuji_dyn_run_fast(eng, 0, 1000u, jumped, 0u, &r3) == 0, "run div=8 after idle jump");
    CHECK(r3.virtual_tick == jumped + (r3.executed_ticks / 8u), "div=8 idle jump reset mismatch");

    /* 3. Non-power-of-2 divider = 5 */
    fuji_dyn_set_vtick_divider(eng, 5u);
    fuji_dyn_set_reg(eng, 0, 0, 30u);
    fuji_dyn_set_reg(eng, 0, 15, base);
    FujiDynRunResult r4{};
    CHECK(fuji_dyn_run_fast(eng, 0, 1000u, 2000u, 0u, &r4) == 0, "run div=5");
    CHECK(r4.virtual_tick == 2000u + (r4.executed_ticks / 5u), "div=5 vtick mismatch");

    /* Restore default 1:1 divider before benchmark */
    fuji_dyn_set_vtick_divider(eng, 1u);
    std::printf("  [PASS] 13. Real-silicon vtick divider (div=8/5 + fractional carry + idle jump reset)\n");
}

static void bench_mips(FujiDynEngine* eng) {
    /* 50,000,000-instruction ARM32 ALU + RAM load/store benchmark */
    const uint32_t base = 0x00016000u;
    const uint32_t buf_pa = 0x00120000u;
    const uint32_t code[] = {
        /* 5 insns per iteration * 10,000,000 iters = 50,000,000 guest insns */
        0xE5912000u, /* ldr r2, [r1] */
        0xE0822000u, /* add r2, r2, r0 */
        0xE5812000u, /* str r2, [r1] */
        0xE2500001u, /* subs r0, r0, #1 */
        0x1AFFFFFAu, /* bne loop */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, base, code, sizeof(code)) == 0, "write bench");
    write_u32(eng, buf_pa, 0);

    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 0, 10000000u);
    fuji_dyn_set_reg(eng, 0, 1, buf_pa);
    fuji_dyn_set_reg(eng, 0, 15, base);

    auto t0 = std::chrono::steady_clock::now();
    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 60000000ull, 0, 0, &res) == 0, "run bench");
    auto t1 = std::chrono::steady_clock::now();
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "bench WFI");
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double mips = (static_cast<double>(res.executed_ticks) / 1e6) / (ms / 1000.0);
    std::printf("  [BENCH] 7. Fastmem JIT: %llu ARM32 insns in %.2f ms = %.1f MIPS!\n",
                static_cast<unsigned long long>(res.executed_ticks), ms, mips);
}

static void test_mixed_4k_fallback_under_fastmem(FujiDynEngine* eng) {
    /* BUG-30 regression: Windows Win32 Fastmem placeholders require 64 KiB alignment/size.
       Non-64KiB-aligned 4 KiB regions (e.g. GFX100S 0x0589F000 len 0x62000) MUST return -3
       without polluting bus.ram_regions_ so host fallback (OsZeroRamAllocator) maps cleanly
       with rc == 0 and guest code executes loads/stores across BOTH Fastmem and fallback RAM. */
    const uint32_t non64k_base = 0x0589F000u;
    const uint32_t non64k_size = 0x00062000u;
    std::vector<uint8_t> fallback_buf(non64k_size, 0u);
    int32_t null_rc = fuji_dyn_map_ram(eng, non64k_base, non64k_size, nullptr, FUJI_DYN_PERM_ALL);
#if defined(_WIN32)
    CHECK(null_rc == -3, "Win32 non-64KiB null-ptr map_ram must return -3 (not 0/-2)");
    CHECK(fuji_dyn_map_ram(eng, non64k_base, non64k_size, fallback_buf.data(), FUJI_DYN_PERM_ALL) == 0,
          "Win32 fallback map_ram after -3 must succeed without overlap -2");
#else
    if (null_rc == -3) {
        CHECK(fuji_dyn_map_ram(eng, non64k_base, non64k_size, fallback_buf.data(), FUJI_DYN_PERM_ALL) == 0,
              "fallback map_ram after -3 must succeed");
    } else {
        CHECK(null_rc == 0, "Linux 4 KiB Fastmem map_ram must succeed");
    }
#endif
    /* Seed sentinel at non64k_base + 0x100 and run ARM32 guest code reading/writing BOTH 0x00010000 and non64k_base */
    const uint32_t seed = 0xCAFEBABEu;
    CHECK(fuji_dyn_mem_write(eng, non64k_base + 0x100u, &seed, 4u) == 0, "write non64k seed");
    const uint32_t code_base = 0x00070000u;
    const uint32_t prog[] = {
        0xE5902000u, /* ldr r2, [r0]       ; r0 = non64k_base + 0x100 */
        0xE2822001u, /* add r2, r2, #1     ; 0xCAFEBABF */
        0xE5802004u, /* str r2, [r0, #4]   ; store back to non64k fallback RAM */
        0xE5812000u, /* str r2, [r1]       ; store to 64KiB Fastmem RAM @ 0x00080000 */
        0xE320F003u  /* wfi */
    };
    fuji_dyn_reset_core(eng, 0);
    CHECK(fuji_dyn_mem_write(eng, code_base, prog, sizeof(prog)) == 0, "write mixed prog");
    fuji_dyn_set_reg(eng, 0, 0, non64k_base + 0x100u);
    fuji_dyn_set_reg(eng, 0, 1, 0x00080000u);
    fuji_dyn_set_reg(eng, 0, 15, code_base);
    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 10000ull, 0, 0, &res) == 0, "run mixed 4k+fastmem");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "mixed 4k+fastmem WFI");
    uint32_t out_non64k = 0u, out_fm = 0u;
    CHECK(fuji_dyn_mem_read(eng, non64k_base + 0x104u, &out_non64k, 4u) == 0, "read non64k out");
    CHECK(fuji_dyn_mem_read(eng, 0x00080000u, &out_fm, 4u) == 0, "read fm out");
    CHECK(out_non64k == 0xCAFEBABFu && out_fm == 0xCAFEBABFu, "mixed 4k+fastmem value mismatch");
    CHECK(fuji_dyn_unmap_ram(eng, non64k_base, non64k_size) == 0, "unmap non64k");
    std::printf("  [PASS] 14. Mixed 64 KiB Fastmem + 4 KiB non-64KiB fallback RAM (BUG-30)!\n");
}

static void test_supersection_40bit_pa(FujiDynEngine* eng) {
    /* BUG-V3-7-1: ARMv7-A Short-Descriptor 16 MiB Supersection 40-bit PA decoding:
     *   PA[31:24] = L1[31:24], PA[35:32] = L1[23:20], PA[39:36] = L1[8:5], PA[23:0] = VA[23:0].
     * Verify writing via VA 0xD3000000 -> PA 0x01_01000000 does NOT overwrite low 32-bit PA 0x01000000,
     * verify PA[39:36] (bits [8:5]) -> PA 0x10_01000000 works, and verify unmapped high PA faults with DABT! */
    const uint64_t low_ram_base = 0x01000000ull;
    const uint64_t high_pa_bank1 = 0x0101000000ull; /* PA[35:32] = 1, PA[31:24] = 0x01 (exact GFX100S 4K pool!) */
    const uint64_t high_pa_ext36 = 0x1001000000ull; /* PA[39:36] = 1, PA[31:24] = 0x01 */
    const uint32_t region_size = 16u * 1024u * 1024u;

    CHECK(fuji_dyn_map_ram(eng, static_cast<uint32_t>(low_ram_base), region_size, nullptr, FUJI_DYN_PERM_ALL) == 0,
          "map low 0x01000000");
    CHECK(fuji_dyn_map_ram64(eng, high_pa_bank1, region_size, nullptr, FUJI_DYN_PERM_READ | FUJI_DYN_PERM_WRITE) == 0,
          "map high 0x1_01000000");
    CHECK(fuji_dyn_map_ram64(eng, high_pa_ext36, region_size, nullptr, FUJI_DYN_PERM_READ | FUJI_DYN_PERM_WRITE) == 0,
          "map high 0x10_01000000");

    /* Seed sentinel in low 32-bit RAM at PA 0x01000040 (simulating live section4/section5 code!) */
    const uint32_t low_sentinel = 0x5EC5C0DEu;
    CHECK(fuji_dyn_mem_write(eng, 0x01000040u, &low_sentinel, 4u) == 0, "seed low sentinel");

    const uint32_t l1_base = 0x00080000u;
    std::vector<uint8_t> zeros(0x4000, 0);
    CHECK(fuji_dyn_mem_write(eng, l1_base, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero l1");

    /* Identity map 0x00000000..0x01FFFFFF (1 MiB sections, AP=11 RWX) */
    for (uint32_t s = 0u; s < 32u; ++s) {
        write_u32(eng, l1_base + (s << 2), (s << 20) | (3u << 10) | 2u);
    }
    /* Supersection VA 0xD3000000..0xD3FFFFFF -> PA 0x01_01000000:
     * L1 = 0x01000000 | (1 << 20) | (1 << 18) | (3 << 10) | 2 = 0x01140C02 */
    const uint32_t l1_bank1 = 0x01000000u | (1u << 20) | (1u << 18) | (3u << 10) | 2u;
    /* Supersection VA 0xD4000000..0xD4FFFFFF -> PA 0x10_01000000:
     * L1 = 0x01000000 | (1 << 5) | (1 << 18) | (3 << 10) | 2 = 0x01040C22 */
    const uint32_t l1_ext36 = 0x01000000u | (1u << 5) | (1u << 18) | (3u << 10) | 2u;
    /* Unmapped high-PA Supersection VA 0xD5000000..0xD5FFFFFF -> PA 0x01_50000000 (NOT mapped!) */
    const uint32_t l1_unmapped_hi = 0x50000000u | (1u << 20) | (1u << 18) | (3u << 10) | 2u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        write_u32(eng, l1_base + ((0xD30u + i) << 2), l1_bank1);
        write_u32(eng, l1_base + ((0xD40u + i) << 2), l1_ext36);
        write_u32(eng, l1_base + ((0xD50u + i) << 2), l1_unmapped_hi);
    }

    const uint32_t code_base = 0x00072000u;
    const uint32_t prog[] = {
        0xEE020F10u, /* mcr p15, 0, r0, c2, c0, 0 (TTBR0) */
        0xEE031F10u, /* mcr p15, 0, r1, c3, c0, 0 (DACR) */
        0xEE112F10u, /* mrc p15, 0, r2, c1, c0, 0 (SCTLR) */
        0xE3822001u, /* orr r2, r2, #1 (MMU enable) */
        0xEE012F10u, /* mcr p15, 0, r2, c1, c0, 0 (SCTLR) */
        0xE5836040u, /* str r6, [r3, #0x40] ; write 0x00000000 to VA 0xD3000040 (PA 0x1_01000040) */
        0xE5837044u, /* str r7, [r3, #0x44] ; write 0xCAFEBABE to VA 0xD3000044 (PA 0x1_01000044) */
        0xE5938044u, /* ldr r8, [r3, #0x44] ; read back VA 0xD3000044 -> 0xCAFEBABE */
        0xE5849040u, /* str r9, [r4, #0x40] ; write 0xA1B2C3D4 to VA 0xD4000040 (PA 0x10_01000040) */
        0xE594A040u, /* ldr r10, [r4, #0x40] ; read back VA 0xD4000040 -> 0xA1B2C3D4 */
        0xE320F003u, /* wfi */
        0xE595B040u, /* ldr r11, [r5, #0x40] ; read unmapped PA 0x1_50000040 -> MUST DABT! */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, code_base, prog, sizeof(prog)) == 0, "write supersection prog");

    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_reg(eng, 0, 0, l1_base);
    fuji_dyn_set_reg(eng, 0, 1, 0x55555555u);
    fuji_dyn_set_reg(eng, 0, 3, 0xD3000000u);
    fuji_dyn_set_reg(eng, 0, 4, 0xD4000000u);
    fuji_dyn_set_reg(eng, 0, 5, 0xD5000000u);
    fuji_dyn_set_reg(eng, 0, 6, 0x00000000u);
    fuji_dyn_set_reg(eng, 0, 7, 0xCAFEBABEu);
    fuji_dyn_set_reg(eng, 0, 9, 0xA1B2C3D4u);
    fuji_dyn_set_reg(eng, 0, 15, code_base);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0, 20000ull, 0, 0, &res) == 0, "run supersection test");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "supersection expected WFI");
    CHECK(fuji_dyn_get_reg(eng, 0, 8) == 0xCAFEBABEu, "VA 0xD3000044 readback mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0, 10) == 0xA1B2C3D4u, "VA 0xD4000040 readback mismatch");

    /* CRITICAL CHECK: low 32-bit PA 0x01000040 MUST be untouched! */
    CHECK(read_u32(eng, 0x01000040u) == low_sentinel, "CRITICAL: high-PA Supersection write aliased low 32-bit RAM!");

    uint32_t hi_word = 0u, ext_word = 0u;
    CHECK(fuji_dyn_mem_read64(eng, high_pa_bank1 + 0x44u, &hi_word, 4u) == 0 && hi_word == 0xCAFEBABEu,
          "mem_read64 PA 0x1_01000044 mismatch");
    CHECK(fuji_dyn_mem_read64(eng, high_pa_ext36 + 0x40u, &ext_word, 4u) == 0 && ext_word == 0xA1B2C3D4u,
          "mem_read64 PA 0x10_01000040 mismatch");

    uint64_t pa64 = 0ull;
    CHECK(fuji_dyn_translate64(eng, 0, 0xD3000044u, FUJI_DYN_PERM_READ, &pa64) == 0 && pa64 == (high_pa_bank1 + 0x44u),
          "translate64 0xD3000044 mismatch");
    CHECK(fuji_dyn_translate64(eng, 0, 0xD4000040u, FUJI_DYN_PERM_READ, &pa64) == 0 && pa64 == (high_pa_ext36 + 0x40u),
          "translate64 0xD4000040 mismatch");

    /* Resume at ldr r11, [r5, #0x40] (unmapped high-PA 0x1_50000040) -> MUST refuse with DABT! */
    fuji_dyn_set_reg(eng, 0, 15, code_base + 11u * 4u);
    CHECK(fuji_dyn_run_fast(eng, 0, 10000ull, 0, 0, &res) == 0, "run unmapped high-PA check");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && res.fault_addr == 0xD5000040u,
          "unmapped high-PA Supersection must fault with DABT");

    CHECK(fuji_dyn_unmap_ram64(eng, high_pa_bank1, region_size) == 0, "unmap high 0x1_01000000");
    CHECK(fuji_dyn_unmap_ram64(eng, high_pa_ext36, region_size) == 0, "unmap high 0x10_01000000");
    CHECK(fuji_dyn_unmap_ram(eng, static_cast<uint32_t>(low_ram_base), region_size) == 0, "unmap low 0x01000000");
    std::printf("  [PASS] 15. ARMv7-A 40-bit Supersection PA[39:32] isolation & strict refusal (BUG-V3-7-1)!\n");
}

static void test_smp_mt_exclusive_counter_4core(FujiDynEngine* eng) {
    /* 4 cores concurrently execute LDREX/ADD/STREX loop 50,000 times each on shared counter @ 0x00120000.
     * Expected final counter == 200,000 with zero lost updates. */
    const uint32_t code_base = 0x00074000u;
    const uint32_t counter_pa = 0x00120000u;
    const uint32_t iters_per_core = 50000u;
    write_u32(eng, counter_pa, 0u);

    const uint32_t code[] = {
        /* r0 = counter_pa, r1 = iters_per_core */
        /* retry: */
        0xE1902F9Fu, /* ldrex r2, [r0] */
        0xE2822001u, /* add   r2, r2, #1 */
        0xE1803F92u, /* strex r3, r2, [r0] */
        0xE3530000u, /* cmp   r3, #0 */
        0x1AFFFFFAu, /* bne   retry (-24 -> +0) */
        0xE2511001u, /* subs  r1, r1, #1 */
        0x1AFFFFF8u, /* bne   retry (-32 -> +0) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, code_base, code, sizeof(code)) == 0, "write mt exclusive code");
    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_vtick_divider(eng, 1u);
    fuji_dyn_set_smp_host_threads(eng, 1u);
    CHECK(fuji_dyn_get_smp_host_threads(eng) == 1u, "smp_host_threads getter != 1");

    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_reg(eng, c, 0, counter_pa);
        fuji_dyn_set_reg(eng, c, 1, iters_per_core);
        fuji_dyn_set_reg(eng, c, 15, code_base);
    }

    uint32_t runnable = 0xFu;
    uint32_t wfi_mask = 0u;
    uint64_t vtick = 0u;
    uint64_t core_exec[4]{};
    uint32_t guard = 0u;
    while (runnable != 0u && guard < 2000u) {
        ++guard;
        FujiDynClusterRequest req{};
        req.runnable_mask = runnable;
        req.wfe_waiting_mask = (wfi_mask << 4);
        req.quantum = 2048u;
        req.max_total_ticks = 2000000u;
        req.start_vtick = vtick;
        FujiDynClusterResult res{};
        CHECK(fuji_dyn_run_cluster_fast(eng, &req, &res) == 0, "mt exclusive run_cluster_fast");
        vtick = res.virtual_tick;
        for (uint32_t c = 0u; c < 4u; ++c) core_exec[c] += res.core_executed[c];
        wfi_mask |= res.wfi_entered_mask;
        runnable &= ~res.wfi_entered_mask;
        CHECK(res.stop_reason == FUJI_DYN_STOP_QUANTUM || res.stop_reason == FUJI_DYN_STOP_ALL_WAITING,
              "unexpected stop_reason in mt exclusive test");
    }

    const uint32_t final_val = read_u32(eng, counter_pa);
    CHECK(runnable == 0u, "mt exclusive test did not finish all 4 cores");
    CHECK(final_val == 4u * iters_per_core, "mt LDREX/STREX counter lost updates!");
    for (uint32_t c = 0u; c < 4u; ++c) {
        CHECK(core_exec[c] > 0u, "core did not execute in mt exclusive test");
    }
    fuji_dyn_set_smp_host_threads(eng, 0u);
    CHECK(fuji_dyn_get_smp_host_threads(eng) == 0u, "smp_host_threads disable failed");
    std::printf("  [PASS] 16. SMP-MT 4-core concurrent LDREX/STREX atomic counter (%u == %u, 0 lost updates)\n",
                final_val, 4u * iters_per_core);
}

static void test_smp_mt_sgir_wfi_and_sev_wfe_stress(FujiDynEngine* eng) {
    /* Part A: 4-core GICD_SGIR + WFI ping-pong ring (5,000 total hops across Cores 0->1->2->3->0) */
    const uint32_t gicd_base = 0xFFFF1000u;
    const uint32_t gicc_base = 0xFFFF2000u;
    fuji_dyn_map_mmio(eng, gicd_base, 0x1000u);
    fuji_dyn_map_mmio(eng, gicc_base, 0x1000u);

    FujiDynGicShadow gic{};
    gic.active = 1u;
    gic.core_count = 4u;
    gic.dist_ctrl = 1u;
    for (uint32_t c = 0u; c < 4u; ++c) {
        gic.cores[c].cpu_ctrl = 1u;
        gic.cores[c].pmr = 0xF0u;
        gic.cores[c].bpr = 0u;
        gic.cores[c].local_enabled = 0xFFFFu; /* SGIs 0..15 enabled */
        for (uint32_t i = 0u; i < 32u; ++i) gic.cores[c].local_priority[i] = 0x40u;
    }
    fuji_dyn_set_gic_shadow_ptr(eng, gicd_base, gicc_base, &gic);
    fuji_dyn_set_smp_host_threads(eng, 1u);

    const uint32_t sgi_code_base = 0x00075000u;
    const uint32_t hops_pa = 0x00120100u;
    const uint32_t rounds_per_core = 1250u; /* 4 * 1250 = 5,000 hops */
    write_u32(eng, hops_pa, 0u);

    /* Each core runs with IRQ masked (CPSR.I = 1) so WFI wakes on pending SGI without taking vector:
     *   r0 = GICC_BASE, r1 = GICD_BASE, r2 = target_sgir_val, r3 = hops_pa, r4 = rounds_left, r5 = is_starter
     *   if (is_starter != 0) goto send_first;
     * loop:
     *   wfi
     *   ldr r6, [r0, #0x0C]  ; GICC_IAR
     *   str r6, [r0, #0x10]  ; GICC_EOIR
     *   ldr r7, [r3]         ; increment hops (only 1 core active in ring at a time!)
     *   add r7, r7, #1
     *   str r7, [r3]
     * send_first:
     *   subs r4, r4, #1
     *   strpl r2, [r1, #0xF00] ; GICD_SGIR -> wake next core (if r4 >= 0 before last send? wait send when >= 0)
     * Let's make the count exact: each core receives `rounds_per_core` SGIs and sends `rounds_per_core` SGIs:
     *   Core 0 starts with starter=1: sends SGI #1 to Core 1, then loops rounds_per_core times:
     *     WFI -> ack IAR/EOIR -> hops++ -> if (--rem > 0) send SGI to next!
     *   Cores 1..3 start with starter=0: loop rounds_per_core times:
     *     WFI -> ack IAR/EOIR -> hops++ -> send SGI to next -> --rem > 0
     *   Total hops = 4 * 1250 = 5,000!
     */
    const uint32_t sgi_prog[] = {
        /* 0x00 */ 0xE3550000u, /* cmp r5, #0 */
        /* 0x04 */ 0x15812F00u, /* strne r2, [r1, #0xF00] ; Core 0 kicks off Core 1 */
        /* loop (0x08): */
        /* 0x08 */ 0xE320F003u, /* wfi */
        /* 0x0C */ 0xE590600Cu, /* ldr r6, [r0, #0x0C] ; GICC_IAR */
        /* 0x10 */ 0xE5806010u, /* str r6, [r0, #0x10] ; GICC_EOIR */
        /* 0x14 */ 0xE5937000u, /* ldr r7, [r3] */
        /* 0x18 */ 0xE2877001u, /* add r7, r7, #1 */
        /* 0x1C */ 0xE5837000u, /* str r7, [r3] */
        /* 0x20 */ 0xE2544001u, /* subs r4, r4, #1 */
        /* 0x24 */ 0x03550000u, /* cmpeq r5, #0 ; if rem==0 && starter==1, skip final send */
        /* 0x28 */ 0x15812F00u, /* strne r2, [r1, #0xF00] ; send SGI unless (rem==0 && starter==1) */
        /* Wait: if rem > 0, Z=0 so cmpeq doesn't run, Z stays 0 -> strne runs!
         * If rem == 0 && starter == 0: cmpeq sets Z=1! Oops, we want Core 1..3 to send on rem==0!
         * Fix: use r8 = total_sends_left (Core 0: rounds-1 after kickoff, Cores 1..3: rounds)! */
        0xE320F003u,
    };
    (void)sgi_prog;
    const uint32_t sgi_prog_exact[] = {
        /* r0=GICC_BASE, r1=GICD_BASE, r2=sgir_val, r3=hops_pa, r4=recv_left, r5=send_left, r8=kickoff */
        /* 0x00 */ 0xE3580000u, /* cmp r8, #0 */
        /* 0x04 */ 0x15812F00u, /* strne r2, [r1, #0xF00] */
        /* loop (0x08): */
        /* 0x08 */ 0xE320F003u, /* wfi */
        /* 0x0C */ 0xE590600Cu, /* ldr r6, [r0, #0x0C] ; GICC_IAR */
        /* 0x10 */ 0xE5806010u, /* str r6, [r0, #0x10] ; GICC_EOIR */
        /* 0x14 */ 0xE5937000u, /* ldr r7, [r3] */
        /* 0x18 */ 0xE2877001u, /* add r7, r7, #1 */
        /* 0x1C */ 0xE5837000u, /* str r7, [r3] */
        /* 0x20 */ 0xE3550000u, /* cmp r5, #0 */
        /* 0x24 */ 0x12455001u, /* subne r5, r5, #1 */
        /* 0x28 */ 0x15812F00u, /* strne r2, [r1, #0xF00] */
        /* 0x2C */ 0xE2544001u, /* subs r4, r4, #1 */
        /* 0x30 */ 0x1AFFFFF4u, /* bne loop (-48 -> 0x08) */
        /* 0x34 */ 0xE320F003u, /* wfi (done) */
    };
    CHECK(fuji_dyn_mem_write(eng, sgi_code_base, sgi_prog_exact, sizeof(sgi_prog_exact)) == 0, "write sgi prog");
    fuji_dyn_clear_cache(eng);

    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        const uint32_t next_c = (c + 1u) & 3u;
        const uint32_t sgir_val = ((1u << next_c) << 16) | 1u; /* SGI #1 to next core */
        fuji_dyn_set_reg(eng, c, 0, gicc_base);
        fuji_dyn_set_reg(eng, c, 1, gicd_base);
        fuji_dyn_set_reg(eng, c, 2, sgir_val);
        fuji_dyn_set_reg(eng, c, 3, hops_pa);
        fuji_dyn_set_reg(eng, c, 4, rounds_per_core);
        fuji_dyn_set_reg(eng, c, 5, (c == 0u) ? (rounds_per_core - 1u) : rounds_per_core);
        fuji_dyn_set_reg(eng, c, 8, (c == 0u) ? 1u : 0u);
        fuji_dyn_set_reg(eng, c, 15, sgi_code_base);
    }

    uint32_t runnable = 0xFu;
    uint32_t wfi_mask = 0u;
    uint64_t vtick = 0u;
    uint32_t guard = 0u;
    while (runnable != 0u && guard < 20000u) {
        ++guard;
        FujiDynClusterRequest req{};
        req.runnable_mask = runnable;
        req.wfe_waiting_mask = (wfi_mask << 4);
        req.quantum = 512u;
        req.max_total_ticks = 500000u;
        req.start_vtick = vtick;
        FujiDynClusterResult res{};
        CHECK(fuji_dyn_run_cluster_fast(eng, &req, &res) == 0, "mt sgi run_cluster_fast");
        vtick = res.virtual_tick;
        wfi_mask = (wfi_mask | res.wfi_entered_mask) & ~res.wfi_woken_mask;
        runnable = (runnable & ~res.wfi_entered_mask) | res.wfi_woken_mask;
        if (res.stop_reason == FUJI_DYN_STOP_ALL_WAITING) break;
        CHECK(res.stop_reason == FUJI_DYN_STOP_QUANTUM || res.stop_reason == FUJI_DYN_STOP_MMIO_HALT,
              "unexpected stop_reason in mt SGI ring test");
    }
    const uint32_t total_hops = read_u32(eng, hops_pa);
    CHECK(total_hops == 4u * rounds_per_core, "mt GICD_SGIR+WFI ring missed wakeups!");
    fuji_dyn_clear_gic_shadow(eng);

    /* Part B: 4-core SEV/WFE spinlock contention (4 * 1,500 = 6,000 critical sections) */
    const uint32_t wfe_code_base = 0x00075400u;
    const uint32_t lock_pa = 0x00120200u;
    const uint32_t shared_pa = 0x00120204u;
    const uint32_t cs_per_core = 1500u;
    write_u32(eng, lock_pa, 0u);
    write_u32(eng, shared_pa, 0u);

    const uint32_t spinlock_prog[] = {
        /* r0 = lock_pa, r1 = shared_pa, r2 = cs_per_core, r6 = 1, r7 = 0 */
        /* lock_loop (0x00): */
        /* 0x00 */ 0xE1903F9Fu, /* ldrex r3, [r0] */
        /* 0x04 */ 0xE3530000u, /* cmp r3, #0 */
        /* 0x08 */ 0x0A000001u, /* beq try_lock (+12 -> 0x14) */
        /* 0x0C */ 0xE320F002u, /* wfe */
        /* 0x10 */ 0xEAFFFFFAu, /* b lock_loop (-24 -> 0x00) */
        /* try_lock (0x14): */
        /* 0x14 */ 0xE1804F96u, /* strex r4, r6, [r0] */
        /* 0x18 */ 0xE3540000u, /* cmp r4, #0 */
        /* 0x1C */ 0x1AFFFFF7u, /* bne lock_loop (-36 -> 0x00) */
        /* 0x20 */ 0xF57FF05Fu, /* dmb sy */
        /* Critical section (non-atomic RMW on shared_pa): */
        /* 0x24 */ 0xE5915000u, /* ldr r5, [r1] */
        /* 0x28 */ 0xE2855001u, /* add r5, r5, #1 */
        /* 0x2C */ 0xE5815000u, /* str r5, [r1] */
        /* 0x30 */ 0xF57FF05Fu, /* dmb sy */
        /* Unlock + SEV: */
        /* 0x34 */ 0xE5807000u, /* str r7, [r0] */
        /* 0x38 */ 0xF57FF04Fu, /* dsb sy */
        /* 0x3C */ 0xE320F004u, /* sev */
        /* 0x40 */ 0xE2522001u, /* subs r2, r2, #1 */
        /* 0x44 */ 0x1AFFFFEDu, /* bne lock_loop (-76 -> 0x00) */
        /* 0x48 */ 0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, wfe_code_base, spinlock_prog, sizeof(spinlock_prog)) == 0, "write spinlock prog");
    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_wfe_event_mask(eng, 0u);

    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_reg(eng, c, 0, lock_pa);
        fuji_dyn_set_reg(eng, c, 1, shared_pa);
        fuji_dyn_set_reg(eng, c, 2, cs_per_core);
        fuji_dyn_set_reg(eng, c, 6, 1u);
        fuji_dyn_set_reg(eng, c, 7, 0u);
        fuji_dyn_set_reg(eng, c, 15, wfe_code_base);
    }

    runnable = 0xFu;
    wfi_mask = 0u;
    uint32_t wfe_mask = 0u;
    guard = 0u;
    while (runnable != 0u && guard < 10000u) {
        ++guard;
        FujiDynClusterRequest req{};
        req.runnable_mask = runnable;
        req.wfe_waiting_mask = (wfi_mask << 4) | (wfe_mask & 0xFu);
        req.quantum = 512u;
        req.max_total_ticks = 500000u;
        req.start_vtick = vtick;
        FujiDynClusterResult res{};
        CHECK(fuji_dyn_run_cluster_fast(eng, &req, &res) == 0, "mt spinlock run_cluster_fast");
        vtick = res.virtual_tick;
        wfi_mask |= res.wfi_entered_mask;
        wfe_mask |= res.wfe_entered_mask;
        runnable &= ~(res.wfi_entered_mask | res.wfe_entered_mask);
        if (res.sev_mask != 0u) {
            uint32_t woken = wfe_mask;
            wfe_mask &= ~woken;
            runnable |= woken;
        }
        if (res.stop_reason == FUJI_DYN_STOP_ALL_WAITING) break;
    }

    const uint32_t final_shared = read_u32(eng, shared_pa);
    CHECK(runnable == 0u && wfe_mask == 0u, "mt SEV/WFE spinlock deadlocked!");
    CHECK(final_shared == 4u * cs_per_core, "mt SEV/WFE spinlock mutual exclusion violated!");
    fuji_dyn_set_smp_host_threads(eng, 0u);
    std::printf("  [PASS] 17. SMP-MT 4-core GICD_SGIR+WFI (%u hops) & SEV/WFE spinlock (%u CS, 0 deadlocks)\n",
                total_hops, final_shared);
}

static void test_smp_mt_cross_core_tlbi_iciallu_smc(FujiDynEngine* eng) {
    /* 4 cores with MMU enabled: Core 0 patches code @ 0x00140000 across 32 rounds, executes
     * ICIALLUIS + TLBIALLIS, publishes generation; Cores 1..3 call patched code and verify return == gen. */
    const uint32_t l1_base = 0x00080000u;
    std::vector<uint8_t> zeros(0x4000, 0);
    CHECK(fuji_dyn_mem_write(eng, l1_base, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero l1 smc");
    for (uint32_t s = 0u; s < 4u; ++s) {
        write_u32(eng, l1_base + (s << 2), (s << 20) | (3u << 10) | 2u);
    }

    const uint32_t target_fn_pa = 0x00140000u;
    const uint32_t gen_pa = 0x00120300u;
    const uint32_t ack_pa = 0x00120304u; /* ack[1..3] at +4, +8, +12 */
    const uint32_t err_pa = 0x00120320u;
    const uint32_t rounds = 32u;

    /* Initial target_fn: mov r0, #0; bx lr */
    write_u32(eng, target_fn_pa, 0xE3A00000u);
    write_u32(eng, target_fn_pa + 4u, 0xE12FFF1Eu);
    write_u32(eng, gen_pa, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) write_u32(eng, ack_pa + c * 4u, 0u);
    write_u32(eng, err_pa, 0u);

    /* Core 0 writer program:
     * r0=l1_base, r1=0x55555555, r3=target_fn_pa, r4=gen_pa, r5=ack_pa, r6=rounds
     * Enable MMU, then for gen = 1..rounds:
     *   patch [r3] = 0xE3A00000 | gen (mov r0, #gen)
     *   DSB; ICIALLUIS; TLBIALLIS; DSB; ISB
     *   [r4] = gen
     *   wait until ack[1]==gen && ack[2]==gen && ack[3]==gen
     * wfi */
    const uint32_t c0_code_base = 0x00076000u;
    const uint32_t c0_prog[] = {
        /* 0x00 */ 0xEE020F10u, /* mcr p15, 0, r0, c2, c0, 0 (TTBR0) */
        /* 0x04 */ 0xEE031F10u, /* mcr p15, 0, r1, c3, c0, 0 (DACR) */
        /* 0x08 */ 0xEE112F10u, /* mrc p15, 0, r2, c1, c0, 0 (SCTLR) */
        /* 0x0C */ 0xE3822001u, /* orr r2, r2, #1 */
        /* 0x10 */ 0xEE012F10u, /* mcr p15, 0, r2, c1, c0, 0 (SCTLR) */
        /* 0x14 */ 0xE3A07001u, /* mov r7, #1 ; gen = 1 */
        /* 0x18 */ 0xE3A084E3u, /* mov r8, #0xE3000000 */
        /* 0x1C */ 0xE38888A0u, /* orr r8, r8, #0x00A00000 ; mov r0, #0 template */
        /* round_loop (0x20): */
        /* 0x20 */ 0xE1889007u, /* orr r9, r8, r7 ; mov r0, #gen */
        /* 0x24 */ 0xE5839000u, /* str r9, [r3] ; patch target_fn */
        /* 0x28 */ 0xF57FF04Fu, /* dsb sy */
        /* 0x2C */ 0xEE070F11u, /* mcr p15, 0, r0, c7, c1, 0 (ICIALLUIS) */
        /* 0x30 */ 0xEE080F13u, /* mcr p15, 0, r0, c8, c3, 0 (TLBIALLIS) */
        /* 0x34 */ 0xF57FF04Fu, /* dsb sy */
        /* 0x38 */ 0xF57FF06Fu, /* isb sy */
        /* 0x3C */ 0xE5847000u, /* str r7, [r4] ; publish gen */
        /* wait_acks (0x40): */
        /* 0x40 */ 0xE595A004u, /* ldr r10, [r5, #4] */
        /* 0x44 */ 0xE15A0007u, /* cmp r10, r7 */
        /* 0x48 */ 0x1AFFFFFCu, /* bne wait_acks (-16 -> 0x40) */
        /* 0x4C */ 0xE595A008u, /* ldr r10, [r5, #8] */
        /* 0x50 */ 0xE15A0007u, /* cmp r10, r7 */
        /* 0x54 */ 0x1AFFFFF9u, /* bne wait_acks (-28 -> 0x40) */
        /* 0x58 */ 0xE595A00Cu, /* ldr r10, [r5, #12] */
        /* 0x5C */ 0xE15A0007u, /* cmp r10, r7 */
        /* 0x60 */ 0x1AFFFFF6u, /* bne wait_acks (-40 -> 0x40) */
        /* 0x64 */ 0xE2877001u, /* add r7, r7, #1 */
        /* 0x68 */ 0xE1570006u, /* cmp r7, r6 */
        /* 0x6C */ 0xDAFFFFEBu, /* ble round_loop (-84 -> 0x20) */
        /* 0x70 */ 0xE320F003u, /* wfi */
    };

    /* Cores 1..3 reader program:
     * r0=l1_base, r1=0x55555555, r3=target_fn_pa, r4=gen_pa, r5=my_ack_pa, r6=rounds, r11=err_pa */
    const uint32_t cx_code_base = 0x00076400u;
    const uint32_t cx_prog[] = {
        /* 0x00 */ 0xEE020F10u, /* mcr p15, 0, r0, c2, c0, 0 (TTBR0) */
        /* 0x04 */ 0xEE031F10u, /* mcr p15, 0, r1, c3, c0, 0 (DACR) */
        /* 0x08 */ 0xEE112F10u, /* mrc p15, 0, r2, c1, c0, 0 (SCTLR) */
        /* 0x0C */ 0xE3822001u, /* orr r2, r2, #1 */
        /* 0x10 */ 0xEE012F10u, /* mcr p15, 0, r2, c1, c0, 0 (SCTLR) */
        /* 0x14 */ 0xE3A07001u, /* mov r7, #1 ; expected gen */
        /* wait_gen (0x18): */
        /* 0x18 */ 0xE5948000u, /* ldr r8, [r4] */
        /* 0x1C */ 0xE1580007u, /* cmp r8, r7 */
        /* 0x20 */ 0xBAFFFFFCu, /* blt wait_gen (-16 -> 0x18) */
        /* 0x24 */ 0xF57FF06Fu, /* isb sy */
        /* 0x28 */ 0xE12FFF33u, /* blx r3 ; call target_fn -> r0 */
        /* 0x2C */ 0xE1500007u, /* cmp r0, r7 */
        /* 0x30 */ 0x158B0000u, /* strne r0, [r11] ; record mismatch! */
        /* 0x34 */ 0x158B7004u, /* strne r7, [r11, #4] ; record expected gen! */
        /* 0x38 */ 0xF57FF04Fu, /* dsb sy */
        /* 0x3C */ 0xE5857000u, /* str r7, [r5] ; ack[core] = gen */
        /* 0x40 */ 0xE2877001u, /* add r7, r7, #1 */
        /* 0x44 */ 0xE1570006u, /* cmp r7, r6 */
        /* 0x48 */ 0xDAFFFFF2u, /* ble wait_gen (-56 -> 0x18) */
        /* 0x4C */ 0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, c0_code_base, c0_prog, sizeof(c0_prog)) == 0, "write c0 smc prog");
    CHECK(fuji_dyn_mem_write(eng, cx_code_base, cx_prog, sizeof(cx_prog)) == 0, "write cx smc prog");
    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_smp_host_threads(eng, 1u);

    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_reg(eng, c, 0, l1_base);
        fuji_dyn_set_reg(eng, c, 1, 0x55555555u);
        fuji_dyn_set_reg(eng, c, 3, target_fn_pa);
        fuji_dyn_set_reg(eng, c, 4, gen_pa);
        fuji_dyn_set_reg(eng, c, 5, (c == 0u) ? ack_pa : (ack_pa + c * 4u));
        fuji_dyn_set_reg(eng, c, 6, rounds);
        fuji_dyn_set_reg(eng, c, 11, err_pa);
        fuji_dyn_set_reg(eng, c, 15, (c == 0u) ? c0_code_base : cx_code_base);
    }

    uint32_t runnable = 0xFu;
    uint32_t wfi_mask = 0u;
    uint64_t vtick = 0u;
    uint32_t guard = 0u;
    while (runnable != 0u && guard < 10000u) {
        ++guard;
        FujiDynClusterRequest req{};
        req.runnable_mask = runnable;
        req.wfe_waiting_mask = (wfi_mask << 4);
        req.quantum = 256u;
        req.max_total_ticks = 500000u;
        req.start_vtick = vtick;
        FujiDynClusterResult res{};
        CHECK(fuji_dyn_run_cluster_fast(eng, &req, &res) == 0, "mt smc run_cluster_fast");
        vtick = res.virtual_tick;
        wfi_mask |= res.wfi_entered_mask;
        runnable &= ~res.wfi_entered_mask;
        if (res.stop_reason == FUJI_DYN_STOP_ALL_WAITING) break;
        CHECK(res.stop_reason == FUJI_DYN_STOP_QUANTUM, "unexpected stop_reason in mt SMC test");
    }

    CHECK(runnable == 0u, "mt SMC/TLBIALLIS test did not finish all 4 cores");
    CHECK(read_u32(eng, err_pa) == 0u, "mt SMC/ICIALLUIS stale JIT code executed on secondary core!");
    CHECK(read_u32(eng, gen_pa) == rounds, "mt SMC gen mismatch");
    fuji_dyn_set_smp_host_threads(eng, 0u);
    std::printf("  [PASS] 18. SMP-MT 4-core cross-core ICIALLUIS + TLBIALLIS + SMC coherency (%u rounds, 0 stale fetches)\n",
                rounds);
}

static void test_smp_mt_mmio_owner_thread_and_timer_irq_interleaving(FujiDynEngine* eng, TestMmioState* orig_mmio) {
    struct MtMmioVerify {
        std::thread::id owner_tid;
        std::atomic<uint32_t> in_cb{0u};
        std::atomic<uint32_t> wrong_thread{0u};
        std::atomic<uint32_t> reentrant{0u};
        uint32_t reads = 0u;
        uint32_t writes = 0u;
        uint32_t reg_vals[4]{};
    };
    MtMmioVerify mv{};
    mv.owner_tid = std::this_thread::get_id();

    auto mt_read = [](void* user, uint32_t pa, uint32_t sz) -> uint64_t {
        auto* m = static_cast<MtMmioVerify*>(user);
        if (std::this_thread::get_id() != m->owner_tid) m->wrong_thread.fetch_add(1u);
        if (m->in_cb.exchange(1u) != 0u) m->reentrant.fetch_add(1u);
        (void)sz;
        m->reads++;
        uint32_t slot = ((pa - 0x40001000u) >> 2) & 3u;
        uint32_t val = m->reg_vals[slot];
        m->in_cb.store(0u);
        return val;
    };
    auto mt_write = [](void* user, uint32_t pa, uint32_t sz, uint64_t val) {
        auto* m = static_cast<MtMmioVerify*>(user);
        if (std::this_thread::get_id() != m->owner_tid) m->wrong_thread.fetch_add(1u);
        if (m->in_cb.exchange(1u) != 0u) m->reentrant.fetch_add(1u);
        (void)sz;
        m->writes++;
        uint32_t slot = ((pa - 0x40001000u) >> 2) & 3u;
        m->reg_vals[slot] = static_cast<uint32_t>(val);
        m->in_cb.store(0u);
    };

    fuji_dyn_set_mmio_callbacks(eng, mt_read, mt_write, &mv);
    fuji_dyn_set_smp_host_threads(eng, 1u);

    /* Configure inline GIC + Timer IRQ firing every 1000 vticks to Core 0 (IRQ #40) */
    const uint32_t gicd_base = 0xFFFF1000u;
    const uint32_t gicc_base = 0xFFFF2000u;
    const uint32_t timer_base = 0xFFF3C000u;
    fuji_dyn_map_mmio(eng, gicd_base, 0x1000u);
    fuji_dyn_map_mmio(eng, gicc_base, 0x1000u);
    fuji_dyn_map_mmio(eng, timer_base, 0x1000u);

    FujiDynGicShadow gic{};
    gic.active = 1u;
    gic.core_count = 4u;
    gic.dist_ctrl = 1u;
    const uint32_t irq = 40u;
    gic.shared_enabled[irq >> 6] |= (1ull << (irq & 63u));
    gic.shared_edge[irq >> 6] |= (1ull << (irq & 63u));
    gic.shared_priority[irq - 32u] = 0x20u;
    gic.shared_targets[irq - 32u] = 0x1u; /* Core 0 */
    gic.target_core_bits[0][irq >> 6] |= (1ull << (irq & 63u));
    for (uint32_t c = 0u; c < 4u; ++c) {
        gic.cores[c].cpu_ctrl = 1u;
        gic.cores[c].pmr = 0xF0u;
    }

    FujiDynTimerShadow tsh{};
    tsh.active = 1u;
    tsh.channels[0].enabled = 1u;
    tsh.channels[0].has_deadline = 1u;
    tsh.channels[0].reload = 999u;
    tsh.channels[0].deadline = 1000u;

    FujiDynTimerIrqShadow tis{};
    tis.active = 1u;
    tis.next_other_deadline = 0xFFFFFFFFFFFFFFFFull;
    for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) tis.irq_routes[i] = -1;
    tis.irq_routes[0] = static_cast<int32_t>(irq);

    fuji_dyn_set_gic_shadow_ptr(eng, gicd_base, gicc_base, &gic);
    fuji_dyn_set_timer_shadow_ptr(eng, timer_base, &tsh);
    fuji_dyn_set_timer_irq_shadow_ptr(eng, &tsh, &tis);

    /* IRQ vector at VBAR=0x00077000 (+0x18): ack GICC_IAR, write GICC_EOIR, inc [0x00120400], subs pc, lr, #4 */
    const uint32_t vbar = 0x00077000u;
    const uint32_t irq_cnt_pa = 0x00120400u;
    write_u32(eng, irq_cnt_pa, 0u);
    write_u32(eng, vbar + 0x18u, 0xEA000008u); /* b +0x40 (vbar + 0x40) */
    const uint32_t irq_handler[] = {
        /* vbar + 0x40 */
        0xE92D000Fu, /* push {r0-r3} */
        0xE59F001Cu, /* ldr r0, [pc, #28] ; gicc_base */
        0xE590100Cu, /* ldr r1, [r0, #0x0C] ; GICC_IAR */
        0xE5801010u, /* str r1, [r0, #0x10] ; GICC_EOIR */
        0xE59F2014u, /* ldr r2, [pc, #20] ; irq_cnt_pa */
        0xE5923000u, /* ldr r3, [r2] */
        0xE2833001u, /* add r3, r3, #1 */
        0xE5823000u, /* str r3, [r2] */
        0xE8BD000Fu, /* pop {r0-r3} */
        0xE25EF004u, /* subs pc, lr, #4 */
        gicc_base,
        irq_cnt_pa,
    };
    CHECK(fuji_dyn_mem_write(eng, vbar + 0x40u, irq_handler, sizeof(irq_handler)) == 0, "write irq handler");

    /* Each core performs 1,000 MMIO write + 1,000 MMIO read = 2,000 upcalls (8,000 total across 4 cores) */
    const uint32_t mmio_code_base = 0x00077400u;
    const uint32_t ops_per_core = 1000u;
    const uint32_t mmio_prog[] = {
        /* r0 = my_mmio_addr (0x40001000 + core*4), r1 = ops_per_core, r2 = core_tag, r3 = mismatch_count */
        /* loop (0x00): */
        /* 0x00 */ 0xE0824001u, /* add r4, r2, r1 */
        /* 0x04 */ 0xE5804000u, /* str r4, [r0] */
        /* 0x08 */ 0xE5905000u, /* ldr r5, [r0] */
        /* 0x0C */ 0xE1550004u, /* cmp r5, r4 */
        /* 0x10 */ 0x12833001u, /* addne r3, r3, #1 */
        /* 0x14 */ 0xE2511001u, /* subs r1, r1, #1 */
        /* 0x18 */ 0x1AFFFFF8u, /* bne loop (-32 -> 0x00) */
        /* 0x1C */ 0xE320F003u, /* wfi */
        /* 0x20 */ 0xEAFFFFFDu, /* b -4 -> re-enter wfi if woken by Timer IRQ */
    };
    CHECK(fuji_dyn_mem_write(eng, mmio_code_base, mmio_prog, sizeof(mmio_prog)) == 0, "write mt mmio prog");
    fuji_dyn_clear_cache(eng);

    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cp15(eng, c, 0, 12, 0, 0, vbar);
        fuji_dyn_set_banked_reg(eng, c, FUJI_DYN_MODE_IRQ, 13, 0x00130000u + c * 0x1000u);
        fuji_dyn_set_reg(eng, c, 0, 0x40001000u + c * 4u);
        fuji_dyn_set_reg(eng, c, 1, ops_per_core);
        fuji_dyn_set_reg(eng, c, 2, (c + 1u) << 16);
        fuji_dyn_set_reg(eng, c, 3, 0u);
        fuji_dyn_set_reg(eng, c, 15, mmio_code_base);
        if (c == 0u) {
            fuji_dyn_set_cpsr(eng, c, FUJI_DYN_MODE_SVC | 0x40u); /* IRQ unmasked on Core 0! */
        }
    }

    uint32_t runnable = 0xFu;
    uint32_t wfi_mask = 0u;
    uint64_t vtick = 0u;
    uint32_t irqs_delivered = 0u;
    uint32_t guard = 0u;
    while (runnable != 0u && guard < 10000u) {
        ++guard;
        FujiDynClusterRequest req{};
        req.runnable_mask = runnable;
        req.wfe_waiting_mask = (wfi_mask << 4);
        req.quantum = 512u;
        req.max_total_ticks = 200000u;
        req.start_vtick = vtick;
        FujiDynClusterResult res{};
        CHECK(fuji_dyn_run_cluster_fast(eng, &req, &res) == 0, "mt mmio run_cluster_fast");
        vtick = res.virtual_tick;
        wfi_mask = (wfi_mask | res.wfi_entered_mask) & ~res.wfi_woken_mask;
        runnable = (runnable & ~res.wfi_entered_mask) | res.wfi_woken_mask;
        if (res.stop_reason == FUJI_DYN_STOP_IRQ) {
            CHECK(fuji_dyn_deliver_irq(eng, res.active_core) == 0, "deliver_irq in mt mmio test");
            ++irqs_delivered;
        } else if (res.stop_reason == FUJI_DYN_STOP_ALL_WAITING) {
            break;
        } else {
            CHECK(res.stop_reason == FUJI_DYN_STOP_QUANTUM || res.stop_reason == FUJI_DYN_STOP_MMIO_HALT,
                  "unexpected stop_reason in mt mmio test");
        }
    }

    CHECK(runnable == 0u, "mt mmio+irq test did not finish all 4 cores");
    CHECK(mv.wrong_thread.load() == 0u, "CRITICAL: MMIO upcall executed off owner thread!");
    CHECK(mv.reentrant.load() == 0u, "CRITICAL: concurrent re-entrant MMIO upcall detected!");
    CHECK(mv.reads == 4u * ops_per_core && mv.writes == 4u * ops_per_core, "mt MMIO read/write count mismatch");
    for (uint32_t c = 0u; c < 4u; ++c) {
        CHECK(fuji_dyn_get_reg(eng, c, 3) == 0u, "mt MMIO readback corruption on core!");
    }
    const uint32_t irq_cnt = read_u32(eng, irq_cnt_pa);
    CHECK(irqs_delivered > 0u && irq_cnt == irqs_delivered, "mt Timer IRQ delivery count mismatch");

    fuji_dyn_clear_timer_irq_shadow(eng);
    fuji_dyn_clear_timer_shadow(eng);
    fuji_dyn_clear_gic_shadow(eng);
    fuji_dyn_set_smp_host_threads(eng, 0u);
    fuji_dyn_set_mmio_callbacks(eng, test_mmio_read, test_mmio_write, orig_mmio);
    std::printf("  [PASS] 19. SMP-MT owner-thread-only MMIO proxy (%uR+%uW, 0 off-thread) + %u Timer IRQs\n",
                mv.reads, mv.writes, irq_cnt);
}

static void test_smp_mt_lifecycle_reset_destroy_stress() {
    const uint32_t code[] = {
        0xE3A00064u, /* mov r0, #100 */
        0xE2500001u, /* subs r0, r0, #1 */
        0x1AFFFFFDu, /* bne -12 */
        0xE320F003u, /* wfi */
    };
    for (uint32_t cycle = 0u; cycle < 20u; ++cycle) {
        FujiDynEngine* e = fuji_dyn_create(4u, 0xFFFF0000u);
        CHECK(e != nullptr, "lifecycle create failed");
        CHECK(fuji_dyn_map_ram(e, 0x00000000u, 2u * 1024u * 1024u, nullptr, FUJI_DYN_PERM_ALL) == 0, "lifecycle map_ram");
        CHECK(fuji_dyn_mem_write(e, 0x00010000u, code, sizeof(code)) == 0, "lifecycle write code");
        fuji_dyn_set_smp_host_threads(e, 1u);
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t c = 0u; c < 4u; ++c) {
                fuji_dyn_reset_core(e, c);
                fuji_dyn_set_reg(e, c, 15, 0x00010000u);
            }
            FujiDynClusterRequest req{};
            req.runnable_mask = 0xFu;
            req.quantum = 256u;
            req.max_total_ticks = 100000u;
            FujiDynClusterResult res{};
            CHECK(fuji_dyn_run_cluster_fast(e, &req, &res) == 0, "lifecycle run");
            CHECK(res.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "lifecycle expected ALL_WAITING");
            for (uint32_t c = 0u; c < 4u; ++c) {
                CHECK(fuji_dyn_get_reg(e, c, 0) == 0u, "lifecycle r0 != 0");
            }
            fuji_dyn_clear_cache(e);
            if (pass == 0u) {
                fuji_dyn_set_smp_host_threads(e, 0u);
                fuji_dyn_set_smp_host_threads(e, 1u);
            }
        }
        fuji_dyn_destroy(e);
    }
    std::printf("  [PASS] 20. SMP-MT rapid create/enable/run/reset/toggle/destroy lifecycle stress (20 cycles, 0 hangs)\n");
}

static void bench_smp_mt_4core_ab(FujiDynEngine* eng) {
    /* Pure ARM32 4-core compute kernel: 4 cores * 2,000,000 iters * 4 insns = 32,000,000 ARM32 insns */
    const uint32_t code_base = 0x00078000u;
    const uint32_t iters = 2000000u;
    const uint32_t code[] = {
        /* r0 = acc, r1 = iters, r2 = step */
        /* loop (0x00): */
        0xE0800002u, /* add r0, r0, r2 */
        0xE0200181u, /* eor r0, r0, r1, lsl #3 */
        0xE2511001u, /* subs r1, r1, #1 */
        0x1AFFFFFBu, /* bne loop (-20 -> 0x00) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, code_base, code, sizeof(code)) == 0, "write ab bench code");
    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_vtick_divider(eng, 1u);

    auto run_mode = [&](uint32_t mt_flag, uint32_t out_r0[4], uint64_t& out_insns) -> double {
        fuji_dyn_set_smp_host_threads(eng, mt_flag);
        for (uint32_t c = 0u; c < 4u; ++c) {
            fuji_dyn_reset_core(eng, c);
            fuji_dyn_set_reg(eng, c, 0, 0x13579BDFu ^ (c * 0x11111111u));
            fuji_dyn_set_reg(eng, c, 1, iters);
            fuji_dyn_set_reg(eng, c, 2, 0x9E3779B9u + c);
            fuji_dyn_set_reg(eng, c, 15, code_base);
        }
        auto t0 = std::chrono::steady_clock::now();
        uint32_t runnable = 0xFu;
        uint32_t wfi_mask = 0u;
        uint64_t vtick = 0u;
        out_insns = 0u;
        while (runnable != 0u) {
            FujiDynClusterRequest req{};
            req.runnable_mask = runnable;
            req.wfe_waiting_mask = (wfi_mask << 4);
            req.quantum = 4096u;
            req.max_total_ticks = 64000000u;
            req.start_vtick = vtick;
            FujiDynClusterResult res{};
            CHECK(fuji_dyn_run_cluster_fast(eng, &req, &res) == 0, "ab bench run");
            vtick = res.virtual_tick;
            out_insns += res.total_executed;
            wfi_mask |= res.wfi_entered_mask;
            runnable &= ~res.wfi_entered_mask;
        }
        auto t1 = std::chrono::steady_clock::now();
        for (uint32_t c = 0u; c < 4u; ++c) out_r0[c] = fuji_dyn_get_reg(eng, c, 0);
        return std::chrono::duration<double, std::milli>(t1 - t0).count();
    };

    /* Warm JIT caches once */
    uint32_t warm_r0[4]{};
    uint64_t warm_insns = 0u;
    (void)run_mode(0u, warm_r0, warm_insns);

    uint32_t st_r0[4]{}, mt_r0[4]{};
    uint64_t st_insns = 0u, mt_insns = 0u;
    const double st_ms = run_mode(0u, st_r0, st_insns);
    const double mt_ms = run_mode(1u, mt_r0, mt_insns);
    fuji_dyn_set_smp_host_threads(eng, 0u);

    for (uint32_t c = 0u; c < 4u; ++c) {
        CHECK(st_r0[c] == mt_r0[c], "A/B compute result mismatch between ST and MT!");
    }
    const double st_mips = (st_ms > 0.0) ? (static_cast<double>(st_insns) / (st_ms * 1000.0)) : 0.0;
    const double mt_mips = (mt_ms > 0.0) ? (static_cast<double>(mt_insns) / (mt_ms * 1000.0)) : 0.0;
    const double speedup = (mt_ms > 0.0) ? (st_ms / mt_ms) : 0.0;
    std::printf("  [PASS] 21. SMP-MT 4-core A/B compute: ST=%.2f ms (%.1f MIPS) vs MT=%.2f ms (%.1f MIPS) -> %.2fx speedup (bit-exact)\n",
                st_ms, st_mips, mt_ms, mt_mips, speedup);
}

static void test_declarative_mmio_mirror_bank(FujiDynEngine* eng, TestMmioState* orig_mmio) {
    struct alignas(8) MirrorBlock {
        FujiDynMmioMirrorHeader hdr{};
        FujiDynMmioMirrorSlot slots[4]{};
    };
    MirrorBlock blk{};
    blk.hdr.slot_count = 3u;
    blk.hdr.valid_mask = 0x7ull;
    blk.slots[0] = FujiDynMmioMirrorSlot{0x00u, 4u, 0x11223344u, 0u}; /* u32 */
    blk.slots[1] = FujiDynMmioMirrorSlot{0x04u, 2u, 0x0000BEEFu, 0u}; /* u16 */
    blk.slots[2] = FujiDynMmioMirrorSlot{0x08u, 1u, 0x000000A5u, 0u}; /* u8  */

    struct MirrorTestCtx {
        MirrorBlock* blk = nullptr;
        std::atomic<uint32_t> upcall_reads{0u};
        std::atomic<uint32_t> upcall_writes{0u};
    } ctx{&blk};

    auto rd_cb = [](void* user, uint32_t pa, uint32_t sz) -> uint64_t {
        auto* c = static_cast<MirrorTestCtx*>(user);
        c->upcall_reads.fetch_add(1u, std::memory_order_relaxed);
        if (pa == 0x40005000u && sz == 2u) return 0x3344u;        /* width mismatch fallback */
        if (pa == 0x40005008u && sz == 1u) return 0x5Au;          /* invalid-bit fallback */
        if (pa == 0x4000500Cu && sz == 4u) return 0xCAFEBABEu;    /* unmirrored FIFO-pop offset */
        return 0xDEADBEEFu;
    };
    auto wr_cb = [](void* user, uint32_t pa, uint32_t sz, uint64_t val) {
        auto* c = static_cast<MirrorTestCtx*>(user);
        (void)sz;
        c->upcall_writes.fetch_add(1u, std::memory_order_relaxed);
        if (pa == 0x40005000u) {
            /* Live peripheral state update stays hot in mirror across writes! */
            std::atomic_ref<uint32_t>(c->blk->slots[0].value).store(static_cast<uint32_t>(val ^ 0xFFu), std::memory_order_release);
        } else if (pa == 0x40005008u) {
            /* Toggle valid_mask bit 2 off so subsequent read falls back to upcall */
            std::atomic_ref<uint64_t>(c->blk->hdr.valid_mask).store(0x3ull, std::memory_order_release);
        }
    };

    fuji_dyn_set_mmio_callbacks(eng, rd_cb, wr_cb, &ctx);
    CHECK(fuji_dyn_register_mmio_mirror(eng, 0x40005000u, 0x40u, &blk) == 0, "register_mmio_mirror");

    /* Program on Core 0:
     * r10 = 0x40005000
     * 1) ldr  r0, [r10, #0]    -> mirror hit 0x11223344 (0 upcalls)
     * 2) ldrh r1, [r10, #4]    -> mirror hit 0xBEEF     (0 upcalls)
     * 3) ldrb r2, [r10, #8]    -> mirror hit 0xA5       (0 upcalls)
     * 4) str  r0, [r10, #0]    -> upcall write updates slot 0 to 0x112233BB
     * 5) ldr  r3, [r10, #0]    -> mirror hit 0x112233BB (0 upcalls, persists across write!)
     * 6) ldrh r4, [r10, #0]    -> width mismatch (2 != 4) -> upcall read 0x3344
     * 7) strb r2, [r10, #8]    -> upcall write clears valid_mask bit 2
     * 8) ldrb r5, [r10, #8]    -> valid bit 0 -> upcall read 0x5A
     * 9) ldr  r6, [r10, #12]   -> unmirrored offset -> upcall read 0xCAFEBABE
     * 10) wfi */
    const uint32_t prog[] = {
        0xE59A0000u, /* ldr  r0, [r10, #0] */
        0xE1DA10B4u, /* ldrh r1, [r10, #4] */
        0xE5DA2008u, /* ldrb r2, [r10, #8] */
        0xE58A0000u, /* str  r0, [r10, #0] */
        0xE59A3000u, /* ldr  r3, [r10, #0] */
        0xE1DA40B0u, /* ldrh r4, [r10, #0] */
        0xE5CA2008u, /* strb r2, [r10, #8] */
        0xE5DA5008u, /* ldrb r5, [r10, #8] */
        0xE59A600Cu, /* ldr  r6, [r10, #12] */
        0xE320F003u, /* wfi */
    };
    const uint32_t code_base = 0x0007A000u;
    CHECK(fuji_dyn_mem_write(eng, code_base, prog, sizeof(prog)) == 0, "write mirror prog");
    fuji_dyn_clear_cache(eng);
    fuji_dyn_reset_mmio_stats(eng);
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_set_reg(eng, 0u, 10u, 0x40005000u);
    fuji_dyn_set_reg(eng, 0u, 15u, code_base);

    FujiDynRunResult rr{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &rr) == 0, "run mirror prog");
    CHECK(rr.stop_reason == FUJI_DYN_STOP_WFI, "mirror prog WFI stop");
    CHECK(fuji_dyn_get_reg(eng, 0u, 0u) == 0x11223344u, "mirror u32 read");
    CHECK(fuji_dyn_get_reg(eng, 0u, 1u) == 0x0000BEEFu, "mirror u16 read");
    CHECK(fuji_dyn_get_reg(eng, 0u, 2u) == 0x000000A5u, "mirror u8 read");
    CHECK(fuji_dyn_get_reg(eng, 0u, 3u) == 0x112233BBu, "mirror persists live value across write");
    CHECK(fuji_dyn_get_reg(eng, 0u, 4u) == 0x00003344u, "width-mismatch fallback to upcall");
    CHECK(fuji_dyn_get_reg(eng, 0u, 5u) == 0x0000005Au, "cleared valid_mask fallback to upcall");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 0xCAFEBABEu, "unmirrored offset fallback to upcall");
    CHECK(ctx.upcall_reads.load() == 3u, "exact 3 upcall reads (width mismatch + invalid bit + unmirrored)");
    CHECK(ctx.upcall_writes.load() == 2u, "exact 2 upcall writes");
    CHECK(rr.fast_mmio_hits == 4u, "exact 4 native mirror fast hits");

    /* Part B: 4-core SMP-MT lock-free concurrent mirror reads (0 read upcalls!) + owner writes */
    std::atomic_ref<uint32_t>(blk.slots[0].value).store(0x00000001u, std::memory_order_release);
    std::atomic_ref<uint64_t>(blk.hdr.valid_mask).store(0x7ull, std::memory_order_release);
    ctx.upcall_reads.store(0u);
    ctx.upcall_writes.store(0u);
    const uint32_t mt_prog[] = {
        /* loop: r1 counts 500 reads of [r10, #0] */
        0xE59A0000u, /* ldr r0, [r10, #0] */
        0xE0822000u, /* add r2, r2, r0 */
        0xE2511001u, /* subs r1, r1, #1 */
        0x1AFFFFFBu, /* bne loop (-20 -> 0x00) */
        0xE320F003u, /* wfi */
    };
    const uint32_t mt_code_base = 0x0007A100u;
    CHECK(fuji_dyn_mem_write(eng, mt_code_base, mt_prog, sizeof(mt_prog)) == 0, "write mt mirror prog");
    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_smp_host_threads(eng, 1u);
    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_reg(eng, c, 1u, 500u);
        fuji_dyn_set_reg(eng, c, 2u, 0u);
        fuji_dyn_set_reg(eng, c, 10u, 0x40005000u);
        fuji_dyn_set_reg(eng, c, 15u, mt_code_base);
    }
    FujiDynClusterRequest creq{};
    creq.runnable_mask = 0xFu;
    creq.quantum = 256u;
    creq.max_total_ticks = 500000u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "mt mirror run_cluster_fast");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "mt mirror all cores WFI");
    for (uint32_t c = 0u; c < 4u; ++c) {
        CHECK(fuji_dyn_get_reg(eng, c, 2u) == 500u, "mt mirror core sum == 500");
    }
    CHECK(ctx.upcall_reads.load() == 0u, "mt mirror 2000 reads served with 0 upcalls");
    CHECK(cres.fast_mmio_hits == 2000u, "mt mirror fast_mmio_hits == 2000");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    CHECK(fuji_dyn_unregister_mmio_mirror(eng, 0x40005000u) == 0, "unregister_mmio_mirror");
    fuji_dyn_clear_mmio_mirrors(eng);
    fuji_dyn_set_mmio_callbacks(eng, test_mmio_read, test_mmio_write, orig_mmio);
    std::printf("  [PASS] 22. Declarative native MMIO read-mirror bank (1/2/4B exact width, validMask toggle, 4-core MT 2000R / 0 upcalls)\n");
}

static void test_64bit_alignment_normal_nc_device_and_strexd(FujiDynEngine* eng) {
    /* Verify ARMv7-A A3.2.1 64-bit alignment rules when SCTLR.A == 0:
     *   (a) Word-aligned (va & 7 == 4) LDRD/STRD on Normal Non-Cacheable memory (TEX=001 C=0 B=0,
     *       TEX=100 C=0 B=0, and TRE=1 PRRR=Normal+NMRR=NC) MUST SUCCEED.
     *   (b) Word-aligned (va & 7 == 4) LDRD/STRD on Device / Strongly-Ordered memory (TEX=000 C=0 B=1,
     *       TEX=000 C=0 B=0, TEX=010 C=0 B=0, and TRE=1 PRRR=Device) must succeed as two aligned word transfers.
     *   (c) 64-bit STREXD on word-aligned (va & 7 == 4) Normal memory MUST FAULT even with SCTLR.A == 0,
     *       while 8-byte aligned LDREXD+STREXD succeeds. */
    const uint32_t l1_base = 0x00090000u;
    std::vector<uint8_t> zeros(0x4000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, l1_base, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0,
          "zero align64 L1 table");

    /* Section descriptors (AP=11 RWX, dom=0, type=2):
     *   VA 0x00000000 -> PA 0x00000000: Normal Cacheable (TEX=000, C=1, B=1)
     *   VA 0x10000000 -> PA 0x00100000: Normal Non-Cacheable (TEX=001, C=0, B=0)
     *   VA 0x11000000 -> PA 0x00100000: Normal Non-Cacheable via TEX[2]=1 (TEX=100, C=0, B=0)
     *   VA 0x12000000 -> PA 0x00100000: Shareable Device (TEX=000, C=0, B=1)
     *   VA 0x13000000 -> PA 0x00100000: Strongly-Ordered (TEX=000, C=0, B=0)
     *   VA 0x14000000 -> PA 0x00100000: Non-shareable Device (TEX=010, C=0, B=0) */
    const uint32_t sec_rw = (3u << 10) | 2u;
    write_u32(eng, l1_base + (0x000u << 2), 0x00000000u | sec_rw | (1u << 3) | (1u << 2));
    write_u32(eng, l1_base + (0x100u << 2), 0x00100000u | sec_rw | (1u << 12));
    write_u32(eng, l1_base + (0x110u << 2), 0x00100000u | sec_rw | (4u << 12));
    write_u32(eng, l1_base + (0x120u << 2), 0x00100000u | sec_rw | (1u << 2));
    write_u32(eng, l1_base + (0x130u << 2), 0x00100000u | sec_rw);
    write_u32(eng, l1_base + (0x140u << 2), 0x00100000u | sec_rw | (2u << 12));

    const uint32_t data_pa = 0x00100000u;
    write_u32(eng, data_pa + 0x00u, 0x11111111u);
    write_u32(eng, data_pa + 0x04u, 0x22334455u);
    write_u32(eng, data_pa + 0x08u, 0x66778899u);
    write_u32(eng, data_pa + 0x0Cu, 0xAAAAAAAAu);

    const uint32_t ldrd_code_pa = 0x0007B000u;
    const uint32_t strd_code_pa = 0x0007B040u;
    const uint32_t strexd_code_pa = 0x0007B080u;
    const uint32_t thumb_pair_pa = 0x0007B0C0u;
    const uint16_t thumb_pair[] = {
        0xe9d0u, 0x2300u, // ldrd r2,r3,[r0]
        0xe9c1u, 0x2300u, // strd r2,r3,[r1]
        0xbf30u,          // wfi
    };
    const uint32_t ldrd_code[] = {
        0xE1C020D0u, /* ldrd r2, r3, [r0] */
        0xE320F003u, /* wfi */
    };
    const uint32_t strd_code[] = {
        0xE1C020F0u, /* strd r2, r3, [r0] */
        0xE320F003u, /* wfi */
    };
    const uint32_t strexd_code[] = {
        0xE1B02F9Fu, /* ldrexd r2, r3, [r0] */
        0xE1A04F96u, /* strexd r4, r6, r7, [r0] */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, ldrd_code_pa, ldrd_code, sizeof(ldrd_code)) == 0, "write ldrd code");
    CHECK(fuji_dyn_mem_write(eng, strd_code_pa, strd_code, sizeof(strd_code)) == 0, "write strd code");
    CHECK(fuji_dyn_mem_write(eng, strexd_code_pa, strexd_code, sizeof(strexd_code)) == 0, "write strexd code");
    CHECK(fuji_dyn_mem_write(eng, thumb_pair_pa, thumb_pair, sizeof(thumb_pair)) == 0, "write Thumb-2 pair code");
    fuji_dyn_clear_cache(eng);

    auto setup_mmu_core = [&](bool enable_tre) {
        fuji_dyn_reset_core(eng, 0u);
        fuji_dyn_set_cp15(eng, 0u, 0u, 2u, 0u, 0u, l1_base);      /* TTBR0 */
        fuji_dyn_set_cp15(eng, 0u, 0u, 3u, 0u, 0u, 0x55555555u);  /* DACR: all Client */
        if (enable_tre) {
            /* PRRR: idx=0 (TEX0=0,C=0,B=0) -> 0b01 (Device), idx=1 (TEX0=0,C=0,B=1) -> 0b10 (Normal),
             *       idx=3 (TEX0=0,C=1,B=1) -> 0b10 (Normal).
             * NMRR: idx=1 Inner=00 (NC), Outer=00 (NC); idx=3 Inner=01 (WBWA), Outer=01 (WBWA). */
            const uint32_t prrr = (1u << 0) | (2u << 2) | (2u << 6);
            const uint32_t nmrr = (1u << 6) | (1u << 22);
            fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 0u, prrr);
            fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 1u, nmrr);
        }
        uint32_t sctlr = fuji_dyn_get_cp15(eng, 0u, 0u, 1u, 0u, 0u);
        sctlr &= ~2u; /* SCTLR.A = 0 */
        sctlr |= 1u;  /* SCTLR.M = 1 */
        if (enable_tre) sctlr |= (1u << 28); else sctlr &= ~(1u << 28);
        fuji_dyn_set_cp15(eng, 0u, 0u, 1u, 0u, 0u, sctlr);
    };

    FujiDynRunResult res{};

    /* Word-aligned pairs are legal on Normal, Device and Strongly-Ordered pages. */
    for (uint32_t va_base : {0x10000000u, 0x11000000u, 0x12000000u, 0x13000000u, 0x14000000u}) {
        write_u32(eng, data_pa + 0x04u, 0x22334455u);
        write_u32(eng, data_pa + 0x08u, 0x66778899u);
        setup_mmu_core(false);
        fuji_dyn_set_reg(eng, 0u, 0u, va_base + 4u);
        fuji_dyn_set_reg(eng, 0u, 15u, ldrd_code_pa);
        CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0, "run word-aligned LDRD");
        CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "word-aligned LDRD must succeed with SCTLR.A=0");
        CHECK(fuji_dyn_get_reg(eng, 0u, 2u) == 0x22334455u && fuji_dyn_get_reg(eng, 0u, 3u) == 0x66778899u,
              "word-aligned LDRD values");

        setup_mmu_core(false);
        fuji_dyn_set_reg(eng, 0u, 0u, va_base + 4u);
        fuji_dyn_set_reg(eng, 0u, 2u, 0xCAFE0001u);
        fuji_dyn_set_reg(eng, 0u, 3u, 0xBEEF0002u);
        fuji_dyn_set_reg(eng, 0u, 15u, strd_code_pa);
        CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0, "run word-aligned STRD");
        CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "word-aligned STRD must succeed with SCTLR.A=0");
        CHECK(read_u32(eng, data_pa + 0x04u) == 0xCAFE0001u && read_u32(eng, data_pa + 0x08u) == 0xBEEF0002u,
              "word-aligned STRD values");
    }

    for (bool big_endian : {false, true}) {
        write_u32(eng, data_pa + 4, 0x22334455u);
        write_u32(eng, data_pa + 8, 0x66778899u);
        write_u32(eng, data_pa + 12, 0u);
        write_u32(eng, data_pa + 16, 0u);
        setup_mmu_core(false);
        fuji_dyn_set_cpsr(eng, 0, fuji_dyn_get_cpsr(eng, 0) | 0x20u | (big_endian ? 0x200u : 0u));
        fuji_dyn_set_reg(eng, 0, 0, 0x12000004u);
        fuji_dyn_set_reg(eng, 0, 1, 0x1200000cu);
        fuji_dyn_set_reg(eng, 0, 15, thumb_pair_pa);
        CHECK(fuji_dyn_run_fast(eng, 0, 1000, 0, 0, &res) == 0 && res.stop_reason == FUJI_DYN_STOP_WFI,
              "Thumb-2 word-aligned Device pair");
        CHECK(fuji_dyn_get_reg(eng, 0, 2) == (big_endian ? 0x55443322u : 0x22334455u) &&
              fuji_dyn_get_reg(eng, 0, 3) == (big_endian ? 0x99887766u : 0x66778899u),
              "Thumb-2 pair register ordering");
        CHECK(read_u32(eng, data_pa + 12) == 0x22334455u && read_u32(eng, data_pa + 16) == 0x66778899u,
              "Thumb-2 pair memory ordering");
    }

    /* (a2) TRE=1: idx=1 (VA 0x12000000: TEX0=0,C=0,B=1) remapped to Normal Non-Cacheable -> 4B-aligned LDRD succeeds */
    write_u32(eng, data_pa + 0x04u, 0x12345678u);
    write_u32(eng, data_pa + 0x08u, 0x9ABCDEF0u);
    setup_mmu_core(true);
    fuji_dyn_set_reg(eng, 0u, 0u, 0x12000004u);
    fuji_dyn_set_reg(eng, 0u, 15u, ldrd_code_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0, "run TRE=1 word-aligned LDRD");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "TRE=1 word-aligned LDRD must succeed");
    CHECK(fuji_dyn_get_reg(eng, 0u, 2u) == 0x12345678u && fuji_dyn_get_reg(eng, 0u, 3u) == 0x9ABCDEF0u,
          "TRE=1 word-aligned LDRD values");

    /* (b) Device & Strongly-Ordered (Shareable Device 0x12, Strongly-Ordered 0x13, Non-shareable Device 0x14):
     *     Non-word-aligned LDRD & STRD must fault with FAULT_ALIGNMENT (0x01) even with SCTLR.A == 0 */
    for (uint32_t va_base : {0x12000000u, 0x13000000u, 0x14000000u}) {
        setup_mmu_core(false);
        fuji_dyn_set_reg(eng, 0u, 0u, va_base + 2u);
        fuji_dyn_set_reg(eng, 0u, 15u, ldrd_code_pa);
        CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0, "run Device/SO LDRD");
        CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && (res.fault_status & 0xFu) == 0x1u,
              "Device/SO non-word-aligned LDRD must raise FAULT_ALIGNMENT");

        setup_mmu_core(false);
        fuji_dyn_set_reg(eng, 0u, 0u, va_base + 2u);
        fuji_dyn_set_reg(eng, 0u, 2u, 0x11112222u);
        fuji_dyn_set_reg(eng, 0u, 3u, 0x33334444u);
        fuji_dyn_set_reg(eng, 0u, 15u, strd_code_pa);
        CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0, "run Device/SO STRD");
        CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && (res.fault_status & 0xFu) == 0x1u &&
              (res.fault_status & (1u << 11)) != 0u,
              "Device/SO non-word-aligned STRD must raise write FAULT_ALIGNMENT");
    }

    /* (b2) TRE=1: idx=0 (VA 0x13000000: TEX0=0,C=0,B=0) remapped to Device -> non-word-aligned LDRD faults */
    setup_mmu_core(true);
    fuji_dyn_set_reg(eng, 0u, 0u, 0x13000002u);
    fuji_dyn_set_reg(eng, 0u, 15u, ldrd_code_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0, "run TRE=1 Device LDRD");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && (res.fault_status & 0xFu) == 0x1u,
          "TRE=1 Device non-word-aligned LDRD must raise FAULT_ALIGNMENT");

    /* (c) 64-bit STREXD: 8-byte aligned succeeds; 4-byte aligned (va & 7 == 4) faults even with SCTLR.A == 0 */
    const uint32_t excl_pa = 0x0007C000u;
    write_u32(eng, excl_pa + 0x00u, 0x01020304u);
    write_u32(eng, excl_pa + 0x04u, 0x05060708u);
    write_u32(eng, excl_pa + 0x08u, 0x090A0B0Cu);

    setup_mmu_core(false);
    fuji_dyn_set_reg(eng, 0u, 0u, excl_pa); /* 8-byte aligned on Normal Cacheable RAM */
    fuji_dyn_set_reg(eng, 0u, 6u, 0xA1A2A3A4u);
    fuji_dyn_set_reg(eng, 0u, 7u, 0xB1B2B3B4u);
    fuji_dyn_set_reg(eng, 0u, 15u, strexd_code_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0, "run aligned STREXD");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI && fuji_dyn_get_reg(eng, 0u, 4u) == 0u,
          "8B-aligned STREXD must succeed with rd=0");
    CHECK(read_u32(eng, excl_pa + 0x00u) == 0xA1A2A3A4u && read_u32(eng, excl_pa + 0x04u) == 0xB1B2B3B4u,
          "8B-aligned STREXD wrote expected 64-bit value");

    setup_mmu_core(false);
    fuji_dyn_set_reg(eng, 0u, 0u, excl_pa + 4u); /* 4-byte aligned (va & 7 == 4) on Normal Cacheable RAM, SCTLR.A == 0 */
    fuji_dyn_set_reg(eng, 0u, 6u, 0xDEADBEEFu);
    fuji_dyn_set_reg(eng, 0u, 7u, 0xFEEDFACEu);
    fuji_dyn_set_reg(eng, 0u, 15u, strexd_code_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0, "run misaligned STREXD");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && (res.fault_status & 0xFu) == 0x1u &&
          (res.fault_status & (1u << 11)) != 0u,
          "4B-aligned STREXD must raise write FAULT_ALIGNMENT even when SCTLR.A == 0");
    CHECK(read_u32(eng, excl_pa + 0x04u) == 0xB1B2B3B4u && read_u32(eng, excl_pa + 0x08u) == 0x090A0B0Cu,
          "faulting 4B-aligned STREXD must not modify memory");

    fuji_dyn_reset_core(eng, 0u);
    std::printf("  [PASS] 23. 64-bit alignment: word-aligned Normal/Device pairs, unaligned Device faults and strict STREXD\n");
}

static void test_vfp_fpexc_lazy_undef_and_cache_invalidation(FujiDynEngine* eng) {
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_auto_exceptions(eng, 0u);

    /* 1. FPEXC.EN == 0 traps VFP, FPSCR, and ASIMD instructions at exact fault_pc without side effects */
    const uint32_t trap_vpush_pa = 0x00080000u;
    const uint32_t trap_vadd_pa  = 0x00080020u;
    const uint32_t trap_vmrs_pa  = 0x00080040u;
    const uint32_t trap_neon_pa  = 0x00080060u;
    const uint32_t vpush_code[] = { 0xED2D8B02u, 0xE320F003u }; /* vpush {d8}; wfi */
    const uint32_t vadd_code[]  = { 0xEE310B02u, 0xE320F003u }; /* vadd.f64 d0, d1, d2; wfi */
    const uint32_t vmrs_code[]  = { 0xEEF10A10u, 0xE320F003u }; /* vmrs r0, fpscr; wfi */
    const uint32_t neon_code[]  = { 0xF2210802u, 0xE320F003u }; /* vadd.i32 d0, d1, d2; wfi */
    CHECK(fuji_dyn_mem_write(eng, trap_vpush_pa, vpush_code, sizeof(vpush_code)) == 0, "write vpush");
    CHECK(fuji_dyn_mem_write(eng, trap_vadd_pa, vadd_code, sizeof(vadd_code)) == 0, "write vadd");
    CHECK(fuji_dyn_mem_write(eng, trap_vmrs_pa, vmrs_code, sizeof(vmrs_code)) == 0, "write vmrs fpscr");
    CHECK(fuji_dyn_mem_write(eng, trap_neon_pa, neon_code, sizeof(neon_code)) == 0, "write neon");

    fuji_dyn_set_fpexc(eng, 0u, 0x00000000u);
    fuji_dyn_set_reg(eng, 0u, 13u, 0x00090000u);
    fuji_dyn_set_dreg(eng, 0u, 0u, 0x1122334455667788ull);
    fuji_dyn_set_reg(eng, 0u, 0u, 0xDEADC0DEu);

    FujiDynRunResult res{};
    fuji_dyn_set_reg(eng, 0u, 15u, trap_vpush_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0, "run vpush fpexc=0");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF && fuji_dyn_get_reg(eng, 0u, 15u) == trap_vpush_pa &&
          fuji_dyn_get_reg(eng, 0u, 13u) == 0x00090000u,
          "vpush with FPEXC.EN=0 must fault at exact PC without decrementing SP");

    fuji_dyn_set_reg(eng, 0u, 15u, trap_vadd_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0, "run vadd fpexc=0");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF && fuji_dyn_get_reg(eng, 0u, 15u) == trap_vadd_pa &&
          fuji_dyn_get_dreg(eng, 0u, 0u) == 0x1122334455667788ull,
          "vadd.f64 with FPEXC.EN=0 must fault at exact PC without modifying d0");

    fuji_dyn_set_reg(eng, 0u, 15u, trap_vmrs_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0, "run vmrs fpscr fpexc=0");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF && fuji_dyn_get_reg(eng, 0u, 15u) == trap_vmrs_pa &&
          fuji_dyn_get_reg(eng, 0u, 0u) == 0xDEADC0DEu,
          "vmrs fpscr with FPEXC.EN=0 must fault without modifying Rt");

    fuji_dyn_set_reg(eng, 0u, 15u, trap_neon_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0, "run neon fpexc=0");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF && fuji_dyn_get_reg(eng, 0u, 15u) == trap_neon_pa &&
          fuji_dyn_get_dreg(eng, 0u, 0u) == 0x1122334455667788ull,
          "ASIMD vadd.i32 with FPEXC.EN=0 must fault without modifying d0");

    /* 2. Conditional ARM VFP with FPEXC.EN == 0: false condition executes as NOP, true condition faults */
    const uint32_t cond_vfp_pa = 0x00080100u;
    const uint32_t cond_vfp_code[] = {
        0xE3500001u, /* cmp r0, #1 */
        0x0E310B02u, /* vaddeq.f64 d0, d1, d2 */
        0xE2811005u, /* add r1, r1, #5 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, cond_vfp_pa, cond_vfp_code, sizeof(cond_vfp_code)) == 0, "write cond vfp");
    fuji_dyn_set_reg(eng, 0u, 0u, 0u); /* r0 != 1 -> EQ false */
    fuji_dyn_set_reg(eng, 0u, 1u, 10u);
    fuji_dyn_set_reg(eng, 0u, 15u, cond_vfp_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0, "run false-cond vfp");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI && fuji_dyn_get_reg(eng, 0u, 1u) == 15u,
          "false-condition ARM VFP with FPEXC.EN=0 must execute as NOP without trapping");

    fuji_dyn_set_reg(eng, 0u, 0u, 1u); /* r0 == 1 -> EQ true */
    fuji_dyn_set_reg(eng, 0u, 1u, 10u);
    fuji_dyn_set_reg(eng, 0u, 15u, cond_vfp_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0, "run true-cond vfp");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF &&
          fuji_dyn_get_reg(eng, 0u, 15u) == cond_vfp_pa + 4u &&
          fuji_dyn_get_reg(eng, 0u, 1u) == 10u,
          "true-condition ARM VFP with FPEXC.EN=0 must trap at vaddeq PC");

    /* 3. Privileged VMRS/VMSR on FPEXC/FPSID/MVFR0/MVFR1 succeed in SVC with FPEXC=0, trap in USR, and honor CPACR */
    const uint32_t sysreg_pa = 0x00080200u;
    const uint32_t sysreg_code[] = {
        0xEEF02A10u, /* vmrs r2, fpsid */
        0xEEF73A10u, /* vmrs r3, mvfr0 */
        0xEEF64A10u, /* vmrs r4, mvfr1 */
        0xEEF85A10u, /* vmrs r5, fpexc */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, sysreg_pa, sysreg_code, sizeof(sysreg_code)) == 0, "write vfp sysregs");
    fuji_dyn_set_fpexc(eng, 0u, 0u);
    fuji_dyn_set_reg(eng, 0u, 15u, sysreg_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0 && res.stop_reason == FUJI_DYN_STOP_WFI,
          "SVC VMRS on FPSID/MVFR0/MVFR1/FPEXC must succeed when FPEXC.EN=0");
    CHECK(fuji_dyn_get_reg(eng, 0u, 2u) == 0x41023075u &&
          fuji_dyn_get_reg(eng, 0u, 3u) == 0x10110222u &&
          fuji_dyn_get_reg(eng, 0u, 4u) == 0x11111111u &&
          fuji_dyn_get_reg(eng, 0u, 5u) == 0u,
          "VFP system register values mismatch");

    /* USR mode: VMRS/VMSR FPEXC must fault as UND even when FPEXC.EN=1 and CPACR=0x00F00000 */
    const uint32_t usr_vmsr_pa = 0x00080240u;
    const uint32_t usr_vmsr_code[] = { 0xEEE81A10u, 0xE320F003u }; /* vmsr fpexc, r1; wfi */
    CHECK(fuji_dyn_mem_write(eng, usr_vmsr_pa, usr_vmsr_code, sizeof(usr_vmsr_code)) == 0, "write usr vmsr");
    fuji_dyn_set_fpexc(eng, 0u, 0x40000000u);
    fuji_dyn_set_cpsr(eng, 0u, 0x000001D0u); /* USR mode */
    fuji_dyn_set_reg(eng, 0u, 2u, 0xCAFE1234u);
    fuji_dyn_set_reg(eng, 0u, 15u, sysreg_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0 &&
          res.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF &&
          fuji_dyn_get_reg(eng, 0u, 15u) == sysreg_pa &&
          fuji_dyn_get_reg(eng, 0u, 2u) == 0xCAFE1234u,
          "USR mode VMRS FPSID must trap as UND without clobbering Rt");

    fuji_dyn_set_reg(eng, 0u, 1u, 0u);
    fuji_dyn_set_reg(eng, 0u, 15u, usr_vmsr_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0 &&
          res.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF &&
          fuji_dyn_get_reg(eng, 0u, 15u) == usr_vmsr_pa &&
          fuji_dyn_get_fpexc(eng, 0u) == 0x40000000u,
          "USR mode VMSR FPEXC must trap as UND without modifying FPEXC");

    /* CPACR.cp10 == 0 in SVC mode: MCR CPACR immediately disables VFP on the very next instruction */
    fuji_dyn_set_cpsr(eng, 0u, 0x000001D3u); /* back to SVC */
    const uint32_t cpacr_pa = 0x00080280u;
    const uint32_t cpacr_code[] = {
        0xE3A00000u, /* mov r0, #0 */
        0xEE010F50u, /* mcr p15, 0, r0, c1, c0, 2 (CPACR = 0) */
        0xEE310B02u, /* vadd.f64 d0, d1, d2 -> must fault immediately! */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, cpacr_pa, cpacr_code, sizeof(cpacr_code)) == 0, "write cpacr code");
    fuji_dyn_set_reg(eng, 0u, 15u, cpacr_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &res) == 0 &&
          res.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF &&
          fuji_dyn_get_reg(eng, 0u, 15u) == cpacr_pa + 8u,
          "MCR CPACR=0 must disable VFP immediately on the next instruction");

    /* 4. Full ThreadX-style AUTO_EXCP_UNDEF lazy VFP context switch (warm JIT cache + re-disable + Thumb-2 IT retry) */
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_set_auto_exceptions(eng, FUJI_DYN_AUTO_EXCP_UNDEF);

    const uint32_t vbar      = 0x00081000u;
    const uint32_t und_h_pa  = vbar + 0x100u;
    const uint32_t tcb_pa    = 0x00082000u;
    const uint32_t sp_und_pa = 0x00083000u;
    const uint32_t sp_svc_pa = 0x00084000u;
    const uint32_t vfp_fn_pa = 0x00085000u;
    const uint32_t caller_pa = 0x00085100u;
    const uint32_t thumb_pa  = 0x00085200u;

    /* Vector +0x04 (UND): b und_h_pa -> offset = (0x100 - 0x04 - 8)/4 = 0x3D */
    write_u32(eng, vbar + 0x04u, 0xEA00003Du);
    const uint32_t und_handler[] = {
        0xE92D0003u, /* push {r0, r1} */
        0xE59D0008u, /* ldr  r0, [sp, #8] (tcb_pa) */
        0xE5901000u, /* ldr  r1, [r0, #0] (trap_count) */
        0xE2811001u, /* add  r1, r1, #1 */
        0xE5801000u, /* str  r1, [r0, #0] */
        0xE580E004u, /* str  lr, [r0, #4] (last LR_und) */
        0xE3A01101u, /* mov  r1, #0x40000000 */
        0xEEE81A10u, /* vmsr fpexc, r1 */
        0xE14F0000u, /* mrs  r0, spsr */
        0xE3100020u, /* tst  r0, #0x20 (Thumb?) */
        0xE8BD0003u, /* pop  {r0, r1} */
        0x125EF002u, /* subsne pc, lr, #2 */
        0xE25EF004u, /* subs   pc, lr, #4 */
    };
    CHECK(fuji_dyn_mem_write(eng, und_h_pa, und_handler, sizeof(und_handler)) == 0, "write und handler");

    const uint32_t vfp_fn[] = {
        0xED2D8B02u, /* vpush {d8} */
        0xEE318B02u, /* vadd.f64 d8, d1, d2 */
        0xEC532B18u, /* vmov r2, r3, d8 */
        0xECBD8B02u, /* vpop {d8} */
        0xE12FFF1Eu, /* bx lr */
    };
    CHECK(fuji_dyn_mem_write(eng, vfp_fn_pa, vfp_fn, sizeof(vfp_fn)) == 0, "write vfp_fn");

    /* Warm up vfp_fn_pa with FPEXC.EN=1 FIRST so its enabled block is already compiled & cached! */
    const uint32_t warmup_pa = 0x00085080u;
    const uint32_t warmup_code[] = {
        0xEBFFFFDEu, /* bl vfp_fn_pa: (0x85000 - 0x85080 - 8)/4 = -34 = 0xFFFFDE */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, warmup_pa, warmup_code, sizeof(warmup_code)) == 0, "write warmup");

    write_u32(eng, tcb_pa + 0u, 0u);
    write_u32(eng, tcb_pa + 4u, 0u);
    write_u32(eng, sp_und_pa, tcb_pa);
    fuji_dyn_set_cp15(eng, 0u, 0u, 12u, 0u, 0u, vbar);
    fuji_dyn_set_banked_reg(eng, 0u, FUJI_DYN_MODE_UND, 13u, sp_und_pa);
    fuji_dyn_set_reg(eng, 0u, 13u, sp_svc_pa);

    const double a = 12.5, b = 29.75, expect_sum = 42.25;
    uint64_t a_bits = 0, b_bits = 0, sum_bits = 0;
    std::memcpy(&a_bits, &a, 8);
    std::memcpy(&b_bits, &b, 8);
    std::memcpy(&sum_bits, &expect_sum, 8);
    fuji_dyn_set_dreg(eng, 0u, 1u, a_bits);
    fuji_dyn_set_dreg(eng, 0u, 2u, b_bits);
    fuji_dyn_set_dreg(eng, 0u, 8u, 0xCAFEBABE12345678ull);

    fuji_dyn_set_reg(eng, 0u, 15u, warmup_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0 && res.stop_reason == FUJI_DYN_STOP_WFI, "run warmup");
    CHECK(read_u32(eng, tcb_pa) == 0u, "warmup with FPEXC=1 must not trap");

    /* Now disable FPEXC twice in guest code and call the ALREADY-CACHED vfp_fn_pa WITHOUT ClearCache()! */
    const int32_t bl1_off = static_cast<int32_t>(vfp_fn_pa - (caller_pa + 8u) - 8u) / 4;
    const int32_t bl2_off = static_cast<int32_t>(vfp_fn_pa - (caller_pa + 20u) - 8u) / 4;
    const uint32_t caller_code[] = {
        0xE3A00000u,                                        /* +0x00: mov r0, #0 */
        0xEEE80A10u,                                        /* +0x04: vmsr fpexc, r0 (disable VFP!) */
        0xEB000000u | (static_cast<uint32_t>(bl1_off) & 0x00FFFFFFu), /* +0x08: bl vfp_fn_pa */
        0xE3A00000u,                                        /* +0x0C: mov r0, #0 */
        0xEEE80A10u,                                        /* +0x10: vmsr fpexc, r0 (re-disable VFP!) */
        0xEB000000u | (static_cast<uint32_t>(bl2_off) & 0x00FFFFFFu), /* +0x14: bl vfp_fn_pa */
        0xE320F003u,                                        /* +0x18: wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, caller_pa, caller_code, sizeof(caller_code)) == 0, "write caller");
    fuji_dyn_set_reg(eng, 0u, 2u, 0u);
    fuji_dyn_set_reg(eng, 0u, 3u, 0u);
    fuji_dyn_set_reg(eng, 0u, 15u, caller_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 5000u, 0u, 0u, &res) == 0 && res.stop_reason == FUJI_DYN_STOP_WFI,
          "run ThreadX-style lazy VFP round-trip");
    const uint64_t got_sum = static_cast<uint64_t>(fuji_dyn_get_reg(eng, 0u, 2u)) |
                             (static_cast<uint64_t>(fuji_dyn_get_reg(eng, 0u, 3u)) << 32);
    CHECK(read_u32(eng, tcb_pa + 0u) == 2u, "lazy VFP UND handler must fire on BOTH disable->use transitions without ClearCache");
    CHECK(read_u32(eng, tcb_pa + 4u) == vfp_fn_pa + 4u, "ARM UND LR_und must equal fault_pc + 4");
    CHECK(got_sum == sum_bits, "retried VFP function must produce exact IEEE-754 f64 result");
    CHECK(fuji_dyn_get_dreg(eng, 0u, 8u) == 0xCAFEBABE12345678ull &&
          fuji_dyn_get_reg(eng, 0u, 13u) == sp_svc_pa,
          "callee-saved d8 and SP must be preserved across lazy VFP trap + retry");
    CHECK(fuji_dyn_get_fpexc(eng, 0u) == 0x40000000u, "FPEXC must remain 0x40000000 after lazy enable");

    /* 5. Thumb-2 VFP with IT false-skip + true-trap lazy retry (LR_und = fault_pc + 2) */
    const uint16_t thumb_code[] = {
        0x2800u,             /* +0x00: cmp r0, #0 */
        0xBF18u,             /* +0x02: it ne (NE is false -> skip next VFP as NOP!) */
        0xEE30u, 0x0A81u,    /* +0x04: vaddne.f32 s0, s1, s2 (skipped!) */
        0xEE30u, 0x0A81u,    /* +0x08: vadd.f32   s0, s1, s2 (traps at +0x08, retries cleanly!) */
        0xEE10u, 0x4A10u,    /* +0x0C: vmov r4, s0 */
        0xBF30u, 0xBF00u,    /* +0x10: wfi; nop */
    };
    CHECK(fuji_dyn_mem_write(eng, thumb_pa, thumb_code, sizeof(thumb_code)) == 0, "write thumb vfp");
    const float f1 = 3.5f, f2 = 2.25f, f_expect = 5.75f;
    uint32_t f1_u = 0, f2_u = 0, f_exp_u = 0;
    std::memcpy(&f1_u, &f1, 4);
    std::memcpy(&f2_u, &f2, 4);
    std::memcpy(&f_exp_u, &f_expect, 4);
    fuji_dyn_set_ext_reg(eng, 0u, 1u, f1_u); /* s1 */
    fuji_dyn_set_ext_reg(eng, 0u, 2u, f2_u); /* s2 */
    fuji_dyn_set_ext_reg(eng, 0u, 0u, 0u);   /* s0 */
    fuji_dyn_set_fpexc(eng, 0u, 0u);         /* disable VFP via host API */
    fuji_dyn_set_cpsr(eng, 0u, 0x000001F3u); /* SVC + Thumb */
    fuji_dyn_set_reg(eng, 0u, 0u, 0u);
    fuji_dyn_set_reg(eng, 0u, 4u, 0u);
    fuji_dyn_set_reg(eng, 0u, 15u, thumb_pa);
    CHECK(fuji_dyn_run_fast(eng, 0u, 2000u, 0u, 0u, &res) == 0 && res.stop_reason == FUJI_DYN_STOP_WFI,
          "run Thumb-2 lazy VFP retry");
    CHECK(read_u32(eng, tcb_pa + 0u) == 3u, "Thumb-2 VFP must skip false IT VFP and trap once on unconditional VFP");
    CHECK(read_u32(eng, tcb_pa + 4u) == thumb_pa + 8u + 2u, "Thumb-2 32-bit VFP UND LR_und must equal fault_pc + 2");
    CHECK(fuji_dyn_get_reg(eng, 0u, 4u) == f_exp_u, "Thumb-2 retried VADD.F32 result mismatch");

    fuji_dyn_set_auto_exceptions(eng, 0u);
    fuji_dyn_reset_core(eng, 0u);
    std::printf("  [PASS] 24. VFP/ASIMD FPEXC.EN=0 trapping, conditional NOP, PL1/CPACR checks & lazy VFP switching\n");
}

static void test_auto_irq_and_gicd_fastpath(FujiDynEngine* eng, TestMmioState* mmio) {
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);

    constexpr uint32_t GICD_BASE = 0x40001000u;
    constexpr uint32_t GICC_BASE = 0x40002000u;
    constexpr uint32_t VEC_BASE  = 0x00070000u;
    constexpr uint32_t CODE_PA   = 0x00071000u;
    constexpr uint32_t CNT_PA    = 0x00072000u;

    /* Vector table at VEC_BASE: IRQ vector (+0x18) branches to VEC_BASE + 0x40 */
    uint32_t vec[32]{};
    vec[6] = 0xEA000008u; /* +0x18: b +0x40 ((0x40 - 0x20)/4 = 8) */
    /* IRQ handler @ VEC_BASE + 0x40:
     *   r8 = GICC_BASE, r9 = CNT_PA
     *   ldr r10, [r8, #0x0C]    ; GICC_IAR
     *   ldr r11, [r9, #0]       ; counter
     *   add r11, r11, #1
     *   str r11, [r9, #0]
     *   str r10, [r9, #4]       ; last acked irq
     *   str r10, [r8, #0x10]    ; GICC_EOIR
     *   subs pc, lr, #4 */
    vec[16] = 0xE598A00Cu;
    vec[17] = 0xE599B000u;
    vec[18] = 0xE28BB001u;
    vec[19] = 0xE589B000u;
    vec[20] = 0xE589A004u;
    vec[21] = 0xE588A010u;
    vec[22] = 0xE25EF004u;
    CHECK(fuji_dyn_mem_write(eng, VEC_BASE, vec, sizeof(vec)) == 0, "write auto-irq vec");
    uint32_t zero_cnt[4]{};
    CHECK(fuji_dyn_mem_write(eng, CNT_PA, zero_cnt, sizeof(zero_cnt)) == 0, "zero cnt");

    /* Core 0 test code @ CODE_PA:
     *   r0 = GICD_BASE
     *   r1 = 1 (SPI 64 bit / target core 0)
     *   r2 = 2 (SPI 64 edge-triggered in GICD_ICFGR[4])
     *   strb r1, [r0, #0x840]    ; GICD_ITARGETSR[64] = 0x01
     *   str  r2, [r0, #0xC10]    ; GICD_ICFGR[4] = 0x02 (SPI 64 edge)
     *   ldr  r5, [r0, #0xC10]    ; readback GICD_ICFGR[4] -> r5 == 2
     *   str  r1, [r0, #0x108]    ; GICD_ISENABLER[2] = 1 (enable SPI 64)
     *   str  r1, [r0, #0x208]    ; GICD_ISPENDR[2]   = 1 (pend SPI 64)
     *   cpsie i                  ; unmask IRQ -> AUTO_EXCP_IRQ delivers SPI 64 inline!
     *   nop
     *   str  r1, [r0, #0x188]    ; GICD_ICENABLER[2] = 1 (disable SPI 64)
     *   str  r1, [r0, #0x288]    ; GICD_ICPENDR[2]   = 1 (clear pending SPI 64)
     *   wfi */
    const uint32_t code0[] = {
        0xE5C01840u, /* strb r1, [r0, #0x840] */
        0xE5802C10u, /* str  r2, [r0, #0xC10] */
        0xE5905C10u, /* ldr  r5, [r0, #0xC10] */
        0xE5801108u, /* str  r1, [r0, #0x108] */
        0xE5801208u, /* str  r1, [r0, #0x208] */
        0xF1080080u, /* cpsie i */
        0xE320F000u, /* nop */
        0xE5801188u, /* str  r1, [r0, #0x188] */
        0xE5801288u, /* str  r1, [r0, #0x288] */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, CODE_PA, code0, sizeof(code0)) == 0, "write auto-irq code0");

    FujiDynGicShadow gic{};
    gic.active = 1u;
    gic.core_count = 4u;
    gic.dist_ctrl = 1u;
    for (uint32_t c = 0u; c < 4u; ++c) {
        gic.cores[c].cpu_ctrl = 1u;
        gic.cores[c].pmr = 0xFFu;
        gic.cores[c].bpr = 0u;
    }
    fuji_dyn_set_gic_shadow_ptr(eng, GICD_BASE, GICC_BASE, &gic);
    fuji_dyn_set_auto_exceptions(eng, FUJI_DYN_AUTO_EXCP_IRQ);

    fuji_dyn_set_cp15(eng, 0u, 0u, 12u, 0u, 0u, VEC_BASE); /* VBAR */
    fuji_dyn_set_cpsr(eng, 0u, 0x000001D3u); /* SVC, I=1 */
    fuji_dyn_set_reg(eng, 0u, 0u, GICD_BASE);
    fuji_dyn_set_reg(eng, 0u, 1u, 1u);
    fuji_dyn_set_reg(eng, 0u, 2u, 2u);
    fuji_dyn_set_reg(eng, 0u, 5u, 0u);
    fuji_dyn_set_reg(eng, 0u, 8u, GICC_BASE);
    fuji_dyn_set_reg(eng, 0u, 9u, CNT_PA);
    fuji_dyn_set_reg(eng, 0u, 13u, 0x0007F000u);
    fuji_dyn_set_banked_reg(eng, 0u, 0x12u, 13u, 0x0007E000u); /* SP_irq */
    fuji_dyn_set_reg(eng, 0u, 15u, CODE_PA);

    mmio->read_count = 0;
    mmio->write_count = 0;
    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &res) == 0, "auto-irq run_fast");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "auto-irq must deliver inline and reach WFI");
    CHECK(mmio->read_count == 0 && mmio->write_count == 0, "GICD_ITARGETSR/ICFGR/ISENABLER/ICENABLER/ISPENDR/ICPENDR must have 0 upcalls");
    CHECK(fuji_dyn_get_reg(eng, 0u, 5u) == 2u, "GICD_ICFGR readback mismatch");
    CHECK(read_u32(eng, CNT_PA + 0u) == 1u, "AUTO_EXCP_IRQ must increment handler counter");
    CHECK(read_u32(eng, CNT_PA + 4u) == 64u, "AUTO_EXCP_IRQ must ack SPI 64");
    CHECK(gic.shared_targets[64u - 32u] == 1u, "GICD_ITARGETSR shadow update mismatch");
    CHECK((gic.shared_edge[1] & 1ull) == 1ull, "GICD_ICFGR shadow update mismatch");
    CHECK((gic.shared_enabled[1] & 1ull) == 0ull, "GICD_ICENABLER shadow update mismatch");
    CHECK((gic.dirty_spi_mask & ((1u << 2) | (1u << 3) | (1u << 4))) == ((1u << 2) | (1u << 3) | (1u << 4)),
          "dirty_spi_mask must mark ENABLE + TARGETS + EDGE");

    /* Part B: 2-core SMP-MT inline AUTO_EXCP_IRQ delivery via cross-core SPI 65 */
    constexpr uint32_t CODE1_PA = 0x00071100u;
    CHECK(fuji_dyn_mem_write(eng, CNT_PA, zero_cnt, sizeof(zero_cnt)) == 0, "zero cnt mt");
    /* Core 0 loops until [CNT_PA] != 0 with IRQs unmasked, then WFI */
    const uint32_t mt_code0[] = {
        0xF1080080u, /* cpsie i */
        0xE5990000u, /* ldr r0, [r9] */
        0xE3500000u, /* cmp r0, #0 */
        0x0AFFFFFCu, /* beq -8 */
        0xE320F003u, /* wfi */
    };
    /* Core 1 enables & pends SPI 65 (targeted to core 0), then WFI */
    const uint32_t mt_code1[] = {
        0xE5C01841u, /* strb r1, [r0, #0x841] ; ITARGETSR[65] = 0x01 */
        0xE5802108u, /* str  r2, [r0, #0x108] ; ISENABLER[2]  = 0x02 */
        0xE5802208u, /* str  r2, [r0, #0x208] ; ISPENDR[2]    = 0x02 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, CODE_PA, mt_code0, sizeof(mt_code0)) == 0, "write mt_code0");
    CHECK(fuji_dyn_mem_write(eng, CODE1_PA, mt_code1, sizeof(mt_code1)) == 0, "write mt_code1");
    fuji_dyn_clear_cache(eng);

    gic.shared_edge[1] |= (1ull << 1); /* SPI 65 edge-triggered */
    for (uint32_t c = 0u; c < 2u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cp15(eng, c, 0u, 12u, 0u, 0u, VEC_BASE);
        fuji_dyn_set_cpsr(eng, c, 0x000001D3u);
        fuji_dyn_set_reg(eng, c, 8u, GICC_BASE);
        fuji_dyn_set_reg(eng, c, 9u, CNT_PA);
        fuji_dyn_set_reg(eng, c, 13u, 0x0007F000u - c * 0x400u);
        fuji_dyn_set_banked_reg(eng, c, 0x12u, 13u, 0x0007E000u - c * 0x400u);
    }
    fuji_dyn_set_reg(eng, 0u, 15u, CODE_PA);
    fuji_dyn_set_reg(eng, 1u, 0u, GICD_BASE);
    fuji_dyn_set_reg(eng, 1u, 1u, 1u);
    fuji_dyn_set_reg(eng, 1u, 2u, 2u);
    fuji_dyn_set_reg(eng, 1u, 15u, CODE1_PA);

    fuji_dyn_set_smp_host_threads(eng, 1u);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 40000u;
    creq.start_vtick = 0u;
    creq.runnable_mask = 0x3u;
    creq.irq_pending_mask = 0u;
    creq.start_core = 0u;
    creq.start_used = 0u;
    creq.quantum = 1024u;
    FujiDynClusterResult cres{};
    mmio->read_count = 0;
    mmio->write_count = 0;
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "mt auto-irq cluster run");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "mt auto-irq must deliver inline and reach ALL_WAITING");
    CHECK(mmio->read_count == 0 && mmio->write_count == 0, "mt auto-irq must have 0 upcalls");
    CHECK(read_u32(eng, CNT_PA + 0u) == 1u && read_u32(eng, CNT_PA + 4u) == 65u, "mt auto-irq SPI 65 handler mismatch");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    fuji_dyn_clear_gic_shadow(eng);
    fuji_dyn_set_auto_exceptions(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    std::printf("  [PASS] 25. AUTO_EXCP_IRQ (ST + SMP-MT) & GICD_ITARGETSR/ICFGR/ISENABLER/ISPENDR zero-upcall fastpath\n");
}

static void test_shared_4k_l2_table_pt_write_retains_jit_and_invalidates_code_page(FujiDynEngine* eng) {
    /* Regression test for menu FLASH <-> SET UP stutter:
     * Four 1 KiB ARMv7 L2 coarse page tables share one 4 KiB physical page (0x000A4000..0x000A4FFF):
     *   - 0x000A4000: L2 table for 1 MiB section 1 (0x00100000, contains code @ 0x00100000)
     *   - 0x000A4400: L2 table for 1 MiB section 2 (0x00200000, RAM data buffers only)
     *   - 0x000A4800: L2 table for 1 MiB section 3 (0x00300000, RAM data buffers only)
     *   - 0x000A4C00: L2 table for 1 MiB section 0x400 (0x40000000, MMIO peripheral)
     *
     * Part A: Guest modifies L2 entries in 0x000A4400 (data) and 0x000A4C00 (MMIO) + TLBIALL + ICIALLU.
     *   Because neither 4 KiB page contains translated code, the JIT cache MUST be retained
     *   (translated_fetches == 0 when re-running the hot loop!).
     * Part B: Guest remaps the 4 KiB code page at VA 0x00100000 via 0x000A4000 (from PA 0x00100000
     *   returning 42 to PA 0x00101000 returning 99) + TLBIALL + ICIALLU.
     *   Because VA 0x00100000 DOES contain translated code, ICIALLU MUST invalidate the stale JIT block
     *   and return 99! */
    const uint32_t L1_BASE = 0x00090000u;
    const uint32_t L2_PAGE = 0x000A4000u;
    const uint32_t L2_SEC1 = L2_PAGE + 0x000u; /* section 1: 0x00100000 */
    const uint32_t L2_SEC2 = L2_PAGE + 0x400u; /* section 2: 0x00200000 */
    const uint32_t L2_SEC3 = L2_PAGE + 0x800u; /* section 3: 0x00300000 */
    const uint32_t L2_MMIO = L2_PAGE + 0xC00u; /* section 0x400: 0x40000000 */

    std::vector<uint32_t> l1(4096u, 0u);
    /* Section 0 (0x00000000..0x000FFFFF): identity RW Normal cacheable (driver code + page tables) */
    l1[0] = 0x00000000u | (3u << 10) | 0xEu;
    /* Sections 1, 2, 3, and 0x400 -> four 1 KiB L2 tables packed in ONE 4 KiB page 0x000A4000 */
    l1[1] = L2_SEC1 | 0x1u;
    l1[2] = L2_SEC2 | 0x1u;
    l1[3] = L2_SEC3 | 0x1u;
    l1[0x400] = L2_MMIO | 0x1u;
    CHECK(fuji_dyn_mem_write(eng, L1_BASE, l1.data(), static_cast<uint32_t>(l1.size() * 4u)) == 0, "write L1");

    std::vector<uint32_t> l2_4k(1024u, 0u);
    /* L2_SEC1[0]: VA 0x00100000 -> PA 0x00100000 (Small Page, AP=RW, C=1, B=1) */
    l2_4k[0x000u + 0u] = 0x00100000u | (3u << 4) | 0xEu;
    /* L2_SEC1[1]: VA 0x00101000 -> PA 0x00101000 */
    l2_4k[0x000u + 1u] = 0x00101000u | (3u << 4) | 0xEu;
    /* L2_SEC2[0x10]: VA 0x00210000 -> PA 0x00210000 (data page, B=0) */
    l2_4k[0x100u + 0x10u] = 0x00210000u | (3u << 4) | 0xAu;
    /* L2_SEC3[0x10]: VA 0x00310000 -> PA 0x00310000 */
    l2_4k[0x200u + 0x10u] = 0x00310000u | (3u << 4) | 0xEu;
    /* L2_MMIO[0x00]: VA 0x40000000 -> PA 0x40000000 (Device, B=1, C=0) */
    l2_4k[0x300u + 0x00u] = 0x40000000u | (3u << 4) | 0x6u;
    CHECK(fuji_dyn_mem_write(eng, L2_PAGE, l2_4k.data(), static_cast<uint32_t>(l2_4k.size() * 4u)) == 0, "write shared 4K L2");

    const uint32_t fn_42[] = { 0xE3A0002Au, 0xE12FFF1Eu }; /* mov r0, #42; bx lr */
    const uint32_t fn_99[] = { 0xE3A00063u, 0xE12FFF1Eu }; /* mov r0, #99; bx lr */
    CHECK(fuji_dyn_mem_write(eng, 0x00100000u, fn_42, sizeof(fn_42)) == 0, "write fn_42");
    CHECK(fuji_dyn_mem_write(eng, 0x00101000u, fn_99, sizeof(fn_99)) == 0, "write fn_99");

    /* Driver @ 0x00060000:
     *   if r1 != 0: str r2, [r1]; dsb; mcr TLBIALL; mcr ICIALLU; dsb; isb
     *   blx r3   (calls VA 0x00100000)
     *   wfi */
    const uint32_t DRIVER_PA = 0x00060000u;
    const uint32_t driver[] = {
        0xE3510000u, /* cmp r1, #0 */
        0x0A000005u, /* beq +5 (skip PT write + barriers -> blx r3) */
        0xE5812000u, /* str r2, [r1] */
        0xF57FF04Fu, /* dsb sy */
        0xEE080F17u, /* mcr p15, 0, r0, c8, c7, 0 (TLBIALL) */
        0xEE070F15u, /* mcr p15, 0, r0, c7, c5, 0 (ICIALLU) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF33u, /* blx r3 */
        0xE320F003u  /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, DRIVER_PA, driver, sizeof(driver)) == 0, "write driver");

    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_cpsr(eng, 0, 0x000001D3u);
    fuji_dyn_set_cp15(eng, 0, 0, 2, 0, 0, L1_BASE);       /* TTBR0 */
    fuji_dyn_set_cp15(eng, 0, 0, 2, 0, 2, 0u);            /* TTBCR = 0 */
    fuji_dyn_set_cp15(eng, 0, 0, 3, 0, 0, 0xFFFFFFFFu);   /* DACR = Manager */
    fuji_dyn_set_cp15(eng, 0, 0, 1, 0, 0, 0x00C5087Du);   /* SCTLR.M = 1 */
    fuji_dyn_clear_cache(eng);

    auto run_driver = [&](uint32_t pt_addr, uint32_t pt_val) -> FujiDynRunResult {
        fuji_dyn_set_reg(eng, 0, 0, 0u);
        fuji_dyn_set_reg(eng, 0, 1, pt_addr);
        fuji_dyn_set_reg(eng, 0, 2, pt_val);
        fuji_dyn_set_reg(eng, 0, 3, 0x00100000u);
        fuji_dyn_set_reg(eng, 0, 15, DRIVER_PA);
        FujiDynRunResult r{};
        CHECK(fuji_dyn_run_fast(eng, 0, 10000ull, 0, 0, &r) == 0, "run shared L2 driver");
        CHECK(r.stop_reason == FUJI_DYN_STOP_WFI, "shared L2 driver must reach WFI");
        return r;
    };

    /* Step 1: Warm up JIT cache on both driver (0x00060000) and fn_42 (0x00100000),
     * including the one-time Fastmem RO-fault fallback recompile of str r2, [r1] on watched L2 page. */
    (void)run_driver(0u, 0u);
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 42u, "warmup must return 42");
    const uint32_t data_pte_addr = L2_SEC2 + (0x10u * 4u);
    const uint32_t mmio_pte_addr = L2_MMIO + (0x00u * 4u);
    (void)run_driver(data_pte_addr, 0x00210000u | (3u << 4) | 0xEu);
    (void)run_driver(data_pte_addr, 0x00210000u | (3u << 4) | 0xAu);
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 42u, "warmup data PTE toggle must return 42");

    /* Step 2 (Part A): Toggle data PTE (L2_SEC2) and MMIO PTE (L2_MMIO) + TLBIALL + ICIALLU.
     * Both share 4 KiB page 0x000A4000 with L2_SEC1, but neither overlaps any translated code page,
     * so JIT cache MUST stay hot (0 translated_fetches on subsequent runs!). */
    FujiDynRunResult r_data = run_driver(data_pte_addr, 0x00210000u | (3u << 4) | 0xEu);
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 42u, "data PTE toggle must still return 42");
    CHECK(r_data.translated_fetches == 0u, "non-code L2 PTE write in shared 4K frame must NOT wipe JIT cache");

    FujiDynRunResult r_mmio = run_driver(mmio_pte_addr, 0x40000000u | (3u << 4) | 0x2u);
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 42u, "MMIO PTE toggle must still return 42");
    CHECK(r_mmio.translated_fetches == 0u, "MMIO L2 PTE write in shared 4K frame must NOT wipe JIT cache");

    /* Step 3 (Part B): Remap the ACTUAL code page VA 0x00100000 -> PA 0x00101000 via L2_SEC1[0] + TLBIALL + ICIALLU.
     * Because VA 0x00100000 IS a translated code page, ICIALLU MUST invalidate stale code and return 99! */
    const uint32_t code_pte_addr = L2_SEC1 + (0u * 4u);
    FujiDynRunResult r_code = run_driver(code_pte_addr, 0x00101000u | (3u << 4) | 0xEu);
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 99u, "remapped code L2 PTE + ICIALLU must execute new code (99)");
    CHECK(r_code.translated_fetches > 0u, "remapped code L2 PTE + ICIALLU must re-fetch invalidated code");

    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 26. Shared 4 KiB L2 table exact 1 KiB tracking (retains JIT on data/MMIO PTE, invalidates on code PTE)\n");
}

static void test_jit_cache_and_fastmem_invalidation_stats(FujiDynEngine* eng) {
    FujiDynJitStats s0{};
    CHECK(fuji_dyn_get_jit_stats(nullptr, &s0) == -1, "null engine must return -1");
    CHECK(fuji_dyn_get_jit_stats(eng, nullptr) == -1, "null out must return -1");
    CHECK(fuji_dyn_get_jit_stats(eng, &s0) == 0, "initial fuji_dyn_get_jit_stats");
    CHECK(s0.jit_clear_total == s0.jit_clear_iciallu + s0.jit_clear_pt_dirty +
              s0.jit_clear_sctlr_tlb + s0.jit_clear_host_api + s0.jit_clear_xcore_apply,
          "jit_clear_total must equal sum of reason breakdown");

    /* 1) Host API clear_cache increments host_api + clear_total (1 per core = 4) and fastmem_invalidate_all. */
    fuji_dyn_clear_cache(eng);
    FujiDynJitStats s1{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s1) == 0, "after host clear_cache");
    CHECK(s1.jit_clear_host_api - s0.jit_clear_host_api == 4u, "clear_cache must add 4 host_api clears (4 cores)");
    CHECK(s1.jit_clear_total - s0.jit_clear_total == 4u, "clear_cache must add 4 total clears");
    CHECK(s1.fastmem_invalidate_all_total - s0.fastmem_invalidate_all_total == 1u,
          "clear_cache must increment fastmem_invalidate_all_total");

    /* 2) Run a small ARM32 block so code page 0x00062000 is marked, then call fuji_dyn_invalidate_range. */
    const uint32_t CODE_PA = 0x00062000u;
    const uint32_t prog[] = {
        0xE3A00007u, /* mov r0, #7 */
        0xE320F003u, /* wfi */
    };
    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_set_cpsr(eng, 0, 0x000001D3u);
    CHECK(fuji_dyn_mem_write(eng, CODE_PA, prog, sizeof(prog)) == 0, "write stats prog");
    fuji_dyn_set_reg(eng, 0, 15, CODE_PA);
    FujiDynRunResult rr{};
    CHECK(fuji_dyn_run_fast(eng, 0, 1000ull, 0, 0, &rr) == 0, "run stats prog");
    CHECK(fuji_dyn_get_reg(eng, 0, 0) == 7u, "stats prog r0 == 7");

    FujiDynJitStats s2{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s2) == 0, "before invalidate_range");
    /* Re-running cached block without writes must NOT increment any invalidation counter. */
    fuji_dyn_set_reg(eng, 0, 15, CODE_PA);
    CHECK(fuji_dyn_run_fast(eng, 0, 1000ull, 0, 0, &rr) == 0, "re-run stats prog");
    FujiDynJitStats s2b{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s2b) == 0, "after cached re-run");
    CHECK(s2b.jit_clear_total == s2.jit_clear_total &&
              s2b.jit_invalidate_range_total == s2.jit_invalidate_range_total &&
              s2b.fastmem_invalidate_all_total == s2.fastmem_invalidate_all_total,
          "steady-state JIT execution must not increment invalidation counters");

    fuji_dyn_invalidate_range(eng, CODE_PA, sizeof(prog));
    FujiDynJitStats s3{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s3) == 0, "after invalidate_range");
    CHECK(s3.jit_invalidate_range_total - s2b.jit_invalidate_range_total == 1u,
          "fuji_dyn_invalidate_range must add 1 local range invalidation (Core 0 only, skipping uncompiled peers)");
    CHECK(s3.fastmem_invalidate_all_total - s2b.fastmem_invalidate_all_total == 1u,
          "fuji_dyn_invalidate_range on code page must increment fastmem_invalidate_all_total");

    /* 3) Guest self-modifying code write + ICIALLU increments jit_clear_iciallu (not pt_dirty). */
    const uint32_t SMC_PA = 0x00063000u;
    const uint32_t smc_prog[] = {
        0xE5812000u, /* str r2, [r1]           ; overwrite code word @ CODE_PA */
        0xEE070F15u, /* mcr p15, 0, r0, c7, c5, 0 (ICIALLU) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, SMC_PA, smc_prog, sizeof(smc_prog)) == 0, "write smc_prog");
    /* Re-mark CODE_PA as a translated code page first. */
    fuji_dyn_set_reg(eng, 0, 15, CODE_PA);
    CHECK(fuji_dyn_run_fast(eng, 0, 1000ull, 0, 0, &rr) == 0, "re-mark CODE_PA");
    FujiDynJitStats s4{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s4) == 0, "before smc iciallu");
    fuji_dyn_set_reg(eng, 0, 1, CODE_PA);
    fuji_dyn_set_reg(eng, 0, 2, 0xE3A00009u); /* mov r0, #9 */
    fuji_dyn_set_reg(eng, 0, 15, SMC_PA);
    CHECK(fuji_dyn_run_fast(eng, 0, 1000ull, 0, 0, &rr) == 0, "run smc iciallu");
    FujiDynJitStats s5{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s5) == 0, "after smc iciallu");
    CHECK(s5.jit_clear_iciallu > s4.jit_clear_iciallu, "SMC + ICIALLU must increment jit_clear_iciallu");
    CHECK(s5.jit_clear_total == s5.jit_clear_iciallu + s5.jit_clear_pt_dirty +
              s5.jit_clear_sctlr_tlb + s5.jit_clear_host_api + s5.jit_clear_xcore_apply,
          "jit_clear_total invariant after SMC + ICIALLU");
    CHECK(s5.fastmem_mprotect_calls > 0u, "fastmem_mprotect_calls must be tracked");
    CHECK(s5.pt_write_code_dirty_total > 0u, "prior L2 code-remap test must have incremented pt_write_code_dirty_total");

    fuji_dyn_reset_core(eng, 0);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 27. JIT cache & Fastmem invalidation telemetry (fuji_dyn_get_jit_stats exact reason breakdown)\n");
}

static void test_tlbiallis_no_dirty_pt_zero_mprotect_and_zero_jit_clear(FujiDynEngine* eng) {
    /* Phase 6 P0 #1 regression test:
     * Under 4-core SMP-MT with mixed 4 KiB L2 pages, repeated TLBIALLIS (and TLBIMVAAIS) when
     * pt_was_dirty == false MUST NOT broadcast XCORE_FASTMEM_RESYNC or XCORE_ICACHE_CLEAR,
     * triggering 0 peer mprotect() calls and 0 JIT ClearCache() calls.
     * When a real L2 PTE update DOES occur, peer cores must still strictly resync and observe
     * the new mapping (and invalidate code if a code page is remapped). */
    const uint32_t L1_BASE = 0x00090000u;
    const uint32_t L2_BASE = 0x000A8000u; /* L2 table for section 2 (0x00200000..0x002FFFFF) */
    const uint32_t C0_CODE = 0x00064000u;
    const uint32_t C1_CODE = 0x00065000u;
    const uint32_t SYNC_PA = 0x0007C000u; /* [0]=c1_ready, [4]=c0_done, [8]=c1_read_val, [12]=c1_iters */

    std::vector<uint32_t> l1(4096u, 0u);
    l1[0] = 0x00000000u | (3u << 10) | 0xEu; /* Section 0: identity RW Normal */
    l1[1] = 0x00100000u | (3u << 10) | 0xEu; /* Section 1: identity RW Normal */
    l1[2] = L2_BASE | 0x1u;                  /* Section 2: mixed 4 KiB L2 pages! */
    l1[3] = 0x00300000u | (3u << 10) | 0xEu;
    CHECK(fuji_dyn_mem_write(eng, L1_BASE, l1.data(), static_cast<uint32_t>(l1.size() * 4u)) == 0, "write L1 t28");

    /* Create alternating RW / RO / NONE 4 KiB pages inside section 2 (mixed L2 section) */
    std::vector<uint32_t> l2(256u, 0u);
    for (uint32_t i = 0u; i < 256u; ++i) {
        if ((i & 3u) == 0u) {
            l2[i] = (0x00200000u + (i << 12)) | (3u << 4) | 0xEu; /* RW */
        } else if ((i & 3u) == 1u) {
            l2[i] = (0x00200000u + (i << 12)) | (1u << 9) | (3u << 4) | 0xEu; /* RO */
        } else {
            l2[i] = 0u; /* unmapped */
        }
    }
    /* Seed distinct data at PA 0x00200000 (0x11112222) and PA 0x00204000 (0x33334444) */
    const uint32_t v_old = 0x11112222u, v_new = 0x33334444u;
    CHECK(fuji_dyn_mem_write(eng, L2_BASE, l2.data(), static_cast<uint32_t>(l2.size() * 4u)) == 0, "write L2 t28");
    CHECK(fuji_dyn_mem_write(eng, 0x00200000u, &v_old, 4u) == 0, "write old data");
    CHECK(fuji_dyn_mem_write(eng, 0x00204000u, &v_new, 4u) == 0, "write new data");

    /* Core 0: wait until [r4+0] != 0, then execute r5 iterations of TLBIALLIS + TLBIMVAAIS, set [r4+4]=1, WFI */
    const uint32_t prog0[] = {
        0xE5940000u, /* 0: ldr r0, [r4, #0]  ; wait for core 1 ready */
        0xE3500000u, /* 4: cmp r0, #0 */
        0x0AFFFFFCu, /* 8: beq 0 */
        0xE3560000u, /* 12: cmp r6, #0       ; optional PTE write (r6=pte_addr, r7=pte_val) */
        0x0A000001u, /* 16: beq 28 */
        0xE5867000u, /* 20: str r7, [r6] */
        0xF57FF04Fu, /* 24: dsb sy */
        /* loop: */
        0xE3550000u, /* 28: cmp r5, #0 */
        0x0A000004u, /* 32: beq done (56) */
        0xEE080F13u, /* 36: mcr p15, 0, r0, c8, c3, 0 (TLBIALLIS) */
        0xEE081F33u, /* 40: mcr p15, 0, r1, c8, c3, 1 (TLBIMVAAIS, r1=0x00200000) */
        0xF57FF04Fu, /* 44: dsb sy */
        0xE2455001u, /* 48: sub r5, r5, #1 */
        0xEAFFFFF8u, /* 52: b loop (28) */
        /* done: */
        0xE3A00001u, /* 56: mov r0, #1 */
        0xE5840004u, /* 60: str r0, [r4, #4] */
        0xE320F003u, /* 64: wfi */
    };
    /* Core 1: set [r4+0]=1, spin reading [r4+4] and incrementing [r4+12] until [r4+4]!=0, then read [0x00200000] -> [r4+8], WFI */
    const uint32_t prog1[] = {
        0xE3A00001u, /* 0: mov r0, #1 */
        0xE5840000u, /* 4: str r0, [r4, #0] */
        /* spin: */
        0xE594200Cu, /* 8: ldr r2, [r4, #12] */
        0xE2822001u, /* 12: add r2, r2, #1 */
        0xE584200Cu, /* 16: str r2, [r4, #12] */
        0xE5940004u, /* 20: ldr r0, [r4, #4] */
        0xE3500000u, /* 24: cmp r0, #0 */
        0x0AFFFFF9u, /* 28: beq spin (8) */
        0xE5913000u, /* 32: ldr r3, [r1]     ; read VA 0x00200000 */
        0xE5843008u, /* 36: str r3, [r4, #8] */
        0xE320F003u, /* 40: wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, C0_CODE, prog0, sizeof(prog0)) == 0, "write prog0 t28");
    CHECK(fuji_dyn_mem_write(eng, C1_CODE, prog1, sizeof(prog1)) == 0, "write prog1 t28");

    auto setup_cores = [&](uint32_t iters, uint32_t pte_addr, uint32_t pte_val) {
        const uint32_t zeros[4] = {0u, 0u, 0u, 0u};
        CHECK(fuji_dyn_mem_write(eng, SYNC_PA, zeros, sizeof(zeros)) == 0, "zero sync t28");
        for (uint32_t c = 0u; c < 2u; ++c) {
            fuji_dyn_reset_core(eng, c);
            fuji_dyn_set_cpsr(eng, c, 0x000001D3u);
            fuji_dyn_set_cp15(eng, c, 0, 2, 0, 0, L1_BASE);
            fuji_dyn_set_cp15(eng, c, 0, 2, 0, 2, 0u);
            fuji_dyn_set_cp15(eng, c, 0, 3, 0, 0, 0xFFFFFFFFu);
            fuji_dyn_set_cp15(eng, c, 0, 1, 0, 0, 0x00C5087Du);
            fuji_dyn_set_reg(eng, c, 1, 0x00200000u);
            fuji_dyn_set_reg(eng, c, 4, SYNC_PA);
        }
        fuji_dyn_set_reg(eng, 0, 5, iters);
        fuji_dyn_set_reg(eng, 0, 6, pte_addr);
        fuji_dyn_set_reg(eng, 0, 7, pte_val);
        fuji_dyn_set_reg(eng, 0, 15, C0_CODE);
        fuji_dyn_set_reg(eng, 1, 15, C1_CODE);
    };

    auto run_mt_pair = [&]() {
        FujiDynClusterRequest creq{};
        creq.max_total_ticks = 200000u;
        creq.start_vtick = 0u;
        creq.runnable_mask = 0x3u;
        creq.irq_pending_mask = 0u;
        creq.start_core = 0u;
        creq.start_used = 0u;
        creq.quantum = 2048u;
        FujiDynClusterResult cres{};
        CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "mt t28 run");
        CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "mt t28 must reach ALL_WAITING");
    };

    fuji_dyn_set_smp_host_threads(eng, 1u);
    /* Warm up MMU/Fastmem & JIT on both cores */
    setup_cores(1u, 0u, 0u);
    run_mt_pair();
    CHECK(read_u32(eng, SYNC_PA + 8u) == v_old, "warmup core1 read must see v_old");

    /* Part A: 32 rounds of TLBIALLIS + TLBIMVAAIS in SMP-MT with pt_was_dirty == false.
     * MUST trigger ZERO mprotect() calls and ZERO JIT ClearCache() calls! */
    const uint32_t zeros[4] = {0u, 0u, 0u, 0u};
    CHECK(fuji_dyn_mem_write(eng, SYNC_PA, zeros, sizeof(zeros)) == 0, "zero sync part A");
    fuji_dyn_set_reg(eng, 0, 5, 32u);
    fuji_dyn_set_reg(eng, 0, 6, 0u);
    fuji_dyn_set_reg(eng, 0, 15, C0_CODE);
    fuji_dyn_set_reg(eng, 1, 15, C1_CODE);

    FujiDynJitStats st0{};
    CHECK(fuji_dyn_get_jit_stats(eng, &st0) == 0, "stats before clean TLBIALLIS");
    run_mt_pair();
    FujiDynJitStats st1{};
    CHECK(fuji_dyn_get_jit_stats(eng, &st1) == 0, "stats after clean TLBIALLIS");
    CHECK(read_u32(eng, SYNC_PA + 8u) == v_old, "part A core1 read must still see v_old");
    CHECK(st1.fastmem_mprotect_calls == st0.fastmem_mprotect_calls,
          "repeated TLBIALLIS/TLBIMVAAIS with clean PT must trigger 0 mprotect() calls");
    CHECK(st1.jit_clear_total == st0.jit_clear_total,
          "repeated TLBIALLIS/TLBIMVAAIS with clean PT must trigger 0 JIT clears");

    /* Part B: Remap VA 0x00200000 -> PA 0x00204000 via L2[0] + TLBIALLIS in SMP-MT.
     * Peer core 1 MUST resync and read v_new (0x33334444) while keeping mprotect delta tiny (no full 256-page storm)! */
    CHECK(fuji_dyn_mem_write(eng, SYNC_PA, zeros, sizeof(zeros)) == 0, "zero sync part B");
    fuji_dyn_set_reg(eng, 0, 5, 1u);
    fuji_dyn_set_reg(eng, 0, 6, L2_BASE);
    fuji_dyn_set_reg(eng, 0, 7, 0x00204000u | (3u << 4) | 0xEu);
    fuji_dyn_set_reg(eng, 0, 15, C0_CODE);
    fuji_dyn_set_reg(eng, 1, 15, C1_CODE);
    FujiDynJitStats st2{};
    CHECK(fuji_dyn_get_jit_stats(eng, &st2) == 0, "stats before dirty L2 TLBIALLIS");
    run_mt_pair();
    FujiDynJitStats st3{};
    CHECK(fuji_dyn_get_jit_stats(eng, &st3) == 0, "stats after dirty L2 TLBIALLIS");
    CHECK(read_u32(eng, SYNC_PA + 8u) == v_new, "part B core1 MUST observe remapped L2 data page (v_new)");
    CHECK(st3.jit_clear_total == st2.jit_clear_total, "non-code L2 remap + TLBIALLIS must NOT wipe JIT cache");
    CHECK((st3.fastmem_mprotect_calls - st2.fastmem_mprotect_calls) <= 16u,
          "single 4 KiB L2 PTE update must NOT re-mprotect the entire mixed section");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 28. SMP-MT clean TLBIALLIS/TLBIMVAAIS = 0 mprotect & 0 JIT clears; dirty L2 PTE = O(1) resync (%llu mprotect)\n",
                (unsigned long long)(st3.fastmem_mprotect_calls - st2.fastmem_mprotect_calls));
}

static void test_mmio_rw_mirror_passive_writes_and_timed_busy_reads(FujiDynEngine* eng, TestMmioState* mmio) {
    /* Phase 7 Track A Self-Test #29:
     * Verify fuji_dyn_register_mmio_rw_mirror() lock-free passive 32-bit writes, trigger-slot upcalls,
     * sub-word write upcalls, write_value_max validation fallthrough, and vtick-timed busy-read completion
     * (both auto-expire without upcall AND upcall-on-expire). */
    const uint32_t CODE_BASE = 0x00068000u;
    const uint32_t MMIO_BASE = 0x4000C000u;

    struct alignas(8) RwMirrorBlock {
        FujiDynMmioMirrorHeader hdr;
        FujiDynMmioMirrorSlot slots[4];
    } block{};
    block.hdr.valid_mask = 0xFu;
    block.hdr.slot_count = 4u;
    block.slots[0] = FujiDynMmioMirrorSlot{0x00u, 4u, 0u, 0u}; /* passive RW u32 (with write_value_max=511) */
    block.slots[1] = FujiDynMmioMirrorSlot{0x04u, 4u, 0x100u, 0u}; /* trigger slot (writable=0) */
    block.slots[2] = FujiDynMmioMirrorSlot{0x08u, 4u, 2u, 0u}; /* timed-busy auto-expire (upcall_on_expire=0) */
    block.slots[3] = FujiDynMmioMirrorSlot{0x0Cu, 4u, 2u, 0u}; /* timed-busy upcall-on-expire (upcall_on_expire=1) */

    alignas(8) FujiDynMmioRwControl ctrl{};
    ctrl.writable_mask = 0x1u; /* ONLY slot 0 is passively writable */
    ctrl.dirty_mask = 0u;
    ctrl.timed_mask = 0x4u;    /* slot 2 timed busy until vtick 120 */
    ctrl.timed_until_vtick = 120u;
    ctrl.timed_expired_value = 0u;
    ctrl.timed_upcall_on_expire = 0u;
    ctrl.write_value_max = 511u;

    fuji_dyn_clear_mmio_mirrors(eng);
    CHECK(fuji_dyn_register_mmio_rw_mirror(eng, MMIO_BASE, 0x40u, &block, &ctrl) == 0, "register rw mirror");

    /* Part A: passive write 511 (0 upcalls), readback (0 upcalls), write 512 (>max -> upcall!),
     * sub-word strh to slot 0 (upcall!), trigger write to slot 1 (upcall!), timed auto-expire poll on slot 2 (0 upcalls!). */
    const uint32_t progA[] = {
        0xE3A00F7Fu, /* mov  r0, #508 (valid <= 511) */
        0xE2800003u, /* add  r0, r0, #3 -> r0 = 511 */
        0xE58A0000u, /* str  r0, [r10, #0]  ; passive RW mirror hit (0 upcalls!) */
        0xE59A1000u, /* ldr  r1, [r10, #0]  ; immediate readback == 511 (0 upcalls!) */
        0xE2802001u, /* add  r2, r0, #1 -> r2 = 512 (> write_value_max) */
        0xE58A2000u, /* str  r2, [r10, #0]  ; exceeds max -> upcall write #1 */
        0xE1CA00B0u, /* strh r0, [r10, #0]  ; sub-word width mismatch -> upcall write #2 */
        0xE58A0004u, /* str  r0, [r10, #4]  ; trigger slot (writable=0) -> upcall write #3 */
        /* Poll slot 2 until value == 0 (auto-expires at vtick 120 with 0 upcalls!) */
        0xE59A3008u, /* poll: ldr r3, [r10, #8] */
        0xE3530000u, /* cmp r3, #0 */
        0x1AFFFFFCu, /* bne poll */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, CODE_BASE, progA, sizeof(progA)) == 0, "write progA t29");
    fuji_dyn_clear_cache(eng);

    mmio->write_count = 0;
    mmio->read_count = 0;
    fuji_dyn_reset_mmio_stats(eng);
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_set_reg(eng, 0u, 10u, MMIO_BASE);
    fuji_dyn_set_reg(eng, 0u, 15u, CODE_BASE);

    FujiDynRunResult resA{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 2000u, 100u, 0u, &resA) == 0, "run progA t29");
    CHECK(resA.stop_reason == FUJI_DYN_STOP_WFI, "progA t29 must reach WFI");
    CHECK(fuji_dyn_get_reg(eng, 0u, 1u) == 511u, "passive write readback must be 511");
    CHECK(fuji_dyn_get_reg(eng, 0u, 3u) == 0u, "timed auto-expire poll must observe 0");
    CHECK((ctrl.dirty_mask & 1u) == 1u, "passive write must set dirty_mask bit 0");
    CHECK(block.slots[0].value == 511u, "backing slot 0 must hold 511");
    CHECK(mmio->write_count == 3, "expected exactly 3 upcall writes (max overflow + subword + trigger)");
    CHECK(mmio->read_count == 0, "expected 0 upcall reads during timed auto-expire poll");
    CHECK(resA.fast_mmio_hits >= 5u, "expected >=5 native mirror hits (write + readback + >=3 busy polls + expired read)");

    /* Part B: timed_upcall_on_expire = 1 on slot 3: returns 2 (busy) while vtick < 220 with 0 upcalls,
     * then falls through to Java ONCE when vtick >= 220 (test_mmio_read returns 0xCAFEC00C != 2 -> loop exits!). */
    ctrl.timed_mask = 0x8u; /* slot 3 */
    ctrl.timed_until_vtick = 220u;
    ctrl.timed_upcall_on_expire = 1u;
    const uint32_t progB[] = {
        0xE59A400Cu, /* poll: ldr r4, [r10, #12] */
        0xE3540002u, /* cmp r4, #2 */
        0x0AFFFFFCu, /* beq poll */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, CODE_BASE + 0x100u, progB, sizeof(progB)) == 0, "write progB t29");
    fuji_dyn_clear_cache(eng);
    mmio->read_count = 0;
    mmio->write_count = 0;
    fuji_dyn_reset_mmio_stats(eng);
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_set_reg(eng, 0u, 10u, MMIO_BASE);
    fuji_dyn_set_reg(eng, 0u, 15u, CODE_BASE + 0x100u);

    FujiDynRunResult resB{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 2000u, 200u, 0u, &resB) == 0, "run progB t29");
    CHECK(resB.stop_reason == FUJI_DYN_STOP_WFI, "progB t29 must reach WFI");
    CHECK(fuji_dyn_get_reg(eng, 0u, 4u) == (0xCAFE0000u | ((MMIO_BASE + 12u) & 0xFFFFu)),
          "timed upcall-on-expire must observe Java upcall value");
    CHECK(mmio->read_count == 1, "expected EXACTLY 1 upcall read on timed expiration");
    CHECK(resB.fast_mmio_hits >= 5u, "expected >=5 busy-poll mirror hits before expiration");

    CHECK(fuji_dyn_unregister_mmio_mirror(eng, MMIO_BASE) == 0, "unregister rw mirror");
    fuji_dyn_clear_mmio_mirrors(eng);
    fuji_dyn_reset_core(eng, 0u);
    std::printf("  [PASS] 29. RW_MMIO passive writes (0 upcalls, dirty_mask, max/subword/trigger fallthrough) + timed-busy reads (auto-expire=0 upcalls, expire-upcall=1)\n");
}

struct MtLockFreeMmioCtx {
    volatile uint32_t* mirror_slot0_ptr = nullptr;
    uint32_t target_val = 0u;
    std::atomic<bool> observed_concurrent_progress{false};
    std::atomic<uint32_t> owner_writes{0u};
};

static uint64_t mt_lockfree_mmio_read(void* /*user*/, uint32_t /*addr*/, uint32_t /*size*/) {
    return 0u;
}

static void mt_lockfree_mmio_write(void* user, uint32_t addr, uint32_t /*size*/, uint64_t /*val*/) {
    auto* ctx = static_cast<MtLockFreeMmioCtx*>(user);
    ctx->owner_writes.fetch_add(1u, std::memory_order_relaxed);
    if (addr == 0x40008000u && ctx->mirror_slot0_ptr != nullptr) {
        /* While Core 0 is inside mmio_write_cb holding gic_lock, Core 1 must still execute
         * non-GIC passive RW mirror reads & writes completely lock-free! */
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        while (std::chrono::steady_clock::now() < deadline) {
            if (std::atomic_ref<uint32_t>(*const_cast<uint32_t*>(ctx->mirror_slot0_ptr))
                    .load(std::memory_order_acquire) >= ctx->target_val) {
                ctx->observed_concurrent_progress.store(true, std::memory_order_release);
                break;
            }
            std::this_thread::yield();
        }
    }
}

static void test_smp_mt_non_gic_mmio_mirror_lock_free(FujiDynEngine* eng, TestMmioState* orig_mmio) {
    /* Verify that under SMP-MT, a worker core executing passive RW MMIO mirror reads & writes
     * to a non-GIC address never contends on gic_lock even while Core 0 is inside a slow MMIO upcall. */
    constexpr uint32_t CODE_C0 = 0x001D0000u;
    constexpr uint32_t CODE_C1 = 0x001D0100u;
    constexpr uint32_t OWNER_MMIO = 0x40008000u;
    constexpr uint32_t MIRROR_BASE = 0x40009000u;
    constexpr uint32_t TARGET_ITERS = 2000u;

    alignas(16) struct {
        FujiDynMmioMirrorHeader hdr;
        FujiDynMmioMirrorSlot slots[2];
    } block{};
    block.hdr.valid_mask = 0x3u;
    block.hdr.slot_count = 2u;
    block.slots[0] = {0u, 4u, 0u, 0u};
    block.slots[1] = {4u, 4u, 0x12345678u, 0u};

    alignas(16) FujiDynMmioRwControl ctrl{};
    ctrl.writable_mask = 0x1u; /* slot 0 passive RW; slot 1 passive RO */
    ctrl.dirty_mask = 0u;
    ctrl.write_value_max = 0u;

    CHECK(fuji_dyn_register_mmio_rw_mirror(eng, MIRROR_BASE, 16u, &block, &ctrl) == 0,
          "register rw mirror t30");

    /* Core 0: str r1, [r0] (triggers slow owner MMIO callback); wfi */
    const uint32_t prog0[] = {
        0xE5801000u, /* str r1, [r0] */
        0xE320F003u, /* wfi */
    };
    /* Core 1: loop TARGET_ITERS times: add r1, r1, #1; str r1, [r0]; ldr r2, [r0, #4]; cmp r1, r3; bne loop; wfi */
    const uint32_t prog1[] = {
        0xE2811001u, /* add r1, r1, #1 */
        0xE5801000u, /* str r1, [r0] (passive RW mirror write) */
        0xE5902004u, /* ldr r2, [r0, #4] (passive RO mirror read) */
        0xE1510003u, /* cmp r1, r3 */
        0x1AFFFFFAu, /* bne loop */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, CODE_C0, prog0, sizeof(prog0)) == 0, "write prog0 t30");
    CHECK(fuji_dyn_mem_write(eng, CODE_C1, prog1, sizeof(prog1)) == 0, "write prog1 t30");

    MtLockFreeMmioCtx ctx{};
    ctx.mirror_slot0_ptr = &block.slots[0].value;
    ctx.target_val = TARGET_ITERS;

    fuji_dyn_set_mmio_callbacks(eng, mt_lockfree_mmio_read, mt_lockfree_mmio_write, &ctx);
    fuji_dyn_set_smp_host_threads(eng, 1u);
    fuji_dyn_clear_cache(eng);
    fuji_dyn_reset_mmio_stats(eng);

    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_set_reg(eng, 0u, 0u, OWNER_MMIO);
    fuji_dyn_set_reg(eng, 0u, 1u, 1u);
    fuji_dyn_set_reg(eng, 0u, 15u, CODE_C0);

    fuji_dyn_set_reg(eng, 1u, 0u, MIRROR_BASE);
    fuji_dyn_set_reg(eng, 1u, 1u, 0u);
    fuji_dyn_set_reg(eng, 1u, 3u, TARGET_ITERS);
    fuji_dyn_set_reg(eng, 1u, 15u, CODE_C1);

    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 200000u;
    creq.start_vtick = 0u;
    creq.runnable_mask = 0x3u;
    creq.irq_pending_mask = 0u;
    creq.start_core = 0u;
    creq.start_used = 0u;
    creq.quantum = 1024u;
    creq.wfe_waiting_mask = (0xCu << 4);
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "cluster_run t30");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t30 both cores must reach WFI");
    CHECK(ctx.observed_concurrent_progress.load(std::memory_order_acquire),
          "Core 1 passive RW mirror must progress lock-free while Core 0 holds gic_lock in mmio_write_cb");
    CHECK(ctx.owner_writes.load(std::memory_order_relaxed) == 1u, "only Core 0 write should upcall");
    CHECK(block.slots[0].value == TARGET_ITERS, "slot 0 must equal TARGET_ITERS");
    CHECK((ctrl.dirty_mask & 1u) == 1u, "dirty_mask bit 0 must be set");
    CHECK(fuji_dyn_get_reg(eng, 1u, 2u) == 0x12345678u, "Core 1 RO mirror readback must match");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    fuji_dyn_set_mmio_callbacks(eng, test_mmio_read, test_mmio_write, orig_mmio);
    CHECK(fuji_dyn_unregister_mmio_mirror(eng, MIRROR_BASE) == 0, "unregister rw mirror t30");
    fuji_dyn_clear_mmio_mirrors(eng);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    std::printf("  [PASS] 30. SMP-MT lock-free non-GIC RW/RO MMIO mirror concurrency while owner holds gic_lock\n");
}

static void test_inline_timer_writes_and_bitmask_rw_flag(FujiDynEngine* eng, TestMmioState* mmio) {
    /* 1) Bitmask RW mirror validation: allowed bits pass lock-free, disallowed fall back */
    constexpr uint32_t MASK_BASE = 0x40003000u;
    struct {
        FujiDynMmioMirrorHeader hdr{};
        FujiDynMmioMirrorSlot slots[1]{};
    } blk{};
    blk.hdr.valid_mask = 1ull;
    blk.hdr.slot_count = 1u;
    blk.slots[0] = FujiDynMmioMirrorSlot{0x00u, 4u, 0u, 0u};
    FujiDynMmioRwControl rw{};
    rw.writable_mask = 1ull;
    rw.write_value_max = 0x1F1F1F1Fu;
    rw.rw_flags = FUJI_DYN_MMIO_RW_FLAG_WRITE_ALLOWED_BITMASK;
    CHECK(fuji_dyn_register_mmio_rw_mirror(eng, MASK_BASE, 0x10u, &blk, &rw) == 0, "reg bitmask mirror");

    /* 2) Native soc-timer write fastpath + GIC inline IRQ */
    constexpr uint32_t GICD_BASE = 0x40008000u;
    constexpr uint32_t GICC_BASE = 0x40009000u;
    constexpr uint32_t TMR_BASE = 0x40004000u;
    FujiDynGicShadow gic{};
    gic.active = 1u;
    gic.core_count = 1u;
    gic.dist_ctrl = 1u;
    gic.cores[0].cpu_ctrl = 1u;
    gic.cores[0].pmr = 0xFFu;
    gic.shared_edge[0] = (1ull << 48);
    gic.shared_enabled[0] = (1ull << 48);
    gic.target_core_bits[0][0] = (1ull << 48);
    gic.shared_targets[48 - 32] = 1u;

    FujiDynTimerShadow tsh{};
    tsh.active = 1u;
    FujiDynTimerIrqShadow tirq{};
    tirq.active = 3u;
    for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) tirq.irq_routes[i] = -1;
    tirq.irq_routes[7] = 48;
    tirq.next_other_deadline = 0xFFFFFFFFFFFFFFFFull;

    fuji_dyn_set_gic_shadow_ptr(eng, GICD_BASE, GICC_BASE, &gic);
    fuji_dyn_set_timer_shadow_ptr(eng, TMR_BASE, &tsh);
    fuji_dyn_set_timer_irq_shadow_ptr(eng, &tsh, &tirq);

    mmio->write_count = 0u;
    const uint32_t CODE = 0x0001E000u;
    const uint32_t prog[] = {
        /* 0x00 */ 0xE59F0030u, /* ldr r0, [pc, #48] ; 0x38 MASK_BASE */
        /* 0x04 */ 0xE59F1030u, /* ldr r1, [pc, #48] ; 0x3C 0x12031F01 */
        /* 0x08 */ 0xE5801000u, /* str r1, [r0] */
        /* 0x0C */ 0xE3A02202u, /* mov r2, #0x20000000 */
        /* 0x10 */ 0xE5802000u, /* str r2, [r0] */
        /* 0x14 */ 0xE59F3024u, /* ldr r3, [pc, #36] ; 0x40 TMR_BASE */
        /* 0x18 */ 0xE3A04032u, /* mov r4, #50 */
        /* 0x1C */ 0xE583404Cu, /* str r4, [r3, #0x4C] ; ch7 reload */
        /* 0x20 */ 0xE3A04014u, /* mov r4, #20 */
        /* 0x24 */ 0xE5834048u, /* str r4, [r3, #0x48] ; ch7 load */
        /* 0x28 */ 0xE59F4014u, /* ldr r4, [pc, #20] ; 0x44 0x00800080 */
        /* 0x2C */ 0xE5834000u, /* str r4, [r3, #0x00] ; ch7 enable -> short deadline triggers resched */
        /* 0x30 */ 0xE320F003u, /* wfi */
        /* 0x34 */ 0xEAFFFFFDu, /* b wfi */
        /* 0x38 */ MASK_BASE,
        /* 0x3C */ 0x12031F01u,
        /* 0x40 */ TMR_BASE,
        /* 0x44 */ 0x00800080u,
    };
    CHECK(fuji_dyn_mem_write(eng, CODE, prog, sizeof(prog)) == 0, "write prog t32");
    fuji_dyn_clear_cache(eng);
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_set_cpsr(eng, 0u, FUJI_DYN_MODE_SVC | 0x40u);
    fuji_dyn_set_reg(eng, 0u, 15u, CODE);

    FujiDynClusterRequest req{};
    req.max_total_ticks = 200u;
    req.start_vtick = 1000u;
    req.runnable_mask = 0x1u;
    req.quantum = 64u;
    FujiDynClusterResult res{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &req, &res) == 0, "cluster t32");
    CHECK(res.stop_reason == FUJI_DYN_STOP_IRQ, "t32 expected STOP_IRQ on inline timer fire");
    CHECK(mmio->write_count == 1u, "only invalid bitmask write (0x20000000) should upcall");
    CHECK((rw.dirty_mask & 1ull) == 1ull && blk.slots[0].value == 0x12031F01u, "valid bitmask write missed mirror");
    CHECK(tsh.channels[7].reload == 50ull && tsh.channels[7].stored == 20ull && tsh.channels[7].enabled == 1u,
          "native timer write shadow state mismatch");
    CHECK((tsh.reserved & 3u) == 3u, "native timer write dirty bits not set");
    CHECK(tirq.fired_periods[7] >= 1ull, "native armed ch7 must fire inline within quantum");

    fuji_dyn_unregister_mmio_mirror(eng, MASK_BASE);
    fuji_dyn_clear_timer_irq_shadow(eng);
    fuji_dyn_clear_timer_shadow(eng);
    fuji_dyn_clear_gic_shadow(eng);
    fuji_dyn_reset_core(eng, 0u);
    std::printf("  [PASS] 32. Native inline timer writes + bitmask RW mirror flag\n");
}

static void test_inline_timer_due_at_vtick_wfi_and_mt_race(FujiDynEngine* eng, TestMmioState* mmio) {
    constexpr uint32_t GICD_BASE = 0x40008000u;
    constexpr uint32_t GICC_BASE = 0x40009000u;
    constexpr uint32_t TMR_BASE = 0x40004000u;

    FujiDynGicShadow gic{};
    auto reset_gic = [&]() {
        gic = FujiDynGicShadow{};
        gic.active = 1u;
        gic.core_count = 4u;
        gic.dist_ctrl = 1u;
        for (uint32_t c = 0u; c < 4u; ++c) {
            gic.cores[c].cpu_ctrl = 1u;
            gic.cores[c].pmr = 0xFFu;
        }
        gic.shared_edge[0] = (1ull << 48);
        gic.shared_enabled[0] = (1ull << 48);
        gic.target_core_bits[3][0] = (1ull << 48);
        gic.shared_targets[48 - 32] = (1u << 3); /* Target Core 3 */
        fuji_dyn_set_gic_shadow_ptr(eng, GICD_BASE, GICC_BASE, &gic);
    };
    reset_gic();

    FujiDynTimerShadow tsh{};
    tsh.active = 1u;
    FujiDynTimerIrqShadow tirq{};
    for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) tirq.irq_routes[i] = -1;
    tirq.irq_routes[7] = 48;
    tirq.irq_routes[6] = -1; /* Intentionally unrouted for fallback check */
    tirq.next_other_deadline = 0xFFFFFFFFFFFFFFFFull;

    fuji_dyn_set_timer_shadow_ptr(eng, TMR_BASE, &tsh);
    fuji_dyn_set_timer_irq_shadow_ptr(eng, &tsh, &tirq);
    fuji_dyn_set_vtick_divider(eng, 7u);
    fuji_dyn_set_smp_host_threads(eng, 1u);

    const uint32_t WFI_IDLE_CODE = 0x0001F000u;
    const uint32_t wfi_idle_prog[] = {
        0xE320F003u, /* wfi */
        0xEAFFFFFDu, /* b wfi */
    };
    const uint32_t MT_WORKER_CODE = 0x0001F020u;
    const uint32_t mt_worker_prog[] = {
        0xE3A00018u, /* mov r0, #24 */
        0xE2500001u, /* subs r0, r0, #1 */
        0x1AFFFFFDu, /* bne -12 */
        0xE320F003u, /* wfi */
        0xEAFFFFFDu, /* b -12 */
    };
    const uint32_t CORE3_DUE_CODE = 0x0001F040u;
    const uint32_t core3_due_prog[] = {
        /* 0x00 */ 0xE59F302Cu, /* ldr r3, [pc, #44] ; 0x34 TMR_BASE */
        /* 0x04 */ 0xE3A04064u, /* mov r4, #100 */
        /* 0x08 */ 0xE583404Cu, /* str r4, [r3, #0x4C] ; ch7 reload = 100 */
        /* 0x0C */ 0xE3A04000u, /* mov r4, #0 */
        /* 0x10 */ 0xE5834048u, /* str r4, [r3, #0x48] ; ch7 load = 0 (dl = now + 1) */
        /* 0x14 */ 0xE59F401Cu, /* ldr r4, [pc, #28] ; 0x38 0x00800080 */
        /* 0x18 */ 0xE5834000u, /* str r4, [r3, #0x00] ; ch7 enable */
        /* 0x1C */ 0xE3A00014u, /* mov r0, #20 ; advance vtick >= dl before WFI */
        /* 0x20 */ 0xE2500001u, /* subs r0, r0, #1 */
        /* 0x24 */ 0x1AFFFFFDu, /* bne 0x20 */
        /* 0x28 */ 0xE320F003u, /* wfi */
        /* 0x2C */ 0xEAFFFFFDu, /* b 0x28 */
        /* 0x30 */ 0xE1A00000u, /* nop */
        /* 0x34 */ TMR_BASE,
        /* 0x38 */ 0x00800080u,
    };
    const uint32_t CORE3_UNROUTED_CODE = 0x0001F090u;
    const uint32_t core3_unrouted_prog[] = {
        /* 0x00 */ 0xE59F3020u, /* ldr r3, [pc, #32] ; 0x28 TMR_BASE */
        /* 0x04 */ 0xE3A04064u, /* mov r4, #100 */
        /* 0x08 */ 0xE5834044u, /* str r4, [r3, #0x44] ; ch6 reload = 100 */
        /* 0x0C */ 0xE3A04001u, /* mov r4, #1 */
        /* 0x10 */ 0xE5834040u, /* str r4, [r3, #0x40] ; ch6 load = 1 (dl = now + 2) */
        /* 0x14 */ 0xE59F4010u, /* ldr r4, [pc, #16] ; 0x2C 0x00400040 */
        /* 0x18 */ 0xE5834000u, /* str r4, [r3, #0x00] ; ch6 enable */
        /* 0x1C */ 0xE320F003u, /* wfi */
        /* 0x20 */ 0xEAFFFFFDu, /* b 0x1C */
        /* 0x24 */ 0xE1A00000u, /* nop */
        /* 0x28 */ TMR_BASE,
        /* 0x2C */ 0x00400040u,
    };
    CHECK(fuji_dyn_mem_write(eng, WFI_IDLE_CODE, wfi_idle_prog, sizeof(wfi_idle_prog)) == 0, "write wfi idle t33");
    CHECK(fuji_dyn_mem_write(eng, MT_WORKER_CODE, mt_worker_prog, sizeof(mt_worker_prog)) == 0, "write mt worker t33");
    CHECK(fuji_dyn_mem_write(eng, CORE3_DUE_CODE, core3_due_prog, sizeof(core3_due_prog)) == 0, "write c3 due t33");
    CHECK(fuji_dyn_mem_write(eng, CORE3_UNROUTED_CODE, core3_unrouted_prog, sizeof(core3_unrouted_prog)) == 0, "write c3 unrouted t33");
    fuji_dyn_clear_cache(eng);

    /* Case A: Core 3 runs alone (cores 0..2 already WFI), active=1 (WFI time-skip OFF), vtick reaches ch7 dl before WFI */
    std::memset(tsh.channels, 0, sizeof(tsh.channels));
    tsh.reserved = 0u;
    tirq.active = 1u;
    tirq.dirty = 0u;
    std::memset(tirq.fired_periods, 0, sizeof(tirq.fired_periods));
    mmio->write_count = 0u;
    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cpsr(eng, c, FUJI_DYN_MODE_SVC | 0x40u);
        fuji_dyn_set_reg(eng, c, 15u, (c == 3u) ? CORE3_DUE_CODE : WFI_IDLE_CODE);
    }
    FujiDynClusterRequest req{};
    req.max_total_ticks = 200u;
    req.start_vtick = 5861740u;
    req.runnable_mask = 0x8u; /* Only Core 3 runnable */
    req.start_core = 3u;
    req.quantum = 1024u;
    req.wfe_waiting_mask = 0x70u; /* Cores 0..2 in WFI */
    FujiDynClusterResult res{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &req, &res) == 0, "cluster t33 A");
    CHECK(res.stop_reason == FUJI_DYN_STOP_IRQ, "t33 Case A must fire due ch7 on WFI and raise STOP_IRQ instead of STOP_ALL_WAITING");
    CHECK(res.active_core == 3u, "t33 Case A expected core 3 active after IRQ wakeup");
    CHECK(tirq.fired_periods[7] >= 1ull, "t33 Case A ch7 must fire inline");
    CHECK(tsh.channels[7].deadline > res.virtual_tick, "t33 Case A ch7 deadline must advance past virtual_tick");
    CHECK(mmio->write_count == 0u, "t33 Case A expected 0 Java write upcalls for inline ch7");

    /* Case B: All 4 cores active under smpHostThreads=1 & vtick_divider=7, Core 3 arms ch7 load=0 and hits WFI */
    std::memset(tsh.channels, 0, sizeof(tsh.channels));
    tsh.reserved = 0u;
    tirq.active = 3u;
    tirq.dirty = 0u;
    std::memset(tirq.fired_periods, 0, sizeof(tirq.fired_periods));
    reset_gic();
    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cpsr(eng, c, FUJI_DYN_MODE_SVC | 0x40u);
        fuji_dyn_set_reg(eng, c, 15u, (c == 3u) ? CORE3_DUE_CODE : MT_WORKER_CODE);
    }
    FujiDynClusterRequest req_b{};
    req_b.max_total_ticks = 4096u;
    req_b.start_vtick = 5861740u;
    req_b.runnable_mask = 0xFu;
    req_b.start_core = 0u;
    req_b.quantum = 1024u;
    FujiDynClusterResult res_b{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &req_b, &res_b) == 0, "cluster t33 B");
    CHECK(res_b.stop_reason != FUJI_DYN_STOP_ALL_WAITING, "t33 Case B MT race must not strand due ch7 in STOP_ALL_WAITING");
    CHECK(tirq.fired_periods[7] >= 1ull && tsh.channels[7].deadline > res_b.virtual_tick,
          "t33 Case B expected ch7 inline fire and future deadline");

    /* Case C: Unrouted ch6 becomes due before WFI -> silently wraps in C++ without raising any GIC IRQ,
     * exiting STOP_ALL_WAITING cleanly with dirty bits intact so JVM pulls updated state */
    std::memset(tsh.channels, 0, sizeof(tsh.channels));
    tsh.reserved = 0u;
    tirq.active = 3u;
    tirq.dirty = 0u;
    std::memset(tirq.fired_periods, 0, sizeof(tirq.fired_periods));
    reset_gic();
    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cpsr(eng, c, FUJI_DYN_MODE_SVC | 0x40u);
        fuji_dyn_set_reg(eng, c, 15u, (c == 3u) ? CORE3_UNROUTED_CODE : WFI_IDLE_CODE);
    }
    FujiDynClusterRequest req_c{};
    req_c.max_total_ticks = 200u;
    req_c.start_vtick = 5861740u;
    req_c.runnable_mask = 0x8u;
    req_c.start_core = 3u;
    req_c.quantum = 1024u;
    req_c.wfe_waiting_mask = 0x70u;
    FujiDynClusterResult res_c{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &req_c, &res_c) == 0, "cluster t33 C");
    CHECK(res_c.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t33 Case C unrouted ch6 must not wake WFI and exits STOP_ALL_WAITING");
    CHECK((tsh.reserved & 3u) == 3u && tsh.channels[6].enabled == 1u,
          "t33 Case C expected ch6 dirty state preserved for Java pull");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    fuji_dyn_set_vtick_divider(eng, 1u);
    fuji_dyn_clear_timer_irq_shadow(eng);
    fuji_dyn_clear_timer_shadow(eng);
    fuji_dyn_clear_gic_shadow(eng);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    std::printf("  [PASS] 33. Inline timer due<=vtick on WFI, 4-core MT vtickDiv=7 race, and unrouted handoff\n");
}

static void write_u64(FujiDynEngine* eng, uint64_t pa, uint64_t val) {
    CHECK(fuji_dyn_mem_write64(eng, pa, &val, 8u) == 0, "write_u64 failed");
}

static void test_mmu_lpae_translation_permissions_and_ats(FujiDynEngine* eng) {
    /* Verify ARMv7-A VMSAv7 Long-Descriptor (LPAE, TTBCR.EAE == 1):
     *   - 3-level walk (1 GiB L1 Block + 40-bit high PA, 2 MiB L2 Block, 4 KiB L3 Page)
     *   - 64-bit TTBR0/TTBR1/PAR via MCRR/MRRC & ATS1CPR/ATS1CPW
     *   - TTBCR T0SZ=0/T1SZ=1 (Linux 6.6 2G/2G) and T0SZ=2/T1SZ=2 (L2 start + gap + EPD1 fault)
     *   - AF==0, L3 type=1 invalid, PXN vs XN, APTable/PXNTable hierarchical attrs, LPAE alignment (0x221) */
    const uint64_t high_pa = 0x0140000000ull; /* 40-bit PA[32]=1, PA[30]=1 */
    const uint32_t high_sz = 16u * 1024u * 1024u;
    CHECK(fuji_dyn_map_ram64(eng, high_pa, high_sz, nullptr, FUJI_DYN_PERM_ALL) == 0, "lpae map high_pa");

    const uint32_t PT_BASE = 0x00180000u;
    std::vector<uint8_t> zeros(0x8000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT_BASE, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero lpae pts");

    const uint32_t PGD    = PT_BASE + 0x0000u; /* 32 bytes for TTBR0; PGD+16 for TTBR1 */
    const uint32_t L2_0   = PT_BASE + 0x1000u;
    const uint32_t L2_3   = PT_BASE + 0x2000u;
    const uint32_t L3_0   = PT_BASE + 0x3000u;
    const uint32_t L3_1   = PT_BASE + 0x4000u;
    const uint32_t L3_3   = PT_BASE + 0x5000u;
    const uint32_t L2_T1S = PT_BASE + 0x6000u; /* L2 root for T1SZ=2 test (VA 0xC0000000..0xFFFFFFFF) */

    constexpr uint64_t DESC_BLOCK = 1ull;
    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_AP_RW_PL0 = 1ull << 6; /* AP[2:1]=01 => PL1+PL0 RW */
    constexpr uint64_t ATTR_AP_RO     = 1ull << 7; /* AP[2]=1 => RO */
    constexpr uint64_t ATTR_PXN   = 1ull << 53;
    constexpr uint64_t ATTR_XN    = 1ull << 54;
    constexpr uint64_t TBL_AP_RO  = 2ull << 61;    /* APTable[1]=1 => read-only override */
    constexpr uint64_t TBL_PXN    = 1ull << 59;    /* PXNTable=1 */
    auto mair_idx = [](uint32_t idx) -> uint64_t { return static_cast<uint64_t>(idx & 7u) << 2; };

    /* PGD[0]: VA 0x00000000..0x3FFFFFFF -> L2_0 */
    write_u64(eng, PGD + 0u,  L2_0 | DESC_TABLE);
    /* PGD[1]: VA 0x40000000..0x7FFFFFFF -> 1 GiB Block -> 40-bit PA 0x01_40000000 (MAIR idx 7 = 0xFF, SH=3) */
    write_u64(eng, PGD + 8u,  high_pa | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | mair_idx(7u));
    /* PGD[2] (TTBR1 idx 0): VA 0x80000000..0xBFFFFFFF -> L2_0 (wait: use L2_0 via TTBR1 2MiB block test) */
    write_u64(eng, PGD + 16u, L2_0 | DESC_TABLE);
    /* PGD[3] (TTBR1 idx 1): VA 0xC0000000..0xFFFFFFFF -> L2_3 with APTable=RO + PXNTable=1 */
    write_u64(eng, PGD + 24u, L2_3 | DESC_TABLE | TBL_AP_RO | TBL_PXN);

    /* L2_0[0] (VA 0x00000000..0x001FFFFF -> L3_0) and L2_0[1] (2 MiB Block -> PA 0x00200000) */
    write_u64(eng, L2_0 + 0u, L3_0 | DESC_TABLE);
    write_u64(eng, L2_0 + 8u, 0x00200000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_AP_RW_PL0 | mair_idx(7u));
    /* L2_0[2] (VA 0x00400000..0x005FFFFF -> L3_1 test pages) */
    write_u64(eng, L2_0 + 16u, L3_1 | DESC_TABLE);

    /* Identity map low 2 MiB code & stack (0x00000000..0x001FFFFF) RWX Normal WBWA in L3_0 */
    for (uint32_t i = 0u; i < 512u; ++i) {
        write_u64(eng, L3_0 + i * 8u, (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_AP_RW_PL0 | mair_idx(7u));
    }
    /* L3_1 test pages at VA 0x00400000..:
     *   [0] 0x00400000 -> PA 0x00090000 (PL0+PL1 RW, PXN=1, XN=0)
     *   [1] 0x00401000 -> PA 0x00091000 (PL0+PL1 RW, PXN=0, XN=1)
     *   [2] 0x00402000 -> PA 0x00092000 (AF=0 => Access Flag fault)
     *   [3] 0x00403000 -> PA 0x00093000 (type=1 block invalid at L3 => Translation fault)
     *   [4] 0x00404000 -> PA 0x00094000 (Device idx=4, AF=1, AP_RW_PL0)
     *   [5] 0x00405000 -> PA 0x00095000 (Normal NC idx=1, AF=1, AP_RW_PL0) */
    write_u64(eng, L3_1 + 0u,  0x00090000ull | DESC_PAGE | ATTR_AF | ATTR_AP_RW_PL0 | ATTR_PXN | mair_idx(7u));
    write_u64(eng, L3_1 + 8u,  0x00091000ull | DESC_PAGE | ATTR_AF | ATTR_AP_RW_PL0 | ATTR_XN  | mair_idx(7u));
    write_u64(eng, L3_1 + 16u, 0x00092000ull | DESC_PAGE | ATTR_AP_RW_PL0 | mair_idx(7u)); /* AF=0 */
    write_u64(eng, L3_1 + 24u, 0x00093000ull | DESC_BLOCK | ATTR_AF | ATTR_AP_RW_PL0 | mair_idx(7u)); /* bad L3 type=1 */
    write_u64(eng, L3_1 + 32u, 0x00094000ull | DESC_PAGE | ATTR_AF | ATTR_AP_RW_PL0 | mair_idx(4u));
    write_u64(eng, L3_1 + 40u, 0x00095000ull | DESC_PAGE | ATTR_AF | ATTR_AP_RW_PL0 | mair_idx(1u));
    write_u64(eng, L3_1 + 48u, 0x00096000ull | DESC_PAGE | ATTR_AF | ATTR_AP_RW_PL0 | ATTR_AP_RO | mair_idx(7u));

    /* L2_3[0] -> L3_3[0] -> PA 0x00210000 (leaf allows RWX, PGD[3] enforces APTable=RO & PXNTable=1) */
    write_u64(eng, L2_3 + 0u, L3_3 | DESC_TABLE);
    write_u64(eng, L3_3 + 0u, 0x00210000ull | DESC_PAGE | ATTR_AF | ATTR_AP_RW_PL0 | mair_idx(7u));
    /* L2_T1S[1] -> VA 0xC0200000 (2 MiB Block -> PA 0x00200000) for T1SZ=2 L2 start test */
    write_u64(eng, L2_T1S + 8u, 0x00200000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | mair_idx(7u));

    const uint32_t low_sentinel = 0x1234ABCDu;
    write_u32(eng, 0x00000040u, low_sentinel);
    write_u32(eng, 0x00200020u, 0xCAFE55AAu);
    write_u32(eng, 0x00210000u, 0x87654321u);
    /* Executable stub at 0x00090000 and 0x00091000: mov r0, #77; wfi */
    write_u32(eng, 0x00090000u, 0xE3A0004Du);
    write_u32(eng, 0x00090004u, 0xE320F003u);
    write_u32(eng, 0x00091000u, 0xE3A00058u);
    write_u32(eng, 0x00091004u, 0xE320F003u);

    /* Driver @ 0x0006C000: tests MCRR/MRRC TTBR0/TTBR1, ATS1CPR/ATS1CPW + MRRC PAR, L1 40-bit Block R/W, TTBR1 L2 block read */
    const uint32_t CODE_PA = 0x0006C000u;
    const uint32_t prog[] = {
        /* Enable LPAE: MAIR0(r4), MAIR1(r5), TTBCR(r6), MCRR TTBR0(r0,r1), MCRR TTBR1(r2,r3) */
        0xEE0A4F12u, /* mcr p15, 0, r4, c10, c2, 0 (MAIR0/PRRR) */
        0xEE0A5F32u, /* mcr p15, 0, r5, c10, c2, 1 (MAIR1/NMRR) */
        0xEE026F50u, /* mcr p15, 0, r6, c2, c0, 2 (TTBCR) */
        0xEC410F02u, /* mcrr p15, 0, r0, r1, c2 (TTBR0 64-bit) */
        0xEC432F12u, /* mcrr p15, 1, r2, r3, c2 (TTBR1 64-bit) */
        0xEC587F02u, /* mrrc p15, 0, r7, r8, c2 (read back TTBR0) */
        0xEE119F10u, /* mrc p15, 0, r9, c1, c0, 0 (SCTLR) */
        0xE3C99002u, /* bic r9, r9, #2 (A=0) */
        0xE3899001u, /* orr r9, r9, #1 (M=1) */
        0xEE019F10u, /* mcr p15, 0, r9, c1, c0, 0 (SCTLR) */
        0xF57FF06Fu, /* isb sy */
        /* VA 0x40000040 -> 1 GiB Block PA 0x1_4000_0040; write 0xBEEFBEEF and read back into r10 */
        0xE3A0B101u, /* mov r11, #0x40000000 */
        0xE58BA040u, /* str r10, [r11, #0x40] */
        0xE59BA040u, /* ldr r10, [r11, #0x40] */
        /* ATS1CPR on 0x40000040 -> MRRC PAR into (r0, r1) */
        0xE28B2040u, /* add r2, r11, #0x40 */
        0xEE072F18u, /* mcr p15, 0, r2, c7, c8, 0 (ATS1CPR) */
        0xEC510F07u, /* mrrc p15, 0, r0, r1, c7 (PAR 64-bit) */
        /* ATS1CPW on 0x00402000 (AF=0) -> MRRC PAR into (r2, r3) */
        0xE3A02710u, /* mov r2, #0x00400000 */
        0xE2822A02u, /* add r2, r2, #0x2000 */
        0xEE072F38u, /* mcr p15, 0, r2, c7, c8, 1 (ATS1CPW) */
        0xEC532F07u, /* mrrc p15, 0, r2, r3, c7 (PAR fault) */
        /* Read VA 0x80200020 via TTBR1 L2 2 MiB Block into r4 */
        0xE3A0B102u, /* mov r11, #0x80000000 */
        0xE28BB502u, /* add r11, r11, #0x00200000? (0x2 << 20 = 0x200000 -> ror 22 -> #0x200000 is 2 rotated by 12 = 0xE28BB602!) */
        0xE59B4020u, /* ldr r4, [r11, #0x20] */
        /* Read VA 0xC0000000 (PGD[3] APTable=RO + PXNTable=1) into r5 */
        0xE3A0B20Cu, /* mov r11, #0xC0000000 */
        0xE59B5000u, /* ldr r5, [r11] */
        0xE320F003u, /* wfi */
    };
    uint32_t prog_patched[sizeof(prog) / 4u];
    std::memcpy(prog_patched, prog, sizeof(prog));
    /* Encode add r11, r11, #0x00200000: rot=6 (shift right 12 -> 0x200 << 20? No, 2 << 20 => ror 12 = rot 6, imm8=2 -> 0xE28BB602) */
    prog_patched[22] = 0xE28BB602u;
    CHECK(fuji_dyn_mem_write(eng, CODE_PA, prog_patched, sizeof(prog_patched)) == 0, "write lpae prog");
    fuji_dyn_clear_cache(eng);

    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_set_reg(eng, 0u, 0u, PGD);                   /* TTBR0 lo */
    fuji_dyn_set_reg(eng, 0u, 1u, 0x002A0000u);           /* TTBR0 hi: ASID = 0x2A */
    fuji_dyn_set_reg(eng, 0u, 2u, PGD + 16u);             /* TTBR1 lo (16B aligned!) */
    fuji_dyn_set_reg(eng, 0u, 3u, 0x00000000u);
    fuji_dyn_set_reg(eng, 0u, 4u, 0xEEAA4400u);           /* MAIR0 */
    fuji_dyn_set_reg(eng, 0u, 5u, 0xFF000004u);           /* MAIR1 */
    fuji_dyn_set_reg(eng, 0u, 6u, 0xB5013500u);           /* Linux LPAE TTBCR: EAE=1, T0SZ=0, T1SZ=1 */
    fuji_dyn_set_reg(eng, 0u, 10u, 0xBEEFBEEFu);
    fuji_dyn_set_reg(eng, 0u, 15u, CODE_PA);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 20000ull, 0u, 0u, &res) == 0, "run lpae test");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI, "lpae main prog WFI");
    CHECK(fuji_dyn_get_reg(eng, 0u, 7u) == PGD && fuji_dyn_get_reg(eng, 0u, 8u) == 0x002A0000u,
          "MRRC TTBR0 64-bit roundtrip mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0u, 10u) == 0xBEEFBEEFu, "LPAE L1 40-bit 1GiB block readback mismatch");
    uint32_t hi_w = 0u;
    CHECK(fuji_dyn_mem_read64(eng, high_pa + 0x40u, &hi_w, 4u) == 0 && hi_w == 0xBEEFBEEFu,
          "high_pa mem_read64 mismatch");
    CHECK(read_u32(eng, 0x00000040u) == low_sentinel, "LPAE 40-bit PA must not alias low 0x40");
    CHECK(fuji_dyn_get_reg(eng, 0u, 4u) == 0xCAFE55AAu, "LPAE TTBR1 2MiB block read mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0u, 5u) == 0x87654321u, "LPAE APTable=RO read mismatch");

    /* Check 64-bit PAR from ATS1CPR on 0x40000040 (PA=0x01_4000_0000, LPAE=1, SH=3, ATTR=0xFF) */
    const uint64_t par_ok = static_cast<uint64_t>(fuji_dyn_get_reg(eng, 0u, 0u)) |
                            (static_cast<uint64_t>(fuji_dyn_get_reg(eng, 0u, 1u)) << 32);
    CHECK((par_ok & 1ull) == 0ull && (par_ok & (1ull << 11)) != 0ull, "LPAE PAR ok F=0 & LPAE=1");
    CHECK((par_ok & 0x000000FFFFFFF000ull) == high_pa, "LPAE PAR 40-bit PA mismatch");
    CHECK(((par_ok >> 7) & 3ull) == 3ull && ((par_ok >> 56) & 0xFFull) == 0xFFull, "LPAE PAR SH/ATTR mismatch");
    /* Check faulting PAR from ATS1CPW on 0x00402000 (AF=0 at L3 => FST=0x0B) */
    const uint64_t par_fault = static_cast<uint64_t>(fuji_dyn_get_reg(eng, 0u, 2u)) |
                               (static_cast<uint64_t>(fuji_dyn_get_reg(eng, 0u, 3u)) << 32);
    CHECK((par_fault & 1ull) == 1ull && ((par_fault >> 1) & 0x3Full) == 0x0Bu, "LPAE PAR AF=0 FST != 0x0B");

    /* Check LPAE fault DFSR/IFSR encodings via short single-fault snippets under live LPAE MMU */
    const uint32_t FAULT_SNIPPETS = 0x0006C200u;
    const uint32_t fault_code[] = {
        /* +0x00: write via [r0] (str r1, [r0]); wfi */
        0xE5801000u, 0xE320F003u,
        /* +0x08: read via [r0] (ldr r1, [r0]); wfi */
        0xE5901000u, 0xE320F003u,
        /* +0x10: ldrexd r6, r7, [r0]; strexd r2, r4, r5, [r0]; wfi */
        0xE1B06F9Fu, 0xE1A02F94u, 0xE320F003u,
    };
    CHECK(fuji_dyn_mem_write(eng, FAULT_SNIPPETS, fault_code, sizeof(fault_code)) == 0, "write lpae fault snippets");

    /* 1) Write to VA 0xC0000000 (PGD[3] APTable=RO) -> DFSR = 0xA0F (WnR=1, EAE=1, PERM_L3=0x0F) */
    fuji_dyn_set_reg(eng, 0u, 0u, 0xC0000000u);
    fuji_dyn_set_reg(eng, 0u, 15u, FAULT_SNIPPETS + 0x00u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000ull, 0u, 0u, &res) == 0, "run lpae aptable RO fault");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && res.fault_status == 0xA0Fu,
          "LPAE APTable=RO write must report DFSR=0xA0F");

    /* 2) Read VA 0x00402000 (AF=0 L3) -> DFSR = 0x20B (EAE=1, AF_L3=0x0B) */
    fuji_dyn_set_reg(eng, 0u, 0u, 0x00402000u);
    fuji_dyn_set_reg(eng, 0u, 15u, FAULT_SNIPPETS + 0x08u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000ull, 0u, 0u, &res) == 0, "run lpae AF fault");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && res.fault_status == 0x20Bu,
          "LPAE AF=0 read must report DFSR=0x20B");

    /* 3) Read VA 0x00403000 (invalid block type=1 at L3) -> DFSR = 0x207 (EAE=1, TRANS_L3=0x07) */
    fuji_dyn_set_reg(eng, 0u, 0u, 0x00403000u);
    fuji_dyn_set_reg(eng, 0u, 15u, FAULT_SNIPPETS + 0x08u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000ull, 0u, 0u, &res) == 0, "run lpae bad L3 type fault");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && res.fault_status == 0x207u,
          "LPAE invalid L3 block entry must report DFSR=0x207");

    /* 4) STREXD at word-aligned 0x00405004 (Normal NC) -> LPAE Alignment fault DFSR = 0xA21 (WnR | EAE | 0x21) */
    fuji_dyn_set_reg(eng, 0u, 0u, 0x00405004u);
    fuji_dyn_set_reg(eng, 0u, 15u, FAULT_SNIPPETS + 0x10u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000ull, 0u, 0u, &res) == 0, "run lpae STREXD align fault");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && res.fault_status == 0xA21u,
          "LPAE STREXD misalignment must report DFSR=0xA21");

    /* 4b) Write to VA 0x00406000 (leaf AP[2]=1 RO) -> DFSR = 0xA0F */
    fuji_dyn_set_reg(eng, 0u, 0u, 0x00406000u);
    fuji_dyn_set_reg(eng, 0u, 15u, FAULT_SNIPPETS + 0x00u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000ull, 0u, 0u, &res) == 0, "run lpae leaf AP_RO fault");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_DABT && res.fault_status == 0xA0Fu,
          "LPAE leaf AP[2]=1 RO write must report DFSR=0xA0F");

    /* 5) PXN=1 at 0x00400000: PL1 (SVC) exec faults with IFSR=0x20F; PL0 (USR) exec succeeds! */
    fuji_dyn_set_reg(eng, 0u, 15u, 0x00400000u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000ull, 0u, 0u, &res) == 0, "run lpae PXN in SVC");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_PABT && res.fault_status == 0x20Fu,
          "LPAE PXN=1 in PL1 must report IFSR=0x20F");

    fuji_dyn_set_cpsr(eng, 0u, FUJI_DYN_MODE_USR);
    fuji_dyn_set_reg(eng, 0u, 15u, 0x00400000u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000ull, 0u, 0u, &res) == 0, "run lpae PXN=1 in USR");
    CHECK(res.stop_reason == FUJI_DYN_STOP_WFI && fuji_dyn_get_reg(eng, 0u, 0u) == 77u,
          "LPAE PXN=1 XN=0 must allow PL0 execution");

    /* 6) XN=1 at 0x00401000: PL0 (USR) exec faults with IFSR=0x20F */
    fuji_dyn_set_reg(eng, 0u, 15u, 0x00401000u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000ull, 0u, 0u, &res) == 0, "run lpae XN=1 in USR");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_PABT && res.fault_status == 0x20Fu,
          "LPAE XN=1 in PL0 must report IFSR=0x20F");

    /* 7) PXNTable=1 at 0xC0000000: PL1 exec faults with IFSR=0x20F */
    fuji_dyn_set_cpsr(eng, 0u, FUJI_DYN_MODE_SVC | 0xC0u);
    fuji_dyn_set_reg(eng, 0u, 15u, 0xC0000000u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000ull, 0u, 0u, &res) == 0, "run lpae PXNTable in SVC");
    CHECK(res.stop_reason == FUJI_DYN_STOP_FAULT_PABT && res.fault_status == 0x20Fu,
          "LPAE PXNTable=1 in PL1 must report IFSR=0x20F");

    /* 8) T1SZ=2 L2-start & gap translation fault checks */
    fuji_dyn_set_cp15_64(eng, 0u, 1u, 2u, static_cast<uint64_t>(L2_T1S)); /* TTBR1 = L2_T1S */
    fuji_dyn_set_cp15(eng, 0u, 0u, 2u, 0u, 2u, 0x80020002u); /* EAE=1, T0SZ=2, T1SZ=2 */
    uint64_t pa64 = 0ull;
    CHECK(fuji_dyn_translate64(eng, 0u, 0xC0200020u, FUJI_DYN_PERM_READ, &pa64) == 0 && pa64 == 0x00200020ull,
          "LPAE T1SZ=2 L2-start translation mismatch");
    uint32_t out32 = 0u;
    CHECK(fuji_dyn_translate(eng, 0u, 0x60000000u, FUJI_DYN_PERM_READ, &out32) < 0 && out32 == 0x205u,
          "LPAE gap VA must raise L1 Translation fault (0x205)");
    fuji_dyn_set_cp15(eng, 0u, 0u, 2u, 0u, 2u, 0x80820002u); /* EPD1=1 with T1SZ=2 */
    CHECK(fuji_dyn_translate(eng, 0u, 0xC0200020u, FUJI_DYN_PERM_READ, &out32) < 0 && out32 == 0x206u,
          "LPAE EPD1=1 with T1SZ=2 must raise start-level L2 Translation fault (0x206)");

    fuji_dyn_reset_core(eng, 0u);
    CHECK(fuji_dyn_unmap_ram64(eng, high_pa, high_sz) == 0, "lpae unmap high_pa");
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 34. ARMv7-A LPAE (TTBCR.EAE=1, 3-level 40-bit PA, MCRR/MRRC/PAR64, AF/PXN/Table attrs & faults)\n");
}

static void test_mmu_lpae_asid_smp_and_pt_updates(FujiDynEngine* eng) {
    /* Verify LPAE 64-bit TTBR0[55:48] ASID context switching (MCRR p15, 0, r0, r1, c2) +
     * 4-core SMP-MT concurrent LPAE guest 64-bit STRD PTE updates + TLBIMVAAIS + ICIALLUIS coherency. */
    const uint32_t PT = 0x00190000u;
    std::vector<uint8_t> zeros(0x8000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero lpae t35 pts");

    const uint32_t PGD_A = PT + 0x0000u; /* ASID 1 */
    const uint32_t PGD_B = PT + 0x1000u; /* ASID 2 */
    const uint32_t L2_A  = PT + 0x2000u;
    const uint32_t L2_B  = PT + 0x3000u;
    const uint32_t L3_A  = PT + 0x4000u;
    const uint32_t L3_B  = PT + 0x5000u;
    const uint32_t L2_K  = PT + 0x6000u;
    const uint32_t L3_K  = PT + 0x7000u;

    constexpr uint64_t DESC_BLOCK = 1ull;
    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_NG    = 1ull << 11;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;

    /* Kernel space (TTBR1 = PGD_A + 16 = 0x00190010, VA 0x80000000..0xBFFFFFFF -> L2_K -> L3_K)
     * plus shared identity 0x00000000..0x001FFFFF global mapping in both PGD_A & PGD_B */
    write_u64(eng, PGD_A + 0u,  L2_A | DESC_TABLE);
    write_u64(eng, PGD_B + 0u,  L2_B | DESC_TABLE);
    write_u64(eng, PGD_A + 16u, L2_K | DESC_TABLE);
    write_u64(eng, PGD_B + 16u, L2_K | DESC_TABLE);
    write_u64(eng, L2_A + 0u,   L3_A | DESC_TABLE);
    write_u64(eng, L2_B + 0u,   L3_B | DESC_TABLE);
    write_u64(eng, L2_K + 0u,   L3_K | DESC_TABLE);
    /* Shared kernel data 2 MiB block at VA 0x80200000 -> PA 0x00200000 (for sync flags) */
    write_u64(eng, L2_K + 8u,   0x00200000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);

    for (uint32_t i = 0u; i < 512u; ++i) {
        const uint64_t id_pte = (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
        write_u64(eng, L3_A + i * 8u, id_pte);
        write_u64(eng, L3_B + i * 8u, id_pte);
    }
    /* Non-global VA 0x00100000 (L3 slot 256):
     *   - PGD_A (ASID 1) -> PA 0x000A0000 (mov r0, #111; bx lr)
     *   - PGD_B (ASID 2) -> PA 0x000A1000 (mov r0, #222; bx lr) */
    write_u64(eng, L3_A + 256u * 8u, 0x000A0000ull | DESC_PAGE | ATTR_AF | ATTR_NG | ATTR_SH_IS | ATTR_WBWA);
    write_u64(eng, L3_B + 256u * 8u, 0x000A1000ull | DESC_PAGE | ATTR_AF | ATTR_NG | ATTR_SH_IS | ATTR_WBWA);

    const uint32_t fn_111[] = { 0xE3A0006Fu, 0xE12FFF1Eu }; /* mov r0, #111; bx lr */
    const uint32_t fn_222[] = { 0xE3A000DEu, 0xE12FFF1Eu }; /* mov r0, #222; bx lr */
    const uint32_t fn_333[] = { 0xE3A00C03u, 0xE2800033u, 0xE12FFF1Eu }; /* mov r0, #300; add r0, #33? no: movw r0,#333 = 0xE300014D; bx lr */
    const uint32_t fn_333_fixed[] = { 0xE300014Du, 0xE12FFF1Eu };
    CHECK(fuji_dyn_mem_write(eng, 0x000A0000u, fn_111, sizeof(fn_111)) == 0, "write fn_111");
    CHECK(fuji_dyn_mem_write(eng, 0x000A1000u, fn_222, sizeof(fn_222)) == 0, "write fn_222");
    CHECK(fuji_dyn_mem_write(eng, 0x000A2000u, fn_333_fixed, sizeof(fn_333_fixed)) == 0, "write fn_333");
    (void)fn_333;

    /* Kernel remappable L3_K[0] (VA 0x80000000 -> PA 0x000A0000) for SMP-MT 64-bit STRD PTE update */
    write_u64(eng, L3_K + 0u, 0x000A0000ull | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);

    /* Part A: Rapid ASID context switch via MCRR p15, 0, r0, r1, c2 on Core 0 without TLBI */
    const uint32_t ASID_PROG = 0x0006D000u;
    const uint32_t asid_code[] = {
        0xE3A06000u, /* 0x00: mov r6, #0 ; acc */
        0xE3A07004u, /* 0x04: mov r7, #4 ; rounds */
        0xE59F8028u, /* 0x08: ldr r8, [pc, #40] ; 0x38 -> target VA 0x00100000 */
        /* loop (0x0C): */
        0xEC414F02u, /* 0x0C: mcrr p15, 0, r4, r1, c2 ; PGD_A, ASID 1 */
        0xF57FF06Fu, /* 0x10: isb sy */
        0xE12FFF38u, /* 0x14: blx r8 */
        0xE0866000u, /* 0x18: add r6, r6, r0 */
        0xEC432F02u, /* 0x1C: mcrr p15, 0, r2, r3, c2 ; PGD_B, ASID 2 */
        0xF57FF06Fu, /* 0x20: isb sy */
        0xE12FFF38u, /* 0x24: blx r8 */
        0xE0866000u, /* 0x28: add r6, r6, r0 */
        0xE2577001u, /* 0x2C: subs r7, r7, #1 */
        0x1AFFFFF5u, /* 0x30: bne loop (-11*4 from 0x38 -> 0x0C) */
        0xE320F003u, /* 0x34: wfi */
        0x00100000u, /* 0x38: literal */
    };
    CHECK(fuji_dyn_mem_write(eng, ASID_PROG, asid_code, sizeof(asid_code)) == 0, "write asid_code");
    fuji_dyn_clear_cache(eng);

    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 0u, 0xEEAA4400u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 1u, 0xFF000004u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 2u, 0u, 2u, 0xB5013500u);
    fuji_dyn_set_cp15_64(eng, 0u, 0u, 2u, PGD_A | (1ull << 48));
    fuji_dyn_set_cp15_64(eng, 0u, 1u, 2u, PGD_A + 16u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 1u, 0u, 0u, 0x00C5087Du);
    fuji_dyn_set_reg(eng, 0u, 4u, PGD_A);
    fuji_dyn_set_reg(eng, 0u, 1u, 0x00010000u);
    fuji_dyn_set_reg(eng, 0u, 2u, PGD_B);
    fuji_dyn_set_reg(eng, 0u, 3u, 0x00020000u);
    fuji_dyn_set_reg(eng, 0u, 15u, ASID_PROG);

    FujiDynRunResult res{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 40000ull, 0u, 0u, &res) == 0 && res.stop_reason == FUJI_DYN_STOP_WFI,
          "LPAE ASID switch prog WFI");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 4u * (111u + 222u), "LPAE ASID context switch sum mismatch");

    /* Part B: 2-core SMP-MT 64-bit STRD PTE update + TLBIMVAAIS + ICIALLUIS on shared kernel L3_K[0] */
    const uint32_t SMP_C0 = 0x0006E000u;
    const uint32_t SMP_C1 = 0x0006E100u;
    const uint32_t SYNC_PA = 0x00200100u;
    write_u32(eng, SYNC_PA + 0u, 0u);
    write_u32(eng, SYNC_PA + 4u, 0u);

    /* Core 0: Wait [r4]==1, overwrite L3_K[0] (r5) using STRD r6,r7 -> VA 0x80000000 maps PA 0x000A2000 (333),
     * dsb, TLBIMVAAIS (0x80000000), ICIALLUIS, dsb, isb, [r4+4]=1, wfi */
    const uint32_t smp_prog0[] = {
        /* wait_rdy: */
        0xE5940000u, /* ldr r0, [r4] */
        0xE3500000u, /* cmp r0, #0 */
        0x0AFFFFFCu, /* beq wait_rdy */
        0xE1C560F0u, /* strd r6, r7, [r5] */
        0xF57FF04Fu, /* dsb sy */
        0xE3A01102u, /* mov r1, #0x80000000 */
        0xEE081F73u, /* mcr p15, 0, r1, c8, c3, 3 (TLBIMVAAIS) */
        0xEE070F11u, /* mcr p15, 0, r0, c7, c1, 0 (ICIALLUIS) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE3A00001u, /* mov r0, #1 */
        0xE5840004u, /* str r0, [r4, #4] */
        0xE320F003u, /* wfi */
    };
    /* Core 1: blx 0x80000000 (caches fn_111 in JIT), [r4]=1, wait [r4+4]!=0, blx 0x80000000 -> r0 (must be 333!), wfi */
    const uint32_t smp_prog1[] = {
        0xE12FFF38u, /* blx r8 */
        0xE3A00001u, /* mov r0, #1 */
        0xE5840000u, /* str r0, [r4] */
        /* wait_done: */
        0xE5940004u, /* ldr r0, [r4, #4] */
        0xE3500000u, /* cmp r0, #0 */
        0x0AFFFFFCu, /* beq wait_done */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF38u, /* blx r8 */
        0xE5840008u, /* str r0, [r4, #8] */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, SMP_C0, smp_prog0, sizeof(smp_prog0)) == 0, "write smp_prog0 lpae");
    CHECK(fuji_dyn_mem_write(eng, SMP_C1, smp_prog1, sizeof(smp_prog1)) == 0, "write smp_prog1 lpae");
    fuji_dyn_clear_cache(eng);

    for (uint32_t c = 0u; c < 2u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 0u, 0xEEAA4400u);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 1u, 0xFF000004u);
        fuji_dyn_set_cp15(eng, c, 0u, 2u, 0u, 2u, 0xB5013500u);
        fuji_dyn_set_cp15_64(eng, c, 0u, 2u, PGD_A);
        fuji_dyn_set_cp15_64(eng, c, 1u, 2u, PGD_A + 16u);
        fuji_dyn_set_cp15(eng, c, 0u, 1u, 0u, 0u, 0x00C5087Du);
        fuji_dyn_set_reg(eng, c, 4u, 0x80200100u); /* VA to SYNC_PA */
    }
    const uint64_t new_pte = 0x000A2000ull | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    fuji_dyn_set_reg(eng, 0u, 5u, L3_K);
    fuji_dyn_set_reg(eng, 0u, 6u, static_cast<uint32_t>(new_pte));
    fuji_dyn_set_reg(eng, 0u, 7u, static_cast<uint32_t>(new_pte >> 32));
    fuji_dyn_set_reg(eng, 0u, 15u, SMP_C0);
    fuji_dyn_set_reg(eng, 1u, 8u, 0x80000000u);
    fuji_dyn_set_reg(eng, 1u, 15u, SMP_C1);

    fuji_dyn_set_smp_host_threads(eng, 1u);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 200000ull;
    creq.runnable_mask = 0x3u;
    creq.quantum = 1024u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0 && cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING,
          "LPAE SMP-MT STRD PTE cluster WFI");
    CHECK(read_u32(eng, SYNC_PA + 8u) == 333u, "LPAE SMP-MT Core 1 must execute updated L3 PTE (333)");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 35. ARMv7-A LPAE 64-bit ASID context switching & SMP-MT STRD PTE + TLBIMVAAIS/ICIALLUIS coherency\n");
}

static void test_lpae_perf_zero_clear_and_icimvau_coherency(FujiDynEngine* eng) {
    /* Verify LPAE steady-state Linux workloads avoid ClearCache / Fastmem rebuild storms:
     * 1) Repeated TLBIMVAIS / TLBIMVAAIS & ICIMVAU on unexecuted data pages + ASID switches -> 0 jit_clear_total,
     *    0 fastmem_invalidate_all_total, 0 fastmem_mprotect_calls (both ST and SMP-MT).
     * 2) ICIMVAU on an actually executed code page invalidates coherently across SMP-MT cores via targeted range
     *    invalidation (still 0 jit_clear_total!). */
    const uint32_t PT    = 0x002B0000u; /* non-identity RAM (mapped via VA 0x802B0000) like Linux */
    const uint32_t PGD_A = PT + 0x0000u;
    const uint32_t PGD_B = PT + 0x1000u;
    const uint32_t L2_A  = PT + 0x2000u;
    const uint32_t L2_B  = PT + 0x3000u;
    const uint32_t L3_A  = PT + 0x4000u;
    const uint32_t L3_B  = PT + 0x5000u;
    const uint32_t L2_K  = PT + 0x6000u;
    const uint32_t L3_K  = PT + 0x7000u;

    constexpr uint64_t DESC_BLOCK = 1ull;
    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_NG    = 1ull << 11;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;

    write_u64(eng, PGD_A + 0u,  L2_A | DESC_TABLE);
    write_u64(eng, PGD_B + 0u,  L2_B | DESC_TABLE);
    write_u64(eng, PGD_A + 16u, L2_K | DESC_TABLE);
    write_u64(eng, PGD_B + 16u, L2_K | DESC_TABLE);
    write_u64(eng, L2_A + 0u,   L3_A | DESC_TABLE);
    write_u64(eng, L2_B + 0u,   L3_B | DESC_TABLE);
    write_u64(eng, L2_K + 0u,   L3_K | DESC_TABLE);
    /* Shared kernel data 2 MiB block at VA 0x80200000 -> PA 0x00200000 */
    write_u64(eng, L2_K + 8u,   0x00200000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);

    for (uint32_t i = 0u; i < 512u; ++i) {
        const uint64_t id_pte = (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
        write_u64(eng, L3_A + i * 8u, id_pte);
        write_u64(eng, L3_B + i * 8u, id_pte);
        const uint64_t k_pte = (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
        write_u64(eng, L3_K + i * 8u, k_pte);
    }
    /* Non-global VA 0x00120000 (slot 288):
     *   - PGD_A (ASID 1) -> PA 0x000A4000 (fn_111)
     *   - PGD_B (ASID 2) -> PA 0x000A5000 (fn_222) */
    write_u64(eng, L3_A + 288u * 8u, 0x000A4000ull | DESC_PAGE | ATTR_AF | ATTR_NG | ATTR_SH_IS | ATTR_WBWA);
    write_u64(eng, L3_B + 288u * 8u, 0x000A5000ull | DESC_PAGE | ATTR_AF | ATTR_NG | ATTR_SH_IS | ATTR_WBWA);

    const uint32_t fn_111[] = { 0xE3A0006Fu, 0xE12FFF1Eu }; /* mov r0, #111; bx lr */
    const uint32_t fn_222[] = { 0xE3A000DEu, 0xE12FFF1Eu }; /* mov r0, #222; bx lr */
    const uint32_t fn_333[] = { 0xE300014Du, 0xE12FFF1Eu }; /* movw r0, #333; bx lr */
    CHECK(fuji_dyn_mem_write(eng, 0x000A4000u, fn_111, sizeof(fn_111)) == 0, "write fn_111 t36");
    CHECK(fuji_dyn_mem_write(eng, 0x000A5000u, fn_222, sizeof(fn_222)) == 0, "write fn_222 t36");
    CHECK(fuji_dyn_mem_write(eng, 0x000A6000u, fn_333, sizeof(fn_333)) == 0, "write fn_333 t36");

    /* Part A: SMP-MT 2 cores: Core 0 runs 512 iterations of TLBIMVAIS + TLBIMVAAIS + ICIMVAU on unexecuted
     * data pages (VA 0x80210000..0x80230000) + ASID switches (PGD_A <-> PGD_B) while Core 1 spins concurrently. */
    const uint32_t PROG_C0 = 0x00070000u;
    const uint32_t PROG_C1 = 0x00071000u;
    const uint32_t SYNC_PA = 0x00200200u;
    const uint32_t zeros[4] = {0u, 0u, 0u, 0u};
    CHECK(fuji_dyn_mem_write(eng, SYNC_PA, zeros, sizeof(zeros)) == 0, "zero sync t36");

    /* Core 0 Part A: r4=&sync, r5=loop count, r6/r1=PGD_A|ASID1, r2/r3=PGD_B|ASID2, r7=0x80210000 (data VA), r8=0x00120000 (ng code) */
    const uint32_t prog_c0[] = {
        /* wait c1 ready: */
        0xE5940000u, /* 0x00: ldr r0, [r4, #0] */
        0xE3500000u, /* 0x04: cmp r0, #0 */
        0x0AFFFFFCu, /* 0x08: beq 0x00 */
        0xE3A09000u, /* 0x0C: mov r9, #0 */
        /* loop (0x10): */
        0xE3550000u, /* 0x10: cmp r5, #0 */
        0x0A00000Eu, /* 0x14: beq done (0x54) */
        0xEE077F35u, /* 0x18: mcr p15, 0, r7, c7, c5, 1 (ICIMVAU on unexecuted data VA) */
        0xEE087F33u, /* 0x1C: mcr p15, 0, r7, c8, c3, 1 (TLBIMVAIS) */
        0xEE087F73u, /* 0x20: mcr p15, 0, r7, c8, c3, 3 (TLBIMVAAIS) */
        0xF57FF04Fu, /* 0x24: dsb sy */
        0xEC416F02u, /* 0x28: mcrr p15, 0, r6, r1, c2 (ASID 1) */
        0xF57FF06Fu, /* 0x2C: isb sy */
        0xE12FFF38u, /* 0x30: blx r8 */
        0xE0899000u, /* 0x34: add r9, r9, r0 */
        0xEC432F02u, /* 0x38: mcrr p15, 0, r2, r3, c2 (ASID 2) */
        0xF57FF06Fu, /* 0x3C: isb sy */
        0xE12FFF38u, /* 0x40: blx r8 */
        0xE0899000u, /* 0x44: add r9, r9, r0 */
        0xE2877A01u, /* 0x48: add r7, r7, #0x1000 */
        0xE2455001u, /* 0x4C: sub r5, r5, #1 */
        0xEAFFFFEEu, /* 0x50: b loop (0x10) */
        /* done (0x54): */
        0xE584900Cu, /* 0x54: str r9, [r4, #12] */
        0xE3A00001u, /* 0x58: mov r0, #1 */
        0xE5840004u, /* 0x5C: str r0, [r4, #4] */
        0xE320F003u, /* 0x60: wfi */
    };
    const uint32_t prog_c1[] = {
        0xE3A00001u, /* mov r0, #1 */
        0xE5840000u, /* str r0, [r4, #0] */
        /* spin: */
        0xE5940004u, /* ldr r0, [r4, #4] */
        0xE3500000u, /* cmp r0, #0 */
        0x0AFFFFFCu, /* beq spin */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_C0, prog_c0, sizeof(prog_c0)) == 0, "write prog_c0 t36");
    CHECK(fuji_dyn_mem_write(eng, PROG_C1, prog_c1, sizeof(prog_c1)) == 0, "write prog_c1 t36");
    fuji_dyn_clear_cache(eng);

    auto init_pair = [&](uint32_t loops, uint32_t c0_pc, uint32_t c1_pc) {
        CHECK(fuji_dyn_mem_write(eng, SYNC_PA, zeros, sizeof(zeros)) == 0, "zero sync init t36");
        for (uint32_t c = 0u; c < 2u; ++c) {
            fuji_dyn_reset_core(eng, c);
            fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 0u, 0xEEAA4400u);
            fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 1u, 0xFF000004u);
            fuji_dyn_set_cp15(eng, c, 0u, 2u, 0u, 2u, 0xB5013500u);
            fuji_dyn_set_cp15_64(eng, c, 0u, 2u, PGD_A | (1ull << 48));
            fuji_dyn_set_cp15_64(eng, c, 1u, 2u, PGD_A + 16u);
            fuji_dyn_set_cp15(eng, c, 0u, 1u, 0u, 0u, 0x00C5087Du);
            fuji_dyn_set_reg(eng, c, 4u, 0x80200200u);
            fuji_dyn_set_reg(eng, c, 8u, 0x00120000u);
        }
        fuji_dyn_set_reg(eng, 0u, 5u, loops);
        fuji_dyn_set_reg(eng, 0u, 6u, PGD_A);
        fuji_dyn_set_reg(eng, 0u, 1u, 0x00010000u);
        fuji_dyn_set_reg(eng, 0u, 2u, PGD_B);
        fuji_dyn_set_reg(eng, 0u, 3u, 0x00020000u);
        fuji_dyn_set_reg(eng, 0u, 7u, 0x80210000u);
        fuji_dyn_set_reg(eng, 0u, 15u, c0_pc);
        fuji_dyn_set_reg(eng, 1u, 15u, c1_pc);
    };

    auto run_pair = [&]() {
        FujiDynClusterRequest creq{};
        creq.max_total_ticks = 400000ull;
        creq.runnable_mask = 0x3u;
        creq.quantum = 2048u;
        FujiDynClusterResult cres{};
        CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t36 cluster run");
        CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t36 cluster ALL_WAITING");
    };

    fuji_dyn_set_smp_host_threads(eng, 1u);
    /* Warmup 2 loops so JIT blocks, Fastmem views & ng_code_vpages are already populated */
    init_pair(2u, PROG_C0, PROG_C1);
    run_pair();
    CHECK(read_u32(eng, SYNC_PA + 12u) == 2u * (111u + 222u), "t36 warmup sum");

    /* Measured steady-state run (no core reset between warmup and measurement):
     * 64 iterations -> 0 JIT clears, 0 fastmem wipes, 0 mprotect calls! */
    CHECK(fuji_dyn_mem_write(eng, SYNC_PA, zeros, sizeof(zeros)) == 0, "zero sync measured t36");
    fuji_dyn_set_reg(eng, 0u, 5u, 64u);
    fuji_dyn_set_reg(eng, 0u, 7u, 0x80210000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_C0);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_C1);
    FujiDynJitStats s0{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s0) == 0, "t36 stats before");
    run_pair();
    FujiDynJitStats s1{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s1) == 0, "t36 stats after");
    CHECK(read_u32(eng, SYNC_PA + 12u) == 64u * (111u + 222u), "t36 measured sum");
    CHECK(s1.jit_clear_total == s0.jit_clear_total,
          "LPAE TLBIMVAIS/TLBIMVAAIS/ICIMVAU on data + ASID switches must trigger ZERO ClearCache");
    CHECK(s1.fastmem_invalidate_all_total == s0.fastmem_invalidate_all_total,
          "LPAE clean TLBI/ASID/ICIMVAU must trigger ZERO fastmem_invalidate_all");
    CHECK(s1.fastmem_mprotect_calls == s0.fastmem_mprotect_calls,
          "LPAE clean TLBI/ASID/ICIMVAU must trigger ZERO mprotect() calls");

    /* Part B: Remap non-global user code (PGD_A L3 slot 288) -> fn_333 via STRD + TLBIMVAIS, AND overwrite
     * kernel executed code at VA 0x800A0000 (PA 0x000A0000) + ICIMVAU only (NO ICIALLUIS).
     * Core 1 must execute both updated functions while jit_clear_total STILL increases by 0! */
    write_u64(eng, L3_K + 0xA0u * 8u, 0x000A0000ull | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    CHECK(fuji_dyn_mem_write(eng, 0x000A0000u, fn_111, sizeof(fn_111)) == 0, "write kcode 111 t36");

    const uint32_t IC_C0 = 0x00072000u;
    const uint32_t IC_C1 = 0x00072100u;
    const uint32_t ic_c0[] = {
        /* wait c1 cached fn_111: */
        0xE5940000u, /* 0x00: ldr r0, [r4, #0] */
        0xE3500000u, /* 0x04: cmp r0, #0 */
        0x0AFFFFFCu, /* 0x08: beq 0x00 */
        /* Rewrite first instruction at VA 0x800A0000 (r7) to mov r0, #222 (0xE3A000DE): */
        0xE5872000u, /* 0x0C: str r2, [r7] */
        /* Rewrite PGD_A L3[288] (r5) using STRD r6,r9 -> PA 0x000A6000 (fn_333): */
        0xE1C560F0u, /* 0x10: strd r6, r9, [r5] */
        0xF57FF04Fu, /* 0x14: dsb sy */
        0xEE077F35u, /* 0x18: mcr p15, 0, r7, c7, c5, 1 (ICIMVAU on 0x800A0000) */
        0xEE088F33u, /* 0x1C: mcr p15, 0, r8, c8, c3, 1 (TLBIMVAIS on 0x00120000) */
        0xF57FF04Fu, /* 0x20: dsb sy */
        0xF57FF06Fu, /* 0x24: isb sy */
        0xE12FFF38u, /* 0x28: blx r8 -> should return 333 on Core 0 */
        0xE5840008u, /* 0x2C: str r0, [r4, #8] */
        0xE3A00001u, /* 0x30: mov r0, #1 */
        0xE5840004u, /* 0x34: str r0, [r4, #4] */
        0xE320F003u, /* 0x38: wfi */
    };
    const uint32_t ic_c1[] = {
        0xE12FFF37u, /* blx r7 (0x800A0000 -> caches 111) */
        0xE3A00001u, /* mov r0, #1 */
        0xE5840000u, /* str r0, [r4, #0] */
        /* wait_done: */
        0xE5940004u, /* ldr r0, [r4, #4] */
        0xE3500000u, /* cmp r0, #0 */
        0x0AFFFFFCu, /* beq wait_done */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF37u, /* blx r7 (0x800A0000 -> must now execute 222!) */
        0xE584000Cu, /* str r0, [r4, #12] */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, IC_C0, ic_c0, sizeof(ic_c0)) == 0, "write ic_c0 t36");
    CHECK(fuji_dyn_mem_write(eng, IC_C1, ic_c1, sizeof(ic_c1)) == 0, "write ic_c1 t36");

    init_pair(0u, IC_C0, IC_C1);
    const uint64_t new_ng_pte = 0x000A6000ull | DESC_PAGE | ATTR_AF | ATTR_NG | ATTR_SH_IS | ATTR_WBWA;
    fuji_dyn_set_reg(eng, 0u, 2u, 0xE3A000DEu);
    fuji_dyn_set_reg(eng, 0u, 5u, (L3_A - 0x00200000u + 0x80200000u) + 288u * 8u);
    fuji_dyn_set_reg(eng, 0u, 6u, static_cast<uint32_t>(new_ng_pte));
    fuji_dyn_set_reg(eng, 0u, 9u, static_cast<uint32_t>(new_ng_pte >> 32));
    fuji_dyn_set_reg(eng, 0u, 7u, 0x800A0000u);
    fuji_dyn_set_reg(eng, 1u, 7u, 0x800A0000u);

    FujiDynJitStats s2{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s2) == 0, "t36 partB stats before");
    run_pair();
    FujiDynJitStats s3{};
    CHECK(fuji_dyn_get_jit_stats(eng, &s3) == 0, "t36 partB stats after");
    CHECK(read_u32(eng, SYNC_PA + 8u) == 333u, "t36 Core 0 must execute remapped non-global PTE (333)");
    CHECK(read_u32(eng, SYNC_PA + 12u) == 222u, "t36 Core 1 must execute SMC after Core 0 ICIMVAU (222)");
    CHECK(s3.jit_clear_total == s2.jit_clear_total,
          "targeted ICIMVAU + TLBIMVAIS invalidation must trigger ZERO full ClearCache");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 36. LPAE TLBIMVAIS/ICIMVAU/ASID steady-state = 0 ClearCache/mprotect + targeted SMP-MT coherency\n");
}

static void test_lpae_icimvau_lines_aliases_and_inactive_pt_zero_clear(FujiDynEngine* eng) {
    /* Targeted regression test for /init JIT cache thrash & SMP coherency:
     * Part A: Full 4 KiB 64-line ICIMVAU loop + ICIALLUIS across an executed code page -> 0 ClearCache!
     * Part B: Aliased VA overwrite + ICIMVAU(alias) + ICIALLUIS while peer Core 1 executed another VA
     *         backed by the same PA -> coherent updated execution with 0 ClearCache / 0 xcoreApply!
     * Part C: Inactive-process L3 PT writes (watched via prior ASID) referencing previously-executed PAs
     *         + active PTE AP flag update + ICIALLUIS -> 0 pt_write_code_dirty_total and 0 ClearCache! */
    const uint32_t PT    = 0x002B0000u;
    const uint32_t PGD_A = PT + 0x0000u;
    const uint32_t PGD_B = PT + 0x1000u;
    const uint32_t L2_A  = PT + 0x2000u;
    const uint32_t L2_B  = PT + 0x3000u;
    const uint32_t L3_A  = PT + 0x4000u;
    const uint32_t L3_B  = PT + 0x5000u;
    const uint32_t L2_K  = PT + 0x6000u;
    const uint32_t L3_K  = PT + 0x7000u;

    constexpr uint64_t DESC_BLOCK = 1ull;
    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_NG    = 1ull << 11;
    constexpr uint64_t ATTR_AP_RO = 1ull << 7;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;

    write_u64(eng, PGD_A + 0u,  L2_A | DESC_TABLE);
    write_u64(eng, PGD_B + 0u,  L2_B | DESC_TABLE);
    write_u64(eng, PGD_A + 16u, L2_K | DESC_TABLE);
    write_u64(eng, PGD_B + 16u, L2_K | DESC_TABLE);
    write_u64(eng, L2_A + 0u,   L3_A | DESC_TABLE);
    write_u64(eng, L2_B + 0u,   L3_B | DESC_TABLE);
    write_u64(eng, L2_K + 0u,   L3_K | DESC_TABLE);
    write_u64(eng, L2_K + 8u,   0x00200000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);

    for (uint32_t i = 0u; i < 512u; ++i) {
        const uint64_t id_pte = (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
        write_u64(eng, L3_A + i * 8u, id_pte);
        write_u64(eng, L3_B + i * 8u, id_pte);
        write_u64(eng, L3_K + i * 8u, id_pte);
    }
    write_u64(eng, L3_A + 288u * 8u, 0x000A4000ull | DESC_PAGE | ATTR_AF | ATTR_NG | ATTR_SH_IS | ATTR_WBWA);
    write_u64(eng, L3_B + 288u * 8u, 0x000A5000ull | DESC_PAGE | ATTR_AF | ATTR_NG | ATTR_SH_IS | ATTR_WBWA);

    const uint32_t fn_111[] = { 0xE3A0006Fu, 0xE12FFF1Eu }; /* mov r0, #111; bx lr */
    CHECK(fuji_dyn_mem_write(eng, 0x000A0000u, fn_111, sizeof(fn_111)) == 0, "write t37 kcode");
    CHECK(fuji_dyn_mem_write(eng, 0x000A4000u, fn_111, sizeof(fn_111)) == 0, "write t37 ucode");
    CHECK(fuji_dyn_mem_write(eng, 0x000A5000u, fn_111, sizeof(fn_111)) == 0, "write t37 alias code");

    const uint32_t C0_PA = 0x00074000u;
    const uint32_t C1_PA = 0x00074100u;
    const uint32_t C0_PT_PA = 0x00074200u;
    const uint32_t SYNC_PA = 0x00200300u;
    const uint32_t zeros[4] = {0u, 0u, 0u, 0u};

    const uint32_t c0_prog[] = {
        /* wait c1: */
        0xE5940000u, /* 0x00: ldr r0, [r4, #0] */
        0xE3500000u, /* 0x04: cmp r0, #0 */
        0x0AFFFFFCu, /* 0x08: beq 0x00 */
        0xE5862000u, /* 0x0C: str r2, [r6] */
        0xF57FF04Fu, /* 0x10: dsb sy */
        0xE1A00006u, /* 0x14: mov r0, r6 */
        /* ic_loop (0x18): */
        0xE3550000u, /* 0x18: cmp r5, #0 */
        0x0A000003u, /* 0x1C: beq ic_done (0x30) */
        0xEE070F35u, /* 0x20: mcr p15, 0, r0, c7, c5, 1 (ICIMVAU) */
        0xE2800040u, /* 0x24: add r0, r0, #64 */
        0xE2455001u, /* 0x28: sub r5, r5, #1 */
        0xEAFFFFF9u, /* 0x2C: b ic_loop */
        /* ic_done (0x30): */
        0xF57FF04Fu, /* 0x30: dsb sy */
        0xEE070F11u, /* 0x34: mcr p15, 0, r0, c7, c1, 0 (ICIALLUIS) */
        0xF57FF04Fu, /* 0x38: dsb sy */
        0xF57FF06Fu, /* 0x3C: isb sy */
        0xE3A00001u, /* 0x40: mov r0, #1 */
        0xE5840004u, /* 0x44: str r0, [r4, #4] */
        0xE320F003u, /* 0x48: wfi */
    };
    const uint32_t c1_prog[] = {
        0xE12FFF37u, /* blx r7 */
        0xE3A00001u, /* mov r0, #1 */
        0xE5840000u, /* str r0, [r4, #0] */
        /* wait: */
        0xE5940004u, /* ldr r0, [r4, #4] */
        0xE3500000u, /* cmp r0, #0 */
        0x0AFFFFFCu, /* beq wait */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF37u, /* blx r7 */
        0xE5840008u, /* str r0, [r4, #8] */
        0xE320F003u, /* wfi */
    };
    /* Part C program on Core 0:
     *   - Executes under PGD_B (ASID 2) at VA 0x00120000 so L3_B becomes watched in Core 0's MMU
     *   - Switches TTBR0 via mcrr to PGD_A (ASID 1) (preserving L3_B in MMU watch list via on_asid_switch)
     *   - Clears & restores inactive L3_B[288] (PA 0x000A5000), toggles active L3_A[288] AP_RO flag
     *     while keeping PA 0x000A4000, executes ICIALLUIS, then signals Core 1. */
    const uint32_t c0_pt_prog[] = {
        0xE5940000u, /* 0x00: ldr r0, [r4, #0] */
        0xE3500000u, /* 0x04: cmp r0, #0 */
        0x0AFFFFFCu, /* 0x08: beq 0x00 */
        0xE12FFF36u, /* 0x0C: blx r6 (VA 0x00120000 under PGD_B/ASID 2 -> watches L3_B) */
        0xEC410F02u, /* 0x10: mcrr p15, 0, r0, r1, c2 -> TTBR0 = PGD_A | ASID 1 (r0=PGD_A, r1=0x10000) */
        0xF57FF06Fu, /* 0x14: isb sy */
        /* NOTE: set r12 = PGD_A before entry and mcrr r12, r1! Wait: overwrite 0x10 below cleanly. */
        0xE1A00000u, /* 0x18: nop */
        0xE1C780F0u, /* 0x1C: strd r8, r9, [r7] (clear inactive L3_B[288] -> 0) */
        0xE1CA20F0u, /* 0x20: strd r2, r3, [r10] (active L3_A[288] RO toggle) */
        0xF57FF04Fu, /* 0x24: dsb sy */
        0xEE070F11u, /* 0x28: mcr p15, 0, r0, c7, c1, 0 (ICIALLUIS) */
        0xF57FF04Fu, /* 0x2C: dsb sy */
        0xF57FF06Fu, /* 0x30: isb sy */
        0xE3A00001u, /* 0x34: mov r0, #1 */
        0xE5840004u, /* 0x38: str r0, [r4, #4] */
        0xE320F003u, /* 0x3C: wfi */
    };
    uint32_t c0_pt_fixed[16]{};
    std::memcpy(c0_pt_fixed, c0_pt_prog, sizeof(c0_pt_prog));
    /* mcrr p15, 0, r12, r1, c2 = 0xEC41CF02 */
    c0_pt_fixed[4] = 0xEC41CF02u;

    CHECK(fuji_dyn_mem_write(eng, C0_PA, c0_prog, sizeof(c0_prog)) == 0, "write t37 c0");
    CHECK(fuji_dyn_mem_write(eng, C1_PA, c1_prog, sizeof(c1_prog)) == 0, "write t37 c1");
    CHECK(fuji_dyn_mem_write(eng, C0_PT_PA, c0_pt_fixed, sizeof(c0_pt_fixed)) == 0, "write t37 c0_pt");
    fuji_dyn_clear_cache(eng);

    auto setup_cores = [&](uint32_t c0_pc, uint64_t c0_ttbr0, uint32_t c1_target_va) {
        CHECK(fuji_dyn_mem_write(eng, SYNC_PA, zeros, sizeof(zeros)) == 0, "zero sync t37");
        for (uint32_t c = 0u; c < 2u; ++c) {
            fuji_dyn_reset_core(eng, c);
            fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 0u, 0xEEAA4400u);
            fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 1u, 0xFF000004u);
            fuji_dyn_set_cp15(eng, c, 0u, 2u, 0u, 2u, 0xB5013500u);
            fuji_dyn_set_cp15_64(eng, c, 0u, 2u, (c == 0u) ? c0_ttbr0 : (PGD_A | (1ull << 48)));
            fuji_dyn_set_cp15_64(eng, c, 1u, 2u, PGD_A + 16u);
            fuji_dyn_set_cp15(eng, c, 0u, 1u, 0u, 0u, 0x00C5087Du);
            fuji_dyn_set_reg(eng, c, 4u, 0x80200300u);
        }
        fuji_dyn_set_reg(eng, 0u, 15u, c0_pc);
        fuji_dyn_set_reg(eng, 1u, 7u, c1_target_va);
        fuji_dyn_set_reg(eng, 1u, 15u, C1_PA);
    };
    auto run_pair = [&]() {
        FujiDynClusterRequest creq{};
        creq.max_total_ticks = 400000ull;
        creq.runnable_mask = 0x3u;
        creq.quantum = 2048u;
        FujiDynClusterResult cres{};
        CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t37 cluster run");
        CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t37 ALL_WAITING");
    };

    fuji_dyn_set_smp_host_threads(eng, 1u);

    /* Part A: 64-line ICIMVAU loop over VA 0x800A0000 + ICIALLUIS */
    setup_cores(C0_PA, PGD_A | (1ull << 48), 0x800A0000u);
    fuji_dyn_set_reg(eng, 0u, 2u, 0xE3A000DEu); /* mov r0, #222 */
    fuji_dyn_set_reg(eng, 0u, 5u, 64u);          /* all 64 lines of 4 KiB page */
    fuji_dyn_set_reg(eng, 0u, 6u, 0x800A0000u);
    FujiDynJitStats sa0{}, sa1{};
    CHECK(fuji_dyn_get_jit_stats(eng, &sa0) == 0, "t37 A stats before");
    run_pair();
    CHECK(fuji_dyn_get_jit_stats(eng, &sa1) == 0, "t37 A stats after");
    CHECK(read_u32(eng, SYNC_PA + 8u) == 222u, "t37 A Core 1 must observe updated code (222)");
    CHECK(sa1.jit_clear_total == sa0.jit_clear_total,
          "64-line ICIMVAU + ICIALLUIS over executed page must trigger 0 ClearCache");

    /* Part B: Aliased VA overwrite & ICIMVAU at 0x000A5000 while Core 1 executes VA 0x800A5000 */
    setup_cores(C0_PA, PGD_A | (1ull << 48), 0x800A5000u);
    fuji_dyn_set_reg(eng, 0u, 2u, 0xE300014Du); /* movw r0, #333 */
    fuji_dyn_set_reg(eng, 0u, 5u, 8u);
    fuji_dyn_set_reg(eng, 0u, 6u, 0x000A5000u); /* different VA backed by same PA 0x000A5000 */
    FujiDynJitStats sb0{}, sb1{};
    CHECK(fuji_dyn_get_jit_stats(eng, &sb0) == 0, "t37 B stats before");
    run_pair();
    CHECK(fuji_dyn_get_jit_stats(eng, &sb1) == 0, "t37 B stats after");
    CHECK(read_u32(eng, SYNC_PA + 8u) == 333u,
          "t37 B Peer executing aliased VA must observe updated PA instruction (333)");
    CHECK(sb1.jit_clear_total == sb0.jit_clear_total && sb1.jit_clear_xcore_apply == sb0.jit_clear_xcore_apply,
          "aliased VA ICIMVAU must use targeted range inval with 0 ClearCache / 0 xcoreApply");

    /* Part C: Watched inactive L3_B PTE zeroed + active L3_A[288] AP_RO toggled + ICIALLUIS */
    setup_cores(C0_PT_PA, PGD_B | (2ull << 48), 0x00120000u);
    const uint64_t active_ro_pte = 0x000A4000ull | DESC_PAGE | ATTR_AF | ATTR_NG | ATTR_SH_IS | ATTR_AP_RO | ATTR_WBWA;
    fuji_dyn_set_reg(eng, 0u, 6u, 0x00120000u);
    fuji_dyn_set_reg(eng, 0u, 12u, PGD_A);
    fuji_dyn_set_reg(eng, 0u, 1u, 0x00010000u);
    fuji_dyn_set_reg(eng, 0u, 7u, (L3_B - 0x00200000u + 0x80200000u) + 288u * 8u);
    fuji_dyn_set_reg(eng, 0u, 8u, 0u);
    fuji_dyn_set_reg(eng, 0u, 9u, 0u);
    fuji_dyn_set_reg(eng, 0u, 10u, (L3_A - 0x00200000u + 0x80200000u) + 288u * 8u);
    fuji_dyn_set_reg(eng, 0u, 2u, static_cast<uint32_t>(active_ro_pte));
    fuji_dyn_set_reg(eng, 0u, 3u, static_cast<uint32_t>(active_ro_pte >> 32));
    FujiDynJitStats sc0{}, sc1{};
    CHECK(fuji_dyn_get_jit_stats(eng, &sc0) == 0, "t37 C stats before");
    run_pair();
    CHECK(fuji_dyn_get_jit_stats(eng, &sc1) == 0, "t37 C stats after");
    CHECK(read_u32(eng, L3_B + 288u * 8u) == 0u && read_u32(eng, L3_B + 288u * 8u + 4u) == 0u,
          "t37 C L3_B[288] must be zeroed");
    CHECK(read_u32(eng, SYNC_PA + 8u) == 111u, "t37 C Core 1 continues executing 111 after RO toggle");
    CHECK(sc1.pt_write_code_dirty_total == sc0.pt_write_code_dirty_total,
          "inactive L3 PT + active AP toggle must increment pt_write_code_dirty_total by 0");
    CHECK(sc1.jit_clear_total == sc0.jit_clear_total,
          "inactive L3 PT + active AP toggle + ICIALLUIS must trigger 0 ClearCache");

    /* Part D: FUJI_DYN_AUTO_EXCP_USR_DABT auto-delivers USR-mode Data Aborts natively without
     * halting execution, while still trapping PL1 (SVC) Data Aborts for host logging/checks. */
    const uint32_t DABT_VEC_PA = 0x000A7000u;
    const uint32_t DABT_USR_PA = 0x000A8000u;
    const uint32_t dabt_vec[] = {
        0xE320F000u, 0xE320F000u, 0xE320F000u, 0xE320F000u, /* 0x00..0x0C */
        0xE3A0004Du, /* 0x10 (DABT): mov r0, #77 */
        0xE320F003u, /* 0x14: wfi (halts cleanly in ABT mode) */
    };
    const uint32_t dabt_usr[] = {
        0xE3A05000u, /* mov r5, #0 */
        0xE5950000u, /* ldr r0, [r5] -> unmapped 0x0 fault! */
        0xE320F003u, /* wfi (never reached) */
    };
    CHECK(fuji_dyn_mem_write(eng, DABT_VEC_PA, dabt_vec, sizeof(dabt_vec)) == 0, "write t37 D vec");
    CHECK(fuji_dyn_mem_write(eng, DABT_USR_PA, dabt_usr, sizeof(dabt_usr)) == 0, "write t37 D usr");
    fuji_dyn_set_smp_host_threads(eng, 0u);
    fuji_dyn_reset_core(eng, 0u);
    write_u64(eng, L3_A + 0u, 0ull); /* unmap VA 0x00000000 in PGD_A so [r5=0] faults */
    /* Allow EL0 (USR) fetch/read on DABT_USR_PA page via AP[1]=1 (bit 6). */
    write_u64(eng, L3_A + 0xA8u * 8u, 0x000A8000ull | DESC_PAGE | ATTR_AF | ATTR_SH_IS | (1ull << 6) | ATTR_WBWA);
    fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 0u, 0xEEAA4400u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 1u, 0xFF000004u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 2u, 0u, 2u, 0xB5013500u);
    fuji_dyn_set_cp15_64(eng, 0u, 0u, 2u, PGD_A | (1ull << 48));
    fuji_dyn_set_cp15_64(eng, 0u, 1u, 2u, PGD_A + 16u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 12u, 0u, 0u, DABT_VEC_PA); /* VBAR */
    fuji_dyn_set_cp15(eng, 0u, 0u, 1u, 0u, 0u, 0x00C5087Du);
    fuji_dyn_set_auto_exceptions(eng, FUJI_DYN_AUTO_EXCP_USR_DABT);
    /* 1) USR mode DABT auto-delivers natively to VBAR+0x10 -> stops at WFI with r0 == 77! */
    fuji_dyn_set_cpsr(eng, 0u, 0x00000010u);
    fuji_dyn_set_reg(eng, 0u, 15u, DABT_USR_PA);
    FujiDynRunResult dr_usr{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 10000ull, 0u, 0u, &dr_usr) == 0, "t37 D run usr dabt");
    CHECK(dr_usr.stop_reason == FUJI_DYN_STOP_WFI, "USR DABT must auto-deliver without STOP_FAULT_DABT");
    CHECK(fuji_dyn_get_reg(eng, 0u, 0u) == 77u, "USR DABT handler must set r0=77");
    /* 2) PL1 (SVC) mode DABT must still trap as FUJI_DYN_STOP_FAULT_DABT when only USR_DABT is set! */
    fuji_dyn_set_cpsr(eng, 0u, 0x000001D3u);
    fuji_dyn_set_reg(eng, 0u, 0u, 0u);
    fuji_dyn_set_reg(eng, 0u, 15u, DABT_USR_PA);
    FujiDynRunResult dr_svc{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 10000ull, 0u, 0u, &dr_svc) == 0, "t37 D run svc dabt");
    CHECK(dr_svc.stop_reason == FUJI_DYN_STOP_FAULT_DABT, "SVC DABT must still trap when only USR_DABT is set");
    fuji_dyn_set_auto_exceptions(eng, 0u);

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 37. LPAE 64-line ICIMVAU, aliased VA coherency & inactive PT/COW = 0 ClearCache\n");
}

static void test_smp_mt_concurrent_tlbimvaais_storm(FujiDynEngine* eng) {
    /* 4-core SMP-MT stress: Core 0 & Core 1 simultaneously remap non-identity LPAE L3 VAs
     * (VA0=0x50000000, VA1=0x50001000) and flood TLBIMVAAIS cross-core shootdowns while
     * Core 2 & Core 3 concurrently verify every generation reads the exact new physical page. */
    const uint32_t PT    = 0x002C0000u;
    const uint32_t PGD   = PT + 0x0000u;
    const uint32_t L2_U  = PT + 0x1000u;
    const uint32_t L3_U  = PT + 0x2000u;
    const uint32_t L2_M  = PT + 0x3000u;
    const uint32_t L3_M  = PT + 0x4000u;
    const uint32_t L2_K  = PT + 0x5000u;
    const uint32_t L3_K  = PT + 0x6000u;

    const uint32_t PA_0A = 0x000B0000u;
    const uint32_t PA_0B = 0x000B1000u;
    const uint32_t PA_1A = 0x000B2000u;
    const uint32_t PA_1B = 0x000B3000u;
    const uint32_t VA0   = 0x50000000u;
    const uint32_t VA1   = 0x50001000u;

    std::vector<uint8_t> zeros(0x7000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero t38 pt");

    constexpr uint64_t DESC_BLOCK = 1ull;
    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;

    write_u64(eng, PGD + 0u,  L2_U | DESC_TABLE); /* [0..1GiB) */
    write_u64(eng, PGD + 8u,  L2_M | DESC_TABLE); /* [1GiB..2GiB) -> VA 0x40000000+ */
    write_u64(eng, PGD + 16u, L2_K | DESC_TABLE); /* TTBR1 [2GiB..4GiB) */
    write_u64(eng, L2_U + 0u, L3_U | DESC_TABLE);
    write_u64(eng, L2_M + 128u * 8u, L3_M | DESC_TABLE); /* 0x40000000 + 128*2MiB = 0x50000000 */
    write_u64(eng, L2_K + 0u, L3_K | DESC_TABLE);
    write_u64(eng, L2_K + 8u, 0x00200000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);

    for (uint32_t i = 0u; i < 512u; ++i) {
        const uint64_t pte = (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
        write_u64(eng, L3_U + i * 8u, pte);
        write_u64(eng, L3_K + i * 8u, pte);
    }
    const uint64_t pte_0a = PA_0A | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    const uint64_t pte_0b = PA_0B | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    const uint64_t pte_1a = PA_1A | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    const uint64_t pte_1b = PA_1B | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    write_u64(eng, L3_M + 0u, pte_0b);
    write_u64(eng, L3_M + 8u, pte_1b);

    /* SYNC layout @ 0x00200400 (accessed via 0x80200400):
     *   +0x00: gen0, +0x04: ack2, +0x08: gen1, +0x0C: ack3, +0x10: err */
    const uint32_t SYNC_PA = 0x00200400u;
    const uint32_t z5[8]{};
    CHECK(fuji_dyn_mem_write(eng, SYNC_PA, z5, sizeof(z5)) == 0, "zero sync t38");

    /* Remapper program (runs identically on Core 0 for VA0 and Core 1 for VA1):
     *   r0  = L3_M slot VA (0x802C4000 or 0x802C4008)
     *   r1  = VA_target (VA0 or VA1)
     *   r2,r3 = PTE_A (lo, hi)
     *   r4,r5 = PTE_B (lo, hi)
     *   r6  = linear addr of PA_A, r7 = linear addr of PA_B
     *   r8  = &gen, r9 = &ack
     *   r10 = round limit (200), r11 = 0xA0000000 / 0xB0000000 base marker */
    const uint32_t PROG_REMAP = 0x00072000u;
    const uint32_t prog_remap[] = {
        /* 0x00 */ 0xE3A0C001u, /* mov ip, #1 (round) */
        /* loop (0x04): */
        /* 0x04 */ 0xE31C0001u, /* tst ip, #1 */
        /* 0x08 */ 0x0A000008u, /* beq use_b (+8 -> 0x30) */
        /* 0x0C */ 0xE18BC00Cu, /* orr r12_val = r11 | ip (oops overwrite ip! Wait use r14/lr instead!) */
        0xE320F003u,
    };
    (void)prog_remap;
    const uint32_t prog_remap_v2[] = {
        /* r12 = round (1..200), lr = tmp val (note we don't call BL), stack unused:
         *   r0  = slot VA, r1 = target VA, r2/r3 = PTE_A, r4/r5 = PTE_B,
         *   r6  = linear PA_A, r7 = linear PA_B, r8 = &gen, r9 = &ack, r10 = 200, r11 = base_hi */
        /* 0x00 */ 0xE3A0C001u, /* mov r12, #1 */
        /* loop (0x04): */
        /* 0x04 */ 0xE31C0001u, /* tst r12, #1 */
        /* 0x08 */ 0x0A000007u, /* beq use_b (0x08+8+28 = 0x2C) */
        /* use_a (0x0C): */
        /* 0x0C */ 0xE18BE00Cu, /* orr lr, r11, r12 */
        /* 0x10 */ 0xE586E000u, /* str lr, [r6] ; PA_A = base|round */
        /* 0x14 */ 0xE3A0E0FFu, /* mov lr, #0xFF */
        /* 0x18 */ 0xE587E000u, /* str lr, [r7] ; poison inactive PA_B = 0xFF */
        /* 0x1C */ 0xE1C020F0u, /* strd r2, r3, [r0] */
        /* 0x20 */ 0xF57FF04Fu, /* dsb sy */
        /* 0x24 */ 0xEE081F73u, /* mcr p15, 0, r1, c8, c3, 3 (TLBIMVAAIS) */
        /* 0x28 */ 0xEA000006u, /* b barrier (0x28+8+24 = 0x48) */
        /* use_b (0x2C): */
        /* 0x2C */ 0xE18BE00Cu, /* orr lr, r11, r12 */
        /* 0x30 */ 0xE587E000u, /* str lr, [r7] ; PA_B = base|round */
        /* 0x34 */ 0xE3A0E0FFu, /* mov lr, #0xFF */
        /* 0x38 */ 0xE586E000u, /* str lr, [r6] ; poison inactive PA_A = 0xFF */
        /* 0x3C */ 0xE1C040F0u, /* strd r4, r5, [r0] */
        /* 0x40 */ 0xF57FF04Fu, /* dsb sy */
        /* 0x44 */ 0xEE081F73u, /* mcr p15, 0, r1, c8, c3, 3 (TLBIMVAAIS) */
        /* barrier (0x48): */
        /* 0x48 */ 0xF57FF04Fu, /* dsb sy */
        /* 0x4C */ 0xF57FF06Fu, /* isb sy */
        /* 0x50 */ 0xE588C000u, /* str r12, [r8] ; publish gen = round */
        /* wait_ack (0x54): */
        /* 0x54 */ 0xE599E000u, /* ldr lr, [r9] */
        /* 0x58 */ 0xE15E000Cu, /* cmp lr, r12 */
        /* 0x5C */ 0x1AFFFFFCu, /* bne wait_ack (0x5C+8-16 = 0x54) */
        /* 0x60 */ 0xE28CC001u, /* add r12, r12, #1 */
        /* 0x64 */ 0xE15C000Au, /* cmp r12, r10 */
        /* 0x68 */ 0x9AFFFFE5u, /* bls loop (0x68+8-27*4 = 0x04) */
        /* 0x6C */ 0xE320F003u, /* wfi */
    };
    /* Reader program (Core 2 checks VA0, Core 3 checks VA1):
     *   r1  = target VA (VA0 or VA1)
     *   r8  = &gen, r9 = &ack, r10 = 200, r11 = base_hi, r12 = &err */
    const uint32_t PROG_CHECK = 0x00072200u;
    const uint32_t prog_check[] = {
        /* 0x00 */ 0xE3A00001u, /* mov r0, #1 (expected round) */
        /* wait_gen (0x04): */
        /* 0x04 */ 0xE5982000u, /* ldr r2, [r8] */
        /* 0x08 */ 0xE1520000u, /* cmp r2, r0 */
        /* 0x0C */ 0x1AFFFFFCu, /* bne wait_gen (0x0C+8-16 = 0x04) */
        /* 0x10 */ 0xF57FF06Fu, /* isb sy */
        /* 0x14 */ 0xE5913000u, /* ldr r3, [r1] ; read remapped VA */
        /* 0x18 */ 0xE18B4000u, /* orr r4, r11, r0 */
        /* 0x1C */ 0xE1530004u, /* cmp r3, r4 */
        /* 0x20 */ 0x158C3000u, /* strne r3, [r12] ; record bad observed value! */
        /* 0x24 */ 0xE5890000u, /* str r0, [r9] ; ack = expected */
        /* 0x28 */ 0xE2800001u, /* add r0, r0, #1 */
        /* 0x2C */ 0xE150000Au, /* cmp r0, r10 */
        /* 0x30 */ 0x9AFFFFF3u, /* bls wait_gen (0x30+8-13*4 = 0x04) */
        /* 0x34 */ 0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_REMAP, prog_remap_v2, sizeof(prog_remap_v2)) == 0, "write prog_remap t38");
    CHECK(fuji_dyn_mem_write(eng, PROG_CHECK, prog_check, sizeof(prog_check)) == 0, "write prog_check t38");
    fuji_dyn_clear_cache(eng);

    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 0u, 0xEEAA4400u);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 1u, 0xFF000004u);
        fuji_dyn_set_cp15(eng, c, 0u, 2u, 0u, 2u, 0xB5013500u);
        fuji_dyn_set_cp15_64(eng, c, 0u, 2u, PGD);
        fuji_dyn_set_cp15_64(eng, c, 1u, 2u, PGD + 16u);
        fuji_dyn_set_cp15(eng, c, 0u, 1u, 0u, 0u, 0x00C5087Du);
    }
    constexpr uint32_t ROUNDS = 200u;
    /* Core 0 */
    fuji_dyn_set_reg(eng, 0u, 0u, L3_M - 0x00200000u + 0x80200000u);
    fuji_dyn_set_reg(eng, 0u, 1u, VA0);
    fuji_dyn_set_reg(eng, 0u, 2u, static_cast<uint32_t>(pte_0a));
    fuji_dyn_set_reg(eng, 0u, 3u, static_cast<uint32_t>(pte_0a >> 32));
    fuji_dyn_set_reg(eng, 0u, 4u, static_cast<uint32_t>(pte_0b));
    fuji_dyn_set_reg(eng, 0u, 5u, static_cast<uint32_t>(pte_0b >> 32));
    fuji_dyn_set_reg(eng, 0u, 6u, 0x80000000u + PA_0A);
    fuji_dyn_set_reg(eng, 0u, 7u, 0x80000000u + PA_0B);
    fuji_dyn_set_reg(eng, 0u, 8u, 0x80200400u);
    fuji_dyn_set_reg(eng, 0u, 9u, 0x80200404u);
    fuji_dyn_set_reg(eng, 0u, 10u, ROUNDS);
    fuji_dyn_set_reg(eng, 0u, 11u, 0xA0000000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_REMAP);
    /* Core 1 */
    fuji_dyn_set_reg(eng, 1u, 0u, L3_M - 0x00200000u + 0x80200000u + 8u);
    fuji_dyn_set_reg(eng, 1u, 1u, VA1);
    fuji_dyn_set_reg(eng, 1u, 2u, static_cast<uint32_t>(pte_1a));
    fuji_dyn_set_reg(eng, 1u, 3u, static_cast<uint32_t>(pte_1a >> 32));
    fuji_dyn_set_reg(eng, 1u, 4u, static_cast<uint32_t>(pte_1b));
    fuji_dyn_set_reg(eng, 1u, 5u, static_cast<uint32_t>(pte_1b >> 32));
    fuji_dyn_set_reg(eng, 1u, 6u, 0x80000000u + PA_1A);
    fuji_dyn_set_reg(eng, 1u, 7u, 0x80000000u + PA_1B);
    fuji_dyn_set_reg(eng, 1u, 8u, 0x80200408u);
    fuji_dyn_set_reg(eng, 1u, 9u, 0x8020040Cu);
    fuji_dyn_set_reg(eng, 1u, 10u, ROUNDS);
    fuji_dyn_set_reg(eng, 1u, 11u, 0xC0000000u);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_REMAP);
    /* Core 2 */
    fuji_dyn_set_reg(eng, 2u, 1u, VA0);
    fuji_dyn_set_reg(eng, 2u, 8u, 0x80200400u);
    fuji_dyn_set_reg(eng, 2u, 9u, 0x80200404u);
    fuji_dyn_set_reg(eng, 2u, 10u, ROUNDS);
    fuji_dyn_set_reg(eng, 2u, 11u, 0xA0000000u);
    fuji_dyn_set_reg(eng, 2u, 12u, 0x80200410u);
    fuji_dyn_set_reg(eng, 2u, 15u, PROG_CHECK);
    /* Core 3 */
    fuji_dyn_set_reg(eng, 3u, 1u, VA1);
    fuji_dyn_set_reg(eng, 3u, 8u, 0x80200408u);
    fuji_dyn_set_reg(eng, 3u, 9u, 0x8020040Cu);
    fuji_dyn_set_reg(eng, 3u, 10u, ROUNDS);
    fuji_dyn_set_reg(eng, 3u, 11u, 0xC0000000u);
    fuji_dyn_set_reg(eng, 3u, 12u, 0x80200410u);
    fuji_dyn_set_reg(eng, 3u, 15u, PROG_CHECK);

    fuji_dyn_set_smp_host_threads(eng, 1u);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 20000000ull;
    creq.runnable_mask = 0xFu;
    creq.quantum = 2048u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t38 cluster run");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t38 expected ALL_WAITING");
    CHECK(read_u32(eng, SYNC_PA + 0x10u) == 0u, "t38 stale TLB read observed after concurrent TLBIMVAAIS!");
    CHECK(read_u32(eng, SYNC_PA + 0x04u) == ROUNDS && read_u32(eng, SYNC_PA + 0x0Cu) == ROUNDS,
          "t38 all 200 rounds completed across 4 cores");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 38. SMP-MT 4-core concurrent TLBIMVAAIS shootdown storm (%u rounds/pair, 0 stale TLB)\n",
                ROUNDS);
}

static void test_smp_mt_global_pt_watch_peer_write(FujiDynEngine* eng) {
    /* Core 0 pre-populates its direct mmu.page_table_ WRITABLE for physical page L3_SHARED
     * via linear kernel VA BEFORE Core 1 ever watches L3_SHARED. Core 1 then maps & executes
     * VA 0x50000000 via L3_SHARED (PGD_1). Core 0 updates L3_SHARED[0] directly through
     * 0x802C8000 (STRD + TLBIMVAAIS, NO ICIALLUIS!), forcing global PT-watch unpublish &
     * targeted cross-core JIT invalidation without ever having L3_SHARED in Core 0's TTBR0. */
    const uint32_t PT        = 0x002C0000u;
    const uint32_t PGD_0     = PT + 0x0000u;
    const uint32_t PGD_1     = PT + 0x7000u;
    const uint32_t L2_U      = PT + 0x1000u;
    const uint32_t L3_U      = PT + 0x2000u;
    const uint32_t L2_K      = PT + 0x5000u;
    const uint32_t L2_SH     = PT + 0x8000u;
    const uint32_t L3_SH     = PT + 0x9000u; /* 0x002C9000, linear VA 0x802C9000 */

    std::vector<uint8_t> zeros(0xA000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero t39 pt");

    constexpr uint64_t DESC_BLOCK = 1ull;
    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;

    write_u64(eng, PGD_0 + 0u,  L2_U | DESC_TABLE);
    write_u64(eng, PGD_0 + 16u, L2_K | DESC_TABLE);
    write_u64(eng, PGD_1 + 0u,  L2_U | DESC_TABLE);
    write_u64(eng, PGD_1 + 8u,  L2_SH | DESC_TABLE); /* ONLY Core 1 maps L2_SH -> L3_SH! */
    write_u64(eng, PGD_1 + 16u, L2_K | DESC_TABLE);
    write_u64(eng, L2_U + 0u,   L3_U | DESC_TABLE);
    write_u64(eng, L2_SH + 128u * 8u, L3_SH | DESC_TABLE); /* 0x50000000 */
    write_u64(eng, L2_K + 8u, 0x00200000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);

    for (uint32_t i = 0u; i < 512u; ++i) {
        write_u64(eng, L3_U + i * 8u, (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    }

    const uint32_t FN1_PA = 0x000B4000u;
    const uint32_t FN2_PA = 0x000B5000u;
    const uint32_t fn1[] = { 0xE3A0006Fu, 0xE12FFF1Eu }; /* mov r0, #111; bx lr */
    const uint32_t fn2[] = { 0xE300014Du, 0xE12FFF1Eu }; /* movw r0, #333; bx lr */
    CHECK(fuji_dyn_mem_write(eng, FN1_PA, fn1, sizeof(fn1)) == 0, "write t39 fn1");
    CHECK(fuji_dyn_mem_write(eng, FN2_PA, fn2, sizeof(fn2)) == 0, "write t39 fn2");

    const uint64_t pte1 = FN1_PA | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    const uint64_t pte2 = FN2_PA | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    /* Note: Core 0 itself initializes L3_SH[0] = pte1 via linear VA 0x802C9000 BEFORE PGD_1 is active,
     * pre-populating Core 0's mmu.page_table_[0x802C9] as DIRECT WRITABLE! */
    const uint32_t SYNC_PA = 0x00200500u;
    const uint32_t z4[4]{};
    CHECK(fuji_dyn_mem_write(eng, SYNC_PA, z4, sizeof(z4)) == 0, "zero sync t39");

    const uint32_t PROG_C0 = 0x00073000u;
    const uint32_t PROG_C1 = 0x00073200u;
    const uint32_t prog_c0[] = {
        /* r0 = 0x802C9000 (L3_SH VA), r2/r3 = pte1, r4/r5 = pte2, r6 = &sync, r7 = 0x50000000 */
        /* Stage 1: write pte1 BEFORE Core 1 watches L3_SH (makes Core 0 page_table_ writable!) */
        0xE1C020F0u, /* strd r2, r3, [r0] */
        0xF57FF04Fu, /* dsb sy */
        0xE3A01001u, /* mov r1, #1 */
        0xE5861000u, /* str r1, [r6, #0] ; sync[0]=1 -> Core 1 adopts PGD_1 & executes 0x50000000 */
        /* wait sync[1] == 1: */
        0xE5961004u, /* ldr r1, [r6, #4] */
        0xE3510000u, /* cmp r1, #0 */
        0x0AFFFFFCu, /* beq -16 */
        /* Stage 2: write pte2 through pre-mapped 0x802C9000 + TLBIMVAAIS ONLY (NO ICIALLUIS!) */
        0xE1C040F0u, /* strd r4, r5, [r0] */
        0xF57FF04Fu, /* dsb sy */
        0xEE087F73u, /* mcr p15, 0, r7, c8, c3, 3 (TLBIMVAAIS VA 0x50000000) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE3A01002u, /* mov r1, #2 */
        0xE5861000u, /* str r1, [r6, #0] ; sync[0]=2 */
        0xE320F003u, /* wfi */
    };
    const uint32_t prog_c1[] = {
        /* r6 = &sync, r7 = 0x50000000, r8/r9 = PGD_1 */
        /* wait sync[0] == 1: */
        0xE5961000u, /* ldr r1, [r6, #0] */
        0xE3510001u, /* cmp r1, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xEC498F02u, /* mcrr p15, 0, r8, r9, c2 (switch TTBR0 -> PGD_1, watching L3_SH!) */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF37u, /* blx r7 ; call fn1 -> 111 */
        0xE5860008u, /* str r0, [r6, #8] ; sync[2]=111 */
        0xE3A01001u, /* mov r1, #1 */
        0xE5861004u, /* str r1, [r6, #4] ; sync[1]=1 */
        /* wait sync[0] == 2: */
        0xE5961000u, /* ldr r1, [r6, #0] */
        0xE3510002u, /* cmp r1, #2 */
        0x1AFFFFFCu, /* bne -16 */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF37u, /* blx r7 ; MUST execute fn2 -> 333! */
        0xE586000Cu, /* str r0, [r6, #12] ; sync[3]=333 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_C0, prog_c0, sizeof(prog_c0)) == 0, "write prog_c0 t39");
    CHECK(fuji_dyn_mem_write(eng, PROG_C1, prog_c1, sizeof(prog_c1)) == 0, "write prog_c1 t39");
    fuji_dyn_clear_cache(eng);

    for (uint32_t c = 0u; c < 2u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 0u, 0xEEAA4400u);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 1u, 0xFF000004u);
        fuji_dyn_set_cp15(eng, c, 0u, 2u, 0u, 2u, 0xB5013500u);
        fuji_dyn_set_cp15_64(eng, c, 0u, 2u, PGD_0);
        fuji_dyn_set_cp15_64(eng, c, 1u, 2u, PGD_0 + 16u);
        fuji_dyn_set_cp15(eng, c, 0u, 1u, 0u, 0u, 0x00C5087Du);
        fuji_dyn_set_reg(eng, c, 6u, 0x80200500u);
        fuji_dyn_set_reg(eng, c, 7u, 0x50000000u);
    }
    fuji_dyn_set_reg(eng, 0u, 0u, L3_SH - 0x00200000u + 0x80200000u);
    fuji_dyn_set_reg(eng, 0u, 2u, static_cast<uint32_t>(pte1));
    fuji_dyn_set_reg(eng, 0u, 3u, static_cast<uint32_t>(pte1 >> 32));
    fuji_dyn_set_reg(eng, 0u, 4u, static_cast<uint32_t>(pte2));
    fuji_dyn_set_reg(eng, 0u, 5u, static_cast<uint32_t>(pte2 >> 32));
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_C0);

    fuji_dyn_set_reg(eng, 1u, 8u, PGD_1);
    fuji_dyn_set_reg(eng, 1u, 9u, 0u);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_C1);

    fuji_dyn_set_smp_host_threads(eng, 1u);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 400000ull;
    creq.runnable_mask = 0x3u;
    creq.quantum = 2048u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t39 cluster run");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t39 expected ALL_WAITING");
    CHECK(read_u32(eng, SYNC_PA + 8u) == 111u, "t39 initial call must return 111");
    CHECK(read_u32(eng, SYNC_PA + 12u) == 333u, "t39 Core 0 peer PT write must update Core 1 JIT cleanly (333)");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 39. SMP-MT global PT watch & peer writable page_table_ unpublish coherency\n");
}

static void test_smp_mt_ldrex_pt_watch_no_deadlock(FujiDynEngine* eng) {
    /* Verify LDREX/STREX inside mem_read_impl/mem_write_exclusive_impl while holding Dynarmic's
     * global ExclusiveMonitor spinlock NEVER deadlocks when triggering on_pt_watch across active peers. */
    const uint32_t PT      = 0x002D0000u;
    const uint32_t PGD     = PT + 0x0000u;
    const uint32_t L2_U    = PT + 0x1000u;
    const uint32_t L3_U    = PT + 0x2000u;
    const uint32_t L2_L    = PT + 0x3000u; /* VA 0x40000000..0x7FFFFFFF (32 fresh 2 MiB L3 pages!) */
    const uint32_t L3_POOL = PT + 0x10000u; /* 0x002E0000..0x002FFFFF: 32 distinct 4 KiB L3 pages */
    const uint32_t DATA_PA = 0x00202000u;

    std::vector<uint8_t> zeros(0x30000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero t40 pt");
    const uint32_t z16[16]{};
    CHECK(fuji_dyn_mem_write(eng, DATA_PA, z16, sizeof(z16)) == 0, "zero t40 data");

    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;

    write_u64(eng, PGD + 0u, L2_U | DESC_TABLE);
    write_u64(eng, PGD + 8u, L2_L | DESC_TABLE);
    write_u64(eng, L2_U + 0u, L3_U | DESC_TABLE);
    for (uint32_t i = 0u; i < 512u; ++i) {
        write_u64(eng, L3_U + i * 8u, (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    }
    /* Map 32 non-identity VAs (0x40000000 + i*0x200000) through 32 distinct L3 pages onto DATA_PA */
    constexpr uint32_t NUM_L3 = 32u;
    for (uint32_t i = 0u; i < NUM_L3; ++i) {
        const uint32_t l3_pa = L3_POOL + i * 0x1000u;
        write_u64(eng, L2_L + i * 8u, l3_pa | DESC_TABLE);
        write_u64(eng, l3_pa + 0u, (DATA_PA + 0x1000u * 0u) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    }

    /* Each core executes 64 rounds x (walk next fresh L3 page using LDREX/STREX increment on counter).
     * Non-identity VA forces every initial LDREX into mem_read_impl -> watch_pt_page_64 -> on_pt_watch
     * while holding ExclusiveMonitor::lock while the other 3 cores contend on LDREX/STREX! */
    const uint32_t PROG_PA = 0x00074000u;
    const uint32_t prog[] = {
        /* r0 = counter VA base (0x40000000 + core_off), r1 = loop count (32), r2 = stride (0x200000) */
        /* 0x00 */ 0xE3A03000u, /* mov r3, #0 (i = 0) */
        /* loop (0x04): */
        /* 0x04 */ 0xE1904F9Fu, /* ldrex r4, [r0]  <-- first hit per L3 page triggers on_pt_watch under spinlock! */
        /* 0x08 */ 0xE2844001u, /* add r4, r4, #1 */
        /* 0x0C */ 0xE1805F94u, /* strex r5, r4, [r0] */
        /* 0x10 */ 0xE3550000u, /* cmp r5, #0 */
        /* 0x14 */ 0x1AFFFFFAu, /* bne 0x04 (retry LDREX/STREX) */
        /* 0x18 */ 0xE0800002u, /* add r0, r0, r2 (advance to next unwalked 2 MiB VA backed by same DATA_PA!) */
        /* 0x1C */ 0xE2833001u, /* add r3, r3, #1 */
        /* 0x20 */ 0xE1530001u, /* cmp r3, r1 */
        /* 0x24 */ 0x3AFFFFF6u, /* bcc loop (0x04) */
        /* 0x28 */ 0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_PA, prog, sizeof(prog)) == 0, "write prog t40");
    fuji_dyn_clear_cache(eng);

    for (uint32_t c = 0u; c < 4u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 0u, 0xEEAA4400u);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 1u, 0xFF000004u);
        fuji_dyn_set_cp15(eng, c, 0u, 2u, 0u, 2u, 0xB5013500u);
        fuji_dyn_set_cp15_64(eng, c, 0u, 2u, PGD);
        fuji_dyn_set_cp15_64(eng, c, 1u, 2u, PGD);
        fuji_dyn_set_cp15(eng, c, 0u, 1u, 0u, 0u, 0x00C5087Du);
        /* Stagger start offsets/counters cleanly across shared cachelines */
        fuji_dyn_set_reg(eng, c, 0u, 0x40000000u + (c & 1u) * 4u);
        fuji_dyn_set_reg(eng, c, 1u, NUM_L3);
        fuji_dyn_set_reg(eng, c, 2u, 0x00200000u);
        fuji_dyn_set_reg(eng, c, 15u, PROG_PA);
    }

    fuji_dyn_set_smp_host_threads(eng, 1u);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 2000000ull;
    creq.runnable_mask = 0xFu;
    creq.quantum = 512u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t40 cluster run");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t40 expected ALL_WAITING (must not deadlock!)");
    CHECK(read_u32(eng, DATA_PA + 0u) == NUM_L3 * 2u, "t40 counter 0 must equal 2 * NUM_L3");
    CHECK(read_u32(eng, DATA_PA + 4u) == NUM_L3 * 2u, "t40 counter 1 must equal 2 * NUM_L3");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 40. SMP-MT LDREX/STREX + concurrent on_pt_watch deadlock freedom (0 deadlocks, %u/%u updates)\n",
                read_u32(eng, DATA_PA + 0u), read_u32(eng, DATA_PA + 4u));
}

static void test_smp_mt_dynamic_l3_vmalloc_and_peer_identity_fastmem_pt(FujiDynEngine* eng) {
    /* Reproduces Linux vmalloc/module_alloc (0x7f0f3000) dynamic L3 allocation on SMP-MT:
     * Part A: Core 0 links a fresh L3_DYN page (sitting inside identity Fastmem FM_RW RAM!)
     *         into active L2_DYN, populates via identity Fastmem VA -> updates PTE again via
     *         identity Fastmem VA + TLBIMVAAIS (NO ICIALLUIS!) while Core 1 executes at VA 0x50000000.
     * Part B: Core 0 links pre-populated L3_DYN2 into L2_DYN[129]; Peer Core 1 (which still had
     *         0x00306000 identity-mapped RW in Fastmem!) overwrites L3_DYN2[0] -> TLBIMVAAIS -> Core 0 sees 444! */
    const uint32_t PT      = 0x00300000u;
    const uint32_t PGD     = PT + 0x0000u;
    const uint32_t L2_U    = PT + 0x1000u;
    const uint32_t L3_U    = PT + 0x2000u;
    const uint32_t L2_DYN  = PT + 0x4000u;
    const uint32_t L3_DYN  = PT + 0x5000u; /* In [2MiB..4MiB) identity FM_RW RAM! */
    const uint32_t L3_DYN2 = PT + 0x6000u; /* In [2MiB..4MiB) identity FM_RW RAM! */

    std::vector<uint8_t> zeros(0x8000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero t41 pt");

    constexpr uint64_t DESC_BLOCK = 1ull;
    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;

    write_u64(eng, PGD + 0u, L2_U | DESC_TABLE);
    write_u64(eng, PGD + 8u, L2_DYN | DESC_TABLE); /* L2_DYN is initially empty -> L3_DYN & L3_DYN2 NOT watched! */
    write_u64(eng, L2_U + 0u, L3_U | DESC_TABLE);
    write_u64(eng, L2_U + 8u, 0x00200000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    for (uint32_t i = 0u; i < 512u; ++i) {
        write_u64(eng, L3_U + i * 8u, (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    }

    const uint32_t FN1_PA = 0x000B7000u;
    const uint32_t FN2_PA = 0x000B8000u;
    const uint32_t FN3_PA = 0x000B9000u;
    const uint32_t fn1[] = { 0xE3A0006Fu, 0xE12FFF1Eu }; /* mov r0, #111; bx lr */
    const uint32_t fn2[] = { 0xE300014Du, 0xE12FFF1Eu }; /* movw r0, #333; bx lr */
    const uint32_t fn3[] = { 0xE30001BCu, 0xE12FFF1Eu }; /* movw r0, #444; bx lr */
    CHECK(fuji_dyn_mem_write(eng, FN1_PA, fn1, sizeof(fn1)) == 0, "write t41 fn1");
    CHECK(fuji_dyn_mem_write(eng, FN2_PA, fn2, sizeof(fn2)) == 0, "write t41 fn2");
    CHECK(fuji_dyn_mem_write(eng, FN3_PA, fn3, sizeof(fn3)) == 0, "write t41 fn3");

    const uint32_t SYNC_PA = 0x00200600u;
    const uint32_t z8[8]{};
    CHECK(fuji_dyn_mem_write(eng, SYNC_PA, z8, sizeof(z8)) == 0, "zero sync t41");

    const uint64_t pte_fn1 = FN1_PA | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    const uint64_t pte_fn2 = FN2_PA | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    const uint64_t pte_fn3 = FN3_PA | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    const uint64_t l2e_dyn1 = L3_DYN | DESC_TABLE;
    const uint64_t l2e_dyn2 = L3_DYN2 | DESC_TABLE;

    /* Scratch parameter block @ 0x00200680 for cleaner register setup */
    const uint32_t PARAMS_PA = 0x00200680u;
    write_u64(eng, PARAMS_PA + 0x00u, l2e_dyn1);
    write_u64(eng, PARAMS_PA + 0x08u, pte_fn1);
    write_u64(eng, PARAMS_PA + 0x10u, pte_fn2);
    write_u64(eng, PARAMS_PA + 0x18u, l2e_dyn2);
    write_u64(eng, PARAMS_PA + 0x20u, pte_fn3);

    /* Core 0:
     *   r0 = &sync (0x00200600), r1 = &params (0x00200680), r2 = L2_DYN+128*8,
     *   r3 = L3_DYN, r4 = L3_DYN2, r5 = 0x50000000, r6 = 0x50200000 */
    const uint32_t PROG_C0 = 0x00075000u;
    const uint32_t prog_c0[] = {
        /* Wait Core 1 ready to sync its initial view (sync[5] == 1): */
        0xE5907014u, /* ldr r7, [r0, #20] */
        0xE3570000u, /* cmp r7, #0 */
        0x0AFFFFFCu, /* beq -16 */
        /* 1. Link L3_DYN into L2_DYN[128] & populate L3_DYN[0]=pte_fn1 via identity Fastmem: */
        0xE1C180D0u, /* ldrd r8, r9, [r1, #0] (l2e_dyn1) */
        0xE1C280F0u, /* strd r8, r9, [r2, #0] (L2_DYN[128]) */
        0xF57FF04Fu, /* dsb sy */
        0xE1C180D8u, /* ldrd r8, r9, [r1, #8] (pte_fn1) */
        0xE1C380F0u, /* strd r8, r9, [r3, #0] (L3_DYN[0]) */
        0xF57FF04Fu, /* dsb sy */
        0xEE085F73u, /* mcr p15, 0, r5, c8, c3, 3 (TLBIMVAAIS 0x50000000) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE3A07001u, /* mov r7, #1 */
        0xE5807000u, /* str r7, [r0, #0] (sync[0] = 1) */
        /* Wait sync[2] == 1: */
        0xE5907008u, /* ldr r7, [r0, #8] */
        0xE3570001u, /* cmp r7, #1 */
        0x1AFFFFFCu, /* bne -16 */
        /* 2. Update L3_DYN[0]=pte_fn2 via identity Fastmem + TLBIMVAAIS ONLY (NO ICIALLUIS!): */
        0xE1C181D0u, /* ldrd r8, r9, [r1, #16] (pte_fn2) */
        0xE1C380F0u, /* strd r8, r9, [r3, #0] */
        0xF57FF04Fu, /* dsb sy */
        0xEE085F73u, /* mcr p15, 0, r5, c8, c3, 3 (TLBIMVAAIS 0x50000000) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE3A07002u, /* mov r7, #2 */
        0xE5807000u, /* str r7, [r0, #0] (sync[0] = 2) */
        /* Wait sync[2] == 2: */
        0xE5907008u, /* ldr r7, [r0, #8] */
        0xE3570002u, /* cmp r7, #2 */
        0x1AFFFFFCu, /* bne -16 */
        /* 3. Pre-populate L3_DYN2[0]=pte_fn1 BEFORE linking L2_DYN[129], then link L2_DYN[129]: */
        0xE1C180D8u, /* ldrd r8, r9, [r1, #8] (pte_fn1) */
        0xE1C480F0u, /* strd r8, r9, [r4, #0] (L3_DYN2[0]) */
        0xF57FF04Fu, /* dsb sy */
        0xE1C181D8u, /* ldrd r8, r9, [r1, #24] (l2e_dyn2) */
        0xE1C280F8u, /* strd r8, r9, [r2, #8] (L2_DYN[129]) */
        0xF57FF04Fu, /* dsb sy */
        0xEE086F73u, /* mcr p15, 0, r6, c8, c3, 3 (TLBIMVAAIS 0x50200000) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF36u, /* blx r6 -> returns 111 */
        0xE5800018u, /* str r0, [r0, #24] ; wait r0 is &sync!! Use r10=r0 or r12! */
        0xE320F003u,
    };
    (void)prog_c0;
    /* Clean version using r12 = &sync and r0 exclusively for return value: */
    const uint32_t prog_c0_clean[] = {
        /* r12 = &sync (0x00200600), r1 = &params (0x00200680), r2 = L2_DYN+128*8,
         * r3 = L3_DYN, r4 = L3_DYN2, r5 = 0x50000000, r6 = 0x50200000 */
        0xE59C7014u, /* ldr r7, [r12, #20] */
        0xE3570000u, /* cmp r7, #0 */
        0x0AFFFFFCu, /* beq -16 */
        0xE1C180D0u, /* ldrd r8, r9, [r1, #0] (l2e_dyn1) */
        0xE1C280F0u, /* strd r8, r9, [r2, #0] (L2_DYN[128]) */
        0xF57FF04Fu, /* dsb sy */
        0xE1C180D8u, /* ldrd r8, r9, [r1, #8] (pte_fn1) */
        0xE1C380F0u, /* strd r8, r9, [r3, #0] (L3_DYN[0]) */
        0xF57FF04Fu, /* dsb sy */
        0xEE085F73u, /* mcr p15, 0, r5, c8, c3, 3 */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE3A07001u, /* mov r7, #1 */
        0xE58C7000u, /* str r7, [r12, #0] */
        0xE59C7008u, /* ldr r7, [r12, #8] */
        0xE3570001u, /* cmp r7, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xE1C181D0u, /* ldrd r8, r9, [r1, #16] (pte_fn2) */
        0xE1C380F0u, /* strd r8, r9, [r3, #0] */
        0xF57FF04Fu, /* dsb sy */
        0xEE085F73u, /* mcr p15, 0, r5, c8, c3, 3 */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE3A07002u, /* mov r7, #2 */
        0xE58C7000u, /* str r7, [r12, #0] */
        0xE59C7008u, /* ldr r7, [r12, #8] */
        0xE3570002u, /* cmp r7, #2 */
        0x1AFFFFFCu, /* bne -16 */
        0xE1C180D8u, /* ldrd r8, r9, [r1, #8] (pte_fn1) */
        0xE1C480F0u, /* strd r8, r9, [r4, #0] (L3_DYN2[0]) */
        0xF57FF04Fu, /* dsb sy */
        0xE1C181D8u, /* ldrd r8, r9, [r1, #24] (l2e_dyn2) */
        0xE1C280F8u, /* strd r8, r9, [r2, #8] (L2_DYN[129]) */
        0xF57FF04Fu, /* dsb sy */
        0xEE086F73u, /* mcr p15, 0, r6, c8, c3, 3 */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF36u, /* blx r6 -> 111 */
        0xE58C0018u, /* str r0, [r12, #24] (sync[6]=111) */
        0xE3A07003u, /* mov r7, #3 */
        0xE58C7000u, /* str r7, [r12, #0] */
        0xE59C7008u, /* ldr r7, [r12, #8] */
        0xE3570003u, /* cmp r7, #3 */
        0x1AFFFFFCu, /* bne -16 */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF36u, /* blx r6 -> MUST be 444! */
        0xE58C0010u, /* str r0, [r12, #16] (sync[4]=444) */
        0xE320F003u, /* wfi */
    };
    const uint32_t PROG_C1 = 0x00075400u;
    const uint32_t prog_c1[] = {
        /* r12 = &sync, r1 = &params, r4 = L3_DYN2, r5 = 0x50000000, r6 = 0x50200000 */
        /* Signal Core 0 AFTER Core 1 has executed inside MMU-on Fastmem (sync[5]=1): */
        0xE3A07001u, /* mov r7, #1 */
        0xE58C7014u, /* str r7, [r12, #20] */
        /* Wait sync[0] == 1: */
        0xE59C7000u, /* ldr r7, [r12, #0] */
        0xE3570001u, /* cmp r7, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF35u, /* blx r5 -> 111 */
        0xE58C0004u, /* str r0, [r12, #4] (sync[1]=111) */
        0xE3A07001u, /* mov r7, #1 */
        0xE58C7008u, /* str r7, [r12, #8] (sync[2]=1) */
        /* Wait sync[0] == 2: */
        0xE59C7000u, /* ldr r7, [r12, #0] */
        0xE3570002u, /* cmp r7, #2 */
        0x1AFFFFFCu, /* bne -16 */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF35u, /* blx r5 -> MUST be 333! */
        0xE58C000Cu, /* str r0, [r12, #12] (sync[3]=333) */
        0xE3A07002u, /* mov r7, #2 */
        0xE58C7008u, /* str r7, [r12, #8] (sync[2]=2) */
        /* Wait sync[0] == 3: */
        0xE59C7000u, /* ldr r7, [r12, #0] */
        0xE3570003u, /* cmp r7, #3 */
        0x1AFFFFFCu, /* bne -16 */
        /* Peer Core 1 writes L3_DYN2[0] = pte_fn3 via Core 1's identity Fastmem + TLBIMVAAIS! */
        0xE1C182D0u, /* ldrd r8, r9, [r1, #32] (pte_fn3) */
        0xE1C480F0u, /* strd r8, r9, [r4, #0] (L3_DYN2[0]) */
        0xF57FF04Fu, /* dsb sy */
        0xEE086F73u, /* mcr p15, 0, r6, c8, c3, 3 (TLBIMVAAIS 0x50200000) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE3A07003u, /* mov r7, #3 */
        0xE58C7008u, /* str r7, [r12, #8] (sync[2]=3) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_C0, prog_c0_clean, sizeof(prog_c0_clean)) == 0, "write prog_c0 t41");
    CHECK(fuji_dyn_mem_write(eng, PROG_C1, prog_c1, sizeof(prog_c1)) == 0, "write prog_c1 t41");
    fuji_dyn_clear_cache(eng);

    for (uint32_t c = 0u; c < 2u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 0u, 0xEEAA4400u);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 1u, 0xFF000004u);
        fuji_dyn_set_cp15(eng, c, 0u, 2u, 0u, 2u, 0xB5013500u);
        fuji_dyn_set_cp15_64(eng, c, 0u, 2u, PGD);
        fuji_dyn_set_cp15_64(eng, c, 1u, 2u, PGD);
        fuji_dyn_set_cp15(eng, c, 0u, 1u, 0u, 0u, 0x00C5087Du);
        fuji_dyn_set_reg(eng, c, 12u, SYNC_PA);
        fuji_dyn_set_reg(eng, c, 1u, PARAMS_PA);
        fuji_dyn_set_reg(eng, c, 2u, L2_DYN + 128u * 8u);
        fuji_dyn_set_reg(eng, c, 3u, L3_DYN);
        fuji_dyn_set_reg(eng, c, 4u, L3_DYN2);
        fuji_dyn_set_reg(eng, c, 5u, 0x50000000u);
        fuji_dyn_set_reg(eng, c, 6u, 0x50200000u);
    }
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_C0);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_C1);

    FujiDynJitStats st_before{}, st_after{};
    CHECK(fuji_dyn_get_jit_stats(eng, &st_before) == 0, "t41 stats before");
    fuji_dyn_set_smp_host_threads(eng, 1u);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 800000ull;
    creq.runnable_mask = 0x3u;
    creq.quantum = 2048u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t41 cluster run");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t41 expected ALL_WAITING");
    CHECK(fuji_dyn_get_jit_stats(eng, &st_after) == 0, "t41 stats after");
    CHECK(read_u32(eng, SYNC_PA + 4u) == 111u, "t41 Part A initial call must return 111");
    CHECK(read_u32(eng, SYNC_PA + 12u) == 333u, "t41 Part A updated identity Fastmem dynamic L3 PTE must return 333");
    CHECK(read_u32(eng, SYNC_PA + 24u) == 111u, "t41 Part B initial pre-populated L3 call must return 111");
    CHECK(read_u32(eng, SYNC_PA + 16u) == 444u, "t41 Part B peer identity Fastmem write to pre-populated L3 must return 444");
    CHECK(st_after.jit_clear_total == st_before.jit_clear_total,
          "t41 dynamic L3 PT updates + TLBIMVAAIS must trigger 0 global ClearCache");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 41. SMP-MT dynamic LPAE L3 PT linking + peer identity Fastmem PT protection\n");
}

static void test_smp_mt_usr_pabt_undef_fastmem_resync_and_alias_inval_range(FujiDynEngine* eng) {
    /* Part A: Auto-delivered USR-mode PABT (NoExecuteFault) and UNDEF exceptions inside jit->Run()
     *         must resync mode-sensitive Fastmem immediately for kernel PL1 handlers without DABTs.
     * Part B: fuji_dyn_invalidate_range(phys_base) must invalidate non-identity virtual alias JIT blocks. */
    const uint32_t PT   = 0x00310000u;
    const uint32_t PGD  = PT + 0x0000u;
    const uint32_t L2_U = PT + 0x1000u;
    const uint32_t L3_U = PT + 0x2000u;
    const uint32_t L2_K = PT + 0x3000u;
    const uint32_t L3_K = PT + 0x4000u;

    std::vector<uint8_t> zeros(0x6000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero t42 pt");

    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_AP1   = 1ull << 6; /* User accessible */
    constexpr uint64_t ATTR_XN    = 1ull << 54;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;

    write_u64(eng, PGD + 0u,  L2_U | DESC_TABLE);
    write_u64(eng, PGD + 16u, L2_K | DESC_TABLE);
    write_u64(eng, L2_U + 0u, L3_U | DESC_TABLE);
    write_u64(eng, L2_K + 0u, L3_K | DESC_TABLE);

    for (uint32_t i = 0u; i < 512u; ++i) {
        const uint64_t id_priv = (static_cast<uint64_t>(i) << 12) | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
        write_u64(eng, L3_U + i * 8u, id_priv);
        write_u64(eng, L3_K + i * 8u, id_priv);
    }

    const uint32_t VEC_PA      = 0x000C0000u; /* PL1-only vector page */
    const uint32_t USR_CODE_PA = 0x000C1000u; /* USR RWX */
    const uint32_t KDATA_PA    = 0x000C2000u; /* PL1-only RW data page (USR -> PROT_NONE!) */
    const uint32_t USR_NX_PA   = 0x000C3000u; /* USR RW + XN */
    const uint32_t ALIAS_PA    = 0x000C4000u; /* Mapped at VA 0x800C4000 */

    write_u64(eng, L3_U + (USR_CODE_PA >> 12) * 8u,
              USR_CODE_PA | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_AP1 | ATTR_WBWA);
    write_u64(eng, L3_U + (USR_NX_PA >> 12) * 8u,
              USR_NX_PA | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_AP1 | ATTR_XN | ATTR_WBWA);

    /* Vector handlers at VBAR = VEC_PA:
     *   +0x04 (UNDEF): ldr r0, [r8]; add r0, r0, #16; str r0, [r8]; wfi
     *   +0x0C (PABT):  ldr r0, [r8]; add r0, r0, #1;  str r0, [r8]; wfi */
    const uint32_t vec_prog[] = {
        0xE320F000u, /* 0x00 Reset: nop */
        0xE5980000u, /* 0x04 UNDEF: ldr r0, [r8] */
        0xE2800010u, /* 0x08: add r0, r0, #16 */
        0xE5880000u, /* 0x0C? Wait vector slots are only 4 bytes apart! Branch to handler stubs! */
    };
    (void)vec_prog;
    const uint32_t vec_tbl[] = {
        0xEA00000Eu, /* 0x00: b 0x40 (unused) */
        0xEA00000Du, /* 0x04 UNDEF -> 0x04+8+0x34 = 0x40 */
        0xEA00000Cu, /* 0x08 SVC */
        0xEA000013u, /* 0x0C PABT  -> 0x0C+8+0x4C = 0x60 */
        0xEA00000Au, /* 0x10 DABT */
    };
    const uint32_t vec_undef_stub[] = {
        0xE5980000u, /* ldr r0, [r8] (PL1-only KDATA_PA via Fastmem!) */
        0xE2800010u, /* add r0, r0, #16 */
        0xE5880000u, /* str r0, [r8] */
        0xE320F003u, /* wfi */
    };
    const uint32_t vec_pabt_stub[] = {
        0xE5980000u, /* ldr r0, [r8] (PL1-only KDATA_PA via Fastmem!) */
        0xE2800001u, /* add r0, r0, #1 */
        0xE5880000u, /* str r0, [r8] */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, VEC_PA + 0x00u, vec_tbl, sizeof(vec_tbl)) == 0, "write t42 vec_tbl");
    CHECK(fuji_dyn_mem_write(eng, VEC_PA + 0x40u, vec_undef_stub, sizeof(vec_undef_stub)) == 0, "write t42 undef_stub");
    CHECK(fuji_dyn_mem_write(eng, VEC_PA + 0x60u, vec_pabt_stub, sizeof(vec_pabt_stub)) == 0, "write t42 pabt_stub");

    const uint32_t usr_code[] = {
        0xE12FFF39u, /* +0x00: blx r9 (jumps to NX USR_NX_PA -> PABT) */
        0xE320F003u, /* +0x04: unreachable */
        0xE320F000u, /* +0x08: nop */
        0xE320F000u, /* +0x0C: nop */
        0xE7F000F0u, /* +0x10: udf #0 -> UNDEF */
    };
    CHECK(fuji_dyn_mem_write(eng, USR_CODE_PA, usr_code, sizeof(usr_code)) == 0, "write t42 usr_code");
    const uint32_t init_kdata = 0x12340000u;
    CHECK(fuji_dyn_mem_write(eng, KDATA_PA, &init_kdata, sizeof(init_kdata)) == 0, "write t42 kdata");
    const uint32_t nop_w = 0xE320F000u;
    CHECK(fuji_dyn_mem_write(eng, USR_NX_PA, &nop_w, sizeof(nop_w)) == 0, "write t42 nx page");

    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_smp_host_threads(eng, 0u);
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 0u, 0xEEAA4400u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 1u, 0xFF000004u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 2u, 0u, 2u, 0xB5013500u);
    fuji_dyn_set_cp15_64(eng, 0u, 0u, 2u, PGD);
    fuji_dyn_set_cp15_64(eng, 0u, 1u, 2u, PGD);
    fuji_dyn_set_cp15(eng, 0u, 0u, 12u, 0u, 0u, VEC_PA);
    fuji_dyn_set_cp15(eng, 0u, 0u, 1u, 0u, 0u, 0x00C5087Du);
    fuji_dyn_set_auto_exceptions(eng, FUJI_DYN_AUTO_EXCP_PABT | FUJI_DYN_AUTO_EXCP_UNDEF);

    /* Case 1: USR NoExecuteFault -> auto PABT handler accesses PL1-only KDATA_PA immediately in same jit->Run() */
    fuji_dyn_set_cpsr(eng, 0u, 0x00000010u);
    fuji_dyn_set_reg(eng, 0u, 8u, KDATA_PA);
    fuji_dyn_set_reg(eng, 0u, 9u, USR_NX_PA);
    fuji_dyn_set_reg(eng, 0u, 15u, USR_CODE_PA);
    FujiDynRunResult rr_pabt{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 10000ull, 0u, 0u, &rr_pabt) == 0, "t42 run usr pabt");
    CHECK(rr_pabt.stop_reason == FUJI_DYN_STOP_WFI, "USR PABT vector must access PL1 KDATA without DABT");
    CHECK(read_u32(eng, KDATA_PA) == 0x12340001u, "USR PABT vector must increment KDATA_PA to 0x12340001");

    /* Case 2: USR UndefinedInstruction -> auto UNDEF handler accesses PL1-only KDATA_PA immediately */
    fuji_dyn_set_cpsr(eng, 0u, 0x00000010u);
    fuji_dyn_set_reg(eng, 0u, 8u, KDATA_PA);
    fuji_dyn_set_reg(eng, 0u, 15u, USR_CODE_PA + 0x10u);
    FujiDynRunResult rr_undef{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 10000ull, 0u, 0u, &rr_undef) == 0, "t42 run usr undef");
    CHECK(rr_undef.stop_reason == FUJI_DYN_STOP_WFI, "USR UNDEF vector must access PL1 KDATA without DABT");
    CHECK(read_u32(eng, KDATA_PA) == 0x12340011u, "USR UNDEF vector must increment KDATA_PA to 0x12340011");

    fuji_dyn_set_auto_exceptions(eng, 0u);

    /* Part B: fuji_dyn_invalidate_range(phys_base) invalidates aliased VA 0x800C4000 across SMP cores */
    const uint32_t fn_111[] = { 0xE3A0006Fu, 0xE12FFF1Eu }; /* mov r0, #111; bx lr */
    const uint32_t fn_555[] = { 0xE300022Bu, 0xE12FFF1Eu }; /* movw r0, #555; bx lr */
    const uint32_t CALL_VA  = 0x800C4000u; /* non-identity alias -> PA 0x000C4000 */
    const uint32_t CALLER_PA = 0x00076000u;
    const uint32_t caller_prog[] = {
        0xE12FFF37u, /* blx r7 */
        0xE5860000u, /* str r0, [r6] */
        0xE320F003u, /* wfi */
    };
    const uint32_t RES_PA = 0x000C5000u;
    const uint32_t zres[2]{};
    CHECK(fuji_dyn_mem_write(eng, RES_PA, zres, sizeof(zres)) == 0, "zero t42 res");
    CHECK(fuji_dyn_mem_write(eng, ALIAS_PA, fn_111, sizeof(fn_111)) == 0, "write t42 alias 111");
    CHECK(fuji_dyn_mem_write(eng, CALLER_PA, caller_prog, sizeof(caller_prog)) == 0, "write t42 caller");
    fuji_dyn_clear_cache(eng);

    for (uint32_t c = 0u; c < 2u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 0u, 0xEEAA4400u);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 1u, 0xFF000004u);
        fuji_dyn_set_cp15(eng, c, 0u, 2u, 0u, 2u, 0xB5013500u);
        fuji_dyn_set_cp15_64(eng, c, 0u, 2u, PGD);
        fuji_dyn_set_cp15_64(eng, c, 1u, 2u, PGD + 16u);
        fuji_dyn_set_cp15(eng, c, 0u, 1u, 0u, 0u, 0x00C5087Du);
        fuji_dyn_set_reg(eng, c, 6u, RES_PA + c * 4u);
        fuji_dyn_set_reg(eng, c, 7u, CALL_VA);
        fuji_dyn_set_reg(eng, c, 15u, CALLER_PA);
    }
    fuji_dyn_set_smp_host_threads(eng, 1u);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 200000ull;
    creq.runnable_mask = 0x3u;
    creq.quantum = 2048u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t42 Part B first run");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t42 Part B first ALL_WAITING");
    CHECK(read_u32(eng, RES_PA + 0u) == 111u && read_u32(eng, RES_PA + 4u) == 111u, "t42 Part B initial 111");

    /* Host overwrites physical PA 0x000C4000 and calls fuji_dyn_invalidate_range(phys_base=0x000C4000) ONLY */
    CHECK(fuji_dyn_mem_write(eng, ALIAS_PA, fn_555, sizeof(fn_555)) == 0, "write t42 alias 555");
    fuji_dyn_invalidate_range(eng, ALIAS_PA, 4096u);
    for (uint32_t c = 0u; c < 2u; ++c) {
        fuji_dyn_set_reg(eng, c, 6u, RES_PA + c * 4u);
        fuji_dyn_set_reg(eng, c, 7u, CALL_VA);
        fuji_dyn_set_reg(eng, c, 15u, CALLER_PA);
    }
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t42 Part B second run");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t42 Part B second ALL_WAITING");
    CHECK(read_u32(eng, RES_PA + 0u) == 555u && read_u32(eng, RES_PA + 4u) == 555u,
          "fuji_dyn_invalidate_range(phys) must invalidate aliased VA 0x800C4000 across all cores");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 42. USR PABT/UNDEF Fastmem resync + fuji_dyn_invalidate_range aliased VA coherency\n");
}

static void test_lpae_pgd_l3_unlink_and_dynamic_watch_zero_jit_clear(FujiDynEngine* eng) {
    /* Regression test for Linux 6.6.63 LPAE process fork/exec/exit ClearCache storm:
     *   Part A: Unlinking an LPAE L3 table with >32 (48) non-contiguous executed pages via
     *           L2[idx] = 0 + TLBIMVAAIS + ICIALLUIS must targeted-invalidate with 0 ClearCache().
     *   Part B: Clearing an L1 1 GiB PGD slot (using two 32-bit STR writes) + TLBIALLIS + ICIALLUIS
     *           must scan L2/L3 without clearing unrelated VAs or triggering ClearCache().
     *   Part C: 2-core SMP-MT 0 -> valid mapping of an already-executed physical code page into
     *           another process's L3 table (and dynamic PT walk) must trigger 0 ClearCache(). */
    const uint32_t PT          = 0x000D0000u;
    const uint32_t PGD_KERN    = PT + 0x0000u;
    const uint32_t L2_K        = PT + 0x1000u;
    const uint32_t L3_K        = PT + 0x2000u;
    const uint32_t PGD_A       = PT + 0x3000u;
    const uint32_t L2_U0       = PT + 0x4000u;
    const uint32_t L3_U0       = PT + 0x5000u;
    const uint32_t L3_SCAT     = PT + 0x6000u;
    const uint32_t L3_SCAT2    = PT + 0x7000u;
    const uint32_t L3_U0_EXTRA = PT + 0x8000u;
    const uint32_t L2_U1       = PT + 0x9000u;
    const uint32_t L3_U1       = PT + 0xA000u;
    const uint32_t PGD_B       = PT + 0xB000u;
    const uint32_t L2_B0       = PT + 0xC000u;
    const uint32_t L2_B1       = PT + 0xD000u;
    const uint32_t L3_B0       = PT + 0xE000u;
    const uint32_t L3_B1       = PT + 0xF000u;

    std::vector<uint8_t> zeros(0x10000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero t43 pt");

    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;
    const uint64_t base_attr = DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;

    write_u64(eng, PGD_KERN + 16u, L2_K | DESC_TABLE);
    write_u64(eng, L2_K + 0u, L3_K | DESC_TABLE);
    for (uint32_t i = 0u; i < 512u; ++i) {
        write_u64(eng, L3_K + i * 8u, (static_cast<uint64_t>(i) << 12) | base_attr);
        write_u64(eng, L3_U0 + i * 8u, (static_cast<uint64_t>(i) << 12) | base_attr);
        write_u64(eng, L3_B0 + i * 8u, (static_cast<uint64_t>(i) << 12) | base_attr);
    }

    const uint32_t SCAT_PA_BASE = 0x00180000u; /* 48 PAs (0x00180000..0x001AF000) mapped at alternating L3 slots */
    const uint32_t NEW_FN_PA    = 0x001F0000u;
    const uint32_t KHOT_FN_PA   = 0x000C8000u;
    const uint32_t UHOT_FN_PA   = 0x000C9000u;
    const uint32_t BHOT_FN_PA   = 0x000CA000u;
    const uint32_t LIBC_PA      = 0x001F4000u;
    const uint32_t SYNC_PA      = 0x001F5000u;

    for (uint32_t idx = 0u; idx < 48u; ++idx) {
        const uint32_t slot = idx * 2u; /* alternating pages -> 48 non-contiguous runs */
        const uint32_t pa = SCAT_PA_BASE + idx * 4096u;
        const uint32_t fn[2] = { 0xE3A00064u + idx, 0xE12FFF1Eu }; /* mov r0, #(100+idx); bx lr */
        CHECK(fuji_dyn_mem_write(eng, pa, fn, sizeof(fn)) == 0, "write t43 scattered fn");
        write_u64(eng, L3_SCAT + slot * 8u, pa | base_attr);
    }
    const uint32_t fn_77[]  = { 0xE3A0004Du, 0xE12FFF1Eu }; /* mov r0, #77; bx lr */
    const uint32_t fn_55[]  = { 0xE3A00037u, 0xE12FFF1Eu }; /* mov r0, #55; bx lr */
    const uint32_t fn_88[]  = { 0xE3A00058u, 0xE12FFF1Eu }; /* mov r0, #88; bx lr */
    const uint32_t fn_99[]  = { 0xE3A00063u, 0xE12FFF1Eu }; /* mov r0, #99; bx lr */
    const uint32_t fn_123[] = { 0xE3A0007Bu, 0xE12FFF1Eu }; /* mov r0, #123; bx lr */
    CHECK(fuji_dyn_mem_write(eng, NEW_FN_PA, fn_77, sizeof(fn_77)) == 0, "write t43 fn_77");
    CHECK(fuji_dyn_mem_write(eng, KHOT_FN_PA, fn_55, sizeof(fn_55)) == 0, "write t43 khot");
    CHECK(fuji_dyn_mem_write(eng, UHOT_FN_PA, fn_88, sizeof(fn_88)) == 0, "write t43 uhot");
    CHECK(fuji_dyn_mem_write(eng, BHOT_FN_PA, fn_99, sizeof(fn_99)) == 0, "write t43 bhot");
    CHECK(fuji_dyn_mem_write(eng, LIBC_PA, fn_123, sizeof(fn_123)) == 0, "write t43 libc");

    write_u64(eng, L3_SCAT2 + 0u, NEW_FN_PA | base_attr);
    write_u64(eng, L3_U0_EXTRA + 0u, UHOT_FN_PA | base_attr);
    write_u64(eng, L3_U1 + 0u, NEW_FN_PA | base_attr);
    write_u64(eng, L3_B1 + 0u, BHOT_FN_PA | base_attr);       /* VA 0x40600000 -> BHOT_FN_PA */

    /* PGD_A layout */
    write_u64(eng, PGD_A + 0u, L2_U0 | DESC_TABLE);
    write_u64(eng, PGD_A + 8u, L2_U1 | DESC_TABLE);
    write_u64(eng, L2_U0 + 0u, L3_U0 | DESC_TABLE);
    write_u64(eng, L2_U0 + 8u, L3_SCAT | DESC_TABLE);       /* VA 0x00200000 */
    write_u64(eng, L2_U0 + 16u, L3_U0_EXTRA | DESC_TABLE);  /* VA 0x00400000 */
    write_u64(eng, L2_U1 + 0u, L3_U1 | DESC_TABLE);         /* VA 0x40000000 */

    /* PGD_B layout (VA 0x40600000 in PGD_B[1] + LIBC_PA mapped dynamically at VA 0x001D0000) */
    write_u64(eng, PGD_B + 0u, L2_B0 | DESC_TABLE);
    write_u64(eng, PGD_B + 8u, L2_B1 | DESC_TABLE);
    write_u64(eng, L2_B0 + 0u, L3_B0 | DESC_TABLE);
    write_u64(eng, L2_B1 + 0x18u, L3_B1 | DESC_TABLE);      /* j=3 -> VA 0x40600000 */

    /* Driver programs */
    const uint32_t PROG_WARM_SCAT = 0x00077000u;
    const uint32_t prog_warm_scat[] = {
        /* r4 = 0x00200000, r5 = 48, r6 = 0 (sum) */
        0xE12FFF34u, /* blx r4 */
        0xE0866000u, /* add r6, r6, r0 */
        0xE2844A02u, /* add r4, r4, #0x2000 (2 pages) */
        0xE2555001u, /* subs r5, r5, #1 */
        0x1AFFFFFAu, /* bne -24 */
        0xE320F003u, /* wfi */
    };
    const uint32_t PROG_CALL_HOT = 0x00077100u;
    const uint32_t prog_call_hot[] = {
        0xE12FFF34u, /* blx r4 */
        0xE1A06000u, /* mov r6, r0 */
        0xE12FFF35u, /* blx r5 */
        0xE1A07000u, /* mov r7, r0 */
        0xE320F003u, /* wfi */
    };
    const uint32_t PROG_UNLINK_L3 = 0x00077200u;
    const uint32_t prog_unlink_l3[] = {
        /* r2 = &L2_U0[1], r8:r9 = 0, r10:r11 = L3_SCAT2|3, r4 = 0x00200000 */
        0xE1C280F0u, /* strd r8, r9, [r2] (unlink L3_SCAT!) */
        0xF57FF04Fu, /* dsb sy */
        0xEE084F73u, /* mcr p15, 0, r4, c8, c3, 3 (TLBIMVAAIS 0x00200000) */
        0xEE070F11u, /* mcr p15, 0, r0, c7, c1, 0 (ICIALLUIS) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE1C2A0F0u, /* strd r10, r11, [r2] (relink L3_SCAT2!) */
        0xF57FF04Fu, /* dsb sy */
        0xEE084F73u, /* TLBIMVAAIS */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF34u, /* blx r4 -> MUST return 77 */
        0xE320F003u, /* wfi */
    };
    const uint32_t PROG_CLEAR_PGD1_STR32 = 0x00077300u;
    const uint32_t prog_clear_pgd1_str32[] = {
        /* r2 = &PGD_A[1], r3 = 0, clear high then low 32-bit word via STR, TLBIALLIS + ICIALLUIS, then call r4 & r5 */
        0xE5823004u, /* str r3, [r2, #4] */
        0xE5823000u, /* str r3, [r2, #0] */
        0xF57FF04Fu, /* dsb sy */
        0xEE080F13u, /* mcr p15, 0, r0, c8, c3, 0 (TLBIALLIS) */
        0xEE070F11u, /* mcr p15, 0, r0, c7, c1, 0 (ICIALLUIS) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF34u, /* blx r4 (0x00400000 -> 88) */
        0xE1A06000u, /* mov r6, r0 */
        0xE12FFF35u, /* blx r5 (0x800C8000 -> 55) */
        0xE1A07000u, /* mov r7, r0 */
        0xE320F003u, /* wfi */
    };

    CHECK(fuji_dyn_mem_write(eng, PROG_WARM_SCAT, prog_warm_scat, sizeof(prog_warm_scat)) == 0, "write t43 warm scat");
    CHECK(fuji_dyn_mem_write(eng, PROG_CALL_HOT, prog_call_hot, sizeof(prog_call_hot)) == 0, "write t43 call hot");
    CHECK(fuji_dyn_mem_write(eng, PROG_UNLINK_L3, prog_unlink_l3, sizeof(prog_unlink_l3)) == 0, "write t43 unlink l3");
    CHECK(fuji_dyn_mem_write(eng, PROG_CLEAR_PGD1_STR32, prog_clear_pgd1_str32, sizeof(prog_clear_pgd1_str32)) == 0,
          "write t43 clear pgd1");

    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_smp_host_threads(eng, 0u);

    auto init_lpae_core = [&](uint32_t core, uint64_t ttbr0) {
        fuji_dyn_reset_core(eng, core);
        fuji_dyn_set_cp15(eng, core, 0u, 10u, 2u, 0u, 0xEEAA4400u);
        fuji_dyn_set_cp15(eng, core, 0u, 10u, 2u, 1u, 0xFF000004u);
        fuji_dyn_set_cp15(eng, core, 0u, 2u, 0u, 2u, 0xB5013500u);
        fuji_dyn_set_cp15_64(eng, core, 0u, 2u, ttbr0);
        fuji_dyn_set_cp15_64(eng, core, 1u, 2u, PGD_KERN + 16u);
        fuji_dyn_set_cp15(eng, core, 0u, 1u, 0u, 0u, 0x00C5087Du);
    };

    FujiDynRunResult rr{};
    /* Warmup PGD_B first (so VA 0x40600000 sits in exec_vpages + JIT cache) */
    init_lpae_core(0u, PGD_B | (2ull << 48));
    fuji_dyn_set_reg(eng, 0u, 4u, 0x40600000u);
    fuji_dyn_set_reg(eng, 0u, 5u, 0x800C8000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_CALL_HOT);
    CHECK(fuji_dyn_run_fast(eng, 0u, 50000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t43 warm PGD_B");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 99u && fuji_dyn_get_reg(eng, 0u, 7u) == 55u, "t43 PGD_B warmup vals");

    /* Switch Core 0 to PGD_A (preserving SCTLR.M=1 and JIT cache) and execute scattered pages + hot fns */
    fuji_dyn_set_cp15_64(eng, 0u, 0u, 2u, PGD_A | (1ull << 48));
    fuji_dyn_set_reg(eng, 0u, 4u, 0x00200000u);
    fuji_dyn_set_reg(eng, 0u, 5u, 48u);
    fuji_dyn_set_reg(eng, 0u, 6u, 0u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_WARM_SCAT);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t43 warm scat");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 48u * 100u + (47u * 48u) / 2u, "t43 warm scat sum");

    fuji_dyn_set_reg(eng, 0u, 4u, 0x40000000u);
    fuji_dyn_set_reg(eng, 0u, 5u, 0x00400000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_CALL_HOT);
    CHECK(fuji_dyn_run_fast(eng, 0u, 50000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t43 warm hot");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 77u && fuji_dyn_get_reg(eng, 0u, 7u) == 88u, "t43 hot vals");

    FujiDynJitStats st0{}, st1{}, st2{}, st3{};
    CHECK(fuji_dyn_get_jit_stats(eng, &st0) == 0, "t43 st0");

    /* Part A: Unlink L3_SCAT (48 scattered pages) + relink L3_SCAT2 */
    fuji_dyn_set_reg(eng, 0u, 2u, L2_U0 + 8u);
    fuji_dyn_set_reg(eng, 0u, 8u, 0u);
    fuji_dyn_set_reg(eng, 0u, 9u, 0u);
    fuji_dyn_set_reg(eng, 0u, 10u, static_cast<uint32_t>(L3_SCAT2 | DESC_TABLE));
    fuji_dyn_set_reg(eng, 0u, 11u, 0u);
    fuji_dyn_set_reg(eng, 0u, 4u, 0x00200000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_UNLINK_L3);
    CHECK(fuji_dyn_run_fast(eng, 0u, 50000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t43 Part A run");
    CHECK(fuji_dyn_get_reg(eng, 0u, 0u) == 77u, "t43 Part A relinked L3_SCAT2 must return 77");
    CHECK(fuji_dyn_get_jit_stats(eng, &st1) == 0, "t43 st1");
    CHECK(st1.jit_clear_total == st0.jit_clear_total,
          "t43 Part A unlinking L3 with >32 scattered executed pages must trigger 0 ClearCache");
    CHECK(st1.pt_write_code_dirty_total == st0.pt_write_code_dirty_total,
          "t43 Part A unlinking L3 with >32 scattered executed pages must trigger 0 pt_write_code_dirty");

    /* Unrelated hot blocks 0x00400000 and 0x800C8000 must still be in JIT cache (0 translated_fetches) */
    fuji_dyn_set_reg(eng, 0u, 4u, 0x00400000u);
    fuji_dyn_set_reg(eng, 0u, 5u, 0x800C8000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_CALL_HOT);
    CHECK(fuji_dyn_run_fast(eng, 0u, 50000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t43 hot check A");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 88u && fuji_dyn_get_reg(eng, 0u, 7u) == 55u, "t43 hot vals A");
    CHECK(rr.translated_fetches == 0u, "t43 Part A unrelated JIT blocks must remain cached (0 translated_fetches)");

    /* Part B: Clear 1 GiB PGD_A[1] via two 32-bit STR writes + TLBIALLIS + ICIALLUIS */
    fuji_dyn_set_reg(eng, 0u, 2u, PGD_A + 8u);
    fuji_dyn_set_reg(eng, 0u, 3u, 0u);
    fuji_dyn_set_reg(eng, 0u, 4u, 0x00400000u);
    fuji_dyn_set_reg(eng, 0u, 5u, 0x800C8000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_CLEAR_PGD1_STR32);
    CHECK(fuji_dyn_run_fast(eng, 0u, 50000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t43 Part B run");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 88u && fuji_dyn_get_reg(eng, 0u, 7u) == 55u, "t43 Part B survivor vals");
    CHECK(fuji_dyn_get_jit_stats(eng, &st2) == 0, "t43 st2");
    CHECK(st2.jit_clear_total == st1.jit_clear_total,
          "t43 Part B clearing L1 1 GiB PGD[1] via 32-bit STR writes must trigger 0 ClearCache");
    CHECK(st2.pt_write_code_dirty_total == st1.pt_write_code_dirty_total,
          "t43 Part B clearing L1 1 GiB PGD[1] must trigger 0 pt_write_code_dirty");

    /* Switch back to PGD_B without clearing: VA 0x40600000 (inside PGD[1] slot!) must stay cached in JIT (0 fetches)! */
    fuji_dyn_set_cp15_64(eng, 0u, 0u, 2u, PGD_B | (2ull << 48));
    fuji_dyn_set_reg(eng, 0u, 4u, 0x40600000u);
    fuji_dyn_set_reg(eng, 0u, 5u, 0x800C8000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_CALL_HOT);
    CHECK(fuji_dyn_run_fast(eng, 0u, 50000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t43 PGD_B after B");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 99u && fuji_dyn_get_reg(eng, 0u, 7u) == 55u, "t43 PGD_B vals after B");
    CHECK(rr.translated_fetches == 0u, "t43 Part B unrelated VA in PGD_B[1] must remain cached (0 translated_fetches)");

    /* Part C: 2-core SMP-MT 0 -> valid mapping of previously-executed physical code page (LIBC_PA) */
    const uint32_t PROG_C0_LIBC = 0x00077400u;
    const uint32_t prog_c0_libc[] = {
        /* Execute LIBC_PA at VA 0x001F4000, set sync[0]=1, wait sync[1]==1, WFI */
        0xE12FFF34u, /* blx r4 (0x001F4000 -> 123) */
        0xE3A07001u, /* mov r7, #1 */
        0xE58C7000u, /* str r7, [r12, #0] */
        0xE59C7004u, /* ldr r7, [r12, #4] */
        0xE3570001u, /* cmp r7, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xE320F003u, /* wfi */
    };
    const uint32_t PROG_C1_MAP_LIBC = 0x00077500u;
    const uint32_t prog_c1_map_libc[] = {
        /* Wait sync[0]==1, map L3_B0[0x1D0] (VA 0x001D0000 -> LIBC_PA via STR high then low!),
         * ICIALLUIS, call 0x001D0000 -> 123, store to sync[2], set sync[1]=1, WFI */
        0xE59C7000u, /* ldr r7, [r12, #0] */
        0xE3570001u, /* cmp r7, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xE5829004u, /* str r9, [r2, #4] */
        0xE5828000u, /* str r8, [r2, #0] (0 -> valid PA LIBC_PA!) */
        0xF57FF04Fu, /* dsb sy */
        0xEE070F11u, /* mcr p15, 0, r0, c7, c1, 0 (ICIALLUIS) */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF34u, /* blx r4 (0x001D0000 -> 123) */
        0xE58C0008u, /* str r0, [r12, #8] */
        0xE3A07001u, /* mov r7, #1 */
        0xE58C7004u, /* str r7, [r12, #4] */
        0xE320F003u, /* wfi */
    };
    const uint32_t zsync[4]{};
    CHECK(fuji_dyn_mem_write(eng, SYNC_PA, zsync, sizeof(zsync)) == 0, "zero t43 sync");
    CHECK(fuji_dyn_mem_write(eng, PROG_C0_LIBC, prog_c0_libc, sizeof(prog_c0_libc)) == 0, "write t43 c0 libc");
    CHECK(fuji_dyn_mem_write(eng, PROG_C1_MAP_LIBC, prog_c1_map_libc, sizeof(prog_c1_map_libc)) == 0, "write t43 c1 map");
    /* Leave PGD_B's L3_B0 slot 0x1D0 invalid initially (0) */
    write_u64(eng, L3_B0 + (0x1D0u * 8u), 0ull);
    fuji_dyn_clear_cache(eng);

    init_lpae_core(0u, PGD_A | (1ull << 48));
    fuji_dyn_set_reg(eng, 0u, 12u, SYNC_PA);
    fuji_dyn_set_reg(eng, 0u, 4u, LIBC_PA);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_C0_LIBC);

    init_lpae_core(1u, PGD_B | (2ull << 48));
    fuji_dyn_set_reg(eng, 1u, 12u, SYNC_PA);
    fuji_dyn_set_reg(eng, 1u, 2u, L3_B0 + (0x1D0u * 8u));
    fuji_dyn_set_reg(eng, 1u, 8u, static_cast<uint32_t>(LIBC_PA | base_attr));
    fuji_dyn_set_reg(eng, 1u, 9u, 0u);
    fuji_dyn_set_reg(eng, 1u, 4u, 0x001D0000u);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_C1_MAP_LIBC);

    CHECK(fuji_dyn_get_jit_stats(eng, &st2) == 0, "t43 st2 pre-C");
    fuji_dyn_set_smp_host_threads(eng, 1u);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 400000ull;
    creq.runnable_mask = 0x3u;
    creq.quantum = 2048u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t43 Part C cluster run");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t43 Part C expected ALL_WAITING");
    CHECK(read_u32(eng, SYNC_PA + 8u) == 123u, "t43 Part C mapped LIBC_PA must return 123");
    CHECK(fuji_dyn_get_jit_stats(eng, &st3) == 0, "t43 st3");
    CHECK(st3.jit_clear_total == st2.jit_clear_total,
          "t43 Part C 0 -> valid mapping of executed PA across SMP cores must trigger 0 ClearCache");
    CHECK(st3.pt_write_code_dirty_total == st2.pt_write_code_dirty_total,
          "t43 Part C 0 -> valid mapping must trigger 0 pt_write_code_dirty");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 43. LPAE L3(>32 runs) & L1 PGD unlink + 0->valid PA mapping (0 ClearCache)\n");
}

static void test_smp_mt_lpae_pt_page_reuse_and_asid_resync(FujiDynEngine* eng) {
    /* Regression test for Linux LPAE free_pgtables + exit_mm PT page reuse under SMP-MT:
     *   Part A: Walk REUSE_PT under PGD_A (ASID 1), switch TTBR0 to PGD_B (ASID 2, simulating
     *           exit_mm without TLBIALL), repurpose REUSE_PT at a different VA (0x00600000) under
     *           PGD_C (ASID 3), then write REUSE_PT[0] on Core 1 -> Core 0 Fastmem/TLB must observe update.
     *   Part B: Unlink REUSE_PT from L2_C[3], relink SAME physical page into L2_C[4] (VA 0x00800000)
     *           on Core 1 without switching TTBR0 or calling TLBIALL, update code PTE -> Core 0 must
     *           re-arm Fastmem/page_table watch and execute the updated code cleanly. */
    const uint32_t PT       = 0x00260000u;
    const uint32_t PGD_A    = PT + 0x0000u;
    const uint32_t L2_A     = PT + 0x1000u;
    const uint32_t L3_A0    = PT + 0x2000u;
    const uint32_t PGD_B    = PT + 0x3000u;
    const uint32_t L2_B     = PT + 0x4000u;
    const uint32_t L3_B0    = PT + 0x5000u;
    const uint32_t PGD_C    = PT + 0x6000u;
    const uint32_t L2_C     = PT + 0x7000u;
    const uint32_t L3_C0    = PT + 0x8000u;
    const uint32_t L3_C1    = PT + 0x9000u;
    const uint32_t REUSE_PT = PT + 0xA000u;

    const uint32_t FN1_PA   = 0x002A0000u;
    const uint32_t FN2_PA   = 0x002A1000u;
    const uint32_t FN3_PA   = 0x002A2000u;
    const uint32_t SYNC_PA  = 0x002A3000u;

    std::vector<uint8_t> zeros(0xC000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero t44 pt");

    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;
    const uint64_t base_attr = DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;

    for (uint32_t i = 0u; i < 512u; ++i) {
        const uint64_t id_e = (static_cast<uint64_t>(i) << 12) | base_attr;
        write_u64(eng, L3_A0 + i * 8u, id_e);
        write_u64(eng, L3_B0 + i * 8u, id_e);
        write_u64(eng, L3_C0 + i * 8u, id_e);
        write_u64(eng, L3_C1 + i * 8u, (static_cast<uint64_t>(0x200u + i) << 12) | base_attr);
    }
    write_u64(eng, PGD_A + 0u, L2_A | DESC_TABLE);
    write_u64(eng, L2_A + 0u,  L3_A0 | DESC_TABLE);
    write_u64(eng, L2_A + 8u,  REUSE_PT | DESC_TABLE); /* VA 0x00200000 */

    write_u64(eng, PGD_B + 0u, L2_B | DESC_TABLE);
    write_u64(eng, L2_B + 0u,  L3_B0 | DESC_TABLE);

    write_u64(eng, PGD_C + 0u, L2_C | DESC_TABLE);
    write_u64(eng, L2_C + 0u,  L3_C0 | DESC_TABLE);
    write_u64(eng, L2_C + 8u,  L3_C1 | DESC_TABLE);    /* VA 0x00200000..0x003FFFFF identity */
    write_u64(eng, L2_C + 24u, REUSE_PT | DESC_TABLE); /* j=3 -> VA 0x00600000 */

    write_u64(eng, REUSE_PT + 0u, FN1_PA | base_attr);

    const uint32_t fn_11[] = { 0xE3A0000Bu, 0xE12FFF1Eu }; /* mov r0, #11; bx lr */
    const uint32_t fn_22[] = { 0xE3A00016u, 0xE12FFF1Eu }; /* mov r0, #22; bx lr */
    const uint32_t fn_33[] = { 0xE3A00021u, 0xE12FFF1Eu }; /* mov r0, #33; bx lr */
    CHECK(fuji_dyn_mem_write(eng, FN1_PA, fn_11, sizeof(fn_11)) == 0, "write t44 fn1");
    CHECK(fuji_dyn_mem_write(eng, FN2_PA, fn_22, sizeof(fn_22)) == 0, "write t44 fn2");
    CHECK(fuji_dyn_mem_write(eng, FN3_PA, fn_33, sizeof(fn_33)) == 0, "write t44 fn3");

    const uint32_t PROG_CALL_RET = 0x00078000u;
    const uint32_t prog_call_ret[] = {
        0xE5940000u, /* ldr r0, [r4] */
        0xE12FFF34u, /* blx r4 */
        0xE1A06000u, /* mov r6, r0 */
        0xE320F003u, /* wfi */
    };
    const uint32_t PROG_C0_MT = 0x00078100u;
    const uint32_t prog_c0_mt[] = {
        /* Warmup REUSE_PT[0] -> 0x00600000 (11), signal sync[0]=1, wait sync[1]==1, TLBI+call 0x00600000 (22),
         * signal sync[2]=1, wait sync[3]==1, call 0x00800000 (33), store sync[4], WFI */
        0xE12FFF34u, /* blx r4 (0x00600000) */
        0xE58C0010u, /* str r0, [r12, #16] */
        0xE3A07001u, /* mov r7, #1 */
        0xE58C7000u, /* str r7, [r12, #0] */
        0xE59C7004u, /* ldr r7, [r12, #4] */
        0xE3570001u, /* cmp r7, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF34u, /* blx r4 (MUST observe 22!) */
        0xE58C0014u, /* str r0, [r12, #20] */
        0xE3A07001u, /* mov r7, #1 */
        0xE58C7008u, /* str r7, [r12, #8] */
        0xE59C700Cu, /* ldr r7, [r12, #12] */
        0xE3570001u, /* cmp r7, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xF57FF04Fu, /* dsb sy */
        0xF57FF06Fu, /* isb sy */
        0xE12FFF35u, /* blx r5 (0x00800000 -> MUST observe 33!) */
        0xE58C0018u, /* str r0, [r12, #24] */
        0xE320F003u, /* wfi */
    };
    const uint32_t PROG_C1_MT = 0x00078200u;
    const uint32_t prog_c1_mt[] = {
        /* 1. Access REUSE_PT linear VA while idle? Wait sync[0]==1, overwrite REUSE_PT[0]=FN2_PA|attr,
         *    TLBIMVAAIS 0x00600000, sync[1]=1, wait sync[2]==1,
         * 2. Unlink L2_C[3]=0 (0x00600000), write REUSE_PT[0]=FN3_PA|attr, link L2_C[4]=REUSE_PT|3,
         *    TLBIMVAAIS 0x00600000 + TLBIMVAAIS 0x00800000, sync[3]=1, WFI */
        0xE59C7000u, /* ldr r7, [r12, #0] */
        0xE3570001u, /* cmp r7, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xE1C280F0u, /* strd r8, r9, [r2] (REUSE_PT[0] = FN2_PA|attr) */
        0xF57FF04Fu, /* dsb sy */
        0xEE084F73u, /* TLBIMVAAIS 0x00600000 */
        0xF57FF04Fu, /* dsb sy */
        0xE3A07001u, /* mov r7, #1 */
        0xE58C7004u, /* str r7, [r12, #4] */
        0xE59C7008u, /* ldr r7, [r12, #8] */
        0xE3570001u, /* cmp r7, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xE3A00000u, /* mov r0, #0 */
        0xE3A01000u, /* mov r1, #0 */
        0xE1C300F0u, /* strd r0, r1, [r3] (L2_C[3] = 0 -> unlink REUSE_PT) */
        0xE1C2A0F0u, /* strd r10, r11, [r2] (REUSE_PT[0] = FN3_PA|attr) */
        0xE1C360F8u, /* strd r6, [r3, #8] -> note wait: encode L2_C[4] at r3+8 using r6,r7(0) */
        0xF57FF04Fu, /* dsb sy */
        0xEE084F73u, /* TLBIMVAAIS 0x00600000 */
        0xEE085F73u, /* TLBIMVAAIS 0x00800000 */
        0xF57FF04Fu, /* dsb sy */
        0xE3A07001u, /* mov r7, #1 */
        0xE58C700Cu, /* str r7, [r12, #12] */
        0xE320F003u, /* wfi */
    };
    /* Note: ensure paired register for L2_C[4] strd uses r6,r7=0 (clear r7 right before strd)! */
    std::vector<uint32_t> prog_c1_vec(std::begin(prog_c1_mt), std::end(prog_c1_mt));
    prog_c1_vec[16] = 0xE3A07000u; /* mov r7, #0 (replace index 16) */
    prog_c1_vec.insert(prog_c1_vec.begin() + 17, 0xE1C360F8u); /* strd r6, r7, [r3, #8] */

    const uint32_t zsync[8]{};
    CHECK(fuji_dyn_mem_write(eng, SYNC_PA, zsync, sizeof(zsync)) == 0, "zero t44 sync");
    CHECK(fuji_dyn_mem_write(eng, PROG_CALL_RET, prog_call_ret, sizeof(prog_call_ret)) == 0, "write t44 call");
    CHECK(fuji_dyn_mem_write(eng, PROG_C0_MT, prog_c0_mt, sizeof(prog_c0_mt)) == 0, "write t44 c0");
    CHECK(fuji_dyn_mem_write(eng, PROG_C1_MT, prog_c1_vec.data(), static_cast<uint32_t>(prog_c1_vec.size() * 4u)) == 0,
          "write t44 c1");

    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_smp_host_threads(eng, 0u);

    auto init_lpae_01 = [&](uint32_t core, uint64_t ttbr0) {
        fuji_dyn_reset_core(eng, core);
        fuji_dyn_set_cp15(eng, core, 0u, 10u, 2u, 0u, 0xEEAA4400u);
        fuji_dyn_set_cp15(eng, core, 0u, 10u, 2u, 1u, 0xFF000004u);
        fuji_dyn_set_cp15(eng, core, 0u, 2u, 0u, 2u, 0x80003500u);
        fuji_dyn_set_cp15_64(eng, core, 0u, 2u, ttbr0);
        fuji_dyn_set_cp15(eng, core, 0u, 1u, 0u, 0u, 0x00C5087Du);
    };

    /* Step 1: Walk REUSE_PT under PGD_A (ASID 1), then switch TTBR0 to PGD_B (ASID 2) WITHOUT TLBIALL */
    init_lpae_01(0u, PGD_A | (1ull << 48));
    fuji_dyn_set_reg(eng, 0u, 4u, 0x00200000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_CALL_RET);
    FujiDynRunResult rr{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 50000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t44 PGD_A run");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 11u, "t44 PGD_A initial must return 11");

    /* Switch Core 0 TTBR0 -> PGD_B (ASID 2) simulating exit_mm() */
    fuji_dyn_set_cp15_64(eng, 0u, 0u, 2u, PGD_B | (2ull << 48));
    fuji_dyn_set_reg(eng, 0u, 4u, 0x00070000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_CALL_RET);
    /* Write PGD_B L3 slot for 0x00070000 -> FN1_PA */
    write_u64(eng, L3_B0 + (0x70u * 8u), FN1_PA | base_attr);
    CHECK(fuji_dyn_run_fast(eng, 0u, 50000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t44 PGD_B run");

    /* Repurpose REUSE_PT for PGD_C (ASID 3) at VA 0x00600000 and run SMP-MT Core 0 + Core 1 */
    fuji_dyn_set_cp15_64(eng, 0u, 0u, 2u, PGD_C | (3ull << 48));
    fuji_dyn_set_reg(eng, 0u, 4u, 0x00600000u);
    fuji_dyn_set_reg(eng, 0u, 5u, 0x00800000u);
    fuji_dyn_set_reg(eng, 0u, 12u, SYNC_PA);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_C0_MT);

    init_lpae_01(1u, PGD_C | (3ull << 48));
    fuji_dyn_set_reg(eng, 1u, 2u, REUSE_PT);
    fuji_dyn_set_reg(eng, 1u, 3u, L2_C + 24u);
    fuji_dyn_set_reg(eng, 1u, 4u, 0x00600000u);
    fuji_dyn_set_reg(eng, 1u, 5u, 0x00800000u);
    fuji_dyn_set_reg(eng, 1u, 6u, static_cast<uint32_t>(REUSE_PT | DESC_TABLE));
    fuji_dyn_set_reg(eng, 1u, 8u, static_cast<uint32_t>(FN2_PA | base_attr));
    fuji_dyn_set_reg(eng, 1u, 9u, 0u);
    fuji_dyn_set_reg(eng, 1u, 10u, static_cast<uint32_t>(FN3_PA | base_attr));
    fuji_dyn_set_reg(eng, 1u, 11u, 0u);
    fuji_dyn_set_reg(eng, 1u, 12u, SYNC_PA);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_C1_MT);

    fuji_dyn_set_smp_host_threads(eng, 1u);
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 400000ull;
    creq.runnable_mask = 0x3u;
    creq.quantum = 2048u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t44 cluster run");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t44 cluster ALL_WAITING");
    CHECK(read_u32(eng, SYNC_PA + 16u) == 11u, "t44 Part A initial PGD_C 0x00600000 must return 11");
    CHECK(read_u32(eng, SYNC_PA + 20u) == 22u, "t44 Part A updated reused REUSE_PT must return 22 on Core 0");
    CHECK(read_u32(eng, SYNC_PA + 24u) == 33u, "t44 Part B relinked REUSE_PT at 0x00800000 must return 33 on Core 0");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 44. SMP-MT LPAE reused PT page (across TTBR0 ASID switch & same-PGD L2 relink)\n");
}

static void test_compiled_vpages_selective_range_invalidation(FujiDynEngine* eng) {
    /* Verify per-core compiled_vpages filtering & contiguous ASID coalescing:
     *   1. Core 0 compiles VA 0x00200000; Core 1 never executes VA 0x00200000.
     *      TLBIMVAAIS(0x00200000) from Core 0 calls InvalidateCacheRange once (only Core 0, skipping Core 1).
     *   2. TLBIMVAAIS on an uncompiled VA 0x00210000 triggers 0 InvalidateCacheRange calls.
     *   3. Core 1 compiles 8 contiguous non-global user pages (0x00300000..0x00307000, ASID 5), then
     *      TLBIASIDIS(5) coalesces all 8 pages into 1 single InvalidateCacheRange call; repeating TLBIASIDIS(5)
     *      triggers 0 additional calls. */
    const uint32_t PT    = 0x00270000u;
    const uint32_t PGD   = PT + 0x0000u;
    const uint32_t L2    = PT + 0x1000u;
    const uint32_t L3_0  = PT + 0x2000u;
    const uint32_t L3_1  = PT + 0x3000u;
    const uint32_t FN_VA_PA = 0x00200000u;
    const uint32_t NG_PA_BASE = 0x00300000u;

    std::vector<uint8_t> zeros(0x4000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "zero t45 pt");

    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_NG    = 1ull << 11;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;
    const uint64_t g_attr  = DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA;
    const uint64_t ng_attr = g_attr | ATTR_NG;

    write_u64(eng, PGD + 0u, L2 | DESC_TABLE);
    write_u64(eng, L2 + 0u, L3_0 | DESC_TABLE);
    write_u64(eng, L2 + 8u, L3_1 | DESC_TABLE);
    for (uint32_t i = 0u; i < 512u; ++i) {
        write_u64(eng, L3_0 + i * 8u, (static_cast<uint64_t>(i) << 12) | g_attr);
        const uint64_t attr = (i >= 0x100u && i < 0x108u) ? ng_attr : g_attr;
        write_u64(eng, L3_1 + i * 8u, ((static_cast<uint64_t>(0x200u + i)) << 12) | attr);
    }

    const uint32_t fn_ret[] = { 0xE3A0002Au, 0xE12FFF1Eu }; /* mov r0, #42; bx lr */
    CHECK(fuji_dyn_mem_write(eng, FN_VA_PA, fn_ret, sizeof(fn_ret)) == 0, "write t45 fn_va");
    for (uint32_t p = 0u; p < 8u; ++p) {
        const uint32_t fn_ng[] = { 0xE3A00050u + p, 0xE12FFF1Eu };
        CHECK(fuji_dyn_mem_write(eng, NG_PA_BASE + p * 4096u, fn_ng, sizeof(fn_ng)) == 0, "write t45 ng");
    }

    const uint32_t PROG_C0 = 0x00079000u;
    const uint32_t prog_c0[] = {
        /* blx r4 (0x00200000), TLBIMVAAIS r4, TLBIMVAAIS r5 (uncompiled 0x00210000), WFI */
        0xE12FFF34u, /* blx r4 */
        0xEE084F73u, /* TLBIMVAAIS r4 */
        0xEE085F73u, /* TLBIMVAAIS r5 */
        0xE320F003u, /* wfi */
    };
    const uint32_t PROG_C1_LOOP = 0x00079100u;
    const uint32_t prog_c1_loop[] = {
        /* Execute 8 contiguous NG pages starting at r4=0x00300000 (r5=8), then WFI */
        0xE12FFF34u, /* blx r4 */
        0xE2844A01u, /* add r4, r4, #0x1000 */
        0xE2555001u, /* subs r5, r5, #1 */
        0x1AFFFFFBu, /* bne -20 */
        0xE320F003u, /* wfi */
    };
    const uint32_t PROG_C1_ASID = 0x00079200u;
    const uint32_t prog_c1_asid[] = {
        /* TLBIASIDIS r4 (asid 5), TLBIASIDIS r4 (second time -> 0 invalidations!), WFI */
        0xEE084F53u, /* TLBIASIDIS r4 */
        0xF57FF04Fu, /* dsb sy */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_C0, prog_c0, sizeof(prog_c0)) == 0, "write t45 c0");
    CHECK(fuji_dyn_mem_write(eng, PROG_C1_LOOP, prog_c1_loop, sizeof(prog_c1_loop)) == 0, "write t45 c1 loop");
    CHECK(fuji_dyn_mem_write(eng, PROG_C1_ASID, prog_c1_asid, sizeof(prog_c1_asid)) == 0, "write t45 c1 asid");

    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 2u; ++c) {
        fuji_dyn_reset_core(eng, c);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 0u, 0xEEAA4400u);
        fuji_dyn_set_cp15(eng, c, 0u, 10u, 2u, 1u, 0xFF000004u);
        fuji_dyn_set_cp15(eng, c, 0u, 2u, 0u, 2u, 0x80003500u);
        fuji_dyn_set_cp15_64(eng, c, 0u, 2u, PGD | (5ull << 48));
        fuji_dyn_set_cp15(eng, c, 0u, 1u, 0u, 0u, 0x00C5087Du);
    }

    /* Warmup Core 1 on 8 contiguous NG pages (0x00300000..0x00307000, ASID 5), while NEVER touching 0x00200000 */
    fuji_dyn_set_reg(eng, 1u, 4u, 0x00300000u);
    fuji_dyn_set_reg(eng, 1u, 5u, 8u);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_C1_LOOP);
    FujiDynRunResult rr{};
    CHECK(fuji_dyn_run_fast(eng, 1u, 50000ull, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t45 warm c1");

    /* Run Core 0 in SMP-MT alongside parked/idle-ready Core 1 on 0x00200000 + TLBIMVAAIS(0x00200000 & 0x00210000) */
    FujiDynJitStats st0{}, st1{}, st2{}, st3{};
    CHECK(fuji_dyn_get_jit_stats(eng, &st0) == 0, "t45 st0");
    fuji_dyn_set_smp_host_threads(eng, 1u);
    fuji_dyn_set_reg(eng, 0u, 4u, 0x00200000u);
    fuji_dyn_set_reg(eng, 0u, 5u, 0x00210000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_C0);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_C1_ASID);
    /* First run ONLY Core 0 so Core 1 has NOT run TLBIASIDIS yet */
    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 100000ull;
    creq.runnable_mask = 0x1u;
    creq.quantum = 2048u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0 && cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t45 c0 cluster");
    CHECK(fuji_dyn_get_jit_stats(eng, &st1) == 0, "t45 st1");
    CHECK((st1.jit_invalidate_range_total - st0.jit_invalidate_range_total) == 1u,
          "TLBIMVAAIS(0x00200000) must invalidate ONLY Core 0 (skip Core 1) and skip uncompiled 0x00210000");

    /* Now Core 1 flushes ASID 5 -> 8 contiguous NG pages must coalesce into 1 InvalidateCacheRange call */
    fuji_dyn_set_reg(eng, 1u, 4u, 5u);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_C1_ASID);
    creq.runnable_mask = 0x2u;
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0 && cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t45 c1 asid 1st");
    CHECK(fuji_dyn_get_jit_stats(eng, &st2) == 0, "t45 st2");
    CHECK((st2.jit_invalidate_range_total - st1.jit_invalidate_range_total) == 1u,
          "8 contiguous NG pages must coalesce into 1 InvalidateCacheRange call on TLBIASIDIS");

    /* Repeating TLBIASIDIS(5) or TLBIMVAAIS(0x00200000) after clearing compiled_vpages must emit 0 invalidations */
    fuji_dyn_set_reg(eng, 1u, 4u, 5u);
    fuji_dyn_set_reg(eng, 1u, 15u, PROG_C1_ASID);
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0 && cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t45 c1 asid 2nd");
    CHECK(fuji_dyn_get_jit_stats(eng, &st3) == 0, "t45 st3");
    CHECK(st3.jit_invalidate_range_total == st2.jit_invalidate_range_total,
          "repeated TLBIASIDIS(5) after compiled_vpages cleared must trigger 0 InvalidateCacheRange");

    fuji_dyn_set_smp_host_threads(eng, 0u);
    for (uint32_t c = 0u; c < 4u; ++c) fuji_dyn_reset_core(eng, c);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 45. Per-core compiled_vpages selective range invalidation + ASID coalescing\n");
}

static void test_avx2_asm_kernels_and_bench() {
    /* 1. Exhaustive correctness across edge sizes, unaligned offsets, and canary guards */
    const size_t test_sizes[] = {
        0u, 1u, 2u, 3u, 4u, 5u, 7u, 8u, 9u, 15u, 16u, 17u, 24u, 31u, 32u, 33u,
        48u, 63u, 64u, 65u, 127u, 128u, 129u, 255u, 256u, 513u, 4095u, 4096u, 4097u,
        262144u, 300003u
    };
    const size_t align_offs[] = { 0u, 1u, 3u, 4u, 7u, 8u, 15u, 17u, 31u };
    constexpr size_t GUARD = 64u;
    constexpr uint8_t CANARY_A = 0xA5u;
    constexpr uint8_t CANARY_B = 0x5Au;

    std::vector<uint8_t> src_buf(300003u + 2u * GUARD + 64u);
    std::vector<uint8_t> dst_buf(300003u + 2u * GUARD + 64u);
    for (size_t i = 0u; i < src_buf.size(); ++i) {
        src_buf[i] = static_cast<uint8_t>((i * 131u + 17u) ^ (i >> 7));
    }

    /* 1a. fuji_dyn_avx2_memcpy + fuji_dyn_avx2_memeq */
    for (size_t sz : test_sizes) {
        for (size_t off_s : align_offs) {
            if (sz > 4097u && off_s != 0u && off_s != 7u) continue;
            for (size_t off_d : align_offs) {
                if (sz > 4097u && off_d != 0u && off_d != 17u) continue;
                std::memset(dst_buf.data(), CANARY_A, dst_buf.size());
                uint8_t* dst = dst_buf.data() + GUARD + off_d;
                const uint8_t* src = src_buf.data() + GUARD + off_s;
                void* ret = fuji_dyn_avx2_memcpy(dst, src, sz);
                CHECK(ret == dst, "avx2_memcpy return pointer mismatch");
                CHECK(std::memcmp(dst, src, sz) == 0, "avx2_memcpy data mismatch");
                CHECK(fuji_dyn_avx2_memeq(dst, src, sz) == 1, "avx2_memeq expected equal");
                for (size_t g = 0u; g < GUARD; ++g) {
                    CHECK(dst[-static_cast<ptrdiff_t>(g + 1)] == CANARY_A, "avx2_memcpy underflow canary");
                    CHECK(dst[sz + g] == CANARY_A, "avx2_memcpy overflow canary");
                }
                if (sz > 0u) {
                    /* Test single-byte mismatch at start, middle, and end */
                    dst[0] ^= 0x01u;
                    CHECK(fuji_dyn_avx2_memeq(dst, src, sz) == 0, "avx2_memeq missed diff at 0");
                    dst[0] ^= 0x01u;
                    dst[sz / 2u] ^= 0x80u;
                    CHECK(fuji_dyn_avx2_memeq(dst, src, sz) == 0, "avx2_memeq missed diff at mid");
                    dst[sz / 2u] ^= 0x80u;
                    dst[sz - 1u] ^= 0x04u;
                    CHECK(fuji_dyn_avx2_memeq(dst, src, sz) == 0, "avx2_memeq missed diff at end");
                    dst[sz - 1u] ^= 0x04u;
                    CHECK(fuji_dyn_avx2_memeq(dst, src, sz) == 1, "avx2_memeq restored equal failed");
                }
            }
        }
    }

    /* 1b. fuji_dyn_avx2_tlb_flush_all_u64 (small, medium, and >= 256 KiB NT aligned & unaligned) */
    const size_t q_counts[] = { 0u, 1u, 2u, 3u, 4u, 5u, 7u, 15u, 16u, 17u, 1024u, 4096u, 32768u, 40001u };
    std::vector<uint8_t> flush_raw(40001u * 8u + 2u * GUARD + 64u);
    for (size_t cnt : q_counts) {
        for (size_t off : {size_t{0}, size_t{8}, size_t{16}, size_t{24}}) {
            std::memset(flush_raw.data(), CANARY_B, flush_raw.size());
            auto* ptr = reinterpret_cast<uint64_t*>(flush_raw.data() + GUARD + off);
            fuji_dyn_avx2_tlb_flush_all_u64(ptr, cnt);
            const auto* bytes = reinterpret_cast<const uint8_t*>(ptr);
            for (size_t i = 0u; i < cnt * 8u; ++i) {
                CHECK(bytes[i] == 0u, "avx2_tlb_flush_all_u64 non-zero byte");
            }
            for (size_t g = 0u; g < GUARD; ++g) {
                CHECK(bytes[-static_cast<ptrdiff_t>(g + 1)] == CANARY_B, "tlb_flush underflow canary");
                CHECK(bytes[cnt * 8u + g] == CANARY_B, "tlb_flush overflow canary");
            }
        }
    }

    /* 1c. fuji_dyn_avx2_tlb_flush_asid (both tags+vals and tags-only, edge counts & unaligned) */
    const size_t asid_counts[] = { 0u, 1u, 3u, 4u, 5u, 7u, 8u, 9u, 15u, 16u, 17u, 4096u };
    constexpr uint64_t ASID_MASK = (0xFFull << 24) | (1ull << 22) | (1ull << 21);
    constexpr uint64_t ASID_MATCH = (0x2Au << 24) | (1ull << 21); /* valid=1, global=0, asid=0x2A */
    for (size_t cnt : asid_counts) {
        for (bool with_vals : {false, true}) {
            std::vector<uint64_t> tags(cnt + 4u), vals(cnt + 4u), exp_tags(cnt), exp_vals(cnt);
            for (size_t i = 0u; i < cnt; ++i) {
                const uint64_t asid = (i % 5u == 0u) ? 0x2Au : static_cast<uint64_t>(i & 0xFFu);
                const uint64_t glob = (i % 3u == 0u) ? (1ull << 22) : 0ull;
                const uint64_t t = (static_cast<uint64_t>(i) & 0xFFFFFull) | (1ull << 21) | glob | (asid << 24);
                const uint64_t v = 0xABCD000000000000ull | i;
                tags[i + 1u] = t;
                vals[i + 1u] = v;
                const bool match = (t & ASID_MASK) == ASID_MATCH;
                exp_tags[i] = match ? 0ull : t;
                exp_vals[i] = (match && with_vals) ? 0ull : v;
            }
            tags[0] = 0xDEADBEEFCAFEBABEull;
            tags[cnt + 1u] = 0xDEADBEEFCAFEBABEull;
            vals[0] = 0x1122334455667788ull;
            vals[cnt + 1u] = 0x1122334455667788ull;
            fuji_dyn_avx2_tlb_flush_asid(&tags[1], with_vals ? &vals[1] : nullptr, cnt, ASID_MASK, ASID_MATCH);
            CHECK(tags[0] == 0xDEADBEEFCAFEBABEull && tags[cnt + 1u] == 0xDEADBEEFCAFEBABEull, "asid tags guard");
            CHECK(vals[0] == 0x1122334455667788ull && vals[cnt + 1u] == 0x1122334455667788ull, "asid vals guard");
            for (size_t i = 0u; i < cnt; ++i) {
                CHECK(tags[i + 1u] == exp_tags[i], "asid tag mismatch");
                CHECK(vals[i + 1u] == exp_vals[i], "asid val mismatch");
            }
        }
    }

    /* 1d. fuji_dyn_avx2_memset32 (4B-aligned NT + unaligned byte offsets + edge counts) */
    const size_t w_counts[] = { 0u, 1u, 2u, 3u, 4u, 7u, 8u, 9u, 31u, 32u, 33u, 1024u, 65536u, 70003u };
    std::vector<uint8_t> mset_raw(70003u * 4u + 2u * GUARD + 64u);
    constexpr uint32_t FILL_WORD = 0x1234ABCDu;
    for (size_t cnt : w_counts) {
        for (size_t off : {size_t{0}, size_t{1}, size_t{4}, size_t{12}}) {
            if (cnt > 1024u && off == 1u) continue;
            std::memset(mset_raw.data(), CANARY_A, mset_raw.size());
            uint8_t* dst = mset_raw.data() + GUARD + off;
            CHECK(fuji_dyn_avx2_memset32(dst, FILL_WORD, cnt) == dst, "avx2_memset32 ret ptr");
            for (size_t i = 0u; i < cnt; ++i) {
                uint32_t got = 0u;
                std::memcpy(&got, dst + i * 4u, 4u);
                CHECK(got == FILL_WORD, "avx2_memset32 word mismatch");
            }
            for (size_t g = 0u; g < GUARD; ++g) {
                CHECK(dst[-static_cast<ptrdiff_t>(g + 1)] == CANARY_A, "memset32 underflow canary");
                CHECK(dst[cnt * 4u + g] == CANARY_A, "memset32 overflow canary");
            }
        }
    }

    /* 1e. fuji_dyn_avx2_copy2d (contiguous + strided small & large rows) */
    const size_t row_lens[] = { 1u, 2u, 3u, 4u, 7u, 8u, 15u, 16u, 31u, 32u, 63u, 128u, 199u, 512u };
    for (size_t rb : row_lens) {
        for (size_t pad : {size_t{0}, size_t{13}}) {
            const size_t rows = 17u;
            const size_t s_stride = rb + pad;
            const size_t d_stride = rb + pad * 2u;
            std::vector<uint8_t> s2d(rows * s_stride + 64u);
            std::vector<uint8_t> d2d(rows * d_stride + 64u, CANARY_B);
            for (size_t i = 0u; i < s2d.size(); ++i) s2d[i] = static_cast<uint8_t>((i * 73u + 11u) & 0xFFu);
            fuji_dyn_avx2_copy2d(d2d.data(), d_stride, s2d.data(), s_stride, rb, rows);
            for (size_t r = 0u; r < rows; ++r) {
                CHECK(std::memcmp(d2d.data() + r * d_stride, s2d.data() + r * s_stride, rb) == 0, "copy2d row mismatch");
                for (size_t p = rb; p < d_stride; ++p) {
                    CHECK(d2d[r * d_stride + p] == CANARY_B, "copy2d stride padding clobbered");
                }
            }
        }
    }

    /* 2. Microbenchmarks: AVX2 ASM vs scalar C (GB/s & speedup) */
    constexpr size_t BENCH_BYTES = 1024u * 1024u; /* 1 MiB (L2/L3 working set: TLB/DMA burst) */
    constexpr size_t BENCH_QWORDS = BENCH_BYTES / 8u;
    std::vector<uint64_t> buf_a(BENCH_QWORDS, 0x1122334455667788ull);
    std::vector<uint64_t> buf_b(BENCH_QWORDS, 0x1122334455667788ull);

    /* Scalar reference helpers (volatile prevents compiler auto-vectorization) */
    auto scalar_zero_u64 = [](uint64_t* p, size_t n) {
        volatile uint64_t* vp = p;
        for (size_t i = 0u; i < n; ++i) vp[i] = 0ull;
    };
    auto scalar_asid = [](uint64_t* tags, size_t n, uint64_t mask, uint64_t match) {
        volatile uint64_t* vt = tags;
        for (size_t i = 0u; i < n; ++i) {
            uint64_t t = vt[i];
            if ((t & mask) == match) vt[i] = 0ull;
        }
    };
    auto scalar_copy = [](void* dst, const void* src, size_t n) {
        volatile uint64_t* d = static_cast<volatile uint64_t*>(dst);
        const volatile uint64_t* s = static_cast<const volatile uint64_t*>(src);
        for (size_t i = 0u; i < n / 8u; ++i) d[i] = s[i];
    };

    /* Warmup */
    fuji_dyn_avx2_tlb_flush_all_u64(buf_a.data(), BENCH_QWORDS);
    fuji_dyn_avx2_memcpy(buf_a.data(), buf_b.data(), BENCH_BYTES);

    const int FLUSH_ITERS = 256;
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < FLUSH_ITERS; ++i) fuji_dyn_avx2_tlb_flush_all_u64(buf_a.data(), BENCH_QWORDS);
    auto t1 = std::chrono::steady_clock::now();
    for (int i = 0; i < FLUSH_ITERS; ++i) scalar_zero_u64(buf_a.data(), BENCH_QWORDS);
    auto t2 = std::chrono::steady_clock::now();
    const double avx_flush_s = std::chrono::duration<double>(t1 - t0).count();
    const double scl_flush_s = std::chrono::duration<double>(t2 - t1).count();
    const double avx_flush_gbs = (static_cast<double>(BENCH_BYTES) * FLUSH_ITERS) / (avx_flush_s * 1e9);

    /* Also exercise >= 8 MiB NT streaming store path (16 MiB array) */
    std::vector<uint64_t> nt_buf(2u * 1024u * 1024u, 0xCAFEBABE12345678ull);
    fuji_dyn_avx2_tlb_flush_all_u64(nt_buf.data(), nt_buf.size());
    CHECK(nt_buf[0] == 0ull && nt_buf[nt_buf.size() - 1u] == 0ull, "16 MiB NT flush verify");
    fuji_dyn_avx2_memset32(nt_buf.data(), 0x55AA33CCu, nt_buf.size() * 2u);
    CHECK(static_cast<uint32_t>(nt_buf[0]) == 0x55AA33CCu &&
          static_cast<uint32_t>(nt_buf[nt_buf.size() - 1u] >> 32) == 0x55AA33CCu, "16 MiB NT memset32 verify");

    /* ASID flush benchmark (4096 entries = 32 KiB L1-resident TLB) */
    std::vector<uint64_t> tlb_t(4096u), tlb_t_ref(4096u);
    for (size_t i = 0u; i < 4096u; ++i) {
        tlb_t[i] = tlb_t_ref[i] = (i & 0xFFFu) | (1ull << 21) | ((i & 3u) << 24);
    }
    const int ASID_ITERS = 50000;
    auto a0 = std::chrono::steady_clock::now();
    for (int i = 0; i < ASID_ITERS; ++i) fuji_dyn_avx2_tlb_flush_asid(tlb_t.data(), nullptr, 4096u, ASID_MASK, ASID_MATCH);
    auto a1 = std::chrono::steady_clock::now();
    for (int i = 0; i < ASID_ITERS; ++i) scalar_asid(tlb_t_ref.data(), 4096u, ASID_MASK, ASID_MATCH);
    auto a2 = std::chrono::steady_clock::now();
    const double avx_asid_ns = std::chrono::duration<double, std::nano>(a1 - a0).count() / ASID_ITERS;
    const double scl_asid_ns = std::chrono::duration<double, std::nano>(a2 - a1).count() / ASID_ITERS;

    /* Memcpy & Memeq 1 MiB benchmarks */
    const int COPY_ITERS = 256;
    auto c0 = std::chrono::steady_clock::now();
    for (int i = 0; i < COPY_ITERS; ++i) fuji_dyn_avx2_memcpy(buf_a.data(), buf_b.data(), BENCH_BYTES);
    auto c1 = std::chrono::steady_clock::now();
    for (int i = 0; i < COPY_ITERS; ++i) scalar_copy(buf_a.data(), buf_b.data(), BENCH_BYTES);
    auto c2 = std::chrono::steady_clock::now();
    const double avx_cpy_gbs = (static_cast<double>(BENCH_BYTES) * COPY_ITERS) / (std::chrono::duration<double>(c1 - c0).count() * 1e9);
    const double cpy_speedup = std::chrono::duration<double>(c2 - c1).count() / std::chrono::duration<double>(c1 - c0).count();

    auto e0 = std::chrono::steady_clock::now();
    int32_t eq_sum = 0;
    for (int i = 0; i < COPY_ITERS; ++i) eq_sum += fuji_dyn_avx2_memeq(buf_a.data(), buf_b.data(), BENCH_BYTES);
    auto e1 = std::chrono::steady_clock::now();
    CHECK(eq_sum == COPY_ITERS, "bench memeq must return 1");
    const double avx_eq_gbs = (static_cast<double>(BENCH_BYTES) * COPY_ITERS) / (std::chrono::duration<double>(e1 - e0).count() * 1e9);

    std::printf("  [PASS] 46. AVX2/BMI2 ASM kernels (flush=%.1f GB/s %.2fx, asid=%.0f ns vs %.0f ns %.2fx, memcpy=%.1f GB/s %.2fx, memeq=%.1f GB/s)\n",
                avx_flush_gbs, scl_flush_s / avx_flush_s,
                avx_asid_ns, scl_asid_ns, scl_asid_ns / avx_asid_ns,
                avx_cpy_gbs, cpy_speedup, avx_eq_gbs);
}

static void test_fast_reset_vs_create_bench() {
    auto c0 = std::chrono::steady_clock::now();
    FujiDynEngine* eng = fuji_dyn_create(4u, 0xFFFF0000u);
    CHECK(eng != nullptr, "t47 create failed");
    CHECK(fuji_dyn_map_ram(eng, 0x00000000u, 4u * 1024u * 1024u, nullptr, FUJI_DYN_PERM_ALL) == 0, "t47 map_ram");
    auto c1 = std::chrono::steady_clock::now();
    const double create_ms = std::chrono::duration<double, std::milli>(c1 - c0).count();

    const uint32_t prog[] = {
        0xE3A00042u, /* mov r0, #0x42 */
        0xE5810000u, /* str r0, [r1] */
        0xE320F003u, /* wfi */
    };
    const int RESET_ITERS = 10;
    double total_reset_ms = 0.0;
    for (int it = 0; it < RESET_ITERS; ++it) {
        CHECK(fuji_dyn_mem_write(eng, 0x00010000u, prog, sizeof(prog)) == 0, "t47 write prog");
        fuji_dyn_set_reg(eng, 0u, 1u, 0x00020000u);
        fuji_dyn_set_reg(eng, 0u, 15u, 0x00010000u);
        FujiDynRunResult rr{};
        CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t47 run");
        CHECK(read_u32(eng, 0x00020000u) == 0x42u, "t47 dirty RAM check");

        auto r0 = std::chrono::steady_clock::now();
        CHECK(fuji_dyn_fast_reset(eng) == 0, "t47 fast_reset");
        auto r1 = std::chrono::steady_clock::now();
        total_reset_ms += std::chrono::duration<double, std::milli>(r1 - r0).count();

        /* Verify RAM, registers, and virtual_tick were completely reset */
        CHECK(read_u32(eng, 0x00020000u) == 0u, "t47 RAM must be zeroed after fast_reset");
        CHECK(read_u32(eng, 0x00010000u) == 0u, "t47 code RAM must be zeroed after fast_reset");
        CHECK(fuji_dyn_get_reg(eng, 0u, 0u) == 0u && fuji_dyn_get_reg(eng, 0u, 15u) == 0u, "t47 regs zeroed");
        CHECK(fuji_dyn_get_current_vtick(eng) == 0u, "t47 vtick zeroed");
    }
    const double avg_reset_ms = total_reset_ms / RESET_ITERS;
    CHECK(avg_reset_ms < 5.0, "t47 fast_reset must be well under 5 ms (target < 2 ms)");
    fuji_dyn_destroy(eng);
    std::printf("  [PASS] 47. fuji_dyn_fast_reset: avg=%.3f ms vs create=%.2f ms (%.1fx faster!)\n",
                avg_reset_ms, create_ms, create_ms / avg_reset_ms);
}

static void test_mmio_shadow_qspi_ro_coalesce_and_wfi_skip(FujiDynEngine* eng, TestMmioState* mmio) {
    /* Part A: Lock-free Page-Indexed MMIO Shadow Fastpath + latency benchmark */
    constexpr uint32_t SHADOW_PAGE = 0x4000A000u; /* inside mapped 0x40000000..0x4000FFFF MMIO */
    alignas(64) uint32_t shadow_words[16]{};
    alignas(64) uint64_t shadow_bitmap[1]{};
    shadow_words[0] = 0xAABBCCDDu; /* +0x00: valid */
    shadow_words[1] = 0x99999999u; /* +0x04: INVALID (side-effecting -> must upcall to JVM) */
    shadow_words[4] = 0x13572468u; /* +0x10: valid */
    shadow_bitmap[0] = (1ull << 0) | (1ull << 4);
    CHECK(fuji_dyn_mmio_shadow_register_page(eng, SHADOW_PAGE, shadow_words, shadow_bitmap, 16u, FUJI_DYN_MMIO_SHADOW_FLAG_NONE) == 0,
          "t48 register shadow page");

    const uint32_t PROG_SH = 0x00078000u;
    const uint32_t prog_sh[] = {
        0xE5901000u, /* ldr  r1, [r0, #0x00] -> 0xAABBCCDD (shadow hit) */
        0xE1D020B2u, /* ldrh r2, [r0, #0x02] -> 0xAABB (shadow subword hit) */
        0xE5D03001u, /* ldrb r3, [r0, #0x01] -> 0xCC (shadow byte hit) */
        0xE5904010u, /* ldr  r4, [r0, #0x10] -> 0x13572468 (shadow hit) */
        0xE5905004u, /* ldr  r5, [r0, #0x04] -> invalid bit -> upcall! */
        0xE5804000u, /* str  r4, [r0, #0x00] -> write -> upcall! */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_SH, prog_sh, sizeof(prog_sh)) == 0, "t48 write prog_sh");
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_clear_cache(eng);
    mmio->read_count = 0u;
    mmio->write_count = 0u;
    fuji_dyn_set_reg(eng, 0u, 0u, SHADOW_PAGE);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_SH);
    FujiDynRunResult rr{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t48 run_sh");
    CHECK(fuji_dyn_get_reg(eng, 0u, 1u) == 0xAABBCCDDu, "t48 shadow u32");
    CHECK(fuji_dyn_get_reg(eng, 0u, 2u) == 0xAABBu, "t48 shadow u16");
    CHECK(fuji_dyn_get_reg(eng, 0u, 3u) == 0xCCu, "t48 shadow u8");
    CHECK(fuji_dyn_get_reg(eng, 0u, 4u) == 0x13572468u, "t48 shadow word4");
    CHECK(fuji_dyn_get_reg(eng, 0u, 5u) == (0xCAFE0000u | 0xA004u), "t48 invalid bit must upcall");
    CHECK(mmio->read_count == 1u && mmio->write_count == 1u, "t48 expected exactly 1 read + 1 write upcall");

    /* Microbenchmark: 200,000 lock-free MMIO shadow reads */
    const uint32_t PROG_SH_BENCH = 0x00078100u;
    const uint32_t prog_sh_bench[] = {
        /* r0 = SHADOW_PAGE, r1 = 200000 */
        0xE5902000u, /* ldr r2, [r0] */
        0xE2511001u, /* subs r1, r1, #1 */
        0x1AFFFFFCu, /* bne -16 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_SH_BENCH, prog_sh_bench, sizeof(prog_sh_bench)) == 0, "t48 write bench");
    fuji_dyn_set_reg(eng, 0u, 0u, SHADOW_PAGE);
    fuji_dyn_set_reg(eng, 0u, 1u, 200000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_SH_BENCH);
    mmio->read_count = 0u;
    auto sb0 = std::chrono::steady_clock::now();
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000000u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t48 bench run");
    auto sb1 = std::chrono::steady_clock::now();
    CHECK(mmio->read_count == 0u && rr.fast_mmio_hits == 200000ull, "t48 shadow bench 0 upcalls");
    const double shadow_ns = std::chrono::duration<double, std::nano>(sb1 - sb0).count() / 200000.0;
    fuji_dyn_mmio_shadow_clear(eng);

    /* Part B: 0xFFFD8000 QSPI/ROM Read-Only Aperture Guard (DROP + TRAP policies) */
    constexpr uint32_t QSPI_BASE = 0xFFFD8000u;
    constexpr uint32_t QSPI_SIZE = 0x8000u;
    std::vector<uint8_t> qspi_rom(QSPI_SIZE, 0u);
    const uint32_t rom_magic0 = 0x46554A49u; /* "FUJI" */
    const uint32_t rom_magic1 = 0x51535049u; /* "QSPI" */
    std::memcpy(qspi_rom.data() + 0u, &rom_magic0, 4u);
    std::memcpy(qspi_rom.data() + 4u, &rom_magic1, 4u);
    CHECK(fuji_dyn_map_mmio(eng, QSPI_BASE, QSPI_SIZE) == 0, "t48 map qspi mmio");
    CHECK(fuji_dyn_set_ro_aperture(eng, QSPI_BASE, QSPI_SIZE, qspi_rom.data(), FUJI_DYN_RO_APERTURE_WRITE_DROP) == 0,
          "t48 set qspi drop");

    const uint32_t PROG_QSPI = 0x00078200u;
    const uint32_t prog_qspi[] = {
        0xE5901000u, /* ldr r1, [r0, #0] -> FUJI */
        0xE5902004u, /* ldr r2, [r0, #4] -> QSPI */
        0xE5803000u, /* str r3, [r0, #0] -> dropped (DROP) or DABT (TRAP)! */
        0xE5904000u, /* ldr r4, [r0, #0] -> still FUJI */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_QSPI, prog_qspi, sizeof(prog_qspi)) == 0, "t48 write qspi");
    mmio->read_count = 0u;
    mmio->write_count = 0u;
    fuji_dyn_set_reg(eng, 0u, 0u, QSPI_BASE);
    fuji_dyn_set_reg(eng, 0u, 3u, 0xBAD00BADu);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_QSPI);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t48 qspi drop run");
    CHECK(fuji_dyn_get_reg(eng, 0u, 1u) == rom_magic0 && fuji_dyn_get_reg(eng, 0u, 2u) == rom_magic1 &&
          fuji_dyn_get_reg(eng, 0u, 4u) == rom_magic0, "t48 qspi read mismatch");
    CHECK(mmio->read_count == 0u && mmio->write_count == 0u, "t48 qspi drop must incur 0 upcalls");

    /* Switch to strict RO write-trap -> must raise DABT permission fault! */
    CHECK(fuji_dyn_set_ro_aperture(eng, QSPI_BASE, QSPI_SIZE, qspi_rom.data(), FUJI_DYN_RO_APERTURE_WRITE_TRAP) == 0,
          "t48 set qspi trap");
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_QSPI);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &rr) == 0 &&
          rr.stop_reason == FUJI_DYN_STOP_FAULT_DABT &&
          rr.fault_addr == QSPI_BASE && (rr.fault_status & 0x80Fu) == 0x80Fu,
          "t48 qspi write trap must raise DABT write permission fault");
    fuji_dyn_clear_ro_apertures(eng);
    CHECK(fuji_dyn_unmap_mmio(eng, QSPI_BASE, QSPI_SIZE) == 0, "t48 unmap qspi");

    /* Part C: Fastmem mprotect run-length coalescing across 32 contiguous code pages */
    const uint32_t COAL_BASE = 0x00140000u;
    for (uint32_t p = 0u; p < 32u; ++p) {
        const uint32_t pc = COAL_BASE + p * 0x1000u;
        if (p + 1u < 32u) {
            /* b +0x1000: offset = (0x1000 - 8)/4 = 0x3FE */
            write_u32(eng, pc, 0xEA0003FEu);
        } else {
            write_u32(eng, pc, 0xE320F003u); /* wfi */
        }
    }
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_reset_core(eng, 1u);
    fuji_dyn_clear_cache(eng);
    /* Warm Core 1's view into clean MMU-OFF state first so resync isolates the 32 watched code pages */
    fuji_dyn_set_reg(eng, 1u, 15u, COAL_BASE + 31u * 0x1000u);
    CHECK(fuji_dyn_run_fast(eng, 1u, 100u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t48 c1 prewarm");
    /* Now Core 0 executes all 32 contiguous code pages (watching all 32 pages) */
    fuji_dyn_set_reg(eng, 0u, 15u, COAL_BASE);
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t48 coal warm");
    /* Force a full Fastmem resync on Core 1 (needs_ro_reset=true + 32 contiguous target_ro pages):
     * without coalescing, sync_for_core emits 64 separate 4 KiB mprotect calls (32 RW + 32 RO);
     * with run-length coalescing, it emits ONLY 2 mprotect calls (1 coalesced RW + 1 coalesced RO)! */
    FujiDynJitStats js0{}, js1{};
    fuji_dyn_reset_core(eng, 1u);
    fuji_dyn_get_jit_stats(eng, &js0);
    fuji_dyn_set_reg(eng, 1u, 15u, COAL_BASE + 31u * 0x1000u);
    CHECK(fuji_dyn_run_fast(eng, 1u, 100u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t48 coal resync");
    fuji_dyn_get_jit_stats(eng, &js1);
    const uint64_t coal_mprot = js1.fastmem_mprotect_calls - js0.fastmem_mprotect_calls;
    CHECK(coal_mprot >= 1u && coal_mprot <= 2u, "t48 32 contiguous watched code pages must coalesce into 1..2 mprotect calls (vs 64 uncoalesced)!");

    /* Part D: Native WFI / IdleClock Fast Time-Skip (30 consecutive WFI wakeups in 1 cluster call!) */
    constexpr uint32_t GICD_BASE = 0x40008000u;
    constexpr uint32_t GICC_BASE = 0x40009000u;
    constexpr uint32_t TMR_BASE = 0x40004000u;
    constexpr uint32_t SPI = 48u;
    FujiDynGicShadow gic{};
    gic.active = 1u;
    gic.core_count = 4u;
    gic.dist_ctrl = 1u;
    gic.cores[0].cpu_ctrl = 1u;
    gic.cores[0].pmr = 0xFFu;
    gic.shared_edge[0] = (1ull << SPI);
    gic.shared_enabled[0] = (1ull << SPI);
    gic.target_core_bits[0][0] = (1ull << SPI);
    gic.shared_targets[SPI - 32u] = 1u;
    fuji_dyn_set_gic_shadow_ptr(eng, GICD_BASE, GICC_BASE, &gic);

    FujiDynTimerShadow tsh{};
    tsh.active = 1u;
    tsh.channels[7].enabled = 1u;
    tsh.channels[7].has_deadline = 1u;
    tsh.channels[7].reload = 4999u; /* 5000 tick period */
    tsh.channels[7].deadline = 10000ull;

    FujiDynTimerIrqShadow tirq{};
    tirq.active = 3u;
    for (uint32_t i = 0u; i < FUJI_DYN_TIMER_CHANNELS; ++i) tirq.irq_routes[i] = -1;
    tirq.irq_routes[7] = static_cast<int32_t>(SPI);
    /* Allow 30 skips (10000..155000), stop before 31st deadline (160000) via next_other_deadline = 158000! */
    tirq.next_other_deadline = 158000ull;
    fuji_dyn_set_timer_shadow_ptr(eng, TMR_BASE, &tsh);
    fuji_dyn_set_timer_irq_shadow_ptr(eng, &tsh, &tirq);

    const uint32_t PROG_WFI = 0x00078300u;
    const uint32_t prog_wfi[] = {
        /* r0 = GICC_BASE, r6 = wakeup counter */
        0xE320F003u, /* wfi */
        0xE590200Cu, /* ldr r2, [r0, #0x0C] ; GICC_IAR */
        0xE5802010u, /* str r2, [r0, #0x10] ; GICC_EOIR */
        0xE2866001u, /* add r6, r6, #1 */
        0xEAFFFFFAu, /* b wfi (-24) */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_WFI, prog_wfi, sizeof(prog_wfi)) == 0, "t48 write wfi loop");
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_reset_wfi_stats(eng);
    fuji_dyn_set_reg(eng, 0u, 0u, GICC_BASE);
    fuji_dyn_set_reg(eng, 0u, 6u, 0u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_WFI);
    mmio->read_count = 0u;
    mmio->write_count = 0u;

    FujiDynClusterRequest creq{};
    creq.max_total_ticks = 50000ull;
    creq.start_vtick = 5000ull;
    creq.runnable_mask = 0x1u;
    creq.quantum = 1024u;
    FujiDynClusterResult cres{};
    CHECK(fuji_dyn_run_cluster_fast(eng, &creq, &cres) == 0, "t48 cluster wfi");
    CHECK(cres.stop_reason == FUJI_DYN_STOP_ALL_WAITING, "t48 expected ALL_WAITING before external deadline");
    CHECK(fuji_dyn_get_reg(eng, 0u, 6u) == 30u, "t48 expected 30 consecutive WFI wakeups in 1 cluster call!");
    CHECK(mmio->read_count == 0u && mmio->write_count == 0u, "t48 30 WFI timer cycles must incur 0 upcalls");
    FujiDynWfiStats wstats{};
    CHECK(fuji_dyn_get_wfi_stats(eng, &wstats) == 0, "t48 get wfi stats");
    CHECK(wstats.last_run_wfi_skips == 30ull && wstats.last_run_wfi_skipped_ticks >= 149000ull,
          "t48 wfi skipped ticks accounting mismatch");

    fuji_dyn_clear_timer_irq_shadow(eng);
    fuji_dyn_clear_timer_shadow(eng);
    fuji_dyn_clear_gic_shadow(eng);
    std::printf("  [PASS] 48. MMIO shadow (%.1f ns/hit, 0 upcalls) + QSPI RO guard + mprotect coal (%llu calls/32pg) + WFI skip (30 skips, %llu ticks)\n",
                shadow_ns, static_cast<unsigned long long>(coal_mprot),
                static_cast<unsigned long long>(wstats.last_run_wfi_skipped_ticks));
}

static void test_spx4_strict_cpu_profile_and_trap_thumb(FujiDynEngine* eng) {
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_auto_exceptions(eng, 0u);

    /* 1. Enable SPX4 Strict profile (Cortex-A7 VFPv4-D16, NO NEON/ASIMD, NO D16-D31) */
    CHECK(fuji_dyn_set_cpu_profile(eng, FUJI_CPU_PROFILE_SPX4_STRICT) == 0, "t49 set spx4_strict");
    CHECK(fuji_dyn_get_cpu_profile(eng) == FUJI_CPU_PROFILE_SPX4_STRICT, "t49 get spx4_strict");

    /* Verify MVFR0/MVFR1 & CPACR[31:30] RAO */
    const uint32_t PROG_ID = 0x00079000u;
    const uint32_t prog_id[] = {
        0xEEF70A10u, /* vmrs r0, mvfr0 -> 0x10110221 */
        0xEEF61A10u, /* vmrs r1, mvfr1 -> 0x11000011 */
        0xE3A0260Fu, /* mov r2, #0x00F00000 (try clearing ASEDIS/D32DIS) */
        0xEE012F50u, /* mcr p15, 0, r2, c1, c0, 2 (CPACR) */
        0xEE113F50u, /* mrc p15, 0, r3, c1, c0, 2 (CPACR -> bits 31:30 must remain 1!) */
        0xEE380B09u, /* vadd.f64 d0, d8, d9 (VFPv4-D16 MUST SUCCEED!) */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_ID, prog_id, sizeof(prog_id)) == 0, "t49 write id");
    double a = 1.5, b = 2.5, exp = 4.0;
    uint64_t fa = 0, fb = 0, fexp = 0;
    std::memcpy(&fa, &a, 8); std::memcpy(&fb, &b, 8); std::memcpy(&fexp, &exp, 8);
    fuji_dyn_set_dreg(eng, 0u, 8u, fa);
    fuji_dyn_set_dreg(eng, 0u, 9u, fb);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_ID);
    FujiDynRunResult rr{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 1000u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t49 run id");
    CHECK(fuji_dyn_get_reg(eng, 0u, 0u) == 0x10110221u, "t49 SPX4 MVFR0 != 0x10110221 (D16)");
    CHECK(fuji_dyn_get_reg(eng, 0u, 1u) == 0x11000011u, "t49 SPX4 MVFR1 != 0x11000011 (no NEON)");
    CHECK((fuji_dyn_get_reg(eng, 0u, 3u) & 0xC0000000u) == 0xC0000000u, "t49 CPACR ASEDIS/D32DIS must stay set");
    CHECK(fuji_dyn_get_dreg(eng, 0u, 0u) == fexp, "t49 VFPv4-D16 vadd.f64 must succeed");

    /* 2. NEON/ASIMD & D16-D31 instructions MUST trap cleanly to UNDEF! */
    const uint32_t traps[] = {
        0xF2226844u, /* vadd.i32 q3, q1, q2 (ASIMD) */
        0xEE800B10u, /* vdup.32 d0, r0 (ASIMD in vfp.inc) */
        0xEE710B02u, /* vadd.f64 d16, d1, d2 (D16 dest) */
        0xEE310B82u, /* vadd.f64 d0, d17, d2 (D17 src N) */
        0xEDDF0B00u, /* vldr d16, [pc, #0] (D16 load) */
        0xEC90FB04u, /* vldmia r0, {d15, d16} (range crosses into D16) */
        0xEEF70AC0u, /* vcvt.f64.f32 d16, s0 (D=1, sz=0 -> D16 dest!) */
    };
    for (size_t i = 0u; i < sizeof(traps) / 4u; ++i) {
        const uint32_t pc = 0x00079100u + static_cast<uint32_t>(i * 16u);
        const uint32_t pair[2] = { traps[i], 0xE320F003u };
        CHECK(fuji_dyn_mem_write(eng, pc, pair, sizeof(pair)) == 0, "t49 write trap");
        fuji_dyn_set_reg(eng, 0u, 0u, 0x00080000u);
        fuji_dyn_set_reg(eng, 0u, 15u, pc);
        CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &rr) == 0 &&
              rr.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF && rr.stop_pc == pc,
              "t49 SPX4_STRICT must trap NEON / D16-D31 instruction to UNDEF");
    }

    /* 3. Dynamic CPACR.ASEDIS & CPACR.D32DIS in DEFAULT profile */
    CHECK(fuji_dyn_set_cpu_profile(eng, FUJI_CPU_PROFILE_DEFAULT) == 0, "t49 restore default profile");
    /* NEON works again in DEFAULT */
    fuji_dyn_set_reg(eng, 0u, 15u, 0x00079100u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI,
          "t49 NEON must succeed again in DEFAULT profile");
    /* Setting CPACR.ASEDIS (bit31) traps NEON while allowing VFP D16! */
    fuji_dyn_set_cp15(eng, 0u, 0u, 1u, 0u, 2u, 0x80F00000u);
    fuji_dyn_set_reg(eng, 0u, 15u, 0x00079100u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF,
          "t49 CPACR.ASEDIS must trap NEON in DEFAULT profile");
    fuji_dyn_set_reg(eng, 0u, 15u, 0x00079100u + 2u * 16u); /* vadd.f64 d16, d1, d2 -> allowed since D32DIS=0 */
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI,
          "t49 D16 must still work when only ASEDIS=1");
    /* Setting CPACR.D32DIS (bit30) traps D16! */
    fuji_dyn_set_cp15(eng, 0u, 0u, 1u, 0u, 2u, 0x40F00000u);
    fuji_dyn_set_reg(eng, 0u, 15u, 0x00079100u + 2u * 16u);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF,
          "t49 CPACR.D32DIS must trap D16 in DEFAULT profile");
    fuji_dyn_set_cp15(eng, 0u, 0u, 1u, 0u, 2u, 0x00F00000u);

    /* 4. trap_thumb: BLX to Thumb traps cleanly to UNDEF with CPSR.T=1 */
    const uint32_t ARM_CALLER = 0x00079200u;
    const uint32_t THUMB_TGT  = 0x00079240u;
    const uint32_t arm_caller[] = {
        0xE59F2008u, /* ldr r2, [pc, #8] -> THUMB_TGT | 1 */
        0xE12FFF32u, /* blx r2 -> enters Thumb! */
        0xE320F003u, /* wfi */
        0xE1A00000u, /* nop */
        THUMB_TGT | 1u,
    };
    const uint16_t thumb_fn[] = { 0x3001u /* adds r0, #1 */, 0x4770u /* bx lr */ };
    CHECK(fuji_dyn_mem_write(eng, ARM_CALLER, arm_caller, sizeof(arm_caller)) == 0, "t49 write arm_caller");
    CHECK(fuji_dyn_mem_write(eng, THUMB_TGT, thumb_fn, sizeof(thumb_fn)) == 0, "t49 write thumb_fn");

    fuji_dyn_set_trap_thumb(eng, 1u);
    CHECK(fuji_dyn_get_trap_thumb(eng) == 1u, "t49 get trap_thumb");
    fuji_dyn_set_reg(eng, 0u, 0u, 10u);
    fuji_dyn_set_reg(eng, 0u, 15u, ARM_CALLER);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &rr) == 0 &&
          rr.stop_reason == FUJI_DYN_STOP_FAULT_UNDEF &&
          rr.stop_pc == THUMB_TGT && (rr.stop_cpsr & 0x20u) != 0u &&
          fuji_dyn_get_reg(eng, 0u, 0u) == 10u,
          "t49 trap_thumb=1 must trap Thumb execution to UNDEF at exact target PC with T=1");

    fuji_dyn_set_trap_thumb(eng, 0u);
    fuji_dyn_set_cpsr(eng, 0u, FUJI_DYN_MODE_SVC | 0xC0u);
    fuji_dyn_set_reg(eng, 0u, 0u, 10u);
    fuji_dyn_set_reg(eng, 0u, 15u, ARM_CALLER);
    CHECK(fuji_dyn_run_fast(eng, 0u, 100u, 0u, 0u, &rr) == 0 &&
          rr.stop_reason == FUJI_DYN_STOP_WFI && fuji_dyn_get_reg(eng, 0u, 0u) == 11u,
          "t49 trap_thumb=0 must restore normal Thumb execution");

#if !defined(_WIN32)
    /* 5. Verify FUJI_CPU_PROFILE=spx4_strict environment variable auto-selection */
    setenv("FUJI_CPU_PROFILE", "spx4_strict", 1);
    FujiDynEngine* env_eng = fuji_dyn_create(1u, 0xFFFF0000u);
    unsetenv("FUJI_CPU_PROFILE");
    CHECK(env_eng != nullptr && fuji_dyn_get_cpu_profile(env_eng) == FUJI_CPU_PROFILE_SPX4_STRICT,
          "t49 env FUJI_CPU_PROFILE=spx4_strict auto-init failed");
    fuji_dyn_destroy(env_eng);
#endif

    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 49. FUJI_CPU_PROFILE_SPX4_STRICT (VFPv4-D16 MVFR0/1, NEON & D16-D31 UNDEF, CPACR, trap_thumb)\n");
}

static void test_lpae_8gib_sparse_ram(FujiDynEngine* eng) {
    /* Map full 4 GiB high BurstMem aperture @ 0x01_0000_0000..0x01_FFFF_FFFF (reaching 8 GiB PA!) */
    constexpr uint64_t HIGH_BASE = 0x0100000000ull;
    constexpr uint64_t HIGH_SIZE = 0x0100000000ull; /* 4 GiB sparse memfd */
    constexpr uint64_t PA_5G     = 0x0140000000ull; /* 5 GiB data page */
    constexpr uint64_t PA_5G_CODE = 0x0140001000ull; /* 5 GiB + 4 KiB executable code page */
    constexpr uint64_t PA_8G_TOP = 0x01FFE00000ull; /* near 8 GiB top */

    void* high_host = fuji_dyn_map_backing64(eng, HIGH_BASE, HIGH_SIZE, FUJI_DYN_PERM_ALL);
    CHECK(high_host != nullptr, "t50 map_backing64 4 GiB @ 0x01_0000_0000 failed");
    CHECK(fuji_dyn_get_ram_host_ptr64(eng, HIGH_BASE) == high_host, "t50 get_ram_host_ptr64 mismatch");

    /* Write executable ARM32 helper directly into PA 0x01_4000_1000 (5 GiB physical RAM!) */
    const uint32_t hi_fn[] = {
        0xE280007Bu, /* add r0, r0, #123 */
        0xE12FFF1Eu, /* bx lr */
    };
    CHECK(fuji_dyn_mem_write64(eng, PA_5G_CODE, hi_fn, sizeof(hi_fn)) == 0, "t50 write hi_fn");

    /* Build 3-level LPAE page table at PA 0x00340000 */
    constexpr uint32_t PT    = 0x00340000u;
    constexpr uint32_t PGD   = PT + 0x0000u;
    constexpr uint32_t L2_LO = PT + 0x1000u;
    constexpr uint32_t L2_HI = PT + 0x2000u;
    constexpr uint32_t L3_HI = PT + 0x3000u;
    std::vector<uint8_t> zeros(0x4000u, 0u);
    CHECK(fuji_dyn_mem_write(eng, PT, zeros.data(), static_cast<uint32_t>(zeros.size())) == 0, "t50 zero pt");

    constexpr uint64_t DESC_BLOCK = 1ull;
    constexpr uint64_t DESC_TABLE = 3ull;
    constexpr uint64_t DESC_PAGE  = 3ull;
    constexpr uint64_t ATTR_AF    = 1ull << 10;
    constexpr uint64_t ATTR_SH_IS = 3ull << 8;
    constexpr uint64_t ATTR_WBWA  = 7ull << 2;

    write_u64(eng, PGD + 0u, L2_LO | DESC_TABLE); /* VA 0x00000000..0x3FFFFFFF */
    write_u64(eng, PGD + 8u, L2_HI | DESC_TABLE); /* VA 0x40000000..0x7FFFFFFF */
    /* Identity-map low 4 MiB in L2_LO */
    write_u64(eng, L2_LO + 0u, 0x00000000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    write_u64(eng, L2_LO + 8u, 0x00200000ull | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    /* Map VA 0x60000000 -> L3_HI (L2 index 256 for 0x60000000 = 0x40000000 + 256*2MiB) */
    write_u64(eng, L2_HI + 256u * 8u, L3_HI | DESC_TABLE);
    write_u64(eng, L3_HI + 0u * 8u, PA_5G      | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    write_u64(eng, L3_HI + 1u * 8u, PA_5G_CODE | DESC_PAGE | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);
    /* Map VA 0x60200000 -> 2 MiB block @ PA_8G_TOP (0x01_FFE0_0000) */
    write_u64(eng, L2_HI + 257u * 8u, PA_8G_TOP | DESC_BLOCK | ATTR_AF | ATTR_SH_IS | ATTR_WBWA);

    /* Guest program: write/read 32-bit & 64-bit @ VA 0x60000000 (PA 5 GiB) and VA 0x60200000 (PA ~8 GiB),
     * then BLX VA 0x60001000 (executes code directly out of 5 GiB physical RAM!) */
    const uint32_t PROG_8G = 0x0007A000u;
    const uint32_t prog_8g[] = {
        0xE5842000u, /* str  r2, [r4]       ; VA 0x60000000 -> PA 0x01_4000_0000 */
        0xE1C460F8u, /* strd r6, r7, [r4, #8] */
        0xE5853000u, /* str  r3, [r5]       ; VA 0x60200000 -> PA 0x01_FFE0_0000 */
        0xE5948000u, /* ldr  r8, [r4]       ; read back 5 GiB u32 */
        0xE5959000u, /* ldr  r9, [r5]       ; read back 8 GiB u32 */
        0xE3A00064u, /* mov  r0, #100 */
        0xE12FFF3Au, /* blx  r10            ; call VA 0x60001000 -> PA 0x01_4000_1000 -> r0=223 */
        0xE320F003u, /* wfi */
    };
    CHECK(fuji_dyn_mem_write(eng, PROG_8G, prog_8g, sizeof(prog_8g)) == 0, "t50 write prog_8g");

    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_clear_cache(eng);
    fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 0u, 0xEEAA4400u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 10u, 2u, 1u, 0xFF000004u);
    fuji_dyn_set_cp15(eng, 0u, 0u, 2u, 0u, 2u, 0x80000000u); /* TTBCR.EAE = 1, T0SZ = 0 */
    fuji_dyn_set_cp15_64(eng, 0u, 0u, 2u, PGD);
    fuji_dyn_set_cp15(eng, 0u, 0u, 1u, 0u, 0u, 0x00C5087Du); /* MMU ON */

    fuji_dyn_set_reg(eng, 0u, 2u, 0xCAFEBABEu);
    fuji_dyn_set_reg(eng, 0u, 3u, 0x88776655u);
    fuji_dyn_set_reg(eng, 0u, 4u, 0x60000000u);
    fuji_dyn_set_reg(eng, 0u, 5u, 0x60200000u);
    fuji_dyn_set_reg(eng, 0u, 6u, 0x9ABCDEF0u);
    fuji_dyn_set_reg(eng, 0u, 7u, 0x12345678u);
    fuji_dyn_set_reg(eng, 0u, 10u, 0x60001000u);
    fuji_dyn_set_reg(eng, 0u, 15u, PROG_8G);

    FujiDynRunResult rr{};
    CHECK(fuji_dyn_run_fast(eng, 0u, 10000u, 0u, 0u, &rr) == 0 && rr.stop_reason == FUJI_DYN_STOP_WFI, "t50 run 8g");
    CHECK(fuji_dyn_get_reg(eng, 0u, 8u) == 0xCAFEBABEu, "t50 5 GiB readback mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0u, 9u) == 0x88776655u, "t50 8 GiB top readback mismatch");
    CHECK(fuji_dyn_get_reg(eng, 0u, 0u) == 223u, "t50 exec from PA 0x01_4000_1000 mismatch");

    uint64_t pa64 = 0ull;
    CHECK(fuji_dyn_translate64(eng, 0u, 0x60000000u, FUJI_DYN_PERM_READ, &pa64) == 0 && pa64 == PA_5G,
          "t50 translate64 5 GiB mismatch");
    uint32_t host_v32 = 0u;
    uint64_t host_v64 = 0ull;
    CHECK(fuji_dyn_mem_read64(eng, PA_5G, &host_v32, 4u) == 0 && host_v32 == 0xCAFEBABEu, "t50 mem_read64 5G u32");
    CHECK(fuji_dyn_mem_read64(eng, PA_5G + 8u, &host_v64, 8u) == 0 && host_v64 == 0x123456789ABCDEF0ull, "t50 mem_read64 5G u64");
    CHECK(fuji_dyn_mem_read64(eng, PA_8G_TOP, &host_v32, 4u) == 0 && host_v32 == 0x88776655u, "t50 mem_read64 8G top");

    CHECK(fuji_dyn_unmap_backing64(eng, HIGH_BASE, HIGH_SIZE) == 0, "t50 unmap_backing64");
    fuji_dyn_reset_core(eng, 0u);
    fuji_dyn_clear_cache(eng);
    std::printf("  [PASS] 50. 8 GiB LPAE sparse RAM (4 GiB @ 0x01_0000_0000: R/W/EXEC @ 0x01_4000_0000 & 0x01_FFE0_0000)\n");
}

int main() {
    CHECK(fuji_dyn_abi_version() == FUJI_DYN_ABI_VERSION, "ABI version mismatch");
    FujiDynEngine* eng = fuji_dyn_create(4, 0xFFFF0000u);
    CHECK(eng != nullptr, "fuji_dyn_create failed");

    /* Map 4 MiB RAM @ 0x00000000 and 64 KiB MMIO @ 0x40000000 */
    CHECK(fuji_dyn_map_ram(eng, 0x00000000u, 4u * 1024u * 1024u, nullptr, FUJI_DYN_PERM_ALL) == 0, "map_ram");
    CHECK(fuji_dyn_map_mmio(eng, 0x40000000u, 0x10000u) == 0, "map_mmio");

    TestMmioState mmio{};
    mmio.engine = eng;
    fuji_dyn_set_mmio_callbacks(eng, test_mmio_read, test_mmio_write, &mmio);

    std::printf("[DYNARMIC-BRIDGE] Running standalone Cortex-A7 4-core self-test suite...\n");
    test_arm32_and_thumb2(eng);
    test_vfpv4_and_neon(eng);
    test_cp15_and_4core_mpidr(eng);
    test_mmu_short_descriptor(eng);
    test_exclusive_4core(eng);
    test_banked_svc_irq_mmio(eng, &mmio);
    test_mmio_halt_same_block_and_vtick(eng, &mmio);
    test_timer_ro_mmio_and_64bit_split(eng, &mmio);
    test_ro_ranges_live_state_shared_timer_and_batch(eng, &mmio);
    test_cluster_batch_and_tracepoint_fix(eng);
    test_gic_v2_shadow_sev_elision_and_smart_iciallu(eng, &mmio);
    test_dyn_v3_fastmem_sgir_timer_and_alignment(eng, &mmio);
    test_vtick_divider_and_subtick_carry(eng);
    test_mixed_4k_fallback_under_fastmem(eng);
    test_supersection_40bit_pa(eng);
    test_smp_mt_exclusive_counter_4core(eng);
    test_smp_mt_sgir_wfi_and_sev_wfe_stress(eng);
    test_smp_mt_cross_core_tlbi_iciallu_smc(eng);
    test_smp_mt_mmio_owner_thread_and_timer_irq_interleaving(eng, &mmio);
    test_smp_mt_lifecycle_reset_destroy_stress();
    bench_smp_mt_4core_ab(eng);
    test_declarative_mmio_mirror_bank(eng, &mmio);
    test_64bit_alignment_normal_nc_device_and_strexd(eng);
    test_vfp_fpexc_lazy_undef_and_cache_invalidation(eng);
    test_auto_irq_and_gicd_fastpath(eng, &mmio);
    test_shared_4k_l2_table_pt_write_retains_jit_and_invalidates_code_page(eng);
    test_jit_cache_and_fastmem_invalidation_stats(eng);
    test_tlbiallis_no_dirty_pt_zero_mprotect_and_zero_jit_clear(eng);
    test_mmio_rw_mirror_passive_writes_and_timed_busy_reads(eng, &mmio);
    test_smp_mt_non_gic_mmio_mirror_lock_free(eng, &mmio);
    test_inline_timer_writes_and_bitmask_rw_flag(eng, &mmio);
    test_inline_timer_due_at_vtick_wfi_and_mt_race(eng, &mmio);
    test_mmu_lpae_translation_permissions_and_ats(eng);
    test_mmu_lpae_asid_smp_and_pt_updates(eng);
    test_lpae_perf_zero_clear_and_icimvau_coherency(eng);
    test_lpae_icimvau_lines_aliases_and_inactive_pt_zero_clear(eng);
    test_smp_mt_concurrent_tlbimvaais_storm(eng);
    test_smp_mt_global_pt_watch_peer_write(eng);
    test_smp_mt_ldrex_pt_watch_no_deadlock(eng);
    test_smp_mt_dynamic_l3_vmalloc_and_peer_identity_fastmem_pt(eng);
    test_smp_mt_usr_pabt_undef_fastmem_resync_and_alias_inval_range(eng);
    test_lpae_pgd_l3_unlink_and_dynamic_watch_zero_jit_clear(eng);
    test_smp_mt_lpae_pt_page_reuse_and_asid_resync(eng);
    test_compiled_vpages_selective_range_invalidation(eng);
    test_avx2_asm_kernels_and_bench();
    test_fast_reset_vs_create_bench();
    test_mmio_shadow_qspi_ro_coalesce_and_wfi_skip(eng, &mmio);
    test_spx4_strict_cpu_profile_and_trap_thumb(eng);
    test_lpae_8gib_sparse_ram(eng);
    bench_mips(eng);

    fuji_dyn_destroy(eng);
    std::printf("[DYNARMIC-BRIDGE] ALL 50/50 SELF-TESTS PASSED!\n");
    return 0;
}
