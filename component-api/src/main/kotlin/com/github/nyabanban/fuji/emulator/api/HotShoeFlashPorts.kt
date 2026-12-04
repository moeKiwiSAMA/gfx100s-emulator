package com.github.nyabanban.fuji.emulator.api

/**
 * Physical hot-shoe flash accessory profile mounted on the GFX100S hot-shoe connector.
 */
enum class FlashProfile {
    /** Nothing mounted on hot-shoe (`GPIO(12,4)=0`, `SPI3` open-bus `0xFF`, `UART0` unmounted). */
    DETACHED,

    /** Fujifilm EF-X500 (Mode 2 TTL / HSS / Multi, GN50 @ 105mm ISO 100, 80 J, zoom 24..105mm). */
    EF_X500_TTL_HSS,

    /** Fujifilm EF-60 (Mode 2 TTL / HSS / Multi, GN60 @ 200mm [GN48 @ 105mm equiv], 96 J, zoom 24..200mm). */
    EF_60_TTL_HSS,

    /** Fujifilm EF-42 (Mode 1 legacy TTL / Manual, GN42 @ 105mm ISO 100, 64 J, zoom 24..105mm, no HSS). */
    EF_42_LEGACY,

    /** Passive center-pin manual X-sync flash (no SPI3/UART0 communication, manual power only). */
    MANUAL_XSYNC_ONLY,
}

/** Operating flash exposure mode. */
enum class FlashMode {
    TTL,
    MANUAL,
    MULTI,
    OFF,
}

/** Flash curtain synchronization mode. */
enum class FlashSyncMode {
    FRONT_CURTAIN,
    REAR_CURTAIN,
    HSS_FP,
}

/** Discretized capacitor charge readiness mapped to FW 2.13 `0xA0`/`0xA1`/`0xA2` keys. */
enum class FlashChargeState {
    EMPTY,
    HALF,
    FULL,
}

/** Active Fujifilm SPI3 flash protocol generation. */
enum class FlashProtocolMode {
    NONE,
    LEGACY_MODE1,
    MODERN_MODE2,
}

/** Classification of an optical flash emission event. */
enum class FlashBurstKind {
    PRE_FLASH,
    MAIN_FLASH,
    MULTI_PULSE,
    HSS_FP_TRAIN,
}

/**
 * Deterministic failure-injection specification for the hot-shoe flash subsystem.
 */
data class FlashFaultSpec(
    val seed: Long = DEFAULT_SEED,
    val mainMisfireRate: Double = 0.0,
    val preFlashMisfireRate: Double = 0.0,
    val spiPacketDropRate: Double = 0.0,
    val spiCrcErrorRate: Double = 0.0,
    val uartPacketDropRate: Double = 0.0,
    val uartChecksumErrorRate: Double = 0.0,
    val readyStallRate: Double = 0.0,
    val extraRecycleDelayMs: Double = 0.0,
    val syncJitterUs: Double = 0.0,
    val syncOffsetUs: Double = 0.0,
    val contactBounceRate: Double = 0.0,
) {
    companion object {
        const val DEFAULT_SEED = 0x46554A49_464C5348L // "FUJIFLSH"
    }
}

/**
 * Observable physical emission record produced whenever the hot-shoe flash triggers (or misfires).
 * Consumed by Phase 3 optical scene illumination (`:components:cmos`), UI HUDs, and telemetry tests.
 */
data class FlashEmissionEvent(
    val sequence: Long,
    val kind: FlashBurstKind,
    val syncMode: FlashSyncMode,
    val startTick: Long,
    val nominalTriggerTick: Long,
    val durationUs: Double,
    val quenchDurationUs: Double,
    val isHssTrain: Boolean,
    val hssFrequencyHz: Double,
    val energyJoules: Double,
    val powerRatio: Double,
    val effectiveGuideNumberMeters: Double,
    val beamHalfAngleDeg: Double,
    val zoomMm: Int,
    val headPitchDeg: Double,
    val bounceAttenuation: Double,
    val colorTempKelvin: Double,
    val spectralWeightsRgb: Triple<Double, Double, Double>,
    val capacitorVoltageBeforeV: Double,
    val capacitorVoltageAfterV: Double,
    val misfired: Boolean,
)

/**
 * Complete live status & fault telemetry snapshot exposed by `:components:hotshoe-flash`.
 */
data class FlashTelemetry(
    val profile: FlashProfile,
    val attached: Boolean,
    val uartReady: Boolean,
    val protocolMode: FlashProtocolMode,
    val mode: FlashMode,
    val syncMode: FlashSyncMode,
    val manualPowerRatio: Double,
    val fecEv: Double,
    val zoomMm: Int,
    val autoFollowLensZoom: Boolean,
    val effectiveZoomMm: Int,
    val guideNumberIso100At105mm: Double,
    val effectiveGuideNumber: Double,
    val colorTempKelvin: Double,
    val headPitchDeg: Double,
    val chargeState: FlashChargeState,
    val chargeFraction: Double,
    val capacitorVoltageV: Double,
    val maxVoltageV: Double,
    val tubeTemperatureC: Double,
    val thermalLockout: Boolean,
    val multiCount: Int,
    val multiFrequencyHz: Int,
    val gpio12Pin4High: Boolean,
    val gpio11Pin10Ready: Boolean,
    val hssActive: Boolean,
    val preFlashesFired: Long,
    val mainFlashesFired: Long,
    val misfires: Long,
    val spiTransactions: Long,
    val spiCrcErrors: Long,
    val spiDrops: Long,
    val uartFramesReceived: Long,
    val uartChecksumErrors: Long,
    val uartDrops: Long,
    val contactBounces: Long,
    val syncOffsetAppliedUs: Double,
    val lastEmission: FlashEmissionEvent?,
    val faults: FlashFaultSpec,
)

/**
 * Optical illumination port registered by `:components:hotshoe-flash` at [PORT_NAME].
 *
 * Allows `:components:cmos` to query physical xenon/HSS emission waveforms overlapping a sensor
 * exposure window without coupling CMOS to SPI3/UART0 protocol internals.
 */
interface FlashOpticalIlluminationPort {
    companion object {
        const val PORT_NAME = "hotshoe-flash.optics"
    }

    /** Most recent emissions (newest last), bounded by [maxCount]. */
    fun recentEmissions(maxCount: Int = 32): List<FlashEmissionEvent>

    /** Emissions whose `[startTick, endTick]` waveform overlaps `[startTick, endTick]` on the 54 MHz clock. */
    fun emissionsOverlapping(startTick: Long, endTick: Long): List<FlashEmissionEvent>

    /** Most recent emission event, or `null` if none fired since boot/reset. */
    fun latestEmission(): FlashEmissionEvent?

    /** Register an owner-thread listener invoked synchronously whenever a flash burst fires or misfires. */
    fun addEmissionListener(listener: (FlashEmissionEvent) -> Unit): AutoCloseable

    /** Monotonic revision incremented on emission, attach/detach, or optical parameter changes. */
    fun currentRevision(): Long
}

/**
 * Runtime control, fault-injection, and SoC schedule synchronization port exposed at [PORT_NAME].
 */
interface FlashControlPort {
    companion object {
        const val PORT_NAME = "hotshoe-flash.control"
    }

    fun telemetry(): FlashTelemetry
    fun configure(changes: Map<String, Any>)
    fun setFaults(faults: FlashFaultSpec)
    fun triggerTestFlash(isPreFlash: Boolean = false): FlashEmissionEvent
    fun forceRechargeFull()

    /** Earliest virtual tick when flash ready/completion/bounce state will transition, or `null` if idle. */
    fun nextDeadline(): Long? = null

    /** Advance flash physics & GPIO handshake lines to [tick]; returns `true` if any GPIO input pin changed. */
    fun advanceToTick(tick: Long): Boolean = false
}
