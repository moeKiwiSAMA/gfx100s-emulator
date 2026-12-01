package com.github.nyabanban.fuji.emulator.components.filter.algo

import java.util.concurrent.CountDownLatch
import java.util.concurrent.ForkJoinPool
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.ceil
import kotlin.math.cos
import kotlin.math.exp
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sin

/**
 * O(1) constant-time-per-pixel 3rd-order causal + anti-causal recursive IIR Gaussian blur.
 *
 * ### Research Paper Citations
 * 1. **Lucas J. van Vliet, Ian T. Young, and Piet W. Verbeek**, *"Recursive Gaussian Derivative
 *    Filters"*, Proc. 14th International Conference on Pattern Recognition (ICPR), Vol. 1,
 *    pp. 509–514, IEEE, 1998.
 * 2. **Ian T. Young and Lucas J. van Vliet**, *"Recursive implementation of the Gaussian filter"*,
 *    Signal Processing, Vol. 44, No. 2, pp. 139–151, Elsevier, 1995.
 * 3. **Bill Triggs and Michaël Sdika**, *"Boundary Conditions for Young–van Vliet Recursive
 *    Filtering"*, IEEE Transactions on Signal Processing, Vol. 54, No. 6, pp. 2365–2367, June 2006.
 *
 * ### Core Algorithmic Idea & Complexity Reduction
 * - Replaces O(sigma) separable FIR Gaussian convolution (`2 * ceil(3 * sigma) + 1` taps per axis)
 *   with an O(1) 3rd-order causal + anti-causal IIR factorization using van Vliet–Young–Verbeek
 *   (ICPR 1998, Table 1, N = 3) discrete z-domain poles (`d3 = 1.86543`, `d1,2 = 1.41650 ± 1.00829i`)
 *   scaled as `r_k = d_k^(-1/q)` where `q` is solved via Newton-Raphson so the exact two-sided
 *   discrete impulse variance `sum_k 2*r_k / (1 - r_k)^2` equals `sigma^2`.
 * - Each 1D pass executes exactly 4 multiplies + 3 adds per pixel regardless of `sigma`
 *   (8 multiplies + 6 adds per axis total), yielding O(1) constant runtime across `sigma = 4..64+`.
 * - Computes the exact Triggs–Sdika (IEEE TSP 2006) clamp-to-edge 3x3 boundary matrix `M` directly
 *   from the companion state-space identity `r0^T (I - a1*A - a2*A^2 - a3*A^3) = B * e0^T`,
 *   `r1^T = r0^T * A`, `r2^T = r1^T * A` to machine precision (53-bit `Double`), preventing edge
 *   darkening or ringing even when `3 * sigma` is a large fraction of the image dimension.
 *
 * ### GFX100S Adaptation
 * - Targets planar linear-radiance `FloatArray` RGB frames used by Black Mist diffusion,
 *   halation bloom, and Clarity/contrast-drop optical stages.
 * - Accumulates recursive recurrences in `Double` (53-bit mantissa) to prevent float32
 *   pole-cancellation drift at large radii (`sigma = 32..64+`).
 * - Breaks the horizontal FMA dependency chain via expression reassociation and fused 3-channel
 *   RGB scanning (interleaving R, G, B causal/anti-causal chains in parallel across CPU FMA pipes).
 * - Executes the vertical pass in L1/L2 cache-blocked horizontal strips (`TILE_W = 32` columns)
 *   with O(1) state-row pointer rotation (zero per-element state shifts) for unit-stride
 *   auto-vectorizable memory access.
 */
object RecursiveIirGaussian {

    /** Base 3rd-order poles from van Vliet, Young & Verbeek (ICPR 1998, Table 1, N = 3). */
    private const val D0_REAL = 1.86543
    private const val D1_REAL = 1.41650
    private const val D1_IMAG = 1.00829
    private val LN_D0 = ln(D0_REAL)
    private val LN_D1_MAG = 0.5 * ln(D1_REAL * D1_REAL + D1_IMAG * D1_IMAG)
    private val ARG_D1 = atan2(D1_IMAG, D1_REAL)

    private const val VERTICAL_TILE_WIDTH = 32
    private const val PARALLEL_PIXEL_THRESHOLD = 32_768

    /**
     * Precomputed 3rd-order causal/anti-causal IIR coefficients and exact Triggs–Sdika (2006)
     * clamp-to-edge 3x3 boundary matrix `M`.
     */
    data class Coefficients(
        val sigma: Double,
        val q: Double,
        val a1: Double,
        val a2: Double,
        val a3: Double,
        val gain: Double,
        val m00: Double,
        val m01: Double,
        val m02: Double,
        val m10: Double,
        val m11: Double,
        val m12: Double,
        val m20: Double,
        val m21: Double,
        val m22: Double,
    )

    /**
     * Reusable scratch workspace for zero-allocation steady-state execution.
     */
    class Scratch(initialPixels: Int = 0) {
        internal var tmpR: FloatArray = FloatArray(initialPixels)
        internal var tmpG: FloatArray = FloatArray(initialPixels)
        internal var tmpB: FloatArray = FloatArray(initialPixels)
        internal var rowBufR: DoubleArray = DoubleArray(0)
        internal var rowBufG: DoubleArray = DoubleArray(0)
        internal var rowBufB: DoubleArray = DoubleArray(0)
        internal var tileBuf: DoubleArray = DoubleArray(0)

        internal fun ensureTmp(pixelCount: Int): FloatArray {
            if (tmpR.size < pixelCount) tmpR = FloatArray(pixelCount)
            return tmpR
        }

        internal fun ensureTmpRgb(pixelCount: Int) {
            if (tmpR.size < pixelCount) tmpR = FloatArray(pixelCount)
            if (tmpG.size < pixelCount) tmpG = FloatArray(pixelCount)
            if (tmpB.size < pixelCount) tmpB = FloatArray(pixelCount)
        }

        internal fun ensureRowBuf(width: Int): DoubleArray {
            if (rowBufR.size < width) rowBufR = DoubleArray(width)
            return rowBufR
        }

        internal fun ensureRowBufRgb(width: Int) {
            if (rowBufR.size < width) rowBufR = DoubleArray(width)
            if (rowBufG.size < width) rowBufG = DoubleArray(width)
            if (rowBufB.size < width) rowBufB = DoubleArray(width)
        }

        internal fun ensureTileBuf(size: Int): DoubleArray {
            if (tileBuf.size < size) tileBuf = DoubleArray(size)
            return tileBuf
        }
    }

    /**
     * Designs exact 3rd-order van Vliet–Young–Verbeek (ICPR 1998) coefficients + exact
     * Triggs–Sdika (IEEE TSP 2006) clamp-to-edge boundary matrix for standard deviation [sigma].
     *
     * Valid for `sigma >= 0.5`.
     */
    fun designCoefficients(sigma: Double): Coefficients {
        require(sigma.isFinite() && sigma >= 0.5) { "sigma must be finite and >= 0.5, got $sigma" }
        val targetVar = sigma * sigma

        // Solve sum_k 2*r_k / (1 - r_k)^2 = sigma^2 for q via Newton-Raphson.
        var q = max(0.05, 0.5 * sigma)
        for (iter in 0 until 24) {
            val v = varianceForQ(q)
            val err = v - targetVar
            if (abs(err) <= 1e-12 * targetVar) break
            val dq = max(1e-6, q * 1e-6)
            val dv = (varianceForQ(q + dq) - varianceForQ(q - dq)) / (2.0 * dq)
            if (dv <= 0.0) break
            val nextQ = q - err / dv
            q = if (nextQ > 1e-4) nextQ else q * 0.5
        }

        val invQ = 1.0 / q
        val r0 = exp(-LN_D0 * invQ)
        val r1Mag = exp(-LN_D1_MAG * invQ)
        val r1Angle = -ARG_D1 * invQ
        val r1Re = r1Mag * cos(r1Angle)
        val r1MagSq = r1Mag * r1Mag

        // Denominator: (1 - r0 z^-1)(1 - r1 z^-1)(1 - conj(r1) z^-1) = 1 - a1 z^-1 - a2 z^-2 - a3 z^-3
        val a1 = r0 + 2.0 * r1Re
        val a2 = -(r1MagSq + 2.0 * r0 * r1Re)
        val a3 = r0 * r1MagSq
        val gain = (1.0 - r0) * (1.0 - 2.0 * r1Re + r1MagSq)

        // Exact Triggs-Sdika (2006) state-space boundary matrix M:
        // Companion matrix A shifts (w[n-1], w[n-2], w[n-3]) -> (w[n], w[n-1], w[n-2]) for x[n]=i+.
        // Row 0 of M satisfies r0^T (I - a1*A - a2*A^2 - a3*A^3) = B * e0^T;
        // Rows 1 & 2 satisfy r1^T = r0^T * A and r2^T = r1^T * A.
        val aMat = arrayOf(
            doubleArrayOf(a1, a2, a3),
            doubleArrayOf(1.0, 0.0, 0.0),
            doubleArrayOf(0.0, 1.0, 0.0),
        )
        val a2Mat = matMul3x3(aMat, aMat)
        val a3Mat = matMul3x3(a2Mat, aMat)

        // Build L^T where L = I - a1*A - a2*A^2 - a3*A^3
        val lt = Array(3) { r ->
            DoubleArray(3) { c ->
                val ident = if (r == c) 1.0 else 0.0
                ident - a1 * aMat[c][r] - a2 * a2Mat[c][r] - a3 * a3Mat[c][r]
            }
        }
        val row0 = solve3x3(lt, doubleArrayOf(gain, 0.0, 0.0))
        val row1 = vecMatMul3(row0, aMat)
        val row2 = vecMatMul3(row1, aMat)

        return Coefficients(
            sigma = sigma,
            q = q,
            a1 = a1,
            a2 = a2,
            a3 = a3,
            gain = gain,
            m00 = row0[0], m01 = row0[1], m02 = row0[2],
            m10 = row1[0], m11 = row1[1], m12 = row1[2],
            m20 = row2[0], m21 = row2[1], m22 = row2[2],
        )
    }

    private fun matMul3x3(x: Array<DoubleArray>, y: Array<DoubleArray>): Array<DoubleArray> =
        Array(3) { r ->
            DoubleArray(3) { c ->
                x[r][0] * y[0][c] + x[r][1] * y[1][c] + x[r][2] * y[2][c]
            }
        }

    private fun vecMatMul3(v: DoubleArray, m: Array<DoubleArray>): DoubleArray =
        doubleArrayOf(
            v[0] * m[0][0] + v[1] * m[1][0] + v[2] * m[2][0],
            v[0] * m[0][1] + v[1] * m[1][1] + v[2] * m[2][1],
            v[0] * m[0][2] + v[1] * m[1][2] + v[2] * m[2][2],
        )

    private fun solve3x3(aIn: Array<DoubleArray>, bIn: DoubleArray): DoubleArray {
        val a = Array(3) { r -> aIn[r].copyOf() }
        val b = bIn.copyOf()
        for (col in 0 until 3) {
            var pivot = col
            var maxAbs = abs(a[col][col])
            for (r in col + 1 until 3) {
                val v = abs(a[r][col])
                if (v > maxAbs) {
                    maxAbs = v
                    pivot = r
                }
            }
            if (pivot != col) {
                val tmpRow = a[col]
                a[col] = a[pivot]
                a[pivot] = tmpRow
                val tmpB = b[col]
                b[col] = b[pivot]
                b[pivot] = tmpB
            }
            val invDiag = 1.0 / a[col][col]
            for (r in col + 1 until 3) {
                val factor = a[r][col] * invDiag
                for (c in col + 1 until 3) {
                    a[r][c] -= factor * a[col][c]
                }
                b[r] -= factor * b[col]
            }
        }
        val x = DoubleArray(3)
        for (r in 2 downTo 0) {
            var sum = b[r]
            for (c in r + 1 until 3) {
                sum -= a[r][c] * x[c]
            }
            x[r] = sum / a[r][r]
        }
        return x
    }

    /** Exact two-sided discrete impulse variance `sum_k 2*r_k / (1 - r_k)^2` for pole scale `q`. */
    private fun varianceForQ(q: Double): Double {
        val invQ = 1.0 / q
        val r0 = exp(-LN_D0 * invQ)
        val d0 = 1.0 - r0
        val var0 = 2.0 * r0 / (d0 * d0)

        val r1Mag = exp(-LN_D1_MAG * invQ)
        val r1Angle = -ARG_D1 * invQ
        val r1Re = r1Mag * cos(r1Angle)
        val r1Im = r1Mag * sin(r1Angle)

        val omRe = 1.0 - r1Re
        val omIm = -r1Im
        val sqRe = omRe * omRe - omIm * omIm
        val sqIm = 2.0 * omRe * omIm
        val sqMagSq = sqRe * sqRe + sqIm * sqIm
        val var12 = 4.0 * (r1Re * sqRe + r1Im * sqIm) / sqMagSq
        return var0 + var12
    }

    /**
     * Applies 2D O(1) recursive IIR Gaussian blur to a single [FloatArray] image plane.
     * Supports in-place operation (`dst === src`).
     */
    fun blurPlane(
        src: FloatArray,
        dst: FloatArray,
        width: Int,
        height: Int,
        sigma: Double,
        scratch: Scratch = Scratch(),
        threads: Int = 1,
    ) {
        require(width >= 1 && height >= 1) { "Invalid dimensions: ${width}x$height" }
        val count = Math.multiplyExact(width, height)
        require(src.size >= count && dst.size >= count) { "Buffers too small for ${width}x$height" }
        if (sigma < 0.5) {
            if (src !== dst) System.arraycopy(src, 0, dst, 0, count)
            return
        }
        val coeff = designCoefficients(sigma)
        blurPlaneWithCoefficients(src, dst, width, height, coeff, scratch, threads)
    }

    /**
     * Applies 2D O(1) recursive IIR Gaussian blur to a planar linear RGB image using fused
     * 3-channel horizontal scanning to hide FMA dependency latency across CPU execution ports.
     * Supports in-place operation (`dstR === srcR`, etc.).
     */
    fun blurPlanarRgb(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        width: Int,
        height: Int,
        sigma: Double,
        scratch: Scratch = Scratch(),
        threads: Int = 1,
    ) {
        require(width >= 1 && height >= 1) { "Invalid dimensions: ${width}x$height" }
        val count = Math.multiplyExact(width, height)
        require(
            srcR.size >= count && srcG.size >= count && srcB.size >= count &&
                dstR.size >= count && dstG.size >= count && dstB.size >= count,
        ) { "RGB buffers too small for ${width}x$height" }
        if (sigma < 0.5) {
            if (srcR !== dstR) System.arraycopy(srcR, 0, dstR, 0, count)
            if (srcG !== dstG) System.arraycopy(srcG, 0, dstG, 0, count)
            if (srcB !== dstB) System.arraycopy(srcB, 0, dstB, 0, count)
            return
        }
        val coeff = designCoefficients(sigma)
        scratch.ensureTmpRgb(count)
        val tmpR = scratch.tmpR
        val tmpG = scratch.tmpG
        val tmpB = scratch.tmpB
        val effThreads = if (threads > 1 && count >= PARALLEL_PIXEL_THRESHOLD) threads else 1

        if (effThreads <= 1) {
            scratch.ensureRowBufRgb(width)
            horizontalPassRgbRange(
                srcR, srcG, srcB, tmpR, tmpG, tmpB, width, 0, height, coeff,
                scratch.rowBufR, scratch.rowBufG, scratch.rowBufB,
            )
            val tileBuf = scratch.ensureTileBuf(height * min(width, VERTICAL_TILE_WIDTH))
            verticalPassTileRange(tmpR, dstR, width, height, 0, width, coeff, tileBuf)
            verticalPassTileRange(tmpG, dstG, width, height, 0, width, coeff, tileBuf)
            verticalPassTileRange(tmpB, dstB, width, height, 0, width, coeff, tileBuf)
        } else {
            parallelStripes(height, effThreads, minChunk = 8) { y0, y1 ->
                val rBuf = DoubleArray(width)
                val gBuf = DoubleArray(width)
                val bBuf = DoubleArray(width)
                horizontalPassRgbRange(srcR, srcG, srcB, tmpR, tmpG, tmpB, width, y0, y1, coeff, rBuf, gBuf, bBuf)
            }
            val numTiles = (width + VERTICAL_TILE_WIDTH - 1) / VERTICAL_TILE_WIDTH
            parallelStripes(numTiles, effThreads, minChunk = 1) { t0, t1 ->
                val xStart = t0 * VERTICAL_TILE_WIDTH
                val xEnd = min(width, t1 * VERTICAL_TILE_WIDTH)
                val tileBuf = DoubleArray(height * min(xEnd - xStart, VERTICAL_TILE_WIDTH))
                verticalPassTileRange(tmpR, dstR, width, height, xStart, xEnd, coeff, tileBuf)
                verticalPassTileRange(tmpG, dstG, width, height, xStart, xEnd, coeff, tileBuf)
                verticalPassTileRange(tmpB, dstB, width, height, xStart, xEnd, coeff, tileBuf)
            }
        }
    }

    /**
     * Applies 2D O(1) recursive IIR Gaussian blur to a single plane using precomputed [coeff].
     */
    fun blurPlaneWithCoefficients(
        src: FloatArray,
        dst: FloatArray,
        width: Int,
        height: Int,
        coeff: Coefficients,
        scratch: Scratch = Scratch(),
        threads: Int = 1,
    ) {
        val count = width * height
        val tmp = scratch.ensureTmp(count)
        val effThreads = if (threads > 1 && count >= PARALLEL_PIXEL_THRESHOLD) threads else 1

        if (effThreads <= 1) {
            val rowBuf = scratch.ensureRowBuf(width)
            horizontalPassRange(src, tmp, width, 0, height, coeff, rowBuf)
            val tileBuf = scratch.ensureTileBuf(height * min(width, VERTICAL_TILE_WIDTH))
            verticalPassTileRange(tmp, dst, width, height, 0, width, coeff, tileBuf)
        } else {
            parallelStripes(height, effThreads, minChunk = 8) { y0, y1 ->
                val rowBuf = DoubleArray(width)
                horizontalPassRange(src, tmp, width, y0, y1, coeff, rowBuf)
            }
            val numTiles = (width + VERTICAL_TILE_WIDTH - 1) / VERTICAL_TILE_WIDTH
            parallelStripes(numTiles, effThreads, minChunk = 1) { t0, t1 ->
                val xStart = t0 * VERTICAL_TILE_WIDTH
                val xEnd = min(width, t1 * VERTICAL_TILE_WIDTH)
                val tileBuf = DoubleArray(height * min(xEnd - xStart, VERTICAL_TILE_WIDTH))
                verticalPassTileRange(tmp, dst, width, height, xStart, xEnd, coeff, tileBuf)
            }
        }
    }

    private fun horizontalPassRange(
        src: FloatArray,
        dst: FloatArray,
        width: Int,
        yStart: Int,
        yEnd: Int,
        c: Coefficients,
        rowBuf: DoubleArray,
    ) {
        val b = c.gain
        val a1 = c.a1
        val a2 = c.a2
        val a3 = c.a3
        val m00 = c.m00
        val m01 = c.m01
        val m02 = c.m02
        val m10 = c.m10
        val m11 = c.m11
        val m12 = c.m12
        val m20 = c.m20
        val m21 = c.m21
        val m22 = c.m22

        if (width == 1) {
            for (y in yStart until yEnd) dst[y] = src[y]
            return
        }

        val lastX = width - 1
        for (y in yStart until yEnd) {
            val rowOff = y * width
            val iMinus = src[rowOff].toDouble()
            var w1 = iMinus
            var w2 = iMinus
            var w3 = iMinus

            // Reassociated recurrence: keeps w1 on the shortest FMA path.
            for (x in 0 until width) {
                val w0 = a1 * w1 + (a2 * w2 + (a3 * w3 + b * src[rowOff + x].toDouble()))
                rowBuf[x] = w0
                w3 = w2
                w2 = w1
                w1 = w0
            }

            val iPlus = src[rowOff + lastX].toDouble()
            val u0 = w1 - iPlus
            val u1 = w2 - iPlus
            val u2 = w3 - iPlus
            var y1 = m00 * u0 + m01 * u1 + m02 * u2 + iPlus
            var y2 = m10 * u0 + m11 * u1 + m12 * u2 + iPlus
            var y3 = m20 * u0 + m21 * u1 + m22 * u2 + iPlus

            dst[rowOff + lastX] = y1.toFloat()

            for (x in lastX - 1 downTo 0) {
                val y0 = a1 * y1 + (a2 * y2 + (a3 * y3 + b * rowBuf[x]))
                dst[rowOff + x] = y0.toFloat()
                y3 = y2
                y2 = y1
                y1 = y0
            }
        }
    }

    /**
     * Fused 3-channel horizontal causal + anti-causal pass interleaving R, G, B dependency chains
     * so out-of-order CPU FMA units stay saturated instead of stalling on a single serial chain.
     */
    private fun horizontalPassRgbRange(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        width: Int,
        yStart: Int,
        yEnd: Int,
        c: Coefficients,
        rowBufR: DoubleArray,
        rowBufG: DoubleArray,
        rowBufB: DoubleArray,
    ) {
        val b = c.gain
        val a1 = c.a1
        val a2 = c.a2
        val a3 = c.a3
        val m00 = c.m00
        val m01 = c.m01
        val m02 = c.m02
        val m10 = c.m10
        val m11 = c.m11
        val m12 = c.m12
        val m20 = c.m20
        val m21 = c.m21
        val m22 = c.m22

        if (width == 1) {
            for (y in yStart until yEnd) {
                dstR[y] = srcR[y]
                dstG[y] = srcG[y]
                dstB[y] = srcB[y]
            }
            return
        }

        val lastX = width - 1
        for (y in yStart until yEnd) {
            val rowOff = y * width
            val iMinusR = srcR[rowOff].toDouble()
            val iMinusG = srcG[rowOff].toDouble()
            val iMinusB = srcB[rowOff].toDouble()
            var w1R = iMinusR; var w2R = iMinusR; var w3R = iMinusR
            var w1G = iMinusG; var w2G = iMinusG; var w3G = iMinusG
            var w1B = iMinusB; var w2B = iMinusB; var w3B = iMinusB

            for (x in 0 until width) {
                val idx = rowOff + x
                val w0R = a1 * w1R + (a2 * w2R + (a3 * w3R + b * srcR[idx].toDouble()))
                val w0G = a1 * w1G + (a2 * w2G + (a3 * w3G + b * srcG[idx].toDouble()))
                val w0B = a1 * w1B + (a2 * w2B + (a3 * w3B + b * srcB[idx].toDouble()))
                rowBufR[x] = w0R
                rowBufG[x] = w0G
                rowBufB[x] = w0B
                w3R = w2R; w2R = w1R; w1R = w0R
                w3G = w2G; w2G = w1G; w1G = w0G
                w3B = w2B; w2B = w1B; w1B = w0B
            }

            val lastIdx = rowOff + lastX
            val iPlusR = srcR[lastIdx].toDouble()
            val iPlusG = srcG[lastIdx].toDouble()
            val iPlusB = srcB[lastIdx].toDouble()

            val u0R = w1R - iPlusR; val u1R = w2R - iPlusR; val u2R = w3R - iPlusR
            val u0G = w1G - iPlusG; val u1G = w2G - iPlusG; val u2G = w3G - iPlusG
            val u0B = w1B - iPlusB; val u1B = w2B - iPlusB; val u2B = w3B - iPlusB

            var y1R = m00 * u0R + m01 * u1R + m02 * u2R + iPlusR
            var y2R = m10 * u0R + m11 * u1R + m12 * u2R + iPlusR
            var y3R = m20 * u0R + m21 * u1R + m22 * u2R + iPlusR

            var y1G = m00 * u0G + m01 * u1G + m02 * u2G + iPlusG
            var y2G = m10 * u0G + m11 * u1G + m12 * u2G + iPlusG
            var y3G = m20 * u0G + m21 * u1G + m22 * u2G + iPlusG

            var y1B = m00 * u0B + m01 * u1B + m02 * u2B + iPlusB
            var y2B = m10 * u0B + m11 * u1B + m12 * u2B + iPlusB
            var y3B = m20 * u0B + m21 * u1B + m22 * u2B + iPlusB

            dstR[lastIdx] = y1R.toFloat()
            dstG[lastIdx] = y1G.toFloat()
            dstB[lastIdx] = y1B.toFloat()

            for (x in lastX - 1 downTo 0) {
                val idx = rowOff + x
                val y0R = a1 * y1R + (a2 * y2R + (a3 * y3R + b * rowBufR[x]))
                val y0G = a1 * y1G + (a2 * y2G + (a3 * y3G + b * rowBufG[x]))
                val y0B = a1 * y1B + (a2 * y2B + (a3 * y3B + b * rowBufB[x]))
                dstR[idx] = y0R.toFloat()
                dstG[idx] = y0G.toFloat()
                dstB[idx] = y0B.toFloat()
                y3R = y2R; y2R = y1R; y1R = y0R
                y3G = y2G; y2G = y1G; y1G = y0G
                y3B = y2B; y2B = y1B; y1B = y0B
            }
        }
    }

    /**
     * Cache-blocked row-major vertical pass with O(1) state-row pointer rotation.
     */
    private fun verticalPassTileRange(
        src: FloatArray,
        dst: FloatArray,
        width: Int,
        height: Int,
        xStart: Int,
        xEnd: Int,
        c: Coefficients,
        tileBuf: DoubleArray,
    ) {
        val b = c.gain
        val a1 = c.a1
        val a2 = c.a2
        val a3 = c.a3
        val m00 = c.m00
        val m01 = c.m01
        val m02 = c.m02
        val m10 = c.m10
        val m11 = c.m11
        val m12 = c.m12
        val m20 = c.m20
        val m21 = c.m21
        val m22 = c.m22

        if (height == 1) {
            for (x in xStart until xEnd) dst[x] = src[x]
            return
        }

        val lastY = height - 1
        var s1 = DoubleArray(VERTICAL_TILE_WIDTH)
        var s2 = DoubleArray(VERTICAL_TILE_WIDTH)
        var s3 = DoubleArray(VERTICAL_TILE_WIDTH)

        var x0 = xStart
        while (x0 < xEnd) {
            val tileW = min(VERTICAL_TILE_WIDTH, xEnd - x0)

            for (j in 0 until tileW) {
                val v0 = src[x0 + j].toDouble()
                s1[j] = v0
                s2[j] = v0
                s3[j] = v0
            }

            if (tileW == VERTICAL_TILE_WIDTH) {
                for (y in 0 until height) {
                    val srcRow = y * width + x0
                    val tileRow = y * VERTICAL_TILE_WIDTH
                    val next = s3
                    val p1 = s1
                    val p2 = s2
                    for (j in 0 until VERTICAL_TILE_WIDTH) {
                        val w0 = b * src[srcRow + j].toDouble() + a1 * p1[j] + a2 * p2[j] + a3 * next[j]
                        next[j] = w0
                        tileBuf[tileRow + j] = w0
                    }
                    s3 = p2
                    s2 = p1
                    s1 = next
                }

                val lastRowOff = lastY * width + x0
                for (j in 0 until VERTICAL_TILE_WIDTH) {
                    val iPlus = src[lastRowOff + j].toDouble()
                    val u0 = s1[j] - iPlus
                    val u1 = s2[j] - iPlus
                    val u2 = s3[j] - iPlus
                    val y1 = m00 * u0 + m01 * u1 + m02 * u2 + iPlus
                    val y2 = m10 * u0 + m11 * u1 + m12 * u2 + iPlus
                    val y3 = m20 * u0 + m21 * u1 + m22 * u2 + iPlus
                    dst[lastRowOff + j] = y1.toFloat()
                    s1[j] = y1
                    s2[j] = y2
                    s3[j] = y3
                }

                for (y in lastY - 1 downTo 0) {
                    val dstRow = y * width + x0
                    val tileRow = y * VERTICAL_TILE_WIDTH
                    val next = s3
                    val p1 = s1
                    val p2 = s2
                    for (j in 0 until VERTICAL_TILE_WIDTH) {
                        val y0 = b * tileBuf[tileRow + j] + a1 * p1[j] + a2 * p2[j] + a3 * next[j]
                        next[j] = y0
                        dst[dstRow + j] = y0.toFloat()
                    }
                    s3 = p2
                    s2 = p1
                    s1 = next
                }
            } else {
                for (y in 0 until height) {
                    val srcRow = y * width + x0
                    val tileRow = y * tileW
                    val next = s3
                    val p1 = s1
                    val p2 = s2
                    for (j in 0 until tileW) {
                        val w0 = b * src[srcRow + j].toDouble() + a1 * p1[j] + a2 * p2[j] + a3 * next[j]
                        next[j] = w0
                        tileBuf[tileRow + j] = w0
                    }
                    s3 = p2
                    s2 = p1
                    s1 = next
                }

                val lastRowOff = lastY * width + x0
                for (j in 0 until tileW) {
                    val iPlus = src[lastRowOff + j].toDouble()
                    val u0 = s1[j] - iPlus
                    val u1 = s2[j] - iPlus
                    val u2 = s3[j] - iPlus
                    val y1 = m00 * u0 + m01 * u1 + m02 * u2 + iPlus
                    val y2 = m10 * u0 + m11 * u1 + m12 * u2 + iPlus
                    val y3 = m20 * u0 + m21 * u1 + m22 * u2 + iPlus
                    dst[lastRowOff + j] = y1.toFloat()
                    s1[j] = y1
                    s2[j] = y2
                    s3[j] = y3
                }

                for (y in lastY - 1 downTo 0) {
                    val dstRow = y * width + x0
                    val tileRow = y * tileW
                    val next = s3
                    val p1 = s1
                    val p2 = s2
                    for (j in 0 until tileW) {
                        val y0 = b * tileBuf[tileRow + j] + a1 * p1[j] + a2 * p2[j] + a3 * next[j]
                        next[j] = y0
                        dst[dstRow + j] = y0.toFloat()
                    }
                    s3 = p2
                    s2 = p1
                    s1 = next
                }
            }

            x0 += tileW
        }
    }

    /**
     * Reference separable FIR Gaussian blur (radius `ceil(3.0 * sigma)`, clamp-to-edge) used as
     * exact ground-truth oracle and A/B baseline comparison.
     */
    internal fun referenceSeparableFirGaussian(
        src: FloatArray,
        dst: FloatArray,
        width: Int,
        height: Int,
        sigma: Double,
        tmp: FloatArray = FloatArray(width * height),
        threads: Int = 1,
    ) {
        val radius = ceil(3.0 * sigma).toInt().coerceAtLeast(1)
        val kernel = FloatArray(radius + 1)
        val invTwoSigmaSq = 1.0 / (2.0 * sigma * sigma)
        var sum = 1.0
        kernel[0] = 1.0f
        for (k in 1..radius) {
            val w = exp(-(k * k) * invTwoSigmaSq)
            kernel[k] = w.toFloat()
            sum += 2.0 * w
        }
        val invSum = (1.0 / sum).toFloat()
        for (k in 0..radius) {
            kernel[k] *= invSum
        }

        val maxX = width - 1
        val maxY = height - 1
        val effThreads = if (threads > 1 && width * height >= PARALLEL_PIXEL_THRESHOLD) threads else 1

        fun horiz(y0: Int, y1: Int) {
            val k0 = kernel[0]
            for (y in y0 until y1) {
                val row = y * width
                for (x in 0 until width) {
                    var acc = src[row + x] * k0
                    if (x >= radius && x + radius <= maxX) {
                        for (k in 1..radius) {
                            acc += (src[row + x - k] + src[row + x + k]) * kernel[k]
                        }
                    } else {
                        for (k in 1..radius) {
                            val lx = if (x - k < 0) 0 else x - k
                            val rx = if (x + k > maxX) maxX else x + k
                            acc += (src[row + lx] + src[row + rx]) * kernel[k]
                        }
                    }
                    tmp[row + x] = acc
                }
            }
        }

        fun vert(y0: Int, y1: Int) {
            val k0 = kernel[0]
            val accRow = FloatArray(width)
            for (y in y0 until y1) {
                val baseRow = y * width
                for (x in 0 until width) {
                    accRow[x] = tmp[baseRow + x] * k0
                }
                for (k in 1..radius) {
                    val w = kernel[k]
                    val ly = if (y - k < 0) 0 else y - k
                    val ry = if (y + k > maxY) maxY else y + k
                    val lRow = ly * width
                    val rRow = ry * width
                    for (x in 0 until width) {
                        accRow[x] += (tmp[lRow + x] + tmp[rRow + x]) * w
                    }
                }
                System.arraycopy(accRow, 0, dst, baseRow, width)
            }
        }

        if (effThreads <= 1) {
            horiz(0, height)
            vert(0, height)
        } else {
            parallelStripes(height, effThreads, minChunk = 8) { y0, y1 -> horiz(y0, y1) }
            parallelStripes(height, effThreads, minChunk = 8) { y0, y1 -> vert(y0, y1) }
        }
    }

    internal inline fun parallelStripes(
        totalWork: Int,
        threads: Int,
        minChunk: Int,
        crossinline body: (start: Int, end: Int) -> Unit,
    ) {
        val workers = min(threads, max(1, totalWork / minChunk))
        if (workers <= 1) {
            body(0, totalWork)
            return
        }
        val pool = ForkJoinPool.commonPool()
        val latch = CountDownLatch(workers - 1)
        val chunk = (totalWork + workers - 1) / workers
        var err: Throwable? = null
        for (w in 1 until workers) {
            val s = w * chunk
            val e = min(totalWork, s + chunk)
            pool.execute {
                try {
                    if (s < e) body(s, e)
                } catch (t: Throwable) {
                    err = t
                } finally {
                    latch.countDown()
                }
            }
        }
        val e0 = min(totalWork, chunk)
        if (0 < e0) body(0, e0)
        latch.await()
        err?.let { throw it }
    }
}
