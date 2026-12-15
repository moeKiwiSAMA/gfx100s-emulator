package com.github.nyabanban.fuji.emulator.api.cmos

import java.nio.file.Path

/**
 * Physical CMOS pixel defect classification.
 *
 * - [HOT]: bright / high dark-current pixel (stuck high or elevated floor, e.g. 14-bit DN `8000..16383`).
 * - [DEAD]: cold / low-responsivity pixel (clamped low, e.g. 14-bit DN `0..256`).
 * - [STUCK]: fixed-output pixel pinned to an exact DN value regardless of scene radiance.
 */
enum class CmosDefectType(val code: Byte) {
    HOT(0),
    DEAD(1),
    STUCK(2),
    ;

    companion object {
        fun fromCode(code: Byte): CmosDefectType = when (code.toInt()) {
            0 -> HOT
            1 -> DEAD
            2 -> STUCK
            else -> throw IllegalArgumentException("Unknown CMOS defect type code: $code")
        }

        fun parse(raw: String): CmosDefectType = when (raw.trim().uppercase()) {
            "HOT" -> HOT
            "DEAD" -> DEAD
            "STUCK" -> STUCK
            else -> throw IllegalArgumentException("Unknown CMOS defect type '$raw'; expected HOT, DEAD, or STUCK")
        }
    }
}

/**
 * Immutable specification of a single defective CMOS photosite in active-sensor coordinates.
 *
 * @property x horizontal sensor coordinate (`0 until sensorWidth`).
 * @property y vertical sensor coordinate (`0 until sensorHeight`).
 * @property type defect physics class ([CmosDefectType.HOT], [CmosDefectType.DEAD], or [CmosDefectType.STUCK]).
 * @property value reference DN value in `0..((1 shl bitDepth) - 1)` of the owning [CmosDefectConfig].
 */
data class CmosDefectPixel(
    val x: Int,
    val y: Int,
    val type: CmosDefectType,
    val value: Int,
)

/**
 * Versioned, persistable configuration for CMOS bad-pixel simulation (`cmos坏点模拟`).
 *
 * Stored in JSON via [CmosDefectConfigCodec] and compiled once into an immutable zero-copy
 * Structure-of-Arrays [CmosDefectModel] for `O(N)` per-frame injection.
 */
data class CmosDefectConfig(
    val version: Int = CURRENT_VERSION,
    val enabled: Boolean = true,
    val seed: Long = 0L,
    val sensorWidth: Int = DEFAULT_SENSOR_WIDTH,
    val sensorHeight: Int = DEFAULT_SENSOR_HEIGHT,
    val bitDepth: Int = DEFAULT_BIT_DEPTH,
    val obOffsetX: Int = 0,
    val obOffsetY: Int = 0,
    val avoidPdaf: Boolean = true,
    val darkTempScale: Double = 1.0,
    val isoGainScale: Double = 0.0,
    val defects: List<CmosDefectPixel> = emptyList(),
) {
    init {
        require(version == CURRENT_VERSION) {
            "Unsupported CMOS defect config version $version; expected $CURRENT_VERSION"
        }
        require(sensorWidth in 2..MAX_SENSOR_DIMENSION && sensorHeight in 2..MAX_SENSOR_DIMENSION) {
            "Invalid CMOS sensor dimensions ${sensorWidth}x${sensorHeight} (must be in 2..$MAX_SENSOR_DIMENSION)"
        }
        require(bitDepth in MIN_BIT_DEPTH..MAX_BIT_DEPTH) {
            "Invalid CMOS defect bitDepth $bitDepth (must be in $MIN_BIT_DEPTH..$MAX_BIT_DEPTH)"
        }
        require(obOffsetX in 0..MAX_OB_OFFSET && obOffsetY in 0..MAX_OB_OFFSET) {
            "Invalid OB offset ($obOffsetX, $obOffsetY) (must be in 0..$MAX_OB_OFFSET)"
        }
        require(darkTempScale.isFinite() && darkTempScale in 0.0..16.0) {
            "darkTempScale must be finite in 0.0..16.0, got $darkTempScale"
        }
        require(isoGainScale.isFinite() && isoGainScale in 0.0..16.0) {
            "isoGainScale must be finite in 0.0..16.0, got $isoGainScale"
        }
        require(defects.size <= MAX_DEFECT_COUNT) {
            "Defect count ${defects.size} exceeds maximum $MAX_DEFECT_COUNT"
        }
        val maxDn = (1 shl bitDepth) - 1
        for (i in defects.indices) {
            val d = defects[i]
            require(d.x in 0 until sensorWidth && d.y in 0 until sensorHeight) {
                "Defect #$i coordinate (${d.x}, ${d.y}) out of bounds for ${sensorWidth}x${sensorHeight}"
            }
            require(d.value in 0..maxDn) {
                "Defect #$i DN value ${d.value} out of range 0..$maxDn for ${bitDepth}-bit sensor"
            }
        }
    }

    /** Compiles this configuration into a zero-copy immutable SoA [CmosDefectModel]. */
    fun compile(): CmosDefectModel = CmosDefectModel.compile(this)

    companion object {
        const val CURRENT_VERSION: Int = 1
        const val DEFAULT_SENSOR_WIDTH: Int = 11648
        const val DEFAULT_SENSOR_HEIGHT: Int = 8736
        const val DEFAULT_BIT_DEPTH: Int = 14
        const val IMX461_OB_LEFT: Int = 48
        const val IMX461_OB_TOP: Int = 93
        const val MIN_BIT_DEPTH: Int = 8
        const val MAX_BIT_DEPTH: Int = 16
        const val MAX_SENSOR_DIMENSION: Int = 32768
        const val MAX_OB_OFFSET: Int = 1024
        const val MAX_DEFECT_COUNT: Int = 500_000

        /**
         * Returns `true` when active-sensor coordinate `(x, y)` falls on a Sony IMX461
         * on-sensor Phase-Detection Autofocus (PDAF) masked photosite:
         * `((y % 18) == 0) && ((x % 6) == 1 || (x % 6) == 4)`.
         */
        @JvmStatic
        fun isPdafSite(x: Int, y: Int): Boolean {
            if (x < 0 || y < 0) return false
            if ((y % 18) != 0) return false
            val xm = x % 6
            return xm == 1 || xm == 4
        }
    }
}

/**
 * Immutable, zero-copy Structure-of-Arrays (SoA) runtime representation of a CMOS defect map.
 *
 * Defects are pre-sorted by `(y, x)` ascending and indexed by [rowOffsets] (`length = sensorHeight + 1`)
 * so ROI / strip / tile slicing locates the exact slice of defects in `O(1)` time without
 * scanning healthy pixels or allocating per-frame objects.
 */
class CmosDefectModel private constructor(
    val sensorWidth: Int,
    val sensorHeight: Int,
    val bitDepth: Int,
    val obOffsetX: Int,
    val obOffsetY: Int,
    val avoidPdaf: Boolean,
    val darkTempScale: Double,
    val isoGainScale: Double,
    val xs: IntArray,
    val ys: IntArray,
    val types: ByteArray,
    val values: ShortArray,
    val rowOffsets: IntArray,
    val hotCount: Int,
    val deadCount: Int,
    val stuckCount: Int,
    val contentHash: Long,
) {
    val size: Int get() = xs.size
    val isEmpty: Boolean get() = xs.isEmpty()

    /** Inclusive start index into [xs]/[ys]/[types]/[values] for row [y]. */
    fun rowStart(y: Int): Int = when {
        y <= 0 -> 0
        y >= sensorHeight -> size
        else -> rowOffsets[y]
    }

    /** Exclusive end index into [xs]/[ys]/[types]/[values] for row [y]. */
    fun rowEnd(y: Int): Int = when {
        y < 0 -> 0
        y >= sensorHeight - 1 -> size
        else -> rowOffsets[y + 1]
    }

    /** Reconstructs an equivalent persistable [CmosDefectConfig] from this compiled model. */
    fun toConfig(enabled: Boolean = true, seed: Long = 0L): CmosDefectConfig {
        val list = ArrayList<CmosDefectPixel>(size)
        for (i in 0 until size) {
            list.add(
                CmosDefectPixel(
                    x = xs[i],
                    y = ys[i],
                    type = CmosDefectType.fromCode(types[i]),
                    value = values[i].toInt() and 0xFFFF,
                ),
            )
        }
        return CmosDefectConfig(
            version = CmosDefectConfig.CURRENT_VERSION,
            enabled = enabled,
            seed = seed,
            sensorWidth = sensorWidth,
            sensorHeight = sensorHeight,
            bitDepth = bitDepth,
            obOffsetX = obOffsetX,
            obOffsetY = obOffsetY,
            avoidPdaf = avoidPdaf,
            darkTempScale = darkTempScale,
            isoGainScale = isoGainScale,
            defects = list,
        )
    }

    companion object {
        val EMPTY: CmosDefectModel = compile(CmosDefectConfig(enabled = false, defects = emptyList()))

        /**
         * Compiles [config] into sorted, deduplicated primitive SoA arrays plus a prefix-sum
         * [rowOffsets] lookup table. Duplicate `(x, y)` coordinates collapse stably (last wins).
         */
        @JvmStatic
        fun compile(config: CmosDefectConfig): CmosDefectModel {
            val raw = config.defects
            val n = raw.size
            val h = config.sensorHeight
            if (n == 0) {
                val offsets = IntArray(h + 1)
                val hash = computeHash(
                    config.sensorWidth,
                    config.sensorHeight,
                    config.bitDepth,
                    config.obOffsetX,
                    config.obOffsetY,
                    config.avoidPdaf,
                    config.darkTempScale,
                    config.isoGainScale,
                    IntArray(0),
                    IntArray(0),
                    ByteArray(0),
                    ShortArray(0),
                )
                return CmosDefectModel(
                    sensorWidth = config.sensorWidth,
                    sensorHeight = config.sensorHeight,
                    bitDepth = config.bitDepth,
                    obOffsetX = config.obOffsetX,
                    obOffsetY = config.obOffsetY,
                    avoidPdaf = config.avoidPdaf,
                    darkTempScale = config.darkTempScale,
                    isoGainScale = config.isoGainScale,
                    xs = IntArray(0),
                    ys = IntArray(0),
                    types = ByteArray(0),
                    values = ShortArray(0),
                    rowOffsets = offsets,
                    hotCount = 0,
                    deadCount = 0,
                    stuckCount = 0,
                    contentHash = hash,
                )
            }

            // Pack (y: 16b, x: 16b, originalIndex: 32b) into a single primitive LongArray for
            // zero-object sorting with deterministic last-wins deduplication on equal (y, x).
            val packed = LongArray(n) { i ->
                val d = raw[i]
                ((d.y.toLong() and 0xFFFFL) shl 48) or
                    ((d.x.toLong() and 0xFFFFL) shl 32) or
                    (i.toLong() and 0xFFFF_FFFFL)
            }
            packed.sort()

            // Count unique coordinates (keep highest original index when (y, x) collides)
            var uniqueCount = 0
            var i = 0
            while (i < n) {
                val coordKey = packed[i] ushr 32
                var j = i + 1
                while (j < n && (packed[j] ushr 32) == coordKey) {
                    j++
                }
                uniqueCount++
                i = j
            }

            val xs = IntArray(uniqueCount)
            val ys = IntArray(uniqueCount)
            val types = ByteArray(uniqueCount)
            val values = ShortArray(uniqueCount)
            val rowCounts = IntArray(h)
            var hot = 0
            var dead = 0
            var stuck = 0

            var outIdx = 0
            i = 0
            while (i < n) {
                val coordKey = packed[i] ushr 32
                var j = i + 1
                while (j < n && (packed[j] ushr 32) == coordKey) {
                    j++
                }
                val winner = raw[(packed[j - 1] and 0xFFFF_FFFFL).toInt()]
                xs[outIdx] = winner.x
                ys[outIdx] = winner.y
                types[outIdx] = winner.type.code
                values[outIdx] = winner.value.toShort()
                rowCounts[winner.y]++
                when (winner.type) {
                    CmosDefectType.HOT -> hot++
                    CmosDefectType.DEAD -> dead++
                    CmosDefectType.STUCK -> stuck++
                }
                outIdx++
                i = j
            }

            val rowOffsets = IntArray(h + 1)
            var acc = 0
            for (row in 0 until h) {
                rowOffsets[row] = acc
                acc += rowCounts[row]
            }
            rowOffsets[h] = acc

            val hash = computeHash(
                config.sensorWidth,
                config.sensorHeight,
                config.bitDepth,
                config.obOffsetX,
                config.obOffsetY,
                config.avoidPdaf,
                config.darkTempScale,
                config.isoGainScale,
                xs,
                ys,
                types,
                values,
            )

            return CmosDefectModel(
                sensorWidth = config.sensorWidth,
                sensorHeight = config.sensorHeight,
                bitDepth = config.bitDepth,
                obOffsetX = config.obOffsetX,
                obOffsetY = config.obOffsetY,
                avoidPdaf = config.avoidPdaf,
                darkTempScale = config.darkTempScale,
                isoGainScale = config.isoGainScale,
                xs = xs,
                ys = ys,
                types = types,
                values = values,
                rowOffsets = rowOffsets,
                hotCount = hot,
                deadCount = dead,
                stuckCount = stuck,
                contentHash = hash,
            )
        }

        private fun mix64(h: Long, v: Long): Long {
            var z = (h xor v) * 0x9E3779B97F4A7C15UL.toLong()
            z = (z xor (z ushr 30)) * 0xBF58476D1CE4E5B9UL.toLong()
            return z xor (z ushr 27)
        }

        private fun computeHash(
            width: Int,
            height: Int,
            bitDepth: Int,
            obX: Int,
            obY: Int,
            avoidPdaf: Boolean,
            darkTempScale: Double,
            isoGainScale: Double,
            xs: IntArray,
            ys: IntArray,
            types: ByteArray,
            values: ShortArray,
        ): Long {
            var h = 0x517CC1B727220A95L
            h = mix64(h, width.toLong())
            h = mix64(h, height.toLong())
            h = mix64(h, bitDepth.toLong())
            h = mix64(h, obX.toLong())
            h = mix64(h, obY.toLong())
            h = mix64(h, if (avoidPdaf) 1L else 0L)
            h = mix64(h, darkTempScale.toRawBits())
            h = mix64(h, isoGainScale.toRawBits())
            h = mix64(h, xs.size.toLong())
            for (i in xs.indices) {
                val packed = ((ys[i].toLong() and 0xFFFFL) shl 48) or
                    ((xs[i].toLong() and 0xFFFFL) shl 32) or
                    ((types[i].toLong() and 0xFFL) shl 24) or
                    (values[i].toLong() and 0xFFFFL)
                h = mix64(h, packed)
            }
            return h
        }
    }
}

/**
 * Narrow decoupled port exposing active CMOS bad-pixel simulation state from `components/cmos`
 * to downstream imaging pipelines (e.g. `components/soc-isp` full-resolution `RECC_S` Still Bayer
 * readout) without introducing any direct JAR dependency between hardware components.
 *
 * Implemented alongside [com.github.nyabanban.fuji.emulator.api.SensorPort] on the `cmos` component.
 */
interface CmosDefectPort {
    /** Master enable switch. When `false`, callers skip defect injection in O(1). */
    val cmosDefectEnabled: Boolean

    /** Monotonic revision incremented whenever the defect config or enable flag changes. */
    val cmosDefectRevision: Long

    /** Compiled zero-copy SoA defect model, or `null` when disabled or empty. */
    fun activeDefectModel(): CmosDefectModel?

    /** Active persistable defect configuration, or `null` when unconfigured. */
    fun activeDefectConfig(): CmosDefectConfig?

    /** Configured defect file path setting (empty string in procedural mode). */
    fun activeDefectConfigPath(): String

    /** Atomically saves the active defect configuration to [path] and returns the written path. */
    fun saveActiveDefectConfig(path: Path): Path
}
