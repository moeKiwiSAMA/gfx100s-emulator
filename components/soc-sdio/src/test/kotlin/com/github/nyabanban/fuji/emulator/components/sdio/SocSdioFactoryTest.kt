package com.github.nyabanban.fuji.emulator.components.sdio

import com.github.nyabanban.fuji.emulator.api.*
import java.nio.ByteBuffer
import java.nio.file.Path
import kotlin.test.*

class SocSdioFactoryTest {
    private class FakeDmaMemory(size: Int = 65536) : DmaMemory {
        val ram = ByteArray(size)
        override fun check(address: Long, size: Long, write: Boolean) {
            require(address >= 0 && address + size <= ram.size)
        }
        override fun read(address: Long, destination: ByteBuffer) {
            val len = destination.remaining()
            destination.put(ram, address.toInt(), len)
        }
        override fun write(address: Long, source: ByteBuffer) {
            val len = source.remaining()
            source.get(ram, address.toInt(), len)
        }
    }

    private class TestContext : ComponentContext {
        val claims = linkedMapOf<String, Any>()
        override val directory: Path = Path.of(".").toAbsolutePath()
        override val clock = EmulationClock { 0L }
        override val ports = object : Ports {
            override fun <T : Any> register(owner: String, name: String, type: Class<T>, port: T) {
                claims[name] = port
            }
            override fun <T : Any> find(name: String, type: Class<T>): T? =
                claims[name]?.takeIf { type.isInstance(it) }?.let(type::cast)
            override fun removeOwner(owner: String) {}
        }
        override val events = object : EventChannel {
            override fun publish(event: ComponentEvent) {}
            override fun subscribe(listener: (ComponentEvent) -> Unit) = AutoCloseable {}
        }
        override fun dataPath(relative: String): Path = directory.resolve(relative)
    }

    @Test
    fun disabledProfilePublishesNoPortsOrIrqs() {
        val ctx = TestContext()
        val comp = SocSdioFactory().create(ctx, mapOf("profile" to "disabled"))
        assertTrue(comp.additionalMmioPorts().isEmpty())
        assertTrue(comp.interruptRoutes().isEmpty())
        assertNull(ctx.ports.find(SocSdioFactory.MMIO_PORT, MmioDevice::class.java))
        assertNull(ctx.ports.find(SocSdioFactory.BUS_PORT, SdioBusPort::class.java))
        comp.close()
    }

    @Test
    fun pureSdhciControllerRoutesCommandsPioSdmaAdma2AndIrqs224_225() {
        val ctx = TestContext()
        val mem = FakeDmaMemory()
        ctx.claims["cpu.memory"] = mem
        val irqState = mutableMapOf<Int, Boolean>()
        ctx.claims["soc-gic.lines"] = object : InterruptSink {
            override fun setLine(irq: Int, high: Boolean) {
                irqState[irq] = high
            }
        }
        val comp = SocSdioFactory().create(
            ctx,
            mapOf("profile" to SocSdioFactory.PROFILE, "irqEnabled" to true),
        ) as StatefulComponent
        assertEquals(listOf(SocSdioFactory.MMIO_PORT), comp.additionalMmioPorts())
        assertEquals(listOf(InterruptRoute("soc-gic.lines", 224..225)), comp.interruptRoutes())
        comp.start()

        val mmio = ctx.ports.find(SocSdioFactory.MMIO_PORT, MmioDevice::class.java)!!
        val bus = ctx.ports.find(SocSdioFactory.BUS_PORT, SdioBusPort::class.java)!!

        // Enable normal & error interrupt status + signals
        mmio.write(0x34, 2, 0x01FFL)
        mmio.write(0x36, 2, 0x00FFL)
        mmio.write(0x38, 2, 0x01FFL)
        mmio.write(0x3A, 2, 0x00FFL)

        // Internal clock enable -> immediately reads stable
        mmio.write(0x2C, 2, 0x0001L)
        assertEquals(0x0003L, mmio.read(0x2C, 2) and 0x0003L)

        // No card attached -> CMD5 sets ERR_CMD_TIMEOUT and asserts host IRQ 224
        mmio.write(0x08, 4, 0L)
        mmio.write(0x0E, 2, (5L shl 8) or 0x02L)
        assertEquals(1L, mmio.read(0x32, 2) and 1L)
        assertEquals(true, irqState[224])
        mmio.write(0x32, 2, 1L)
        assertEquals(false, irqState[224])

        // Attach generic chip-agnostic mock SDIO card
        var receivedWrite: ByteArray? = null
        var cardIrq = false
        val mockCard = object : SdioCardPort {
            override fun reset() {}
            override fun isCardInterruptAsserted(): Boolean = cardIrq
            override fun executeCommand(cmdIndex: Int, argument: Long, blockSize: Int, blockCount: Int): SdioCommandResult =
                when (cmdIndex) {
                    5 -> SdioCommandResult(intArrayOf(0xB0FF8000L.toInt(), 0, 0, 0), accepted = true)
                    53 -> {
                        val write = ((argument ushr 31) and 1L) != 0L
                        if (write) {
                            SdioCommandResult(intArrayOf(0x1000, 0, 0, 0), accepted = true, expectDataInBytes = 8)
                        } else {
                            SdioCommandResult(
                                intArrayOf(0x1000, 0, 0, 0),
                                accepted = true,
                                dataOut = byteArrayOf(0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88.toByte()),
                            )
                        }
                    }
                    else -> SdioCommandResult(intArrayOf(0x1042, 0, 0, 0), accepted = true)
                }

            override fun writeTransferData(cmdIndex: Int, argument: Long, data: ByteArray): SdioCommandResult {
                receivedWrite = data.copyOf()
                return SdioCommandResult(intArrayOf(0x1000, 0, 0, 0), accepted = true)
            }
        }
        bus.attachCard(mockCard)
        assertEquals(true, (mmio.read(0x24, 4) and (1L shl 16)) != 0L)

        // 1. CMD5 returns OCR
        mmio.write(0x0E, 2, (5L shl 8) or 0x02L)
        assertEquals(0xB0FF8000L, mmio.read(0x10, 4))
        assertEquals(true, irqState[224])
        mmio.write(0x30, 2, 0x0001L)

        // 2. CMD53 SDMA Read -> writes 8 bytes to guest RAM 0x1000
        mmio.write(0x00, 4, 0x1000L) // SDMA_SYS_ADDR
        mmio.write(0x04, 2, 8L)      // BLOCK_SIZE
        mmio.write(0x06, 2, 1L)      // BLOCK_COUNT
        mmio.write(0x08, 4, (1L shl 28) or 8L) // F1 byte read 8B
        mmio.write(0x0C, 2, 0x0011L) // DMA_EN | READ
        mmio.write(0x0E, 2, (53L shl 8) or 0x22L) // CMD53 DATA_PRESENT
        assertEquals(0x11, mem.ram[0x1000].toInt() and 0xff)
        assertEquals(0x88, mem.ram[0x1007].toInt() and 0xff)
        assertEquals(0x0003L, mmio.read(0x30, 2) and 0x0003L)
        mmio.write(0x30, 2, 0x0003L)

        // 3. CMD53 32-bit ADMA2 Write -> scatter/gather from RAM 0x2000 (4B) + 0x2100 (4B)
        byteArrayOf(0xA1.toByte(), 0xA2.toByte(), 0xA3.toByte(), 0xA4.toByte()).copyInto(mem.ram, 0x2000)
        byteArrayOf(0xB1.toByte(), 0xB2.toByte(), 0xB3.toByte(), 0xB4.toByte()).copyInto(mem.ram, 0x2100)
        val desc = ByteBuffer.wrap(mem.ram, 0x3000, 16).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        desc.putShort(0x0021) // VALID | TRAN
        desc.putShort(4)
        desc.putInt(0x2000)
        desc.putShort(0x0023) // VALID | END | TRAN
        desc.putShort(4)
        desc.putInt(0x2100)
        mmio.write(0x28, 1, 0x10L) // HOST_CONTROL_1 DMA_SELECT=10 (32-bit ADMA2)
        mmio.write(0x58, 4, 0x3000L) // ADMA_SYS_ADDR_LO
        mmio.write(0x08, 4, (1L shl 31) or (1L shl 28) or 8L) // F1 write 8B
        mmio.write(0x0C, 2, 0x0001L) // DMA_EN | WRITE
        mmio.write(0x0E, 2, (53L shl 8) or 0x22L)
        assertContentEquals(
            byteArrayOf(0xA1.toByte(), 0xA2.toByte(), 0xA3.toByte(), 0xA4.toByte(), 0xB1.toByte(), 0xB2.toByte(), 0xB3.toByte(), 0xB4.toByte()),
            receivedWrite,
        )
        mmio.write(0x30, 2, 0x0003L)

        // 4. Card interrupt asserts GIC 225 and bit 8 of Normal Int Status
        cardIrq = true
        bus.setCardInterrupt(true)
        assertEquals(true, irqState[225])
        assertEquals(SocSdioFactory.INT_CARD_INT.toLong(), mmio.read(0x30, 2) and SocSdioFactory.INT_CARD_INT.toLong())
        cardIrq = false
        bus.setCardInterrupt(false)
        assertEquals(false, irqState[225])

        // 5. Async background-thread setCardInterrupt defers GIC mutation safely to owner beforeInstruction()
        var gicCallerThread: Thread? = null
        val ownerThread = Thread.currentThread()
        val strictCtx = TestContext()
        strictCtx.claims["cpu.memory"] = mem
        val strictIrqState = mutableMapOf<Int, Boolean>()
        strictCtx.claims["soc-gic.lines"] = object : InterruptSink {
            override fun setLine(irq: Int, high: Boolean) {
                gicCallerThread = Thread.currentThread()
                strictIrqState[irq] = high
            }
        }
        val strictComp = SocSdioFactory().create(
            strictCtx,
            mapOf("profile" to SocSdioFactory.PROFILE, "irqEnabled" to true),
        ) as StatefulComponent
        strictComp.start()
        val strictMmio = strictCtx.ports.find(SocSdioFactory.MMIO_PORT, MmioDevice::class.java) as TickAwareMmioDevice
        val strictBus = strictCtx.ports.find(SocSdioFactory.BUS_PORT, SdioBusPort::class.java)!!
        strictMmio.write(0x34, 2, 0x01FFL)
        strictMmio.write(0x38, 2, 0x01FFL)
        strictIrqState[225] = false
        gicCallerThread = null

        val bg = Thread {
            strictBus.setCardInterrupt(true)
        }
        bg.start()
        bg.join()
        // Off-owner thread must NOT touch GIC directly; instead schedules immediate tick 0 / now+1 wakeup
        assertNull(gicCallerThread)
        assertEquals(0L, strictMmio.nextInterestedTick())
        assertNull(strictMmio.nextDeadline())
        assertEquals(3_387_718_713L, strictMmio.nextDeadline(3_387_718_712L))
        strictMmio.beforeInstruction(3_387_718_713L)
        assertSame(ownerThread, gicCallerThread)
        assertEquals(true, strictIrqState[225])
        assertEquals(Long.MAX_VALUE, strictMmio.nextInterestedTick())
        assertNull(strictMmio.nextDeadline(3_387_718_713L))
        strictComp.close()

        // 6. Socionext F_SDH30 vendor register bank (+0x100..+0x1FF / 0xFFFCC100..0xFFFCC1FF)
        assertEquals(0L, mmio.read(0x100, 2))
        // Stock GFX100S 2.13 section4 0x011f5d08..0x011f5d1c RMWs u16 drive strength bits [2:0] = 0x7 at +0x100
        val prevPadCtrl = mmio.read(0x100, 2)
        mmio.write(0x100, 2, (prevPadCtrl and 0xfff8L) or 0x0007L)
        assertEquals(0x0007L, mmio.read(0x100, 2))
        assertEquals(7, comp.state()["vendorIoCtrl100"])
        // Vendor UHS status window +0x10C..+0x10F stays read-only 0 (not busy)
        mmio.write(0x10C, 4, 0xFFFF_FFFFL)
        assertEquals(0L, mmio.read(0x10C, 4))

        // 7. Snapshot round-trip (including vendor register bank + legacy snapshot compatibility)
        val snap = comp.saveSnapshot()
        val ctx2 = TestContext()
        ctx2.claims["soc-gic.lines"] = ctx.claims["soc-gic.lines"]!!
        val comp2 = SocSdioFactory().create(ctx2, mapOf("profile" to SocSdioFactory.PROFILE, "irqEnabled" to true)) as StatefulComponent
        comp2.start()
        comp2.restoreSnapshot(snap)
        val mmio2 = ctx2.ports.find(SocSdioFactory.MMIO_PORT, MmioDevice::class.java)!!
        assertEquals(0x0007L, mmio2.read(0x100, 2))
        assertEquals(7, comp2.state()["vendorIoCtrl100"])
        assertEquals(comp.state()["commandCount"], comp2.state()["commandCount"])
        assertEquals(comp.state()["dmaBytesTransferred"], comp2.state()["dmaBytesTransferred"])

        // Legacy snapshot without vendorRegsBase64 zeroes vendor bank cleanly
        val legacySnap = snap.filterKeys { it != "vendorRegsBase64" }
        comp2.restoreSnapshot(legacySnap)
        assertEquals(0L, mmio2.read(0x100, 2))
        assertEquals(0, comp2.state()["vendorIoCtrl100"])
        comp.close()
        comp2.close()
    }

    @Test
    fun realSiliconSwResetClockGateAndDualIrqRouting() {
        val ctx = TestContext()
        val irqState = mutableMapOf<Int, Boolean>()
        ctx.claims["soc-gic.lines"] = object : InterruptSink {
            override fun setLine(irq: Int, high: Boolean) {
                irqState[irq] = high
            }
        }
        val comp = SocSdioFactory().create(
            ctx,
            mapOf("profile" to SocSdioFactory.PROFILE, "irqEnabled" to true),
        ) as StatefulComponent
        comp.start()

        val mmio = ctx.ports.find(SocSdioFactory.MMIO_PORT, MmioDevice::class.java)!!
        val bus = ctx.ports.find(SocSdioFactory.BUS_PORT, SdioBusPort::class.java)!!

        // (a) F_SDH30 SW_RST_ALL (+0x2F bit 0) requires Internal Clock Enable (+0x2C bit 0)
        mmio.write(0x28, 1, 0x06L) // hostControl1 non-zero
        mmio.write(0x04, 2, 0x0200L) // blockSizeReg non-zero
        assertEquals(0L, mmio.read(0x2C, 2) and 0x0001L)

        // Writing SW_RST_ALL while internal clock is off latches +0x2F and does NOT reset yet
        mmio.write(0x2F, 1, 0x01L)
        assertEquals(0x01L, mmio.read(0x2F, 1))
        assertEquals(1, comp.state()["pendingSwReset"])
        assertEquals(0x06L, mmio.read(0x28, 1))
        assertEquals(0x0200L, mmio.read(0x04, 2))

        // Snapshot round-trip preserves pendingSwReset; legacy snapshot defaults to 0
        val pendingSnap = comp.saveSnapshot()
        val ctxSnap = TestContext()
        ctxSnap.claims["soc-gic.lines"] = ctx.claims["soc-gic.lines"]!!
        val compSnap = SocSdioFactory().create(ctxSnap, mapOf("profile" to SocSdioFactory.PROFILE, "irqEnabled" to true)) as StatefulComponent
        compSnap.start()
        compSnap.restoreSnapshot(pendingSnap)
        val mmioSnap = ctxSnap.ports.find(SocSdioFactory.MMIO_PORT, MmioDevice::class.java)!!
        assertEquals(0x01L, mmioSnap.read(0x2F, 1))
        assertEquals(1, compSnap.state()["pendingSwReset"])
        compSnap.restoreSnapshot(pendingSnap.filterKeys { it != "pendingSwReset" })
        assertEquals(0L, mmioSnap.read(0x2F, 1))
        assertEquals(0, compSnap.state()["pendingSwReset"])
        compSnap.close()

        // Enabling Internal Clock (+0x2C bit 0) triggers deferred SW_RST_ALL and self-clears +0x2F
        mmio.write(0x2C, 2, 0x0001L)
        assertEquals(0x00L, mmio.read(0x2F, 1))
        assertEquals(0, comp.state()["pendingSwReset"])
        assertEquals(0x00L, mmio.read(0x28, 1))
        assertEquals(0x0000L, mmio.read(0x04, 2))

        // With internal clock already enabled, SW_RST_ALL executes immediately and self-clears
        mmio.write(0x2C, 2, 0x0001L)
        mmio.write(0x28, 1, 0x04L)
        mmio.write(0x2F, 1, 0x01L)
        assertEquals(0x00L, mmio.read(0x2F, 1))
        assertEquals(0x00L, mmio.read(0x28, 1))

        // (b) CARD_INT with INT_SIG bit 8 enabled asserts BOTH GIC 224 (HOST) and GIC 225 (CARD)
        mmio.write(0x34, 2, SocSdioFactory.INT_CARD_INT.toLong())
        mmio.write(0x38, 2, SocSdioFactory.INT_CARD_INT.toLong())
        assertEquals(false, irqState[SocSdioFactory.HOST_GIC_IRQ])
        assertEquals(false, irqState[SocSdioFactory.CARD_GIC_IRQ])

        bus.setCardInterrupt(true)
        assertEquals(true, irqState[SocSdioFactory.HOST_GIC_IRQ])
        assertEquals(true, irqState[SocSdioFactory.CARD_GIC_IRQ])

        // Clearing INT_SIG bit 8 de-asserts both GIC 224 and GIC 225 when Async Int is off
        mmio.write(0x38, 2, 0x0000L)
        assertEquals(false, irqState[SocSdioFactory.HOST_GIC_IRQ])
        assertEquals(false, irqState[SocSdioFactory.CARD_GIC_IRQ])

        // Byte write +0x30 (low byte W1C) must preserve upper byte bit 8 (CardInt) and other status bits
        mmio.write(0x34, 2, (SocSdioFactory.INT_CMD_COMPLETE or SocSdioFactory.INT_CARD_INT).toLong())
        mmio.write(0x38, 2, SocSdioFactory.INT_CARD_INT.toLong())
        bus.setCardInterrupt(true)
        assertEquals(SocSdioFactory.INT_CARD_INT.toLong(), mmio.read(0x30, 2) and SocSdioFactory.INT_CARD_INT.toLong())
        mmio.write(0x30, 1, SocSdioFactory.INT_CMD_COMPLETE.toLong())
        assertEquals(SocSdioFactory.INT_CARD_INT.toLong(), mmio.read(0x30, 2) and SocSdioFactory.INT_CARD_INT.toLong())
        mmio.write(0x38, 2, 0x0000L)

        // (c) HOST_CTRL2 bit 14 (0x4000, Async Int) asserts GIC 225 on DAT1 even with INT_SIG bit 8 cleared
        mmio.write(0x34, 2, 0x0000L)
        mmio.write(0x3E, 2, 0x4000L)
        assertEquals(false, irqState[SocSdioFactory.HOST_GIC_IRQ])
        assertEquals(true, irqState[SocSdioFactory.CARD_GIC_IRQ])

        // Clearing HOST_CTRL2 bit 14 de-asserts GIC 225 cleanly
        mmio.write(0x3E, 2, 0x0000L)
        assertEquals(false, irqState[SocSdioFactory.HOST_GIC_IRQ])
        assertEquals(false, irqState[SocSdioFactory.CARD_GIC_IRQ])

        bus.setCardInterrupt(false)
        comp.close()
    }

    @Test
    fun cmd7BusyCheckCompletesXferDoneAndMultiBlockPioSignalsEveryBlock() {
        val ctx = TestContext()
        val irqState = mutableMapOf<Int, Boolean>()
        ctx.claims["soc-gic.lines"] = object : InterruptSink {
            override fun setLine(irq: Int, high: Boolean) {
                irqState[irq] = high
            }
        }
        val comp = SocSdioFactory().create(
            ctx,
            mapOf("profile" to SocSdioFactory.PROFILE, "irqEnabled" to true),
        ) as StatefulComponent
        comp.start()

        val mmio = ctx.ports.find(SocSdioFactory.MMIO_PORT, MmioDevice::class.java)!!
        val bus = ctx.ports.find(SocSdioFactory.BUS_PORT, SdioBusPort::class.java)!!
        var writtenBlock: ByteArray? = null
        val card = object : SdioCardPort {
            override fun reset() {}
            override fun isCardInterruptAsserted(): Boolean = false
            override fun executeCommand(cmdIndex: Int, argument: Long, blockSize: Int, blockCount: Int): SdioCommandResult =
                when (cmdIndex) {
                    7 -> SdioCommandResult(intArrayOf(0x00001E00, 0, 0, 0), accepted = true)
                    53 -> if (((argument ushr 31) and 1L) != 0L) {
                        SdioCommandResult(intArrayOf(0x1000, 0, 0, 0), accepted = true, expectDataInBytes = blockSize * blockCount)
                    } else {
                        SdioCommandResult(
                            intArrayOf(0x1000, 0, 0, 0),
                            accepted = true,
                            dataOut = ByteArray(blockSize * blockCount) { i -> (0x30 + i).toByte() },
                        )
                    }
                    else -> SdioCommandResult(intArrayOf(0, 0, 0, 0), accepted = true)
                }

            override fun writeTransferData(cmdIndex: Int, argument: Long, data: ByteArray): SdioCommandResult {
                writtenBlock = data.copyOf()
                return SdioCommandResult(intArrayOf(0x1000, 0, 0, 0), accepted = true)
            }
        }
        bus.attachCard(card)

        mmio.write(0x34, 2, 0x00FFL) // INT_EN: CMD_DONE | XFER_DONE | BUF_W_RDY | BUF_R_RDY
        // CMD7 with RESP_SHORT_BUSY (0x03), no data present -> must assert BOTH CMD_COMPLETE and XFER_COMPLETE!
        mmio.write(0x08, 4, 0x0001_0000L)
        mmio.write(0x0E, 2, (7L shl 8) or 0x1BL)
        assertEquals(0x0003L, mmio.read(0x30, 2) and 0x0003L)
        mmio.write(0x30, 2, 0x0003L)

        // Multi-block PIO Read (2 blocks x 8 bytes, no DMA): BUF_R_RDY must re-arm for block 2, then XFER_COMPLETE.
        mmio.write(0x04, 2, 8L)
        mmio.write(0x06, 2, 2L)
        mmio.write(0x08, 4, (1L shl 28) or (1L shl 27) or 2L)
        mmio.write(0x0C, 2, 0x0032L) // MULTI | BLK_CNT_EN | READ (DMA off)
        mmio.write(0x0E, 2, (53L shl 8) or 0x3AL)
        assertEquals(SocSdioFactory.INT_BUF_READ_READY.toLong(), mmio.read(0x30, 2) and SocSdioFactory.INT_BUF_READ_READY.toLong())
        mmio.write(0x30, 2, (SocSdioFactory.INT_CMD_COMPLETE or SocSdioFactory.INT_BUF_READ_READY).toLong())
        assertEquals(0x33323130L, mmio.read(0x20, 4))
        assertEquals(0L, mmio.read(0x30, 2) and SocSdioFactory.INT_BUF_READ_READY.toLong())
        assertEquals(0x37363534L, mmio.read(0x20, 4))
        // After block 0 completes, block 1 must signal BUF_READ_READY immediately (not XFER_COMPLETE yet).
        assertEquals(SocSdioFactory.INT_BUF_READ_READY.toLong(), mmio.read(0x30, 2) and SocSdioFactory.INT_BUF_READ_READY.toLong())
        assertEquals(0L, mmio.read(0x30, 2) and SocSdioFactory.INT_XFER_COMPLETE.toLong())
        mmio.write(0x30, 2, SocSdioFactory.INT_BUF_READ_READY.toLong())
        assertEquals(0x3B3A3938L, mmio.read(0x20, 4))
        assertEquals(0x3F3E3D3CL, mmio.read(0x20, 4))
        assertEquals(SocSdioFactory.INT_XFER_COMPLETE.toLong(), mmio.read(0x30, 2) and SocSdioFactory.INT_XFER_COMPLETE.toLong())
        mmio.write(0x30, 2, SocSdioFactory.INT_XFER_COMPLETE.toLong())

        // Multi-block PIO Write (2 blocks x 8 bytes, no DMA): BUF_W_RDY re-arms for block 2, then XFER_COMPLETE.
        mmio.write(0x04, 2, 8L)
        mmio.write(0x06, 2, 2L)
        mmio.write(0x08, 4, (1L shl 31) or (1L shl 28) or (1L shl 27) or 2L)
        mmio.write(0x0C, 2, 0x0022L) // MULTI | BLK_CNT_EN | WRITE (DMA off)
        mmio.write(0x0E, 2, (53L shl 8) or 0x3AL)
        assertEquals(SocSdioFactory.INT_BUF_WRITE_READY.toLong(), mmio.read(0x30, 2) and SocSdioFactory.INT_BUF_WRITE_READY.toLong())
        mmio.write(0x30, 2, (SocSdioFactory.INT_CMD_COMPLETE or SocSdioFactory.INT_BUF_WRITE_READY).toLong())
        mmio.write(0x20, 4, 0x04030201L)
        mmio.write(0x20, 4, 0x08070605L)
        assertEquals(SocSdioFactory.INT_BUF_WRITE_READY.toLong(), mmio.read(0x30, 2) and SocSdioFactory.INT_BUF_WRITE_READY.toLong())
        assertNull(writtenBlock)
        mmio.write(0x30, 2, SocSdioFactory.INT_BUF_WRITE_READY.toLong())
        mmio.write(0x20, 4, 0x0C0B0A09L)
        mmio.write(0x20, 4, 0x100F0E0DL)
        assertEquals(SocSdioFactory.INT_XFER_COMPLETE.toLong(), mmio.read(0x30, 2) and SocSdioFactory.INT_XFER_COMPLETE.toLong())
        val written = requireNotNull(writtenBlock)
        assertEquals(16, written.size)
        assertEquals(0x01, written[0].toInt() and 0xff)
        assertEquals(0x10, written[15].toInt() and 0xff)
        assertEquals(0x65E8C3B0L, mmio.read(0x40, 4), "SDIO CAPS0 must match real silicon 0x65E8C3B0")

        comp.close()
    }
}
