package com.github.nyabanban.fuji.emulator.components.flash

import com.github.nyabanban.fuji.emulator.api.FlashEmissionEvent
import com.github.nyabanban.fuji.emulator.api.FlashOpticalIlluminationPort
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.exp
import kotlin.math.roundToLong

/**
 * Thread-safe bounded ring buffer + observer registry implementing [FlashOpticalIlluminationPort].
 *
 * Bridges flash discharge events from the emulation owner thread to `:components:cmos` optical
 * rendering and live telemetry observers without blocking or unbounded allocations.
 */
class FlashOpticalEmissionBus(
    private val capacity: Int = DEFAULT_CAPACITY,
) : FlashOpticalIlluminationPort {
    private val lock = Any()
    private val ring = ArrayDeque<FlashEmissionEvent>(capacity)
    private val listeners = CopyOnWriteArrayList<(FlashEmissionEvent) -> Unit>()
    private val revision = AtomicLong(0L)

    fun publish(event: FlashEmissionEvent) {
        synchronized(lock) {
            while (ring.size >= capacity) {
                ring.removeFirst()
            }
            ring.addLast(event)
            revision.incrementAndGet()
        }
        for (listener in listeners) {
            listener(event)
        }
    }

    fun bumpRevision() {
        revision.incrementAndGet()
    }

    fun restoreEvents(events: List<FlashEmissionEvent>, newRevision: Long) {
        synchronized(lock) {
            ring.clear()
            for (event in events.takeLast(capacity)) {
                ring.addLast(event)
            }
            revision.set(newRevision)
        }
    }

    fun clear() {
        synchronized(lock) {
            ring.clear()
            revision.incrementAndGet()
        }
    }

    override fun recentEmissions(maxCount: Int): List<FlashEmissionEvent> = synchronized(lock) {
        if (maxCount <= 0 || ring.isEmpty()) return emptyList()
        if (ring.size <= maxCount) return ring.toList()
        ring.drop(ring.size - maxCount)
    }

    override fun emissionsOverlapping(startTick: Long, endTick: Long): List<FlashEmissionEvent> = synchronized(lock) {
        if (ring.isEmpty() || endTick < startTick) return emptyList()
        val matches = ArrayList<FlashEmissionEvent>(4)
        for (event in ring) {
            if (event.misfired || event.energyJoules <= 0.0) continue
            val durationTicks = (event.durationUs * TICKS_PER_US.toDouble()).roundToLong().coerceAtLeast(1L)
            val eventEnd = event.startTick + durationTicks
            if (eventEnd >= startTick && event.startTick <= endTick) {
                matches.add(event)
            }
        }
        matches
    }

    override fun latestEmission(): FlashEmissionEvent? = synchronized(lock) {
        ring.lastOrNull()
    }

    override fun addEmissionListener(listener: (FlashEmissionEvent) -> Unit): AutoCloseable {
        listeners.add(listener)
        return AutoCloseable { listeners.remove(listener) }
    }

    override fun currentRevision(): Long = revision.get()

    companion object {
        const val DEFAULT_CAPACITY = 64
        const val TICKS_PER_US = 54L

        /**
         * Computes D65-normalized linear sRGB spectral weights for a blackbody/xenon SPD at [kelvin].
         * At `5600K` (standard photographic xenon daylight tube), weights are ~`(1.06, 1.00, 0.91)`
         * scaled around unit photometric luminance (`0.2126 R + 0.7152 G + 0.0722 B == 1.0`).
         */
        fun xenonSpectralWeightsRgb(kelvin: Double): Triple<Double, Double, Double> {
            val k = kelvin.coerceIn(2_000.0, 12_000.0)
            val rRaw = rawSpectralWeight(k, 610e-9) / rawSpectralWeight(6_504.0, 610e-9)
            val gRaw = rawSpectralWeight(k, 545e-9) / rawSpectralWeight(6_504.0, 545e-9)
            val bRaw = rawSpectralWeight(k, 460e-9) / rawSpectralWeight(6_504.0, 460e-9)
            val lum = 0.2126 * rRaw + 0.7152 * gRaw + 0.0722 * bRaw
            val scale = if (lum > 1e-9) 1.0 / lum else 1.0
            return Triple(rRaw * scale, gRaw * scale, bRaw * scale)
        }

        private fun rawSpectralWeight(kelvin: Double, lambdaMeters: Double): Double {
            val hcOverK = 1.438776877e-2
            val x = hcOverK / (lambdaMeters * kelvin)
            val denom = exp(x) - 1.0
            return if (denom > 1e-12) 1.0 / denom else 1.0
        }
    }
}
