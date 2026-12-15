package com.github.nyabanban.fuji.emulator.components.isp

import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import java.lang.foreign.Arena
import java.lang.foreign.MemorySegment
import java.lang.foreign.ValueLayout
import java.nio.ByteBuffer
import java.util.Random
import kotlin.test.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertTrue

class MaliV61AndLiveViewAvx2ParityTest {
    @Test
    fun `Mali-V61 reports real SPX4 4-core silicon identity`() {
        val vpu = MaliV61VpuEngine(clockProvider = { 0L }, sinkProvider = { null })
        val dev = vpu.createMmioDevice { false }
        assertEquals(0x5661_0002L, dev.read(0x00, 4), "VERSION must be 0x56610002")
        assertEquals(0x0004_0000L, dev.read(0x08, 4), "NCORES must report 4 cores (0x00040000)")
        assertEquals(4L, dev.read(0x0C, 4), "NLSID must report 4")
        val state = vpu.state()
        assertEquals(0x0004_0000L, state["ncores"])
        assertEquals(4L, state["nlsids"])
    }

    @Test
    fun `Mali-V61 strict silicon power-clock-reset gate enforces exact bring-up sequence`() {
        val vpu = MaliV61VpuEngine(
            clockProvider = { 0L },
            sinkProvider = { null },
            strictSiliconPowerGate = true,
        )
        val dev = vpu.createMmioDevice { false }

        // While gated in strict silicon mode, MMIO raises abort
        assertFalse(vpu.isPowerGateReady())
        assertFailsWith<IllegalStateException> { dev.read(0x00, 4) }
        vpu.clearPowerGateViolations()

        // Valid real-silicon sequence:
        // PLL1800 clk[18] (0xFF70184C BIT(8)) -> PD10 (0xFFF42000 BIT(10)) ->
        // interleaved CLK_8 (0xFFF48320 b0->b1) & RST_6 (0xFF70F018 b0:1->b2)
        vpu.onPll1800Clk18Write(MaliV61VpuEngine.PLL1800_CLK18_STOCK_VALUE) // 0x103 (BIT(8)=1)
        vpu.onPowerDomain10Changed(true)
        vpu.onClk8ResetRegWrite(MaliV61VpuEngine.CLK_8_B0)                 // b0
        vpu.onRst6BusRegWrite(MaliV61VpuEngine.RST_6_B0_1)                 // b0:1
        vpu.onClk8ResetRegWrite(MaliV61VpuEngine.CLK_8_MASK)               // b0|b1
        vpu.onRst6BusRegWrite(MaliV61VpuEngine.RST_6_MASK)                 // b0:1|b2

        assertTrue(vpu.isPowerGateReady())
        assertTrue(vpu.powerGateSequenceValid(), "Violations: ${vpu.powerGateViolations()}")
        assertEquals(0x5661_0002L, dev.read(0x00, 4))
        assertEquals(0x0004_0000L, dev.read(0x08, 4))

        // Out-of-order bring-up is cleanly caught and recorded
        val badVpu = MaliV61VpuEngine(clockProvider = { 0L }, sinkProvider = { null }, strictSiliconPowerGate = false)
        badVpu.onPowerDomain10Changed(true) // before PLL1800 clk[18]!
        badVpu.onRst6BusRegWrite(MaliV61VpuEngine.RST_6_B0_1) // before CLK_8 b0!
        assertTrue(badVpu.powerGateViolations().size >= 2)
        assertFalse(badVpu.powerGateSequenceValid())
    }

    @Test
    fun `LiveViewDmaEngine AVX2 ASM YYUV422 and NV12 to XRGB8888 matches pure Kotlin bit-for-bit`() {
        val width = 160
        val height = 96
        val rng = Random(0x5A17_CAFE)
        val yyuv = ByteArray(height * width * 2) { rng.nextInt(256).toByte() }
        val nv12Y = ByteArray(height * width) { rng.nextInt(256).toByte() }
        val nv12Uv = ByteArray((height / 2) * width) { rng.nextInt(256).toByte() }

        val prevDisabled = NativeIspSimdBridge.forceDisabled
        for (bt709 in listOf(false, true)) {
            val nativeYyuvOut = IntArray(width * height)
            val kotlinYyuvOut = IntArray(width * height)
            val nativeNv12Out = IntArray(width * height)
            val kotlinNv12Out = IntArray(width * height)
            try {
                NativeIspSimdBridge.forceDisabled = false
                assertTrue(LiveViewDmaEngine.isAvx2ScanoutAvailable, "libfuji_isp_simd.so AVX2 ASM scanout must load")
                assertTrue(LiveViewDmaEngine.convertYyuv422ToXrgb8888(yyuv, width * 2, nativeYyuvOut, width, width, height, bt709))
                assertTrue(LiveViewDmaEngine.convertNv12ToXrgb8888(nv12Y, nv12Uv, width, width, nativeNv12Out, width, width, height, bt709))

                NativeIspSimdBridge.forceDisabled = true
                assertTrue(LiveViewDmaEngine.convertYyuv422ToXrgb8888(yyuv, width * 2, kotlinYyuvOut, width, width, height, bt709))
                assertTrue(LiveViewDmaEngine.convertNv12ToXrgb8888(nv12Y, nv12Uv, width, width, kotlinNv12Out, width, width, height, bt709))
            } finally {
                NativeIspSimdBridge.forceDisabled = prevDisabled
            }
            assertContentEquals(kotlinYyuvOut, nativeYyuvOut, "YYUV422->XRGB8888 bt709=$bt709 AVX2 ASM vs Kotlin mismatch")
            assertContentEquals(kotlinNv12Out, nativeNv12Out, "NV12->XRGB8888 bt709=$bt709 AVX2 ASM vs Kotlin mismatch")
            // Every output pixel must have opaque alpha 0xFF
            assertTrue(nativeYyuvOut.all { (it ushr 24) == 0xFF })
            assertTrue(nativeNv12Out.all { (it ushr 24) == 0xFF })
        }

        // Also test zero-copy DirectGuestRamPort path on LiveViewDmaEngine.convertGuestLiveViewToXrgb8888
        Arena.ofConfined().use { arena ->
            val seg = arena.allocate(65536L)
            val base = 0x1000_0000L
            MemorySegment.copy(nv12Y, 0, seg, ValueLayout.JAVA_BYTE, 0L, nv12Y.size)
            MemorySegment.copy(nv12Uv, 0, seg, ValueLayout.JAVA_BYTE, nv12Y.size.toLong(), nv12Uv.size)
            val mem = object : DmaMemory, DirectGuestRamPort {
                override fun check(address: Long, size: Long, write: Boolean) {}
                override fun read(address: Long, destination: ByteBuffer) {
                    val off = address - base
                    val len = destination.remaining()
                    val tmp = ByteArray(len)
                    MemorySegment.copy(seg, ValueLayout.JAVA_BYTE, off, tmp, 0, len)
                    destination.put(tmp)
                }
                override fun write(address: Long, source: ByteBuffer) {}
                override fun sliceDirect(address: Long, size: Long, write: Boolean): MemorySegment? {
                    val off = address - base
                    return if (off >= 0L && off + size <= seg.byteSize()) seg.asSlice(off, size) else null
                }
                override fun notifyDirectWrite(address: Long, size: Long) {}
            }
            val engine = LiveViewDmaEngine()
            val directOut = IntArray(width * height)
            val expectedOut = IntArray(width * height)
            assertTrue(engine.convertGuestLiveViewToXrgb8888(mem, base, base + nv12Y.size, width, width, height, true, directOut))
            assertTrue(LiveViewDmaEngine.convertNv12ToXrgb8888(nv12Y, nv12Uv, width, width, expectedOut, width, width, height))
            assertContentEquals(expectedOut, directOut)
        }
    }
}
