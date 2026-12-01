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
 * Asynchronous sampling performance profiler, rolling time-window slicer, and live emulation speed
 * telemetry tracker (`fuji-profiler`).
 *
 * Design invariants:
 * - Zero locks shared with the emulation owner thread: the owner thread is the sole writer of
 *   primitive `@Volatile` slice counters, Tier 0 stage probes, and the fixed-size 4 KiB MMIO page
 *   table in [FirmwareTelemetry], while `AsyncPerfProfiler` captures monotonic snapshots and
 *   computes rolling speed/ceiling/stage breakdowns passively.
 * - Deep stack/MMIO sampling defaults OFF (`telemetry.perfProfilingEnabled == false`), adding zero
 *   allocations and zero determinism impact in `discovery` and `strict` modes.
 * - Maintains a strictly bounded ring buffer of up to [MAX_WINDOW_BUCKETS] (`300` × 1-second)
 *   buckets enabling instant time-window slicing (`ALL`, `LAST_SECONDS`, `SINCE_EPOCH`, `RANGE`).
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
    private val jitStatsProvider: () -> JitCacheStats? = { null },
) : AutoCloseable {
    /** Cumulative native Dynarmic JIT-cache & Fastmem invalidation counters snapshot (pulled on demand). */
    data class JitCacheStats(
        val clearTotal: Long = 0L,
        val clearIciallu: Long = 0L,
        val clearPtDirty: Long = 0L,
        val clearSctlrTlb: Long = 0L,
        val clearHostApi: Long = 0L,
        val clearXcoreApply: Long = 0L,
        val invalidateRangeTotal: Long = 0L,
        val fastmemInvalidateAllTotal: Long = 0L,
        val fastmemMprotectCalls: Long = 0L,
        val fastmemInvalidateNanos: Long = 0L,
        val ptWriteCodeDirtyTotal: Long = 0L,
    ) {
        operator fun minus(base: JitCacheStats): JitCacheStats = JitCacheStats(
            clearTotal = (clearTotal - base.clearTotal).coerceAtLeast(0L),
            clearIciallu = (clearIciallu - base.clearIciallu).coerceAtLeast(0L),
            clearPtDirty = (clearPtDirty - base.clearPtDirty).coerceAtLeast(0L),
            clearSctlrTlb = (clearSctlrTlb - base.clearSctlrTlb).coerceAtLeast(0L),
            clearHostApi = (clearHostApi - base.clearHostApi).coerceAtLeast(0L),
            clearXcoreApply = (clearXcoreApply - base.clearXcoreApply).coerceAtLeast(0L),
            invalidateRangeTotal = (invalidateRangeTotal - base.invalidateRangeTotal).coerceAtLeast(0L),
            fastmemInvalidateAllTotal = (fastmemInvalidateAllTotal - base.fastmemInvalidateAllTotal).coerceAtLeast(0L),
            fastmemMprotectCalls = (fastmemMprotectCalls - base.fastmemMprotectCalls).coerceAtLeast(0L),
            fastmemInvalidateNanos = (fastmemInvalidateNanos - base.fastmemInvalidateNanos).coerceAtLeast(0L),
            ptWriteCodeDirtyTotal = (ptWriteCodeDirtyTotal - base.ptWriteCodeDirtyTotal).coerceAtLeast(0L),
        )

        operator fun plus(other: JitCacheStats): JitCacheStats = JitCacheStats(
            clearTotal = clearTotal + other.clearTotal,
            clearIciallu = clearIciallu + other.clearIciallu,
            clearPtDirty = clearPtDirty + other.clearPtDirty,
            clearSctlrTlb = clearSctlrTlb + other.clearSctlrTlb,
            clearHostApi = clearHostApi + other.clearHostApi,
            clearXcoreApply = clearXcoreApply + other.clearXcoreApply,
            invalidateRangeTotal = invalidateRangeTotal + other.invalidateRangeTotal,
            fastmemInvalidateAllTotal = fastmemInvalidateAllTotal + other.fastmemInvalidateAllTotal,
            fastmemMprotectCalls = fastmemMprotectCalls + other.fastmemMprotectCalls,
            fastmemInvalidateNanos = fastmemInvalidateNanos + other.fastmemInvalidateNanos,
            ptWriteCodeDirtyTotal = ptWriteCodeDirtyTotal + other.ptWriteCodeDirtyTotal,
        )

        companion object {
            val ZERO = JitCacheStats()
        }
    }
    enum class RealtimeStatus {
        REALTIME_LOCKED,
        THROTTLED_BELOW_TARGET,
        OVERCLOCKED,
        UNCAPPED,
    }

    /** Time-window selector for [reportMap], [renderHtmlReport], and [exportHtmlReport]. */
    sealed class WindowSpec {
        data object All : WindowSpec()
        data class LastSeconds(val seconds: Int) : WindowSpec() {
            init {
                require(seconds in 1..MAX_WINDOW_BUCKETS) {
                    "windowSec must be in 1..$MAX_WINDOW_BUCKETS"
                }
            }
        }

        data class SinceEpoch(val sinceMs: Long) : WindowSpec() {
            init {
                require(sinceMs >= 0L) { "sinceMs must be non-negative" }
            }
        }

        data class Range(val fromMs: Long, val toMs: Long) : WindowSpec() {
            init {
                require(fromMs >= 0L && toMs >= fromMs) {
                    "fromMs..toMs must be a valid non-negative range (fromMs <= toMs)"
                }
            }
        }

        fun querySuffix(): String = when (this) {
            is All -> ""
            is LastSeconds -> "?windowSec=$seconds"
            is SinceEpoch -> "?sinceMs=$sinceMs"
            is Range -> "?fromMs=$fromMs&toMs=$toMs"
        }

        companion object {
            val ALL: WindowSpec get() = All

            fun fromParams(
                window: String? = null,
                windowSec: Int? = null,
                sinceMs: Long? = null,
                fromMs: Long? = null,
                toMs: Long? = null,
            ): WindowSpec {
                if (fromMs != null || toMs != null) {
                    require(fromMs != null) { "toMs requires fromMs" }
                    return if (toMs != null) Range(fromMs, toMs) else SinceEpoch(fromMs)
                }
                if (sinceMs != null) {
                    return SinceEpoch(sinceMs)
                }
                if (windowSec != null) {
                    return LastSeconds(windowSec)
                }
                val norm = window?.trim()?.lowercase(Locale.ROOT).orEmpty()
                if (norm.isEmpty() || norm == "all" || norm == "full") {
                    return All
                }
                val parsedSec = when {
                    norm.endsWith("m") -> norm.removeSuffix("m").toIntOrNull()?.times(60)
                    norm.endsWith("s") -> norm.removeSuffix("s").toIntOrNull()
                    else -> norm.toIntOrNull()
                } ?: throw IllegalArgumentException("invalid window '$window'")
                return LastSeconds(parsedSec)
            }
        }
    }

    companion object {
        const val DEFAULT_SAMPLE_INTERVAL_MS: Long = 20L
        const val MIN_SAMPLE_INTERVAL_MS: Long = 5L
        const val MAX_SAMPLE_INTERVAL_MS: Long = 1000L
        const val DEFAULT_TOP_N: Int = 15
        const val MAX_SPEED_HISTORY_POINTS: Int = 64
        const val MAX_CALL_TREE_NODES: Int = 4096
        const val MAX_CALL_TREE_DEPTH: Int = 14 // 2 JSON levels/frame -> <=30 nesting depth (within Formats maxNestingDepth=32)
        const val MAX_WINDOW_BUCKETS: Int = 300 // 5 minutes of 1-second buckets
        private const val MAX_BUCKET_CALL_TREE_NODES: Int = 512
        private const val MAX_BUCKET_MMIO_PAGES: Int = 32
        private const val BUCKET_DURATION_NANOS: Long = 1_000_000_000L // 1.0 s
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
        val sleptNanos: Long,
        val resyncCount: Long,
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
        val jitStats: JitCacheStats?,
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

    private data class CompactPageDelta(
        val pageBase: Long,
        val reads: Long,
        val writes: Long,
        val nanos: Long,
    ) {
        val total: Long get() = reads + writes
    }

    private class CallTreeNode(val name: String) {
        var totalSamples: Long = 0L
        var selfSamples: Long = 0L
        val children: LinkedHashMap<String, CallTreeNode> = LinkedHashMap()
    }

    private class TimeWindowBucket(
        val startEpochMs: Long,
        val endEpochMs: Long,
        val wallNanos: Long,
        val attemptsDelta: Long,
        val virtualTicksDelta: Long,
        val sleptNanosDelta: Long,
        val resyncDelta: Long,
        val publishedFramesDelta: Long,
        val targetSpeed: Double,
        val uncapped: Boolean,
        val cpuNativeNanos: Long,
        val mmioUpcallNanos: Long,
        val wfiJumpNanos: Long,
        val wfiJumpCount: Long,
        val wfiSkippedTicks: Long,
        val sliceCount: Long,
        val sliceExecutedInstructions: Long,
        val mmioCalls: Long,
        val mmioReads: Long,
        val mmioWrites: Long,
        val pageOverflowHits: Long,
        val stageNanos: LongArray,
        val stageCalls: LongArray,
        val stageMaxNanos: LongArray,
        val ispBackendTag: Int,
        val mmioPageDeltas: List<CompactPageDelta>,
        val sliceStopReasons: LongArray,
        val sliceCapDevices: Map<String, Long>,
        val sliceNativeBatchCount: Long,
        val sliceSingleStepCount: Long,
        val sliceBudgetTotal: Long,
        val sliceDeadlineShortened: Long,
        val sliceCapOverflow: Long,
        val jitStatsSupported: Boolean,
        val jitStatsDelta: JitCacheStats,
        val totalSamples: Long,
        val activeOwnerSamples: Long,
        val phaseSamples: LongArray,
        val stageSamples: LongArray,
        val coreSamples: LongArray,
        val hostSelfFrames: Map<String, Long>,
        val hostInclusiveFrames: Map<String, Long>,
        val guestPcSamples: Map<Long, Long>,
        val callTree: CallTreeNode?,
    )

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

    private val anchorEpochMs: Long = System.currentTimeMillis()
    private val anchorClockNanos: Long = clockNanos()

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

    // Bounded 1-second time-window ring buffer (protected by profilerLock)
    private val windowBuckets = ArrayDeque<TimeWindowBucket>(MAX_WINDOW_BUCKETS + 2)
    private var openBucketStart: CounterSnapshot? = null
    private var openBucketTotalSamples: Long = 0L
    private var openBucketActiveSamples: Long = 0L
    private val openBucketPhaseSamples = LongArray(5)
    private val openBucketStageSamples = LongArray(FirmwareStage.entries.size + 1)
    private val openBucketCoreSamples = LongArray(4)
    private val openBucketSelfFrames = HashMap<String, Long>()
    private val openBucketInclusiveFrames = HashMap<String, Long>()
    private val openBucketGuestPcs = HashMap<Long, Long>()
    private var openBucketCallTree: CallTreeNode? = null
    private var openBucketTreeNodes: Int = 0

    private val speedCheckpoints = ArrayDeque<SpeedCheckpoint>(20)
    private val speedHistory = ArrayDeque<SpeedHistoryEntry>(MAX_SPEED_HISTORY_POINTS + 2)
    private var lastHistoryPushNanos: Long = Long.MIN_VALUE
    private var lastObservedTargetSpeed: Double = Double.NaN
    private var lastObservedUncapped: Boolean? = null

    init {
        val initNow = clockNanos()
        resetSpeedWindow(initNow)
        synchronized(profilerLock) {
            openBucketStart = captureCounters(initNow)
        }
    }

    fun isRunning(): Boolean = running.get()

    fun isStackSamplingEnabled(): Boolean = activeSampleStacks

    /** Monotonic epoch milliseconds aligned to [clockNanos] (deterministic under fake test clocks). */
    fun currentEpochMs(nowNanos: Long = clockNanos()): Long =
        anchorEpochMs + ((nowNanos - anchorClockNanos) / 1_000_000L)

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

    private fun clearOpenBucketSamplesLocked(nextStart: CounterSnapshot) {
        openBucketStart = nextStart
        openBucketTotalSamples = 0L
        openBucketActiveSamples = 0L
        openBucketPhaseSamples.fill(0L)
        openBucketStageSamples.fill(0L)
        openBucketCoreSamples.fill(0L)
        openBucketSelfFrames.clear()
        openBucketInclusiveFrames.clear()
        openBucketGuestPcs.clear()
        openBucketCallTree = null
        openBucketTreeNodes = 0
    }

    private fun buildBucketBetweenLocked(start: CounterSnapshot, end: CounterSnapshot): TimeWindowBucket {
        val pacer = pacerProvider()
        val isUncapped = pacer == null || pacer.uncapped
        val targetSpeed = pacer?.targetRatio ?: 1.0
        val wallNs = (end.wallNanos - start.wallNanos).coerceAtLeast(0L)
        val sleptNs = if (isUncapped) 0L else (end.sleptNanos - start.sleptNanos).coerceIn(0L, wallNs)
        val stNs = LongArray(PipelineStage.COUNT)
        val stCalls = LongArray(PipelineStage.COUNT)
        val stMax = LongArray(PipelineStage.COUNT)
        var measuredNs = 0L
        for (i in 0..PipelineStage.IO_AUDIO) {
            val dNs = (end.stages.totalNanos[i] - start.stages.totalNanos[i]).coerceAtLeast(0L)
            val dCalls = (end.stages.callCounts[i] - start.stages.callCounts[i]).coerceAtLeast(0L)
            stNs[i] = dNs
            stCalls[i] = dCalls
            stMax[i] = end.stages.maxNanos[i].coerceAtLeast(0L)
            measuredNs += dNs
        }
        stNs[PipelineStage.PACER_IDLE] = sleptNs
        stNs[PipelineStage.MMIO_SCHED] = ((wallNs - sleptNs) - measuredNs).coerceAtLeast(0L)

        val pageDeltas = extractCompactPageDeltas(start.pageTable, end.pageTable, MAX_BUCKET_MMIO_PAGES)
        val stopDeltas = LongArray(end.sliceDiag.stopReasons.size) { idx ->
            (end.sliceDiag.stopReasons[idx] - start.sliceDiag.stopReasons[idx]).coerceAtLeast(0L)
        }
        val baseCaps = HashMap<String, Long>()
        for (i in start.sliceDiag.capDeviceKeys.indices) {
            val k = start.sliceDiag.capDeviceKeys[i] ?: continue
            baseCaps[k] = start.sliceDiag.capDeviceCounts[i]
        }
        val capMap = LinkedHashMap<String, Long>()
        for (i in end.sliceDiag.capDeviceKeys.indices) {
            val k = end.sliceDiag.capDeviceKeys[i] ?: continue
            val d = (end.sliceDiag.capDeviceCounts[i] - (baseCaps[k] ?: 0L)).coerceAtLeast(0L)
            if (d > 0L) capMap[k] = d
        }

        return TimeWindowBucket(
            startEpochMs = currentEpochMs(start.wallNanos),
            endEpochMs = currentEpochMs(end.wallNanos),
            wallNanos = wallNs,
            attemptsDelta = (end.attempts - start.attempts).coerceAtLeast(0L),
            virtualTicksDelta = (end.virtualTick - start.virtualTick).coerceAtLeast(0L),
            sleptNanosDelta = sleptNs,
            resyncDelta = (end.resyncCount - start.resyncCount).coerceAtLeast(0L),
            publishedFramesDelta = (end.publishedFrames - start.publishedFrames).coerceAtLeast(0L),
            targetSpeed = targetSpeed,
            uncapped = isUncapped,
            cpuNativeNanos = (end.cpuNativeNanos - start.cpuNativeNanos).coerceAtLeast(0L),
            mmioUpcallNanos = (end.mmioUpcallNanos - start.mmioUpcallNanos).coerceAtLeast(0L),
            wfiJumpNanos = (end.wfiJumpNanos - start.wfiJumpNanos).coerceAtLeast(0L),
            wfiJumpCount = (end.wfiJumpCount - start.wfiJumpCount).coerceAtLeast(0L),
            wfiSkippedTicks = (end.wfiSkippedTicks - start.wfiSkippedTicks).coerceAtLeast(0L),
            sliceCount = (end.sliceCount - start.sliceCount).coerceAtLeast(0L),
            sliceExecutedInstructions = (end.sliceExecutedInstructions - start.sliceExecutedInstructions).coerceAtLeast(0L),
            mmioCalls = (end.mmioCalls - start.mmioCalls).coerceAtLeast(0L),
            mmioReads = (end.mmioReadCalls - start.mmioReadCalls).coerceAtLeast(0L),
            mmioWrites = (end.mmioWriteCalls - start.mmioWriteCalls).coerceAtLeast(0L),
            pageOverflowHits = (end.pageTable.overflowHits - start.pageTable.overflowHits).coerceAtLeast(0L),
            stageNanos = stNs,
            stageCalls = stCalls,
            stageMaxNanos = stMax,
            ispBackendTag = end.stages.ispBackendTag,
            mmioPageDeltas = pageDeltas,
            sliceStopReasons = stopDeltas,
            sliceCapDevices = capMap,
            sliceNativeBatchCount = (end.sliceDiag.nativeBatchCount - start.sliceDiag.nativeBatchCount).coerceAtLeast(0L),
            sliceSingleStepCount = (end.sliceDiag.singleStepCount - start.sliceDiag.singleStepCount).coerceAtLeast(0L),
            sliceBudgetTotal = (end.sliceDiag.budgetTotal - start.sliceDiag.budgetTotal).coerceAtLeast(0L),
            sliceDeadlineShortened = (end.sliceDiag.deadlineShortenedCount - start.sliceDiag.deadlineShortenedCount).coerceAtLeast(0L),
            sliceCapOverflow = (end.sliceDiag.capOverflowHits - start.sliceDiag.capOverflowHits).coerceAtLeast(0L),
            jitStatsSupported = end.jitStats != null,
            jitStatsDelta = if (end.jitStats != null) {
                end.jitStats - (start.jitStats ?: JitCacheStats.ZERO)
            } else {
                JitCacheStats.ZERO
            },
            totalSamples = openBucketTotalSamples,
            activeOwnerSamples = openBucketActiveSamples,
            phaseSamples = openBucketPhaseSamples.copyOf(),
            stageSamples = openBucketStageSamples.copyOf(),
            coreSamples = openBucketCoreSamples.copyOf(),
            hostSelfFrames = if (openBucketSelfFrames.isEmpty()) emptyMap() else HashMap(openBucketSelfFrames),
            hostInclusiveFrames = if (openBucketInclusiveFrames.isEmpty()) emptyMap() else HashMap(openBucketInclusiveFrames),
            guestPcSamples = if (openBucketGuestPcs.isEmpty()) emptyMap() else HashMap(openBucketGuestPcs),
            callTree = openBucketCallTree,
        )
    }

    private fun flushCompletedWindowBucketsLocked(nowNanos: Long) {
        val openStart = openBucketStart
        if (openStart == null || nowNanos < openStart.wallNanos) {
            clearOpenBucketSamplesLocked(captureCounters(nowNanos))
            return
        }
        if (nowNanos - openStart.wallNanos >= BUCKET_DURATION_NANOS) {
            val endSnap = captureCounters(nowNanos)
            val sealed = buildBucketBetweenLocked(openStart, endSnap)
            windowBuckets.addLast(sealed)
            while (windowBuckets.size > MAX_WINDOW_BUCKETS) {
                windowBuckets.removeFirst()
            }
            clearOpenBucketSamplesLocked(endSnap)
        }
    }

    /**
     * Clears accumulated deep-profiler stack/MMIO/PC samples, time-window buckets, and counter
     * baseline (keeping the sampling daemon running if currently active) plus resets speed history.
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
            val snap = captureCounters(now)
            baseline = if (running.get()) snap else null
            windowBuckets.clear()
            clearOpenBucketSamplesLocked(snap)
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
        synchronized(profilerLock) {
            flushCompletedWindowBucketsLocked(nowNanos)
        }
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
                            timestampMs = currentEpochMs(current.wallNanos),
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
    ): WindowSpeedMetrics = computeWindowMetricsFromDeltas(
        deltaWallNanos = (current.wallNanos - ref.wallNanos).coerceAtLeast(0L),
        deltaVirtualTicks = (current.virtualTick - ref.virtualTick).coerceAtLeast(0L),
        deltaAttempts = (current.attempts - ref.attempts).coerceAtLeast(0L),
        rawSleptNanos = (current.sleptNanos - ref.sleptNanos).coerceAtLeast(0L),
        deltaResyncs = (current.resyncCount - ref.resyncCount).coerceAtLeast(0L),
        effectiveTps = effectiveTps,
        targetSpeed = targetSpeed,
        isUncapped = isUncapped,
    )

    private fun computeWindowMetricsFromDeltas(
        deltaWallNanos: Long,
        deltaVirtualTicks: Long,
        deltaAttempts: Long,
        rawSleptNanos: Long,
        deltaResyncs: Long,
        effectiveTps: Double,
        targetSpeed: Double,
        isUncapped: Boolean,
    ): WindowSpeedMetrics {
        val deltaSleptNanos = if (isUncapped) 0L else rawSleptNanos.coerceIn(0L, deltaWallNanos)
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

    private fun buildTier0StageBreakdownMap(
        deltaWallNanos: Long,
        deltaSleptNanos: Long,
        stageNs: LongArray,
        stageCalls: LongArray,
        stageMaxNs: LongArray,
        ispBackend: String,
        source: String = "tier0_probes",
    ): Map<String, Any>? {
        var measuredStageNs = 0L
        for (i in 0..PipelineStage.IO_AUDIO) {
            measuredStageNs += stageNs[i]
        }
        if (deltaWallNanos <= 0L || measuredStageNs <= 0L) return null
        val busyWall = (deltaWallNanos - deltaSleptNanos).coerceAtLeast(0L)
        stageNs[PipelineStage.PACER_IDLE] = deltaSleptNanos
        stageNs[PipelineStage.MMIO_SCHED] = (busyWall - measuredStageNs).coerceAtLeast(0L)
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
            "source" to source,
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

        val stageNs = LongArray(PipelineStage.COUNT)
        val stageCalls = LongArray(PipelineStage.COUNT)
        val stageMaxNs = LongArray(PipelineStage.COUNT)
        for (i in 0..PipelineStage.IO_AUDIO) {
            stageNs[i] = (current.stages.totalNanos[i] - ref.stages.totalNanos[i]).coerceAtLeast(0L)
            stageCalls[i] = (current.stages.callCounts[i] - ref.stages.callCounts[i]).coerceAtLeast(0L)
            stageMaxNs[i] = current.stages.maxNanos[i].coerceAtLeast(0L)
        }
        buildTier0StageBreakdownMap(deltaWallNanos, deltaSleptNanos, stageNs, stageCalls, stageMaxNs, ispBackend)?.let {
            return it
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

        return buildFallbackPipelineBreakdown(selfEntries, baseSnap, endSnap, activePct, sleepPct, ispBackend)
    }

    private fun buildFallbackPipelineBreakdown(
        selfEntries: Collection<Map.Entry<String, Long>>,
        baseSnap: CounterSnapshot?,
        endSnap: CounterSnapshot?,
        activePct: Double,
        sleepPct: Double,
        ispBackend: String,
    ): Map<String, Any> {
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
        val now = clockNanos()
        synchronized(profilerLock) {
            flushCompletedWindowBucketsLocked(now)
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
            telemetry.resetStageMaxes()
            baseline = captureCounters(now)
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
        val now = clockNanos()
        synchronized(profilerLock) {
            flushCompletedWindowBucketsLocked(now)
            if (wasRunning && baseline != null) {
                frozenEnd = captureCounters(now)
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
            if (openBucketStart == null) {
                clearOpenBucketSamplesLocked(captureCounters(nowNanos))
            }
            totalSamples += 1L
            openBucketTotalSamples += 1L
            if (isActive) {
                activeOwnerSamples += 1L
                openBucketActiveSamples += 1L
            }
            val safePhase = if (phase in phaseSamples.indices) phase else FirmwareTelemetry.PHASE_HOST_OTHER
            phaseSamples[safePhase] += 1L
            openBucketPhaseSamples[safePhase] += 1L

            val highestStage = FirmwareStage.highestReached(stageMask)
            val stageIdx = if (highestStage == null) 0 else highestStage.ordinal + 1
            stageSamples[stageIdx] += 1L
            openBucketStageSamples[stageIdx] += 1L

            if (core in 0..3) {
                coreSamples[core] += 1L
                openBucketCoreSamples[core] += 1L
            }
            if (pc != 0L) {
                guestPcSamples[pc] = (guestPcSamples[pc] ?: 0L) + 1L
                openBucketGuestPcs[pc] = (openBucketGuestPcs[pc] ?: 0L) + 1L
            }
            if (trace != null && trace.isNotEmpty()) {
                val relevant = extractRelevantFrames(trace)
                if (relevant.isNotEmpty()) {
                    val leaf = relevant[0]
                    hostSelfFrames[leaf] = (hostSelfFrames[leaf] ?: 0L) + 1L
                    openBucketSelfFrames[leaf] = (openBucketSelfFrames[leaf] ?: 0L) + 1L
                    val seen = HashSet<String>(relevant.size * 2)
                    for (frame in relevant) {
                        if (seen.add(frame)) {
                            hostInclusiveFrames[frame] = (hostInclusiveFrames[frame] ?: 0L) + 1L
                            openBucketInclusiveFrames[frame] = (openBucketInclusiveFrames[frame] ?: 0L) + 1L
                        }
                    }
                    recordCallTreeSample(relevant)
                    recordOpenBucketCallTreeSample(relevant)
                }
            }
            flushCompletedWindowBucketsLocked(nowNanos)
        }
    }

    private fun recordCallTreeSample(leafToRootFrames: List<String>) {
        var node = callTreeRoot
        node.totalSamples += 1L
        val startIdx = minOf(leafToRootFrames.lastIndex, MAX_CALL_TREE_DEPTH - 1)
        for (i in startIdx downTo 0) {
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

    private fun recordOpenBucketCallTreeSample(leafToRootFrames: List<String>) {
        val root = openBucketCallTree ?: CallTreeNode("root").also {
            openBucketCallTree = it
            openBucketTreeNodes = 1
        }
        var node: CallTreeNode = root
        node.totalSamples += 1L
        val startIdx = minOf(leafToRootFrames.lastIndex, MAX_CALL_TREE_DEPTH - 1)
        for (i in startIdx downTo 0) {
            val frame = leafToRootFrames[i]
            val existing = node.children[frame]
            if (existing != null) {
                node = existing
                node.totalSamples += 1L
            } else if (openBucketTreeNodes < MAX_BUCKET_CALL_TREE_NODES) {
                val created = CallTreeNode(frame)
                created.totalSamples = 1L
                node.children[frame] = created
                openBucketTreeNodes += 1
                node = created
            } else {
                break
            }
        }
        node.selfSamples += 1L
    }

    private data class MergedCallTreeResult(
        val root: CallTreeNode,
        val nodeCount: Int,
        val truncated: Boolean,
    )

    private fun mergeCallTrees(trees: List<CallTreeNode>): MergedCallTreeResult {
        val mergedRoot = CallTreeNode("root")
        var nodeCount = 1
        var truncated = false

        fun mergeChildren(src: CallTreeNode, dst: CallTreeNode) {
            dst.totalSamples += src.totalSamples
            dst.selfSamples += src.selfSamples
            for ((name, srcChild) in src.children) {
                val existing = dst.children[name]
                if (existing != null) {
                    mergeChildren(srcChild, existing)
                } else if (nodeCount < MAX_CALL_TREE_NODES) {
                    val created = CallTreeNode(name)
                    dst.children[name] = created
                    nodeCount += 1
                    mergeChildren(srcChild, created)
                } else {
                    truncated = true
                    dst.selfSamples += srcChild.totalSamples
                }
            }
        }

        for (t in trees) {
            mergeChildren(t, mergedRoot)
        }
        return MergedCallTreeResult(mergedRoot, nodeCount, truncated)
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

    /** Produces the full-session profiling report (100% backwards-compatible default). */
    fun reportMap(): Map<String, Any?> = reportMap(WindowSpec.ALL)

    /** Produces the structured JSON-serializable profiling report sliced by [windowSpec]. */
    fun reportMap(windowSpec: WindowSpec): Map<String, Any?> {
        val now = clockNanos()
        val nowMs = currentEpochMs(now)
        val liveSpeed = speedStats(now)
        if (windowSpec !== WindowSpec.All) {
            return buildWindowedReportMap(windowSpec, now, nowMs, liveSpeed)
        }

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
        val windowMeta: Map<String, Any?>

        synchronized(profilerLock) {
            flushCompletedWindowBucketsLocked(now)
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
            windowMeta = buildWindowMetadataLocked(
                spec = WindowSpec.All,
                resolvedFromMs = currentEpochMs(startSnap.wallNanos),
                resolvedToMs = currentEpochMs(endSnap.wallNanos),
                matchedBucketCount = windowBuckets.size,
                nowMs = nowMs,
            )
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

        val ispBackend = PipelineStage.backendName(endSnap.stages.ispBackendTag)
        val pacer = pacerProvider()
        val isUncapped = pacer == null || pacer.uncapped
        val cumulativeSleptNanos = if (isUncapped) {
            0L
        } else {
            (endSnap.sleptNanos - startSnap.sleptNanos).coerceIn(0L, wallNanos)
        }
        val cumulativeMetrics = computeWindowMetricsFromDeltas(
            deltaWallNanos = wallNanos,
            deltaVirtualTicks = virtualTicksDelta,
            deltaAttempts = attemptsDelta,
            rawSleptNanos = cumulativeSleptNanos,
            deltaResyncs = (endSnap.resyncCount - startSnap.resyncCount).coerceAtLeast(0L),
            effectiveTps = pacer?.ticksPerRealSecond ?: ticksPerRealSecond,
            targetSpeed = pacer?.targetRatio ?: 1.0,
            isUncapped = isUncapped,
        )
        val cumulativeBreakdown = if (wallNanos > 0L) {
            val dNs = LongArray(PipelineStage.COUNT)
            val dCalls = LongArray(PipelineStage.COUNT)
            val dMax = LongArray(PipelineStage.COUNT)
            for (i in 0 until PipelineStage.COUNT) {
                dNs[i] = (endSnap.stages.totalNanos[i] - startSnap.stages.totalNanos[i]).coerceAtLeast(0L)
                dCalls[i] = (endSnap.stages.callCounts[i] - startSnap.stages.callCounts[i]).coerceAtLeast(0L)
                dMax[i] = endSnap.stages.maxNanos[i].coerceAtLeast(0L)
            }
            buildTier0StageBreakdownMap(
                deltaWallNanos = wallNanos,
                deltaSleptNanos = cumulativeSleptNanos,
                stageNs = dNs,
                stageCalls = dCalls,
                stageMaxNs = dMax,
                ispBackend = ispBackend,
                source = "tier0_probes_cumulative",
            )
        } else {
            null
        }
        @Suppress("UNCHECKED_CAST")
        val pipelineBreakdown = cumulativeBreakdown ?: (liveSpeed["pipelineBreakdown"] as Map<String, Any>)
        val sliceDiagnostics = computeSliceDiagnosticsDelta(startSnap.sliceDiag, endSnap.sliceDiag)
        val jitStatsSupported = endSnap.jitStats != null
        val jitStatsDelta = if (endSnap.jitStats != null) {
            endSnap.jitStats - (startSnap.jitStats ?: JitCacheStats.ZERO)
        } else {
            JitCacheStats.ZERO
        }

        return assembleReportMap(
            isActive = isActive,
            intervalMs = intervalMs,
            stacksEnabled = stacksEnabled,
            ispBackend = ispBackend,
            samples = samples,
            activeSamples = activeSamples,
            wallSeconds = wallSeconds,
            virtualTicksDelta = virtualTicksDelta,
            virtualSeconds = virtualSeconds,
            rtr = rtr,
            cumulativeMaxAchievableSpeed = if (wallNanos > 0L) cumulativeMetrics.maxAchievableSpeed else null,
            cumulativeHeadroomPercent = if (wallNanos > 0L) cumulativeMetrics.pacerIdleRatio * 100.0 else null,
            attemptsDelta = attemptsDelta,
            framesDelta = framesDelta,
            avgMips = avgMips,
            effectiveVirtualMips = effectiveVirtualMips,
            speedStatsMap = liveSpeed,
            pipelineBreakdown = pipelineBreakdown,
            sliceCount = sliceCount,
            avgSliceInsns = avgSliceInsns,
            cpuNativeNanos = cpuNativeNanos,
            cpuNativePct = cpuNativePct,
            mmioUpcallNanos = mmioUpcallNanos,
            mmioUpcallPct = mmioUpcallPct,
            wfiJumpNanos = wfiJumpNanos,
            wfiJumpPct = wfiJumpPct,
            hostOtherNanos = hostOtherNanos,
            hostOtherPct = hostOtherPct,
            wfiJumpCount = wfiJumpCount,
            wfiSkippedTicks = wfiSkippedTicks,
            wfiRatioPct = wfiRatioPct,
            sliceDiagnostics = sliceDiagnostics,
            jitStatsSupported = jitStatsSupported,
            jitStatsDelta = jitStatsDelta,
            mmioCalls = mmioCalls,
            mmioReads = mmioReads,
            mmioWrites = mmioWrites,
            mmioCallsPerSec = mmioCallsPerSec,
            mmioCallsPer10MTicks = mmioCallsPer10MTicks,
            mmioCallsPer10MAttempts = mmioCallsPer10MAttempts,
            pageOverflowDelta = pageOverflowDelta,
            coreCopy = coreCopy,
            phaseCopy = phaseCopy,
            stageCopy = stageCopy,
            selfSnapshot = selfSnapshot,
            inclusiveSnapshot = inclusiveSnapshot,
            topMmioPages = topMmioPages,
            pcSnapshot = pcSnapshot,
            callTreeSnapshot = callTreeSnapshot,
            treeNodes = treeNodes,
            treeTruncated = treeTruncated,
            windowMeta = windowMeta,
        )
    }

    private fun buildWindowedReportMap(
        spec: WindowSpec,
        nowNanos: Long,
        nowMs: Long,
        liveSpeed: Map<String, Any?>,
    ): Map<String, Any?> {
        val queryFromMs: Long
        val queryToMs: Long
        when (spec) {
            is WindowSpec.All -> {
                queryFromMs = 0L
                queryToMs = nowMs
            }
            is WindowSpec.LastSeconds -> {
                queryToMs = nowMs
                queryFromMs = (nowMs - spec.seconds * 1_000L).coerceAtLeast(0L)
            }
            is WindowSpec.SinceEpoch -> {
                queryFromMs = spec.sinceMs
                queryToMs = maxOf(nowMs, spec.sinceMs)
            }
            is WindowSpec.Range -> {
                queryFromMs = spec.fromMs
                queryToMs = spec.toMs
            }
        }

        val isActive = running.get()
        val intervalMs: Long
        val stacksEnabled: Boolean
        val selected: List<TimeWindowBucket>
        val windowMeta: Map<String, Any?>

        synchronized(profilerLock) {
            flushCompletedWindowBucketsLocked(nowNanos)
            intervalMs = activeSampleIntervalMs
            stacksEnabled = activeSampleStacks
            val candidates = ArrayList<TimeWindowBucket>(windowBuckets.size + 1)
            for (b in windowBuckets) {
                // Include bucket if its midpoint or span falls within [queryFromMs, queryToMs]
                val midMs = (b.startEpochMs + b.endEpochMs) / 2L
                if (b.endEpochMs > queryFromMs && b.startEpochMs < queryToMs && midMs in queryFromMs..queryToMs) {
                    candidates.add(b)
                } else if (b.startEpochMs >= queryFromMs && b.endEpochMs <= queryToMs) {
                    candidates.add(b)
                }
            }
            val openStart = openBucketStart
            if (openStart != null && nowNanos > openStart.wallNanos) {
                val partialEnd = captureCounters(nowNanos)
                val partial = buildBucketBetweenLocked(openStart, partialEnd)
                if (partial.endEpochMs > queryFromMs && partial.startEpochMs <= queryToMs) {
                    candidates.add(partial)
                }
            }
            selected = candidates
            val effFrom = selected.firstOrNull()?.startEpochMs ?: queryFromMs
            val effTo = selected.lastOrNull()?.endEpochMs ?: queryToMs
            windowMeta = buildWindowMetadataLocked(
                spec = spec,
                resolvedFromMs = effFrom,
                resolvedToMs = effTo,
                matchedBucketCount = selected.size,
                nowMs = nowMs,
            )
        }

        var wallNanos = 0L
        var attemptsDelta = 0L
        var virtualTicksDelta = 0L
        var sleptNanosDelta = 0L
        var resyncDelta = 0L
        var framesDelta = 0L
        var cpuNativeNanos = 0L
        var mmioUpcallNanos = 0L
        var wfiJumpNanos = 0L
        var wfiJumpCount = 0L
        var wfiSkippedTicks = 0L
        var sliceCount = 0L
        var sliceExecInsns = 0L
        var mmioCalls = 0L
        var mmioReads = 0L
        var mmioWrites = 0L
        var pageOverflowDelta = 0L
        val stageNs = LongArray(PipelineStage.COUNT)
        val stageCalls = LongArray(PipelineStage.COUNT)
        val stageMax = LongArray(PipelineStage.COUNT)
        var ispBackendTag = telemetry.ispBackendTag

        val mergedPages = HashMap<Long, CompactPageDelta>()
        var stopReasonLen = 0
        for (b in selected) {
            if (b.sliceStopReasons.size > stopReasonLen) stopReasonLen = b.sliceStopReasons.size
        }
        val mergedStopReasons = LongArray(stopReasonLen)
        val mergedCapDevices = HashMap<String, Long>()
        var nativeBatches = 0L
        var singleSteps = 0L
        var budgetTotal = 0L
        var shortenedTotal = 0L
        var capOverflowTotal = 0L
        var jitStatsSupported = false
        var jitStatsDelta = JitCacheStats.ZERO

        var samples = 0L
        var activeSamples = 0L
        val phaseCopy = LongArray(5)
        val stageCopy = LongArray(FirmwareStage.entries.size + 1)
        val coreCopy = LongArray(4)
        val mergedSelf = HashMap<String, Long>()
        val mergedIncl = HashMap<String, Long>()
        val mergedPcs = HashMap<Long, Long>()
        val bucketTrees = ArrayList<CallTreeNode>()
        val windowHistory = ArrayList<Map<String, Any>>(selected.size)

        val pacer = pacerProvider()
        val effectiveTps = pacer?.ticksPerRealSecond ?: ticksPerRealSecond

        for (b in selected) {
            wallNanos += b.wallNanos
            attemptsDelta += b.attemptsDelta
            virtualTicksDelta += b.virtualTicksDelta
            sleptNanosDelta += b.sleptNanosDelta
            resyncDelta += b.resyncDelta
            framesDelta += b.publishedFramesDelta
            cpuNativeNanos += b.cpuNativeNanos
            mmioUpcallNanos += b.mmioUpcallNanos
            wfiJumpNanos += b.wfiJumpNanos
            wfiJumpCount += b.wfiJumpCount
            wfiSkippedTicks += b.wfiSkippedTicks
            sliceCount += b.sliceCount
            sliceExecInsns += b.sliceExecutedInstructions
            mmioCalls += b.mmioCalls
            mmioReads += b.mmioReads
            mmioWrites += b.mmioWrites
            pageOverflowDelta += b.pageOverflowHits
            ispBackendTag = b.ispBackendTag

            for (i in 0 until PipelineStage.COUNT) {
                stageNs[i] += b.stageNanos[i]
                stageCalls[i] += b.stageCalls[i]
                if (b.stageMaxNanos[i] > stageMax[i]) stageMax[i] = b.stageMaxNanos[i]
            }
            for (pd in b.mmioPageDeltas) {
                val prev = mergedPages[pd.pageBase]
                mergedPages[pd.pageBase] = if (prev == null) {
                    pd
                } else {
                    CompactPageDelta(pd.pageBase, prev.reads + pd.reads, prev.writes + pd.writes, prev.nanos + pd.nanos)
                }
            }
            for (i in b.sliceStopReasons.indices) {
                mergedStopReasons[i] += b.sliceStopReasons[i]
            }
            for ((dev, cnt) in b.sliceCapDevices) {
                mergedCapDevices[dev] = (mergedCapDevices[dev] ?: 0L) + cnt
            }
            nativeBatches += b.sliceNativeBatchCount
            singleSteps += b.sliceSingleStepCount
            budgetTotal += b.sliceBudgetTotal
            shortenedTotal += b.sliceDeadlineShortened
            capOverflowTotal += b.sliceCapOverflow
            if (b.jitStatsSupported) jitStatsSupported = true
            jitStatsDelta += b.jitStatsDelta

            samples += b.totalSamples
            activeSamples += b.activeOwnerSamples
            for (i in phaseCopy.indices) phaseCopy[i] += b.phaseSamples[i]
            for (i in stageCopy.indices) stageCopy[i] += b.stageSamples[i]
            for (i in coreCopy.indices) coreCopy[i] += b.coreSamples[i]
            for ((f, c) in b.hostSelfFrames) mergedSelf[f] = (mergedSelf[f] ?: 0L) + c
            for ((f, c) in b.hostInclusiveFrames) mergedIncl[f] = (mergedIncl[f] ?: 0L) + c
            for ((pc, c) in b.guestPcSamples) mergedPcs[pc] = (mergedPcs[pc] ?: 0L) + c
            b.callTree?.let { bucketTrees.add(it) }

            if (b.wallNanos > 1_000L) {
                val bm = computeWindowMetricsFromDeltas(
                    deltaWallNanos = b.wallNanos,
                    deltaVirtualTicks = b.virtualTicksDelta,
                    deltaAttempts = b.attemptsDelta,
                    rawSleptNanos = b.sleptNanosDelta,
                    deltaResyncs = b.resyncDelta,
                    effectiveTps = effectiveTps,
                    targetSpeed = b.targetSpeed,
                    isUncapped = b.uncapped,
                )
                windowHistory.add(
                    linkedMapOf(
                        "tMs" to b.endEpochMs,
                        "actualSpeed" to round3(bm.actualSpeed),
                        "maxAchievableSpeed" to round3(bm.maxAchievableSpeed),
                        "targetSpeed" to round3(b.targetSpeed),
                        "uncapped" to b.uncapped,
                    ),
                )
            }
        }

        val wallSeconds = wallNanos / 1_000_000_000.0
        val virtualSeconds = if (effectiveTps > 0.0) virtualTicksDelta / effectiveTps else 0.0
        val rtr = if (wallSeconds > 0.0) virtualSeconds / wallSeconds else 0.0
        val avgMips = if (wallSeconds > 0.0) (attemptsDelta / wallSeconds) / 1_000_000.0 else 0.0
        val effectiveVirtualMips = if (wallSeconds > 0.0) (virtualTicksDelta / wallSeconds) / 1_000_000.0 else 0.0

        val avgSliceInsns = if (sliceCount > 0L) sliceExecInsns.toDouble() / sliceCount.toDouble() else 0.0
        val wfiRatioPct = if (virtualTicksDelta > 0L) (wfiSkippedTicks.toDouble() / virtualTicksDelta.toDouble()) * 100.0 else 0.0
        val mmioCallsPerSec = if (wallSeconds > 0.0) mmioCalls / wallSeconds else 0.0
        val mmioCallsPer10MTicks = if (virtualTicksDelta > 0L) (mmioCalls * 10_000_000.0) / virtualTicksDelta.toDouble() else 0.0
        val mmioCallsPer10MAttempts = if (attemptsDelta > 0L) (mmioCalls * 10_000_000.0) / attemptsDelta.toDouble() else 0.0

        val cpuNativePct = pct(cpuNativeNanos, wallNanos)
        val mmioUpcallPct = pct(mmioUpcallNanos, wallNanos)
        val wfiJumpPct = pct(wfiJumpNanos, wallNanos)
        val hostOtherNanos = (wallNanos - (cpuNativeNanos + mmioUpcallNanos + wfiJumpNanos)).coerceAtLeast(0L)
        val hostOtherPct = pct(hostOtherNanos, wallNanos)

        val curTargetSpeed = selected.lastOrNull()?.targetSpeed ?: (pacer?.targetRatio ?: 1.0)
        val curUncapped = selected.lastOrNull()?.uncapped ?: (pacer == null || pacer.uncapped)
        val winMetrics = computeWindowMetricsFromDeltas(
            deltaWallNanos = wallNanos,
            deltaVirtualTicks = virtualTicksDelta,
            deltaAttempts = attemptsDelta,
            rawSleptNanos = sleptNanosDelta,
            deltaResyncs = resyncDelta,
            effectiveTps = effectiveTps,
            targetSpeed = curTargetSpeed,
            isUncapped = curUncapped,
        )
        val ispBackend = PipelineStage.backendName(ispBackendTag)
        val pipelineBreakdown = buildTier0StageBreakdownMap(
            deltaWallNanos = wallNanos,
            deltaSleptNanos = if (curUncapped) 0L else sleptNanosDelta.coerceIn(0L, wallNanos),
            stageNs = stageNs.copyOf(),
            stageCalls = stageCalls,
            stageMaxNs = stageMax,
            ispBackend = ispBackend,
        ) ?: buildFallbackPipelineBreakdown(
            selfEntries = mergedSelf.entries,
            baseSnap = null,
            endSnap = null,
            activePct = (1.0 - winMetrics.pacerIdleRatio) * 100.0,
            sleepPct = winMetrics.pacerIdleRatio * 100.0,
            ispBackend = ispBackend,
        )

        @Suppress("UNCHECKED_CAST")
        val fallbackHist = (liveSpeed["history"] as? List<Map<String, Any>>).orEmpty()
        val windowSpeedStats = buildSpeedStatsMap(
            metrics = winMetrics,
            targetSpeed = curTargetSpeed,
            isUncapped = curUncapped,
            pacer = pacer,
            effectiveTps = effectiveTps,
            breakdown = pipelineBreakdown,
            history = if (windowHistory.isNotEmpty()) windowHistory else fallbackHist,
        )

        val topMmioPages = formatCompactPageDeltas(mergedPages.values, mmioCalls)
        val sliceDiagnostics = formatSliceDiagnosticsFromAggregates(
            stopReasons = mergedStopReasons,
            capDevices = mergedCapDevices,
            nativeBatches = nativeBatches,
            singleSteps = singleSteps,
            budgetTotal = budgetTotal,
            shortenedTotal = shortenedTotal,
            capOverflowTotal = capOverflowTotal,
        )
        val mergedTree = mergeCallTrees(bucketTrees)

        return assembleReportMap(
            isActive = isActive,
            intervalMs = intervalMs,
            stacksEnabled = stacksEnabled,
            ispBackend = ispBackend,
            samples = samples,
            activeSamples = activeSamples,
            wallSeconds = wallSeconds,
            virtualTicksDelta = virtualTicksDelta,
            virtualSeconds = virtualSeconds,
            rtr = rtr,
            attemptsDelta = attemptsDelta,
            framesDelta = framesDelta,
            avgMips = avgMips,
            effectiveVirtualMips = effectiveVirtualMips,
            speedStatsMap = windowSpeedStats,
            pipelineBreakdown = pipelineBreakdown,
            sliceCount = sliceCount,
            avgSliceInsns = avgSliceInsns,
            cpuNativeNanos = cpuNativeNanos,
            cpuNativePct = cpuNativePct,
            mmioUpcallNanos = mmioUpcallNanos,
            mmioUpcallPct = mmioUpcallPct,
            wfiJumpNanos = wfiJumpNanos,
            wfiJumpPct = wfiJumpPct,
            hostOtherNanos = hostOtherNanos,
            hostOtherPct = hostOtherPct,
            wfiJumpCount = wfiJumpCount,
            wfiSkippedTicks = wfiSkippedTicks,
            wfiRatioPct = wfiRatioPct,
            sliceDiagnostics = sliceDiagnostics,
            jitStatsSupported = jitStatsSupported,
            jitStatsDelta = jitStatsDelta,
            mmioCalls = mmioCalls,
            mmioReads = mmioReads,
            mmioWrites = mmioWrites,
            mmioCallsPerSec = mmioCallsPerSec,
            mmioCallsPer10MTicks = mmioCallsPer10MTicks,
            mmioCallsPer10MAttempts = mmioCallsPer10MAttempts,
            pageOverflowDelta = pageOverflowDelta,
            coreCopy = coreCopy,
            phaseCopy = phaseCopy,
            stageCopy = stageCopy,
            selfSnapshot = mergedSelf.entries.sortedByDescending { it.value }.take(topN),
            inclusiveSnapshot = mergedIncl.entries.sortedByDescending { it.value }.take(topN),
            topMmioPages = topMmioPages,
            pcSnapshot = mergedPcs.entries.sortedByDescending { it.value }.take(topN),
            callTreeSnapshot = serializeCallTreeNode(mergedTree.root),
            treeNodes = mergedTree.nodeCount,
            treeTruncated = mergedTree.truncated,
            windowMeta = windowMeta,
        )
    }

    private fun buildWindowMetadataLocked(
        spec: WindowSpec,
        resolvedFromMs: Long,
        resolvedToMs: Long,
        matchedBucketCount: Int,
        nowMs: Long,
    ): Map<String, Any?> {
        val oldestMs = windowBuckets.peekFirst()?.startEpochMs
            ?: openBucketStart?.let { currentEpochMs(it.wallNanos) }
            ?: nowMs
        val pacer = pacerProvider()
        val effectiveTps = pacer?.ticksPerRealSecond ?: ticksPerRealSecond
        val timeline = ArrayList<Map<String, Any>>(windowBuckets.size)
        for (b in windowBuckets) {
            if (b.wallNanos <= 1_000L) continue
            val bm = computeWindowMetricsFromDeltas(
                deltaWallNanos = b.wallNanos,
                deltaVirtualTicks = b.virtualTicksDelta,
                deltaAttempts = b.attemptsDelta,
                rawSleptNanos = b.sleptNanosDelta,
                deltaResyncs = b.resyncDelta,
                effectiveTps = effectiveTps,
                targetSpeed = b.targetSpeed,
                isUncapped = b.uncapped,
            )
            timeline.add(
                linkedMapOf(
                    "fromMs" to b.startEpochMs,
                    "tMs" to b.endEpochMs,
                    "actualSpeed" to round3(bm.actualSpeed),
                    "maxAchievableSpeed" to round3(bm.maxAchievableSpeed),
                    "targetSpeed" to round3(b.targetSpeed),
                    "uncapped" to b.uncapped,
                    "core0" to b.coreSamples[0],
                    "core1" to b.coreSamples[1],
                    "core2" to b.coreSamples[2],
                    "core3" to b.coreSamples[3],
                ),
            )
        }
        val modeName = when (spec) {
            is WindowSpec.All -> "ALL"
            is WindowSpec.LastSeconds -> "LAST_SECONDS"
            is WindowSpec.SinceEpoch -> "SINCE_EPOCH"
            is WindowSpec.Range -> "RANGE"
        }
        return linkedMapOf(
            "mode" to modeName,
            "windowSec" to (spec as? WindowSpec.LastSeconds)?.seconds,
            "sinceMs" to (spec as? WindowSpec.SinceEpoch)?.sinceMs,
            "fromMs" to resolvedFromMs,
            "toMs" to resolvedToMs,
            "availableFromMs" to oldestMs,
            "availableToMs" to nowMs,
            "serverNowMs" to nowMs,
            "bucketCount" to matchedBucketCount,
            "totalBucketsBuffered" to windowBuckets.size,
            "maxWindowSec" to MAX_WINDOW_BUCKETS,
            "timelineBuckets" to timeline,
        )
    }

    private fun assembleReportMap(
        isActive: Boolean,
        intervalMs: Long,
        stacksEnabled: Boolean,
        ispBackend: String,
        samples: Long,
        activeSamples: Long,
        wallSeconds: Double,
        virtualTicksDelta: Long,
        virtualSeconds: Double,
        rtr: Double,
        cumulativeMaxAchievableSpeed: Double? = null,
        cumulativeHeadroomPercent: Double? = null,
        attemptsDelta: Long,
        framesDelta: Long,
        avgMips: Double,
        effectiveVirtualMips: Double,
        speedStatsMap: Map<String, Any?>,
        pipelineBreakdown: Map<String, Any>,
        sliceCount: Long,
        avgSliceInsns: Double,
        cpuNativeNanos: Long,
        cpuNativePct: Double,
        mmioUpcallNanos: Long,
        mmioUpcallPct: Double,
        wfiJumpNanos: Long,
        wfiJumpPct: Double,
        hostOtherNanos: Long,
        hostOtherPct: Double,
        wfiJumpCount: Long,
        wfiSkippedTicks: Long,
        wfiRatioPct: Double,
        sliceDiagnostics: Map<String, Any?>,
        jitStatsSupported: Boolean = false,
        jitStatsDelta: JitCacheStats = JitCacheStats.ZERO,
        mmioCalls: Long,
        mmioReads: Long,
        mmioWrites: Long,
        mmioCallsPerSec: Double,
        mmioCallsPer10MTicks: Double,
        mmioCallsPer10MAttempts: Double,
        pageOverflowDelta: Long,
        coreCopy: LongArray,
        phaseCopy: LongArray,
        stageCopy: LongArray,
        selfSnapshot: List<Map.Entry<String, Long>>,
        inclusiveSnapshot: List<Map.Entry<String, Long>>,
        topMmioPages: List<Map<String, Any?>>,
        pcSnapshot: List<Map.Entry<Long, Long>>,
        callTreeSnapshot: Map<String, Any?>,
        treeNodes: Int,
        treeTruncated: Boolean,
        windowMeta: Map<String, Any?>,
    ): Map<String, Any?> {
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
            linkedMapOf("frame" to frame, "samples" to count, "pct" to round2(pct(count, samples)))
        }
        val topInclusiveList = inclusiveSnapshot.map { (frame, count) ->
            linkedMapOf("frame" to frame, "samples" to count, "pct" to round2(pct(count, samples)))
        }
        val topPcList = pcSnapshot.map { (pc, count) ->
            linkedMapOf(
                "pcHex" to String.format(Locale.ROOT, "0x%08X", pc and 0xffffffffL),
                "pc" to pc,
                "samples" to count,
                "pct" to round2(pct(count, samples)),
            )
        }

        return linkedMapOf(
            "schema" to 2,
            "active" to isActive,
            "smpHostThreads" to telemetry.smpHostThreadsEnabled,
            "sampleIntervalMs" to intervalMs,
            "sampleStacks" to stacksEnabled,
            "ispBackend" to ispBackend,
            "window" to windowMeta,
            "totalSamples" to samples,
            "activeOwnerSamples" to activeSamples,
            "wallSeconds" to round4(wallSeconds),
            "virtualTicksDelta" to virtualTicksDelta,
            "virtualSeconds" to round4(virtualSeconds),
            "ticksPerRealSecond" to ticksPerRealSecond,
            "realTimeRatio" to round4(rtr),
            "cumulativeMaxAchievableSpeed" to round3(cumulativeMaxAchievableSpeed ?: rtr),
            "cumulativeHeadroomPercent" to round1(cumulativeHeadroomPercent ?: 0.0),
            "attemptsDelta" to attemptsDelta,
            "publishedFramesDelta" to framesDelta,
            "avgMips" to round3(avgMips),
            "effectiveVirtualMips" to round3(effectiveVirtualMips),
            "speedStats" to speedStatsMap,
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
            "jitCacheMetrics" to linkedMapOf(
                "supported" to jitStatsSupported,
                "clearTotal" to jitStatsDelta.clearTotal,
                "clearByReason" to linkedMapOf(
                    "iciallu" to jitStatsDelta.clearIciallu,
                    "ptDirty" to jitStatsDelta.clearPtDirty,
                    "sctlrTlb" to jitStatsDelta.clearSctlrTlb,
                    "hostApi" to jitStatsDelta.clearHostApi,
                    "xcoreApply" to jitStatsDelta.clearXcoreApply,
                ),
                "invalidateRangeTotal" to jitStatsDelta.invalidateRangeTotal,
                "fastmemInvalidateAllTotal" to jitStatsDelta.fastmemInvalidateAllTotal,
                "fastmemMprotectCalls" to jitStatsDelta.fastmemMprotectCalls,
                "fastmemInvalidateMs" to round3(jitStatsDelta.fastmemInvalidateNanos / 1_000_000.0),
                "ptWriteCodeDirtyTotal" to jitStatsDelta.ptWriteCodeDirtyTotal,
            ),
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
    fun formatTextReport(windowSpec: WindowSpec = WindowSpec.ALL): String {
        val data = reportMap(windowSpec)
        val slice = data["sliceMetrics"] as Map<String, Any?>
        val mmio = data["mmioMetrics"] as Map<String, Any?>
        val jit = data["jitCacheMetrics"] as? Map<String, Any?>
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
        if (jit != null && (jit["supported"] == true || (jit["clearTotal"] as? Number)?.toLong() ?: 0L > 0L)) {
            val byReason = jit["clearByReason"] as? Map<String, Any?> ?: emptyMap()
            sb.appendLine(
                String.format(
                    Locale.ROOT,
                    "JIT Cache: clears=%,d (iciallu=%,d, ptDirty=%,d, sctlrTlb=%,d, hostApi=%,d, xcore=%,d) | rangeInval=%,d | Fastmem: invalAll=%,d, mprotect=%,d, resync=%.3fms | ptCodeDirty=%,d",
                    (jit["clearTotal"] as Number).toLong(),
                    (byReason["iciallu"] as? Number)?.toLong() ?: 0L,
                    (byReason["ptDirty"] as? Number)?.toLong() ?: 0L,
                    (byReason["sctlrTlb"] as? Number)?.toLong() ?: 0L,
                    (byReason["hostApi"] as? Number)?.toLong() ?: 0L,
                    (byReason["xcoreApply"] as? Number)?.toLong() ?: 0L,
                    (jit["invalidateRangeTotal"] as Number).toLong(),
                    (jit["fastmemInvalidateAllTotal"] as Number).toLong(),
                    (jit["fastmemMprotectCalls"] as Number).toLong(),
                    (jit["fastmemInvalidateMs"] as Number).toDouble(),
                    (jit["ptWriteCodeDirtyTotal"] as Number).toLong(),
                ),
            )
        }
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

    /** Renders a self-contained single-file HTML/CSS/JS interactive performance report. */
    fun renderHtmlReport(windowSpec: WindowSpec = WindowSpec.ALL): String =
        ProfilerHtmlReport.render(reportMap(windowSpec))

    /** Writes a standalone `fuji-profiler-<utc-timestamp>.html` report into [logsDir]. */
    fun exportHtmlReport(logsDir: Path? = null, windowSpec: WindowSpec = WindowSpec.ALL): Path? {
        val dir = logsDir ?: Path.of("logs")
        val html = renderHtmlReport(windowSpec)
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
        val stopDeltas = LongArray(end.stopReasons.size) { i ->
            (end.stopReasons[i] - start.stopReasons[i]).coerceAtLeast(0L)
        }
        val baseCaps = HashMap<String, Long>()
        for (i in start.capDeviceKeys.indices) {
            val k = start.capDeviceKeys[i] ?: continue
            baseCaps[k] = start.capDeviceCounts[i]
        }
        val capMap = HashMap<String, Long>()
        for (i in end.capDeviceKeys.indices) {
            val k = end.capDeviceKeys[i] ?: continue
            val d = (end.capDeviceCounts[i] - (baseCaps[k] ?: 0L)).coerceAtLeast(0L)
            if (d > 0L) capMap[k] = d
        }
        return formatSliceDiagnosticsFromAggregates(
            stopReasons = stopDeltas,
            capDevices = capMap,
            nativeBatches = (end.nativeBatchCount - start.nativeBatchCount).coerceAtLeast(0L),
            singleSteps = (end.singleStepCount - start.singleStepCount).coerceAtLeast(0L),
            budgetTotal = (end.budgetTotal - start.budgetTotal).coerceAtLeast(0L),
            shortenedTotal = (end.deadlineShortenedCount - start.deadlineShortenedCount).coerceAtLeast(0L),
            capOverflowTotal = (end.capOverflowHits - start.capOverflowHits).coerceAtLeast(0L),
        )
    }

    private fun formatSliceDiagnosticsFromAggregates(
        stopReasons: LongArray,
        capDevices: Map<String, Long>,
        nativeBatches: Long,
        singleSteps: Long,
        budgetTotal: Long,
        shortenedTotal: Long,
        capOverflowTotal: Long,
    ): Map<String, Any?> {
        var totalExits = 0L
        val reasonCounts = ArrayList<Pair<String, Long>>()
        for (i in stopReasons.indices) {
            val d = stopReasons[i]
            if (d > 0L) {
                totalExits += d
                reasonCounts.add(FirmwareTelemetry.stopReasonName(i) to d)
            }
        }
        reasonCounts.sortByDescending { it.second }
        val exitList = reasonCounts.map { (name, count) ->
            linkedMapOf("reason" to name, "count" to count, "pct" to round2(pct(count, totalExits)))
        }
        var totalCaps = 0L
        val capPairs = ArrayList<Pair<String, Long>>(capDevices.size)
        for ((dev, count) in capDevices) {
            if (count > 0L) {
                totalCaps += count
                capPairs.add(dev to count)
            }
        }
        capPairs.sortByDescending { it.second }
        val capList = capPairs.take(topN).map { (dev, count) ->
            linkedMapOf("device" to dev, "count" to count, "pct" to round2(pct(count, totalCaps)))
        }
        val totalSlices = nativeBatches + singleSteps
        val avgBudget = if (totalSlices > 0L) budgetTotal.toDouble() / totalSlices.toDouble() else 0.0
        return linkedMapOf(
            "avgBudget" to round1(avgBudget),
            "nativeBatchCount" to nativeBatches,
            "singleStepCount" to singleSteps,
            "deadlineShortenedCount" to shortenedTotal,
            "capOverflowHits" to capOverflowTotal,
            "exitReasons" to exitList,
            "topCapDevices" to capList,
        )
    }

    private fun captureCounters(nowNanos: Long): CounterSnapshot {
        val pacer = pacerProvider()
        return CounterSnapshot(
            wallNanos = nowNanos,
            attempts = telemetry.attempts,
            virtualTick = telemetry.virtualTick,
            publishedFrames = telemetry.publishedFrames,
            sleptNanos = pacer?.totalSleptNanos ?: 0L,
            resyncCount = pacer?.resyncCount ?: 0L,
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
            jitStats = jitStatsProvider(),
        )
    }

    private fun extractCompactPageDeltas(
        start: FirmwareTelemetry.MmioPageTableSnapshot,
        end: FirmwareTelemetry.MmioPageTableSnapshot,
        limit: Int,
    ): List<CompactPageDelta> {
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
        val deltas = ArrayList<CompactPageDelta>()
        for (i in end.pageKeys.indices) {
            val k = end.pageKeys[i]
            if (k < 0L) continue
            val r = (end.reads[i] - (baseReads[k] ?: 0L)).coerceAtLeast(0L)
            val w = (end.writes[i] - (baseWrites[k] ?: 0L)).coerceAtLeast(0L)
            val ns = (end.nanos[i] - (baseNanos[k] ?: 0L)).coerceAtLeast(0L)
            if (r + w > 0L) {
                deltas.add(CompactPageDelta(k shl 12, r, w, ns))
            }
        }
        if (deltas.isEmpty()) return emptyList()
        deltas.sortByDescending { it.total }
        return if (deltas.size <= limit) deltas else ArrayList(deltas.subList(0, limit))
    }

    private fun formatCompactPageDeltas(
        deltas: Collection<CompactPageDelta>,
        totalMmioCalls: Long,
    ): List<Map<String, Any?>> =
        deltas.sortedByDescending { it.total }.take(topN).map { d ->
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

    private fun computeMmioPageDeltas(
        start: FirmwareTelemetry.MmioPageTableSnapshot,
        end: FirmwareTelemetry.MmioPageTableSnapshot,
        totalMmioCalls: Long,
    ): List<Map<String, Any?>> = formatCompactPageDeltas(
        extractCompactPageDeltas(start, end, Int.MAX_VALUE),
        totalMmioCalls,
    )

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
