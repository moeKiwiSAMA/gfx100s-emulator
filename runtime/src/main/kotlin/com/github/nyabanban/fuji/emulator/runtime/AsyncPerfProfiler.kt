package com.github.nyabanban.fuji.emulator.runtime

import com.github.nyabanban.fuji.emulator.api.PipelineStage
import org.slf4j.Logger
import org.slf4j.LoggerFactory
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import java.nio.file.Path
import java.time.Instant
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.util.ArrayDeque
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Asynchronous sampling performance profiler and live emulation speed telemetry tracker (`fuji-profiler`).
 *
 * Design invariants:
 * - Zero locks shared with the emulation owner thread: the owner thread is the sole writer of
 *   primitive `@Volatile` slice counters and the fixed-size 4 KiB MMIO page table in
 *   [FirmwareTelemetry], while `AsyncPerfProfiler` captures monotonic baseline snapshots and
 *   computes rolling speed/ceiling/stage breakdowns passively.
 * - Deep stack/MMIO sampling defaults OFF (`telemetry.perfProfilingEnabled == false`), adding zero
 *   allocations and zero determinism impact in `discovery` and `strict` modes.
 * - Lightweight emulation speed tracking (`actualSpeed`, `maxAchievableSpeed`, `pacerIdleRatio`,
 *   `realtimeStatus`, and rolling trend history) reads `@Volatile` telemetry & [RealTimePacer]
 *   counters with near-zero overhead even while deep stack sampling is stopped.
 */
class AsyncPerfProfiler(
    private val telemetry: FirmwareTelemetry,
    private val ownerThreadProvider: () -> Thread? = { null },
    private val defaultSampleIntervalMs: Long = DEFAULT_SAMPLE_INTERVAL_MS,
    private val ticksPerRealSecond: Double = DEFAULT_TICKS_PER_REAL_SECOND,
    private val topN: Int = DEFAULT_TOP_N,
    private val clockNanos: () -> Long = System::nanoTime,
    private val pageNameResolver: ((Long) -> String?)? = null,
    private val logger: Logger = LoggerFactory.getLogger(AsyncPerfProfiler::class.java),
    private val infoSink: ((String) -> Unit)? = null,
    private val pacerProvider: () -> RealTimePacer? = { null },
) : AutoCloseable {
    enum class RealtimeStatus {
        REALTIME_LOCKED,
        THROTTLED_BELOW_TARGET,
        OVERCLOCKED,
        UNCAPPED,
    }

    companion object {
        const val DEFAULT_SAMPLE_INTERVAL_MS: Long = 20L
        const val MIN_SAMPLE_INTERVAL_MS: Long = 5L
        const val MAX_SAMPLE_INTERVAL_MS: Long = 1000L
        const val DEFAULT_TOP_N: Int = 15
        const val MAX_SPEED_HISTORY_POINTS: Int = 64
        const val MAX_CALL_TREE_NODES: Int = 4096
        private const val SPEED_BUCKET_INTERVAL_NANOS: Long = 100_000_000L // 100 ms sub-buckets
        private const val SPEED_TARGET_WINDOW_NANOS: Long = 1_000_000_000L // 1.0 s rolling window
        private const val MAX_PHYSICAL_CEILING_MULTIPLIER: Double = 100.0

        /**
         * Calibrated from GFX100S 2.13 `GXUP0004.DAT` `kernel.bin` `0x5A920..0x5A9FC`:
         * hardware `soc-timer` reference clock constant = 54,000,000 Hz (54.00 MHz),
         * matching 10 ms RTOS tick reload `540,000` (`ch7`) and 2.5 ms reload `135,000` (`ch6`).
         */
        const val DEFAULT_TICKS_PER_REAL_SECOND: Double = 54_000_000.0

        private val FILE_TS_FORMAT: DateTimeFormatter =
            DateTimeFormatter.ofPattern("yyyyMMdd-HHmmss", Locale.ROOT).withZone(ZoneOffset.UTC)
    }

    private data class CounterSnapshot(
        val wallNanos: Long,
        val attempts: Long,
        val virtualTick: Long,
        val publishedFrames: Long,
        val cpuNativeNanos: Long,
        val mmioUpcallNanos: Long,
        val wfiJumpNanos: Long,
        val wfiJumpCount: Long,
        val wfiSkippedTicks: Long,
        val sliceCount: Long,
        val sliceExecutedInstructions: Long,
        val mmioCalls: Long,
        val mmioReadCalls: Long,
        val mmioWriteCalls: Long,
        val pageTable: FirmwareTelemetry.MmioPageTableSnapshot,
        val stages: FirmwareTelemetry.StageTelemetrySnapshot,
        val sliceDiag: FirmwareTelemetry.SliceDiagnosticsSnapshot,
    )

    private data class SpeedCheckpoint(
        val wallNanos: Long,
        val virtualTick: Long,
        val attempts: Long,
        val sleptNanos: Long,
        val resyncCount: Long,
        val publishedFrames: Long,
        val stages: FirmwareTelemetry.StageTelemetrySnapshot,
    )

    private data class SpeedHistoryEntry(
        val timestampMs: Long,
        val actualSpeed: Double,
        val maxAchievableSpeed: Double,
        val targetSpeed: Double,
        val uncapped: Boolean,
    )

    private class CallTreeNode(val name: String) {
        var totalSamples: Long = 0L
        var selfSamples: Long = 0L
        val children: LinkedHashMap<String, CallTreeNode> = LinkedHashMap()
    }

    private enum class HostSubsystem {
        CPU,
        ISP,
        VPU,
        SCALER,
        RENDER,
        MMIO,
        PACER_SLEEP,
    }

    private val profilerLock = Any()
    private val speedLock = Any()
    private val running = AtomicBoolean(false)
    private val closed = AtomicBoolean(false)
    @Volatile private var worker: Thread? = null
    @Volatile private var activeSampleIntervalMs: Long = defaultSampleIntervalMs
    @Volatile private var activeSampleStacks: Boolean = true

    private var baseline: CounterSnapshot? = null
    private var frozenEnd: CounterSnapshot? = null
    private var totalSamples: Long = 0L
    private var activeOwnerSamples: Long = 0L
    private val phaseSamples = LongArray(5)
    private val stageSamples = LongArray(FirmwareStage.entries.size + 1)
    private val coreSamples = LongArray(4)
    private val hostSelfFrames = HashMap<String, Long>()
    private val hostInclusiveFrames = HashMap<String, Long>()
    private val guestPcSamples = HashMap<Long, Long>()
    private var callTreeRoot = CallTreeNode("root")
    private var callTreeNodeCount: Int = 1
    private var callTreeTruncated: Boolean = false

    private val speedCheckpoints = ArrayDeque<SpeedCheckpoint>(20)
    private val speedHistory = ArrayDeque<SpeedHistoryEntry>(MAX_SPEED_HISTORY_POINTS + 2)
    private var lastHistoryPushNanos: Long = Long.MIN_VALUE
    private var lastObservedTargetSpeed: Double = Double.NaN
    private var lastObservedUncapped: Boolean? = null

    init {
        resetSpeedWindow(clockNanos())
    }

    fun isRunning(): Boolean = running.get()

    fun isStackSamplingEnabled(): Boolean = activeSampleStacks

    /** Resets the rolling emulation-speed window and trend history to [nowNanos]. */
    fun resetSpeedWindow(nowNanos: Long = clockNanos()) {
        val pacer = pacerProvider()
        synchronized(speedLock) {
            speedCheckpoints.clear()
            speedHistory.clear()
            speedCheckpoints.addLast(captureSpeedCheckpoint(nowNanos, pacer))
            lastHistoryPushNanos = Long.MIN_VALUE
            lastObservedTargetSpeed = pacer?.targetRatio ?: 1.0
            lastObservedUncapped = pacer == null || pacer.uncapped
        }
    }

    /**
     * Clears accumulated deep-profiler stack/MMIO/PC samples and resets the counter baseline
     * (keeping the sampling daemon running if currently active) plus resets rolling speed history.
     */
    @Synchronized
    fun reset(): Map<String, Any?> {
        val now = clockNanos()
        telemetry.resetStageMaxes()
        synchronized(profilerLock) {
            totalSamples = 0L
            activeOwnerSamples = 0L
            phaseSamples.fill(0L)
            stageSamples.fill(0L)
            coreSamples.fill(0L)
            hostSelfFrames.clear()
            hostInclusiveFrames.clear()
            guestPcSamples.clear()
            callTreeRoot = CallTreeNode("root")
            callTreeNodeCount = 1
            callTreeTruncated = false
            frozenEnd = null
            baseline = if (running.get()) captureCounters(now) else null
        }
        resetSpeedWindow(now)
        return reportMap()
    }

    /**
     * Computes live rolling emulation-speed telemetry (`actualSpeed`, `maxAchievableSpeed`,
     * `pacerIdleRatio`, `realtimeStatus`, pipeline breakdown, and recent history points)
     * with zero owner-thread locks.
     */
    fun speedStats(nowNanos: Long = clockNanos()): Map<String, Any?> {
        val pacer = pacerProvider()
        val effectiveTps = pacer?.ticksPerRealSecond ?: ticksPerRealSecond
        val targetSpeed = pacer?.targetRatio ?: 1.0
        val isUncapped = pacer == null || pacer.uncapped
        val current = captureSpeedCheckpoint(nowNanos, pacer)

        val ref: SpeedCheckpoint
        val historySnapshot: List<Map<String, Any>>
        synchronized(speedLock) {
            if (speedCheckpoints.isEmpty() || current.wallNanos < speedCheckpoints.peekLast().wallNanos || current.virtualTick < speedCheckpoints.peekLast().virtualTick) {
                speedCheckpoints.clear()
                speedCheckpoints.addLast(current)
            } else {
                val modeChanged = (lastObservedUncapped != null && lastObservedUncapped != isUncapped) ||
                    (lastObservedTargetSpeed.isFinite() && kotlin.math.abs(lastObservedTargetSpeed - targetSpeed) > 1e-6)
                if (modeChanged) {
                    val mostRecent = speedCheckpoints.peekLast()
                    speedCheckpoints.clear()
                    speedCheckpoints.addLast(mostRecent)
                }
                lastObservedTargetSpeed = targetSpeed
                lastObservedUncapped = isUncapped

                var candidate = speedCheckpoints.peekFirst()
                for (cp in speedCheckpoints) {
                    if (current.wallNanos - cp.wallNanos >= SPEED_TARGET_WINDOW_NANOS) {
                        candidate = cp
                    } else {
                        break
                    }
                }
                ref = candidate

                val tail = speedCheckpoints.peekLast()
                if (current.wallNanos - tail.wallNanos >= SPEED_BUCKET_INTERVAL_NANOS) {
                    speedCheckpoints.addLast(current)
                    while (speedCheckpoints.size > 16 && current.wallNanos - speedCheckpoints.peekFirst().wallNanos > SPEED_TARGET_WINDOW_NANOS * 2) {
                        speedCheckpoints.removeFirst()
                    }
                }
                val metrics = computeWindowMetrics(ref, current, effectiveTps, targetSpeed, isUncapped)
                if (current.wallNanos - ref.wallNanos > 1_000L &&
                    (lastHistoryPushNanos == Long.MIN_VALUE || current.wallNanos - lastHistoryPushNanos >= SPEED_BUCKET_INTERVAL_NANOS)
                ) {
                    speedHistory.addLast(
                        SpeedHistoryEntry(
                            timestampMs = current.wallNanos / 1_000_000L,
                            actualSpeed = round3(metrics.actualSpeed),
                            maxAchievableSpeed = round3(metrics.maxAchievableSpeed),
                            targetSpeed = round3(targetSpeed),
                            uncapped = isUncapped,
                        ),
                    )
                    while (speedHistory.size > MAX_SPEED_HISTORY_POINTS) {
                        speedHistory.removeFirst()
                    }
                    lastHistoryPushNanos = current.wallNanos
                }
                historySnapshot = speedHistory.map { h ->
                    linkedMapOf(
                        "tMs" to h.timestampMs,
                        "actualSpeed" to h.actualSpeed,
                        "maxAchievableSpeed" to h.maxAchievableSpeed,
                        "targetSpeed" to h.targetSpeed,
                        "uncapped" to h.uncapped,
                    )
                }
                val breakdown = computePipelineBreakdown(ref, current, metrics.pacerIdleRatio, isUncapped)
                return buildSpeedStatsMap(
                    metrics = metrics,
                    targetSpeed = targetSpeed,
                    isUncapped = isUncapped,
                    pacer = pacer,
                    effectiveTps = effectiveTps,
                    breakdown = breakdown,
                    history = historySnapshot,
                )
            }
            ref = speedCheckpoints.peekFirst()
            historySnapshot = emptyList()
        }
        val metrics = computeWindowMetrics(ref, current, effectiveTps, targetSpeed, isUncapped)
        val breakdown = computePipelineBreakdown(ref, current, metrics.pacerIdleRatio, isUncapped)
        return buildSpeedStatsMap(
            metrics = metrics,
            targetSpeed = targetSpeed,
            isUncapped = isUncapped,
            pacer = pacer,
            effectiveTps = effectiveTps,
            breakdown = breakdown,
            history = historySnapshot,
        )
    }

    private data class WindowSpeedMetrics(
        val windowSeconds: Double,
        val actualSpeed: Double,
        val maxAchievableSpeed: Double,
        val pacerIdleRatio: Double,
        val busyRatio: Double,
        val effectiveMips: Double,
        val virtualTicksPerSec: Double,
        val windowResyncs: Long,
        val realtimeStatus: RealtimeStatus,
    )

    private fun computeWindowMetrics(
        ref: SpeedCheckpoint,
        current: SpeedCheckpoint,
        effectiveTps: Double,
        targetSpeed: Double,
        isUncapped: Boolean,
    ): WindowSpeedMetrics {
        val deltaWallNanos = (current.wallNanos - ref.wallNanos).coerceAtLeast(0L)
        val deltaVirtualTicks = (current.virtualTick - ref.virtualTick).coerceAtLeast(0L)
        val deltaAttempts = (current.attempts - ref.attempts).coerceAtLeast(0L)
        val deltaSleptNanos = if (isUncapped) 0L else (current.sleptNanos - ref.sleptNanos).coerceIn(0L, deltaWallNanos)
        val deltaResyncs = (current.resyncCount - ref.resyncCount).coerceAtLeast(0L)

        val deltaWallSec = deltaWallNanos / 1_000_000_000.0
        val deltaSleptSec = deltaSleptNanos / 1_000_000_000.0
        val deltaVirtualSec = if (effectiveTps > 0.0) deltaVirtualTicks / effectiveTps else 0.0
        val isPausedIdle = telemetry.paused && deltaVirtualTicks == 0L

        val actualSpeed = if (deltaWallSec > 1e-6 && !isPausedIdle) {
            deltaVirtualSec / deltaWallSec
        } else {
            0.0
        }
        val idleRatio = if (deltaWallSec > 1e-6 && !isUncapped && !isPausedIdle) {
            (deltaSleptSec / deltaWallSec).coerceIn(0.0, 1.0)
        } else {
            0.0
        }
        val busyRatio = (1.0 - idleRatio).coerceIn(0.0, 1.0)
        val maxAchievableSpeed = when {
            deltaWallSec <= 1e-6 || deltaVirtualTicks <= 0L || isPausedIdle -> 0.0
            deltaSleptNanos <= 0L || isUncapped -> actualSpeed
            else -> {
                val minBusyFloorSec = maxOf(deltaWallSec / MAX_PHYSICAL_CEILING_MULTIPLIER, 1e-6)
                val busyWallSec = maxOf(deltaWallSec - deltaSleptSec, minBusyFloorSec)
                maxOf(actualSpeed, deltaVirtualSec / busyWallSec)
            }
        }
        val effectiveMips = if (deltaWallSec > 1e-6 && !isPausedIdle) {
            (deltaAttempts / deltaWallSec) / 1_000_000.0
        } else {
            0.0
        }
        val virtualTicksPerSec = if (deltaWallSec > 1e-6 && !isPausedIdle) {
            deltaVirtualTicks / deltaWallSec
        } else {
            0.0
        }
        val status = when {
            isUncapped -> RealtimeStatus.UNCAPPED
            deltaWallSec > 1e-6 && (telemetry.running || deltaVirtualTicks > 0L) && !telemetry.paused && actualSpeed < targetSpeed * 0.90 ->
                RealtimeStatus.THROTTLED_BELOW_TARGET
            targetSpeed > 1.05 -> RealtimeStatus.OVERCLOCKED
            else -> RealtimeStatus.REALTIME_LOCKED
        }
        return WindowSpeedMetrics(
            windowSeconds = deltaWallSec,
            actualSpeed = actualSpeed,
            maxAchievableSpeed = maxAchievableSpeed,
            pacerIdleRatio = idleRatio,
            busyRatio = busyRatio,
            effectiveMips = effectiveMips,
            virtualTicksPerSec = virtualTicksPerSec,
            windowResyncs = deltaResyncs,
            realtimeStatus = status,
        )
    }

    private fun buildSpeedStatsMap(
        metrics: WindowSpeedMetrics,
        targetSpeed: Double,
        isUncapped: Boolean,
        pacer: RealTimePacer?,
        effectiveTps: Double,
        breakdown: Map<String, Any>,
        history: List<Map<String, Any>>,
    ): Map<String, Any?> = linkedMapOf(
        "actualSpeed" to round3(metrics.actualSpeed),
        "actualPercent" to round1(metrics.actualSpeed * 100.0),
        "maxAchievableSpeed" to round3(metrics.maxAchievableSpeed),
        "maxAchievablePercent" to round1(metrics.maxAchievableSpeed * 100.0),
        "targetSpeed" to round3(targetSpeed),
        "uncapped" to isUncapped,
        "pacerAvailable" to (pacer != null),
        "pacerIdleRatio" to round4(metrics.pacerIdleRatio),
        "headroomPercent" to round1(metrics.pacerIdleRatio * 100.0),
        "busyRatio" to round4(metrics.busyRatio),
        "busyPercent" to round1(metrics.busyRatio * 100.0),
        "effectiveMips" to round2(metrics.effectiveMips),
        "virtualTicksPerSec" to kotlin.math.round(metrics.virtualTicksPerSec).toLong(),
        "ticksPerRealSecond" to effectiveTps,
        "resyncCount" to (pacer?.resyncCount ?: 0L),
        "windowResyncCount" to metrics.windowResyncs,
        "windowSeconds" to round3(metrics.windowSeconds),
        "realtimeStatus" to metrics.realtimeStatus.name,
        "paused" to telemetry.paused,
        "sessionRunning" to telemetry.running,
        "profilerActive" to running.get(),
        "sampleStacks" to activeSampleStacks,
        "ispBackend" to PipelineStage.backendName(telemetry.ispBackendTag),
        "pipelineBreakdown" to breakdown,
        "history" to history,
    )

    private fun captureSpeedCheckpoint(nowNanos: Long, pacer: RealTimePacer?): SpeedCheckpoint = SpeedCheckpoint(
        wallNanos = nowNanos,
        virtualTick = telemetry.virtualTick,
        attempts = telemetry.attempts,
        sleptNanos = pacer?.totalSleptNanos ?: 0L,
        resyncCount = pacer?.resyncCount ?: 0L,
        publishedFrames = telemetry.publishedFrames,
        stages = telemetry.snapshotStages(),
    )

    private fun computePipelineBreakdown(
        ref: SpeedCheckpoint,
        current: SpeedCheckpoint,
        pacerIdleRatio: Double,
        isUncapped: Boolean,
    ): Map<String, Any> {
        val sleepPct = (pacerIdleRatio * 100.0).coerceIn(0.0, 100.0)
        val activePct = (100.0 - sleepPct).coerceIn(0.0, 100.0)
        val ispBackend = PipelineStage.backendName(current.stages.ispBackendTag)
        val deltaWallNanos = (current.wallNanos - ref.wallNanos).coerceAtLeast(0L)
        val deltaSleptNanos = if (isUncapped) 0L else (current.sleptNanos - ref.sleptNanos).coerceIn(0L, deltaWallNanos)

        // Tier 0: always-on exclusive frame/job-boundary probe deltas (zero locks, zero double counting).
        val stageNs = LongArray(PipelineStage.COUNT)
        val stageCalls = LongArray(PipelineStage.COUNT)
        val stageMaxNs = LongArray(PipelineStage.COUNT)
        var measuredStageNs = 0L
        for (i in 0..PipelineStage.IO_AUDIO) {
            val dNs = (current.stages.totalNanos[i] - ref.stages.totalNanos[i]).coerceAtLeast(0L)
            val dCalls = (current.stages.callCounts[i] - ref.stages.callCounts[i]).coerceAtLeast(0L)
            stageNs[i] = dNs
            stageCalls[i] = dCalls
            stageMaxNs[i] = current.stages.maxNanos[i].coerceAtLeast(0L)
            measuredStageNs += dNs
        }
        stageNs[PipelineStage.PACER_IDLE] = deltaSleptNanos
        if (deltaWallNanos > 0L && measuredStageNs > 0L) {
            // Normalize only if cross-thread clock jitter caused measuredStageNs + deltaSleptNanos > deltaWallNanos.
            val busyWall = (deltaWallNanos - deltaSleptNanos).coerceAtLeast(0L)
            val mmioSchedNs = (busyWall - measuredStageNs).coerceAtLeast(0L)
            stageNs[PipelineStage.MMIO_SCHED] = mmioSchedNs
            val denom = maxOf(deltaWallNanos, measuredStageNs + deltaSleptNanos).toDouble()
            val wallSec = deltaWallNanos / 1_000_000_000.0

            val stageRows = ArrayList<Map<String, Any>>(PipelineStage.COUNT)
            for (i in 0 until PipelineStage.COUNT) {
                val ns = stageNs[i]
                val calls = stageCalls[i]
                val pctVal = (ns.toDouble() / denom) * 100.0
                val msPerSec = if (wallSec > 1e-6) (ns / 1_000_000.0) / wallSec else 0.0
                val callsPerSec = if (wallSec > 1e-6) calls / wallSec else 0.0
                val avgUs = if (calls > 0L) (ns.toDouble() / calls.toDouble()) / 1000.0 else 0.0
                val maxUs = stageMaxNs[i] / 1000.0
                stageRows.add(
                    linkedMapOf(
                        "id" to PipelineStage.keyOf(i),
                        "pct" to round1(pctVal),
                        "msPerSec" to round1(msPerSec),
                        "calls" to calls,
                        "callsPerSec" to round1(callsPerSec),
                        "avgMicros" to round1(avgUs),
                        "maxMicros" to round1(maxUs),
                    ),
                )
            }
            fun stagePct(id: Int): Double = round1((stageNs[id].toDouble() / denom) * 100.0)
            return linkedMapOf(
                "source" to "tier0_probes",
                "ispBackend" to ispBackend,
                "cpuPct" to stagePct(PipelineStage.CPU_JIT),
                "ispPct" to stagePct(PipelineStage.ISP_CMOS),
                "vpuPct" to stagePct(PipelineStage.VPU),
                "scalerPct" to stagePct(PipelineStage.SCALER),
                "renderPct" to stagePct(PipelineStage.RENDER),
                "ioAudioPct" to stagePct(PipelineStage.IO_AUDIO),
                "mmioPct" to stagePct(PipelineStage.MMIO_SCHED),
                "pacerSleepPct" to stagePct(PipelineStage.PACER_IDLE),
                "stages" to stageRows,
            )
        }

        val selfEntries: List<Map.Entry<String, Long>>
        val baseSnap: CounterSnapshot?
        val endSnap: CounterSnapshot?
        val isProfActive = running.get()
        synchronized(profilerLock) {
            selfEntries = ArrayList(hostSelfFrames.entries)
            baseSnap = baseline
            endSnap = if (baseSnap != null) {
                if (isProfActive) captureCounters(clockNanos()) else frozenEnd
            } else {
                null
            }
        }

        var cpuW = 0.0
        var ispW = 0.0
        var vpuW = 0.0
        var scalerW = 0.0
        var renderW = 0.0
        var mmioW = 0.0
        for ((frame, count) in selfEntries) {
            if (count <= 0L) continue
            when (classifyHostFrame(frame)) {
                HostSubsystem.CPU -> cpuW += count
                HostSubsystem.ISP -> ispW += count
                HostSubsystem.VPU -> vpuW += count
                HostSubsystem.SCALER -> scalerW += count
                HostSubsystem.RENDER -> renderW += count
                HostSubsystem.MMIO -> mmioW += count
                HostSubsystem.PACER_SLEEP -> Unit
            }
        }

        val activeFrameTotal = cpuW + ispW + vpuW + scalerW + renderW + mmioW
        val sourceMode: String
        if (activeFrameTotal > 0.0) {
            sourceMode = "stack_samples"
            val scale = activePct / activeFrameTotal
            cpuW *= scale
            ispW *= scale
            vpuW *= scale
            scalerW *= scale
            renderW *= scale
            mmioW *= scale
        } else if (baseSnap != null && endSnap != null) {
            val cpuNs = (endSnap.cpuNativeNanos - baseSnap.cpuNativeNanos).coerceAtLeast(0L).toDouble()
            val mmioNs = (endSnap.mmioUpcallNanos - baseSnap.mmioUpcallNanos).coerceAtLeast(0L).toDouble()
            val pageDeltas = computeMmioPageDeltas(
                baseSnap.pageTable,
                endSnap.pageTable,
                (endSnap.mmioCalls - baseSnap.mmioCalls).coerceAtLeast(0L),
            )
            var pIsp = 0.0
            var pVpu = 0.0
            var pScaler = 0.0
            var pRender = 0.0
            var pOther = 0.0
            for (row in pageDeltas) {
                val us = (row["totalMicros"] as? Number)?.toDouble() ?: 0.0
                val dev = (row["device"] as? String).orEmpty()
                when (classifyDeviceName(dev)) {
                    HostSubsystem.ISP -> pIsp += us
                    HostSubsystem.VPU -> pVpu += us
                    HostSubsystem.SCALER -> pScaler += us
                    HostSubsystem.RENDER -> pRender += us
                    else -> pOther += us
                }
            }
            val pageUsTotal = pIsp + pVpu + pScaler + pRender + pOther
            val totalBusyNs = cpuNs + mmioNs
            if (totalBusyNs > 0.0) {
                sourceMode = "slice_counters"
                val cpuShare = (cpuNs / totalBusyNs) * activePct
                val mmioShare = (mmioNs / totalBusyNs) * activePct
                cpuW = cpuShare
                if (pageUsTotal > 0.0) {
                    ispW = mmioShare * (pIsp / pageUsTotal)
                    vpuW = mmioShare * (pVpu / pageUsTotal)
                    scalerW = mmioShare * (pScaler / pageUsTotal)
                    renderW = mmioShare * (pRender / pageUsTotal)
                    mmioW = mmioShare * (pOther / pageUsTotal)
                } else {
                    mmioW = mmioShare
                }
            } else {
                sourceMode = "coarse_pacer"
                cpuW = activePct
            }
        } else {
            sourceMode = "coarse_pacer"
            cpuW = activePct
        }

        val fallbackShares = doubleArrayOf(cpuW, ispW, scalerW, vpuW, renderW, 0.0, sleepPct, mmioW)
        val fallbackRows = (0 until PipelineStage.COUNT).map { id ->
            val p = round1(fallbackShares[id])
            linkedMapOf<String, Any>(
                "id" to PipelineStage.keyOf(id),
                "pct" to p,
                "msPerSec" to round1(p * 10.0),
                "calls" to 0L,
                "callsPerSec" to 0.0,
                "avgMicros" to 0.0,
                "maxMicros" to 0.0,
            )
        }
        return linkedMapOf(
            "source" to sourceMode,
            "ispBackend" to ispBackend,
            "cpuPct" to round1(cpuW),
            "ispPct" to round1(ispW),
            "vpuPct" to round1(vpuW),
            "scalerPct" to round1(scalerW),
            "renderPct" to round1(renderW),
            "ioAudioPct" to 0.0,
            "mmioPct" to round1(mmioW),
            "pacerSleepPct" to round1(sleepPct),
            "stages" to fallbackRows,
        )
    }

    private fun classifyHostFrame(frame: String): HostSubsystem {
        val lower = frame.lowercase(Locale.ROOT)
        return when {
            lower.contains("realtimepacer") || lower.contains("nativeosscheduler") || lower.contains("locksupport.park") || lower.contains("thread.sleep") ->
                HostSubsystem.PACER_SLEEP
            lower.contains("isp") || lower.contains("liveviewdma") || lower.contains("cmos") || lower.contains("lens") || lower.contains("optical") || lower.contains("vulkan") || lower.contains("bayer") ->
                HostSubsystem.ISP
            lower.contains("vpu") || lower.contains("maliv61") || lower.contains("jpeg") || lower.contains("codec") || lower.contains("h264") || lower.contains("hevc") ->
                HostSubsystem.VPU
            lower.contains("scaler") || lower.contains("uniresz") || lower.contains("movdc") ->
                HostSubsystem.SCALER
            lower.contains("vglib") || lower.contains("lcdc") || lower.contains("displaybridge") || lower.contains("nativerender") || lower.contains("display.") ->
                HostSubsystem.RENDER
            lower.contains("dynarmic") || lower.contains("cpu.") || lower.contains("armcpu") || lower.contains("fastram") || lower.contains("mmu") ->
                HostSubsystem.CPU
            else -> HostSubsystem.MMIO
        }
    }

    private fun classifyDeviceName(device: String): HostSubsystem {
        val lower = device.lowercase(Locale.ROOT)
        return when {
            lower.contains("isp") || lower.contains("cmos") || lower.contains("lens") || lower.contains("optical") -> HostSubsystem.ISP
            lower.contains("vpu") || lower.contains("mali") || lower.contains("jpeg") || lower.contains("codec") -> HostSubsystem.VPU
            lower.contains("scaler") || lower.contains("uniresz") || lower.contains("movdc") -> HostSubsystem.SCALER
            lower.contains("vglib") || lower.contains("lcdc") || lower.contains("display") -> HostSubsystem.RENDER
            else -> HostSubsystem.MMIO
        }
    }

    /**
     * Starts (or restarts) asynchronous profiling without touching or locking the owner thread.
     *
     * - Tier 1 (MMIO 4 KiB page histogram & slice-exit/capping diagnostics) is enabled via
     *   `telemetry.perfProfilingEnabled = true`.
     * - Tier 2 (`sampleStacks = true`) additionally captures host JVM stack traces & prefix Call Tree;
     *   setting `sampleStacks = false` avoids JVM safepoint pauses completely while still sampling
     *   lock-free volatile PC/phase/core telemetry and Tier 1 hardware diagnostics.
     */
    @Synchronized
    fun start(
        intervalMs: Long = defaultSampleIntervalMs,
        sampleStacks: Boolean = true,
    ): Map<String, Any?> {
        require(intervalMs in MIN_SAMPLE_INTERVAL_MS..MAX_SAMPLE_INTERVAL_MS) {
            "sampleIntervalMs must be in $MIN_SAMPLE_INTERVAL_MS..$MAX_SAMPLE_INTERVAL_MS"
        }
        check(!closed.get()) { "AsyncPerfProfiler is closed" }
        stopWorkerOnly()
        synchronized(profilerLock) {
            activeSampleIntervalMs = intervalMs
            activeSampleStacks = sampleStacks
            totalSamples = 0L
            activeOwnerSamples = 0L
            phaseSamples.fill(0L)
            stageSamples.fill(0L)
            coreSamples.fill(0L)
            hostSelfFrames.clear()
            hostInclusiveFrames.clear()
            guestPcSamples.clear()
            callTreeRoot = CallTreeNode("root")
            callTreeNodeCount = 1
            callTreeTruncated = false
            frozenEnd = null
            baseline = captureCounters(clockNanos())
        }
        telemetry.perfProfilingEnabled = true
        running.set(true)
        val t = Thread({
            while (running.get() && !closed.get()) {
                try {
                    Thread.sleep(activeSampleIntervalMs)
                } catch (_: InterruptedException) {
                    break
                }
                if (!running.get() || closed.get()) break
                runCatching { sampleOnce(clockNanos()) }
            }
        }, "fuji-profiler").apply {
            isDaemon = true
        }
        worker = t
        t.start()
        return linkedMapOf(
            "active" to true,
            "sampleIntervalMs" to activeSampleIntervalMs,
            "sampleStacks" to activeSampleStacks,
            "ticksPerRealSecond" to ticksPerRealSecond,
        )
    }

    /**
     * Stops the sampling daemon, disables hot-path telemetry collection, freezes counters,
     * and returns the final profiling report map.
     */
    @Synchronized
    fun stop(): Map<String, Any?> {
        val wasRunning = running.getAndSet(false)
        telemetry.perfProfilingEnabled = false
        stopWorkerOnly()
        synchronized(profilerLock) {
            if (wasRunning && baseline != null) {
                frozenEnd = captureCounters(clockNanos())
            }
        }
        return reportMap()
    }

    /**
     * Executes one deterministic lock-free sample (used by both the daemon loop and unit tests).
     * Never acquires the owner lock or mutates guest execution.
     */
    fun sampleOnce(nowNanos: Long = clockNanos()) {
        val captureStacks = activeSampleStacks
        val thread = if (captureStacks) ownerThreadProvider() else null
        val trace = thread?.stackTrace
        val pc = telemetry.currentPc
        val core = telemetry.currentCore
        val phase = telemetry.currentPhase
        val stageMask = telemetry.stageMask
        val isActive = telemetry.running && !telemetry.paused

        synchronized(profilerLock) {
            if (baseline == null) {
                baseline = captureCounters(nowNanos)
            }
            totalSamples += 1L
            if (isActive) {
                activeOwnerSamples += 1L
            }
            val safePhase = if (phase in phaseSamples.indices) phase else FirmwareTelemetry.PHASE_HOST_OTHER
            phaseSamples[safePhase] += 1L

            val highestStage = FirmwareStage.highestReached(stageMask)
            val stageIdx = if (highestStage == null) 0 else highestStage.ordinal + 1
            stageSamples[stageIdx] += 1L

            if (core in 0..3) {
                coreSamples[core] += 1L
            }
            if (pc != 0L) {
                guestPcSamples[pc] = (guestPcSamples[pc] ?: 0L) + 1L
            }
            if (trace != null && trace.isNotEmpty()) {
                val relevant = extractRelevantFrames(trace)
                if (relevant.isNotEmpty()) {
                    val leaf = relevant[0]
                    hostSelfFrames[leaf] = (hostSelfFrames[leaf] ?: 0L) + 1L
                    val seen = HashSet<String>(relevant.size * 2)
                    for (frame in relevant) {
                        if (seen.add(frame)) {
                            hostInclusiveFrames[frame] = (hostInclusiveFrames[frame] ?: 0L) + 1L
                        }
                    }
                    recordCallTreeSample(relevant)
                }
            }
        }
    }

    private fun recordCallTreeSample(leafToRootFrames: List<String>) {
        var node = callTreeRoot
        node.totalSamples += 1L
        for (i in leafToRootFrames.lastIndex downTo 0) {
            val frame = leafToRootFrames[i]
            val existing = node.children[frame]
            if (existing != null) {
                node = existing
                node.totalSamples += 1L
            } else if (callTreeNodeCount < MAX_CALL_TREE_NODES) {
                val created = CallTreeNode(frame)
                created.totalSamples = 1L
                node.children[frame] = created
                callTreeNodeCount += 1
                node = created
            } else {
                callTreeTruncated = true
                break
            }
        }
        node.selfSamples += 1L
    }

    private fun serializeCallTreeNode(node: CallTreeNode): Map<String, Any?> {
        val children = if (node.children.isEmpty()) {
            emptyList()
        } else {
            node.children.values
                .sortedByDescending { it.totalSamples }
                .map { serializeCallTreeNode(it) }
        }
        return linkedMapOf(
            "name" to node.name,
            "totalSamples" to node.totalSamples,
            "selfSamples" to node.selfSamples,
            "children" to children,
        )
    }

    /** Produces the structured JSON-serializable profiling report (safe while running or stopped). */
    fun reportMap(): Map<String, Any?> {
        val now = clockNanos()
        val isActive = running.get()
        val endSnap: CounterSnapshot
        val startSnap: CounterSnapshot
        val samples: Long
        val activeSamples: Long
        val phaseCopy: LongArray
        val stageCopy: LongArray
        val coreCopy: LongArray
        val selfSnapshot: List<Map.Entry<String, Long>>
        val inclusiveSnapshot: List<Map.Entry<String, Long>>
        val pcSnapshot: List<Map.Entry<Long, Long>>
        val intervalMs: Long
        val stacksEnabled: Boolean
        val callTreeSnapshot: Map<String, Any?>
        val treeNodes: Int
        val treeTruncated: Boolean

        synchronized(profilerLock) {
            intervalMs = activeSampleIntervalMs
            stacksEnabled = activeSampleStacks
            val base = baseline
            if (base == null) {
                val empty = captureCounters(now)
                startSnap = empty
                endSnap = empty
            } else {
                startSnap = base
                endSnap = if (isActive) captureCounters(now) else frozenEnd ?: captureCounters(now)
            }
            samples = totalSamples
            activeSamples = activeOwnerSamples
            phaseCopy = phaseSamples.copyOf()
            stageCopy = stageSamples.copyOf()
            coreCopy = coreSamples.copyOf()
            selfSnapshot = hostSelfFrames.entries.sortedByDescending { it.value }.take(topN)
            inclusiveSnapshot = hostInclusiveFrames.entries.sortedByDescending { it.value }.take(topN)
            pcSnapshot = guestPcSamples.entries.sortedByDescending { it.value }.take(topN)
            callTreeSnapshot = serializeCallTreeNode(callTreeRoot)
            treeNodes = callTreeNodeCount
            treeTruncated = callTreeTruncated
        }

        val wallNanos = (endSnap.wallNanos - startSnap.wallNanos).coerceAtLeast(0L)
        val wallSeconds = wallNanos / 1_000_000_000.0
        val attemptsDelta = (endSnap.attempts - startSnap.attempts).coerceAtLeast(0L)
        val virtualTicksDelta = (endSnap.virtualTick - startSnap.virtualTick).coerceAtLeast(0L)
        val framesDelta = (endSnap.publishedFrames - startSnap.publishedFrames).coerceAtLeast(0L)
        val virtualSeconds = if (ticksPerRealSecond > 0.0) virtualTicksDelta / ticksPerRealSecond else 0.0
        val rtr = if (wallSeconds > 0.0) virtualSeconds / wallSeconds else 0.0
        val avgMips = if (wallSeconds > 0.0) (attemptsDelta / wallSeconds) / 1_000_000.0 else 0.0
        val effectiveVirtualMips = if (wallSeconds > 0.0) (virtualTicksDelta / wallSeconds) / 1_000_000.0 else 0.0

        val cpuNativeNanos = (endSnap.cpuNativeNanos - startSnap.cpuNativeNanos).coerceAtLeast(0L)
        val mmioUpcallNanos = (endSnap.mmioUpcallNanos - startSnap.mmioUpcallNanos).coerceAtLeast(0L)
        val wfiJumpNanos = (endSnap.wfiJumpNanos - startSnap.wfiJumpNanos).coerceAtLeast(0L)
        val wfiJumpCount = (endSnap.wfiJumpCount - startSnap.wfiJumpCount).coerceAtLeast(0L)
        val wfiSkippedTicks = (endSnap.wfiSkippedTicks - startSnap.wfiSkippedTicks).coerceAtLeast(0L)
        val sliceCount = (endSnap.sliceCount - startSnap.sliceCount).coerceAtLeast(0L)
        val sliceExecInsns = (endSnap.sliceExecutedInstructions - startSnap.sliceExecutedInstructions).coerceAtLeast(0L)
        val mmioCalls = (endSnap.mmioCalls - startSnap.mmioCalls).coerceAtLeast(0L)
        val mmioReads = (endSnap.mmioReadCalls - startSnap.mmioReadCalls).coerceAtLeast(0L)
        val mmioWrites = (endSnap.mmioWriteCalls - startSnap.mmioWriteCalls).coerceAtLeast(0L)

        val avgSliceInsns = if (sliceCount > 0L) sliceExecInsns.toDouble() / sliceCount.toDouble() else 0.0
        val wfiRatioPct = if (virtualTicksDelta > 0L) (wfiSkippedTicks.toDouble() / virtualTicksDelta.toDouble()) * 100.0 else 0.0
        val mmioCallsPerSec = if (wallSeconds > 0.0) mmioCalls / wallSeconds else 0.0
        val mmioCallsPer10MTicks = if (virtualTicksDelta > 0L) (mmioCalls * 10_000_000.0) / virtualTicksDelta.toDouble() else 0.0
        val mmioCallsPer10MAttempts = if (attemptsDelta > 0L) (mmioCalls * 10_000_000.0) / attemptsDelta.toDouble() else 0.0

        val cpuNativePct = pct(cpuNativeNanos, wallNanos)
        val mmioUpcallPct = pct(mmioUpcallNanos, wallNanos)
        val wfiJumpPct = pct(wfiJumpNanos, wallNanos)
        val accountedNanos = cpuNativeNanos + mmioUpcallNanos + wfiJumpNanos
        val hostOtherNanos = (wallNanos - accountedNanos).coerceAtLeast(0L)
        val hostOtherPct = pct(hostOtherNanos, wallNanos)

        val topMmioPages = computeMmioPageDeltas(startSnap.pageTable, endSnap.pageTable, mmioCalls)
        val pageOverflowDelta = (endSnap.pageTable.overflowHits - startSnap.pageTable.overflowHits).coerceAtLeast(0L)

        val phaseBreakdown = linkedMapOf<String, Any>()
        for (i in phaseCopy.indices) {
            phaseBreakdown[FirmwareTelemetry.phaseName(i)] = linkedMapOf(
                "samples" to phaseCopy[i],
                "pct" to round2(pct(phaseCopy[i], samples)),
            )
        }

        val stageBreakdown = linkedMapOf<String, Any>()
        if (stageCopy[0] > 0L) {
            stageBreakdown["NONE"] = linkedMapOf("samples" to stageCopy[0], "pct" to round2(pct(stageCopy[0], samples)))
        }
        for (stage in FirmwareStage.entries) {
            val count = stageCopy[stage.ordinal + 1]
            if (count > 0L) {
                stageBreakdown[stage.label] = linkedMapOf("samples" to count, "pct" to round2(pct(count, samples)))
            }
        }

        val topSelfList = selfSnapshot.map { (frame, count) ->
            linkedMapOf(
                "frame" to frame,
                "samples" to count,
                "pct" to round2(pct(count, samples)),
            )
        }
        val topInclusiveList = inclusiveSnapshot.map { (frame, count) ->
            linkedMapOf(
                "frame" to frame,
                "samples" to count,
                "pct" to round2(pct(count, samples)),
            )
        }
        val topPcList = pcSnapshot.map { (pc, count) ->
            linkedMapOf(
                "pcHex" to String.format(Locale.ROOT, "0x%08X", pc and 0xffffffffL),
                "pc" to pc,
                "samples" to count,
                "pct" to round2(pct(count, samples)),
            )
        }

        val liveSpeed = speedStats(now)
        @Suppress("UNCHECKED_CAST")
        val pipelineBreakdown = liveSpeed["pipelineBreakdown"] as Map<String, Any>
        val sliceDiagnostics = computeSliceDiagnosticsDelta(startSnap.sliceDiag, endSnap.sliceDiag)
        val ispBackend = PipelineStage.backendName(endSnap.stages.ispBackendTag)

        return linkedMapOf(
            "schema" to 2,
            "active" to isActive,
            "smpHostThreads" to telemetry.smpHostThreadsEnabled,
            "sampleIntervalMs" to intervalMs,
            "sampleStacks" to stacksEnabled,
            "ispBackend" to ispBackend,
            "totalSamples" to samples,
            "activeOwnerSamples" to activeSamples,
            "wallSeconds" to round4(wallSeconds),
            "virtualTicksDelta" to virtualTicksDelta,
            "virtualSeconds" to round4(virtualSeconds),
            "ticksPerRealSecond" to ticksPerRealSecond,
            "realTimeRatio" to round4(rtr),
            "attemptsDelta" to attemptsDelta,
            "publishedFramesDelta" to framesDelta,
            "avgMips" to round3(avgMips),
            "effectiveVirtualMips" to round3(effectiveVirtualMips),
            "speedStats" to liveSpeed,
            "pipelineBreakdown" to pipelineBreakdown,
            "sliceMetrics" to linkedMapOf(
                "sliceCount" to sliceCount,
                "avgNativeSliceInstructions" to round2(avgSliceInsns),
                "cpuNativeSeconds" to round4(cpuNativeNanos / 1e9),
                "cpuNativePct" to round2(cpuNativePct),
                "mmioUpcallSeconds" to round4(mmioUpcallNanos / 1e9),
                "mmioUpcallPct" to round2(mmioUpcallPct),
                "wfiJumpSeconds" to round4(wfiJumpNanos / 1e9),
                "wfiJumpPct" to round2(wfiJumpPct),
                "hostOtherSeconds" to round4(hostOtherNanos / 1e9),
                "hostOtherPct" to round2(hostOtherPct),
                "wfiJumpCount" to wfiJumpCount,
                "wfiSkippedTicks" to wfiSkippedTicks,
                "wfiRatioPct" to round2(wfiRatioPct),
            ),
            "sliceDiagnostics" to sliceDiagnostics,
            "mmioMetrics" to linkedMapOf(
                "totalCalls" to mmioCalls,
                "reads" to mmioReads,
                "writes" to mmioWrites,
                "callsPerSec" to round1(mmioCallsPerSec),
                "callsPer10MTicks" to round1(mmioCallsPer10MTicks),
                "callsPer10MAttempts" to round1(mmioCallsPer10MAttempts),
                "pageTableOverflowHits" to pageOverflowDelta,
            ),
            "coreSamples" to linkedMapOf(
                "core0" to coreCopy[0],
                "core1" to coreCopy[1],
                "core2" to coreCopy[2],
                "core3" to coreCopy[3],
            ),
            "phaseSamples" to phaseBreakdown,
            "stageSamples" to stageBreakdown,
            "topHostSelfFrames" to topSelfList,
            "topHostInclusiveFrames" to topInclusiveList,
            "topMmioPages" to topMmioPages,
            "topGuestPcs" to topPcList,
            "callTree" to callTreeSnapshot,
            "callTreeNodes" to treeNodes,
            "callTreeTruncated" to treeTruncated,
        )
    }

    /** Formats a readable ASCII performance summary report. */
    @Suppress("UNCHECKED_CAST")
    fun formatTextReport(): String {
        val data = reportMap()
        val slice = data["sliceMetrics"] as Map<String, Any?>
        val mmio = data["mmioMetrics"] as Map<String, Any?>
        val speed = data["speedStats"] as Map<String, Any?>
        val pipeline = data["pipelineBreakdown"] as Map<String, Any?>
        val selfFrames = data["topHostSelfFrames"] as List<Map<String, Any?>>
        val inclFrames = data["topHostInclusiveFrames"] as List<Map<String, Any?>>
        val mmioPages = data["topMmioPages"] as List<Map<String, Any?>>
        val guestPcs = data["topGuestPcs"] as List<Map<String, Any?>>
        val phases = data["phaseSamples"] as Map<String, Map<String, Any?>>

        val sb = StringBuilder(2048)
        sb.appendLine("================ [FUJI-PROFILER SUMMARY] ================")
        sb.appendLine(
            String.format(
                Locale.ROOT,
                "State: %s | SMP-MT: %s | Interval: %dms | Samples: %d (active=%d)",
                if (data["active"] == true) "RUNNING" else "STOPPED",
                if (data["smpHostThreads"] == true) "ON" else "OFF",
                (data["sampleIntervalMs"] as Number).toLong(),
                (data["totalSamples"] as Number).toLong(),
                (data["activeOwnerSamples"] as Number).toLong(),
            ),
        )
        sb.appendLine(
            String.format(
                Locale.ROOT,
                "Live Speed: Actual=%.3fx | Max Achievable=%.3fx | Target=%s | Headroom=%.1f%% | Status=%s",
                (speed["actualSpeed"] as Number).toDouble(),
                (speed["maxAchievableSpeed"] as Number).toDouble(),
                if (speed["uncapped"] == true) "UNCAPPED" else String.format(Locale.ROOT, "%.2fx", (speed["targetSpeed"] as Number).toDouble()),
                (speed["headroomPercent"] as Number).toDouble(),
                speed["realtimeStatus"],
            ),
        )
        sb.appendLine(
            String.format(
                Locale.ROOT,
                "Wall Time: %.4fs | Virtual Time: %.4fs (%.0f ticks/s) | Real-Time Ratio (RTR): %.4fx",
                (data["wallSeconds"] as Number).toDouble(),
                (data["virtualSeconds"] as Number).toDouble(),
                (data["ticksPerRealSecond"] as Number).toDouble(),
                (data["realTimeRatio"] as Number).toDouble(),
            ),
        )
        sb.appendLine(
            String.format(
                Locale.ROOT,
                "Guest Attempts: %,d | Virtual Ticks: %,d | Avg MIPS: %.3f | Eff Virtual MIPS: %.3f | Frames: +%d",
                (data["attemptsDelta"] as Number).toLong(),
                (data["virtualTicksDelta"] as Number).toLong(),
                (data["avgMips"] as Number).toDouble(),
                (data["effectiveVirtualMips"] as Number).toDouble(),
                (data["publishedFramesDelta"] as Number).toLong(),
            ),
        )
        sb.appendLine(
            String.format(
                Locale.ROOT,
                "Pipeline Share: CPU=%.1f%% | ISP=%.1f%% | VPU=%.1f%% | Scaler=%.1f%% | Render=%.1f%% | MMIO=%.1f%% | Idle=%.1f%%",
                (pipeline["cpuPct"] as Number).toDouble(),
                (pipeline["ispPct"] as Number).toDouble(),
                (pipeline["vpuPct"] as Number).toDouble(),
                (pipeline["scalerPct"] as Number).toDouble(),
                (pipeline["renderPct"] as Number).toDouble(),
                (pipeline["mmioPct"] as Number).toDouble(),
                (pipeline["pacerSleepPct"] as Number).toDouble(),
            ),
        )
        sb.appendLine(
            String.format(
                Locale.ROOT,
                "Slices: %,d (avg %.1f insns/slice) | WFI Jumps: %,d (skipped %,d ticks, %.2f%% of vticks)",
                (slice["sliceCount"] as Number).toLong(),
                (slice["avgNativeSliceInstructions"] as Number).toDouble(),
                (slice["wfiJumpCount"] as Number).toLong(),
                (slice["wfiSkippedTicks"] as Number).toLong(),
                (slice["wfiRatioPct"] as Number).toDouble(),
            ),
        )
        sb.appendLine(
            String.format(
                Locale.ROOT,
                "Wall Breakdown: CPU_NATIVE=%.2f%% (%.4fs) | MMIO_UPCALL=%.2f%% (%.4fs) | WFI_JUMP=%.2f%% (%.4fs) | HOST_OTHER=%.2f%% (%.4fs)",
                (slice["cpuNativePct"] as Number).toDouble(),
                (slice["cpuNativeSeconds"] as Number).toDouble(),
                (slice["mmioUpcallPct"] as Number).toDouble(),
                (slice["mmioUpcallSeconds"] as Number).toDouble(),
                (slice["wfiJumpPct"] as Number).toDouble(),
                (slice["wfiJumpSeconds"] as Number).toDouble(),
                (slice["hostOtherPct"] as Number).toDouble(),
                (slice["hostOtherSeconds"] as Number).toDouble(),
            ),
        )
        sb.appendLine(
            String.format(
                Locale.ROOT,
                "MMIO Upcalls: %,d (R=%,d, W=%,d) | %.1f calls/s | %.1f calls/10M vticks | %.1f calls/10M attempts",
                (mmio["totalCalls"] as Number).toLong(),
                (mmio["reads"] as Number).toLong(),
                (mmio["writes"] as Number).toLong(),
                (mmio["callsPerSec"] as Number).toDouble(),
                (mmio["callsPer10MTicks"] as Number).toDouble(),
                (mmio["callsPer10MAttempts"] as Number).toDouble(),
            ),
        )
        val phaseLine = phases.entries.joinToString(" | ") { (k, v) ->
            String.format(Locale.ROOT, "%s=%d (%.1f%%)", k, (v["samples"] as Number).toLong(), (v["pct"] as Number).toDouble())
        }
        sb.appendLine("Sampled Phases: $phaseLine")

        if (mmioPages.isNotEmpty()) {
            sb.appendLine("--- Top MMIO 4KiB Pages ---")
            for (row in mmioPages) {
                sb.appendLine(
                    String.format(
                        Locale.ROOT,
                        "  %-10s %-28s hits=%-10d (%5.1f%%) R=%-9d W=%-9d total=%.2fms avg=%.0fns",
                        row["pageBaseHex"],
                        (row["device"] as? String ?: "unknown").take(28),
                        (row["totalHits"] as Number).toLong(),
                        (row["pctOfMmio"] as Number).toDouble(),
                        (row["reads"] as Number).toLong(),
                        (row["writes"] as Number).toLong(),
                        (row["totalMicros"] as Number).toDouble() / 1000.0,
                        (row["avgNanos"] as Number).toDouble(),
                    ),
                )
            }
        }
        if (selfFrames.isNotEmpty()) {
            sb.appendLine("--- Top Host Stack Self Frames ---")
            for (row in selfFrames) {
                sb.appendLine(
                    String.format(
                        Locale.ROOT,
                        "  %5.1f%% (%5d)  %s",
                        (row["pct"] as Number).toDouble(),
                        (row["samples"] as Number).toLong(),
                        row["frame"],
                    ),
                )
            }
        }
        if (inclFrames.isNotEmpty()) {
            sb.appendLine("--- Top Host Stack Inclusive Frames ---")
            for (row in inclFrames) {
                sb.appendLine(
                    String.format(
                        Locale.ROOT,
                        "  %5.1f%% (%5d)  %s",
                        (row["pct"] as Number).toDouble(),
                        (row["samples"] as Number).toLong(),
                        row["frame"],
                    ),
                )
            }
        }
        if (guestPcs.isNotEmpty()) {
            sb.appendLine("--- Top Sampled Guest PCs ---")
            for (row in guestPcs) {
                sb.appendLine(
                    String.format(
                        Locale.ROOT,
                        "  %5.1f%% (%5d)  %s",
                        (row["pct"] as Number).toDouble(),
                        (row["samples"] as Number).toLong(),
                        row["pcHex"],
                    ),
                )
            }
        }
        sb.append("=================================================================")
        return sb.toString()
    }

    /**
     * Emits the profiler report to SLF4J (`logs/latest.log`) and optionally writes a standalone
     * `logs/profiler-<utc-timestamp>.txt` file when [logsDir] is provided.
     */
    fun exportReport(logsDir: Path? = null): Path? {
        val text = formatTextReport()
        val sink = infoSink
        if (sink != null) sink(text) else logger.info("\n{}", text)
        if (logsDir == null) return null
        return runCatching {
            Files.createDirectories(logsDir)
            val stamp = FILE_TS_FORMAT.format(Instant.now())
            val out = logsDir.resolve("profiler-$stamp.txt")
            Files.writeString(out, text + "\n", StandardCharsets.UTF_8)
            out
        }.getOrNull()
    }

    /**
     * Renders a self-contained single-file HTML/CSS/JS interactive performance report
     * with Tier 0 stage bars, Tier 1 MMIO & slice-cap tables,
     * and Tier 2 interactive Flame Graph + Expandable Call Tree.
     */
    fun renderHtmlReport(): String = ProfilerHtmlReport.render(reportMap())

    /**
     * Writes a standalone `fuji-profiler-<utc-timestamp>.html` report into [logsDir] (defaults to `./logs`)
     * and returns the saved file path.
     */
    fun exportHtmlReport(logsDir: Path? = null): Path? {
        val dir = logsDir ?: Path.of("logs")
        val html = renderHtmlReport()
        return runCatching {
            Files.createDirectories(dir)
            val stamp = FILE_TS_FORMAT.format(Instant.now())
            val out = dir.resolve("fuji-profiler-$stamp.html")
            Files.writeString(out, html, StandardCharsets.UTF_8)
            out
        }.getOrNull()
    }

    private fun computeSliceDiagnosticsDelta(
        start: FirmwareTelemetry.SliceDiagnosticsSnapshot,
        end: FirmwareTelemetry.SliceDiagnosticsSnapshot,
    ): Map<String, Any?> {
        var totalExits = 0L
        val reasonCounts = ArrayList<Pair<String, Long>>()
        for (i in end.stopReasons.indices) {
            val d = (end.stopReasons[i] - start.stopReasons[i]).coerceAtLeast(0L)
            if (d > 0L) {
                totalExits += d
                reasonCounts.add(FirmwareTelemetry.stopReasonName(i) to d)
            }
        }
        reasonCounts.sortByDescending { it.second }
        val exitList = reasonCounts.map { (name, count) ->
            linkedMapOf(
                "reason" to name,
                "count" to count,
                "pct" to round2(pct(count, totalExits)),
            )
        }

        val baseCaps = HashMap<String, Long>()
        for (i in start.capDeviceKeys.indices) {
            val k = start.capDeviceKeys[i] ?: continue
            baseCaps[k] = start.capDeviceCounts[i]
        }
        var totalCaps = 0L
        val capPairs = ArrayList<Pair<String, Long>>()
        for (i in end.capDeviceKeys.indices) {
            val k = end.capDeviceKeys[i] ?: continue
            val d = (end.capDeviceCounts[i] - (baseCaps[k] ?: 0L)).coerceAtLeast(0L)
            if (d > 0L) {
                totalCaps += d
                capPairs.add(k to d)
            }
        }
        capPairs.sortByDescending { it.second }
        val capList = capPairs.take(topN).map { (dev, count) ->
            linkedMapOf(
                "device" to dev,
                "count" to count,
                "pct" to round2(pct(count, totalCaps)),
            )
        }

        val batchDelta = (end.nativeBatchCount - start.nativeBatchCount).coerceAtLeast(0L)
        val singleDelta = (end.singleStepCount - start.singleStepCount).coerceAtLeast(0L)
        val budgetDelta = (end.budgetTotal - start.budgetTotal).coerceAtLeast(0L)
        val totalSlices = batchDelta + singleDelta
        val avgBudget = if (totalSlices > 0L) budgetDelta.toDouble() / totalSlices.toDouble() else 0.0
        val shortenedDelta = (end.deadlineShortenedCount - start.deadlineShortenedCount).coerceAtLeast(0L)
        val overflowDelta = (end.capOverflowHits - start.capOverflowHits).coerceAtLeast(0L)
        return linkedMapOf(
            "avgBudget" to round1(avgBudget),
            "nativeBatchCount" to batchDelta,
            "singleStepCount" to singleDelta,
            "deadlineShortenedCount" to shortenedDelta,
            "capOverflowHits" to overflowDelta,
            "exitReasons" to exitList,
            "topCapDevices" to capList,
        )
    }

    private fun captureCounters(nowNanos: Long): CounterSnapshot = CounterSnapshot(
        wallNanos = nowNanos,
        attempts = telemetry.attempts,
        virtualTick = telemetry.virtualTick,
        publishedFrames = telemetry.publishedFrames,
        cpuNativeNanos = telemetry.cpuNativeNanos,
        mmioUpcallNanos = telemetry.mmioUpcallNanos,
        wfiJumpNanos = telemetry.wfiJumpNanos,
        wfiJumpCount = telemetry.wfiJumpCount,
        wfiSkippedTicks = telemetry.wfiSkippedTicks,
        sliceCount = telemetry.sliceCount,
        sliceExecutedInstructions = telemetry.sliceExecutedInstructions,
        mmioCalls = telemetry.mmioCalls,
        mmioReadCalls = telemetry.mmioReadCalls,
        mmioWriteCalls = telemetry.mmioWriteCalls,
        pageTable = telemetry.snapshotMmioPages(),
        stages = telemetry.snapshotStages(),
        sliceDiag = telemetry.snapshotSliceDiagnostics(),
    )

    private fun computeMmioPageDeltas(
        start: FirmwareTelemetry.MmioPageTableSnapshot,
        end: FirmwareTelemetry.MmioPageTableSnapshot,
        totalMmioCalls: Long,
    ): List<Map<String, Any?>> {
        val baseReads = HashMap<Long, Long>()
        val baseWrites = HashMap<Long, Long>()
        val baseNanos = HashMap<Long, Long>()
        for (i in start.pageKeys.indices) {
            val k = start.pageKeys[i]
            if (k >= 0L) {
                baseReads[k] = start.reads[i]
                baseWrites[k] = start.writes[i]
                baseNanos[k] = start.nanos[i]
            }
        }
        data class PageDelta(val pageBase: Long, val reads: Long, val writes: Long, val nanos: Long) {
            val total: Long get() = reads + writes
        }
        val deltas = ArrayList<PageDelta>()
        for (i in end.pageKeys.indices) {
            val k = end.pageKeys[i]
            if (k < 0L) continue
            val r = (end.reads[i] - (baseReads[k] ?: 0L)).coerceAtLeast(0L)
            val w = (end.writes[i] - (baseWrites[k] ?: 0L)).coerceAtLeast(0L)
            val ns = (end.nanos[i] - (baseNanos[k] ?: 0L)).coerceAtLeast(0L)
            if (r + w > 0L) {
                deltas.add(PageDelta(k shl 12, r, w, ns))
            }
        }
        deltas.sortByDescending { it.total }
        return deltas.take(topN).map { d ->
            val avgNs = if (d.total > 0L) d.nanos.toDouble() / d.total.toDouble() else 0.0
            val device = pageNameResolver?.invoke(d.pageBase) ?: "unmapped/unknown"
            linkedMapOf(
                "pageBaseHex" to String.format(Locale.ROOT, "0x%08X", d.pageBase and 0xffffffffL),
                "pageBase" to d.pageBase,
                "device" to device,
                "reads" to d.reads,
                "writes" to d.writes,
                "totalHits" to d.total,
                "pctOfMmio" to round2(pct(d.total, totalMmioCalls)),
                "totalMicros" to round2(d.nanos / 1000.0),
                "avgNanos" to round1(avgNs),
            )
        }
    }

    private fun extractRelevantFrames(trace: Array<StackTraceElement>): List<String> {
        val result = ArrayList<String>(minOf(trace.size, 24))
        for (el in trace) {
            val cls = el.className
            if (cls == "java.lang.Thread" && el.methodName == "getStackTrace") continue
            val shortCls = cls.removePrefix("com.github.nyabanban.fuji.emulator.")
            result.add("$shortCls.${el.methodName}")
            if (result.size >= 24) break
        }
        return result
    }

    private fun stopWorkerOnly() {
        val previous = worker ?: return
        running.set(false)
        telemetry.perfProfilingEnabled = false
        previous.interrupt()
        try {
            if (Thread.currentThread() !== previous) {
                previous.join(2_000L)
            }
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        } finally {
            worker = null
        }
    }

    private fun pct(part: Long, total: Long): Double = if (total > 0L) (part.toDouble() / total.toDouble()) * 100.0 else 0.0
    private fun round1(v: Double): Double = kotlin.math.round(v * 10.0) / 10.0
    private fun round2(v: Double): Double = kotlin.math.round(v * 100.0) / 100.0
    private fun round3(v: Double): Double = kotlin.math.round(v * 1000.0) / 1000.0
    private fun round4(v: Double): Double = kotlin.math.round(v * 10000.0) / 10000.0

    @Synchronized
    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        running.set(false)
        telemetry.perfProfilingEnabled = false
        stopWorkerOnly()
    }
}
