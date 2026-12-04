package com.github.nyabanban.fuji.emulator.components.flash

import com.github.nyabanban.fuji.emulator.api.ComponentContext
import com.github.nyabanban.fuji.emulator.api.ComponentDescriptor
import com.github.nyabanban.fuji.emulator.api.ComponentFactory
import com.github.nyabanban.fuji.emulator.api.FlashControlPort
import com.github.nyabanban.fuji.emulator.api.FlashOpticalIlluminationPort
import com.github.nyabanban.fuji.emulator.api.GpioInputPort
import com.github.nyabanban.fuji.emulator.api.GpioOutputPort
import com.github.nyabanban.fuji.emulator.api.HardwareComponent
import com.github.nyabanban.fuji.emulator.api.LensPort
import com.github.nyabanban.fuji.emulator.api.ScalarComponent
import com.github.nyabanban.fuji.emulator.api.ShutterPort
import com.github.nyabanban.fuji.emulator.api.SpiPeer
import com.github.nyabanban.fuji.emulator.api.StatefulComponent
import com.github.nyabanban.fuji.emulator.api.UartSerialPort

/**
 * Standalone Fujifilm GFX100S hot-shoe external flash hardware component (`:components:hotshoe-flash`).
 *
 * Registers:
 * - `hotshoe-flash.spi` ([SpiPeer]) for `SPI3` (`0xFFF35000`, Mode 1 & Mode 2 protocol)
 * - `hotshoe-flash.optics` ([FlashOpticalIlluminationPort]) for Phase 3 CMOS optical illumination
 * - `hotshoe-flash.control` ([FlashControlPort]) for Desktop UI, CLI, HTTP telemetry & fault injection
 *
 * Attaches cleanly on `start()` to optional `soc-uart.uart0.serial` ([UartSerialPort]),
 * `soc-gpio.inputs` / `soc-gpio.outputs` (`GPIO(12,4)` / `GPIO(11,10)`), `shutter.mechanism`
 * ([ShutterPort]), and `lens` ([LensPort]). Defaults to `DETACHED` so existing workflows remain
 * unaffected when no flash is mounted.
 */
class HotShoeFlashFactory : ComponentFactory {
    override val descriptor: ComponentDescriptor = HotShoeFlashConfig.DESCRIPTOR

    override fun create(context: ComponentContext, config: Map<String, Any>): HardwareComponent =
        FlashComponent(context, HotShoeFlashConfig.normalizeConfig(config))

    private class FlashComponent(
        context: ComponentContext,
        config: Map<String, Any>,
    ) : ScalarComponent("hotshoe-flash", context, config), StatefulComponent {
        private var closed = false
        private var syncingScalars = false
        private val device = FujifilmHotShoeFlashDevice(
            initialConfig = HotShoeFlashConfig.fromMap(values),
            initialFaults = FlashFaultConfig.fromMap(values),
            tickProvider = { context.clock.ticks() },
            onStateSynced = { cfg, faults ->
                if (!syncingScalars) {
                    values = cfg.toScalarMap(faults)
                }
            },
        )

        init {
            context.ports.register(id, FujifilmHotShoeFlashDevice.SPI_PORT_NAME, SpiPeer::class.java, device)
            context.ports.register(id, FlashOpticalIlluminationPort.PORT_NAME, FlashOpticalIlluminationPort::class.java, device.opticsPort)
            context.ports.register(id, FlashControlPort.PORT_NAME, FlashControlPort::class.java, device)
        }

        override fun start() {
            check(!closed) { "hotshoe-flash closed" }
            device.attachBuses(
                uart = context.ports.find(FujifilmHotShoeFlashDevice.DEFAULT_UART_PORT, UartSerialPort::class.java),
                gpioIn = context.ports.find("soc-gpio.inputs", GpioInputPort::class.java),
                gpioOut = context.ports.find("soc-gpio.outputs", GpioOutputPort::class.java),
                shutter = context.ports.find(ShutterPort.PORT_NAME, ShutterPort::class.java),
                lensProvider = { context.ports.find("lens", LensPort::class.java) },
            )
        }

        override fun validateSettings(settings: Map<String, Any>) {
            check(!closed) { "hotshoe-flash closed" }
            val merged = HotShoeFlashConfig.normalizeConfig(values + settings)
            HotShoeFlashConfig.fromMap(merged)
            FlashFaultConfig.fromMap(merged)
        }

        override fun applySettings(settings: Map<String, Any>) {
            check(!closed) { "hotshoe-flash closed" }
            val normalized = HotShoeFlashConfig.normalizeConfig(values + settings)
            syncingScalars = true
            try {
                super.applySettings(normalized)
                device.applyValidatedConfig(
                    nextConfig = HotShoeFlashConfig.fromMap(values),
                    nextFaults = FlashFaultConfig.fromMap(values),
                )
            } finally {
                syncingScalars = false
            }
        }

        override fun state(): Map<String, Any?> {
            val t = device.telemetry()
            val last = t.lastEmission?.let { e ->
                linkedMapOf<String, Any?>(
                    "sequence" to e.sequence,
                    "kind" to e.kind.name,
                    "syncMode" to e.syncMode.name,
                    "startTick" to e.startTick,
                    "nominalTriggerTick" to e.nominalTriggerTick,
                    "durationUs" to e.durationUs,
                    "quenchDurationUs" to e.quenchDurationUs,
                    "isHssTrain" to e.isHssTrain,
                    "hssFrequencyHz" to e.hssFrequencyHz,
                    "energyJoules" to e.energyJoules,
                    "powerRatio" to e.powerRatio,
                    "effectiveGuideNumberMeters" to e.effectiveGuideNumberMeters,
                    "beamHalfAngleDeg" to e.beamHalfAngleDeg,
                    "zoomMm" to e.zoomMm,
                    "headPitchDeg" to e.headPitchDeg,
                    "bounceAttenuation" to e.bounceAttenuation,
                    "colorTempKelvin" to e.colorTempKelvin,
                    "capacitorVoltageBeforeV" to e.capacitorVoltageBeforeV,
                    "capacitorVoltageAfterV" to e.capacitorVoltageAfterV,
                    "misfired" to e.misfired,
                )
            }
            return super.state() + linkedMapOf(
                "attached" to t.attached,
                "uartReady" to t.uartReady,
                "protocolMode" to t.protocolMode.name,
                "chargeState" to t.chargeState.name,
                "chargeFraction" to t.chargeFraction,
                "capacitorVoltageV" to t.capacitorVoltageV,
                "maxVoltageV" to t.maxVoltageV,
                "tubeTemperatureC" to t.tubeTemperatureC,
                "thermalLockout" to t.thermalLockout,
                "effectiveZoomMm" to t.effectiveZoomMm,
                "guideNumberIso100At105mm" to t.guideNumberIso100At105mm,
                "effectiveGuideNumber" to t.effectiveGuideNumber,
                "gpio12Pin4High" to t.gpio12Pin4High,
                "gpio11Pin10Ready" to t.gpio11Pin10Ready,
                "hssActive" to t.hssActive,
                "preFlashesFired" to t.preFlashesFired,
                "mainFlashesFired" to t.mainFlashesFired,
                "misfires" to t.misfires,
                "spiTransactions" to t.spiTransactions,
                "spiCrcErrors" to t.spiCrcErrors,
                "spiDrops" to t.spiDrops,
                "uartFramesReceived" to t.uartFramesReceived,
                "uartChecksumErrors" to t.uartChecksumErrors,
                "uartDrops" to t.uartDrops,
                "contactBounces" to t.contactBounces,
                "syncOffsetAppliedUs" to t.syncOffsetAppliedUs,
                "lastEmission" to last,
            )
        }

        override fun saveSnapshot(): Map<String, Any?> {
            check(!closed) { "hotshoe-flash closed" }
            return linkedMapOf(
                "schema" to snapshotSchemaVersion,
                "componentId" to id,
                "scalars" to saveScalarValues(),
                "device" to device.saveSnapshot(),
            )
        }

        override fun restoreSnapshot(data: Map<String, Any?>) {
            check(!closed) { "hotshoe-flash closed" }
            require(data.keys == setOf("schema", "componentId", "scalars", "device")) {
                "Unexpected or missing keys in hotshoe-flash snapshot"
            }
            require((data["schema"] as? Number)?.toInt() == snapshotSchemaVersion) {
                "Unsupported hotshoe-flash snapshot schema"
            }
            require(data["componentId"] == id) { "Snapshot componentId mismatch for $id" }
            val rawScalars = data["scalars"] as? Map<*, *> ?: throw IllegalArgumentException("Missing scalars for $id")
            restoreScalarValues(
                rawScalars,
                HotShoeFlashConfig.DESCRIPTOR,
                compatibleNonLiveKeys = setOf("initialChargeFraction"),
            )
            device.applyValidatedConfig(
                nextConfig = HotShoeFlashConfig.fromMap(values),
                nextFaults = FlashFaultConfig.fromMap(values),
            )
            device.restoreSnapshot(data["device"])
        }

        override fun close() {
            if (!closed) {
                device.detachBuses()
                closed = true
            }
        }
    }
}
