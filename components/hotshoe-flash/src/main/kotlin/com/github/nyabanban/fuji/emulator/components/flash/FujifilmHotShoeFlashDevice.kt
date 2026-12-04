package com.github.nyabanban.fuji.emulator.components.flash

import com.github.nyabanban.fuji.emulator.api.FlashChargeState
import com.github.nyabanban.fuji.emulator.api.FlashControlPort
import com.github.nyabanban.fuji.emulator.api.FlashEmissionEvent
import com.github.nyabanban.fuji.emulator.api.FlashFaultSpec
import com.github.nyabanban.fuji.emulator.api.FlashMode
import com.github.nyabanban.fuji.emulator.api.FlashOpticalIlluminationPort
import com.github.nyabanban.fuji.emulator.api.FlashProfile
import com.github.nyabanban.fuji.emulator.api.FlashProtocolMode
import com.github.nyabanban.fuji.emulator.api.FlashSyncMode
import com.github.nyabanban.fuji.emulator.api.FlashTelemetry
import com.github.nyabanban.fuji.emulator.api.GpioInputPort
import com.github.nyabanban.fuji.emulator.api.GpioOutputPort
import com.github.nyabanban.fuji.emulator.api.LensPort
import com.github.nyabanban.fuji.emulator.api.ShutterMode
import com.github.nyabanban.fuji.emulator.api.ShutterPort
import com.github.nyabanban.fuji.emulator.api.ShutterXSyncCurtain
import com.github.nyabanban.fuji.emulator.api.ShutterXSyncEvent
import com.github.nyabanban.fuji.emulator.api.SpiPeer
import com.github.nyabanban.fuji.emulator.api.UartSerialPort

/**
 * Integrated GFX100S hot-shoe flash controller uniting:
 * - Primary TTL/HSS serial bus (`SPI3` `0xFFF35000` -> [HotShoeSpiCodec])
 * - Auxiliary shoe controller bus (`UART0` `0xFFF39000` -> [HotShoeUartDevice])
 * - Discrete GPIO hardware handshake (`GPIO(12,4)` shoe attach/CS & `GPIO(11,10)` Ready/CLK-ACK/trigger pulse)
 * - Focal-plane / EFCS / Electronic Shutter X-Sync hook (`ShutterPort.addXSyncListener`)
 * - Optional lens focal-length zoom tracking (`LensPort`)
 * - Electromechanical physics + deterministic fault injection (`FlashPhysicsEngine`)
 */
class FujifilmHotShoeFlashDevice(
    initialConfig: HotShoeFlashConfig,
    initialFaults: FlashFaultConfig,
    private val tickProvider: () -> Long,
    private val onStateSynced: ((HotShoeFlashConfig, FlashFaultConfig) -> Unit)? = null,
) : SpiPeer, FlashControlPort {
    val faultRng = DeterministicFaultRng(initialFaults.seed)
    val emissionBus = FlashOpticalEmissionBus()
    val physics = FlashPhysicsEngine(initialConfig, initialFaults, faultRng, emissionBus)

    private var uartPort: UartSerialPort? = null
    private var gpioInputs: GpioInputPort? = null
    private var gpioOutputs: GpioOutputPort? = null
    private var gpio12Pin4Listener: AutoCloseable? = null
    private var shutterSyncSubscription: AutoCloseable? = null
    private var lensPortProvider: (() -> LensPort?)? = null

    private var spiProtocolMode: FlashProtocolMode = initialConfig.unitSpec.protocolMode
    private var armedMainFlash: Boolean = false
    private var armedPowerRatio: Double = initialConfig.manualPowerRatio
    private var armedSyncMode: FlashSyncMode = initialConfig.effectiveSyncMode()
    private var lastExposureDurationUs: Long = DEFAULT_EXPOSURE_US

    private var bounceOpenUntilTick: Long = -1L
    private var contactBounces: Long = 0L
    private var lastDrivenGpio12Pin4: Boolean? = null
    private var lastDrivenGpio11Pin10: Boolean? = null

    val uart = HotShoeUartDevice(
        faultRng = faultRng,
        rxSink = { bytes -> uartPort?.pushRxBytes(bytes) },
        faultsProvider = { physics.faults },
        isMountedProvider = { isShoeMountedNow(tickProvider()) },
    )

    val spi = HotShoeSpiCodec(
        faultRng = faultRng,
        host = object : HotShoeSpiHost {
            override fun currentConfig(): HotShoeFlashConfig = physics.config
            override fun currentFaults(): FlashFaultConfig = physics.faults
            override fun currentChargeState(): FlashChargeState = physics.chargeState
            override fun isBusActive(): Boolean = isDigitalBusMountedNow(tickProvider())
            override fun isReadyForSpi(tick: Long): Boolean = isReadyHandshakeNow(tick)
            override fun isTriggerBusy(tick: Long): Boolean = physics.isTriggerBusy(tick)
            override fun effectiveZoomMm(): Int = physics.config.resolveZoomMm(lensPortProvider?.invoke()?.parameters()?.focalLengthMm)
            override fun onSpiProtocolInitialized(mode: FlashProtocolMode) {
                spiProtocolMode = mode
            }

            override fun onSpiSettingsUpdated(
                mode: FlashMode?,
                syncMode: FlashSyncMode?,
                fecEv: Double?,
                zoomMm: Int?,
                manualPowerRatio: Double?,
            ) {
                val cur = physics.config
                val next = cur.copy(
                    mode = mode ?: cur.mode,
                    syncMode = syncMode ?: cur.syncMode,
                    fecEv = fecEv ?: cur.fecEv,
                    zoomMm = zoomMm ?: cur.zoomMm,
                    manualPowerRatio = manualPowerRatio ?: cur.manualPowerRatio,
                )
                if (next != cur) {
                    physics.updateConfig(next, tickProvider())
                    onStateSynced?.invoke(next, physics.faults)
                }
            }

            override fun onSpiPreFlashTriggered(powerRatio: Double, tick: Long) {
                val lensMm = lensPortProvider?.invoke()?.parameters()?.focalLengthMm
                physics.firePreFlash(tick, lensMm)
                syncGpioPins(tick)
            }

            override fun onSpiMainFlashCommand(powerRatio: Double, syncMode: FlashSyncMode, fireNow: Boolean, tick: Long) {
                armedMainFlash = !fireNow
                armedPowerRatio = powerRatio
                armedSyncMode = syncMode
                if (fireNow) {
                    val lensMm = lensPortProvider?.invoke()?.parameters()?.focalLengthMm
                    physics.fireMainFlash(
                        nominalTick = tick,
                        requestedPowerRatio = computeRequestedMainPower(powerRatio),
                        ttlAdjustEv = if (physics.config.effectiveFlashMode() == FlashMode.TTL) physics.config.fecEv else 0.0,
                        requestedSync = syncMode,
                        lensFocalLengthMm = lensMm,
                        curtainTravelUs = FlashPhysicsEngine.DEFAULT_CURTAIN_TRAVEL_US,
                        exposureUs = lastExposureDurationUs,
                    )
                    syncGpioPins(tick)
                }
            }
        },
    )

    val opticsPort: FlashOpticalIlluminationPort get() = emissionBus

    fun attachBuses(
        uart: UartSerialPort?,
        gpioIn: GpioInputPort?,
        gpioOut: GpioOutputPort?,
        shutter: ShutterPort?,
        lensProvider: (() -> LensPort?)?,
    ) {
        detachBuses()
        uartPort = uart
        gpioInputs = gpioIn
        gpioOutputs = gpioOut
        lensPortProvider = lensProvider

        uart?.attachPeer(this.uart)
        gpio12Pin4Listener = gpioOut?.addOutputListener(GPIO_ATTACH_BANK, GPIO_ATTACH_PIN) { high, _ ->
            // FW pulls GPIO(12,4) LOW as SPI3 chip-select/strobe
            spi.onChipSelectActive(activeLow = !high)
        }
        shutterSyncSubscription = shutter?.addXSyncListener(::onShutterXSync)
        syncGpioPins(tickProvider())
    }

    fun detachBuses() {
        shutterSyncSubscription?.close()
        shutterSyncSubscription = null
        gpio12Pin4Listener?.close()
        gpio12Pin4Listener = null
        uartPort?.detachPeer(this.uart)
        uartPort = null
        gpioInputs = null
        gpioOutputs = null
        lensPortProvider = null
        lastDrivenGpio12Pin4 = null
        lastDrivenGpio11Pin10 = null
    }

    private fun isShoeMountedNow(tick: Long): Boolean {
        if (physics.config.profile == FlashProfile.DETACHED) return false
        if (tick < bounceOpenUntilTick) return false
        return true
    }

    private fun isDigitalBusMountedNow(tick: Long): Boolean =
        isShoeMountedNow(tick) && physics.config.unitSpec.protocolMode != FlashProtocolMode.NONE

    private fun isReadyHandshakeNow(tick: Long): Boolean {
        if (!isDigitalBusMountedNow(tick)) return false
        return physics.isReadyToFire(tick)
    }

    private fun maybeTriggerContactBounce(tick: Long) {
        val rate = physics.faults.contactBounceRate
        if (rate <= 0.0 || physics.config.profile == FlashProfile.DETACHED) return
        if (tick < bounceOpenUntilTick) return
        if (faultRng.roll(rate)) {
            contactBounces++
            bounceOpenUntilTick = tick + DEFAULT_BOUNCE_DURATION_TICKS
        }
    }

    fun syncGpioPins(tick: Long): Boolean {
        val g12 = isShoeMountedNow(tick) && physics.config.profile != FlashProfile.MANUAL_XSYNC_ONLY
        val g11 = isReadyHandshakeNow(tick)
        var changed = false
        val inPort = gpioInputs
        if (lastDrivenGpio12Pin4 != g12) {
            lastDrivenGpio12Pin4 = g12
            inPort?.setInputLevel(GPIO_ATTACH_BANK, GPIO_ATTACH_PIN, g12)
            changed = true
        }
        if (lastDrivenGpio11Pin10 != g11) {
            lastDrivenGpio11Pin10 = g11
            inPort?.setInputLevel(GPIO_READY_BANK, GPIO_READY_PIN, g11)
            changed = true
        }
        return changed
    }

    override fun exchange(bits: Int, tx: Int, tick: Long): Int {
        physics.advanceToTick(tick)
        maybeTriggerContactBounce(tick)
        syncGpioPins(tick)
        val rx = spi.exchangeByte(bits, tx, tick)
        syncGpioPins(tick)
        return rx
    }

    private fun computeRequestedMainPower(fallbackPower: Double): Double = when (physics.config.effectiveFlashMode()) {
        FlashMode.MANUAL, FlashMode.MULTI -> physics.config.manualPowerRatio
        FlashMode.TTL -> fallbackPower.coerceIn(physics.config.unitSpec.minPowerRatio, 1.0)
        FlashMode.OFF -> 0.0
    }

    private fun onShutterXSync(event: ShutterXSyncEvent) {
        physics.advanceToTick(event.tick)
        val cfg = physics.config
        if (!isShoeMountedNow(event.tick) || cfg.effectiveFlashMode() == FlashMode.OFF) {
            syncGpioPins(event.tick)
            return
        }
        val activeSync = if (armedMainFlash) armedSyncMode else cfg.effectiveSyncMode()
        // LiveView continuous electronic TG_ACT pulses must not fire un-armed flash strokes;
        // real GFX100S X-sync triggers on mechanical/EFCS curtains or SPI3 0x32 armed frames.
        val isDigitalEsArmed = event.curtain == ShutterXSyncCurtain.ELECTRONIC_EXPOSURE_START && armedMainFlash
        val shouldFire = when {
            cfg.profile == FlashProfile.MANUAL_XSYNC_ONLY -> {
                event.curtain == ShutterXSyncCurtain.FRONT_CURTAIN_OPEN
            }
            activeSync == FlashSyncMode.HSS_FP -> {
                event.curtain == ShutterXSyncCurtain.FRONT_CURTAIN_START ||
                    (event.mode != ShutterMode.MECHANICAL && event.curtain == ShutterXSyncCurtain.FRONT_CURTAIN_OPEN) ||
                    isDigitalEsArmed
            }
            activeSync == FlashSyncMode.REAR_CURTAIN -> {
                event.curtain == ShutterXSyncCurtain.REAR_CURTAIN_START || isDigitalEsArmed
            }
            else -> {
                event.curtain == ShutterXSyncCurtain.FRONT_CURTAIN_OPEN || isDigitalEsArmed
            }
        }
        if (shouldFire) {
            val basePower = if (armedMainFlash) armedPowerRatio else cfg.manualPowerRatio
            val requestedPower = computeRequestedMainPower(basePower)
            armedMainFlash = false
            val lensMm = lensPortProvider?.invoke()?.parameters()?.focalLengthMm
            physics.fireMainFlash(
                nominalTick = event.tick,
                requestedPowerRatio = requestedPower,
                ttlAdjustEv = if (cfg.effectiveFlashMode() == FlashMode.TTL) cfg.fecEv else 0.0,
                requestedSync = activeSync,
                lensFocalLengthMm = lensMm,
                curtainTravelUs = event.curtainTravelUs,
                exposureUs = lastExposureDurationUs,
            )
            syncGpioPins(event.tick)
        }
    }

    fun applyValidatedConfig(nextConfig: HotShoeFlashConfig, nextFaults: FlashFaultConfig) {
        val tick = tickProvider()
        val profileChanged = physics.config.profile != nextConfig.profile
        physics.updateFaults(nextFaults)
        physics.updateConfig(nextConfig, tick)
        spiProtocolMode = nextConfig.unitSpec.protocolMode
        if (profileChanged) {
            armedMainFlash = false
            bounceOpenUntilTick = -1L
            spi.reset()
        } else {
            spi.notifyConfigChanged()
        }
        onStateSynced?.invoke(nextConfig, nextFaults)
        syncGpioPins(tick)
    }

    override fun telemetry(): FlashTelemetry {
        val tick = tickProvider()
        physics.advanceToTick(tick)
        syncGpioPins(tick)
        val cfg = physics.config
        val spec = cfg.unitSpec
        val lensMm = lensPortProvider?.invoke()?.parameters()?.focalLengthMm
        val effZoom = cfg.resolveZoomMm(lensMm)
        val effSync = cfg.effectiveSyncMode()
        return FlashTelemetry(
            profile = cfg.profile,
            attached = isShoeMountedNow(tick),
            uartReady = uart.muxEnabled || isShoeMountedNow(tick),
            protocolMode = spiProtocolMode,
            mode = cfg.effectiveFlashMode(),
            syncMode = effSync,
            manualPowerRatio = cfg.manualPowerRatio,
            fecEv = cfg.fecEv,
            zoomMm = cfg.zoomMm,
            autoFollowLensZoom = cfg.autoFollowLensZoom,
            effectiveZoomMm = effZoom,
            guideNumberIso100At105mm = cfg.effectiveGuideNumberAt105mm,
            effectiveGuideNumber = physics.computeEffectiveGuideNumber(lensMm),
            colorTempKelvin = cfg.colorTempKelvin,
            headPitchDeg = cfg.headPitchDeg,
            chargeState = physics.chargeState,
            chargeFraction = physics.chargeFraction,
            capacitorVoltageV = physics.capacitorVoltageV,
            maxVoltageV = spec.maxVoltageV,
            tubeTemperatureC = physics.tubeTemperatureC,
            thermalLockout = physics.thermalLockout,
            multiCount = cfg.multiCount,
            multiFrequencyHz = cfg.multiFrequencyHz,
            gpio12Pin4High = lastDrivenGpio12Pin4 ?: false,
            gpio11Pin10Ready = lastDrivenGpio11Pin10 ?: false,
            hssActive = effSync == FlashSyncMode.HSS_FP && spec.supportsHss,
            preFlashesFired = physics.preFlashesFired,
            mainFlashesFired = physics.mainFlashesFired,
            misfires = physics.misfires,
            spiTransactions = spi.totalTransactions,
            spiCrcErrors = spi.injectedCrcErrors + spi.observedChecksumFailures,
            spiDrops = spi.injectedDrops,
            uartFramesReceived = uart.framesReceived,
            uartChecksumErrors = uart.injectedChecksumErrors + uart.txChecksumErrors,
            uartDrops = uart.injectedDrops,
            contactBounces = contactBounces,
            syncOffsetAppliedUs = physics.lastSyncOffsetAppliedUs,
            lastEmission = emissionBus.latestEmission(),
            faults = physics.faults.toSpec(),
        )
    }

    override fun configure(changes: Map<String, Any>) {
        val merged = physics.config.toScalarMap(physics.faults) + changes
        val normalized = HotShoeFlashConfig.normalizeConfig(merged)
        applyValidatedConfig(HotShoeFlashConfig.fromMap(normalized), FlashFaultConfig.fromMap(normalized))
    }

    override fun setFaults(faults: FlashFaultSpec) {
        val nextFaults = FlashFaultConfig.fromSpec(faults)
        physics.updateFaults(nextFaults)
        onStateSynced?.invoke(physics.config, nextFaults)
        syncGpioPins(tickProvider())
    }

    override fun triggerTestFlash(isPreFlash: Boolean): FlashEmissionEvent {
        val tick = tickProvider()
        val lensMm = lensPortProvider?.invoke()?.parameters()?.focalLengthMm
        val evt = if (isPreFlash) {
            physics.firePreFlash(tick, lensMm)
        } else {
            val cfg = physics.config
            physics.fireMainFlash(
                nominalTick = tick,
                requestedPowerRatio = computeRequestedMainPower(cfg.manualPowerRatio),
                ttlAdjustEv = if (cfg.effectiveFlashMode() == FlashMode.TTL) cfg.fecEv else 0.0,
                requestedSync = cfg.effectiveSyncMode(),
                lensFocalLengthMm = lensMm,
                curtainTravelUs = FlashPhysicsEngine.DEFAULT_CURTAIN_TRAVEL_US,
                exposureUs = lastExposureDurationUs,
            )
        }
        syncGpioPins(tick)
        return evt
    }

    override fun forceRechargeFull() {
        val tick = tickProvider()
        physics.forceRechargeFull(tick)
        bounceOpenUntilTick = -1L
        syncGpioPins(tick)
    }

    override fun nextDeadline(): Long? {
        if (physics.config.profile == FlashProfile.DETACHED) return null
        val tick = tickProvider()
        var earliest = physics.nextPhysicsDeadline(tick)
        if (bounceOpenUntilTick > tick && (earliest == null || bounceOpenUntilTick < earliest)) {
            earliest = bounceOpenUntilTick
        }
        return earliest
    }

    override fun advanceToTick(tick: Long): Boolean {
        if (physics.config.profile == FlashProfile.DETACHED && lastDrivenGpio12Pin4 != true && lastDrivenGpio11Pin10 != true) {
            return false
        }
        physics.advanceToTick(tick)
        return syncGpioPins(tick)
    }

    fun saveSnapshot(): Map<String, Any?> {
        val (rngState, rngSteps) = faultRng.snapshotState()
        return linkedMapOf(
            "spiProtocolMode" to spiProtocolMode.name,
            "armedMainFlash" to armedMainFlash,
            "armedPowerRatio" to armedPowerRatio,
            "armedSyncMode" to armedSyncMode.name,
            "lastExposureDurationUs" to lastExposureDurationUs,
            "bounceOpenUntilTick" to bounceOpenUntilTick,
            "contactBounces" to contactBounces,
            "rngState" to rngState,
            "rngSteps" to rngSteps,
            "physics" to physics.saveSnapshot(),
            "uart" to uart.saveSnapshot(),
            "spi" to spi.saveSnapshot(),
            "emissionRevision" to emissionBus.currentRevision(),
        )
    }

    fun restoreSnapshot(raw: Any?) {
        val map = raw as? Map<*, *> ?: throw IllegalArgumentException("Missing hotshoe-flash device snapshot")
        spiProtocolMode = FlashProtocolMode.valueOf(map["spiProtocolMode"] as String)
        armedMainFlash = map["armedMainFlash"] as Boolean
        armedPowerRatio = (map["armedPowerRatio"] as Number).toDouble()
        armedSyncMode = FlashSyncMode.valueOf(map["armedSyncMode"] as String)
        lastExposureDurationUs = (map["lastExposureDurationUs"] as Number).toLong()
        bounceOpenUntilTick = (map["bounceOpenUntilTick"] as Number).toLong()
        contactBounces = (map["contactBounces"] as Number).toLong()
        faultRng.restoreState(
            savedState = (map["rngState"] as Number).toLong(),
            savedSteps = (map["rngSteps"] as Number).toLong(),
        )
        physics.restoreSnapshot(map["physics"])
        uart.restoreSnapshot(map["uart"])
        spi.restoreSnapshot(map["spi"])
        emissionBus.restoreEvents(emptyList(), (map["emissionRevision"] as Number).toLong())
        syncGpioPins(tickProvider())
    }

    companion object {
        const val SPI_PORT_NAME = "hotshoe-flash.spi"
        const val GPIO_ATTACH_BANK = 12
        const val GPIO_ATTACH_PIN = 4
        const val GPIO_READY_BANK = 11
        const val GPIO_READY_PIN = 10
        const val DEFAULT_UART_PORT = "soc-uart.uart0.serial"
        private const val DEFAULT_EXPOSURE_US = 8_000L
        private const val DEFAULT_BOUNCE_DURATION_TICKS = 540_000L // 10 ms @ 54 MHz
    }
}
