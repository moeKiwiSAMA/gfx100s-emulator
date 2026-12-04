package com.github.nyabanban.fuji.emulator.components.flash

import com.github.nyabanban.fuji.emulator.api.FlashBurstKind
import com.github.nyabanban.fuji.emulator.api.FlashChargeState
import com.github.nyabanban.fuji.emulator.api.FlashEmissionEvent
import com.github.nyabanban.fuji.emulator.api.FlashMode
import com.github.nyabanban.fuji.emulator.api.FlashProfile
import com.github.nyabanban.fuji.emulator.api.FlashSyncMode
import kotlin.math.PI
import kotlin.math.atan
import kotlin.math.cos
import kotlin.math.exp
import kotlin.math.max
import kotlin.math.pow
import kotlin.math.roundToLong
import kotlin.math.sin
import kotlin.math.sqrt

/**
 * Genuine electromechanical physics & thermodynamics engine for the hot-shoe flash subsystem.
 *
 * Models:
 * - HV electrolytic bank RC charge/discharge on virtual 54 MHz time (`V_cap(t)` 0..330 V, `E = 0.5*C*V^2`)
 * - Discretized readiness states matching FW 2.13 (`EMPTY < 50%`, `HALF 50..92%`, `FULL >= 92%`)
 * - IGBT xenon quench curve (`~40 us` at 1/512 up to `~2500 us` at 1/1)
 * - HSS/FP `40 kHz` stroboscopic pulse train spanning mechanical curtain travel (`>= 5000 us`) with energy derating
 * - Zoom reflector half-angle and effective ISO 100 Guide Number scaling
 * - Head tilt bounce attenuation + `5600K` xenon SPD RGB spectral weights
 * - Tube/IGBT thermal accumulator and thermal lockout above `95 °C`
 */
class FlashPhysicsEngine(
    initialConfig: HotShoeFlashConfig,
    initialFaults: FlashFaultConfig,
    private val faultRng: DeterministicFaultRng,
    private val emissionBus: FlashOpticalEmissionBus,
) {
    var config: HotShoeFlashConfig = initialConfig
        private set
    var faults: FlashFaultConfig = initialFaults
        private set

    var capacitorVoltageV: Double = initialConfig.unitSpec.maxVoltageV * initialConfig.initialChargeFraction
        private set
    var tubeTemperatureC: Double = AMBIENT_TEMP_C
        private set
    var thermalLockout: Boolean = false
        private set

    var preFlashesFired: Long = 0L
        private set
    var mainFlashesFired: Long = 0L
        private set
    var misfires: Long = 0L
        private set
    var lastSyncOffsetAppliedUs: Double = 0.0
        private set

    private var lastPhysicsTick: Long = 0L
    private var emissionSequence: Long = 0L
    private var triggerBusyUntilTick: Long = -1L
    private var readyStalledUntilTick: Long = -1L

    /** Stored energy in Joules currently in the HV capacitor bank. */
    val storedEnergyJoules: Double
        get() {
            val spec = config.unitSpec
            if (spec.maxEnergyJoules <= 0.0 || spec.maxVoltageV <= 0.0) return 0.0
            val vFrac = (capacitorVoltageV / spec.maxVoltageV).coerceIn(0.0, 1.0)
            return spec.maxEnergyJoules * vFrac * vFrac
        }

    /** Normalized voltage ratio `V_cap / V_max` in `[0.0, 1.0]`. */
    val chargeFraction: Double
        get() {
            val maxV = config.unitSpec.maxVoltageV
            if (config.profile == FlashProfile.DETACHED || maxV <= 0.0) return 0.0
            return (capacitorVoltageV / maxV).coerceIn(0.0, 1.0)
        }

    val chargeState: FlashChargeState
        get() {
            if (config.profile == FlashProfile.DETACHED || thermalLockout) return FlashChargeState.EMPTY
            val frac = chargeFraction
            return when {
                frac < EMPTY_THRESHOLD -> FlashChargeState.EMPTY
                frac < FULL_THRESHOLD -> FlashChargeState.HALF
                else -> FlashChargeState.FULL
            }
        }

    fun isReadyToFire(tick: Long): Boolean {
        advanceToTick(tick)
        if (config.profile == FlashProfile.DETACHED || config.effectiveFlashMode() == FlashMode.OFF) return false
        if (thermalLockout) return false
        if (tick < triggerBusyUntilTick) return false
        if (tick < readyStalledUntilTick) return false
        return chargeState != FlashChargeState.EMPTY
    }

    fun isTriggerBusy(tick: Long): Boolean = tick < triggerBusyUntilTick

    fun nextPhysicsDeadline(tick: Long): Long? {
        var earliest: Long? = null
        if (triggerBusyUntilTick > tick) earliest = triggerBusyUntilTick
        if (readyStalledUntilTick > tick && (earliest == null || readyStalledUntilTick < earliest)) {
            earliest = readyStalledUntilTick
        }
        val spec = config.unitSpec
        if (config.profile != FlashProfile.DETACHED && spec.maxVoltageV > 0.0) {
            val curFrac = chargeFraction
            val targetFrac = when {
                curFrac < EMPTY_THRESHOLD -> EMPTY_THRESHOLD
                curFrac < FULL_THRESHOLD -> FULL_THRESHOLD
                else -> null
            }
            if (targetFrac != null) {
                val tauTicks = effectiveRcTauUs() * TICKS_PER_US.toDouble()
                val num = 1.0 - curFrac
                val den = 1.0 - targetFrac
                if (num > den && den > 0.0) {
                    val deltaTicks = (tauTicks * kotlin.math.ln(num / den)).roundToLong().coerceAtLeast(1L)
                    val targetTick = lastPhysicsTick + deltaTicks
                    if (targetTick > tick && (earliest == null || targetTick < earliest)) {
                        earliest = targetTick
                    }
                }
            }
        }
        return earliest
    }

    fun updateConfig(next: HotShoeFlashConfig, tick: Long) {
        advanceToTick(tick)
        val prevProfile = config.profile
        config = next
        val spec = next.unitSpec
        when {
            next.profile == FlashProfile.DETACHED -> {
                capacitorVoltageV = 0.0
                thermalLockout = false
                triggerBusyUntilTick = -1L
                readyStalledUntilTick = -1L
            }
            prevProfile == FlashProfile.DETACHED -> {
                capacitorVoltageV = spec.maxVoltageV * next.initialChargeFraction
                thermalLockout = false
                triggerBusyUntilTick = -1L
                readyStalledUntilTick = -1L
            }
            else -> {
                capacitorVoltageV = capacitorVoltageV.coerceIn(0.0, spec.maxVoltageV)
            }
        }
        emissionBus.bumpRevision()
    }

    fun updateFaults(next: FlashFaultConfig) {
        if (faults.seed != next.seed) {
            faultRng.reseed(next.seed)
        }
        faults = next
        if (next.readyStallRate <= 0.0) {
            readyStalledUntilTick = -1L
        }
    }

    fun forceRechargeFull(tick: Long) {
        lastPhysicsTick = tick
        if (config.profile != FlashProfile.DETACHED) {
            capacitorVoltageV = config.unitSpec.maxVoltageV
            tubeTemperatureC = AMBIENT_TEMP_C
            thermalLockout = false
            readyStalledUntilTick = -1L
            triggerBusyUntilTick = -1L
            emissionBus.bumpRevision()
        }
    }

    fun resetPhysicsOnTick(tick: Long) {
        lastPhysicsTick = tick
        val spec = config.unitSpec
        capacitorVoltageV = if (config.profile == FlashProfile.DETACHED) {
            0.0
        } else {
            spec.maxVoltageV * config.initialChargeFraction
        }
        tubeTemperatureC = AMBIENT_TEMP_C
        thermalLockout = false
        preFlashesFired = 0L
        mainFlashesFired = 0L
        misfires = 0L
        lastSyncOffsetAppliedUs = 0.0
        emissionSequence = 0L
        triggerBusyUntilTick = -1L
        readyStalledUntilTick = -1L
        emissionBus.clear()
    }

    fun advanceToTick(tick: Long) {
        if (tick <= lastPhysicsTick) return
        val dtUs = (tick - lastPhysicsTick).toDouble() / TICKS_PER_US.toDouble()
        lastPhysicsTick = tick

        if (tubeTemperatureC > AMBIENT_TEMP_C) {
            val dtSec = dtUs / 1_000_000.0
            tubeTemperatureC = AMBIENT_TEMP_C + (tubeTemperatureC - AMBIENT_TEMP_C) * exp(-dtSec / COOLING_TAU_SEC)
            if (thermalLockout && tubeTemperatureC <= THERMAL_UNLOCK_C) {
                thermalLockout = false
            }
        }

        val spec = config.unitSpec
        if (config.profile == FlashProfile.DETACHED || spec.maxVoltageV <= 0.0) {
            capacitorVoltageV = 0.0
            return
        }

        if (tick >= triggerBusyUntilTick && tick >= readyStalledUntilTick) {
            val tauUs = effectiveRcTauUs()
            if (tauUs > 0.0 && capacitorVoltageV < spec.maxVoltageV) {
                capacitorVoltageV = spec.maxVoltageV -
                    (spec.maxVoltageV - capacitorVoltageV) * exp(-dtUs / tauUs)
            }
        }
    }

    private fun effectiveRcTauUs(): Double {
        val spec = config.unitSpec
        val baseRecycleMs = spec.nominalRecycleTimeMs * config.recycleMultiplier + faults.extraRecycleDelayMs
        val thermalFactor = when {
            tubeTemperatureC <= THERMAL_THROTTLE_START_C -> 1.0
            else -> 1.0 + ((tubeTemperatureC - THERMAL_THROTTLE_START_C) / 10.0).coerceAtMost(2.5)
        }
        // V(recycleTimeMs) = 0.92 * V_max => tau = recycleTime / (-ln(1 - 0.92))
        return (baseRecycleMs * 1_000.0 * thermalFactor) / RECYCLE_LN_92
    }

    /**
     * Fires a calibrated TTL pre-flash burst (typically `~1/32` energy), discharging the HV capacitor
     * and emitting a [FlashEmissionEvent] onto [emissionBus].
     */
    fun firePreFlash(
        nominalTick: Long,
        lensFocalLengthMm: Double?,
        curtainTravelUs: Long = DEFAULT_CURTAIN_TRAVEL_US,
    ): FlashEmissionEvent = fireInternal(
        kind = FlashBurstKind.PRE_FLASH,
        requestedSync = FlashSyncMode.FRONT_CURTAIN,
        nominalTick = nominalTick,
        requestedPowerRatio = PRE_FLASH_POWER_RATIO,
        ttlAdjustEv = 0.0,
        lensFocalLengthMm = lensFocalLengthMm,
        curtainTravelUs = curtainTravelUs,
        exposureUs = 2_000L,
    )

    /**
     * Fires a main flash exposure burst (`MAIN_FLASH`, `MULTI_PULSE`, or `HSS_FP_TRAIN`).
     */
    fun fireMainFlash(
        nominalTick: Long,
        requestedPowerRatio: Double,
        ttlAdjustEv: Double,
        requestedSync: FlashSyncMode,
        lensFocalLengthMm: Double?,
        curtainTravelUs: Long = DEFAULT_CURTAIN_TRAVEL_US,
        exposureUs: Long = 4_000L,
    ): FlashEmissionEvent {
        val effSync = if (requestedSync == FlashSyncMode.HSS_FP && config.unitSpec.supportsHss) {
            FlashSyncMode.HSS_FP
        } else if (requestedSync == FlashSyncMode.HSS_FP) {
            FlashSyncMode.FRONT_CURTAIN
        } else {
            requestedSync
        }
        val effMode = config.effectiveFlashMode()
        val burstKind = when {
            effSync == FlashSyncMode.HSS_FP -> FlashBurstKind.HSS_FP_TRAIN
            effMode == FlashMode.MULTI -> FlashBurstKind.MULTI_PULSE
            else -> FlashBurstKind.MAIN_FLASH
        }
        return fireInternal(
            kind = burstKind,
            requestedSync = effSync,
            nominalTick = nominalTick,
            requestedPowerRatio = requestedPowerRatio,
            ttlAdjustEv = ttlAdjustEv,
            lensFocalLengthMm = lensFocalLengthMm,
            curtainTravelUs = curtainTravelUs,
            exposureUs = exposureUs,
        )
    }

    private fun fireInternal(
        kind: FlashBurstKind,
        requestedSync: FlashSyncMode,
        nominalTick: Long,
        requestedPowerRatio: Double,
        ttlAdjustEv: Double,
        lensFocalLengthMm: Double?,
        curtainTravelUs: Long,
        exposureUs: Long,
    ): FlashEmissionEvent {
        advanceToTick(nominalTick)
        val spec = config.unitSpec
        val effectiveZoom = config.resolveZoomMm(lensFocalLengthMm)
        val halfAngleDeg = atan(21.6 / effectiveZoom.toDouble()) * (180.0 / PI)
        val bounceFactor = computeBounceAttenuation(config.headPitchDeg)
        val rgbWeights = FlashOpticalEmissionBus.xenonSpectralWeightsRgb(config.colorTempKelvin)

        val appliedOffsetUs = faults.syncOffsetUs +
            if (faults.syncJitterUs > 0.0) faultRng.nextBipolar(faults.syncJitterUs) else 0.0
        lastSyncOffsetAppliedUs = appliedOffsetUs
        val actualStartTick = (nominalTick + (appliedOffsetUs * TICKS_PER_US.toDouble()).roundToLong()).coerceAtLeast(0L)

        val isPre = kind == FlashBurstKind.PRE_FLASH
        val misfireProb = if (isPre) faults.preFlashMisfireRate else faults.mainMisfireRate
        val shouldMisfire = config.profile == FlashProfile.DETACHED ||
            config.effectiveFlashMode() == FlashMode.OFF ||
            thermalLockout ||
            chargeState == FlashChargeState.EMPTY ||
            nominalTick < readyStalledUntilTick ||
            faultRng.roll(misfireProb)

        // Arm stochastic ready-stall delay on next recycle if fault rate is enabled
        if (!shouldMisfire && faults.readyStallRate > 0.0 && faultRng.roll(faults.readyStallRate)) {
            val extraTicks = ((faults.extraRecycleDelayMs.coerceAtLeast(250.0)) * TICKS_PER_MS).roundToLong()
            readyStalledUntilTick = actualStartTick + extraTicks
        }

        val vBefore = capacitorVoltageV
        if (shouldMisfire) {
            misfires++
            if (isPre) preFlashesFired++ else mainFlashesFired++
            val evt = FlashEmissionEvent(
                sequence = ++emissionSequence,
                kind = kind,
                syncMode = requestedSync,
                startTick = actualStartTick,
                nominalTriggerTick = nominalTick,
                durationUs = 0.0,
                quenchDurationUs = 0.0,
                isHssTrain = kind == FlashBurstKind.HSS_FP_TRAIN,
                hssFrequencyHz = if (kind == FlashBurstKind.HSS_FP_TRAIN) HSS_TRAIN_HZ else 0.0,
                energyJoules = 0.0,
                powerRatio = 0.0,
                effectiveGuideNumberMeters = 0.0,
                beamHalfAngleDeg = halfAngleDeg,
                zoomMm = effectiveZoom,
                headPitchDeg = config.headPitchDeg,
                bounceAttenuation = bounceFactor,
                colorTempKelvin = config.colorTempKelvin,
                spectralWeightsRgb = rgbWeights,
                capacitorVoltageBeforeV = vBefore,
                capacitorVoltageAfterV = vBefore,
                misfired = true,
            )
            emissionBus.publish(evt)
            return evt
        }

        val scaledPower = (requestedPowerRatio * 2.0.pow(ttlAdjustEv))
            .coerceIn(spec.minPowerRatio, 1.0)
        val multiFactor = if (kind == FlashBurstKind.MULTI_PULSE) config.multiCount.toDouble() else 1.0
        val energyRequestedJ = (scaledPower * multiFactor * spec.maxEnergyJoules)
            .coerceAtMost(spec.maxEnergyJoules * 0.96)
        val eBefore = storedEnergyJoules
        val energyActualJ = energyRequestedJ.coerceAtMost(eBefore * 0.96)
        val effectiveRatio = if (spec.maxEnergyJoules > 0.0) {
            (energyActualJ / spec.maxEnergyJoules).coerceIn(0.0, 1.0)
        } else {
            0.0
        }
        val eAfter = max(0.0, eBefore - energyActualJ)
        val vAfter = if (spec.maxEnergyJoules > 0.0) {
            spec.maxVoltageV * sqrt(eAfter / spec.maxEnergyJoules)
        } else {
            0.0
        }
        capacitorVoltageV = vAfter

        // Thermal accumulation + overheat lockout hysteresis
        tubeTemperatureC += energyActualJ * JOULES_TO_TEMP_RISE_C
        if (tubeTemperatureC >= THERMAL_LOCKOUT_C) {
            thermalLockout = true
        }

        val quenchUs = QUENCH_MIN_US + (QUENCH_MAX_US - QUENCH_MIN_US) * effectiveRatio.coerceAtMost(1.0)
        val isHss = kind == FlashBurstKind.HSS_FP_TRAIN
        val totalDurationUs = when {
            isHss -> max(HSS_MIN_TRAIN_US, (curtainTravelUs + exposureUs).toDouble())
            kind == FlashBurstKind.MULTI_PULSE -> {
                val periodUs = 1_000_000.0 / config.multiFrequencyHz.toDouble()
                max(quenchUs, (config.multiCount - 1) * periodUs + quenchUs)
            }
            else -> quenchUs
        }

        // Physical HSS derating: high-frequency flat-top train loses ~1/(sqrt(duration / 950 us)) of peak GN
        val hssLossScale = if (isHss) {
            (1.0 / sqrt((totalDurationUs / 950.0).coerceAtLeast(1.0))).coerceIn(0.15, 0.75)
        } else {
            1.0
        }
        val zoomGnScale = sqrt(effectiveZoom.toDouble() / 105.0)
        val baseGn = config.effectiveGuideNumberAt105mm
        val effectiveGn = baseGn * zoomGnScale * sqrt(effectiveRatio.coerceAtLeast(0.0)) * hssLossScale * bounceFactor

        triggerBusyUntilTick = actualStartTick + (totalDurationUs * TICKS_PER_US.toDouble()).roundToLong().coerceAtLeast(1L)
        if (isPre) preFlashesFired++ else mainFlashesFired++

        val evt = FlashEmissionEvent(
            sequence = ++emissionSequence,
            kind = kind,
            syncMode = requestedSync,
            startTick = actualStartTick,
            nominalTriggerTick = nominalTick,
            durationUs = totalDurationUs,
            quenchDurationUs = if (isHss) 1_000_000.0 / HSS_TRAIN_HZ else quenchUs,
            isHssTrain = isHss,
            hssFrequencyHz = if (isHss) HSS_TRAIN_HZ else 0.0,
            energyJoules = energyActualJ,
            powerRatio = effectiveRatio,
            effectiveGuideNumberMeters = effectiveGn,
            beamHalfAngleDeg = halfAngleDeg,
            zoomMm = effectiveZoom,
            headPitchDeg = config.headPitchDeg,
            bounceAttenuation = bounceFactor,
            colorTempKelvin = config.colorTempKelvin,
            spectralWeightsRgb = rgbWeights,
            capacitorVoltageBeforeV = vBefore,
            capacitorVoltageAfterV = vAfter,
            misfired = false,
        )
        emissionBus.publish(evt)
        return evt
    }

    fun computeEffectiveGuideNumber(lensFocalLengthMm: Double?): Double {
        if (config.profile == FlashProfile.DETACHED) return 0.0
        val zoom = config.resolveZoomMm(lensFocalLengthMm)
        val zoomScale = sqrt(zoom.toDouble() / 105.0)
        val power = if (config.effectiveFlashMode() == FlashMode.MANUAL) config.manualPowerRatio else 1.0
        val hssScale = if (config.effectiveSyncMode() == FlashSyncMode.HSS_FP) 0.43 else 1.0
        val bounce = computeBounceAttenuation(config.headPitchDeg)
        return config.effectiveGuideNumberAt105mm * zoomScale * sqrt(power) * hssScale * bounce
    }

    fun saveSnapshot(): Map<String, Any?> = linkedMapOf(
        "capacitorVoltageV" to capacitorVoltageV,
        "tubeTemperatureC" to tubeTemperatureC,
        "thermalLockout" to thermalLockout,
        "lastPhysicsTick" to lastPhysicsTick,
        "emissionSequence" to emissionSequence,
        "triggerBusyUntilTick" to triggerBusyUntilTick,
        "readyStalledUntilTick" to readyStalledUntilTick,
        "preFlashesFired" to preFlashesFired,
        "mainFlashesFired" to mainFlashesFired,
        "misfires" to misfires,
        "lastSyncOffsetAppliedUs" to lastSyncOffsetAppliedUs,
    )

    fun restoreSnapshot(raw: Any?) {
        val map = raw as? Map<*, *> ?: throw IllegalArgumentException("Missing flash physics snapshot")
        capacitorVoltageV = (map["capacitorVoltageV"] as Number).toDouble()
        tubeTemperatureC = (map["tubeTemperatureC"] as Number).toDouble()
        thermalLockout = map["thermalLockout"] as Boolean
        lastPhysicsTick = (map["lastPhysicsTick"] as Number).toLong()
        emissionSequence = (map["emissionSequence"] as Number).toLong()
        triggerBusyUntilTick = (map["triggerBusyUntilTick"] as Number).toLong()
        readyStalledUntilTick = (map["readyStalledUntilTick"] as Number).toLong()
        preFlashesFired = (map["preFlashesFired"] as Number).toLong()
        mainFlashesFired = (map["mainFlashesFired"] as Number).toLong()
        misfires = (map["misfires"] as Number).toLong()
        lastSyncOffsetAppliedUs = (map["lastSyncOffsetAppliedUs"] as Number).toDouble()
    }

    companion object {
        const val TICKS_PER_US = 54L
        const val TICKS_PER_MS = 54_000L
        const val EMPTY_THRESHOLD = 0.50
        const val FULL_THRESHOLD = 0.92
        const val PRE_FLASH_POWER_RATIO = 1.0 / 32.0
        const val QUENCH_MIN_US = 40.0
        const val QUENCH_MAX_US = 2_500.0
        const val HSS_MIN_TRAIN_US = 5_000.0
        const val HSS_TRAIN_HZ = 40_000.0
        const val DEFAULT_CURTAIN_TRAVEL_US = 4_000L
        const val AMBIENT_TEMP_C = 25.0
        const val THERMAL_THROTTLE_START_C = 75.0
        const val THERMAL_LOCKOUT_C = 95.0
        const val THERMAL_UNLOCK_C = 80.0
        const val JOULES_TO_TEMP_RISE_C = 0.42
        const val COOLING_TAU_SEC = 18.0
        private const val RECYCLE_LN_92 = 2.5257286443082556 // -ln(1 - 0.92)

        fun computeBounceAttenuation(pitchDeg: Double): Double {
            if (pitchDeg <= 0.5) return 1.0
            val rad = Math.toRadians(pitchDeg.coerceIn(0.0, 90.0))
            // Combines direct component drop-off with diffused ceiling bounce reflectance (~0.35..0.52)
            return (cos(rad) * 0.62 + sin(rad) * 0.36).coerceIn(0.28, 1.0)
        }
    }
}
