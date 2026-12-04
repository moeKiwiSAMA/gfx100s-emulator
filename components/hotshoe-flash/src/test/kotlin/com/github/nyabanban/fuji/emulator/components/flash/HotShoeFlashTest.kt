package com.github.nyabanban.fuji.emulator.components.flash

import com.github.nyabanban.fuji.emulator.api.ComponentContext
import com.github.nyabanban.fuji.emulator.api.ComponentEvent
import com.github.nyabanban.fuji.emulator.api.EmulationClock
import com.github.nyabanban.fuji.emulator.api.EventChannel
import com.github.nyabanban.fuji.emulator.api.FlashBurstKind
import com.github.nyabanban.fuji.emulator.api.FlashChargeState
import com.github.nyabanban.fuji.emulator.api.FlashControlPort
import com.github.nyabanban.fuji.emulator.api.FlashEmissionEvent
import com.github.nyabanban.fuji.emulator.api.FlashFaultSpec
import com.github.nyabanban.fuji.emulator.api.FlashMode
import com.github.nyabanban.fuji.emulator.api.FlashOpticalIlluminationPort
import com.github.nyabanban.fuji.emulator.api.FlashProfile
import com.github.nyabanban.fuji.emulator.api.FlashProtocolMode
import com.github.nyabanban.fuji.emulator.api.FlashSyncMode
import com.github.nyabanban.fuji.emulator.api.GpioInputPort
import com.github.nyabanban.fuji.emulator.api.GpioOutputPort
import com.github.nyabanban.fuji.emulator.api.LensParameters
import com.github.nyabanban.fuji.emulator.api.LensPort
import com.github.nyabanban.fuji.emulator.api.Ports
import com.github.nyabanban.fuji.emulator.api.ShutterMode
import com.github.nyabanban.fuji.emulator.api.ShutterPort
import com.github.nyabanban.fuji.emulator.api.ShutterTelemetry
import com.github.nyabanban.fuji.emulator.api.ShutterXSyncCurtain
import com.github.nyabanban.fuji.emulator.api.ShutterXSyncEvent
import com.github.nyabanban.fuji.emulator.api.SpiPeer
import com.github.nyabanban.fuji.emulator.api.StatefulComponent
import com.github.nyabanban.fuji.emulator.api.UartSerialPeer
import com.github.nyabanban.fuji.emulator.api.UartSerialPort
import org.junit.jupiter.api.Test
import java.nio.file.Path
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertIs
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

class HotShoeFlashTest {
    private class FakeTestHarness : ComponentContext {
        var currentTick: Long = 0L
        val registeredPorts = linkedMapOf<String, Any>()
        val gpioInputs = HashMap<Pair<Int, Int>, Boolean>()
        val gpioOutputListeners = HashMap<Pair<Int, Int>, (Boolean, Long) -> Unit>()
        var gpioOutSeq = 0L

        var attachedUartPeer: UartSerialPeer? = null
        val uartRxQueue = ArrayDeque<Byte>()
        val xSyncListeners = ArrayList<(ShutterXSyncEvent) -> Unit>()
        var currentLensFocalMm: Double = 63.0

        override val directory: Path = Path.of("unused-hotshoe-flash-test")
        override val clock = EmulationClock { currentTick }
        override val events = object : EventChannel {
            override fun publish(event: ComponentEvent) = Unit
            override fun subscribe(listener: (ComponentEvent) -> Unit) = AutoCloseable {}
        }
        override val ports = object : Ports {
            override fun <T : Any> register(owner: String, name: String, type: Class<T>, port: T) {
                check(registeredPorts.putIfAbsent(name, port) == null) { "Duplicate port $name" }
            }

            override fun <T : Any> find(name: String, type: Class<T>): T? =
                registeredPorts[name]?.let(type::cast)

            override fun removeOwner(owner: String) {
                registeredPorts.clear()
            }
        }

        init {
            registeredPorts[FujifilmHotShoeFlashDevice.DEFAULT_UART_PORT] = object : UartSerialPort {
                override fun attachPeer(peer: UartSerialPeer) {
                    attachedUartPeer = peer
                }

                override fun detachPeer(peer: UartSerialPeer) {
                    if (attachedUartPeer === peer) attachedUartPeer = null
                }

                override fun pushRxBytes(bytes: ByteArray) {
                    for (b in bytes) uartRxQueue.addLast(b)
                }

                override fun rxPendingBytes(): Int = uartRxQueue.size
            }
            registeredPorts["soc-gpio.inputs"] = GpioInputPort { port, pin, high ->
                gpioInputs[port to pin] = high
            }
            registeredPorts["soc-gpio.outputs"] = object : GpioOutputPort {
                override fun outputLevel(port: Int, pin: Int): Boolean = true
                override fun outputSequence(port: Int, pin: Int): Long = gpioOutSeq
                override fun addOutputListener(port: Int, pin: Int, listener: (Boolean, Long) -> Unit): AutoCloseable {
                    gpioOutputListeners[port to pin] = listener
                    return AutoCloseable { gpioOutputListeners.remove(port to pin) }
                }
            }
            registeredPorts[ShutterPort.PORT_NAME] = object : ShutterPort {
                override val enabled: Boolean = true
                override val cam1High: Boolean = false
                override val cam2High: Boolean = false
                override val curtainHigh: Boolean = false
                override fun onMotor1PwmChanged(running: Boolean, tick: Long) = Unit
                override fun onMotor2HBridgeChanged(pin7High: Boolean, pin8High: Boolean, tick: Long) = Unit
                override fun onTgActRising(tick: Long) = Unit
                override fun onMechanicalCurtainStroke(tick: Long) = Unit
                override fun nextDeadline(): Long? = null
                override fun advanceToTick(tick: Long): Boolean = false
                override fun telemetry(): ShutterTelemetry = ShutterTelemetry(
                    ShutterMode.IDLE, false, false, false, false, false, 0,
                    0, 0, 0, 0, 0, 0, 0, 0, 4_000L, 125_000L, false, null, null,
                )

                override fun addXSyncListener(listener: (ShutterXSyncEvent) -> Unit): AutoCloseable {
                    xSyncListeners.add(listener)
                    return AutoCloseable { xSyncListeners.remove(listener) }
                }
            }
            registeredPorts["lens"] = object : LensPort {
                override fun parameters(): LensParameters = LensParameters(
                    model = "gf63",
                    focalLengthMm = currentLensFocalMm,
                    aperture = 2.8,
                    focusDistanceM = 2.0,
                    transmission = 0.9,
                    focusBreathing = 0.0,
                )
            }
        }

        override fun dataPath(relative: String): Path = directory.resolve(relative)

        fun driveCs(low: Boolean) {
            gpioOutputListeners[12 to 4]?.invoke(!low, ++gpioOutSeq)
        }

        fun emitXSync(curtain: ShutterXSyncCurtain, mode: ShutterMode = ShutterMode.MECHANICAL) {
            val evt = ShutterXSyncEvent(currentTick, curtain, mode, 4_000L, 125_000L)
            for (l in xSyncListeners.toList()) l(evt)
        }

        fun sendUartFrame(cmd: Int, payload: IntArray = intArrayOf()): List<Int> {
            uartRxQueue.clear()
            val frame = HotShoeUartDevice.encodeFrame(cmd, payload)
            val peer = checkNotNull(attachedUartPeer)
            for (b in frame) peer.onHostTx(b)
            return uartRxQueue.map { it.toInt() and 0xFF }.also { uartRxQueue.clear() }
        }
    }

    private fun createFlash(
        harness: FakeTestHarness,
        overrides: Map<String, Any> = emptyMap(),
    ): Triple<StatefulComponent, SpiPeer, FlashControlPort> {
        val factory = HotShoeFlashFactory()
        val defaults = factory.descriptor.settings.associate { it.key to it.default }
        val comp = assertIs<StatefulComponent>(factory.create(harness, defaults + overrides))
        comp.start()
        val spi = assertNotNull(harness.ports.find(FujifilmHotShoeFlashDevice.SPI_PORT_NAME, SpiPeer::class.java))
        val ctrl = assertNotNull(harness.ports.find(FlashControlPort.PORT_NAME, FlashControlPort::class.java))
        return Triple(comp, spi, ctrl)
    }

    private fun spiReadCmd(harness: FakeTestHarness, spi: SpiPeer, cmd: Int, payloadLen: Int): IntArray {
        harness.driveCs(true)
        val out = IntArray(1 + payloadLen)
        out[0] = spi.exchange(8, cmd, harness.currentTick)
        for (i in 1..payloadLen) {
            out[i] = spi.exchange(8, 0xAA, harness.currentTick)
        }
        harness.driveCs(false)
        return out
    }

    private fun spiWriteCmd(harness: FakeTestHarness, spi: SpiPeer, cmd: Int, payload: IntArray) {
        harness.driveCs(true)
        spi.exchange(8, cmd, harness.currentTick)
        for (b in payload) {
            spi.exchange(8, b, harness.currentTick)
        }
        harness.driveCs(false)
    }

    @Test
    fun crc16CcittMatchesStandardAndFirmwareSelfCheckVectors() {
        val vector = "123456789".encodeToByteArray()
        assertEquals(0x29B1, HotShoeSpiCodec.crc16Ccitt(vector))

        val signed = byteArrayOf(0x9A.toByte(), 0x11, 0x22, 0x33, 0x44, 0x00, 0x00)
        val crc = HotShoeSpiCodec.crc16Ccitt(signed, 0, 5)
        signed[5] = ((crc ushr 8) and 0xFF).toByte()
        signed[6] = (crc and 0xFF).toByte()
        assertEquals(0, HotShoeSpiCodec.crc16Ccitt(signed))
    }

    @Test
    fun uart0ResponderHandlesPresenceStatusMuxMaskAndChecksumFaults() {
        val harness = FakeTestHarness()
        val (comp, _, ctrl) = createFlash(harness, mapOf("profile" to FlashProfile.EF_X500_TTL_HSS.name))

        // 55 00 10 ready poll -> mounted returns payload [1]
        val r10 = harness.sendUartFrame(0x10)
        assertEquals(listOf(0x55, 0x01, 0x10, 0x01, 0xEE), r10)

        // 55 00 20 status poll -> mounted bit7=1, bit2=0 (0x80)
        val r20 = harness.sendUartFrame(0x20)
        assertEquals(0x80, r20[3])
        assertEquals(HotShoeUartDevice.computeChecksum(1, 0x20, intArrayOf(0x80)), r20[4])

        // 55 00 30 handshake -> 0x00
        assertEquals(0x00, harness.sendUartFrame(0x30)[3])

        // 55 01 11 01 mux enable & 55 01 12 1F mask
        assertEquals(0x00, harness.sendUartFrame(0x11, intArrayOf(0x01))[3])
        assertEquals(0x00, harness.sendUartFrame(0x12, intArrayOf(0x1F))[3])
        assertEquals(0x00, harness.sendUartFrame(0x32, intArrayOf(0x03))[3])

        // Checksum corruption fault
        ctrl.setFaults(FlashFaultSpec(uartChecksumErrorRate = 1.0))
        val badReply = harness.sendUartFrame(0x10)
        assertEquals(5, badReply.size)
        val expectedGoodCsum = HotShoeUartDevice.computeChecksum(1, 0x10, intArrayOf(0x01))
        assertEquals(expectedGoodCsum xor 0x01, badReply[4])
        assertTrue(ctrl.telemetry().uartChecksumErrors >= 1L)

        // Packet drop fault
        ctrl.setFaults(FlashFaultSpec(uartPacketDropRate = 1.0))
        assertTrue(harness.sendUartFrame(0x20).isEmpty())
        assertEquals(1L, ctrl.telemetry().uartDrops)

        // Detached state reports ready=0 & status=0x04
        ctrl.setFaults(FlashFaultSpec())
        comp.applySettings(mapOf("profile" to FlashProfile.DETACHED.name))
        assertEquals(0x00, harness.sendUartFrame(0x10)[3])
        assertEquals(0x04, harness.sendUartFrame(0x20)[3])
        comp.close()
    }

    @Test
    fun mode2HandshakeAndPreMainTriggerDrivesGpioAndPhysics() {
        val harness = FakeTestHarness()
        val (comp, spi, ctrl) = createFlash(harness, mapOf("profile" to FlashProfile.EF_X500_TTL_HSS.name))
        val optics = assertNotNull(harness.ports.find(FlashOpticalIlluminationPort.PORT_NAME, FlashOpticalIlluminationPort::class.java))

        assertEquals(true, harness.gpioInputs[12 to 4])
        assertEquals(true, harness.gpioInputs[11 to 10])

        // 1. 0x23 Mode 2 detect: (rx[1] & 0xE0) == 0x40
        val rx23 = spiReadCmd(harness, spi, 0x23, 1)
        assertEquals(0x00, rx23[0])
        assertEquals(0x40, rx23[1] and 0xE0)
        assertEquals(FlashProtocolMode.MODERN_MODE2, ctrl.telemetry().protocolMode)

        // 2. 0x70 status read (12B): byte 0 = 0x50, charge[1:0] = FULL (2)
        val rx70 = spiReadCmd(harness, spi, 0x70, 12)
        assertEquals(0x50, rx70[1])
        assertEquals(2, rx70[2] and 0x03)

        // 3. Capability reads + 0x7A echo verification (FW 0x1245734)
        for ((cmd, len) in listOf(0x74 to 30, 0x75 to 5, 0x78 to 84, 0x77 to 16, 0x7C to 51)) {
            spiReadCmd(harness, spi, cmd, len)
            val echo = spiReadCmd(harness, spi, 0x7A, 1)
            assertEquals(cmd, echo[1], "0x7A must echo last read block command 0x${cmd.toString(16)}")
        }

        // 4. 0x36 [0x17, 0x00] init + 0x3A RMW mode/sync update
        spiWriteCmd(harness, spi, 0x36, intArrayOf(0x17, 0x00))
        val mod7F = IntArray(29)
        mod7F[0] = 0x02 // MANUAL
        spiWriteCmd(harness, spi, 0x3A, mod7F)
        val read7F = spiReadCmd(harness, spi, 0x7F, 29)
        assertEquals(0x02, read7F[1] and 0x07)

        // Reset to TTL for pre-flash + main-flash handshake
        ctrl.configure(mapOf("mode" to FlashMode.TTL.name, "zoomMm" to 85, "autoFollowLensZoom" to false))

        // 5. CRC-checked RX packet 0x97 (len 5 payload -> 6 total bytes) & 0x98 (len 3 payload -> 4 total)
        val rx97 = spiReadCmd(harness, spi, 0x97, 5)
        assertEquals(0, HotShoeSpiCodec.crc16Ccitt(rx97))
        val rx98 = spiReadCmd(harness, spi, 0x98, 3)
        assertEquals(0xA5, rx98[1])
        assertEquals(0, HotShoeSpiCodec.crc16Ccitt(rx98))

        // 6. TTL Pre-flash command via 0x50 (submode 1 / preflash bit)
        harness.currentTick = 100_000L
        spiWriteCmd(harness, spi, 0x50, intArrayOf(0x05, 0x00, 0x00, 0x00, 0x00, 0x40))
        val preEvt = assertNotNull(optics.latestEmission())
        assertEquals(FlashBurstKind.PRE_FLASH, preEvt.kind)
        assertFalse(preEvt.misfired)
        assertTrue(preEvt.energyJoules in 2.0..3.5, "Expected calibrated 1/32 energy of 80J (~2.5J), got ${preEvt.energyJoules}")
        // Trigger completion GPIO(11,10) stays LOW while strobe active, then returns HIGH
        assertEquals(false, harness.gpioInputs[11 to 10])
        val readyTick = assertNotNull(ctrl.nextDeadline())
        harness.currentTick = readyTick
        assertTrue(ctrl.advanceToTick(readyTick))
        assertEquals(true, harness.gpioInputs[11 to 10])

        // 7. Main flash trigger 0x50 (byte 4 bit 6 = 0x40 matching FW 0x1244278)
        harness.currentTick += 500_000L
        spiWriteCmd(harness, spi, 0x50, intArrayOf(0x00, 0x00, 0x00, 0x00, 0x40, 0x00))
        val mainEvt = assertNotNull(optics.latestEmission())
        assertEquals(FlashBurstKind.MAIN_FLASH, mainEvt.kind)
        assertEquals(1L, ctrl.telemetry().preFlashesFired)
        assertEquals(1L, ctrl.telemetry().mainFlashesFired)
        comp.close()
    }

    @Test
    fun mode1LegacyAndManualXSyncOnlyProtocolsBehaveAuthentically() {
        val harness = FakeTestHarness()
        val (comp, spi, ctrl) = createFlash(harness, mapOf("profile" to FlashProfile.EF_42_LEGACY.name))

        val rx23 = spiReadCmd(harness, spi, 0x23, 1)
        assertEquals(0x00, rx23[1] and 0xE0, "EF-42 uses Mode 1 ([7:5]==0x00)")
        assertEquals(0x02, rx23[1] and 0x0F)

        val rx20 = spiReadCmd(harness, spi, 0x20, 8)
        assertEquals(2, rx20[5] and 0x03) // charge FULL

        harness.currentTick = 50_000L
        spiWriteCmd(harness, spi, 0x03, intArrayOf(4)) // zoom 50mm
        spiWriteCmd(harness, spi, 0x02, intArrayOf(0x00, 108, 0x02)) // Manual 1/1 trigger
        assertEquals(1L, ctrl.telemetry().mainFlashesFired)

        // MANUAL_XSYNC_ONLY: passive center-pin strobe with no digital bus
        comp.applySettings(mapOf("profile" to FlashProfile.MANUAL_XSYNC_ONLY.name, "manualPowerRatio" to 0.25))
        assertEquals(0xFF, spi.exchange(8, 0x23, harness.currentTick))
        assertEquals(false, harness.gpioInputs[12 to 4])
        harness.currentTick += 5_400_000L // recharge a bit
        ctrl.forceRechargeFull()
        harness.currentTick += 10_000L
        harness.emitXSync(ShutterXSyncCurtain.FRONT_CURTAIN_OPEN, ShutterMode.MECHANICAL)
        assertEquals(2L, ctrl.telemetry().mainFlashesFired)
        comp.close()
    }

    @Test
    fun capacitorRcRechargeQuenchHssZoomBounceAndThermalLockoutWorkAccurately() {
        val harness = FakeTestHarness()
        val (comp, _, ctrl) = createFlash(
            harness,
            mapOf(
                "profile" to FlashProfile.EF_X500_TTL_HSS.name,
                "mode" to FlashMode.MANUAL.name,
                "manualPowerRatio" to 1.0,
                "autoFollowLensZoom" to true,
            ),
        )
        val optics = assertNotNull(harness.ports.find(FlashOpticalIlluminationPort.PORT_NAME, FlashOpticalIlluminationPort::class.java))

        // Auto-follow lens zoom (63mm lens) -> effective GN scales with sqrt(63/105)
        val eFull = ctrl.triggerTestFlash(isPreFlash = false)
        assertEquals(63, eFull.zoomMm)
        assertTrue(eFull.quenchDurationUs in 2_000.0..2_600.0, "1/1 IGBT quench should be ~2.4ms: ${eFull.quenchDurationUs}")
        assertEquals(FlashChargeState.EMPTY, ctrl.telemetry().chargeState, "96% dump leaves <50% V_cap (EMPTY)")
        assertEquals(false, harness.gpioInputs[11 to 10])

        // Advance RC time by 1.2 seconds (48% of 2.5s recycle) -> should cross EMPTY(0.50) into HALF!
        harness.currentTick += 1_200_000L * 54L
        val tMid = ctrl.telemetry()
        assertEquals(FlashChargeState.HALF, tMid.chargeState, "Fraction=${tMid.chargeFraction}")

        // Advance another 1.6 seconds (total 2.8s > 2.5s nominal recycle) -> FULL!
        harness.currentTick += 1_600_000L * 54L
        assertEquals(FlashChargeState.FULL, ctrl.telemetry().chargeState)
        assertEquals(true, harness.gpioInputs[11 to 10])

        // HSS/FP mode + 1/128 quench check + ceiling bounce attenuation
        ctrl.configure(
            mapOf(
                "syncMode" to FlashSyncMode.HSS_FP.name,
                "headPitchDeg" to 60.0,
                "autoFollowLensZoom" to false,
                "zoomMm" to 105,
            ),
        )
        val hssEvt = ctrl.triggerTestFlash(isPreFlash = false)
        assertTrue(hssEvt.isHssTrain)
        assertTrue(hssEvt.durationUs >= 5_000.0)
        assertEquals(40_000.0, hssEvt.hssFrequencyHz)
        assertTrue(hssEvt.bounceAttenuation < 0.70)
        assertTrue(hssEvt.effectiveGuideNumberMeters < 50.0 * 0.65)
        assertEquals(listOf(hssEvt), optics.emissionsOverlapping(hssEvt.startTick, hssEvt.startTick + 10_000L))

        // Rapid consecutive full blasts trip thermal lockout (>= 95 °C)
        ctrl.configure(mapOf("syncMode" to FlashSyncMode.FRONT_CURTAIN.name, "headPitchDeg" to 0.0))
        repeat(4) {
            ctrl.forceRechargeFull()
            harness.currentTick += 100L
            // Force without resetting temp: actually charge via virtual clock!
        }
        // Step natural RC recycles at 3s intervals to build real tube heat > 95C
        repeat(4) {
            harness.currentTick += 4_000_000L * 54L
            ctrl.triggerTestFlash(isPreFlash = false)
        }
        assertTrue(ctrl.telemetry().thermalLockout, "Temp=${ctrl.telemetry().tubeTemperatureC}")
        val lockedOutShot = ctrl.triggerTestFlash(isPreFlash = false)
        assertTrue(lockedOutShot.misfired, "Thermal lockout must inhibit xenon ignition")
        // Cool down 60 seconds -> unlocks cleanly
        harness.currentTick += 60_000_000L * 54L
        assertFalse(ctrl.telemetry().thermalLockout)
        comp.close()
    }

    @Test
    fun allDeterministicFaultModesAreReproducibleAndSaveRestoreCleanly() {
        val harness = FakeTestHarness()
        val (comp, spi, ctrl) = createFlash(harness, mapOf("profile" to FlashProfile.EF_X500_TTL_HSS.name))

        // 1. Main misfire & Pre-flash misfire
        ctrl.setFaults(FlashFaultSpec(seed = 1234L, mainMisfireRate = 1.0))
        val darkMain = ctrl.triggerTestFlash(isPreFlash = false)
        assertTrue(darkMain.misfired)
        assertEquals(0.0, darkMain.energyJoules)

        ctrl.setFaults(FlashFaultSpec(seed = 1234L, preFlashMisfireRate = 1.0))
        val darkPre = ctrl.triggerTestFlash(isPreFlash = true)
        assertTrue(darkPre.misfired)
        val goodMain = ctrl.triggerTestFlash(isPreFlash = false)
        assertFalse(goodMain.misfired)
        assertTrue(goodMain.energyJoules > 50.0)

        // 2. SPI drop & CRC corruption
        ctrl.forceRechargeFull()
        ctrl.setFaults(FlashFaultSpec(spiPacketDropRate = 1.0))
        assertEquals(0xFF, spiReadCmd(harness, spi, 0x23, 1)[1])
        assertEquals(1L, ctrl.telemetry().spiDrops)

        ctrl.setFaults(FlashFaultSpec(spiCrcErrorRate = 1.0))
        spiReadCmd(harness, spi, 0x74, 30)
        val badEcho = spiReadCmd(harness, spi, 0x7A, 1)
        assertEquals(0x74 xor 0x01, badEcho[1])

        // 3. Ready stall + extra recycle delay keeps GPIO(11,10) LOW
        ctrl.forceRechargeFull()
        ctrl.setFaults(FlashFaultSpec(readyStallRate = 1.0, extraRecycleDelayMs = 600.0))
        ctrl.triggerTestFlash(isPreFlash = false)
        assertEquals(false, harness.gpioInputs[11 to 10])
        harness.currentTick += 100_000L * 54L // only 100ms elapsed (< 600ms stall)
        ctrl.advanceToTick(harness.currentTick)
        assertEquals(false, harness.gpioInputs[11 to 10])

        // 4. Sync offset & deterministic jitter
        ctrl.forceRechargeFull()
        ctrl.setFaults(FlashFaultSpec(seed = 777L, syncOffsetUs = 1_500.0, syncJitterUs = 200.0))
        val nominalTick = harness.currentTick + 10_000L
        harness.currentTick = nominalTick
        harness.emitXSync(ShutterXSyncCurtain.REAR_CURTAIN_START) // should NOT fire in FRONT_CURTAIN
        val countBeforeFront = ctrl.telemetry().mainFlashesFired
        harness.emitXSync(ShutterXSyncCurtain.FRONT_CURTAIN_OPEN)
        assertEquals(countBeforeFront + 1L, ctrl.telemetry().mainFlashesFired)
        val shiftedEvt = assertNotNull(ctrl.telemetry().lastEmission)
        assertEquals(nominalTick, shiftedEvt.nominalTriggerTick)
        val deltaUs = (shiftedEvt.startTick - nominalTick) / 54.0
        assertTrue(deltaUs in 1_299.0..1_701.0, "Expected 1500 ± 200 us, got $deltaUs us")

        // 5. Contact bounce transiently drops GPIO(12,4) and recovers after 10 ms
        ctrl.setFaults(FlashFaultSpec(contactBounceRate = 1.0))
        assertEquals(0xFF, spi.exchange(8, 0x23, harness.currentTick))
        assertEquals(false, harness.gpioInputs[12 to 4])
        assertTrue(ctrl.telemetry().contactBounces >= 1L)
        ctrl.setFaults(FlashFaultSpec()) // clear bounce rate before recovery check
        harness.currentTick += 600_000L // > 10 ms bounce window
        ctrl.advanceToTick(harness.currentTick)
        assertEquals(true, harness.gpioInputs[12 to 4])

        // 6. Snapshot round-trip
        val savedSnap = comp.saveSnapshot()
        val harness2 = FakeTestHarness().apply { currentTick = harness.currentTick }
        val (restoredComp, _, restoredCtrl) = createFlash(harness2)
        restoredComp.restoreSnapshot(savedSnap)
        assertEquals(ctrl.telemetry().profile, restoredCtrl.telemetry().profile)
        assertEquals(ctrl.telemetry().capacitorVoltageV, restoredCtrl.telemetry().capacitorVoltageV, 1e-6)
        assertEquals(ctrl.telemetry().mainFlashesFired, restoredCtrl.telemetry().mainFlashesFired)
        assertEquals(savedSnap["device"], restoredComp.saveSnapshot()["device"])

        comp.close()
        restoredComp.close()
    }
}
