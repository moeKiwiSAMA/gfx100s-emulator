package com.github.nyabanban.fuji.emulator.components.filter.algo

import kotlin.math.ceil
import kotlin.math.cos
import kotlin.math.exp
import kotlin.math.floor
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sin
import kotlin.math.sqrt

/**
 * O(R) 2-component complex-valued separable circular disk bokeh convolution (`O(R)` vs `O(R^2)`).
 *
 * ### Research Paper Citations
 * 1. **Kleber Garcia**, *"Circular Separable Convolution Depth of Field"*, SIGGRAPH 2017
 *    Advances in Real-Time Rendering in Games Course, Electronic Arts (Frostbite / SEED),
 *    August 2017.
 * 2. **Olli Niemitalo**, *"Circularly Symmetric Convolution and Lens Blur"*, 2010 / 2017
 *    (complex Gaussian-modulated sinusoid factorization of the circular aperture disk PSF).
 *
 * ### Core Algorithmic Idea & Complexity Reduction
 * - A 2D circular aperture disk `D(x, y) = 1_{x^2 + y^2 <= R^2}` is non-separable over the reals,
 *   requiring `O(R^2)` (`~pi * R^2`) taps per pixel in direct 2D gather convolution.
 * - Over the complex numbers, a Gaussian-modulated chirp `g_k(t) = exp((-a_k + i*b_k) * t^2)` has
 *   an **exact circularly symmetric** 2D outer product:
 *   `g_k(x) * g_k(y) = exp((-a_k + i*b_k) * (x^2 + y^2)) = exp(-a_k r^2) * (cos(b_k r^2) + i*sin(b_k r^2))`.
 * - Linearly combining the real and imaginary parts of just **2** complex separable components
 *   (`k = 0, 1`) closely approximates the flat-top circular disk PSF with crisp highlight bokeh
 *   circles in strictly `O(R)` operations per pixel (1 fused horizontal pass + 1 fused vertical pass).
 *
 * ### GFX100S Adaptation
 * - Targets planar linear-radiance `FloatArray` RGB frames used by `CpuOpticalPipeline` planar/layer
 *   defocus and optical highlight bokeh rendering, with full in-place support (`dst === src`).
 * - Exploits even symmetry `g_k(-m) = g_k(m)` to fold `(I[x-m] + I[x+m])` once and share that
 *   sum across all 4 complex outputs `(c0r, c0i, c1r, c1i)` in a single horizontal pass.
 * - Algebraically folds the final linear recombination weights `(A_k, B_k)` and exact 2D unit-DC
 *   normalization factor `1 / S` directly into the vertical 1D kernel:
 *   `v_{k,r}[n] = (A_k c_{k,r}[n] + B_k c_{k,i}[n]) / S`,
 *   `v_{k,i}[n] = (B_k c_{k,r}[n] - A_k c_{k,i}[n]) / S`,
 *   cutting vertical multiplications in half (4 muls/tap total instead of 8).
 * - Streams both passes in fixed-width L1-resident tiles (`TILE_WIDTH = 128`) with branch-free
 *   unit-stride inner loops for HotSpot C2 SuperWord SIMD auto-vectorization and zero steady-state
 *   allocations via reusable [Scratch].
 */
object ComplexSeparableBokeh {

    // Kleber Garcia (SIGGRAPH 2017) / Olli Niemitalo 2-component circular disk parameters.
    private const val A0_DECAY = 0.886528
    private const val B0_FREQ = 5.268909
    private const val C0_RE = 0.411259
    private const val C0_IM = -0.548794

    private const val A1_DECAY = 1.960518
    private const val B1_FREQ = 1.558213
    private const val C1_RE = 0.513282
    private const val C1_IM = 4.561110

    /** Places the 50% radial transition of the 2-component kernel at exact pixel radius R. */
    private const val RADIAL_SCALE = 1.105

    /** Truncates the 1D kernel just past the first zero-crossing to suppress outer ringing. */
    private const val SUPPORT_SCALE = 1.16

    private const val TILE_WIDTH = 128
    private const val PARALLEL_PIXEL_THRESHOLD = 32_768

    /**
     * Precomputed even-symmetric 1D complex horizontal kernels and recombination-folded vertical
     * kernels for a specific circular bokeh radius [radiusPx].
     */
    class Kernel internal constructor(
        val radiusPx: Double,
        val halfWidth: Int,
        internal val h0r: FloatArray,
        internal val h0i: FloatArray,
        internal val h1r: FloatArray,
        internal val h1i: FloatArray,
        internal val v0r: FloatArray,
        internal val v0i: FloatArray,
        internal val v1r: FloatArray,
        internal val v1i: FloatArray,
    )

    /**
     * Reusable scratch buffers for zero-allocation steady-state circular bokeh convolution.
     */
    class Scratch(initialPixels: Int = 0) {
        internal var c0r: FloatArray = FloatArray(initialPixels)
        internal var c0i: FloatArray = FloatArray(initialPixels)
        internal var c1r: FloatArray = FloatArray(initialPixels)
        internal var c1i: FloatArray = FloatArray(initialPixels)

        internal fun ensureCapacity(pixelCount: Int) {
            if (c0r.size < pixelCount) {
                c0r = FloatArray(pixelCount)
                c0i = FloatArray(pixelCount)
                c1r = FloatArray(pixelCount)
                c1i = FloatArray(pixelCount)
            }
        }
    }

    /**
     * Builds the normalized 2-component complex separable disk [Kernel] for pixel radius [radiusPx].
     */
    fun designKernel(radiusPx: Double): Kernel {
        require(radiusPx.isFinite() && radiusPx >= 0.5) {
            "radiusPx must be finite and >= 0.5, got $radiusPx"
        }
        val halfW = ceil(SUPPORT_SCALE * radiusPx).toInt().coerceAtLeast(1)
        val len = halfW + 1
        val d0r = DoubleArray(len)
        val d0i = DoubleArray(len)
        val d1r = DoubleArray(len)
        val d1i = DoubleArray(len)

        val invR = RADIAL_SCALE / radiusPx
        for (m in 0..halfW) {
            val t = m * invR
            val t2 = t * t
            val e0 = exp(-A0_DECAY * t2)
            d0r[m] = e0 * cos(B0_FREQ * t2)
            d0i[m] = e0 * sin(B0_FREQ * t2)
            val e1 = exp(-A1_DECAY * t2)
            d1r[m] = e1 * cos(B1_FREQ * t2)
            d1i[m] = e1 * sin(B1_FREQ * t2)
        }

        // Exact 2D sum of the discrete separable kernel for unit DC energy normalization.
        var s0r = d0r[0]
        var s0i = d0i[0]
        var s1r = d1r[0]
        var s1i = d1i[0]
        for (m in 1..halfW) {
            s0r += 2.0 * d0r[m]
            s0i += 2.0 * d0i[m]
            s1r += 2.0 * d1r[m]
            s1i += 2.0 * d1i[m]
        }
        val sum2d = C0_RE * (s0r * s0r - s0i * s0i) + 2.0 * C0_IM * s0r * s0i +
            C1_RE * (s1r * s1r - s1i * s1i) + 2.0 * C1_IM * s1r * s1i
        val invSum = 1.0 / sum2d

        val h0r = FloatArray(len)
        val h0i = FloatArray(len)
        val h1r = FloatArray(len)
        val h1i = FloatArray(len)
        val v0r = FloatArray(len)
        val v0i = FloatArray(len)
        val v1r = FloatArray(len)
        val v1i = FloatArray(len)

        for (m in 0..halfW) {
            h0r[m] = d0r[m].toFloat()
            h0i[m] = d0i[m].toFloat()
            h1r[m] = d1r[m].toFloat()
            h1i[m] = d1i[m].toFloat()

            // Fold final recombination weights (C_re, C_im) and 1/sum2d into vertical pass weights:
            // C_re * Re(H * g) + C_im * Im(H * g) = H_re*(C_re*g_re + C_im*g_im) + H_im*(C_im*g_re - C_re*g_im)
            v0r[m] = ((C0_RE * d0r[m] + C0_IM * d0i[m]) * invSum).toFloat()
            v0i[m] = ((C0_IM * d0r[m] - C0_RE * d0i[m]) * invSum).toFloat()
            v1r[m] = ((C1_RE * d1r[m] + C1_IM * d1i[m]) * invSum).toFloat()
            v1i[m] = ((C1_IM * d1r[m] - C1_RE * d1i[m]) * invSum).toFloat()
        }

        return Kernel(radiusPx, halfW, h0r, h0i, h1r, h1i, v0r, v0i, v1r, v1i)
    }

    /**
     * Applies 2-component complex separable circular disk bokeh to a single [FloatArray] plane.
     * Supports in-place execution (`dst === src`).
     */
    fun convolvePlane(
        src: FloatArray,
        dst: FloatArray,
        width: Int,
        height: Int,
        radiusPx: Double,
        scratch: Scratch = Scratch(),
        threads: Int = 1,
        clampNegative: Boolean = true,
    ) {
        require(width >= 1 && height >= 1) { "Invalid dimensions: ${width}x$height" }
        val count = Math.multiplyExact(width, height)
        require(src.size >= count && dst.size >= count) { "Buffers too small for ${width}x$height" }
        if (radiusPx < 0.5) {
            if (src !== dst) System.arraycopy(src, 0, dst, 0, count)
            return
        }
        val kernel = designKernel(radiusPx)
        convolvePlaneWithKernel(src, dst, width, height, kernel, scratch, threads, clampNegative)
    }

    /**
     * Applies 2-component complex separable circular disk bokeh to planar linear RGB buffers.
     * Supports in-place execution (`dstR === srcR`, etc.).
     */
    fun convolvePlanarRgb(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        width: Int,
        height: Int,
        radiusPx: Double,
        scratch: Scratch = Scratch(),
        threads: Int = 1,
        clampNegative: Boolean = true,
    ) {
        require(width >= 1 && height >= 1) { "Invalid dimensions: ${width}x$height" }
        val count = Math.multiplyExact(width, height)
        require(
            srcR.size >= count && srcG.size >= count && srcB.size >= count &&
                dstR.size >= count && dstG.size >= count && dstB.size >= count,
        ) { "RGB buffers too small for ${width}x$height" }
        if (radiusPx < 0.5) {
            if (srcR !== dstR) System.arraycopy(srcR, 0, dstR, 0, count)
            if (srcG !== dstG) System.arraycopy(srcG, 0, dstG, 0, count)
            if (srcB !== dstB) System.arraycopy(srcB, 0, dstB, 0, count)
            return
        }
        val kernel = designKernel(radiusPx)
        convolvePlaneWithKernel(srcR, dstR, width, height, kernel, scratch, threads, clampNegative)
        convolvePlaneWithKernel(srcG, dstG, width, height, kernel, scratch, threads, clampNegative)
        convolvePlaneWithKernel(srcB, dstB, width, height, kernel, scratch, threads, clampNegative)
    }

    /**
     * Applies 2-component complex separable circular disk bokeh using a precomputed [kernel].
     */
    fun convolvePlaneWithKernel(
        src: FloatArray,
        dst: FloatArray,
        width: Int,
        height: Int,
        kernel: Kernel,
        scratch: Scratch = Scratch(),
        threads: Int = 1,
        clampNegative: Boolean = true,
    ) {
        val count = width * height
        scratch.ensureCapacity(count)
        val c0r = scratch.c0r
        val c0i = scratch.c0i
        val c1r = scratch.c1r
        val c1i = scratch.c1i
        val effThreads = if (threads > 1 && count >= PARALLEL_PIXEL_THRESHOLD) threads else 1

        if (effThreads <= 1) {
            horizontalPassRange(src, c0r, c0i, c1r, c1i, width, 0, height, kernel)
            verticalRecombineRange(c0r, c0i, c1r, c1i, dst, width, height, 0, height, kernel, clampNegative)
        } else {
            RecursiveIirGaussian.parallelStripes(height, effThreads, minChunk = 8) { y0, y1 ->
                horizontalPassRange(src, c0r, c0i, c1r, c1i, width, y0, y1, kernel)
            }
            RecursiveIirGaussian.parallelStripes(height, effThreads, minChunk = 8) { y0, y1 ->
                verticalRecombineRange(c0r, c0i, c1r, c1i, dst, width, height, y0, y1, kernel, clampNegative)
            }
        }
    }

    private fun horizontalPassRange(
        src: FloatArray,
        out0r: FloatArray,
        out0i: FloatArray,
        out1r: FloatArray,
        out1i: FloatArray,
        width: Int,
        yStart: Int,
        yEnd: Int,
        k: Kernel,
    ) {
        val halfW = k.halfWidth
        val h0r = k.h0r
        val h0i = k.h0i
        val h1r = k.h1r
        val h1i = k.h1i
        val h0r0 = h0r[0]
        val h0i0 = h0i[0]
        val h1r0 = h1r[0]
        val h1i0 = h1i[0]
        val maxX = width - 1

        val acc0r = FloatArray(TILE_WIDTH)
        val acc0i = FloatArray(TILE_WIDTH)
        val acc1r = FloatArray(TILE_WIDTH)
        val acc1i = FloatArray(TILE_WIDTH)

        val interiorStart = min(halfW, width)
        val interiorEnd = max(interiorStart, width - halfW)

        for (y in yStart until yEnd) {
            val row = y * width

            // Left border [0, interiorStart)
            for (x in 0 until interiorStart) {
                val center = src[row + x]
                var a0r = center * h0r0
                var a0i = center * h0i0
                var a1r = center * h1r0
                var a1i = center * h1i0
                for (m in 1..halfW) {
                    val lx = if (x - m < 0) 0 else x - m
                    val rx = if (x + m > maxX) maxX else x + m
                    val s = src[row + lx] + src[row + rx]
                    a0r += s * h0r[m]
                    a0i += s * h0i[m]
                    a1r += s * h1r[m]
                    a1i += s * h1i[m]
                }
                val idx = row + x
                out0r[idx] = a0r
                out0i[idx] = a0i
                out1r[idx] = a1r
                out1i[idx] = a1i
            }

            // Interior full tiles (constant TILE_WIDTH for C2 SuperWord SIMD vectorization)
            var x0 = interiorStart
            while (x0 + TILE_WIDTH <= interiorEnd) {
                val base = row + x0
                for (j in 0 until TILE_WIDTH) {
                    val v = src[base + j]
                    acc0r[j] = v * h0r0
                    acc0i[j] = v * h0i0
                    acc1r[j] = v * h1r0
                    acc1i[j] = v * h1i0
                }
                for (m in 1..halfW) {
                    val k0r = h0r[m]
                    val k0i = h0i[m]
                    val k1r = h1r[m]
                    val k1i = h1i[m]
                    val lBase = base - m
                    val rBase = base + m
                    for (j in 0 until TILE_WIDTH) {
                        val s = src[lBase + j] + src[rBase + j]
                        acc0r[j] += s * k0r
                        acc0i[j] += s * k0i
                        acc1r[j] += s * k1r
                        acc1i[j] += s * k1i
                    }
                }
                System.arraycopy(acc0r, 0, out0r, base, TILE_WIDTH)
                System.arraycopy(acc0i, 0, out0i, base, TILE_WIDTH)
                System.arraycopy(acc1r, 0, out1r, base, TILE_WIDTH)
                System.arraycopy(acc1i, 0, out1i, base, TILE_WIDTH)
                x0 += TILE_WIDTH
            }
            if (x0 < interiorEnd) {
                val tileW = interiorEnd - x0
                val base = row + x0
                for (j in 0 until tileW) {
                    val v = src[base + j]
                    acc0r[j] = v * h0r0
                    acc0i[j] = v * h0i0
                    acc1r[j] = v * h1r0
                    acc1i[j] = v * h1i0
                }
                for (m in 1..halfW) {
                    val k0r = h0r[m]
                    val k0i = h0i[m]
                    val k1r = h1r[m]
                    val k1i = h1i[m]
                    val lBase = base - m
                    val rBase = base + m
                    for (j in 0 until tileW) {
                        val s = src[lBase + j] + src[rBase + j]
                        acc0r[j] += s * k0r
                        acc0i[j] += s * k0i
                        acc1r[j] += s * k1r
                        acc1i[j] += s * k1i
                    }
                }
                System.arraycopy(acc0r, 0, out0r, base, tileW)
                System.arraycopy(acc0i, 0, out0i, base, tileW)
                System.arraycopy(acc1r, 0, out1r, base, tileW)
                System.arraycopy(acc1i, 0, out1i, base, tileW)
            }

            // Right border [interiorEnd, width)
            for (x in interiorEnd until width) {
                val center = src[row + x]
                var a0r = center * h0r0
                var a0i = center * h0i0
                var a1r = center * h1r0
                var a1i = center * h1i0
                for (m in 1..halfW) {
                    val lx = if (x - m < 0) 0 else x - m
                    val rx = if (x + m > maxX) maxX else x + m
                    val s = src[row + lx] + src[row + rx]
                    a0r += s * h0r[m]
                    a0i += s * h0i[m]
                    a1r += s * h1r[m]
                    a1i += s * h1i[m]
                }
                val idx = row + x
                out0r[idx] = a0r
                out0i[idx] = a0i
                out1r[idx] = a1r
                out1i[idx] = a1i
            }
        }
    }

    private fun verticalRecombineRange(
        c0r: FloatArray,
        c0i: FloatArray,
        c1r: FloatArray,
        c1i: FloatArray,
        dst: FloatArray,
        width: Int,
        height: Int,
        yStart: Int,
        yEnd: Int,
        k: Kernel,
        clampNegative: Boolean,
    ) {
        val halfW = k.halfWidth
        val v0r = k.v0r
        val v0i = k.v0i
        val v1r = k.v1r
        val v1i = k.v1i
        val w0r0 = v0r[0]
        val w0i0 = v0i[0]
        val w1r0 = v1r[0]
        val w1i0 = v1i[0]
        val maxY = height - 1

        val acc = FloatArray(TILE_WIDTH)

        for (y in yStart until yEnd) {
            val dstRow = y * width
            var x0 = 0
            while (x0 + TILE_WIDTH <= width) {
                val cBase = dstRow + x0
                for (j in 0 until TILE_WIDTH) {
                    val idx = cBase + j
                    acc[j] = c0r[idx] * w0r0 + c0i[idx] * w0i0 + c1r[idx] * w1r0 + c1i[idx] * w1i0
                }
                for (n in 1..halfW) {
                    val topY = if (y - n < 0) 0 else y - n
                    val botY = if (y + n > maxY) maxY else y + n
                    val topBase = topY * width + x0
                    val botBase = botY * width + x0
                    val k0r = v0r[n]
                    val k0i = v0i[n]
                    val k1r = v1r[n]
                    val k1i = v1i[n]
                    for (j in 0 until TILE_WIDTH) {
                        val tIdx = topBase + j
                        val bIdx = botBase + j
                        acc[j] += (c0r[tIdx] + c0r[bIdx]) * k0r +
                            (c0i[tIdx] + c0i[bIdx]) * k0i +
                            (c1r[tIdx] + c1r[bIdx]) * k1r +
                            (c1i[tIdx] + c1i[bIdx]) * k1i
                    }
                }
                if (clampNegative) {
                    for (j in 0 until TILE_WIDTH) {
                        val v = acc[j]
                        dst[cBase + j] = if (v > 0f) v else 0f
                    }
                } else {
                    System.arraycopy(acc, 0, dst, cBase, TILE_WIDTH)
                }
                x0 += TILE_WIDTH
            }
            if (x0 < width) {
                val tileW = width - x0
                val cBase = dstRow + x0
                for (j in 0 until tileW) {
                    val idx = cBase + j
                    acc[j] = c0r[idx] * w0r0 + c0i[idx] * w0i0 + c1r[idx] * w1r0 + c1i[idx] * w1i0
                }
                for (n in 1..halfW) {
                    val topY = if (y - n < 0) 0 else y - n
                    val botY = if (y + n > maxY) maxY else y + n
                    val topBase = topY * width + x0
                    val botBase = botY * width + x0
                    val k0r = v0r[n]
                    val k0i = v0i[n]
                    val k1r = v1r[n]
                    val k1i = v1i[n]
                    for (j in 0 until tileW) {
                        val tIdx = topBase + j
                        val bIdx = botBase + j
                        acc[j] += (c0r[tIdx] + c0r[bIdx]) * k0r +
                            (c0i[tIdx] + c0i[bIdx]) * k0i +
                            (c1r[tIdx] + c1r[bIdx]) * k1r +
                            (c1i[tIdx] + c1i[bIdx]) * k1i
                    }
                }
                if (clampNegative) {
                    for (j in 0 until tileW) {
                        val v = acc[j]
                        dst[cBase + j] = if (v > 0f) v else 0f
                    }
                } else {
                    System.arraycopy(acc, 0, dst, cBase, tileW)
                }
            }
        }
    }

    /**
     * Exact O(R^2) 2D circular disk gather convolution matching `CpuOpticalPipeline`'s
     * anti-aliased circular aperture weight `clamp(R + 0.5 - hypot(dx, dy), 0, 1)` with
     * precomputed disk offsets/weights (strongest possible O(R^2) baseline for fair A/B testing).
     */
    internal fun referenceDiskGather2d(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        width: Int,
        height: Int,
        radiusPx: Double,
        threads: Int = 1,
    ) {
        val radInt = ceil(radiusPx).toInt().coerceAtLeast(1)
        val outerLimit = radiusPx + 0.5
        val outerLimitSq = outerLimit * outerLimit

        val rowCount = radInt * 2 + 1
        val maxDxPerRow = IntArray(rowCount)
        val rowWeightOffsets = IntArray(rowCount)
        val weightList = ArrayList<Float>((3.5 * radiusPx * radiusPx).toInt() + 16)
        var totalWeight = 0.0
        for (dy in -radInt..radInt) {
            val ri = dy + radInt
            rowWeightOffsets[ri] = weightList.size
            val remSq = outerLimitSq - dy * dy
            if (remSq < 0.0) {
                maxDxPerRow[ri] = -1
                continue
            }
            val maxDx = floor(sqrt(remSq)).toInt()
            maxDxPerRow[ri] = maxDx
            for (dx in -maxDx..maxDx) {
                val dist = sqrt((dx * dx + dy * dy).toDouble())
                val w = (outerLimit - dist).coerceIn(0.0, 1.0)
                weightList.add(w.toFloat())
                totalWeight += w
            }
        }
        val invTotal = (1.0 / totalWeight).toFloat()
        val weights = FloatArray(weightList.size) { i -> weightList[i] * invTotal }

        val maxX = width - 1
        val maxY = height - 1
        val effThreads = if (threads > 1 && width * height >= PARALLEL_PIXEL_THRESHOLD) threads else 1

        RecursiveIirGaussian.parallelStripes(height, effThreads, minChunk = 8) { y0, y1 ->
            for (y in y0 until y1) {
                val outRow = y * width
                for (x in 0 until width) {
                    var sumR = 0f
                    var sumG = 0f
                    var sumB = 0f
                    val interiorX = x >= radInt && x + radInt <= maxX
                    for (dy in -radInt..radInt) {
                        val ri = dy + radInt
                        val maxDx = maxDxPerRow[ri]
                        if (maxDx < 0) continue
                        val ny = (y + dy).coerceIn(0, maxY)
                        val nRow = ny * width
                        var wIdx = rowWeightOffsets[ri]
                        if (interiorX) {
                            var nx = nRow + x - maxDx
                            val nxEnd = nRow + x + maxDx
                            while (nx <= nxEnd) {
                                val w = weights[wIdx++]
                                sumR += srcR[nx] * w
                                sumG += srcG[nx] * w
                                sumB += srcB[nx] * w
                                nx++
                            }
                        } else {
                            for (dx in -maxDx..maxDx) {
                                val nx = (x + dx).coerceIn(0, maxX)
                                val idx = nRow + nx
                                val w = weights[wIdx++]
                                sumR += srcR[idx] * w
                                sumG += srcG[idx] * w
                                sumB += srcB[idx] * w
                            }
                        }
                    }
                    val outIdx = outRow + x
                    dstR[outIdx] = sumR
                    dstG[outIdx] = sumG
                    dstB[outIdx] = sumB
                }
            }
        }
    }
}
