package com.github.nyabanban.fuji.emulator.components.isp

import com.github.nyabanban.fuji.emulator.api.*
import org.junit.jupiter.api.Test
import org.junit.jupiter.api.io.TempDir
import java.nio.file.Path
import kotlin.test.*

/**
 * Real-silicon parity verification for GFX100S S-MV ISP (`0xFFF68000`):
 * - Optical Black (`0xFFF68100` OB_R/G, `0xFFF68104` OB_B) 13-bit decode + `+1024` WB pivot
 *   (`gain_q9 * (x_sub - 1024) / 512 + 1024`) vs stock FW 2.13 zero-OB CFA baseline preservation.
 * - Legacy V1 and V2 `bank68000Words` snapshot migration compatibility.
 * - `0xFFF60000` 3D-LUT WO hazard counter & `0xFFF68000 = 1` live-DMA reset hazard counter.
 * - LV0/LV1 `+0x18` 11-bit hardware mask (`0x07FF_07FF`, max `2048x2048`).
 * - RECC_S (`0xFFF82000`) Pass 1A -> Pass 1B hardware reset gate & `0xFFF82094` mirroring.
 */
class SmvObAndWbPivotTest {
    private class StubContext(private val root: Path) : ComponentContext {
        var currentTick = 100L
        private val portMap = LinkedHashMap<String, Any>()
        override val directory: Path get() = root
        override val clock = EmulationClock { currentTick }
        override val events = object : EventChannel {
            override fun publish(event: ComponentEvent) = Unit
            override fun subscribe(listener: (ComponentEvent) -> Unit) = AutoCloseable {}
        }
        override val ports = object : Ports {
            override fun <T : Any> register(owner: String, name: String, type: Class<T>, port: T) {
                require(name !in portMap) { "Duplicate port $name" }
                portMap[name] = port
            }
            override fun <T : Any> find(name: String, type: Class<T>): T? = portMap[name]?.let(type::cast)
            override fun removeOwner(owner: String) = Unit
        }
        override fun dataPath(relative: String): Path = root.resolve(relative).normalize()
    }

    @Test
    fun ob100And104DecodeAndApplyPlus1024WbPivotWhilePreservingStockZeroObBaseline() {
        // 1. Stock FW 2.13 path: w100 == 0 && w104 == 0 -> hasObPivot == false (stock CFA baseline untouched)
        val stockWords = LongArray(IspCoreOffsets.BANK_68000_OFFSETS.size)
        stockWords[IspCoreOffsets.BANK_68000_INDEX.getValue(0x108)] = (512L shl 16) or 919L
        stockWords[IspCoreOffsets.BANK_68000_INDEX.getValue(0x10c)] = 972L
        val cp = IspColorPipeline()
        cp.updateFromBank68000(stockWords)
        assertFalse(cp.hasObPivot)
        assertEquals(0, cp.obR)
        assertEquals(0, cp.obG)
        assertEquals(0, cp.obB)

        // 2. Real-silicon OB + +1024 WB pivot path: OB=(2048, 2048, 2048), WB=(1024, 512, 1024)
        val siliconWords = LongArray(IspCoreOffsets.BANK_68000_OFFSETS.size)
        siliconWords[IspCoreOffsets.BANK_68000_INDEX.getValue(0x100)] = (2048L shl 16) or 2048L
        siliconWords[IspCoreOffsets.BANK_68000_INDEX.getValue(0x104)] = 2048L
        siliconWords[IspCoreOffsets.BANK_68000_INDEX.getValue(0x108)] = (512L shl 16) or 1024L
        siliconWords[IspCoreOffsets.BANK_68000_INDEX.getValue(0x10c)] = 1024L
        cp.updateFromBank68000(siliconWords)
        assertTrue(cp.hasObPivot)
        assertEquals(2048, cp.obR)
        assertEquals(2048, cp.obG)
        assertEquals(2048, cp.obB)
        assertEquals(1024, cp.wbGainQ9R)
        assertEquals(512, cp.wbGainQ9G)
        assertEquals(1024, cp.wbGainQ9B)

        // Exact +1024 pivot semantics:
        // - Dim channel x=2248 (sub=200 < 1024) with 2.0x WB (1024) -> 1024*(200-1024)/512 + 1024 = -624 -> clamped 0!
        assertEquals(0, cp.preCcmLutR[2248])
        assertEquals(0, cp.preCcmLutB[2248])
        // - Same dim channel x=2248 with unity WB (512) -> stays 200 (no crush!)
        assertEquals(200, cp.preCcmLutG[2248])
        // - Bright channel x=3548 (sub=1500 > 1024) with 2.0x WB (1024) -> 1024*(1500-1024)/512 + 1024 = 1976
        assertEquals(1976, cp.preCcmLutR[3548])
        assertEquals(1500, cp.preCcmLutG[3548])
        // - At pivot x=3072 (sub=1024) -> fixed point 1024 regardless of gain
        assertEquals(1024, cp.preCcmLutR[3072])
        assertEquals(1024, cp.preCcmLutG[3072])
    }

    @Test
    fun lv1ElevenBitMaskHazardsReccsResetGateAndLegacySnapshotMigration(@TempDir tempRoot: Path) {
        val ctx = StubContext(tempRoot)
        ctx.ports.register("soc-gic", "soc-gic.lines", InterruptSink::class.java, object : InterruptSink {
            override fun setLine(irq: Int, high: Boolean) = Unit
        })
        val isp = SocIspFactory().create(
            ctx,
            mapOf(
                "profile" to SocIspFactory.PROFILE_V3,
                "initialFill" to 0L,
                "resultSurfaceFile" to "",
                "resultSurfaceSha256" to "",
            ),
        ) as StatefulComponent
        try {
            isp.start()
            val b68 = checkNotNull(ctx.ports.find(SocIspFactory.PORT_BANK_68000, MmioDevice::class.java))
            val lut60 = checkNotNull(ctx.ports.find(SocIspFactory.PORT_LUT_60000, MmioDevice::class.java))
            val lv1 = checkNotNull(ctx.ports.find(SocIspFactory.PORT_LIVE_VIEW_1, MmioDevice::class.java))
            val isp82 = checkNotNull(ctx.ports.find(ImagingCompanionEngines.PORT_ISP_82000, MmioDevice::class.java))

            // 1. LV1 +0x18 11-bit mask (bits [15:11] and [31:27] masked off on write -> max 2048x2048)
            lv1.write(0x018, 4, 0xFFFF_FFFFL)
            assertEquals(0x07FF_07FFL, lv1.read(0x018, 4))
            lv1.write(0x018, 4, (767L shl 16) or 1023L)
            assertEquals((767L shl 16) or 1023L, lv1.read(0x018, 4))

            // 2. 0xFFF68000 = 1 during active LV1 DMA (+0xD4 BIT(28)) increments live-reset hazard counter
            lv1.write(0x0d4, 4, LiveViewDmaEngine.ENABLE_BIT_28)
            b68.write(0x000, 4, 1L)
            b68.write(0x100, 4, (2048L shl 16) or 2048L)
            b68.write(0x104, 4, 2048L)

            // 3. Reading 0xFFF60000 (WO on real silicon) increments lut60000ReadHazardCount
            lut60.write(0x000, 4, 0x12345678L)
            assertEquals(0x12345678L, lut60.read(0x000, 4))

            @Suppress("UNCHECKED_CAST")
            val hazards = isp.state()["siliconHazards"] as Map<String, Any?>
            assertEquals(1L, hazards["bank68000LiveResetHazardCount"])
            assertEquals(1L, hazards["lut60000ReadHazardCount"])

            // 4. RECC_S 0xFFF82094 mirrors 0x88/8C/90 BIT(24) into bits [0,4,8]
            isp82.write(0x088, 4, 1L shl 24)
            isp82.write(0x08c, 4, 0L)
            isp82.write(0x090, 4, 1L shl 24)
            assertEquals(0x101L, isp82.read(0x094, 4))

            // 5. RECC_S Pass 1A (0x490101) -> Pass 1B (0x490100) without reset triggers reset-gate diagnostic
            isp82.write(0x008, 4, 0x490101L) // Pass 1A
            isp82.write(0x004, 4, 1L)
            isp82.write(0x008, 4, 0x490100L) // Pass 1B without reset!
            isp82.write(0x004, 4, 1L)
            @Suppress("UNCHECKED_CAST")
            val compState1 = (isp.state()["companionEngines"] as Map<String, Any?>)["isp82000"] as Map<String, Any?>
            assertEquals(true, compState1["reccsPass1ADirty"])
            assertEquals(1L, compState1["reccsResetGateViolationCount"])

            // Resetting RECC_S (0x000 = 0) clears reccsPass1ADirty so subsequent Pass 1B is clean
            isp82.write(0x000, 4, 0L)
            isp82.write(0x008, 4, 0x490100L)
            isp82.write(0x004, 4, 1L)
            @Suppress("UNCHECKED_CAST")
            val compState2 = (isp.state()["companionEngines"] as Map<String, Any?>)["isp82000"] as Map<String, Any?>
            assertEquals(false, compState2["reccsPass1ADirty"])
            assertEquals(1L, compState2["reccsResetGateViolationCount"])

            // 6. Legacy V2 bank68000Words snapshot restores cleanly into expanded OB-aware bank68000Words
            val snap = isp.saveSnapshot()
            val v2Words = List(IspCoreOffsets.LEGACY_BANK_68000_V2_OFFSETS.size) { 0L }
            val migratedSnap = snap + ("bank68000Words" to v2Words)
            isp.restoreSnapshot(migratedSnap)
        } finally {
            isp.close()
        }
    }
}
