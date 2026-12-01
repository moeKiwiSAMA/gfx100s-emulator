package com.github.nyabanban.fuji.emulator.components.filter.algo

import kotlin.math.max
import kotlin.math.min

/**
 * Branchless 3-bit-mask tetrahedral 3D LUT evaluator with cache-blocked 5x5x5 haloed-brick
 * swizzled lattice storage.
 *
 * ### Research Paper Citations
 * 1. **James M. Kasson, Sanjayan I. Nin, Wil Plouffe, and James L. Hafner**, *"Performing color
 *    space conversions with three-dimensional linear interpolation"*, Journal of Electronic
 *    Imaging, Vol. 4, No. 3, pp. 226–250, SPIE/IS&T, July 1995 (6-simplex tetrahedral color-cube
 *    decomposition and linear interpolation analysis).
 * 2. **T. Sakamoto and A. Itooka**, *"Linear interpolator for color correction"*, US Patent
 *    4,511,989, April 1985 (foundational tetrahedral interpolation of 3D color LUTs).
 *
 * ### Core Algorithmic Idea & Complexity Reduction
 * - Standard tetrahedral 3D LUT interpolation (e.g. `FilmSim3dLut.sampleTetrahedral`) executes a
 *   6-way `if/when` branch tree per pixel (and repeats it across R/G/B channels). On real camera
 *   imagery with sensor shot/read noise, fractional coordinates `(fr, fg, fb)` distribute across
 *   all 6 simplices unpredictably, triggering ~50% branch mispredictions (~15–20 cycle pipeline
 *   flushes per mispredicted pixel).
 * - **Branchless 3-bit simplex selection**: Extracts the IEEE-754 sign bits of `(fr - fg)`,
 *   `(fg - fb)`, and `(fr - fb)` via `Float.floatToRawIntBits(...) ushr 31` into a 3-bit mask
 *   `0..7` (strictly branch-free in HotSpot C2 machine code) indexing a single L1-resident packed
 *   offset table `BRICK_PACKED_OFF[mask]` (`low16 = off1`, `high16 = off2`), while sorting
 *   `(fMax, fMid, fMin)` and clamping inputs via HotSpot C2 intrinsic `max`/`min` (`vmaxss`/`vminss`).
 * - **Cache-blocked 5x5x5 haloed-brick swizzled layout** (for 33^3, 16^3, or arbitrary `N^3` LUTs):
 *   Partitions the `(N - 1)^3` cell lattice into `4x4x4`-cell bricks, each storing a contiguous
 *   `5x5x5` haloed node block (`125 * 3 = 375` floats = `1.5 KiB`/brick; total 33^3 = `768 KiB`,
 *   comfortably fitting inside a 1 MiB L2 cache). Every cell's 8 corners lie strictly inside the
 *   same brick (`strideR = 3`, `strideG = 15`, `strideB = 75` floats — within 6 adjacent cache
 *   lines instead of 204 cache lines apart in flat 33^3 layout!). Moreover, the brick base index
 *   is linearly separable along R, G, B, reducing 3D address calculation to 3 tiny L1-resident table
 *   adds (`cellBaseR[r0] + cellBaseG[g0] + cellBaseB[b0]`).
 *
 * ### GFX100S Adaptation
 * - Supports both standard `33x33x33` studio/film 3D LUTs and X-Processor 4 `16x16x16`
 *   (`FilmSim3dLut`) LUTs with identical zero-allocation planar RGB pipelines.
 * - Provides single-threaded and multi-threaded stripe execution (`applyPlanarRgb`) matching
 *   `CpuOpticalPipeline` / `LinearRgbImage` flat planar `FloatArray` layouts.
 */
class BranchlessTetrahedralLut3d private constructor(
    val gridSize: Int,
    /** Contiguous 5x5x5 haloed-brick AoS RGB float table (swizzled layout). */
    private val brickData: FloatArray,
    /** Linearly separable cell base offsets for `r0, g0, b0 in 0..(gridSize - 2)`. */
    private val cellBaseR: IntArray,
    private val cellBaseG: IntArray,
    private val cellBaseB: IntArray,
    /** Optional flat layout copy retained only when requested for A/B layout benchmarks. */
    internal val flatData: FloatArray?,
) {
    private val maxCell: Int = gridSize - 2
    private val scaleF: Float = (gridSize - 1).toFloat()

    // Flat layout strides (for A/B flat-vs-swizzled diagnostics)
    private val flatStrideR: Int = 3
    private val flatStrideG: Int = gridSize * 3
    private val flatStrideB: Int = gridSize * gridSize * 3
    private val flatStride111: Int = flatStrideR + flatStrideG + flatStrideB
    private val flatPackedOff: IntArray = buildPackedOffTable(flatStrideR, flatStrideG, flatStrideB)

    /**
     * Evaluates the 3D LUT at a single normalized `(rIn, gIn, bIn)` triplet using branchless
     * 3-bit-mask tetrahedral interpolation on the swizzled 5x5x5 brick layout, writing into
     * `out[outOffset..outOffset+2]` with zero heap allocations.
     */
    fun sampleInto(
        rIn: Float,
        gIn: Float,
        bIn: Float,
        out: FloatArray,
        outOffset: Int = 0,
    ) {
        val rc = max(0f, min(1f, rIn)) * scaleF
        val gc = max(0f, min(1f, gIn)) * scaleF
        val bc = max(0f, min(1f, bIn)) * scaleF

        val r0 = min(rc.toInt(), maxCell)
        val g0 = min(gc.toInt(), maxCell)
        val b0 = min(bc.toInt(), maxCell)

        val fr = rc - r0
        val fg = gc - g0
        val fb = bc - b0

        val mask = ((java.lang.Float.floatToRawIntBits(fr - fg) ushr 31) shl 2) or
            ((java.lang.Float.floatToRawIntBits(fg - fb) ushr 31) shl 1) or
            (java.lang.Float.floatToRawIntBits(fr - fb) ushr 31)

        val mxRG = max(fr, fg)
        val mnRG = min(fr, fg)
        val fMax = max(mxRG, fb)
        val fMin = min(mnRG, fb)
        val fMid = fr + fg + fb - fMax - fMin

        val w0 = 1.0f - fMax
        val w1 = fMax - fMid
        val w2 = fMid - fMin
        val w3 = fMin

        val packed = BRICK_PACKED_OFF[mask]
        val base = cellBaseR[r0] + cellBaseG[g0] + cellBaseB[b0]
        val i1 = base + (packed and 0xFFFF)
        val i2 = base + (packed ushr 16)
        val i3 = base + BRICK_STRIDE_111
        val lut = brickData

        out[outOffset] = lut[base] * w0 + lut[i1] * w1 + lut[i2] * w2 + lut[i3] * w3
        out[outOffset + 1] = lut[base + 1] * w0 + lut[i1 + 1] * w1 + lut[i2 + 1] * w2 + lut[i3 + 1] * w3
        out[outOffset + 2] = lut[base + 2] * w0 + lut[i1 + 2] * w1 + lut[i2 + 2] * w2 + lut[i3 + 2] * w3
    }

    /**
     * Applies branchless 3-bit-mask swizzled tetrahedral 3D LUT interpolation to planar RGB
     * `FloatArray` buffers. Supports in-place execution (`dstR === srcR`, etc.) and multi-threading.
     */
    fun applyPlanarRgb(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        pixelCount: Int,
        threads: Int = 1,
    ) {
        require(pixelCount >= 0) { "pixelCount must be non-negative: $pixelCount" }
        val effThreads = if (threads > 1 && pixelCount >= PARALLEL_PIXEL_THRESHOLD) threads else 1
        RecursiveIirGaussian.parallelStripes(pixelCount, effThreads, minChunk = 8192) { start, end ->
            applyRangeSwizzledBranchless(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
        }
    }

    private fun applyRangeSwizzledBranchless(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val lut = brickData
        val baseR = cellBaseR
        val baseG = cellBaseG
        val baseB = cellBaseB
        val packedOff = BRICK_PACKED_OFF
        val maxC = maxCell
        val sc = scaleF

        for (i in start until end) {
            val rc = max(0f, min(1f, srcR[i])) * sc
            val gc = max(0f, min(1f, srcG[i])) * sc
            val bc = max(0f, min(1f, srcB[i])) * sc

            val r0 = min(rc.toInt(), maxC)
            val g0 = min(gc.toInt(), maxC)
            val b0 = min(bc.toInt(), maxC)

            val fr = rc - r0
            val fg = gc - g0
            val fb = bc - b0

            val mask = ((java.lang.Float.floatToRawIntBits(fr - fg) ushr 31) shl 2) or
                ((java.lang.Float.floatToRawIntBits(fg - fb) ushr 31) shl 1) or
                (java.lang.Float.floatToRawIntBits(fr - fb) ushr 31)

            val mxRG = max(fr, fg)
            val mnRG = min(fr, fg)
            val fMax = max(mxRG, fb)
            val fMin = min(mnRG, fb)
            val fMid = fr + fg + fb - fMax - fMin

            val w0 = 1.0f - fMax
            val w1 = fMax - fMid
            val w2 = fMid - fMin
            val w3 = fMin

            val packed = packedOff[mask]
            val i0 = baseR[r0] + baseG[g0] + baseB[b0]
            val i1 = i0 + (packed and 0xFFFF)
            val i2 = i0 + (packed ushr 16)
            val i3 = i0 + BRICK_STRIDE_111

            dstR[i] = lut[i0] * w0 + lut[i1] * w1 + lut[i2] * w2 + lut[i3] * w3
            dstG[i] = lut[i0 + 1] * w0 + lut[i1 + 1] * w1 + lut[i2 + 1] * w2 + lut[i3 + 1] * w3
            dstB[i] = lut[i0 + 2] * w0 + lut[i1 + 2] * w1 + lut[i2 + 2] * w2 + lut[i3 + 2] * w3
        }
    }

    /**
     * Ablation variant: branchless 3-bit-mask tetrahedral interpolation on FLAT (unswizzled)
     * `N^3` storage, to isolate cache-swizzle gains from branch-elimination gains.
     */
    internal fun applyPlanarRgbFlatBranchless(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        pixelCount: Int,
        threads: Int = 1,
    ) {
        val effThreads = if (threads > 1 && pixelCount >= PARALLEL_PIXEL_THRESHOLD) threads else 1
        RecursiveIirGaussian.parallelStripes(pixelCount, effThreads, minChunk = 8192) { start, end ->
            applyRangeFlatBranchless(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
        }
    }

    private fun applyRangeFlatBranchless(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val lut = requireNotNull(flatData) { "Flat LUT copy not retained; build with retainFlatForBenchmark = true" }
        val n = gridSize
        val maxC = maxCell
        val sc = scaleF
        val packedOff = flatPackedOff
        val s111 = flatStride111

        for (i in start until end) {
            val rc = max(0f, min(1f, srcR[i])) * sc
            val gc = max(0f, min(1f, srcG[i])) * sc
            val bc = max(0f, min(1f, srcB[i])) * sc

            val r0 = min(rc.toInt(), maxC)
            val g0 = min(gc.toInt(), maxC)
            val b0 = min(bc.toInt(), maxC)

            val fr = rc - r0
            val fg = gc - g0
            val fb = bc - b0

            val mask = ((java.lang.Float.floatToRawIntBits(fr - fg) ushr 31) shl 2) or
                ((java.lang.Float.floatToRawIntBits(fg - fb) ushr 31) shl 1) or
                (java.lang.Float.floatToRawIntBits(fr - fb) ushr 31)

            val mxRG = max(fr, fg)
            val mnRG = min(fr, fg)
            val fMax = max(mxRG, fb)
            val fMin = min(mnRG, fb)
            val fMid = fr + fg + fb - fMax - fMin

            val w0 = 1.0f - fMax
            val w1 = fMax - fMid
            val w2 = fMid - fMin
            val w3 = fMin

            val packed = packedOff[mask]
            val i0 = ((b0 * n + g0) * n + r0) * 3
            val i1 = i0 + (packed and 0xFFFF)
            val i2 = i0 + (packed ushr 16)
            val i3 = i0 + s111

            dstR[i] = lut[i0] * w0 + lut[i1] * w1 + lut[i2] * w2 + lut[i3] * w3
            dstG[i] = lut[i0 + 1] * w0 + lut[i1 + 1] * w1 + lut[i2 + 1] * w2 + lut[i3 + 1] * w3
            dstB[i] = lut[i0 + 2] * w0 + lut[i1 + 2] * w1 + lut[i2 + 2] * w2 + lut[i3 + 2] * w3
        }
    }

    /**
     * Baseline 1: Standard 8-corner trilinear 3D LUT interpolation on flat `N^3` storage
     * (mirrors `FilmSim3dLut.sampleTrilinear` / `FilmSim3dLut16.sampleTrilinear`).
     */
    internal fun applyPlanarRgbBaselineTrilinear(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        pixelCount: Int,
        threads: Int = 1,
    ) {
        val effThreads = if (threads > 1 && pixelCount >= PARALLEL_PIXEL_THRESHOLD) threads else 1
        RecursiveIirGaussian.parallelStripes(pixelCount, effThreads, minChunk = 8192) { start, end ->
            applyRangeTrilinear(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
        }
    }

    private fun applyRangeTrilinear(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val lut = requireNotNull(flatData) { "Flat LUT copy not retained; build with retainFlatForBenchmark = true" }
        val n = gridSize
        val maxC = maxCell
        val sc = scaleF
        val sG = flatStrideG
        val sB = flatStrideB
        val tmp = FloatArray(3)

        for (i in start until end) {
            val rc = max(0f, min(1f, srcR[i])) * sc
            val gc = max(0f, min(1f, srcG[i])) * sc
            val bc = max(0f, min(1f, srcB[i])) * sc

            val r0 = min(rc.toInt(), maxC)
            val g0 = min(gc.toInt(), maxC)
            val b0 = min(bc.toInt(), maxC)

            val fr = rc - r0
            val fg = gc - g0
            val fb = bc - b0

            val c000 = ((b0 * n + g0) * n + r0) * 3
            val c100 = c000 + 3
            val c010 = c000 + sG
            val c110 = c010 + 3
            val c001 = c000 + sB
            val c101 = c001 + 3
            val c011 = c001 + sG
            val c111 = c011 + 3

            val omr = 1f - fr
            val omg = 1f - fg
            val omb = 1f - fb

            val w000 = omr * omg * omb
            val w100 = fr * omg * omb
            val w010 = omr * fg * omb
            val w110 = fr * fg * omb
            val w001 = omr * omg * fb
            val w101 = fr * omg * fb
            val w011 = omr * fg * fb
            val w111 = fr * fg * fb

            for (ch in 0..2) {
                tmp[ch] = lut[c000 + ch] * w000 +
                    lut[c100 + ch] * w100 +
                    lut[c010 + ch] * w010 +
                    lut[c110 + ch] * w110 +
                    lut[c001 + ch] * w001 +
                    lut[c101 + ch] * w101 +
                    lut[c011 + ch] * w011 +
                    lut[c111 + ch] * w111
            }
            dstR[i] = tmp[0]
            dstG[i] = tmp[1]
            dstB[i] = tmp[2]
        }
    }

    /**
     * Baseline 2: Exact `FilmSim3dLut.sampleTetrahedral`-style branched 6-way tetrahedral
     * interpolation on flat `N^3` storage (including per-channel inner branch, matching live code).
     */
    internal fun applyPlanarRgbBaselineFilmSimTetrahedral(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        pixelCount: Int,
        threads: Int = 1,
    ) {
        val effThreads = if (threads > 1 && pixelCount >= PARALLEL_PIXEL_THRESHOLD) threads else 1
        RecursiveIirGaussian.parallelStripes(pixelCount, effThreads, minChunk = 8192) { start, end ->
            applyRangeFilmSimTetrahedral(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
        }
    }

    private fun applyRangeFilmSimTetrahedral(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val lut = requireNotNull(flatData) { "Flat LUT copy not retained; build with retainFlatForBenchmark = true" }
        val n = gridSize
        val maxC = maxCell
        val sc = scaleF
        val sG = flatStrideG
        val sB = flatStrideB
        val tmp = FloatArray(3)

        for (i in start until end) {
            val rc = max(0f, min(1f, srcR[i])) * sc
            val gc = max(0f, min(1f, srcG[i])) * sc
            val bc = max(0f, min(1f, srcB[i])) * sc

            val r0 = min(rc.toInt(), maxC)
            val g0 = min(gc.toInt(), maxC)
            val b0 = min(bc.toInt(), maxC)

            val fr = rc - r0
            val fg = gc - g0
            val fb = bc - b0

            val c000 = ((b0 * n + g0) * n + r0) * 3
            val c100 = c000 + 3
            val c010 = c000 + sG
            val c110 = c010 + 3
            val c001 = c000 + sB
            val c101 = c001 + 3
            val c011 = c001 + sG
            val c111 = c011 + 3

            for (ch in 0..2) {
                val v000 = lut[c000 + ch]
                val v111 = lut[c111 + ch]
                tmp[ch] = if (fr >= fg) {
                    when {
                        fg >= fb -> v000 + fr * (lut[c100 + ch] - v000) +
                            fg * (lut[c110 + ch] - lut[c100 + ch]) +
                            fb * (v111 - lut[c110 + ch])
                        fr >= fb -> v000 + fr * (lut[c100 + ch] - v000) +
                            fb * (lut[c101 + ch] - lut[c100 + ch]) +
                            fg * (v111 - lut[c101 + ch])
                        else -> v000 + fb * (lut[c001 + ch] - v000) +
                            fr * (lut[c101 + ch] - lut[c001 + ch]) +
                            fg * (v111 - lut[c101 + ch])
                    }
                } else {
                    when {
                        fb > fg -> v000 + fb * (lut[c001 + ch] - v000) +
                            fg * (lut[c011 + ch] - lut[c001 + ch]) +
                            fr * (v111 - lut[c011 + ch])
                        fb > fr -> v000 + fg * (lut[c010 + ch] - v000) +
                            fb * (lut[c011 + ch] - lut[c010 + ch]) +
                            fr * (v111 - lut[c011 + ch])
                        else -> v000 + fg * (lut[c010 + ch] - v000) +
                            fr * (lut[c110 + ch] - lut[c010 + ch]) +
                            fb * (v111 - lut[c110 + ch])
                    }
                }
            }
            dstR[i] = tmp[0]
            dstG[i] = tmp[1]
            dstB[i] = tmp[2]
        }
    }

    /**
     * Baseline 3 (strong hoisted baseline): Branched 6-way tetrahedral interpolation on flat `N^3`
     * storage with the simplex branch hoisted OUTSIDE the 3 RGB channels (no `tmp` array).
     */
    internal fun applyPlanarRgbBaselineHoistedBranchedTetrahedral(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        pixelCount: Int,
        threads: Int = 1,
    ) {
        val effThreads = if (threads > 1 && pixelCount >= PARALLEL_PIXEL_THRESHOLD) threads else 1
        RecursiveIirGaussian.parallelStripes(pixelCount, effThreads, minChunk = 8192) { start, end ->
            applyRangeHoistedBranchedTetrahedral(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
        }
    }

    private fun applyRangeHoistedBranchedTetrahedral(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val lut = requireNotNull(flatData) { "Flat LUT copy not retained; build with retainFlatForBenchmark = true" }
        val n = gridSize
        val maxC = maxCell
        val sc = scaleF
        val sG = flatStrideG
        val sB = flatStrideB
        val s111 = flatStride111

        for (i in start until end) {
            val rc = max(0f, min(1f, srcR[i])) * sc
            val gc = max(0f, min(1f, srcG[i])) * sc
            val bc = max(0f, min(1f, srcB[i])) * sc

            val r0 = min(rc.toInt(), maxC)
            val g0 = min(gc.toInt(), maxC)
            val b0 = min(bc.toInt(), maxC)

            val fr = rc - r0
            val fg = gc - g0
            val fb = bc - b0

            val c000 = ((b0 * n + g0) * n + r0) * 3
            val c111 = c000 + s111
            val c1: Int
            val c2: Int
            val w0: Float
            val w1: Float
            val w2: Float
            val w3: Float

            if (fr >= fg) {
                if (fg >= fb) {
                    c1 = c000 + 3; c2 = c000 + 3 + sG
                    w0 = 1f - fr; w1 = fr - fg; w2 = fg - fb; w3 = fb
                } else if (fr >= fb) {
                    c1 = c000 + 3; c2 = c000 + 3 + sB
                    w0 = 1f - fr; w1 = fr - fb; w2 = fb - fg; w3 = fg
                } else {
                    c1 = c000 + sB; c2 = c000 + 3 + sB
                    w0 = 1f - fb; w1 = fb - fr; w2 = fr - fg; w3 = fg
                }
            } else {
                if (fb > fg) {
                    c1 = c000 + sB; c2 = c000 + sG + sB
                    w0 = 1f - fb; w1 = fb - fg; w2 = fg - fr; w3 = fr
                } else if (fb > fr) {
                    c1 = c000 + sG; c2 = c000 + sG + sB
                    w0 = 1f - fg; w1 = fg - fb; w2 = fb - fr; w3 = fr
                } else {
                    c1 = c000 + sG; c2 = c000 + 3 + sG
                    w0 = 1f - fg; w1 = fg - fr; w2 = fr - fb; w3 = fb
                }
            }

            dstR[i] = lut[c000] * w0 + lut[c1] * w1 + lut[c2] * w2 + lut[c111] * w3
            dstG[i] = lut[c000 + 1] * w0 + lut[c1 + 1] * w1 + lut[c2 + 1] * w2 + lut[c111 + 1] * w3
            dstB[i] = lut[c000 + 2] * w0 + lut[c1 + 2] * w1 + lut[c2 + 2] * w2 + lut[c111 + 2] * w3
        }
    }

    companion object {
        const val STANDARD_GRID_SIZE = 33
        const val HARDWARE_GRID_SIZE = 16

        private const val BRICK_CELLS = 4
        private const val BRICK_NODES = BRICK_CELLS + 1 // 5 nodes per axis (4 cells + 1 halo)
        private const val BRICK_NODE_COUNT = BRICK_NODES * BRICK_NODES * BRICK_NODES // 125
        private const val BRICK_FLOATS = BRICK_NODE_COUNT * 3 // 375 floats (1.5 KiB -> 768 KiB total for 33^3)

        private const val BRICK_STRIDE_R = 3
        private const val BRICK_STRIDE_G = BRICK_NODES * 3 // 15
        private const val BRICK_STRIDE_B = BRICK_NODES * BRICK_NODES * 3 // 75
        private const val BRICK_STRIDE_111 = BRICK_STRIDE_R + BRICK_STRIDE_G + BRICK_STRIDE_B // 93

        private val BRICK_PACKED_OFF = buildPackedOffTable(BRICK_STRIDE_R, BRICK_STRIDE_G, BRICK_STRIDE_B)

        private const val PARALLEL_PIXEL_THRESHOLD = 32_768

        /**
         * Packs `(off1, off2)` into a single 32-bit int (`low16 = off1`, `high16 = off2`) indexed
         * by `mask = (fr < fg) << 2 | (fg < fb) << 1 | (fr < fb)`.
         */
        private fun buildPackedOffTable(sR: Int, sG: Int, sB: Int): IntArray {
            fun pack(o1: Int, o2: Int): Int = (o1 and 0xFFFF) or (o2 shl 16)
            return intArrayOf(
                pack(sR, sR + sG), // 000: T1 (fr >= fg >= fb)
                pack(sR, sR + sG), // 001: impossible
                pack(sR, sR + sB), // 010: T2 (fr >= fb >  fg)
                pack(sB, sR + sB), // 011: T3 (fb >  fr >= fg)
                pack(sG, sR + sG), // 100: T6 (fg >  fr >= fb)
                pack(sG, sG + sB), // 101: T5 (fg >= fb >  fr)
                pack(sB, sG + sB), // 110: impossible
                pack(sB, sG + sB), // 111: T4 (fb >  fg >  fr)
            )
        }

        /**
         * Builds a [BranchlessTetrahedralLut3d] from a flat `gridSize^3 * 3` float RGB array
         * indexed as `((b * gridSize + g) * gridSize + r) * 3` (matching `FilmSim3dLut` and
         * `FilmSim3dLut16` layout).
         */
        fun fromFlatRgb(
            gridSize: Int,
            flatRgb: FloatArray,
            retainFlatForBenchmark: Boolean = false,
        ): BranchlessTetrahedralLut3d {
            require(gridSize >= 2) { "gridSize must be >= 2, got $gridSize" }
            val expectedFloats = gridSize * gridSize * gridSize * 3
            require(flatRgb.size == expectedFloats) {
                "Expected $expectedFloats floats for ${gridSize}^3 LUT, got ${flatRgb.size}"
            }

            val cellCount = gridSize - 1
            val bricksPerAxis = (cellCount + BRICK_CELLS - 1) / BRICK_CELLS
            val totalBricks = bricksPerAxis * bricksPerAxis * bricksPerAxis
            val brickData = FloatArray(totalBricks * BRICK_FLOATS)
            val maxNode = gridSize - 1

            for (bb in 0 until bricksPerAxis) {
                for (bg in 0 until bricksPerAxis) {
                    for (br in 0 until bricksPerAxis) {
                        val brickBase = ((bb * bricksPerAxis + bg) * bricksPerAxis + br) * BRICK_FLOATS
                        for (lb in 0 until BRICK_NODES) {
                            val bNode = min(bb * BRICK_CELLS + lb, maxNode)
                            for (lg in 0 until BRICK_NODES) {
                                val gNode = min(bg * BRICK_CELLS + lg, maxNode)
                                for (lr in 0 until BRICK_NODES) {
                                    val rNode = min(br * BRICK_CELLS + lr, maxNode)
                                    val srcIdx = ((bNode * gridSize + gNode) * gridSize + rNode) * 3
                                    val dstIdx = brickBase + lb * BRICK_STRIDE_B + lg * BRICK_STRIDE_G + lr * BRICK_STRIDE_R
                                    brickData[dstIdx] = flatRgb[srcIdx]
                                    brickData[dstIdx + 1] = flatRgb[srcIdx + 1]
                                    brickData[dstIdx + 2] = flatRgb[srcIdx + 2]
                                }
                            }
                        }
                    }
                }
            }

            val brickStrideG = bricksPerAxis * BRICK_FLOATS
            val brickStrideB = bricksPerAxis * bricksPerAxis * BRICK_FLOATS
            val cellBaseR = IntArray(cellCount) { r0 ->
                (r0 / BRICK_CELLS) * BRICK_FLOATS + (r0 % BRICK_CELLS) * BRICK_STRIDE_R
            }
            val cellBaseG = IntArray(cellCount) { g0 ->
                (g0 / BRICK_CELLS) * brickStrideG + (g0 % BRICK_CELLS) * BRICK_STRIDE_G
            }
            val cellBaseB = IntArray(cellCount) { b0 ->
                (b0 / BRICK_CELLS) * brickStrideB + (b0 % BRICK_CELLS) * BRICK_STRIDE_B
            }

            return BranchlessTetrahedralLut3d(
                gridSize = gridSize,
                brickData = brickData,
                cellBaseR = cellBaseR,
                cellBaseG = cellBaseG,
                cellBaseB = cellBaseB,
                flatData = if (retainFlatForBenchmark) flatRgb.copyOf() else null,
            )
        }

        /**
         * Creates a realistic synthetic nonlinear film-simulation 3D LUT (S-curve tone + chroma
         * twist + highlight rolloff) for verification and A/B benchmarking.
         */
        fun syntheticFilmSimLut(
            gridSize: Int = STANDARD_GRID_SIZE,
            retainFlatForBenchmark: Boolean = false,
        ): BranchlessTetrahedralLut3d {
            val flat = FloatArray(gridSize * gridSize * gridSize * 3)
            val invMax = 1.0 / (gridSize - 1).toDouble()
            for (b in 0 until gridSize) {
                val bf = b * invMax
                for (g in 0 until gridSize) {
                    val gf = g * invMax
                    for (r in 0 until gridSize) {
                        val rf = r * invMax
                        val lum = 0.2126 * rf + 0.7152 * gf + 0.0722 * bf
                        val sat = 1.18
                        var ro = lum + (rf - lum) * sat + 0.04 * rf * (1.0 - bf)
                        var go = lum + (gf - lum) * sat - 0.02 * bf * (1.0 - rf)
                        var bo = lum + (bf - lum) * sat + 0.03 * (1.0 - rf) * bf
                        ro = smoothSCurve(ro.coerceIn(0.0, 1.0))
                        go = smoothSCurve(go.coerceIn(0.0, 1.0))
                        bo = smoothSCurve(bo.coerceIn(0.0, 1.0))
                        val idx = ((b * gridSize + g) * gridSize + r) * 3
                        flat[idx] = ro.toFloat()
                        flat[idx + 1] = go.toFloat()
                        flat[idx + 2] = bo.toFloat()
                    }
                }
            }
            return fromFlatRgb(gridSize, flat, retainFlatForBenchmark = retainFlatForBenchmark)
        }

        private fun smoothSCurve(x: Double): Double =
            (0.75 * x + 0.25 * (x * x * (3.0 - 2.0 * x))).coerceIn(0.0, 1.0)
    }
}
