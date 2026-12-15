package com.github.nyabanban.fuji.emulator.api.cmos

/**
 * Parameter bundle for deterministic seeded generation of simulated CMOS bad pixels.
 *
 * @property seed deterministic 64-bit PRNG seed.
 * @property sensorWidth active sensor width in pixels (default GFX100S IMX461 `11648`).
 * @property sensorHeight active sensor height in pixels (default GFX100S IMX461 `8736`).
 * @property bitDepth ADC reference bit depth (`8..16`, default `14`).
 * @property hotCount number of isolated [CmosDefectType.HOT] pixels to generate.
 * @property deadCount number of isolated [CmosDefectType.DEAD] pixels to generate.
 * @property stuckCount number of isolated [CmosDefectType.STUCK] pixels to generate.
 * @property clusterCount optional number of multi-pixel defect clusters/pairs (`2..clusterMaxSize` pixels each).
 * @property clusterMaxSize maximum pixels per cluster (`2..4`, default `2`).
 * @property avoidPdaf when `true`, skips all IMX461 PDAF sites `((y % 18) == 0) && ((x % 6) == 1 || (x % 6) == 4)`.
 * @property hotMinDn inclusive lower DN bound for generated HOT pixels.
 * @property hotMaxDn inclusive upper DN bound for generated HOT pixels.
 * @property deadMinDn inclusive lower DN bound for generated DEAD pixels.
 * @property deadMaxDn inclusive upper DN bound for generated DEAD pixels.
 * @property stuckMinDn inclusive lower DN bound for generated STUCK pixels.
 * @property stuckMaxDn inclusive upper DN bound for generated STUCK pixels.
 * @property obOffsetX optional left optical-black margin offset applied on full-buffer readout.
 * @property obOffsetY optional top optical-black margin offset applied on full-buffer readout.
 * @property darkTempScale thermal multiplier for HOT pixels (`1.0` = nominal).
 * @property isoGainScale ISO gain sensitivity for HOT pixels (`0.0` = fixed deterministic DN).
 * @property marginX optional horizontal border exclusion margin in pixels.
 * @property marginY optional vertical border exclusion margin in pixels.
 */
data class CmosDefectGenerationParams(
    val seed: Long = 1L,
    val sensorWidth: Int = CmosDefectConfig.DEFAULT_SENSOR_WIDTH,
    val sensorHeight: Int = CmosDefectConfig.DEFAULT_SENSOR_HEIGHT,
    val bitDepth: Int = CmosDefectConfig.DEFAULT_BIT_DEPTH,
    val hotCount: Int = 100,
    val deadCount: Int = 50,
    val stuckCount: Int = 20,
    val clusterCount: Int = 0,
    val clusterMaxSize: Int = 2,
    val avoidPdaf: Boolean = true,
    val hotMinDn: Int = 8000,
    val hotMaxDn: Int = 16383,
    val deadMinDn: Int = 0,
    val deadMaxDn: Int = 256,
    val stuckMinDn: Int = 1024,
    val stuckMaxDn: Int = 15360,
    val obOffsetX: Int = 0,
    val obOffsetY: Int = 0,
    val darkTempScale: Double = 1.0,
    val isoGainScale: Double = 0.0,
    val marginX: Int = 0,
    val marginY: Int = 0,
) {
    init {
        require(sensorWidth in 2..CmosDefectConfig.MAX_SENSOR_DIMENSION) {
            "sensorWidth must be in 2..${CmosDefectConfig.MAX_SENSOR_DIMENSION}, got $sensorWidth"
        }
        require(sensorHeight in 2..CmosDefectConfig.MAX_SENSOR_DIMENSION) {
            "sensorHeight must be in 2..${CmosDefectConfig.MAX_SENSOR_DIMENSION}, got $sensorHeight"
        }
        require(bitDepth in CmosDefectConfig.MIN_BIT_DEPTH..CmosDefectConfig.MAX_BIT_DEPTH) {
            "bitDepth must be in ${CmosDefectConfig.MIN_BIT_DEPTH}..${CmosDefectConfig.MAX_BIT_DEPTH}, got $bitDepth"
        }
        require(hotCount >= 0 && deadCount >= 0 && stuckCount >= 0 && clusterCount >= 0) {
            "Defect counts must be non-negative"
        }
        require(clusterMaxSize in 2..4) {
            "clusterMaxSize must be in 2..4, got $clusterMaxSize"
        }
        require(marginX >= 0 && marginX * 2 < sensorWidth) {
            "marginX $marginX leaves no active width for sensorWidth=$sensorWidth"
        }
        require(marginY >= 0 && marginY * 2 < sensorHeight) {
            "marginY $marginY leaves no active height for sensorHeight=$sensorHeight"
        }
        val maxTotal = hotCount.toLong() + deadCount.toLong() + stuckCount.toLong() +
            clusterCount.toLong() * clusterMaxSize.toLong()
        require(maxTotal <= CmosDefectConfig.MAX_DEFECT_COUNT.toLong()) {
            "Requested total defects ($maxTotal) exceeds maximum ${CmosDefectConfig.MAX_DEFECT_COUNT}"
        }
        val maxDn = (1 shl bitDepth) - 1
        require(hotMinDn in 0..maxDn && hotMaxDn in hotMinDn..maxDn) {
            "Invalid HOT DN range $hotMinDn..$hotMaxDn for ${bitDepth}-bit sensor (0..$maxDn)"
        }
        require(deadMinDn in 0..maxDn && deadMaxDn in deadMinDn..maxDn) {
            "Invalid DEAD DN range $deadMinDn..$deadMaxDn for ${bitDepth}-bit sensor (0..$maxDn)"
        }
        require(stuckMinDn in 0..maxDn && stuckMaxDn in stuckMinDn..maxDn) {
            "Invalid STUCK DN range $stuckMinDn..$stuckMaxDn for ${bitDepth}-bit sensor (0..$maxDn)"
        }
    }
}

/**
 * Deterministic seeded PRNG generator for simulated CMOS bad pixels.
 *
 * Uses a self-contained SplitMix64 generator and a primitive open-addressed `LongArray`
 * coordinate table so generating 100,000+ unique defects avoids boxed `Pair`/`Long` churn
 * and reproduces identical coordinates and DN values across all platforms and JVMs.
 */
object CmosDefectGenerator {
    private val CLUSTER_DX = intArrayOf(1, -1, 0, 0, 2, -2, 0, 0)
    private val CLUSTER_DY = intArrayOf(0, 0, 1, -1, 0, 0, 2, -2)

    /** Generates a sorted, deduplicated [CmosDefectConfig] for [params]. */
    @JvmStatic
    fun generate(params: CmosDefectGenerationParams): CmosDefectConfig {
        val estimatedMax = params.hotCount + params.deadCount + params.stuckCount +
            params.clusterCount * params.clusterMaxSize
        if (estimatedMax == 0) {
            return CmosDefectConfig(
                version = CmosDefectConfig.CURRENT_VERSION,
                enabled = true,
                seed = params.seed,
                sensorWidth = params.sensorWidth,
                sensorHeight = params.sensorHeight,
                bitDepth = params.bitDepth,
                obOffsetX = params.obOffsetX,
                obOffsetY = params.obOffsetY,
                avoidPdaf = params.avoidPdaf,
                darkTempScale = params.darkTempScale,
                isoGainScale = params.isoGainScale,
                defects = emptyList(),
            )
        }

        val minX = params.marginX
        val spanX = params.sensorWidth - params.marginX * 2
        val minY = params.marginY
        val spanY = params.sensorHeight - params.marginY * 2
        val availableArea = spanX.toLong() * spanY.toLong()
        require(estimatedMax.toLong() <= availableArea) {
            "Requested defects ($estimatedMax) exceed active sensor area ($availableArea)"
        }

        val rng = SplitMix64(params.seed)
        val occupied = PrimitiveCoordSet(estimatedMax)
        val out = ArrayList<CmosDefectPixel>(estimatedMax)

        fun pickValue(type: CmosDefectType): Int = when (type) {
            CmosDefectType.HOT -> rng.nextIntInclusive(params.hotMinDn, params.hotMaxDn)
            CmosDefectType.DEAD -> rng.nextIntInclusive(params.deadMinDn, params.deadMaxDn)
            CmosDefectType.STUCK -> rng.nextIntInclusive(params.stuckMinDn, params.stuckMaxDn)
        }

        fun pickFreeCoord(): Long {
            var attempts = 0
            val maxAttempts = 64
            while (attempts < maxAttempts) {
                val x = minX + rng.nextIntBound(spanX)
                val y = minY + rng.nextIntBound(spanY)
                if (!params.avoidPdaf || !CmosDefectConfig.isPdafSite(x, y)) {
                    val key = packCoord(x, y)
                    if (occupied.add(key)) return key
                }
                attempts++
            }
            // Deterministic linear fallback for near-saturated tiny test grids
            val startIdx = rng.nextLongBound(availableArea)
            var step = 0L
            while (step < availableArea) {
                val linear = (startIdx + step) % availableArea
                val x = minX + (linear % spanX).toInt()
                val y = minY + (linear / spanX).toInt()
                if (!params.avoidPdaf || !CmosDefectConfig.isPdafSite(x, y)) {
                    val key = packCoord(x, y)
                    if (occupied.add(key)) return key
                }
                step++
            }
            throw IllegalArgumentException(
                "Unable to place requested CMOS defects without violating uniqueness or avoidPdaf constraints",
            )
        }

        fun emitIsolated(count: Int, type: CmosDefectType) {
            repeat(count) {
                val key = pickFreeCoord()
                val x = unpackX(key)
                val y = unpackY(key)
                out.add(CmosDefectPixel(x, y, type, pickValue(type)))
            }
        }

        emitIsolated(params.hotCount, CmosDefectType.HOT)
        emitIsolated(params.deadCount, CmosDefectType.DEAD)
        emitIsolated(params.stuckCount, CmosDefectType.STUCK)

        repeat(params.clusterCount) {
            val clusterType = when (rng.nextIntBound(3)) {
                0 -> CmosDefectType.HOT
                1 -> CmosDefectType.DEAD
                else -> CmosDefectType.STUCK
            }
            val targetSize = if (params.clusterMaxSize <= 2) {
                2
            } else {
                rng.nextIntInclusive(2, params.clusterMaxSize)
            }
            val anchorKey = pickFreeCoord()
            val ax = unpackX(anchorKey)
            val ay = unpackY(anchorKey)
            out.add(CmosDefectPixel(ax, ay, clusterType, pickValue(clusterType)))

            var placed = 1
            val startDir = rng.nextIntBound(CLUSTER_DX.size)
            for (d in CLUSTER_DX.indices) {
                if (placed >= targetSize) break
                val idx = (startDir + d) % CLUSTER_DX.size
                val nx = ax + CLUSTER_DX[idx]
                val ny = ay + CLUSTER_DY[idx]
                if (nx < minX || nx >= minX + spanX || ny < minY || ny >= minY + spanY) continue
                if (params.avoidPdaf && CmosDefectConfig.isPdafSite(nx, ny)) continue
                val nKey = packCoord(nx, ny)
                if (occupied.add(nKey)) {
                    out.add(CmosDefectPixel(nx, ny, clusterType, pickValue(clusterType)))
                    placed++
                }
            }
        }

        out.sortWith(compareBy<CmosDefectPixel> { it.y }.thenBy { it.x })

        return CmosDefectConfig(
            version = CmosDefectConfig.CURRENT_VERSION,
            enabled = true,
            seed = params.seed,
            sensorWidth = params.sensorWidth,
            sensorHeight = params.sensorHeight,
            bitDepth = params.bitDepth,
            obOffsetX = params.obOffsetX,
            obOffsetY = params.obOffsetY,
            avoidPdaf = params.avoidPdaf,
            darkTempScale = params.darkTempScale,
            isoGainScale = params.isoGainScale,
            defects = out,
        )
    }

    /** Convenience helper returning a compiled zero-copy [CmosDefectModel] directly. */
    @JvmStatic
    fun generateModel(params: CmosDefectGenerationParams): CmosDefectModel = generate(params).compile()

    private fun packCoord(x: Int, y: Int): Long =
        ((y.toLong() + 1L) shl 32) or (x.toLong() and 0xFFFF_FFFFL)

    private fun unpackX(key: Long): Int = (key and 0xFFFF_FFFFL).toInt()
    private fun unpackY(key: Long): Int = ((key ushr 32) - 1L).toInt()

    /** Self-contained deterministic SplitMix64 PRNG. */
    private class SplitMix64(private var state: Long) {
        fun nextLong(): Long {
            state += 0x9E3779B97F4A7C15UL.toLong()
            var z = state
            z = (z xor (z ushr 30)) * 0xBF58476D1CE4E5B9UL.toLong()
            z = (z xor (z ushr 27)) * 0x94D049BB133111EBUL.toLong()
            return z xor (z ushr 31)
        }

        fun nextIntBound(bound: Int): Int {
            val u = nextLong() ushr 1
            return (u % bound.toLong()).toInt()
        }

        fun nextLongBound(bound: Long): Long {
            val u = nextLong() ushr 1
            return u % bound
        }

        fun nextIntInclusive(min: Int, max: Int): Int {
            if (min == max) return min
            val span = (max.toLong() - min.toLong()) + 1L
            return (min.toLong() + nextLongBound(span)).toInt()
        }
    }

    /** Zero-boxing primitive open-addressed hash set for packed `(x, y)` keys (0L = empty). */
    private class PrimitiveCoordSet(expectedEntries: Int) {
        private var table: LongArray
        private var mask: Int
        private var size: Int = 0
        private var resizeThreshold: Int

        init {
            var cap = 16
            val target = (expectedEntries.toLong() * 2L).coerceAtLeast(16L)
            while (cap.toLong() < target && cap < (1 shl 28)) {
                cap = cap shl 1
            }
            table = LongArray(cap)
            mask = cap - 1
            resizeThreshold = (cap * 3) / 4
        }

        fun add(key: Long): Boolean {
            if (size >= resizeThreshold) rehash()
            var slot = mixSlot(key) and mask
            while (true) {
                val cur = table[slot]
                if (cur == 0L) {
                    table[slot] = key
                    size++
                    return true
                }
                if (cur == key) return false
                slot = (slot + 1) and mask
            }
        }

        private fun rehash() {
            val old = table
            val newCap = old.size shl 1
            val next = LongArray(newCap)
            val newMask = newCap - 1
            for (k in old) {
                if (k == 0L) continue
                var slot = mixSlot(k) and newMask
                while (next[slot] != 0L) {
                    slot = (slot + 1) and newMask
                }
                next[slot] = k
            }
            table = next
            mask = newMask
            resizeThreshold = (newCap * 3) / 4
        }

        private fun mixSlot(k: Long): Int {
            val z = k xor (k ushr 33)
            return ((z * 0xFF51AFD7ED558CCDUL.toLong()) ushr 32).toInt()
        }
    }
}
