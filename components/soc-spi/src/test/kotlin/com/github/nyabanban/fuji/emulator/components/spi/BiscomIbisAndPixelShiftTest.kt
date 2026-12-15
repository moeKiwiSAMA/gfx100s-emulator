package com.github.nyabanban.fuji.emulator.components.spi

import com.github.nyabanban.fuji.emulator.api.CameraGravityVector
import com.github.nyabanban.fuji.emulator.api.CameraOrientationPort
import com.github.nyabanban.fuji.emulator.api.IbisShiftPort
import com.github.nyabanban.fuji.emulator.api.LensParameters
import com.github.nyabanban.fuji.emulator.api.LensPort
import org.junit.jupiter.api.Test
import kotlin.math.abs
import kotlin.test.*

class BiscomIbisAndPixelShiftTest {
    private fun frame(cmdId: Long, frameType: Long, payload16: Long = 0L): Long {
        val base = ((payload16 and 0xffffL) shl 16) or ((frameType and 1L) shl 15) or ((cmdId and 0x1ffL) shl 6)
        return base or (Frame32SpiPeer.checksum(base) shl 1)
    }

    private fun sendWord(peer: Frame32SpiPeer, word: Long, tick: Long = 0L): Long {
        var rx = 0L
        for (shift in intArrayOf(24, 16, 8, 0)) {
            val out = peer.exchange(8, ((word ushr shift) and 0xffL).toInt(), tick)
            rx = (rx shl 8) or (out.toLong() and 0xffL)
        }
        return rx
    }

    private fun runCommand(peer: Frame32SpiPeer, cmdId: Long, payload16: Long = 0L, tick: Long = 0L): Long {
        sendWord(peer, frame(cmdId, frameType = 0L, payload16 = payload16), tick)
        sendWord(peer, frame(cmdId, frameType = 1L, payload16 = 0x0800L), tick)
        // Clock out the queued DATA frame with a sync/idle word
        val dataWord = sendWord(peer, 0xA55A3CC3L, tick)
        assertEquals(cmdId, (dataWord ushr 6) and 0x1ffL)
        assertEquals(0L, (dataWord ushr 15) and 1L)
        return (dataWord ushr 16) and 0xffffL
    }

    @Test
    fun efcsShutterValueIsSignedSingleUseAndSurvivesSnapshot() {
        var powerCycle = 1L
        val peer = Frame32SpiPeer(powerOnSequence = java.util.function.LongSupplier { powerCycle })
        runCommand(peer, 0x0a9, 0x24)
        assertNull(peer.takeEfcsShutterTv16())
        runCommand(peer, 0x0a9, 0x2553)
        runCommand(peer, 0x0a9, 0x24)
        val saved = peer.snapshot()
        assertEquals(149, peer.takeEfcsShutterTv16())
        assertNull(peer.takeEfcsShutterTv16())
        peer.restore(peer.parse(saved))
        assertEquals(149, peer.takeEfcsShutterTv16())
        peer.restore(peer.parse(saved - "efcsShutterTv16"))
        assertNull(peer.takeEfcsShutterTv16())
        runCommand(peer, 0x0a9, 0xfc13)
        assertEquals(-16, peer.takeEfcsShutterTv16())
        runCommand(peer, 0x0a9, 0x1d53)
        runCommand(peer, 0x0a9, 0x1d63) // electronic supersedes EFCS
        assertNull(peer.takeEfcsShutterTv16())
        runCommand(peer, 0x0a9, 0x1d53)
        runCommand(peer, 0x0a9, 0x1d43) // mechanical supersedes EFCS
        assertNull(peer.takeEfcsShutterTv16())
        runCommand(peer, 0x0a9, 0x1d53)
        powerCycle++
        assertNull(peer.takeEfcsShutterTv16()) // No SPI exchange after the power edge yet.
        sendWord(peer, 0xa55a3cc3)
        assertNull(peer.takeEfcsShutterTv16())
    }

    @Test
    fun mechanicalShutterCommandBelongsToOneExposureAndMode() {
        var powerCycle = 1L
        val peer = Frame32SpiPeer(powerOnSequence = java.util.function.LongSupplier { powerCycle })
        assertNull(peer.takeMechanicalShutterTv16())
        runCommand(peer, 0x0a9, 0x1943)
        runCommand(peer, 0x0a9, 0x24) // Non-capture gain update before readout.
        val saved = peer.snapshot()
        assertEquals(101, peer.takeMechanicalShutterTv16())
        assertNull(peer.takeMechanicalShutterTv16())
        peer.restore(peer.parse(saved))
        assertEquals(101, peer.takeMechanicalShutterTv16())
        peer.restore(peer.parse(saved - "mechanicalShutterTv16"))
        assertNull(peer.takeMechanicalShutterTv16())
        runCommand(peer, 0x0a9, 0x1943)
        runCommand(peer, 0x0a9, 0x1143)
        assertEquals(69, peer.takeMechanicalShutterTv16())
        runCommand(peer, 0x0a9, 0x1943)
        runCommand(peer, 0x0a9, 0x1d53)
        assertNull(peer.takeMechanicalShutterTv16())
        assertEquals(117, peer.takeEfcsShutterTv16())
        runCommand(peer, 0x0a9, 0x1943)
        runCommand(peer, 0x0a9, 0x2563)
        assertNull(peer.takeMechanicalShutterTv16())
        runCommand(peer, 0x0a9, 0x1943)
        powerCycle++
        assertNull(peer.takeMechanicalShutterTv16())
    }

    @Test
    fun powerCycleBetweenTransfersDropsStaleDataAndRestartsAcknowledgementSequence() {
        var powerEdges = 4L
        var powered = true
        val powerOnSequence = java.util.function.LongSupplier { if (powered) powerEdges else -1L }
        val peer = Frame32SpiPeer(powerOnSequence = powerOnSequence)
        val temperature = frame(0x2A, 0)
        val status = frame(0x29, 0)
        val poll = frame(0, 1, 0x0810)
        sendWord(peer, temperature)
        sendWord(peer, poll)
        assertEquals(0x0190L, sendWord(peer, temperature) ushr 16)
        sendWord(peer, poll)
        peer.exchange(8, 0, 0L)
        val snapshot = peer.snapshot()

        val oldSnapshot = snapshot - "powerOnSequence" + ("resetSequence" to 4L)
        val legacy = Frame32SpiPeer(powerOnSequence = java.util.function.LongSupplier { 1L })
        legacy.restore(legacy.parse(oldSnapshot))
        assertEquals(0x90, legacy.exchange(8, 0, 0L))

        val resumed = Frame32SpiPeer(powerOnSequence = powerOnSequence)
        resumed.restore(resumed.parse(snapshot))
        powered = false
        powerEdges++
        // The response already in the shift register must survive the shutdown handshake.
        assertEquals(0x90, resumed.exchange(8, 0, 0L))
        powered = true
        powerEdges++
        assertEquals(0L, sendWord(resumed, status))
        val firstAck = sendWord(resumed, poll)
        assertEquals(0x29L, (firstAck ushr 6) and 0x1ffL)
        assertEquals(0L, (firstAck ushr 24) and 7L)
        assertEquals(status, sendWord(resumed, temperature))
    }

    @Test
    fun biscomHandlesIbisModesPixelShiftHallTargetsAccelBank7AndShakeCompensation() {
        var shakeAmp = 0.0
        var gravity = CameraGravityVector(0.0, -1.0, 0.0) // Portrait CW
        val orientation = object : CameraOrientationPort {
            override val accelEnabled: Boolean = true
            override val orientationPreset: String = "portrait-cw"
            override val rollDeg: Double = 90.0
            override val pitchDeg: Double = 0.0
            override val shakeAmpDeg: Double get() = shakeAmp
            override val lcdTiltDeg: Double = 0.0
            override fun bodyGravityG(tick: Long): CameraGravityVector = gravity
            override fun lcdGravityG(tick: Long): CameraGravityVector = gravity
            override fun handShakeDeltaDeg(tick: Long): Triple<Double, Double, Double> =
                if (shakeAmp > 0.0) Triple(shakeAmp * 0.5, shakeAmp, -shakeAmp * 0.8) else Triple(0.0, 0.0, 0.0)
        }

        val peer = Frame32SpiPeer(orientationProvider = { orientation })
        assertTrue(peer.isInitial())

        // 1) Boot version query 0x014 -> 0x0120, status 0x029 -> 0x0000
        assertEquals(0x0120L, runCommand(peer, 0x014L))
        assertEquals(0x0000L, runCommand(peer, 0x029L))

        // 2) IBIS mode 0x080: OFF -> CONTINUOUS -> SHOOTING_ONLY -> LOCK
        runCommand(peer, 0x080L, 1L) // CONTINUOUS
        assertEquals(IbisShiftPort.MODE_CONTINUOUS, peer.ibisMode)
        assertEquals("CONTINUOUS", peer.ibisModeName)
        assertFalse(peer.stageLocked)

        runCommand(peer, 0x0A8L, 3L) // 5-axis stabilization state 3
        runCommand(peer, 0x0A9L, 128L shl 6) // gain = 128
        runCommand(peer, 0x0B1L, 0x0100L) // bit15=0 flag packet must NOT overwrite focalLengthMm
        runCommand(peer, 0x0B2L, 630L) // 63.0 mm
        runCommand(peer, 0x087L, 0L) // unlock mode 0 -> unlocked
        assertFalse(peer.stageLocked)
        assertEquals(3, peer.stabilizationState)
        assertEquals(128, peer.stabilizationGain)
        assertEquals(63.0, peer.focalLengthMm, 1e-4)

        // 3) 16-shot 400MP Pixel Shift commands 0x186 (axis) + 0x187 (u16 Hall centered at 0x8000)
        // Shot offset (+1.0 px = +100 DAC counts, -2.5 px = -250 DAC counts)
        runCommand(peer, 0x186L, 0L shl 1) // axis = 0 (X)
        runCommand(peer, 0x187L, (0x8000 + 100).toLong())
        runCommand(peer, 0x186L, 1L shl 1) // axis = 1 (Y)
        runCommand(peer, 0x187L, (0x8000 - 250).toLong())
        assertEquals(0x8064, peer.pixelShiftTargetX)
        assertEquals(0x7F06, peer.pixelShiftTargetY)
        val (shiftX, shiftY, _) = peer.sampleShiftPixels(pixelPitchUm = 3.76, tick = 0L)
        assertEquals(1.0, shiftX, 1e-3)
        assertEquals(-2.5, shiftY, 1e-3)

        // 3b) S5 0x0220FE50..0x02210028 sequence: 0x186(axis=3) -> 0x188 -> consecutive 0x187(X) + 0x187(Y)
        runCommand(peer, 0x186L, 3L shl 1) // axis = 3 (both X+Y)
        runCommand(peer, 0x188L, 1L shl 1) // shot mode
        runCommand(peer, 0x187L, (0x8000 - 150).toLong()) // first 0x187 -> X = -1.50 px
        runCommand(peer, 0x187L, (0x8000 + 50).toLong())  // second 0x187 -> Y = +0.50 px
        assertEquals(0x8000 - 150, peer.pixelShiftTargetX)
        assertEquals(0x8000 + 50, peer.pixelShiftTargetY)
        val (shiftX3, shiftY3, _) = peer.sampleShiftPixels(pixelPitchUm = 3.76, tick = 0L)
        assertEquals(-1.5, shiftX3, 1e-3)
        assertEquals(0.5, shiftY3, 1e-3)

        // 4) Accel bank=7 via 0x181 + 0x122 (DAT 0x01231948: b0[5:2]=bank, b0[1:0]=subIdx; levelsens 0x01216f88: 0->Y, 1->X, 2->Z)
        runCommand(peer, 0x181L, 7L shl 1)
        val sub0Y = runCommand(peer, 0x122L, (7L shl 2) or 0L)
        val sub1X = runCommand(peer, 0x122L, (7L shl 2) or 1L)
        val sub2Z = runCommand(peer, 0x122L, (7L shl 2) or 2L)
        assertEquals(-1024, ((sub0Y ushr 4).toInt() - 2048)) // subIdx=0 -> Y (-1g)
        assertEquals(0, ((sub1X ushr 4).toInt() - 2048)) // subIdx=1 -> X (0g)
        assertEquals(0, ((sub2Z ushr 4).toInt() - 2048)) // subIdx=2 -> Z (0g)

        // 5) Active IBIS attenuates handheld micro-shake by 90% vs OFF/LOCKED, and cmd 0x0A8 must NOT clobber 0x080(0) OFF
        runCommand(peer, 0x186L, 0L shl 1); runCommand(peer, 0x187L, 0x8000L)
        runCommand(peer, 0x186L, 1L shl 1); runCommand(peer, 0x187L, 0x8000L)
        shakeAmp = 0.25
        val (_, ibisActiveY, _) = peer.sampleShiftPixels(3.76, 1000L)
        runCommand(peer, 0x080L, 0L) // IBIS OFF
        assertEquals(IbisShiftPort.MODE_OFF, peer.ibisMode)
        assertTrue(peer.stageLocked)
        runCommand(peer, 0x0A8L, 2L) // Subsequent 0x0A8 stabilization state must NOT re-enable CONTINUOUS!
        assertEquals(IbisShiftPort.MODE_OFF, peer.ibisMode, "cmd 0x0A8 must not clobber explicit 0x080(0) MODE_OFF")
        assertTrue(peer.stageLocked, "cmd 0x0A8 must not unlock stage while explicit MODE_OFF is active")
        assertEquals(2, peer.stabilizationState)
        val (_, ibisOffY, _) = peer.sampleShiftPixels(3.76, 1000L)
        assertTrue(abs(ibisOffY) > abs(ibisActiveY) * 8.0, "Active IBIS must cancel ~90% of hand-shake (off=$ibisOffY vs active=$ibisActiveY)")

        // 5b) Active mounted LensPort focal length overrides stale/ambiguous 0x0B2 values dynamically
        var activeLensFocal = 45.0
        val liveLensPort = object : LensPort {
            override fun parameters(): LensParameters = LensParameters("gf45-100", activeLensFocal, 4.0, 2.0, 0.9, 0.0)
        }
        val lensLinkedPeer = Frame32SpiPeer(orientationProvider = { orientation }, lensPortProvider = { liveLensPort })
        runCommand(lensLinkedPeer, 0x0B2L, 245L)
        assertEquals(45.0, lensLinkedPeer.focalLengthMm, 1e-4)
        assertEquals(45.0, lensLinkedPeer.ibisStateMap()["focalLengthMm"] as Double, 1e-4)
        activeLensFocal = 110.0
        assertEquals(110.0, lensLinkedPeer.focalLengthMm, 1e-4)
        activeLensFocal = 20.0
        assertEquals(20.0, lensLinkedPeer.focalLengthMm, 1e-4)

        // 6) Snapshot round-trip preserves IBIS mode & Pixel Shift coordinates
        runCommand(peer, 0x080L, 2L) // SHOOTING_ONLY
        runCommand(peer, 0x186L, 0L shl 1); runCommand(peer, 0x187L, 0x8123L)
        val snap = peer.snapshot()
        val peer2 = Frame32SpiPeer(orientationProvider = { orientation })
        peer2.restore(peer2.parse(snap))
        assertEquals(IbisShiftPort.MODE_SHOOTING_ONLY, peer2.ibisMode)
        assertEquals(0x8123, peer2.pixelShiftTargetX)
        assertEquals(snap, peer2.snapshot())
    }

    @Test
    fun bulkRead0x0C0AndBulkWrite0x018CompleteHandshakesAndRoundTripSnapshots() {
        val peer = Frame32SpiPeer()

        fun exchangeBulk(tx: ByteArray): ByteArray = ByteArray(tx.size) { i ->
            peer.exchange(8, tx[i].toInt() and 0xff, 0L).toByte()
        }

        // 1) 0x0C0 mode=4 Bulk Read: 4-word burst -> enters BULK_MODE_READ (8 data blocks + END)
        sendWord(peer, frame(0x0C0L, frameType = 0L, payload16 = 4L))
        sendWord(peer, frame(0x0C0L, frameType = 1L, payload16 = 0x0800L))
        val dataC0 = sendWord(peer, 0L) // flush word clocks out DATA(0x0C0)
        assertEquals(0x0C0L, (dataC0 ushr 6) and 0x1ffL)
        assertEquals(8L, (dataC0 ushr 16) and 0xffffL)
        sendWord(peer, frame(0L, frameType = 1L, payload16 = 0x0800L)) // final Phase-2 ACK enters Bulk Read

        val reqOrder = intArrayOf(1, 2, 3, 4, 5, 6, 7, 0xFFFF, 0xFF00)
        for ((pass, nextReq) in reqOrder.withIndex()) {
            val tx = ByteArray(2051)
            tx[0] = ((nextReq ushr 8) and 0xff).toByte()
            tx[1] = (nextReq and 0xff).toByte()
            tx[2050] = 0x5a.toByte()
            val rx = exchangeBulk(tx)
            val rxIdx = ((rx[0].toInt() and 0xff) shl 8) or (rx[1].toInt() and 0xff)
            if (pass < 8) {
                assertEquals(pass, rxIdx, "Expected block $pass")
                var sum = 0
                for (i in 0 until 2050) sum = (sum + (rx[i].toInt() and 0xff)) and 0xff
                assertEquals(sum, rx[2050].toInt() and 0xff, "Checksum mismatch on block $pass")
            } else {
                assertEquals(0xFFFF, rxIdx)
                assertEquals(0xFE, rx[2050].toInt() and 0xff)
            }
        }
        // Back in Frame32 mode cleanly after END packet
        assertEquals(0x0120L, runCommand(peer, 0x014L, 0L))

        // 2) 0x018 + 0x0C8 + 0x0C9 Bulk Write: 3 packets of 2048B (lenShift=11, isWrite=1)
        val payload018 = (1L shl 15) or (11L shl 11) or 3L
        sendWord(peer, frame(0x018L, frameType = 0L, payload16 = payload018))
        sendWord(peer, frame(0x018L, frameType = 1L, payload16 = 0x0800L))
        sendWord(peer, frame(0x0C8L, frameType = 0L, payload16 = 0x0000L))
        sendWord(peer, frame(0x0C8L, frameType = 1L, payload16 = 0x0800L))
        sendWord(peer, frame(0x0C9L, frameType = 0L, payload16 = 0x0000L))
        sendWord(peer, frame(0x0C9L, frameType = 1L, payload16 = 0x0800L))
        sendWord(peer, 0L)
        sendWord(peer, frame(0L, frameType = 1L, payload16 = 0x0800L))

        // Transfer packet 0 -> expects next=1, ack=0x5A
        val rx0 = exchangeBulk(ByteArray(2051))
        assertEquals(0x0001, ((rx0[0].toInt() and 0xff) shl 8) or (rx0[1].toInt() and 0xff))
        assertEquals(0x5A, rx0[2050].toInt() and 0xff)

        // Snapshot round-trip mid-Bulk Write (before packet 1)
        val midSnap = peer.snapshot()
        val restored = Frame32SpiPeer()
        restored.restore(restored.parse(midSnap))

        // Transfer packet 1 -> expects next=2, ack=0x5A; packet 2 -> expects next=0xFF00, ack=0x5A
        val rx1 = ByteArray(2051) { restored.exchange(8, 0, 0L).toByte() }
        assertEquals(0x0002, ((rx1[0].toInt() and 0xff) shl 8) or (rx1[1].toInt() and 0xff))
        assertEquals(0x5A, rx1[2050].toInt() and 0xff)

        val rx2 = ByteArray(2051) { restored.exchange(8, 0, 0L).toByte() }
        assertEquals(0xFF00, ((rx2[0].toInt() and 0xff) shl 8) or (rx2[1].toInt() and 0xff))
        assertEquals(0x5A, rx2[2050].toInt() and 0xff)

        // Back in Frame32 mode cleanly after 0xFF00 final packet
        assertEquals(0x0120L, runCommand(restored, 0x014L, 0L))
    }

    @Test
    fun biscomAcceptsC33cA55aSyncWordAndWires0a8LockAndUnlock() {
        val peer = Frame32SpiPeer()
        // Sync word 0xC33CA55AL resets shift state cleanly without tripping checksum error
        sendWord(peer, 0xC33CA55AL)
        assertEquals(0x0120L, runCommand(peer, 0x014L))

        // 0x080(0) OFF + 0x0A8(1) unlock -> stageLocked == false; 0x0A8(5) lock -> stageLocked == true
        runCommand(peer, 0x080L, 0L)
        assertTrue(peer.stageLocked)
        runCommand(peer, 0x0A8L, 1L)
        assertFalse(peer.stageLocked, "BISCOM 0x0A8(1) must unlock IBIS stage")
        runCommand(peer, 0x0A8L, 5L)
        assertTrue(peer.stageLocked, "BISCOM 0x0A8(5) must lock IBIS stage")
    }

    @Test
    fun biscomS12ResyncRepliesC33cA55aThenServesVersion014AndIbisLockUnlock() {
        val peer = Frame32SpiPeer()

        // S12 resync: 1st 0xA55A3CC3 clocks out initial 0L and loads 0xC33CA55AL;
        // 2nd 0xA55A3CC3 clocks out 0xC33CA55AL and loads 0xA55A3CC3L for first S03 cmd.
        assertEquals(0L, sendWord(peer, 0xA55A3CC3L))
        assertEquals(0xC33CA55AL, sendWord(peer, 0xA55A3CC3L))

        // First S03 command 0x014 (VERSION) using Linux driver's 2-word + 0x000 flush sequence
        val rx1Ver = sendWord(peer, frame(0x014L, frameType = 0L, payload16 = 0L))
        assertEquals(0xA55A3CC3L, rx1Ver)
        val rx2VerAck = sendWord(peer, frame(0x000L, frameType = 1L, payload16 = 0x0810L))
        assertEquals(0x014L, (rx2VerAck ushr 6) and 0x1ffL)
        assertEquals(1L, (rx2VerAck ushr 15) and 1L)
        assertEquals(0L, (rx2VerAck ushr 24) and 7L)
        val rx1Flush = sendWord(peer, frame(0x000L, frameType = 0L, payload16 = 0L))
        assertEquals(0x014L, (rx1Flush ushr 6) and 0x1ffL)
        assertEquals(0L, (rx1Flush ushr 15) and 1L)
        assertEquals(0x0120L, (rx1Flush ushr 16) and 0xffffL)
        val rx2FlushAck = sendWord(peer, frame(0x014L, frameType = 1L, payload16 = 0x0900L))
        assertEquals(0x000L, (rx2FlushAck ushr 6) and 0x1ffL)
        assertEquals(1L, (rx2FlushAck ushr 15) and 1L)
        assertEquals(0L, (rx2FlushAck ushr 24) and 7L)

        // Verify 0x0A8(5) lock and 0x0A8(1) unlock after S12 resync
        runCommand(peer, 0x0A8L, 1L)
        assertFalse(peer.stageLocked, "BISCOM 0x0A8(1) must unlock IBIS stage")
        runCommand(peer, 0x0A8L, 5L)
        assertTrue(peer.stageLocked, "BISCOM 0x0A8(5) must lock IBIS stage")
        runCommand(peer, 0x0A8L, 1L)
        assertFalse(peer.stageLocked, "BISCOM 0x0A8(1) must unlock IBIS stage after lock")
    }
}
