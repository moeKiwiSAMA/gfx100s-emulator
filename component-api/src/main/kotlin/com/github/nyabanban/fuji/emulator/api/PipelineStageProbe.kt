package com.github.nyabanban.fuji.emulator.api

/**
 * Fixed integer stage identifiers for Tier 0 always-on, low-frequency frame/job-boundary
 * pipeline instrumentation. Using primitive `Int` constants avoids enum boxing or map lookups
 * on the emulation owner thread.
 */
object PipelineStage {
    const val CPU_JIT: Int = 0
    const val ISP_CMOS: Int = 1
    const val SCALER: Int = 2
    const val VPU: Int = 3
    const val RENDER: Int = 4
    const val IO_AUDIO: Int = 5
    const val PACER_IDLE: Int = 6
    const val MMIO_SCHED: Int = 7
    const val COUNT: Int = 8

    // Active ISP execution backend tags
    const val BACKEND_NONE: Int = 0
    const val BACKEND_VULKAN_GPU: Int = 1
    const val BACKEND_CPU_SIMD: Int = 2
    const val BACKEND_CPU_KOTLIN: Int = 3

    fun keyOf(stageId: Int): String = when (stageId) {
        CPU_JIT -> "CPU_JIT"
        ISP_CMOS -> "ISP_CMOS"
        SCALER -> "SCALER"
        VPU -> "VPU"
        RENDER -> "RENDER"
        IO_AUDIO -> "IO_AUDIO"
        PACER_IDLE -> "PACER_IDLE"
        MMIO_SCHED -> "MMIO_SCHED"
        else -> "UNKNOWN"
    }

    fun backendName(backendTag: Int): String = when (backendTag) {
        BACKEND_VULKAN_GPU -> "VULKAN_GPU"
        BACKEND_CPU_SIMD -> "CPU_SIMD"
        BACKEND_CPU_KOTLIN -> "CPU_KOTLIN"
        else -> "NONE"
    }
}

/**
 * Decoupled, zero-allocation, zero-lock Tier 0 pipeline probe port published by the runtime
 * owner thread (`runtime.stage-probe`) and consumed passively by low-frequency (~30-250 Hz)
 * frame/job boundaries across ISP, VPU, Scalers, Render, and Storage/Audio components.
 *
 * Implementations MUST maintain an owner-thread exclusive-time nesting stack so nested stages
 * (for example, `VPU` or `ISP_CMOS` triggered inside a `CPU_JIT` MMIO upcall) attribute wall
 * time strictly to the innermost active stage with zero double counting.
 */
interface PipelineStageProbe {
    /**
     * Enters [stageId] on the owner thread and returns an opaque start timestamp token
     * (typically `System.nanoTime()`), pausing exclusive attribution of any enclosing parent stage.
     */
    fun enterStage(stageId: Int): Long

    /**
     * Exits [stageId] using the [startToken] returned by [enterStage], crediting exclusive
     * nanoseconds, incrementing call count, updating max single-call duration, and resuming
     * the enclosing parent stage's exclusive clock.
     */
    fun exitStage(stageId: Int, startToken: Long)

    /**
     * Publishes the currently active ISP execution backend (`PipelineStage.BACKEND_*`).
     */
    fun setIspBackend(backendTag: Int) {}

    companion object {
        const val PORT_ID: String = "runtime.stage-probe"

        /** Zero-cost no-op probe used in standalone component unit tests or when unattached. */
        val NOOP: PipelineStageProbe = object : PipelineStageProbe {
            override fun enterStage(stageId: Int): Long = 0L
            override fun exitStage(stageId: Int, startToken: Long) {}
        }
    }
}
