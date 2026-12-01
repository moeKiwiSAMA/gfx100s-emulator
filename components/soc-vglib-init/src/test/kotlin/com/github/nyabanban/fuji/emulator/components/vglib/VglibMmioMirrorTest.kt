package com.github.nyabanban.fuji.emulator.components.vglib

import com.github.nyabanban.fuji.emulator.api.MmioMirrorHandle
import com.github.nyabanban.fuji.emulator.api.NativeMmioMirrorPort
import org.junit.jupiter.api.Test
import java.lang.foreign.Arena
import java.lang.foreign.ValueLayout
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class VglibMmioMirrorTest {

    @Test
    fun lcdcFunctionalPassiveRwMirrorExcludesTriggersAndSyncsDirtyWordsWithExactSnapshotInvariants() {
        val ctx = LcdcFunctionalTest.Context()
        val bank1 = LcdcFunctional(ctx, 1)
        val specs = bank1.describeMmioMirrorWindows()
        assertEquals(8, specs.size, "LCDC1 exposes 8 passive 64-word mirror banks covering 0x000..0x7FF")

        Arena.ofConfined().use { arena ->
            val handles = specs.map { spec ->
                val seg = arena.allocate(MmioMirrorHandle.requiredBytes(spec.slots.size), 8L)
                val rw = arena.allocate(MmioMirrorHandle.RW_CONTROL_BYTES, 8L)
                MmioMirrorHandle(spec, seg, rw)
            }
            for (h in handles) {
                bank1.attachMmioMirror(h)
            }

            // Before resetCompleted and 1024-entry event log saturation, mirrors must remain inactive.
            for (h in handles) {
                assertEquals(0L, h.currentValidMask())
                assertEquals(0L, h.currentWritableMask())
            }

            // Complete reset (+0x000 = 0) and saturate the 1024-entry event log.
            bank1.write(0x000L, 4, 0L)
            for (i in 0 until 1025) {
                bank1.write(0x020L, 4, i.toLong())
            }

            // Mirrors are now active; trigger offsets +0x000, +0x004, +0x014, +0x600 must NEVER be writable.
            val bank0Handle = handles[0]
            assertEquals(0L, bank0Handle.currentValidMask() and (1L shl 0), "+0x000 read must never be mirrored")
            assertEquals(0L, bank0Handle.currentWritableMask() and (1L shl 0), "+0x000 write must trap")
            assertEquals(0L, bank0Handle.currentWritableMask() and (1L shl 1), "+0x004 mute write must trap")
            assertEquals(0L, bank0Handle.currentWritableMask() and (1L shl 5), "+0x014 route write must trap")

            val bank6Handle = handles[6]
            assertEquals(0L, bank6Handle.currentWritableMask() and (1L shl 0), "+0x600 commit trigger must trap")
            assertTrue((bank6Handle.currentWritableMask() and (1L shl 1)) != 0L, "+0x604 passive reg should be writable")

            // Simulate native Dynarmic passive write to +0x110 (bank 1, slot 4 -> offset 0x100 + 4*4 = 0x110).
            val bank1Handle = handles[1]
            val slotIdx = 4
            assertEquals(0x110L, bank1Handle.spec.addressOffset + bank1Handle.spec.slots[slotIdx].offset)
            assertTrue((bank1Handle.currentWritableMask() and (1L shl slotIdx)) != 0L)
            bank1Handle.writeSlotRaw(slotIdx, 0x3E55_2000)
            bank1Handle.rwControlSegment!!.set(ValueLayout.JAVA_LONG, MmioMirrorHandle.RW_OFF_DIRTY_MASK, 1L shl slotIdx)

            // Subsequent read syncs dirty native write and preserves exact observedAccesses & snapshot invariants.
            assertEquals(0x3E55_2000L, bank1.read(0x110L, 4))
            val st = bank1.state()
            val words = st["touchedWords"] as List<*>
            val word110 = words.filterIsInstance<Map<*, *>>().single { (it["offset"] as Number).toInt() == 0x110 }
            assertEquals(0x3E55_2000L, (word110["value"] as Number).toLong())
            assertEquals(1L, (word110["writes"] as Number).toLong())
            assertEquals(1L, (word110["reads"] as Number).toLong())
            val totalRw = words.filterIsInstance<Map<*, *>>().sumOf {
                (it["reads"] as Number).toLong() + (it["writes"] as Number).toLong()
            }
            assertEquals(totalRw, (st["observedAccesses"] as Number).toLong())
            assertTrue(bank1.saveSnapshotState().isNotEmpty())

            // Power-gate off immediately invalidates all mirror masks.
            bank1.setPowerClock(false)
            for (h in handles) {
                assertEquals(0L, h.currentValidMask())
                assertEquals(0L, h.currentWritableMask())
            }
            bank1.detachMmioMirrors()
        }
    }

    @Test
    fun vglibInitFactoryExposesNativeMmioMirrorPortOnFunctionalProfile() {
        val ctx = LcdcFunctionalTest.Context()
        val comp = VglibInitFactory().create(
            ctx,
            mapOf(
                "profile" to VglibInitFactory.FUNCTIONAL_PROFILE,
                "inputFile" to "bank",
                "controlWordInputFile" to "",
                "lcdcSnapshotInputFile" to "",
            ),
        )
        assertTrue(comp is NativeMmioMirrorPort, "VglibInit Sequence must implement NativeMmioMirrorPort")
        val specs = comp.describeMmioMirrorWindows()
        assertTrue(specs.any { it.portName == "soc-vglib-init.lcdc1-functional" })
        assertTrue(specs.any { it.portName == "soc-vglib-init.lcdc0-functional" })
        comp.close()
    }
}
