package com.github.nyabanban.fuji.emulator.components.flash

import com.github.nyabanban.fuji.emulator.api.FlashFaultSpec
import com.github.nyabanban.fuji.emulator.api.Setting
import com.github.nyabanban.fuji.emulator.api.ValueKind

/**
 * Validated deterministic failure-injection configuration for the hot-shoe flash subsystem.
 */
data class FlashFaultConfig(
    val seed: Long = FlashFaultSpec.DEFAULT_SEED,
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
    init {
        checkRate("mainMisfireRate", mainMisfireRate)
        checkRate("preFlashMisfireRate", preFlashMisfireRate)
        checkRate("spiPacketDropRate", spiPacketDropRate)
        checkRate("spiCrcErrorRate", spiCrcErrorRate)
        checkRate("uartPacketDropRate", uartPacketDropRate)
        checkRate("uartChecksumErrorRate", uartChecksumErrorRate)
        checkRate("readyStallRate", readyStallRate)
        checkRate("contactBounceRate", contactBounceRate)
        require(extraRecycleDelayMs.isFinite() && extraRecycleDelayMs in 0.0..30_000.0) {
            "extraRecycleDelayMs must be in [0, 30000], got $extraRecycleDelayMs"
        }
        require(syncJitterUs.isFinite() && syncJitterUs in 0.0..50_000.0) {
            "syncJitterUs must be in [0, 50000], got $syncJitterUs"
        }
        require(syncOffsetUs.isFinite() && syncOffsetUs in -50_000.0..50_000.0) {
            "syncOffsetUs must be in [-50000, +50000], got $syncOffsetUs"
        }
    }

    fun toSpec(): FlashFaultSpec = FlashFaultSpec(
        seed = seed,
        mainMisfireRate = mainMisfireRate,
        preFlashMisfireRate = preFlashMisfireRate,
        spiPacketDropRate = spiPacketDropRate,
        spiCrcErrorRate = spiCrcErrorRate,
        uartPacketDropRate = uartPacketDropRate,
        uartChecksumErrorRate = uartChecksumErrorRate,
        readyStallRate = readyStallRate,
        extraRecycleDelayMs = extraRecycleDelayMs,
        syncJitterUs = syncJitterUs,
        syncOffsetUs = syncOffsetUs,
        contactBounceRate = contactBounceRate,
    )

    companion object {
        private fun checkRate(name: String, rate: Double) {
            require(rate.isFinite() && rate in 0.0..1.0) { "$name must be in [0.0, 1.0], got $rate" }
        }

        val SETTINGS: List<Setting> = listOf(
            Setting("faultSeed", ValueKind.INTEGER, FlashFaultSpec.DEFAULT_SEED, live = true, description = "Deterministic PRNG seed for flash fault injection."),
            Setting("mainMisfireRate", ValueKind.DECIMAL, 0.0, 0.0, 1.0, live = true, description = "Probability [0..1] main flash fails to ignite."),
            Setting("preFlashMisfireRate", ValueKind.DECIMAL, 0.0, 0.0, 1.0, live = true, description = "Probability [0..1] TTL pre-flash fails to ignite."),
            Setting("spiPacketDropRate", ValueKind.DECIMAL, 0.0, 0.0, 1.0, live = true, description = "Probability [0..1] SPI3 packet is dropped."),
            Setting("spiCrcErrorRate", ValueKind.DECIMAL, 0.0, 0.0, 1.0, live = true, description = "Probability [0..1] SPI3 response/CRC is corrupted."),
            Setting("uartPacketDropRate", ValueKind.DECIMAL, 0.0, 0.0, 1.0, live = true, description = "Probability [0..1] UART0 0x55 reply is dropped."),
            Setting("uartChecksumErrorRate", ValueKind.DECIMAL, 0.0, 0.0, 1.0, live = true, description = "Probability [0..1] UART0 0x55 checksum byte is corrupted."),
            Setting("readyStallRate", ValueKind.DECIMAL, 0.0, 0.0, 1.0, live = true, description = "Probability [0..1] GPIO(11,10) ready ACK stalls below ready threshold."),
            Setting("extraRecycleDelayMs", ValueKind.DECIMAL, 0.0, 0.0, 30_000.0, live = true, description = "Additional capacitor recycle delay in milliseconds."),
            Setting("syncJitterUs", ValueKind.DECIMAL, 0.0, 0.0, 50_000.0, live = true, description = "Symmetric uniform X-sync timing jitter in microseconds."),
            Setting("syncOffsetUs", ValueKind.DECIMAL, 0.0, -50_000.0, 50_000.0, live = true, description = "Deterministic X-sync timing offset in microseconds."),
            Setting("contactBounceRate", ValueKind.DECIMAL, 0.0, 0.0, 1.0, live = true, description = "Probability [0..1] GPIO(12,4) hot-shoe contact bounces open transiently."),
        )

        fun fromSpec(spec: FlashFaultSpec): FlashFaultConfig = FlashFaultConfig(
            seed = spec.seed,
            mainMisfireRate = spec.mainMisfireRate,
            preFlashMisfireRate = spec.preFlashMisfireRate,
            spiPacketDropRate = spec.spiPacketDropRate,
            spiCrcErrorRate = spec.spiCrcErrorRate,
            uartPacketDropRate = spec.uartPacketDropRate,
            uartChecksumErrorRate = spec.uartChecksumErrorRate,
            readyStallRate = spec.readyStallRate,
            extraRecycleDelayMs = spec.extraRecycleDelayMs,
            syncJitterUs = spec.syncJitterUs,
            syncOffsetUs = spec.syncOffsetUs,
            contactBounceRate = spec.contactBounceRate,
        )

        fun fromMap(map: Map<String, Any?>): FlashFaultConfig = FlashFaultConfig(
            seed = (map["faultSeed"] as? Number)?.toLong() ?: FlashFaultSpec.DEFAULT_SEED,
            mainMisfireRate = (map["mainMisfireRate"] as? Number)?.toDouble() ?: 0.0,
            preFlashMisfireRate = (map["preFlashMisfireRate"] as? Number)?.toDouble() ?: 0.0,
            spiPacketDropRate = (map["spiPacketDropRate"] as? Number)?.toDouble() ?: 0.0,
            spiCrcErrorRate = (map["spiCrcErrorRate"] as? Number)?.toDouble() ?: 0.0,
            uartPacketDropRate = (map["uartPacketDropRate"] as? Number)?.toDouble() ?: 0.0,
            uartChecksumErrorRate = (map["uartChecksumErrorRate"] as? Number)?.toDouble() ?: 0.0,
            readyStallRate = (map["readyStallRate"] as? Number)?.toDouble() ?: 0.0,
            extraRecycleDelayMs = (map["extraRecycleDelayMs"] as? Number)?.toDouble() ?: 0.0,
            syncJitterUs = (map["syncJitterUs"] as? Number)?.toDouble() ?: 0.0,
            syncOffsetUs = (map["syncOffsetUs"] as? Number)?.toDouble() ?: 0.0,
            contactBounceRate = (map["contactBounceRate"] as? Number)?.toDouble() ?: 0.0,
        )
    }
}

/**
 * Reproducible SplitMix64 PRNG driving every stochastic failure rate cleanly on the owner thread.
 */
class DeterministicFaultRng(initialSeed: Long = FlashFaultSpec.DEFAULT_SEED) {
    private var state: Long = initialSeed
    var stepCount: Long = 0L
        private set

    fun reseed(newSeed: Long) {
        state = newSeed
        stepCount = 0L
    }

    fun snapshotState(): Pair<Long, Long> = state to stepCount

    fun restoreState(savedState: Long, savedSteps: Long) {
        state = savedState
        stepCount = savedSteps
    }

    fun nextBits(): Long {
        stepCount++
        state += 0x9E3779B97F4A7C15UL.toLong()
        var z = state
        z = (z xor (z ushr 30)) * 0xBF58476D1CE4E5B9UL.toLong()
        z = (z xor (z ushr 27)) * 0x94D049BB133111EBUL.toLong()
        return z xor (z ushr 31)
    }

    /** Uniform value in `[0.0, 1.0)`. */
    fun nextUnitDouble(): Double = ((nextBits() ushr 11) * (1.0 / (1L shl 53).toDouble()))

    /** Evaluates an independent Bernoulli trial for `rate in [0.0, 1.0]`. */
    fun roll(rate: Double): Boolean {
        if (rate <= 0.0) return false
        if (rate >= 1.0) return true
        return nextUnitDouble() < rate
    }

    /** Symmetric uniform sample in `[-magnitude, +magnitude]`. */
    fun nextBipolar(magnitude: Double): Double {
        if (magnitude <= 0.0) return 0.0
        return (nextUnitDouble() * 2.0 - 1.0) * magnitude
    }
}
