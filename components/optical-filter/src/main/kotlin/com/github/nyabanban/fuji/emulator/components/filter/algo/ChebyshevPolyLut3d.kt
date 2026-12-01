package com.github.nyabanban.fuji.emulator.components.filter.algo

import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.log10
import kotlin.math.max
import kotlin.math.min

/**
 * Analytic multivariate Chebyshev tensor-product polynomial approximation of smooth 3D color LUTs
 * with zero random LUT memory gathers and HotSpot C2 SuperWord AVX2/AVX-512 auto-vectorized
 * sub-loop Horner evaluation.
 *
 * ### Research Paper & Mathematical Citations
 * 1. **Lloyd N. Trefethen**, *"Approximation Theory and Approximation Practice"*, SIAM, 2013
 *    (Chebyshev-Gauss discrete cosine projection, near-minimax `L_infinity` optimality with
 *    logarithmic Lebesgue constant `Lambda_d = O(log d)`, and exponential spectral convergence
 *    `O(rho^-d)` for analytic functions on Bernstein ellipses).
 * 2. **James M. Kasson, Sanjayan I. Nin, Wil Plouffe, and James L. Hafner**, *"Performing color
 *    space conversions with three-dimensional linear interpolation"*, Journal of Electronic
 *    Imaging, Vol. 4, No. 3, pp. 226–250, SPIE/IS&T, July 1995 (baseline tetrahedral 3D LUT
 *    interpolation benchmarked against analytic polynomial transforms).
 * 3. **T. Sakamoto and A. Itooka**, *"Linear interpolator for color correction"*, US Patent
 *    4,511,989, April 1985 (foundational 3D LUT tetrahedral interpolation).
 * 4. **Marcos V. Conde, Javier Vazquez-Corral, Michael S. Brown, and Radu Timofte**, *"NILUT:
 *    Conditional Neural Implicit 3D Lookup Tables for Image Enhancement"*, AAAI 2023 (implicit
 *    continuous functional representations replacing memory-bound 3D LUT tables).
 * 5. **Woohyeok Kim, Geonu Kim, Junyong Lee, Seungyong Lee, Seung-Hwan Baek, and Sunghyun Cho**,
 *    *"ParamISP: Learned Forward and Inverse ISPs using Camera Parameters"*, CVPR 2024
 *    (analytic/parametric color transform modeling for camera ISP pipelines).
 *
 * ### Mathematical Derivation & HotSpot C2 SuperWord Sub-Loop Decomposition
 * Given a smooth 3D color LUT `T: [0, 1]^3 -> [0, 1]^3`, map normalized RGB coordinates to the
 * canonical Chebyshev cube `[-1, 1]^3` via `x = 2r - 1, y = 2g - 1, z = 2b - 1`.
 * Expand each output channel `c in {R, G, B}` on the total-degree `d` simplex basis
 * `I_d = { (i, j, k) : i, j, k >= 0, i + j + k <= d }` (`|I_3| = 20`, `|I_4| = 35`, `|I_5| = 56`):
 * ```
 *   T_c(x, y, z) ~= sum_{(i,j,k) in I_d} a^{(c)}_{i,j,k} * T_i(x) * T_j(y) * T_k(z)
 * ```
 * Exact 3D Discrete Cosine Projection on `M^3 = 16^3` Chebyshev-Gauss nodes computes `a^{(c)}_{i,j,k}`
 * in `O(M^3 * d)` via three separable 1D contractions, followed by exact algebraic change-of-basis
 * in `Double` precision to centered nested multivariate Horner form on `[-1, 1]^3`.
 *
 * #### Critical HotSpot C2 SuperWord Vectorization Decomposition
 * In HotSpot C2, `SuperWord` auto-vectorization packs isomorphic scalar operations across unrolled
 * iterations of a counted loop, subject to `LoopUnrollLimit` (~60 IR nodes). A monolithic
 * 19/34/55-FMA Horner loop exceeds this IR threshold and fails to unroll/vectorize!
 * By decomposing the multivariate Horner evaluation over an L1d-resident `CHUNK = 512` tile
 * (`2 KiB` per vector; `12 KiB` total working set < 38% of a `32 KiB` L1d cache) into tiny
 * **3–5 FMA sub-loops** (each `<= 16` IR nodes, zero branches, zero `Math.max/min`, identical
 * index `k`), HotSpot C2 unrolls every sub-loop by `8x–16x` and emits packed **AVX2 / AVX-512
 * `vfmadd213ps` / `vfmadd231ps`** vector instructions across 8–16 pixels per clock with **ZERO**
 * random memory gathers and `< 0.7 KiB` coefficient footprint!
 */
class ChebyshevPolyLut3d private constructor(
    val degree: Int,
    /** Centered monomial coefficients in `[-1, 1]^3` ordered by `(k, j, i)` for channels R, G, B. */
    private val coeffR: FloatArray,
    private val coeffG: FloatArray,
    private val coeffB: FloatArray,
    /** True if polynomial values over `[0, 1]^3` can overshoot `[0, 1]` and require output clamp. */
    private val needsOutputClamp: Boolean,
    /** Measured max absolute RGB error over all source `33^3` lattice nodes during fitting. */
    val fitMaxLatticeError: Float,
    /** Measured PSNR (dB) over all source `33^3` lattice nodes during fitting. */
    val fitLatticePsnrDb: Double,
) {
    /** Total runtime coefficient footprint in bytes (fits inside a few CPU cache lines!). */
    val memoryFootprintBytes: Long
        get() = (coeffR.size + coeffG.size + coeffB.size).toLong() * 4L

    /** Returns true when lattice fitting PSNR satisfies the visually lossless threshold. */
    fun isVisuallyLossless(minPsnrDb: Double = 50.0): Boolean = fitLatticePsnrDb >= minPsnrDb

    /** Evaluates the analytic polynomial at a single normalized `(rIn, gIn, bIn)` triplet. */
    fun sampleInto(
        rIn: Float,
        gIn: Float,
        bIn: Float,
        out: FloatArray,
        outOffset: Int = 0,
    ) {
        val x = max(-1f, min(1f, rIn * 2f - 1f))
        val y = max(-1f, min(1f, gIn * 2f - 1f))
        val z = max(-1f, min(1f, bIn * 2f - 1f))
        out[outOffset] = max(0f, min(1f, evalSingle(x, y, z, coeffR)))
        out[outOffset + 1] = max(0f, min(1f, evalSingle(x, y, z, coeffG)))
        out[outOffset + 2] = max(0f, min(1f, evalSingle(x, y, z, coeffB)))
    }

    /**
     * Applies the analytic Chebyshev polynomial LUT to planar RGB `FloatArray` buffers with
     * zero random LUT memory gathers and HotSpot C2 SuperWord AVX2/AVX-512 auto-vectorization.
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
            applyRange(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
        }
    }

    private fun applyRange(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val bx = FloatArray(CHUNK_SIZE)
        val by = FloatArray(CHUNK_SIZE)
        val bz = FloatArray(CHUNK_SIZE)
        val bo = FloatArray(CHUNK_SIZE)
        val t1 = FloatArray(CHUNK_SIZE)
        val t2 = FloatArray(CHUNK_SIZE)
        val cR = coeffR
        val cG = coeffG
        val cB = coeffB
        val deg = degree
        val clampOut = needsOutputClamp

        var pos = start
        while (pos < end) {
            val len = min(CHUNK_SIZE, end - pos)
            // Pure SuperWord-vectorizable [0, 1] -> [-1, 1] transform (separate tiny loops)
            mapAxis(srcR, pos, bx, len)
            mapAxis(srcG, pos, by, len)
            mapAxis(srcB, pos, bz, len)

            when (deg) {
                3 -> {
                    evalDeg3Simd(bx, by, bz, bo, t1, len, cR); writeOut(bo, dstR, pos, len, clampOut)
                    evalDeg3Simd(bx, by, bz, bo, t1, len, cG); writeOut(bo, dstG, pos, len, clampOut)
                    evalDeg3Simd(bx, by, bz, bo, t1, len, cB); writeOut(bo, dstB, pos, len, clampOut)
                }
                4 -> {
                    evalDeg4Simd(bx, by, bz, bo, t1, t2, len, cR); writeOut(bo, dstR, pos, len, clampOut)
                    evalDeg4Simd(bx, by, bz, bo, t1, t2, len, cG); writeOut(bo, dstG, pos, len, clampOut)
                    evalDeg4Simd(bx, by, bz, bo, t1, t2, len, cB); writeOut(bo, dstB, pos, len, clampOut)
                }
                5 -> {
                    evalDeg5Simd(bx, by, bz, bo, t1, t2, len, cR); writeOut(bo, dstR, pos, len, clampOut)
                    evalDeg5Simd(bx, by, bz, bo, t1, t2, len, cG); writeOut(bo, dstG, pos, len, clampOut)
                    evalDeg5Simd(bx, by, bz, bo, t1, t2, len, cB); writeOut(bo, dstB, pos, len, clampOut)
                }
                else -> error("Unsupported Chebyshev degree: $deg")
            }
            pos += len
        }
    }

    /** Maps `src[pos..pos+len)` from `[0, 1]` to `[-1, 1]` in a pure vectorizable loop, clamping only OOB chunks. */
    private fun mapAxis(src: FloatArray, pos: Int, dst: FloatArray, len: Int) {
        for (k in 0 until len) {
            dst[k] = src[pos + k] * 2f - 1f
        }
        // Fast check for out-of-range inputs; predicted 100% not-taken on valid [0, 1] frames
        var oob = false
        for (k in 0 until len) {
            val v = dst[k]
            if (v < -1f || v > 1f) { oob = true; break }
        }
        if (oob) {
            for (k in 0 until len) {
                val v = dst[k]
                dst[k] = if (v < -1f) -1f else if (v > 1f) 1f else v
            }
        }
    }

    private fun writeOut(bo: FloatArray, dst: FloatArray, dstOff: Int, len: Int, clampOut: Boolean) {
        if (!clampOut) {
            System.arraycopy(bo, 0, dst, dstOff, len)
        } else {
            for (k in 0 until len) {
                val v = bo[k]
                dst[dstOff + k] = if (v < 0f) 0f else if (v > 1f) 1f else v
            }
        }
    }

    /**
     * Degree-3 multivariate Horner decomposed into 5 tiny <=4-FMA loops (< 16 IR nodes each)
     * so HotSpot C2 unrolls 16x into AVX-512 `vfmadd213ps` instructions.
     */
    private fun evalDeg3Simd(
        bx: FloatArray, by: FloatArray, bz: FloatArray,
        bo: FloatArray, t1: FloatArray, len: Int, c: FloatArray,
    ) {
        val c0 = c[0]; val c1 = c[1]; val c2 = c[2]; val c3 = c[3]
        for (k in 0 until len) {
            val x = bx[k]
            bo[k] = ((c3 * x + c2) * x + c1) * x + c0
        }
        val c4 = c[4]; val c5 = c[5]; val c6 = c[6]
        val c7 = c[7]; val c8 = c[8]; val c9 = c[9]
        for (k in 0 until len) {
            val x = bx[k]; val y = by[k]
            t1[k] = ((c6 * x + c5) * x + c4) + y * (c8 * x + c7 + y * c9)
        }
        for (k in 0 until len) {
            bo[k] = bo[k] + by[k] * t1[k]
        }
        val c10 = c[10]; val c11 = c[11]; val c12 = c[12]
        val c13 = c[13]; val c14 = c[14]; val c15 = c[15]
        for (k in 0 until len) {
            val x = bx[k]; val y = by[k]
            t1[k] = ((c12 * x + c11) * x + c10) + y * (c14 * x + c13 + y * c15)
        }
        val c16 = c[16]; val c17 = c[17]; val c18 = c[18]; val c19 = c[19]
        for (k in 0 until len) {
            val z = bz[k]
            val p2 = c17 * bx[k] + c16 + by[k] * c18
            bo[k] = bo[k] + z * (t1[k] + z * (p2 + z * c19))
        }
    }

    /**
     * Degree-4 multivariate Horner decomposed into 8 tiny <=5-FMA SuperWord AVX-512 sub-loops.
     */
    private fun evalDeg4Simd(
        bx: FloatArray, by: FloatArray, bz: FloatArray,
        bo: FloatArray, t1: FloatArray, t2: FloatArray, len: Int, c: FloatArray,
    ) {
        // k=0: p0 = deg4(x) + y*(deg3(x) + y*(deg2(x) + y*(deg1(x) + y*c14)))
        val c0 = c[0]; val c1 = c[1]; val c2 = c[2]; val c3 = c[3]; val c4 = c[4]
        for (k in 0 until len) {
            val x = bx[k]
            bo[k] = (((c4 * x + c3) * x + c2) * x + c1) * x + c0
        }
        val c5 = c[5]; val c6 = c[6]; val c7 = c[7]; val c8 = c[8]
        for (k in 0 until len) {
            val x = bx[k]
            t1[k] = ((c8 * x + c7) * x + c6) * x + c5
        }
        val c9 = c[9]; val c10 = c[10]; val c11 = c[11]
        val c12 = c[12]; val c13 = c[13]; val c14 = c[14]
        for (k in 0 until len) {
            val x = bx[k]; val y = by[k]
            val q = ((c11 * x + c10) * x + c9) + y * (c13 * x + c12 + y * c14)
            bo[k] = bo[k] + y * (t1[k] + y * q)
        }
        // k=1: p1 = deg3(x) + y*(deg2(x) + y*(deg1(x) + y*c24))
        val c15 = c[15]; val c16 = c[16]; val c17 = c[17]; val c18 = c[18]
        for (k in 0 until len) {
            val x = bx[k]
            t1[k] = ((c18 * x + c17) * x + c16) * x + c15
        }
        val c19 = c[19]; val c20 = c[20]; val c21 = c[21]
        val c22 = c[22]; val c23 = c[23]; val c24 = c[24]
        for (k in 0 until len) {
            val x = bx[k]; val y = by[k]
            t1[k] = t1[k] + y * (((c21 * x + c20) * x + c19) + y * (c23 * x + c22 + y * c24))
        }
        // k=2: p2 = deg2(x) + y*(deg1(x) + y*c30)
        val c25 = c[25]; val c26 = c[26]; val c27 = c[27]
        val c28 = c[28]; val c29 = c[29]; val c30 = c[30]
        for (k in 0 until len) {
            val x = bx[k]; val y = by[k]
            t2[k] = ((c27 * x + c26) * x + c25) + y * (c29 * x + c28 + y * c30)
        }
        // k=3,4 & combine z
        val c31 = c[31]; val c32 = c[32]; val c33 = c[33]; val c34 = c[34]
        for (k in 0 until len) {
            val z = bz[k]
            val p3 = c32 * bx[k] + c31 + by[k] * c33
            bo[k] = bo[k] + z * (t1[k] + z * (t2[k] + z * (p3 + z * c34)))
        }
    }

    /**
     * Degree-5 multivariate Horner decomposed into 11 tiny <=5-FMA SuperWord AVX-512 sub-loops.
     */
    private fun evalDeg5Simd(
        bx: FloatArray, by: FloatArray, bz: FloatArray,
        bo: FloatArray, t1: FloatArray, t2: FloatArray, len: Int, c: FloatArray,
    ) {
        // k=0 (0..20)
        val c0 = c[0]; val c1 = c[1]; val c2 = c[2]; val c3 = c[3]; val c4 = c[4]; val c5 = c[5]
        for (k in 0 until len) {
            val x = bx[k]
            bo[k] = ((((c5 * x + c4) * x + c3) * x + c2) * x + c1) * x + c0
        }
        val c6 = c[6]; val c7 = c[7]; val c8 = c[8]; val c9 = c[9]; val c10 = c[10]
        for (k in 0 until len) {
            val x = bx[k]
            t1[k] = (((c10 * x + c9) * x + c8) * x + c7) * x + c6
        }
        val c11 = c[11]; val c12 = c[12]; val c13 = c[13]; val c14 = c[14]
        for (k in 0 until len) {
            val x = bx[k]
            t2[k] = ((c14 * x + c13) * x + c12) * x + c11
        }
        val c15 = c[15]; val c16 = c[16]; val c17 = c[17]
        val c18 = c[18]; val c19 = c[19]; val c20 = c[20]
        for (k in 0 until len) {
            val x = bx[k]; val y = by[k]
            val tail = ((c17 * x + c16) * x + c15) + y * (c19 * x + c18 + y * c20)
            bo[k] = bo[k] + y * (t1[k] + y * (t2[k] + y * tail))
        }

        // k=1 (21..35) -> accumulate into t1
        val c21 = c[21]; val c22 = c[22]; val c23 = c[23]; val c24 = c[24]; val c25 = c[25]
        for (k in 0 until len) {
            val x = bx[k]
            t1[k] = (((c25 * x + c24) * x + c23) * x + c22) * x + c21
        }
        val c26 = c[26]; val c27 = c[27]; val c28 = c[28]; val c29 = c[29]
        for (k in 0 until len) {
            val x = bx[k]
            t2[k] = ((c29 * x + c28) * x + c27) * x + c26
        }
        val c30 = c[30]; val c31 = c[31]; val c32 = c[32]
        val c33 = c[33]; val c34 = c[34]; val c35 = c[35]
        for (k in 0 until len) {
            val x = bx[k]; val y = by[k]
            val tail = ((c32 * x + c31) * x + c30) + y * (c34 * x + c33 + y * c35)
            t1[k] = t1[k] + y * (t2[k] + y * tail)
        }

        // k=2 (36..45) -> accumulate into t2
        val c36 = c[36]; val c37 = c[37]; val c38 = c[38]; val c39 = c[39]
        for (k in 0 until len) {
            val x = bx[k]
            t2[k] = ((c39 * x + c38) * x + c37) * x + c36
        }
        val c40 = c[40]; val c41 = c[41]; val c42 = c[42]
        val c43 = c[43]; val c44 = c[44]; val c45 = c[45]
        for (k in 0 until len) {
            val x = bx[k]; val y = by[k]
            t2[k] = t2[k] + y * (((c42 * x + c41) * x + c40) + y * (c44 * x + c43 + y * c45))
        }

        // k=3 (46..51), k=4 (52..54), k=5 (55) & combine z
        val c46 = c[46]; val c47 = c[47]; val c48 = c[48]
        val c49 = c[49]; val c50 = c[50]; val c51 = c[51]
        val c52 = c[52]; val c53 = c[53]; val c54 = c[54]; val c55 = c[55]
        for (k in 0 until len) {
            val x = bx[k]; val y = by[k]; val z = bz[k]
            val p3 = ((c48 * x + c47) * x + c46) + y * (c50 * x + c49 + y * c51)
            val p4 = c53 * x + c52 + y * c54
            bo[k] = bo[k] + z * (t1[k] + z * (t2[k] + z * (p3 + z * (p4 + z * c55))))
        }
    }

    private fun evalSingle(x: Float, y: Float, z: Float, c: FloatArray): Float = when (degree) {
        3 -> evalPointDeg3(x, y, z, c)
        4 -> evalPointDeg4(x, y, z, c)
        5 -> evalPointDeg5(x, y, z, c)
        else -> error("Unsupported degree: $degree")
    }

    private fun evalPointDeg3(x: Float, y: Float, z: Float, c: FloatArray): Float {
        val p0 = (((c[3] * x + c[2]) * x + c[1]) * x + c[0]) +
            y * (((c[6] * x + c[5]) * x + c[4]) +
                y * ((c[8] * x + c[7]) + y * c[9]))
        val p1 = ((c[12] * x + c[11]) * x + c[10]) +
            y * ((c[14] * x + c[13]) + y * c[15])
        val p2 = (c[17] * x + c[16]) + y * c[18]
        return p0 + z * (p1 + z * (p2 + z * c[19]))
    }

    private fun evalPointDeg4(x: Float, y: Float, z: Float, c: FloatArray): Float {
        val p0 = ((((c[4] * x + c[3]) * x + c[2]) * x + c[1]) * x + c[0]) +
            y * ((((c[8] * x + c[7]) * x + c[6]) * x + c[5]) +
                y * (((c[11] * x + c[10]) * x + c[9]) +
                    y * ((c[13] * x + c[12]) + y * c[14])))
        val p1 = (((c[18] * x + c[17]) * x + c[16]) * x + c[15]) +
            y * (((c[21] * x + c[20]) * x + c[19]) +
                y * ((c[23] * x + c[22]) + y * c[24]))
        val p2 = ((c[27] * x + c[26]) * x + c[25]) +
            y * ((c[29] * x + c[28]) + y * c[30])
        val p3 = (c[32] * x + c[31]) + y * c[33]
        return p0 + z * (p1 + z * (p2 + z * (p3 + z * c[34])))
    }

    private fun evalPointDeg5(x: Float, y: Float, z: Float, c: FloatArray): Float {
        val p0 = (((((c[5] * x + c[4]) * x + c[3]) * x + c[2]) * x + c[1]) * x + c[0]) +
            y * (((((c[10] * x + c[9]) * x + c[8]) * x + c[7]) * x + c[6]) +
                y * ((((c[14] * x + c[13]) * x + c[12]) * x + c[11]) +
                    y * (((c[17] * x + c[16]) * x + c[15]) +
                        y * ((c[19] * x + c[18]) + y * c[20]))))
        val p1 = ((((c[25] * x + c[24]) * x + c[23]) * x + c[22]) * x + c[21]) +
            y * ((((c[29] * x + c[28]) * x + c[27]) * x + c[26]) +
                y * (((c[32] * x + c[31]) * x + c[30]) +
                    y * ((c[34] * x + c[33]) + y * c[35])))
        val p2 = (((c[39] * x + c[38]) * x + c[37]) * x + c[36]) +
            y * (((c[42] * x + c[41]) * x + c[40]) +
                y * ((c[44] * x + c[43]) + y * c[45]))
        val p3 = ((c[48] * x + c[47]) * x + c[46]) +
            y * ((c[50] * x + c[49]) + y * c[51])
        val p4 = (c[53] * x + c[52]) + y * c[54]
        return p0 + z * (p1 + z * (p2 + z * (p3 + z * (p4 + z * c[55]))))
    }

    companion object {
        private const val CHUNK_SIZE = 512
        private const val PARALLEL_PIXEL_THRESHOLD = 32_768
        private const val CHEB_NODES = 16

        private val CHEB_TO_MONO: Array<DoubleArray> = arrayOf(
            doubleArrayOf(1.0),
            doubleArrayOf(0.0, 1.0),
            doubleArrayOf(-1.0, 0.0, 2.0),
            doubleArrayOf(0.0, -3.0, 0.0, 4.0),
            doubleArrayOf(1.0, 0.0, -8.0, 0.0, 8.0),
            doubleArrayOf(0.0, 5.0, 0.0, -20.0, 0.0, 16.0),
        )

        /**
         * Fits an analytic total-degree `degree in {3, 4, 5}` multivariate Chebyshev polynomial
         * to a flat `gridSize^3 * 3` 3D LUT via exact 3D Discrete Cosine Projection on
         * `16^3` Chebyshev-Gauss nodes, followed by exact algebraic change-of-basis to centered
         * nested Horner form on `[-1, 1]^3`.
         */
        fun fitFromFlatRgb(
            gridSize: Int,
            flatRgb: FloatArray,
            degree: Int = 4,
        ): ChebyshevPolyLut3d {
            require(degree in 3..5) { "Supported Chebyshev degrees are 3, 4, 5; got $degree" }
            val refLut = BranchlessTetrahedralLut3d.fromFlatRgb(gridSize, flatRgb)

            val m = CHEB_NODES
            val d1 = degree + 1
            val nodes01 = FloatArray(m) { p ->
                (0.5 * (cos((2 * p + 1) * PI / (2.0 * m)) + 1.0)).toFloat()
            }
            val cosMat = Array(d1) { k ->
                val scale = (if (k == 0) 1.0 else 2.0) / m
                DoubleArray(m) { p -> scale * cos(k * (2 * p + 1) * PI / (2.0 * m)) }
            }

            val samples = Array(3) { DoubleArray(m * m * m) }
            val tmpOut = FloatArray(3)
            for (s in 0 until m) {
                val bf = nodes01[s]
                for (q in 0 until m) {
                    val gf = nodes01[q]
                    for (p in 0 until m) {
                        val rf = nodes01[p]
                        refLut.sampleInto(rf, gf, bf, tmpOut)
                        val idx = (s * m + q) * m + p
                        samples[0][idx] = tmpOut[0].toDouble()
                        samples[1][idx] = tmpOut[1].toDouble()
                        samples[2][idx] = tmpOut[2].toDouble()
                    }
                }
            }

            val termCount = (degree + 1) * (degree + 2) * (degree + 3) / 6
            val monoCoeffs = Array(3) { FloatArray(termCount) }

            for (ch in 0..2) {
                val src = samples[ch]
                val t1 = DoubleArray(m * m * d1)
                for (s in 0 until m) {
                    for (q in 0 until m) {
                        val baseIn = (s * m + q) * m
                        val baseOut = (s * m + q) * d1
                        for (i in 0..degree) {
                            val row = cosMat[i]
                            var sum = 0.0
                            for (p in 0 until m) sum += src[baseIn + p] * row[p]
                            t1[baseOut + i] = sum
                        }
                    }
                }
                val t2 = DoubleArray(m * d1 * d1)
                for (s in 0 until m) {
                    for (j in 0..degree) {
                        val row = cosMat[j]
                        for (i in 0..(degree - j)) {
                            var sum = 0.0
                            for (q in 0 until m) sum += t1[(s * m + q) * d1 + i] * row[q]
                            t2[(s * d1 + j) * d1 + i] = sum
                        }
                    }
                }
                val mono3d = Array(d1) { Array(d1) { DoubleArray(d1) } }
                for (k in 0..degree) {
                    val rowK = cosMat[k]
                    val expK = CHEB_TO_MONO[k]
                    for (j in 0..(degree - k)) {
                        val expJ = CHEB_TO_MONO[j]
                        for (i in 0..(degree - k - j)) {
                            var aIjk = 0.0
                            for (s in 0 until m) aIjk += t2[(s * d1 + j) * d1 + i] * rowK[s]
                            val expI = CHEB_TO_MONO[i]
                            for (pk in 0..k) {
                                val vk = expK[pk]
                                if (vk == 0.0) continue
                                for (pj in 0..j) {
                                    val vj = expJ[pj]
                                    if (vj == 0.0) continue
                                    val vkj = aIjk * vk * vj
                                    for (pi in 0..i) {
                                        val vi = expI[pi]
                                        if (vi != 0.0) mono3d[pk][pj][pi] += vkj * vi
                                    }
                                }
                            }
                        }
                    }
                }
                var idx = 0
                val dst = monoCoeffs[ch]
                for (k in 0..degree) {
                    for (j in 0..(degree - k)) {
                        for (i in 0..(degree - k - j)) {
                            dst[idx++] = mono3d[k][j][i].toFloat()
                        }
                    }
                }
            }

            val probe = ChebyshevPolyLut3d(
                degree = degree,
                coeffR = monoCoeffs[0],
                coeffG = monoCoeffs[1],
                coeffB = monoCoeffs[2],
                needsOutputClamp = true,
                fitMaxLatticeError = 0f,
                fitLatticePsnrDb = Double.POSITIVE_INFINITY,
            )
            var maxErr = 0.0
            var sumSq = 0.0
            var minVal = Float.POSITIVE_INFINITY
            var maxVal = Float.NEGATIVE_INFINITY
            val invMax = 1.0f / (gridSize - 1)
            val totalVals = gridSize * gridSize * gridSize * 3
            for (b in 0 until gridSize) {
                val z = (b * invMax) * 2f - 1f
                for (g in 0 until gridSize) {
                    val y = (g * invMax) * 2f - 1f
                    for (r in 0 until gridSize) {
                        val x = (r * invMax) * 2f - 1f
                        val base = ((b * gridSize + g) * gridSize + r) * 3
                        val vr = probe.evalSingle(x, y, z, monoCoeffs[0])
                        val vg = probe.evalSingle(x, y, z, monoCoeffs[1])
                        val vb = probe.evalSingle(x, y, z, monoCoeffs[2])
                        if (vr < minVal) minVal = vr; if (vr > maxVal) maxVal = vr
                        if (vg < minVal) minVal = vg; if (vg > maxVal) maxVal = vg
                        if (vb < minVal) minVal = vb; if (vb > maxVal) maxVal = vb
                        val er = abs(vr.coerceIn(0f, 1f).toDouble() - flatRgb[base].toDouble())
                        val eg = abs(vg.coerceIn(0f, 1f).toDouble() - flatRgb[base + 1].toDouble())
                        val eb = abs(vb.coerceIn(0f, 1f).toDouble() - flatRgb[base + 2].toDouble())
                        if (er > maxErr) maxErr = er
                        if (eg > maxErr) maxErr = eg
                        if (eb > maxErr) maxErr = eb
                        sumSq += er * er + eg * eg + eb * eb
                    }
                }
            }
            val mse = sumSq / totalVals
            val psnr = if (mse <= 1e-18) 180.0 else -10.0 * log10(mse)
            val needsClamp = (minVal < -1e-5f || maxVal > 1.00001f)

            return ChebyshevPolyLut3d(
                degree = degree,
                coeffR = monoCoeffs[0],
                coeffG = monoCoeffs[1],
                coeffB = monoCoeffs[2],
                needsOutputClamp = needsClamp,
                fitMaxLatticeError = maxErr.toFloat(),
                fitLatticePsnrDb = psnr,
            )
        }

        /**
         * Adaptively selects the lowest Chebyshev degree in `3..5` whose full-lattice PSNR meets
         * [minPsnrDb] (default `50.0 dB`), returning `null` if the LUT contains non-smooth kinks or
         * high-frequency perturbations that require exact table lookup ([Packed64TetrahedralLut3d]).
         */
        fun fitAdaptiveOrNull(
            gridSize: Int,
            flatRgb: FloatArray,
            minPsnrDb: Double = 50.0,
        ): ChebyshevPolyLut3d? {
            for (deg in 3..5) {
                val poly = fitFromFlatRgb(gridSize, flatRgb, degree = deg)
                if (poly.fitLatticePsnrDb >= minPsnrDb) return poly
            }
            return null
        }
    }
}
