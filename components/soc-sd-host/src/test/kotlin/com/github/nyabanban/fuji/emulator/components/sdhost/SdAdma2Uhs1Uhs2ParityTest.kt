package com.github.nyabanban.fuji.emulator.components.sdhost

import com.github.nyabanban.fuji.emulator.api.*
import org.junit.jupiter.api.Test
import java.lang.foreign.Arena
import java.lang.foreign.MemorySegment
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Path
import kotlin.test.*

/**
 * Real-silicon parity verification for GFX100S SD1/SD2 (`soc-sd-host` UHS v9):
 * - CAPS0 (`+0x40 = 0x65E8C3B0` incl. ADMA2 `BIT(19)`), CAPS1 (`+0x44`), ADMA_ERR (`+0x54`),
 *   ADMA_SYS_ADDR (`+0x58/+0x5C`), HOST_VERSION (`+0xFE = 0x1002`).
 * - Fast zero-copy 32-bit ADMA2 scatter/gather (`hostControl[4:3] == 2`, TRAN/LINK/NOP/INT/END,
 *   `len == 0 -> 64 KiB` descriptor) over `DirectGuestRamPort` for both read & write.
 * - 33-bit PA[32] latches `0xFFF4A88C` (`uhs2_dma_hi0`) & `0xFFF4A890` (`uhs2_dma_hi1`).
 * - UHS-I 1.8V (`ACMD41 S18R+XPC -> S18A=1`, `CMD11`, `HOST_CTRL2 BIT(3)` -> `+0x114[18]`,
 *   `CMD19` 64-byte tuning block clearing `BIT(6)` & setting `BIT(7) TUNED_CLK`).
 * - `CMD6` Group 4 Power Limit Function 4 (2.88W -> `sw[7]` & `sel[g4]=4`).
 * - UHS-II Bank B `PHY+0x308` (`N_FCU`): symmetric `min(host, card)` vs asymmetric `host > card` -> `ue=0x20000`.
 */
class SdAdma2Uhs1Uhs2ParityTest {
    private fun uhsV9Input(capacityBytes: Long = 64L * 1024 * 1024 * 1024): Map<String, Any?> {
        val bytes = ByteArray(15) { (it * 19 + 5).toByte() }
        var crc = 0
        for (b in bytes) for (i in 7 downTo 0) {
            val feedback = (b.toInt() ushr i and 1) xor (crc ushr 6 and 1)
            crc = crc shl 1 and 127
            if (feedback != 0) crc = crc xor 9
        }
        val cid = (bytes + ((crc shl 1) or 1).toByte()).joinToString("") { "%02x".format(it.toInt() and 255) }
        val vendorRow = SdTransactionHost.vendorPhyFields.associateWith { 0L }
        val uhsRow = SdTransactionHost.uhsPhyFields.associateWith { 0L }
        val card0 = mapOf(
            "basis" to "SYNTHETIC", "capacityBytes" to capacityBytes,
            "highCapacity" to true, "readOnly" to false, "rca" to 0x1234, "cidHex" to cid,
            "ocrVoltageWindow" to 0xff8000L, "supportsHighSpeed" to true,
        )
        return mapOf(
            "schema" to 1, "profile" to SdHostFactory.UHS_PHY_PROFILE,
            "commandTicks" to 2, "blockTicks" to 3, "resetTicks" to 2,
            "addressHighBits" to mapOf("0" to 0L, "1" to 0L),
            "vendorPhyWords" to mapOf("0" to vendorRow, "1" to vendorRow),
            "uhsPhyWords" to mapOf("0" to uhsRow, "1" to uhsRow),
            "legacy" to mapOf(
                "schema" to 1, "profile" to SdHostFactory.PHY_PROFILE,
                "initialRegisters" to (0..1).associate { it.toString() to SdControlHost.fields.associateWith { 0L } },
                "clocks" to (0..3).associate { SdClockHost.key(it) to mapOf("initialWord" to 5, "bit1Samples" to listOf(0, 1)) },
                "initWords" to (0..1).associate { it.toString() to SdInitHost.fields.associateWith { name -> if (name == "host4028") 0x0f00L else 0L } },
            ),
            "cards" to mapOf("0" to card0, "1" to card0),
        )
    }

    private class SparseMedia(val capacity: Long = 64L * 1024 * 1024 * 1024) : CheckedBlockStoragePort {
        val window = ByteArray(256 * 1024) { ((it * 31 + 11) and 0xFF).toByte() }
        override fun size(slot: Int): Long? = if (slot in 1..2) capacity else null
        override fun readOnly(slot: Int): Boolean = false
        override fun checkAccess(slot: Int, offset: Long, length: Long, write: Boolean) {
            require(slot in 1..2 && offset >= 0 && length >= 0 && offset <= capacity - length)
        }
        override fun read(slot: Int, offset: Long, target: ByteBuffer): Int {
            val n = target.remaining()
            checkAccess(slot, offset, n.toLong(), false)
            target.put(window, offset.toInt(), n)
            return n
        }
        override fun write(slot: Int, offset: Long, source: ByteBuffer): Int {
            val n = source.remaining()
            checkAccess(slot, offset, n.toLong(), true)
            source.get(window, offset.toInt(), n)
            return n
        }
    }

    private class DirectDualBankRam(private val arena: Arena) : DirectGuestRamPort {
        val lowSeg: MemorySegment = arena.allocate(512 * 1024L, 8L)
        val highSeg: MemorySegment = arena.allocate(512 * 1024L, 8L)
        var directWriteNotifies = 0
        val highWriteAddresses = mutableListOf<Long>()

        private fun segFor(addr: Long): Pair<MemorySegment, Long> =
            if (addr >= 0x1_0000_0000L) highSeg to (addr - 0x1_0000_0000L) else lowSeg to addr

        override fun check(address: Long, size: Long, write: Boolean) {
            val (seg, off) = segFor(address)
            require(off >= 0 && size >= 0 && off + size <= seg.byteSize())
        }
        override fun read(address: Long, destination: ByteBuffer) {
            val n = destination.remaining()
            val (seg, off) = segFor(address)
            destination.put(seg.asSlice(off, n.toLong()).asByteBuffer())
        }
        override fun write(address: Long, source: ByteBuffer) {
            val n = source.remaining()
            val (seg, off) = segFor(address)
            seg.asSlice(off, n.toLong()).asByteBuffer().put(source)
        }
        override fun sliceDirect(address: Long, size: Long, write: Boolean): MemorySegment? {
            val (seg, off) = segFor(address)
            if (off < 0 || size < 0 || off + size > seg.byteSize()) return null
            return seg.asSlice(off, size)
        }
        override fun notifyDirectWrite(address: Long, size: Long) {
            directWriteNotifies++
            if (address >= 0x1_0000_0000L) highWriteAddresses += address
        }
    }

    private class Context(val data: Map<String, Any?>) : ComponentContext {
        var tick = 0L
        val entries = mutableMapOf<String, Any>()
        override val directory = Path.of("unused-sd-adma2")
        override val clock = EmulationClock { tick }
        override val ports = object : Ports {
            override fun <T : Any> register(owner: String, name: String, type: Class<T>, port: T) {
                check(entries.putIfAbsent(name, port) == null)
            }
            override fun <T : Any> find(name: String, type: Class<T>): T? = entries[name]?.let(type::cast)
            override fun removeOwner(owner: String) = Unit
        }
        override val events = object : EventChannel {
            override fun publish(event: ComponentEvent) = Unit
            override fun subscribe(listener: (ComponentEvent) -> Unit) = AutoCloseable {}
        }
        override fun dataPath(relative: String) = directory.resolve(relative)
        override fun readData(relative: String) = data
    }

    @Test
    fun adma2ZeroCopySg33BitLatchesUhs1TuningCmd6Group4AndUhs2NfcuDeadlock() {
        Arena.ofConfined().use { arena ->
            val data = uhsV9Input()
            val ctx = Context(data)
            val media = SparseMedia()
            val ram = DirectDualBankRam(arena)
            val irqs = mutableMapOf<Int, Boolean>()
            ctx.entries["sdcard-reader"] = media
            ctx.entries["soc-gic.lines"] = object : InterruptSink {
                override fun setLine(irq: Int, high: Boolean) { irqs[irq] = high }
            }
            val host = SdHostFactory().create(
                ctx,
                mapOf("profile" to SdHostFactory.UHS_PHY_PROFILE, "inputFile" to "v9.yaml"),
            )
            host.start()
            ctx.entries["cpu.memory"] = ram

            val slot0 = ctx.entries[SdTransactionHost.portForProfile(0, SdHostFactory.UHS_PHY_PROFILE)] as MmioDevice
            val slot1 = ctx.entries[SdTransactionHost.portForProfile(1, SdHostFactory.UHS_PHY_PROFILE)] as MmioDevice
            val hi0 = ctx.entries[SdTransactionHost.addressHighPortForProfile(0, SdHostFactory.UHS_PHY_PROFILE)] as MmioDevice
            val uhs4114Slot0 = ctx.entries[SdTransactionHost.uhs4114Port(0)] as MmioDevice
            val uhs2ErrSlot1 = ctx.entries[SdTransactionHost.uhs2ErrPort(1)] as MmioDevice

            fun step(bank: MmioDevice, ticks: Long) {
                ctx.tick += ticks
                bank.beforeInstruction(ctx.tick)
            }
            fun issue(bank: MmioDevice, idx: Int, arg: Long = 0L, resp: Int = 2, mode: Int = 0, hasData: Boolean = false) {
                bank.write(0x08, 2, arg and 0xffffL)
                bank.write(0x0a, 2, (arg ushr 16) and 0xffffL)
                bank.write(0x0c, 4, (((idx shl 8) or resp or (if (hasData) 0x20 else 0)).toLong() shl 16) or mode.toLong())
            }
            fun cmd(bank: MmioDevice, idx: Int, arg: Long = 0L, resp: Int = 2) {
                issue(bank, idx, arg, resp)
                step(bank, 2)
                if (resp == 3) step(bank, 3)
            }

            // 1. Capabilities, ADMA2 registers, Host Version
            step(slot0, 2)
            assertEquals(SdTransactionHost.CAPS0_SILICON, slot0.read(0x40, 4))
            assertTrue((slot0.read(0x40, 4) and (1L shl 19)) != 0L, "CAPS0 must advertise ADMA2 BIT(19)")
            assertEquals(SdTransactionHost.CAPS1_SILICON, slot0.read(0x44, 4))
            assertEquals(0L, slot0.read(0x54, 4))
            assertEquals(SdTransactionHost.HOST_VERSION_V3, slot0.read(0xfe, 2))
            slot0.write(0x34, 2, 0xfb); slot0.write(0x36, 2, 0xffff)
            slot0.write(0x38, 2, 0xfb); slot0.write(0x3a, 2, 0xffff)

            // 2. UHS-I 1.8V initialization: CMD0 -> CMD8 -> ACMD41 (HCS+XPC+S18R) -> S18A=1 -> CMD11 -> HOST_CTRL2 BIT(3)
            cmd(slot0, 0, 0L, resp = 0)
            cmd(slot0, 8, 0x1aaL)
            cmd(slot0, 55, 0L)
            cmd(slot0, 41, 0x51ff8000L) // HCS | XPC | S18R | 3.3V window
            val ocr = slot0.read(0x10, 2) or (slot0.read(0x12, 2) shl 16)
            assertEquals(0xC1ff8000L, ocr, "ACMD41 must return Ready|CCS|S18A=1 on UHS v9")
            cmd(slot0, 11, 0L) // Voltage switch to 1.8V succeeds cleanly
            slot0.write(0x3e, 2, 0x0008L) // 1.8V signaling enable
            assertTrue((uhs4114Slot0.read(0L, 4) and 0x40000L) != 0L, "+0x3E BIT(3) must mirror +0x114[18]")

            cmd(slot0, 2, 0L, resp = 1)
            cmd(slot0, 3, 0L)
            cmd(slot0, 7, 0x12340000L, resp = 3)

            // 3. CMD19 64-byte tuning block clears +0x3E BIT(6) EXEC_TUNING and sets BIT(7) TUNED_CLK
            slot0.write(0x3e, 2, 0x0048L) // 1.8V + EXEC_TUNING
            slot0.write(0x04, 2, 64L)
            slot0.write(0x06, 2, 1L)
            slot0.write(0x28, 2, 0x0f10L) // select 32-bit ADMA2 (hostControl[4:3] == 2)
            // Single 64-byte ADMA2 TRAN+END descriptor at 0x1000 -> buffer 0x2000
            val descMem = ram.lowSeg.asByteBuffer().order(ByteOrder.LITTLE_ENDIAN)
            descMem.putShort(0x1000, 0x0023) // VALID | END | TRAN
            descMem.putShort(0x1002, 64)
            descMem.putInt(0x1004, 0x2000)
            slot0.write(0x58, 4, 0x1000L)
            issue(slot0, 19, 0L, resp = 2, mode = 0x11, hasData = true) // DMA + READ
            step(slot0, 20)
            val tunedCtrl2 = slot0.read(0x3e, 2)
            assertEquals(0L, tunedCtrl2 and 0x0040L, "CMD19 must clear EXEC_TUNING BIT(6)")
            assertEquals(0x0080L, tunedCtrl2 and 0x0080L, "CMD19 must set TUNED_CLK BIT(7)")
            val tunedBytes = ByteArray(64)
            ram.lowSeg.asSlice(0x2000L, 64L).asByteBuffer().get(tunedBytes)
            assertContentEquals(SdCardProtocol.SD_TUNING_BLOCK_64, tunedBytes)

            // 4. CMD6 Group 4 Function 4 (2.88W power limit) -> sw[7] bit 4 set & sel[g4] = 4
            slot0.write(0x04, 2, 64L)
            slot0.write(0x06, 2, 1L)
            descMem.putShort(0x1000, 0x0023)
            descMem.putShort(0x1002, 64)
            descMem.putInt(0x1004, 0x2100)
            slot0.write(0x58, 4, 0x1000L)
            issue(slot0, 6, 0x80ff4fffL, resp = 2, mode = 0x11, hasData = true) // switch Group 4 = func 4
            step(slot0, 20)
            val sw = ByteArray(64)
            ram.lowSeg.asSlice(0x2100L, 64L).asByteBuffer().get(sw)
            assertTrue((sw[7].toInt() and 0x10) != 0, "CMD6 switch status sw[7] must advertise Group 4 Func 4")
            val selG4 = (sw[15].toInt() ushr 4) and 0xF
            assertEquals(4, selG4, "CMD6 must select Group 4 Func 4 (2.88W)")

            // 5. Zero-copy 32-bit ADMA2 multi-descriptor SG read:
            //    Desc 0: NOP; Desc 1: TRAN 64 KiB (rawLen=0!) + INT -> 0x10000; Desc 2: LINK -> 0x1200;
            //    Desc @0x1200: TRAN 512B + END -> 0x30000. Total = 129 blocks = 66,048 bytes!
            descMem.putShort(0x1000, 0x0001); descMem.putShort(0x1002, 0); descMem.putInt(0x1004, 0) // NOP
            descMem.putShort(0x1008, 0x0025); descMem.putShort(0x100a, 0); descMem.putInt(0x100c, 0x10000) // TRAN len=0 (64 KiB) + INT
            descMem.putShort(0x1010, 0x0031); descMem.putShort(0x1012, 0); descMem.putInt(0x1014, 0x1200) // LINK -> 0x1200
            descMem.putShort(0x1200, 0x0023); descMem.putShort(0x1202, 512); descMem.putInt(0x1204, 0x30000) // TRAN 512B + END
            slot0.write(0x30, 2, 0xfb)
            slot0.write(0x04, 2, 512L)
            slot0.write(0x06, 2, 129L)
            slot0.write(0x58, 4, 0x1000L)
            val beforeNotifies = ram.directWriteNotifies
            issue(slot0, 18, 0L, resp = 2, mode = 0x37, hasData = true) // MULTI | READ | AUTO12 | BLKCNT | DMA
            step(slot0, 20)
            assertTrue(ram.directWriteNotifies >= beforeNotifies + 2, "ADMA2 must execute zero-copy via DirectGuestRamPort")
            assertTrue((slot0.read(0x30, 2) and 0x08L) != 0L, "ADMA2 INT descriptor bit must latch DMA interrupt")
            val chunk0 = ByteArray(65536)
            val chunk1 = ByteArray(512)
            ram.lowSeg.asSlice(0x10000L, 65536L).asByteBuffer().get(chunk0)
            ram.lowSeg.asSlice(0x30000L, 512L).asByteBuffer().get(chunk1)
            assertContentEquals(media.window.copyOfRange(0, 65536), chunk0)
            assertContentEquals(media.window.copyOfRange(65536, 66048), chunk1)

            // 6. 33-bit PA[32] latches 0xFFF4A88C (uhs2_dma_hi0) & 0xFFF4A890 (uhs2_dma_hi1) route SD2 ADMA2 to 0x1_xxxx_xxxx
            step(slot1, 2)
            slot1.write(0x34, 2, 0xfb); slot1.write(0x36, 2, 0xffff)
            slot1.write(0x38, 2, 0xfb); slot1.write(0x3a, 2, 0xffff)
            cmd(slot1, 0, 0L, resp = 0); cmd(slot1, 8, 0x1aaL); cmd(slot1, 55, 0L); cmd(slot1, 41, 0x51ff8000L)
            cmd(slot1, 2, 0L, resp = 1); cmd(slot1, 3, 0L); cmd(slot1, 7, 0x12340000L, resp = 3)
            hi0.write(4L, 4, 1L) // 0xFFF4A88C uhs2_dma_hi0 = 1 -> SD2 PA[32] = 1
            hi0.write(8L, 4, 1L) // 0xFFF4A890 uhs2_dma_hi1 = 1
            assertEquals(1L, hi0.read(4L, 4))
            assertEquals(1L, hi0.read(8L, 4))
            val hiDescMem = ram.highSeg.asByteBuffer().order(ByteOrder.LITTLE_ENDIAN)
            hiDescMem.putShort(0x1000, 0x0023); hiDescMem.putShort(0x1002, 512); hiDescMem.putInt(0x1004, 0x4000)
            slot1.write(0x28, 2, 0x0f10L)
            slot1.write(0x04, 2, 512L); slot1.write(0x06, 2, 1L); slot1.write(0x58, 4, 0x1000L)
            issue(slot1, 17, 0L, resp = 2, mode = 0x11, hasData = true)
            step(slot1, 20)
            assertTrue(ram.highWriteAddresses.contains(0x1_0000_4000L), "SD2 uhs2_dma_hi0/1 must direct ADMA2 to PA[32]=1")
            val hiData = ByteArray(512)
            ram.highSeg.asSlice(0x4000L, 512L).asByteBuffer().get(hiData)
            assertContentEquals(media.window.copyOfRange(0, 512), hiData)

            // 7. UHS-II Bank B PHY+0x308 N_FCU negotiation & asymmetric host_nfcu > card_nfcu deadlock ue=0x20000
            uhs2ErrSlot1.write(SdTransactionHost.OFF_UHS2_LINK_CAPS_REL, 4, (16L shl 8) or 1L) // symmetric host=16 == card=16
            assertEquals(16L, (uhs2ErrSlot1.read(SdTransactionHost.OFF_UHS2_LINK_CAPS_REL, 4) ushr 8) and 0xFFL)
            assertEquals(0L, uhs2ErrSlot1.read(4L, 4) and SdTransactionHost.UHS2_ERR_DEADLOCK_NFCU)

            uhs2ErrSlot1.write(SdTransactionHost.OFF_UHS2_LINK_CAPS_REL, 4, (32L shl 8) or 1L) // asymmetric host=32 > card=16!
            assertEquals(16L, (uhs2ErrSlot1.read(SdTransactionHost.OFF_UHS2_LINK_CAPS_REL, 4) ushr 8) and 0xFFL, "Negotiated N_FCU must clamp to min(host, card)=16")
            assertEquals(
                SdTransactionHost.UHS2_ERR_DEADLOCK_NFCU,
                uhs2ErrSlot1.read(4L, 4) and SdTransactionHost.UHS2_ERR_DEADLOCK_NFCU,
                "host_nfcu > card_nfcu must raise UHS-II deadlock error ue=0x20000",
            )

            host.close()
        }
    }
}
