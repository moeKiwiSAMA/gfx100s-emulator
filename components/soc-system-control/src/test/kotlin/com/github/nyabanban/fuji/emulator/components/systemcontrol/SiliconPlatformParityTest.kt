package com.github.nyabanban.fuji.emulator.components.systemcontrol

import com.github.nyabanban.fuji.emulator.api.*
import org.junit.jupiter.api.Test
import java.nio.file.Path
import kotlin.test.*

/**
 * Real-silicon parity verification for Synopsys DWC3 v3.20a (`0xFFB0C100..0xFFB0C9FF`) and USB3 PHY:
 * - `GSNPSID == 0x5533320AL` (v3.20a).
 * - Retained global registers `GSBUSCFG0/1`, `GTXTHRCFG/GRXTHRCFG`, `GSTS` (with CURMOD), `GUCTL1/GUCTL`, `GFLADJ`.
 * - Read-only `GHWPARAMS1..8` (with `GHWPARAMS7` reporting >= 4 KiB RAM1/RAM2 FIFO depth).
 * - `GCTL.CORESOFTRESET` (`BIT(11)`) self-clear + device soft reset.
 * - USB3 PHY `0xFFB23800` 3-step rising-edge `BIT(16)` strobe & `0xFFB23C00` read-only readback.
 */
class SiliconPlatformParityTest {
    private class TestContext(private val data: Map<String, Any?>) : ComponentContext {
        var tick = 0L
        val claims = linkedMapOf<String, Any>()
        override val directory: Path = Path.of(".").toAbsolutePath()
        override val clock = EmulationClock { tick }
        override val ports = object : Ports {
            override fun <T : Any> register(owner: String, name: String, type: Class<T>, port: T) {
                check(claims.putIfAbsent(name, port) == null)
            }
            override fun <T : Any> find(name: String, type: Class<T>): T? = claims[name]?.let(type::cast)
            override fun removeOwner(owner: String) = Unit
        }
        override val events = object : EventChannel {
            override fun publish(event: ComponentEvent) = Unit
            override fun subscribe(listener: (ComponentEvent) -> Unit) = AutoCloseable {}
        }
        override fun dataPath(relative: String): Path = directory.resolve(relative)
        override fun readData(relative: String): Map<String, Any?> = data
    }

    @Test
    fun dwc3V320aGlobalRegistersGhwparamsCoreSoftResetAndReadOnlyPhyReadback() {
        val statusData = mapOf("schema" to 1, "profile" to StatusA200Input.PROFILE, "value" to 1L)
        val ctx = TestContext(statusData)
        val factory = SystemControlFactory()
        val cfg = factory.descriptor.settings.associate { it.key to it.default } + mapOf(
            "profile" to UsbDwc3Controller.PROFILE,
            "statusA200InputFile" to "status-a200.json",
            "usbVbusPresent" to true,
        )
        val comp = factory.create(ctx, cfg) as StatefulComponent
        comp.start()

        val dwc3 = assertNotNull(ctx.ports.find(UsbDwc3Controller.DWC3_PORT, MmioDevice::class.java))
        val phy = assertNotNull(ctx.ports.find(UsbDwc3Controller.PHY_PORT, MmioDevice::class.java))

        // 1. DWC3 v3.20a revision ID
        assertEquals(0x5533320AL, dwc3.read(UsbDwc3Controller.OFF_GSNPSID, 4))

        // 2. Global AXI/threshold/control registers retain Linux 6.6 writes
        dwc3.write(UsbDwc3Controller.OFF_GSBUSCFG0, 4, 0x0000_000EL)
        dwc3.write(UsbDwc3Controller.OFF_GSBUSCFG1, 4, 0x0000_0300L)
        dwc3.write(UsbDwc3Controller.OFF_GTXTHRCFG, 4, 0x2310_0000L)
        dwc3.write(UsbDwc3Controller.OFF_GRXTHRCFG, 4, 0x2310_0000L)
        dwc3.write(UsbDwc3Controller.OFF_GUCTL1, 4, 0x0000_0400L)
        dwc3.write(UsbDwc3Controller.OFF_GUCTL, 4, 0x0000_8000L)
        dwc3.write(UsbDwc3Controller.OFF_GFLADJ, 4, 0x0000_0020L)
        assertEquals(0x0000_000EL, dwc3.read(UsbDwc3Controller.OFF_GSBUSCFG0, 4))
        assertEquals(0x0000_0300L, dwc3.read(UsbDwc3Controller.OFF_GSBUSCFG1, 4))
        assertEquals(0x2310_0000L, dwc3.read(UsbDwc3Controller.OFF_GTXTHRCFG, 4))
        assertEquals(0x2310_0000L, dwc3.read(UsbDwc3Controller.OFF_GRXTHRCFG, 4))
        assertEquals(0x0000_0400L, dwc3.read(UsbDwc3Controller.OFF_GUCTL1, 4))
        assertEquals(0x0000_8000L, dwc3.read(UsbDwc3Controller.OFF_GUCTL, 4))
        assertEquals(0x0000_0020L, dwc3.read(UsbDwc3Controller.OFF_GFLADJ, 4))

        // 3. RO GHWPARAMS1..8 (GHWPARAMS7 reports >= 4 KiB RAM1/RAM2 depth)
        val hw7 = dwc3.read(UsbDwc3Controller.OFF_GHWPARAMS7, 4)
        assertTrue((hw7 and 0xFFFFL) >= 512L, "GHWPARAMS7 RAM1 depth must report >= 4 KiB")
        assertTrue(((hw7 ushr 16) and 0xFFFFL) >= 512L, "GHWPARAMS7 RAM2 depth must report >= 4 KiB")
        for (off in listOf(
            UsbDwc3Controller.OFF_GHWPARAMS0, UsbDwc3Controller.OFF_GHWPARAMS1,
            UsbDwc3Controller.OFF_GHWPARAMS2, UsbDwc3Controller.OFF_GHWPARAMS3,
            UsbDwc3Controller.OFF_GHWPARAMS4, UsbDwc3Controller.OFF_GHWPARAMS5,
            UsbDwc3Controller.OFF_GHWPARAMS6, UsbDwc3Controller.OFF_GHWPARAMS7,
            UsbDwc3Controller.OFF_GHWPARAMS8,
        )) {
            dwc3.read(off, 4)
            assertFails("GHWPARAMS +0x${off.toString(16)} must be read-only") { dwc3.write(off, 4, 1L) }
        }

        // 4. GSTS.CURMOD reflects GCTL[13:12] host/device mode, and GCTL.CORESOFTRESET (BIT 11) self-clears + resets device regs
        dwc3.write(UsbDwc3Controller.OFF_DCFG, 4, 0x0012_3456L)
        dwc3.write(UsbDwc3Controller.OFF_GCTL, 4, (1L shl 12) or UsbDwc3Controller.GCTL_CORESOFTRESET)
        assertEquals(0L, dwc3.read(UsbDwc3Controller.OFF_GCTL, 4) and UsbDwc3Controller.GCTL_CORESOFTRESET)
        assertEquals(0L, dwc3.read(UsbDwc3Controller.OFF_DCFG, 4), "GCTL.CORESOFTRESET must reset device regs")
        assertEquals(1L, dwc3.read(UsbDwc3Controller.OFF_GSTS, 4) and 3L, "GSTS.CURMOD must reflect Host mode")

        // 5. USB3 PHY 0xFFB23800 rising-edge BIT(16) strobe writes indirect reg, 0xFFB23C00 is read-only
        val w = (7L shl 8) or 0xB9L
        phy.write(UsbDwc3Controller.PHY_OFF_CTRL, 4, w)
        phy.write(UsbDwc3Controller.PHY_OFF_CTRL, 4, w or UsbDwc3Controller.PHY_WRITE_STROBE_BIT)
        phy.write(UsbDwc3Controller.PHY_OFF_CTRL, 4, w)
        assertEquals(0xB9L, phy.read(UsbDwc3Controller.PHY_OFF_READBACK, 4))
        assertFails { phy.write(UsbDwc3Controller.PHY_OFF_READBACK, 4, 0x11L) }

        // 6. Snapshot round-trip preserves all extended DWC3 global registers
        val snap = comp.saveSnapshot()
        val comp2 = factory.create(TestContext(statusData), cfg) as StatefulComponent
        comp2.start()
        comp2.restoreSnapshot(snap)
        assertEquals(comp.state(), comp2.state())
    }
}
