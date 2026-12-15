package com.github.nyabanban.fuji.emulator.components.dma

import com.github.nyabanban.fuji.emulator.api.*
import org.junit.jupiter.api.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Path
import kotlin.test.*

/**
 * Real-silicon parity verification for SPX4 full-duplex audio DMA:
 * - HDMAC4 (`0xFFFE4000`, GIC 211 / SPI 179, DMAMUX `0xFFF4A508` req 28) cyclic LLI capture period IRQs.
 * - HDMAC7 (`0xFFFE7000`, GIC 214 / SPI 182, DMAMUX `0xFFF4A50C` req 29) cyclic LLI playback period IRQs.
 * - Writing `+0x30` in ISR clears pending IRQ while preserving active BUSY `0x10000` across cyclic LLI wraps.
 */
class FullDuplexAudioHdmac4Test {
    private class Context : ComponentContext {
        var tick = 0L
        val claims = linkedMapOf<String, Any>()
        val irqLog = mutableListOf<Pair<Int, Boolean>>()
        val irqLevels = mutableMapOf<Int, Boolean>()
        var data: Map<String, Any?> = emptyMap()
        override val directory: Path = Path.of("unused-hdmac4-test")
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
    fun cyclicAudioLliPeriodBoundariesAssertGic211And214AndPreserveBusyAcrossIsrAck() {
        val ctx = Context()
        val ram = ByteArray(8192)
        val rwRam = object : DmaMemory {
            override fun check(address: Long, size: Long, write: Boolean) {
                require(address >= 0x200000L && size > 0L && address + size <= 0x202000L)
            }
            override fun read(address: Long, destination: ByteBuffer) {
                destination.put(ram, (address - 0x200000L).toInt(), destination.remaining())
            }
            override fun write(address: Long, source: ByteBuffer) {
                source.get(ram, (address - 0x200000L).toInt(), source.remaining())
            }
        }
        // Two-period circular TX LLI ring @ 0x200800 <-> 0x200820 (64B each, IRQ enabled via +0x28 BIT(12))
        val bb = ByteBuffer.wrap(ram).order(ByteOrder.LITTLE_ENDIAN)
        bb.position(0x800); bb.putInt(63); bb.putInt(0x200000); bb.putInt(0xfff4f004.toInt()); bb.putInt(0x20f00); bb.putInt(0x20f04); bb.putInt(0x200821)
        bb.position(0x820); bb.putInt(63); bb.putInt(0x200040); bb.putInt(0xfff4f004.toInt()); bb.putInt(0x20f00); bb.putInt(0x20f04); bb.putInt(0x200801)
        // Two-period circular RX LLI ring @ 0x200900 <-> 0x200920 (64B each)
        bb.position(0x900); bb.putInt(63); bb.putInt(0xfff4f000.toInt()); bb.putInt(0x200200); bb.putInt(0x20f04); bb.putInt(0x20f00); bb.putInt(0x200921)
        bb.position(0x920); bb.putInt(63); bb.putInt(0xfff4f000.toInt()); bb.putInt(0x200240); bb.putInt(0x20f04); bb.putInt(0x20f00); bb.putInt(0x200901)

        var txBlocks = 0
        val txPeer = object : RangedDmaDestinationPeer {
            private var owner = -1
            override fun destinationRanges() = listOf(AddressWindow("i2s0-tx", 0xfff4f004L, 4L))
            override fun matches(address: Long) = address == 0xfff4f004L
            override fun check(address: Long, size: Long, width: Int, request: Int) { require(address == 0xfff4f004L && request == 29) }
            override fun acceptedAt(): Long? = 0L
            override fun claim(channel: Int, address: Long, size: Long, width: Int, request: Int): Long? { owner = channel; return 0L }
            override fun release(channel: Int) { if (owner == channel) owner = -1 }
            override fun write(channel: Int, address: Long, offset: Long, source: ByteBuffer) { source.position(source.limit()) }
            override fun readBack(channel: Int, address: Long, offset: Long, destination: ByteBuffer) { destination.position(destination.limit()) }
            override fun finish(channel: Int, completedAt: Long, observedAt: Long) { owner = -1; txBlocks++ }
        }
        var rxBlocks = 0
        val rxPeer = object : DmaSourcePeer {
            private var owner = -1
            override fun overlaps(address: Long, size: Long) = address == 0xfff4f000L
            override fun check(address: Long, size: Long) { require(address == 0xfff4f000L && size == 64L) }
            override fun acceptedAt(): Long? = 0L
            override fun claim(channel: Int, address: Long, size: Long): Long? { owner = channel; return 0L }
            override fun release(channel: Int) { if (owner == channel) owner = -1 }
            override fun read(channel: Int, address: Long, destination: ByteBuffer) {
                while (destination.hasRemaining()) destination.put(0x5A)
            }
            override fun consume(channel: Int) { owner = -1; rxBlocks++ }
        }

        ctx.data = mapOf("schema" to 1, "profile" to DestinationRoutes.PROFILE, "ports" to listOf("soc-isp-setup.i2s0-dma-tx"))
        ctx.claims["cpu.memory"] = rwRam
        ctx.claims["soc-isp-setup.i2s0-dma-tx"] = txPeer
        ctx.claims["soc-isp-setup.i2s0-dma-rx"] = rxPeer
        ctx.claims["soc-gic.lines"] = object : InterruptSink {
            override fun setLine(irq: Int, high: Boolean) {
                ctx.irqLevels[irq] = high
                ctx.irqLog += irq to high
            }
        }
        val factory = DmaFactory()
        val cfg = factory.descriptor.settings.associate { it.key to it.default } + mapOf(
            "destinationPeersFile" to "routes.yaml",
            "chainedRingProfile" to DmaFactory.CHAINED_RING_PROFILE,
            "audioRxSourceProfile" to DmaFactory.AUDIO_RX_SOURCE_PROFILE,
            "interruptPort" to "soc-gic.lines",
        )
        val comp = factory.create(ctx, cfg)
        comp.start()
        val dma = ctx.ports.find("soc-dma.registers", MmioDevice::class.java) as ScheduledMmioDevice
        val mux = checkNotNull(ctx.ports.find("soc-dma.mux", MmioDevice::class.java))

        // Arm HDMAC7 (TX req 29, GIC 214) & HDMAC4 (RX req 28, GIC 211) with per-LLI period IRQ enable BIT(1)
        mux.write(3L * 4L, 4, 0x0100_0000L or (29L shl 8))
        listOf(0x10 to 63L, 0x14 to 0x200000L, 0x18 to 0xfff4f004L, 0x1c to 0x20f00L, 0x20 to 0x20f04L, 0x24 to 0x200821L)
            .forEach { (o, v) -> dma.write(7L * 4096L + o, 4, v) }
        dma.write(7L * 4096L + 0x28L, 4, 0x10201013L)

        mux.write(2L * 4L, 4, 0x0001_0000L or 28L)
        listOf(0x10 to 63L, 0x14 to 0xfff4f000L, 0x18 to 0x200200L, 0x1c to 0x20f04L, 0x20 to 0x20f00L, 0x24 to 0x200921L)
            .forEach { (o, v) -> dma.write(4L * 4096L + o, 4, v) }
        dma.write(4L * 4096L + 0x28L, 4, 0x10201013L)

        // Advance across 3 consecutive cyclic LLI period boundaries; verify IRQ 211 & 214 fire on EVERY period!
        for (period in 1..3) {
            val dl = assertNotNull(dma.nextDeadline())
            ctx.tick = dl
            dma.beforeInstruction(dl)
            assertEquals(period, txBlocks)
            assertEquals(period, rxBlocks)
            assertEquals(true, ctx.irqLevels[211], "HDMAC4 cyclic LLI period $period must assert GIC 211")
            assertEquals(true, ctx.irqLevels[214], "HDMAC7 cyclic LLI period $period must assert GIC 214")
            assertTrue((dma.read(4L * 4096L + 0x30L, 4) and 0x20001L) != 0L, "HDMAC4 +0x30 must latch period status")
            assertTrue((dma.read(7L * 4096L + 0x30L, 4) and 0x20001L) != 0L, "HDMAC7 +0x30 must latch period status")

            // ISR clears +0x30 -> deasserts GIC lines while preserving active BUSY BIT(16) = 0x10000!
            dma.write(4L * 4096L + 0x30L, 4, 0x20001L)
            dma.write(7L * 4096L + 0x30L, 4, 0x20001L)
            assertEquals(0x10000L, dma.read(4L * 4096L + 0x30L, 4))
            assertEquals(0x10000L, dma.read(7L * 4096L + 0x30L, 4))
            assertNotNull(dma.nextDeadline(), "Cyclic ring must stay armed after ISR +0x30 ack")
        }

        comp.close()
    }

    @Test
    fun stockFirmwareCyclicAudioLliDoesNotAssertSpuriousIntermediateIrqAndHandlesClearedRxDescriptor() {
        val ctx = Context()
        val ram = ByteArray(8192)
        val rwRam = object : DmaMemory {
            override fun check(address: Long, size: Long, write: Boolean) {
                require(address >= 0x200000L && size > 0L && address + size <= 0x202000L)
            }
            override fun read(address: Long, destination: ByteBuffer) {
                destination.put(ram, (address - 0x200000L).toInt(), destination.remaining())
            }
            override fun write(address: Long, source: ByteBuffer) {
                source.get(ram, (address - 0x200000L).toInt(), source.remaining())
            }
        }
        val bb = ByteBuffer.wrap(ram).order(ByteOrder.LITTLE_ENDIAN)
        // Two-period circular TX LLI ring @ 0x200800 <-> 0x200820
        bb.position(0x800); bb.putInt(63); bb.putInt(0x200000); bb.putInt(0xfff4f004.toInt()); bb.putInt(0x20f00); bb.putInt(0x20f04); bb.putInt(0x200821)
        bb.position(0x820); bb.putInt(63); bb.putInt(0x200040); bb.putInt(0xfff4f004.toInt()); bb.putInt(0x20f00); bb.putInt(0x20f04); bb.putInt(0x200801)
        // Two-period circular RX LLI ring @ 0x200900 <-> 0x200920
        bb.position(0x900); bb.putInt(63); bb.putInt(0xfff4f000.toInt()); bb.putInt(0x200200); bb.putInt(0x20f04); bb.putInt(0x20f00); bb.putInt(0x200921)
        bb.position(0x920); bb.putInt(63); bb.putInt(0xfff4f000.toInt()); bb.putInt(0x200240); bb.putInt(0x20f04); bb.putInt(0x20f00); bb.putInt(0x200901)

        var txBlocks = 0
        val txPeer = object : RangedDmaDestinationPeer {
            private var owner = -1
            override fun destinationRanges() = listOf(AddressWindow("i2s0-tx", 0xfff4f004L, 4L))
            override fun matches(address: Long) = address == 0xfff4f004L
            override fun check(address: Long, size: Long, width: Int, request: Int) { require(address == 0xfff4f004L && request == 29) }
            override fun acceptedAt(): Long? = 0L
            override fun claim(channel: Int, address: Long, size: Long, width: Int, request: Int): Long? { owner = channel; return 0L }
            override fun release(channel: Int) { if (owner == channel) owner = -1 }
            override fun write(channel: Int, address: Long, offset: Long, source: ByteBuffer) { source.position(source.limit()) }
            override fun readBack(channel: Int, address: Long, offset: Long, destination: ByteBuffer) { destination.position(destination.limit()) }
            override fun finish(channel: Int, completedAt: Long, observedAt: Long) { owner = -1; txBlocks++ }
        }
        var rxBlocks = 0
        var rxReleased = 0
        val rxPeer = object : DmaSourcePeer {
            private var owner = -1
            override fun overlaps(address: Long, size: Long) = address == 0xfff4f000L
            override fun check(address: Long, size: Long) {
                require(address == 0xfff4f000L) { "I2S0 DMA RX source address mismatch: 0x${address.toString(16)}" }
                require(size == 64L)
            }
            override fun acceptedAt(): Long? = 0L
            override fun claim(channel: Int, address: Long, size: Long): Long? { check(address, size); owner = channel; return 0L }
            override fun release(channel: Int) { if (owner == channel) owner = -1; rxReleased++ }
            override fun read(channel: Int, address: Long, destination: ByteBuffer) {
                check(address, destination.remaining().toLong())
                while (destination.hasRemaining()) destination.put(0x3C)
            }
            override fun consume(channel: Int) { owner = -1; rxBlocks++ }
        }

        ctx.data = mapOf("schema" to 1, "profile" to DestinationRoutes.PROFILE, "ports" to listOf("soc-isp-setup.i2s0-dma-tx"))
        ctx.claims["cpu.memory"] = rwRam
        ctx.claims["soc-isp-setup.i2s0-dma-tx"] = txPeer
        ctx.claims["soc-isp-setup.i2s0-dma-rx"] = rxPeer
        ctx.claims["soc-gic.lines"] = object : InterruptSink {
            override fun setLine(irq: Int, high: Boolean) {
                ctx.irqLevels[irq] = high
                ctx.irqLog += irq to high
            }
        }
        val factory = DmaFactory()
        val cfg = factory.descriptor.settings.associate { it.key to it.default } + mapOf(
            "destinationPeersFile" to "routes.yaml",
            "chainedRingProfile" to DmaFactory.CHAINED_RING_PROFILE,
            "audioRxSourceProfile" to DmaFactory.AUDIO_RX_SOURCE_PROFILE,
            "interruptPort" to "soc-gic.lines",
        )
        val comp = factory.create(ctx, cfg)
        comp.start()
        val dma = ctx.ports.find("soc-dma.registers", MmioDevice::class.java) as ScheduledMmioDevice
        val mux = checkNotNull(ctx.ports.find("soc-dma.mux", MmioDevice::class.java))

        // Stock GFX100S 2.13 firmware arms both I2S0 TX (HDMAC7) and I2S0 RX (HDMAC4) with 0x10201011
        // (BIT(12)=1 peripheral handshake, BIT(1)=0 no per-LLI-node IRQ, BIT(0)=1 end-of-chain TC IRQ).
        mux.write(3L * 4L, 4, 0x0100_0000L or (29L shl 8))
        listOf(0x10 to 63L, 0x14 to 0x200000L, 0x18 to 0xfff4f004L, 0x1c to 0x20f00L, 0x20 to 0x20f04L, 0x24 to 0x200821L)
            .forEach { (o, v) -> dma.write(7L * 4096L + o, 4, v) }
        dma.write(7L * 4096L + 0x28L, 4, 0x10201011L)

        mux.write(2L * 4L, 4, 0x0001_0000L or 28L)
        listOf(0x10 to 63L, 0x14 to 0xfff4f000L, 0x18 to 0x200200L, 0x1c to 0x20f04L, 0x20 to 0x20f00L, 0x24 to 0x200921L)
            .forEach { (o, v) -> dma.write(4L * 4096L + o, 4, v) }
        dma.write(4L * 4096L + 0x28L, 4, 0x10201011L)

        // Advance across 4 cyclic LLI wraps: both streams run continuously without asserting GIC 211 or 214!
        for (period in 1..4) {
            val dl = assertNotNull(dma.nextDeadline())
            ctx.tick = dl
            dma.beforeInstruction(dl)
            assertEquals(period, txBlocks)
            assertEquals(period, rxBlocks)
            assertNotEquals(true, ctx.irqLevels[211], "Stock FW 0x10201011 must NOT assert GIC 211 on cyclic LLI wrap $period")
            assertNotEquals(true, ctx.irqLevels[214], "Stock FW 0x10201011 must NOT assert GIC 214 on cyclic LLI wrap $period")
            assertEquals(0x10000L, dma.read(4L * 4096L + 0x30L, 4), "HDMAC4 must remain BUSY without pending TC bit")
            assertEquals(0x10000L, dma.read(7L * 4096L + 0x30L, 4), "HDMAC7 must remain BUSY without pending TC bit")
        }

        // Now zero the next linked RX descriptor (simulating teardown while in flight):
        // HDMAC4 must finish cleanly without loading SAR=0x0 or throwing I2S0 DMA RX source address mismatch!
        ram.fill(0, 0x920, 0x938)
        val dl5 = assertNotNull(dma.nextDeadline())
        ctx.tick = dl5
        dma.beforeInstruction(dl5)
        assertEquals(5, rxBlocks)
        assertEquals(true, ctx.irqLevels[211], "Cleared linked RX descriptor must terminate channel cleanly and assert GIC 211")
        assertEquals(1L, dma.read(4L * 4096L + 0x30L, 4), "HDMAC4 must clear BUSY and latch TC=1 on cleared descriptor")
        assertTrue(rxReleased >= 1, "HDMAC4 must release I2S0 RX peer on cleared descriptor termination")

        // Advance one more beat so TX runs alone; RX must remain stopped with zero crashes.
        val dl6 = assertNotNull(dma.nextDeadline())
        ctx.tick = dl6
        dma.beforeInstruction(dl6)
        assertEquals(6, txBlocks)
        assertEquals(5, rxBlocks)

        comp.close()
    }
}
