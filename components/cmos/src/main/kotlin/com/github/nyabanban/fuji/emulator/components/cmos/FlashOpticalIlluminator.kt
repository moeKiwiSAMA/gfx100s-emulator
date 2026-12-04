package com.github.nyabanban.fuji.emulator.components.cmos

import com.github.nyabanban.fuji.emulator.api.Exposure
import com.github.nyabanban.fuji.emulator.api.FlashBurstKind
import com.github.nyabanban.fuji.emulator.api.FlashEmissionEvent
import com.github.nyabanban.fuji.emulator.api.FlashOpticalIlluminationPort
import com.github.nyabanban.fuji.emulator.api.FlashSyncMode
import com.github.nyabanban.fuji.emulator.api.LinearRadianceFrame
import com.github.nyabanban.fuji.emulator.api.ShutterMode
import com.github.nyabanban.fuji.emulator.api.ShutterPort
import com.github.nyabanban.fuji.emulator.api.ShutterXSyncCurtain
import com.github.nyabanban.fuji.emulator.api.ShutterXSyncEvent
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.ln
import kotlin.math.pow
import kotlin.math.roundToLong
import kotlin.math.sin
import kotlin.math.sqrt
import kotlin.math.tan

/**
 * Physical additive flash illumination and focal-plane / electronic rolling-shutter curtain sync
 * engine for `:components:cmos` (Phase 3).
 *
 * Bridges [FlashOpticalIlluminationPort] emission records and [ShutterPort] curtain/TG_ACT timing
 * onto scratch [LinearRadianceFrame] RGB buffers (leaving source radiance immutable) before spatial
 * optical filtering, [OpticalSceneFilter], and Bayer mosaic readout.
 */
internal class FlashOpticalIlluminator {

    /**
     * Thread-safe observer of [ShutterXSyncEvent] edges emitted by `:components:shutter` so
     * delayed readout callers (e.g. `StillReadoutLatch.capture()`) reconstruct the exact opening
     * tick of each focal-plane or electronic exposure.
     */
    class ShutterSyncTracker {
        private val lock = Any()
        private var frontStartTick: Long? = null
        private var frontOpenTick: Long? = null
        private var rearStartTick: Long? = null
        private var electronicStartTick: Long? = null
        private var lastEventTick: Long? = null
        private var lastMode: ShutterMode = ShutterMode.IDLE
        private var lastCurtainTravelUs: Long = DEFAULT_CURTAIN_TRAVEL_US
        private var lastRollingReadoutUs: Long = DEFAULT_ROLLING_READOUT_US

        fun onXSync(event: ShutterXSyncEvent) {
            synchronized(lock) {
                lastEventTick = event.tick
                lastMode = event.mode
                lastCurtainTravelUs = event.curtainTravelUs.coerceAtLeast(100L)
                lastRollingReadoutUs = event.rollingReadoutUs.coerceAtLeast(1_000L)
                when (event.curtain) {
                    ShutterXSyncCurtain.FRONT_CURTAIN_START -> {
                        frontStartTick = event.tick
                        frontOpenTick = null
                        rearStartTick = null
                        electronicStartTick = null
                    }
                    ShutterXSyncCurtain.FRONT_CURTAIN_OPEN -> {
                        if (event.mode == ShutterMode.EFCS) {
                            frontStartTick = null
                            rearStartTick = null
                            electronicStartTick = null
                        }
                        frontOpenTick = event.tick
                    }
                    ShutterXSyncCurtain.REAR_CURTAIN_START -> {
                        rearStartTick = event.tick
                    }
                    ShutterXSyncCurtain.ELECTRONIC_EXPOSURE_START -> {
                        frontStartTick = null
                        frontOpenTick = null
                        rearStartTick = null
                        electronicStartTick = event.tick
                    }
                }
            }
        }

        fun snapshot(): ShutterSyncSnapshot = synchronized(lock) {
            ShutterSyncSnapshot(
                frontStartTick = frontStartTick,
                frontOpenTick = frontOpenTick,
                rearStartTick = rearStartTick,
                electronicStartTick = electronicStartTick,
                lastEventTick = lastEventTick,
                lastMode = lastMode,
                curtainTravelUs = lastCurtainTravelUs,
                rollingReadoutUs = lastRollingReadoutUs,
            )
        }

        fun reset() {
            synchronized(lock) {
                frontStartTick = null
                frontOpenTick = null
                rearStartTick = null
                electronicStartTick = null
                lastEventTick = null
                lastMode = ShutterMode.IDLE
            }
        }
    }

    data class ShutterSyncSnapshot(
        val frontStartTick: Long?,
        val frontOpenTick: Long?,
        val rearStartTick: Long?,
        val electronicStartTick: Long?,
        val lastEventTick: Long?,
        val lastMode: ShutterMode,
        val curtainTravelUs: Long,
        val rollingReadoutUs: Long,
    )

    data class FlashContribution(
        val event: FlashEmissionEvent,
        val tOpenStartTick: Long,
        val slitTravelUs: Long,
        val exposureUs: Double,
        val isGlobalWindow: Boolean,
    )

    class FlashPlan(
        val contributions: List<FlashContribution>,
        val revision: Long,
        val signature: Long,
    ) {
        val isActive: Boolean get() = contributions.isNotEmpty()

        companion object {
            val NONE = FlashPlan(emptyList(), 0L, 0L)
        }
    }

    private var scratchR = FloatArray(0)
    private var scratchG = FloatArray(0)
    private var scratchB = FloatArray(0)

    /**
     * Resolves all active non-misfired [FlashEmissionEvent] bursts overlapping [exposure],
     * accounting for both direct `SensorPort` exposure timestamps and delayed `StillReadoutLatch`
     * / `LiveViewDmaEngine` readout ticks paired with [ShutterPort] X-sync events.
     */
    fun resolvePlan(
        flashPort: FlashOpticalIlluminationPort?,
        shutterPort: ShutterPort?,
        shutterSnap: ShutterSyncSnapshot?,
        exposure: Exposure,
        isStillCapture: Boolean,
    ): FlashPlan {
        if (flashPort == null) return FlashPlan.NONE
        val revision = flashPort.currentRevision()
        val recent = flashPort.recentEmissions(MAX_RECENT_EVENTS)
        if (recent.isEmpty()) {
            return FlashPlan(emptyList(), revision, mix64(SIG_BASE, revision))
        }

        val exposureUs = resolveExposureDurationUs(exposure.durationNanos).coerceAtLeast(1.0)
        val exposureTicks = (exposureUs * TICKS_PER_US.toDouble()).roundToLong().coerceAtLeast(1L)
        val shutterTel = shutterPort?.takeIf { it.enabled }?.telemetry()
        val baseCurtainUs = (shutterTel?.curtainTravelUs ?: shutterSnap?.curtainTravelUs ?: DEFAULT_CURTAIN_TRAVEL_US)
            .coerceAtLeast(100L)
        val baseRollingUs = (shutterTel?.rollingReadoutUs ?: shutterSnap?.rollingReadoutUs ?: DEFAULT_ROLLING_READOUT_US)
            .coerceAtLeast(1_000L)

        val shutterLastTick = maxTick(shutterTel?.lastActuationTick, shutterSnap?.lastEventTick)
        val maxShutterWindow = maxOf(exposureTicks + baseRollingUs * TICKS_PER_US, STILL_READOUT_SLACK_TICKS)
        val shutterAssociated = shutterLastTick != null &&
            exposure.startTick >= shutterLastTick - SHUTTER_PRE_SLACK_TICKS &&
            (exposure.startTick - shutterLastTick) <= (
                if (isStillCapture) maxShutterWindow else exposureTicks + baseCurtainUs * TICKS_PER_US + LIVE_SHUTTER_SLACK_TICKS
                )

        val contributions = ArrayList<FlashContribution>(2)
        val tExp = exposure.startTick
        val refEndTick = maxOf(tExp, shutterLastTick ?: tExp) + exposureTicks + baseRollingUs * TICKS_PER_US

        for (i in recent.indices) {
            val event = recent[i]
            if (event.misfired || event.energyJoules <= 0.0) continue

            val flashDurTicks = (event.durationUs * TICKS_PER_US.toDouble()).roundToLong().coerceAtLeast(1L)
            val eventEndTick = event.startTick + flashDurTicks

            // A newer burst or misfire closer to this capture supersedes an older finished shot.
            var superseded = false
            for (j in (i + 1) until recent.size) {
                val newer = recent[j]
                if (newer.nominalTriggerTick > refEndTick) continue
                val sameCategory = (event.kind == FlashBurstKind.PRE_FLASH) == (newer.kind == FlashBurstKind.PRE_FLASH)
                if (newer.kind != FlashBurstKind.PRE_FLASH && event.kind == FlashBurstKind.PRE_FLASH && isStillCapture) {
                    superseded = true
                    break
                }
                if (sameCategory && newer.nominalTriggerTick <= tExp + exposureTicks + baseCurtainUs * TICKS_PER_US) {
                    if (newer.misfired || eventEndTick < newer.nominalTriggerTick) {
                        superseded = true
                        break
                    }
                }
            }
            if (superseded) continue

            if (event.kind == FlashBurstKind.PRE_FLASH) {
                if (isStillCapture && shutterAssociated) continue
                val lvWindow = maxOf(exposureTicks, LIVE_VIEW_PREFLASH_WINDOW_TICKS)
                val inPreFlashWindow = tExp >= event.startTick - exposureTicks &&
                    tExp <= eventEndTick + (if (isStillCapture) exposureTicks else lvWindow)
                if (inPreFlashWindow) {
                    contributions.add(
                        FlashContribution(
                            event = event,
                            tOpenStartTick = tExp,
                            slitTravelUs = baseCurtainUs,
                            exposureUs = exposureUs,
                            isGlobalWindow = true,
                        ),
                    )
                }
                continue
            }

            // Main / Multi / HSS flash burst
            val effShutterMode = if (shutterAssociated) {
                val snapMode = shutterSnap?.lastMode ?: ShutterMode.IDLE
                if (snapMode != ShutterMode.IDLE) snapMode else (shutterTel?.mode ?: ShutterMode.MECHANICAL)
            } else {
                ShutterMode.IDLE
            }

            val slitTravelUs = if (effShutterMode == ShutterMode.ELECTRONIC) baseRollingUs else baseCurtainUs
            val slitTicks = slitTravelUs * TICKS_PER_US

            val tOpenStartTick: Long? = if (shutterAssociated) {
                resolveShutterAssociatedOpenStart(
                    event = event,
                    shutterMode = effShutterMode,
                    shutterSnap = shutterSnap,
                    shutterLastTick = checkNotNull(shutterLastTick),
                    slitTicks = slitTicks,
                    exposureTicks = exposureTicks,
                )
            } else {
                resolveDirectOpenStart(
                    event = event,
                    eventEndTick = eventEndTick,
                    tExp = tExp,
                    slitTicks = slitTicks,
                    exposureTicks = exposureTicks,
                    isStillCapture = isStillCapture,
                )
            }

            if (tOpenStartTick != null) {
                val windowEnd = tOpenStartTick + exposureTicks + slitTicks
                if (eventEndTick >= tOpenStartTick && event.startTick <= windowEnd) {
                    contributions.add(
                        FlashContribution(
                            event = event,
                            tOpenStartTick = tOpenStartTick,
                            slitTravelUs = slitTravelUs,
                            exposureUs = exposureUs,
                            isGlobalWindow = false,
                        ),
                    )
                }
            }
        }

        if (contributions.isEmpty()) {
            return FlashPlan(emptyList(), revision, mix64(SIG_BASE, revision))
        }

        var sig = mix64(SIG_ACTIVE, revision)
        for (c in contributions) {
            sig = mix64(sig, c.event.sequence)
            sig = mix64(sig, c.tOpenStartTick)
            sig = mix64(sig, c.slitTravelUs)
            sig = mix64(sig, c.exposureUs.toRawBits())
            sig = mix64(sig, if (c.isGlobalWindow) 1L else 0L)
        }
        return FlashPlan(contributions, revision, sig)
    }

    fun stateSignature(flashPort: FlashOpticalIlluminationPort?, plan: FlashPlan): Long {
        if (flashPort == null) return 0L
        return plan.signature
    }

    /**
     * Synthesizes additive linear-RGB flash irradiance onto scratch buffers derived from [baseFrame],
     * keeping [baseFrame] strictly immutable.
     */
    @Synchronized
    fun illuminate(
        baseFrame: LinearRadianceFrame,
        exposure: Exposure,
        plan: FlashPlan,
    ): LinearRadianceFrame {
        if (!plan.isActive) return baseFrame

        val w = baseFrame.width
        val h = baseFrame.height
        val count = w * h
        if (scratchR.size != count) {
            scratchR = FloatArray(count)
            scratchG = FloatArray(count)
            scratchB = FloatArray(count)
        }

        val srcR = baseFrame.red
        val srcG = baseFrame.green
        val srcB = baseFrame.blue
        System.arraycopy(srcR, 0, scratchR, 0, count)
        System.arraycopy(srcG, 0, scratchG, 0, count)
        System.arraycopy(srcB, 0, scratchB, 0, count)

        val depthMeters = baseFrame.depthMeters
        val fallbackDepth = (
            baseFrame.virtualSubjectDistanceM
                ?: exposure.lens.focusDistanceM.takeIf { it.isFinite() && it > 0.0 }
                ?: FALLBACK_2D_DEPTH_METERS.toDouble()
            ).toFloat().coerceAtLeast(MIN_DEPTH_METERS)

        val halfW = w * 0.5
        val halfH = h * 0.5
        val invHalfW = 1.0 / halfW.coerceAtLeast(1.0)
        val lensFocalMm = exposure.lens.focalLengthMm.coerceAtLeast(8.0)
        val lensTanScale = SENSOR_HALF_WIDTH_MM / lensFocalMm
        val lensTanScaleSq = lensTanScale * lensTanScale

        for (contrib in plan.contributions) {
            val event = contrib.event
            if (event.misfired || event.effectiveGuideNumberMeters <= 0.0) continue

            // Normalize instantaneous pulse energy against CmosNoiseModel / SceneFrameCodec's
            // duration scaling so standard xenon flash exposure depends on aperture/ISO/GN,
            // while HSS flat-top irradiance scales naturally with slit overlap fraction.
            val timeNorm = (NOMINAL_SYNC_EXPOSURE_US / contrib.exposureUs).coerceIn(0.01, 16.0)
            val gnBaseIntensity = event.effectiveGuideNumberMeters *
                event.effectiveGuideNumberMeters *
                CALIBRATED_GN_SCALE *
                timeNorm

            val specR = event.spectralWeightsRgb.first.toFloat()
            val specG = event.spectralWeightsRgb.second.toFloat()
            val specB = event.spectralWeightsRgb.third.toFloat()

            val pitchRad = Math.toRadians(event.headPitchDeg.coerceIn(0.0, 90.0))
            val bounceShare = sin(pitchRad).coerceIn(0.0, 1.0)
            val directShare = (1.0 - bounceShare).coerceIn(0.0, 1.0)

            val halfAngleRad = Math.toRadians(event.beamHalfAngleDeg.coerceIn(4.0, 82.0))
            val cosHalf = cos(halfAngleRad).coerceIn(0.05, 0.9995)
            val coneExponent = (LN_HALF / -ln(cosHalf)).coerceIn(1.5, 64.0)
            val coneHalfPow = -0.5 * coneExponent

            val slitTicks = contrib.slitTravelUs.toDouble() * TICKS_PER_US.toDouble()
            val expTicks = contrib.exposureUs * TICKS_PER_US.toDouble()
            val flashDurTicks = (event.durationUs * TICKS_PER_US.toDouble()).coerceAtLeast(1.0)
            val tFlashStart = event.startTick.toDouble()
            val tFlashEnd = tFlashStart + flashDurTicks
            val tOpenStart = contrib.tOpenStartTick.toDouble()
            val invHeight = 1.0 / h.toDouble()

            for (y in 0 until h) {
                val overlapFraction = if (contrib.isGlobalWindow) {
                    1.0
                } else {
                    val tM1 = tOpenStart + slitTicks * (y.toDouble() * invHeight)
                    val tM2 = tM1 + expTicks
                    val overlap = (minOf(tM2, tFlashEnd) - maxOf(tM1, tFlashStart)).coerceAtLeast(0.0)
                    (overlap / flashDurTicks).coerceIn(0.0, 1.0)
                }
                if (overlapFraction <= 1e-6) continue

                val ny = (y + 0.5 - halfH) * invHalfW
                val nySq = ny * ny
                val ceilingFillRowBias = 0.85 + 0.30 * (1.0 - y.toDouble() * invHeight)
                val rowScale = gnBaseIntensity * overlapFraction
                val rowStart = y * w

                for (x in 0 until w) {
                    val idx = rowStart + x
                    val nx = (x + 0.5 - halfW) * invHalfW
                    val rSq = nx * nx + nySq
                    val dRaw = if (depthMeters != null) depthMeters[idx] else fallbackDepth
                    val d = if (dRaw.isFinite() && dRaw > MIN_DEPTH_METERS) dRaw.toDouble() else MIN_DEPTH_METERS.toDouble()
                    val dSq = d * d

                    val directTerm = if (directShare > 1e-5) {
                        val coneFalloff = (1.0 + lensTanScaleSq * rSq).pow(coneHalfPow)
                        directShare * (coneFalloff / dSq)
                    } else {
                        0.0
                    }

                    val bounceTerm = if (bounceShare > 1e-5) {
                        val bounceDistSq = dSq + CEILING_BOUNCE_SQ_M
                        val mildVignette = 1.0 / (1.0 + 0.12 * rSq)
                        bounceShare * (ceilingFillRowBias * mildVignette / bounceDistSq)
                    } else {
                        0.0
                    }

                    val irradiance = (rowScale * (directTerm + bounceTerm)).toFloat()
                    if (irradiance <= 0f) continue

                    val r0 = scratchR[idx]
                    val g0 = scratchG[idx]
                    val b0 = scratchB[idx]

                    // Diffuse surface reflectance proxy preserves high-frequency scene detail &
                    // saturated patches while allowing near-black ambient shadows to illuminate.
                    val albR = (0.28f + 0.72f * r0.coerceIn(0f, 1f))
                    val albG = (0.28f + 0.72f * g0.coerceIn(0f, 1f))
                    val albB = (0.28f + 0.72f * b0.coerceIn(0f, 1f))

                    scratchR[idx] = (r0 + irradiance * specR * albR).coerceAtLeast(0f)
                    scratchG[idx] = (g0 + irradiance * specG * albG).coerceAtLeast(0f)
                    scratchB[idx] = (b0 + irradiance * specB * albB).coerceAtLeast(0f)
                }
            }
        }

        val outSeq = mixFlashSequence(baseFrame.sequence, plan.signature)
        return LinearRadianceFrame(
            width = w,
            height = h,
            red = scratchR,
            green = scratchG,
            blue = scratchB,
            depthMeters = baseFrame.depthMeters,
            dimension = baseFrame.dimension,
            virtualSubjectDistanceM = baseFrame.virtualSubjectDistanceM,
            pose = baseFrame.pose,
            sequence = outSeq,
        )
    }

    private fun resolveShutterAssociatedOpenStart(
        event: FlashEmissionEvent,
        shutterMode: ShutterMode,
        shutterSnap: ShutterSyncSnapshot?,
        shutterLastTick: Long,
        slitTicks: Long,
        exposureTicks: Long,
    ): Long? {
        if (shutterMode == ShutterMode.ELECTRONIC) {
            return shutterSnap?.electronicStartTick ?: shutterLastTick
        }
        val frontStart = shutterSnap?.frontStartTick
        val frontOpen = shutterSnap?.frontOpenTick
        val rearStart = shutterSnap?.rearStartTick
        if (event.isHssTrain && frontStart != null) {
            return frontStart
        }
        if (frontOpen != null && (frontStart == null || frontOpen >= frontStart)) {
            if (
                event.syncMode == FlashSyncMode.REAR_CURTAIN &&
                rearStart != null &&
                abs(event.nominalTriggerTick - rearStart) <= 1_000L
            ) {
                val quenchTicks = (event.quenchDurationUs * TICKS_PER_US.toDouble()).roundToLong()
                val baseOpen = frontOpen - slitTicks
                val rearAdjusted = rearStart + quenchTicks - exposureTicks
                return if (exposureTicks >= slitTicks && rearAdjusted > baseOpen) rearAdjusted else baseOpen
            }
            return frontOpen - slitTicks
        }
        if (frontStart != null) return frontStart
        return if (event.isHssTrain) event.nominalTriggerTick else event.nominalTriggerTick - slitTicks
    }

    private fun resolveDirectOpenStart(
        event: FlashEmissionEvent,
        eventEndTick: Long,
        tExp: Long,
        slitTicks: Long,
        exposureTicks: Long,
        isStillCapture: Boolean,
    ): Long? {
        // Without an active ShutterPort, avoid leaking a finished MAIN_FLASH into later LiveView frames.
        if (!isStillCapture && event.nominalTriggerTick < tExp - 100L && tExp > eventEndTick + 500L) {
            return null
        }
        if (isStillCapture && tExp > eventEndTick + exposureTicks + slitTicks) {
            return null
        }
        if (event.isHssTrain) {
            return if (tExp <= event.nominalTriggerTick + 100L) minOf(tExp, event.nominalTriggerTick) else event.nominalTriggerTick
        }
        if (event.nominalTriggerTick >= tExp + slitTicks / 2L) {
            return tExp
        }
        if (event.syncMode == FlashSyncMode.REAR_CURTAIN) {
            val quenchTicks = (event.quenchDurationUs * TICKS_PER_US.toDouble()).roundToLong()
            return event.nominalTriggerTick + quenchTicks - exposureTicks
        }
        return event.nominalTriggerTick - slitTicks
    }

    companion object {
        const val TICKS_PER_US = 54L
        const val DEFAULT_CURTAIN_TRAVEL_US = 4_000L
        const val DEFAULT_ROLLING_READOUT_US = 125_000L
        private const val NOMINAL_SYNC_EXPOSURE_US = 4_000.0 // 1/250 s normalized emulator baseline
        private const val CALIBRATED_GN_SCALE = 0.0010
        private const val SENSOR_HALF_WIDTH_MM = 21.6
        private const val CEILING_BOUNCE_SQ_M = 4.0 // 2.0 m virtual ceiling path^2
        private const val MIN_DEPTH_METERS = 0.25f
        private const val FALLBACK_2D_DEPTH_METERS = 2.5f
        private const val MAX_RECENT_EVENTS = 16
        private const val LIVE_VIEW_PREFLASH_WINDOW_TICKS = 900_000L
        private const val STILL_READOUT_SLACK_TICKS = 30_000_000L
        private const val SHUTTER_PRE_SLACK_TICKS = 54_000L
        private const val LIVE_SHUTTER_SLACK_TICKS = 540_000L
        private val LN_HALF = -ln(0.5)
        private const val SIG_BASE = 0x517CC1B727220A95L
        private const val SIG_ACTIVE = -7046029254386353131L // 0x9E3779B97F4A7C15L

        fun resolveExposureDurationUs(durationNanos: Long): Double {
            if (durationNanos <= 0L) return 0.0
            return if (durationNanos <= 256_000L) {
                durationNanos.toDouble() * 4.0
            } else {
                durationNanos.toDouble() / 1_000.0
            }
        }

        private fun maxTick(a: Long?, b: Long?): Long? = when {
            a == null -> b
            b == null -> a
            else -> maxOf(a, b)
        }

        private fun mix64(h: Long, v: Long): Long = (h xor v) * 0x9E3779B97F4A7C15UL.toLong()

        private fun mixFlashSequence(baseSeq: Long, flashSig: Long): Long {
            val effBase = if (baseSeq <= 0L) 1L else baseSeq
            val mixed = mix64(effBase, flashSig) and Long.MAX_VALUE
            return if (mixed == 0L) 1L else mixed
        }
    }
}
