package com.github.nyabanban.fuji.emulator.runtime

import com.github.nyabanban.fuji.emulator.api.PipelineStage
import com.github.nyabanban.fuji.emulator.api.PipelineStageProbe

/**
 * Coarse firmware lifecycle milestones observed passively without modifying guest behavior.
 */
enum class FirmwareStage(val bit: Int, val label: String) {
    STAGE_1_BOOT_INIT(1 shl 0, "STAGE_1_BOOT_INIT"),
    STAGE_2_KERNEL_RTOS(1 shl 1, "STAGE_2_KERNEL_RTOS"),
    STAGE_3_STORAGE_IO(1 shl 2, "STAGE_3_STORAGE_IO"),
    STAGE_4_DISPLAY_INIT(1 shl 3, "STAGE_4_DISPLAY_INIT"),
    STAGE_5_FIRST_FRAME(1 shl 4, "STAGE_5_FIRST_FRAME"),
    STAGE_6_INTERACTIVE_UI(1 shl 5, "STAGE_6_INTERACTIVE_UI"),
    ;

    companion object {
        val MMIO_STAGE_MASK: Int =
            STAGE_2_KERNEL_RTOS.bit or STAGE_3_STORAGE_IO.bit or STAGE_4_DISPLAY_INIT.bit

        fun highestReached(mask: Int): FirmwareStage? {
            var highest: FirmwareStage? = null
            for (stage in entries) {
                if ((mask and stage.bit) != 0) highest = stage
            }
            return highest
        }

        fun formatReached(mask: Int): String {
            if (mask == 0) return "none"
            val sb = StringBuilder()
            for (stage in entries) {
                if ((mask and stage.bit) != 0) {
                    if (sb.isNotEmpty()) sb.append(", ")
                    sb.append(stage.label)
                }
            }
            return sb.toString()
        }
    }
}

/**
 * Lock-free volatile telemetry published by the emulation owner thread and read passively
 * by [FirmwareWatchdog] and [AsyncPerfProfiler]. All hot-path updates touch primitive
 * `@Volatile` fields or fixed-size primitive arrays with zero heap allocations and zero
 * lock contention.
 */
class FirmwareTelemetry(
    private val clockNanos: () -> Long = System::nanoTime,
) : PipelineStageProbe {
    companion object {
        const val PHASE_IDLE: Int = 0
        const val PHASE_CPU_NATIVE: Int = 1
        const val PHASE_MMIO_UPCALL: Int = 2
        const val PHASE_WFI_JUMP: Int = 3
        const val PHASE_HOST_OTHER: Int = 4

        /** Power-of-two capacity for zero-allocation 4 KiB MMIO page hit aggregation. */
        const val MMIO_PAGE_TABLE_SIZE: Int = 256
        private const val MMIO_PAGE_TABLE_MASK: Int = MMIO_PAGE_TABLE_SIZE - 1

        /** Fixed capacity for zero-allocation Tier 1 slice-deadline-cap device histogram. */
        const val SLICE_CAP_TABLE_SIZE: Int = 32
        private const val MAX_STAGE_NEST_DEPTH: Int = 16

        fun phaseName(phase: Int): String = when (phase) {
            PHASE_IDLE -> "IDLE"
            PHASE_CPU_NATIVE -> "CPU_NATIVE"
            PHASE_MMIO_UPCALL -> "MMIO_UPCALL"
            PHASE_WFI_JUMP -> "WFI_JUMP"
            PHASE_HOST_OTHER -> "HOST_OTHER"
            else -> "UNKNOWN"
        }

        fun stopReasonName(reason: Int): String = when (reason) {
            0 -> "QUANTUM"
            1 -> "WFI"
            2 -> "WFE"
            3 -> "SEV"
            4 -> "MMIO_HALT"
            5 -> "SVC"
            6 -> "IRQ"
            7 -> "DATA_ABORT"
            8 -> "PREFETCH_ABORT"
            9 -> "UNDEF"
            10 -> "HALT"
            11 -> "TRACEPOINT"
            12 -> "ALL_WAITING"
            else -> "STOP_$reason"
        }
    }

    /** Immutable snapshot of the 4 KiB MMIO page hit table taken without locking the owner thread. */
    class MmioPageTableSnapshot(
        val pageKeys: LongArray,
        val reads: LongArray,
        val writes: LongArray,
        val nanos: LongArray,
        val overflowHits: Long,
    )

    /** Immutable snapshot of Tier 0 exclusive stage counters taken passively without locks. */
    class StageTelemetrySnapshot(
        val totalNanos: LongArray,
        val callCounts: LongArray,
        val maxNanos: LongArray,
        val ispBackendTag: Int,
    )

    /** Immutable snapshot of Tier 1 slice-exit reasons & capping device counters. */
    class SliceDiagnosticsSnapshot(
        val stopReasons: LongArray,
        val capDeviceKeys: Array<String?>,
        val capDeviceCounts: LongArray,
        val capOverflowHits: Long,
        val budgetTotal: Long,
        val nativeBatchCount: Long,
        val singleStepCount: Long,
        val deadlineShortenedCount: Long,
    )

    @Volatile var stageMask: Int = 0
        private set
    @Volatile var attempts: Long = 0L
    @Volatile var virtualTick: Long = 0L
    @Volatile var publishedFrames: Long = 0L
    @Volatile var firstFrameSequence: Long = 0L
    @Volatile var ownerHeartbeatNanos: Long = 0L
    @Volatile var lastButtonEvent: String = ""
    @Volatile var lastButtonEventNanos: Long = 0L
    @Volatile var buttonEventsCount: Long = 0L
    @Volatile var status: String = "idle"
    @Volatile var running: Boolean = false
    @Volatile var paused: Boolean = false
    @Volatile var startedAtNanos: Long = 0L
    @Volatile var smpHostThreadsEnabled: Boolean = false

    // Lock-free slice-level performance telemetry (single-writer: owner thread; read-only: profiler).
    // Disabled by default in discovery/strict modes for zero overhead and zero determinism impact.
    @Volatile var perfProfilingEnabled: Boolean = false
    @Volatile var currentPc: Long = 0L
    @Volatile var currentCore: Int = 0
    @Volatile var currentPhase: Int = PHASE_IDLE
    @Volatile var cpuNativeNanos: Long = 0L
    @Volatile var mmioUpcallNanos: Long = 0L
    @Volatile var wfiJumpNanos: Long = 0L
    @Volatile var wfiJumpCount: Long = 0L
    @Volatile var wfiSkippedTicks: Long = 0L
    @Volatile var sliceCount: Long = 0L
    @Volatile var sliceExecutedInstructions: Long = 0L
    @Volatile var sliceBudgetTotal: Long = 0L
    @Volatile var sliceNativeBatchCount: Long = 0L
    @Volatile var sliceSingleStepCount: Long = 0L
    @Volatile var sliceDeadlineShortenedCount: Long = 0L
    @Volatile var mmioCalls: Long = 0L
    @Volatile var mmioReadCalls: Long = 0L
    @Volatile var mmioWriteCalls: Long = 0L
    @Volatile var mmioPageOverflowHits: Long = 0L

    // Tier 0: always-on low-frequency frame/job-boundary exclusive stage telemetry.
    // Single-writer (owner thread) primitive arrays + tiny primitive nesting stack: zero locks,
    // zero heap allocations, zero double counting across nested stages.
    private val stageTotalNanos = LongArray(PipelineStage.COUNT)
    private val stageCallCount = LongArray(PipelineStage.COUNT)
    private val stageMaxNanos = LongArray(PipelineStage.COUNT)
    private val stageStackIds = IntArray(MAX_STAGE_NEST_DEPTH)
    private val stageStackResumeNs = LongArray(MAX_STAGE_NEST_DEPTH)
    private var stageStackDepth: Int = 0
    @Volatile var ispBackendTag: Int = PipelineStage.BACKEND_NONE
        private set

    override fun enterStage(stageId: Int): Long {
        if (stageId !in 0 until PipelineStage.COUNT) return 0L
        val now = clockNanos()
        val d = stageStackDepth
        if (d > 0 && d <= MAX_STAGE_NEST_DEPTH) {
            val parentIdx = d - 1
            val parentId = stageStackIds[parentIdx]
            val parentDelta = now - stageStackResumeNs[parentIdx]
            if (parentDelta > 0L) {
                stageTotalNanos[parentId] += parentDelta
            }
        }
        if (d < MAX_STAGE_NEST_DEPTH) {
            stageStackIds[d] = stageId
            stageStackResumeNs[d] = now
        }
        stageStackDepth = d + 1
        return now
    }

    override fun exitStage(stageId: Int, startToken: Long) {
        if (stageId !in 0 until PipelineStage.COUNT) return
        val d = stageStackDepth
        if (d <= 0) return
        val now = clockNanos()
        val nextDepth = d - 1
        stageStackDepth = nextDepth
        if (nextDepth < MAX_STAGE_NEST_DEPTH) {
            val poppedId = stageStackIds[nextDepth]
            val selfDelta = now - stageStackResumeNs[nextDepth]
            if (selfDelta > 0L) {
                stageTotalNanos[poppedId] += selfDelta
            }
            stageCallCount[poppedId] += 1L
            val callElapsed = now - startToken
            if (callElapsed > stageMaxNanos[poppedId]) {
                stageMaxNanos[poppedId] = callElapsed
            }
        }
        if (nextDepth > 0 && nextDepth <= MAX_STAGE_NEST_DEPTH) {
            stageStackResumeNs[nextDepth - 1] = now
        }
    }

    override fun setIspBackend(backendTag: Int) {
        if (ispBackendTag != backendTag) {
            ispBackendTag = backendTag
        }
    }

    /** Captures a passive lock-free copy of Tier 0 stage counters for rolling window / report deltas. */
    fun snapshotStages(): StageTelemetrySnapshot = StageTelemetrySnapshot(
        totalNanos = stageTotalNanos.copyOf(),
        callCounts = stageCallCount.copyOf(),
        maxNanos = stageMaxNanos.copyOf(),
        ispBackendTag = ispBackendTag,
    )

    /** Resets Tier 0 peak single-call maxes (monotonic totals remain untouched for active delta windows). */
    fun resetStageMaxes() {
        stageMaxNanos.fill(0L)
    }

    // Fixed-size slice stop-reason histogram (indexed by Dynarmic STOP_* 0..15, owner-thread writer only).
    val sliceStopReasons: LongArray = LongArray(16)
    // Fixed-size zero-allocation Tier 1 slice-deadline-cap device histogram (owner-thread writer only).
    private val sliceCapKeys = arrayOfNulls<String>(SLICE_CAP_TABLE_SIZE)
    private val sliceCapCounts = LongArray(SLICE_CAP_TABLE_SIZE)
    @Volatile var sliceCapOverflowHits: Long = 0L
        private set
    // Snapshot view over the zero-alloc sliceCapKeys/sliceCapCounts arrays for benchmark diagnostic tests.
    val sliceDeadlineCapDevices: Map<String, Long>
        get() {
            val out = LinkedHashMap<String, Long>()
            for (i in 0 until SLICE_CAP_TABLE_SIZE) {
                val key = sliceCapKeys[i]
                val count = sliceCapCounts[i]
                if (key != null && count > 0L) {
                    out[key] = count
                }
            }
            return out
        }
    private val haltPageKeys = LongArray(MMIO_PAGE_TABLE_SIZE) { -1L }
    private val haltPageCounts = LongArray(MMIO_PAGE_TABLE_SIZE)
    private val haltOverflowPages = HashMap<Long, Long>()
    val sliceHaltMmioPages: Map<Long, Long>
        get() {
            val out = LinkedHashMap<Long, Long>()
            for (i in 0 until MMIO_PAGE_TABLE_SIZE) {
                val key = haltPageKeys[i]
                val count = haltPageCounts[i]
                if (key >= 0L && count > 0L) {
                    out[key shl 12] = count
                }
            }
            if (haltOverflowPages.isNotEmpty()) {
                out.putAll(haltOverflowPages)
            }
            return out
        }

    /** Records a slice-halting MMIO page hit with zero boxing/treeification on steady state. */
    fun recordSliceHaltMmioPage(physicalAddress: Long) {
        val pageIndex = (physicalAddress and 0xFFFF_F000L) ushr 12
        var slot = ((pageIndex * 0x9E3779B97F4A7C15UL.toLong()) ushr 56).toInt() and MMIO_PAGE_TABLE_MASK
        var probes = 0
        while (probes < MMIO_PAGE_TABLE_SIZE) {
            val existing = haltPageKeys[slot]
            if (existing == pageIndex) {
                haltPageCounts[slot] += 1L
                return
            }
            if (existing < 0L) {
                haltPageKeys[slot] = pageIndex
                haltPageCounts[slot] = 1L
                return
            }
            slot = (slot + 1) and MMIO_PAGE_TABLE_MASK
            probes++
        }
        val pg = pageIndex shl 12
        haltOverflowPages[pg] = (haltOverflowPages[pg] ?: 0L) + 1L
    }

    /**
     * Records a Tier 1 slice-deadline-cap device hit with zero heap allocations on steady state
     * (linear scan over up to 32 unique device labels). Caller guards with [perfProfilingEnabled].
     */
    fun recordSliceDeadlineCap(deviceLabel: String) {
        for (i in 0 until SLICE_CAP_TABLE_SIZE) {
            val existing = sliceCapKeys[i]
            if (existing === deviceLabel || existing == deviceLabel) {
                sliceCapCounts[i] += 1L
                return
            }
            if (existing == null) {
                sliceCapKeys[i] = deviceLabel
                sliceCapCounts[i] = 1L
                return
            }
        }
        sliceCapOverflowHits += 1L
    }

    fun snapshotSliceDiagnostics(): SliceDiagnosticsSnapshot = SliceDiagnosticsSnapshot(
        stopReasons = sliceStopReasons.copyOf(),
        capDeviceKeys = sliceCapKeys.copyOf(),
        capDeviceCounts = sliceCapCounts.copyOf(),
        capOverflowHits = sliceCapOverflowHits,
        budgetTotal = sliceBudgetTotal,
        nativeBatchCount = sliceNativeBatchCount,
        singleStepCount = sliceSingleStepCount,
        deadlineShortenedCount = sliceDeadlineShortenedCount,
    )

    fun resetSliceDiagnostics() {
        sliceBudgetTotal = 0L
        sliceNativeBatchCount = 0L
        sliceSingleStepCount = 0L
        sliceDeadlineShortenedCount = 0L
        sliceStopReasons.fill(0L)
        sliceCapKeys.fill(null)
        sliceCapCounts.fill(0L)
        sliceCapOverflowHits = 0L
        haltPageKeys.fill(-1L)
        haltPageCounts.fill(0L)
        haltOverflowPages.clear()
    }

    // Fixed-size open-addressed 4 KiB MMIO page counter table (owner-thread writer only, zero allocation).
    private val mmioPageKeys = LongArray(MMIO_PAGE_TABLE_SIZE) { -1L }
    private val mmioPageReads = LongArray(MMIO_PAGE_TABLE_SIZE)
    private val mmioPageWrites = LongArray(MMIO_PAGE_TABLE_SIZE)
    private val mmioPageNanos = LongArray(MMIO_PAGE_TABLE_SIZE)

    /**
     * Records a single MMIO upcall in the owner thread with zero heap allocation.
     * Caller should guard with [perfProfilingEnabled].
     */
    fun recordMmioAccess(physicalAddress: Long, isWrite: Boolean, elapsedNanos: Long) {
        val dt = if (elapsedNanos > 0L) elapsedNanos else 0L
        mmioUpcallNanos += dt
        mmioCalls += 1L
        if (isWrite) {
            mmioWriteCalls += 1L
        } else {
            mmioReadCalls += 1L
        }
        val pageIndex = physicalAddress ushr 12
        var slot = ((pageIndex * 0x9E3779B97F4A7C15UL.toLong()) ushr 56).toInt() and MMIO_PAGE_TABLE_MASK
        var probes = 0
        while (probes < MMIO_PAGE_TABLE_SIZE) {
            val existing = mmioPageKeys[slot]
            if (existing == pageIndex) {
                if (isWrite) mmioPageWrites[slot] += 1L else mmioPageReads[slot] += 1L
                mmioPageNanos[slot] += dt
                return
            }
            if (existing < 0L) {
                mmioPageKeys[slot] = pageIndex
                if (isWrite) mmioPageWrites[slot] = 1L else mmioPageReads[slot] = 1L
                mmioPageNanos[slot] = dt
                return
            }
            slot = (slot + 1) and MMIO_PAGE_TABLE_MASK
            probes++
        }
        mmioPageOverflowHits += 1L
    }

    /** Captures a consistent-enough lock-free copy of the 4 KiB MMIO page hit table for profiler delta math. */
    fun snapshotMmioPages(): MmioPageTableSnapshot {
        val keys = mmioPageKeys.copyOf()
        val reads = mmioPageReads.copyOf()
        val writes = mmioPageWrites.copyOf()
        val nanos = mmioPageNanos.copyOf()
        return MmioPageTableSnapshot(keys, reads, writes, nanos, mmioPageOverflowHits)
    }

    fun markStage(stage: FirmwareStage) {
        val current = stageMask
        if ((current and stage.bit) == 0) {
            stageMask = current or stage.bit
        }
    }

    fun markStageMask(bits: Int) {
        val current = stageMask
        if ((current and bits) != bits) {
            stageMask = current or bits
        }
    }

    fun resetForColdReset() {
        stageMask = 0
        attempts = 0L
        virtualTick = 0L
        publishedFrames = 0L
        firstFrameSequence = 0L
        currentPc = 0L
        currentCore = 0
    }

    fun recordButtonEvent(description: String, nowNanos: Long = System.nanoTime()) {
        lastButtonEvent = description
        lastButtonEventNanos = nowNanos
        buttonEventsCount += 1L
    }

    fun markSessionStarted(nowNanos: Long = System.nanoTime()) {
        startedAtNanos = nowNanos
        ownerHeartbeatNanos = nowNanos
        running = true
        paused = false
        status = "running"
    }

    fun markSessionStopped(finalStatus: String, nowNanos: Long = System.nanoTime()) {
        ownerHeartbeatNanos = nowNanos
        running = false
        paused = false
        status = finalStatus
    }
}
