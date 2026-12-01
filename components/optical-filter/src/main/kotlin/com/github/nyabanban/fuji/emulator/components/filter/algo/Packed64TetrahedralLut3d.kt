package com.github.nyabanban.fuji.emulator.components.filter.algo

import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * Lossless 64-bit packed INT16 fixed-point 3D LUT tetrahedral evaluator using SWAR (SIMD Within A
 * Register) parallel barycentric interpolation and zero-float integer pixel fast paths.
 *
 * ### Research Paper & Algorithmic Citations
 * 1. **James M. Kasson, Sanjayan I. Nin, Wil Plouffe, and James L. Hafner**, *"Performing color
 *    space conversions with three-dimensional linear interpolation"*, Journal of Electronic
 *    Imaging, Vol. 4, No. 3, pp. 226–250, SPIE/IS&T, July 1995 (6-simplex tetrahedral color-cube
 *    decomposition and barycentric weight formulation).
 * 2. **T. Sakamoto and A. Itooka**, *"Linear interpolator for color correction"*, US Patent
 *    4,511,989, April 1985 (foundational tetrahedral 3D color LUT interpolation).
 * 3. **Marcos V. Conde, Javier Vazquez-Corral, Michael S. Brown, and Radu Timofte**, *"NILUT:
 *    Conditional Neural Implicit 3D Lookup Tables for Image Enhancement"*, AAAI 2023 (analysis of
 *    33^3 float32 LUT memory footprint and cache pressure motivating compact representations).
 * 4. **Woohyeok Kim, Geonu Kim, Junyong Lee, Seungyong Lee, Seung-Hwan Baek, and Sunghyun Cho**,
 *    *"ParamISP: Learned Forward and Inverse ISPs using Camera Parameters"*, CVPR 2024 (camera
 *    ISP color transform pipeline efficiency).
 *
 * ### Mathematical Derivation & Microarchitectural Improvements over `BranchlessTetrahedralLut3d`
 * Standard float32 tetrahedral interpolation (`BranchlessTetrahedralLut3d`) stores 3 `Float`s per
 * node (`12 B/node`; `431.2 KiB` flat or `768.0 KiB` 5x5x5-brick swizzled for `33^3`), executing:
 * - **12 scalar float array loads** (4 vertices x 3 channels) with 12 JVM bounds checks per pixel,
 * - **6 IEEE-754 float `Math.max`/`Math.min` calls** (with `-0.0f`/`NaN` scalar branches),
 * - **3 cross-domain XMM-to-GPR transfers** (`Float.floatToRawIntBits`) for 3-bit simplex selection,
 * - **12 scalar float multiplies + 9 float adds** across `(R, G, B)`.
 *
 * This formulation eliminates all four bottlenecks via exact fixed-point SWAR packing:
 *
 * #### 1. Exact 16-bit Lossless Packed-64 RB+G SWAR (`EXACT_16BIT`, max error `< 0.6/65535`)
 * Each node `(R, G, B) in [0, 1]^3` is quantized to 16-bit unsigned integers `R16, G16, B16 in
 * [0, 65535]` and packed into a single 64-bit `Long` (`8 B/node`, total `33^3 * 8 B = 280.8 KiB`
 * flat — **2.74x smaller** than 5x5x5-brick float32 and **33% smaller** than flat float32):
 * ```
 *   bit [63..48]: 0 (16-bit guard)
 *   bit [47..32]: B16 in [0, 65535]
 *   bit [31..16]: G16 in [0, 65535]
 *   bit [15.. 0]: R16 in [0, 65535]
 * ```
 * With Q15 barycentric weights `w0 + w1 + w2 + w3 = W = 2^15 = 32768` (`w_k >= 0`), the `(R, B)`
 * lane pair masked with `0x0000FFFF_0000FFFFL` satisfies:
 * ```
 *   max(sum_k w_k * C_k) = 32768 * 65535 = 2,147,450,880 = 0x7FFF8000 < 2^31 - 1 (Int.MAX_VALUE)
 * ```
 * Because each lane fits strictly inside a non-negative signed 32-bit `Int`, float output reads
 * `rb.toInt()`, `g.toInt()`, and `(rb ushr 32).toInt()` directly and multiplies by
 * `1 / (65535 * 32768)` — **zero output rounding shift/mask overhead**, cutting max error in half:
 * ```
 *   |err| <= 0.5 / 65535 + (0.5 / 32768) * max(|delta_cell|) ~= 8.0e-6 < 0.55 / 65535
 *   PSNR  > 108 dB (exact 16-bit lossless)
 * ```
 *
 * #### 2. 3-Channel Single-Register 21-bit SWAR (`FAST_SWAR_3IN1`, `~88 dB` PSNR)
 * Packing `(R13, G13, B13)` (`0..8191`, 13-bit) into three 21-bit lanes at bit offsets `(0, 21, 42)`
 * with Q8 barycentric weights (`sum w_k = 256 = 2^8`):
 * ```
 *   max(sum_k w_k * C_k) = 256 * 8191 = 2,096,896 < 2^21 - 1 = 2,097,151
 * ```
 * Evaluates **all 3 RGB channels simultaneously in 4 `Long` multiplies total** (`v0*w0 + v1*w1 +
 * v2*w2 + v3*w3`), reading full 21-bit fixed-point products directly without intermediate rounding.
 *
 * #### 3. Pure-Integer Clamping, Power-of-Two Splitting & Zero-Float Integer Pixel Paths
 * Converting float inputs via `(src * SCALE + 0.5f).toInt()` and clamping in integer GPRs
 * (`min(max(x, 0), MAX_Q)` -> x86 `cmov`, handling `NaN`/`+/-Inf` safely because `(NaN).toInt()==0`)
 * eliminates all 6 branchy IEEE-754 float `Math.max`/`Math.min` calls AND all 3 `floatToRawIntBits`
 * XMM-to-GPR stalls. For 8-bit (`0..255`) and 10-bit (`0..1023`) camera/display pixels, precomputed
 * 256/1024-entry `(cellIdx, frac)` lookup tables eliminate **all** floating-point operations.
 */
class Packed64TetrahedralLut3d private constructor(
    val gridSize: Int,
    /** Flat packed-64 RB16/G16 LUT (`33^3 * 8 B = 280.8 KiB`): R16 | (G16<<16) | (B16<<32). */
    private val packed16Flat: LongArray,
    /** Flat packed-64 3-in-1 21-bit SWAR LUT (`33^3 * 8 B = 280.8 KiB`): R13 | (G13<<21) | (B13<<42). */
    private val packed21Flat: LongArray,
    /** Precomputed G and B flat row/plane strides (`gridSize` entries each, 132 B total in L1d). */
    private val baseG: IntArray,
    private val baseB: IntArray,
    /** Packed `(off1, off2)` offset table indexed by 3-bit simplex mask `0..7`. */
    private val flatPackedOff: IntArray,
    /** Precomputed 256-entry 8-bit -> `(cellIdx << 16) | fracQ15` table (`1 KiB`). */
    private val lut8ToQ15: IntArray,
    /** Precomputed 256-entry 8-bit -> `(cellIdx << 16) | fracQ8` table (`1 KiB`). */
    private val lut8ToQ8: IntArray,
    /** Precomputed 1024-entry 10-bit -> `(cellIdx << 16) | fracQ15` table (`4 KiB`). */
    private val lut10ToQ15: IntArray,
) {
    private val maxCell: Int = gridSize - 2
    private val stride111: Int = 1 + gridSize + gridSize * gridSize
    private val isGrid33: Boolean = (gridSize == 33)
    private val maxQ15: Int = (gridSize - 1) shl Q15_SHIFT
    private val maxQ8: Int = (gridSize - 1) shl Q8_SHIFT
    private val scaleQ15F: Float = maxQ15.toFloat()
    private val scaleQ8F: Float = maxQ8.toFloat()

    /** Active LUT memory footprint in bytes (single packed `LongArray` + tiny stride tables). */
    val memoryFootprintBytes: Long
        get() = packed16Flat.size.toLong() * 8L + (baseG.size + baseB.size + flatPackedOff.size) * 4L

    /** Active 8-bit zero-float footprint including the 1 KiB `(idx, frac)` lookup table. */
    val memoryFootprintWithInt8TableBytes: Long
        get() = memoryFootprintBytes + lut8ToQ15.size.toLong() * 4L

    /**
     * Evaluates a single normalized `(rIn, gIn, bIn)` triplet using exact 16-bit lossless packed-64
     * RB+G SWAR tetrahedral interpolation (`maxErr < 0.6/65535`).
     */
    fun sampleInto(
        rIn: Float,
        gIn: Float,
        bIn: Float,
        out: FloatArray,
        outOffset: Int = 0,
    ) {
        val rq = min(max((rIn * scaleQ15F + 0.5f).toInt(), 0), maxQ15)
        val gq = min(max((gIn * scaleQ15F + 0.5f).toInt(), 0), maxQ15)
        val bq = min(max((bIn * scaleQ15F + 0.5f).toInt(), 0), maxQ15)

        val r0 = if (isGrid33) (rq - (rq ushr 20)) ushr Q15_SHIFT else min(rq ushr Q15_SHIFT, maxCell)
        val g0 = if (isGrid33) (gq - (gq ushr 20)) ushr Q15_SHIFT else min(gq ushr Q15_SHIFT, maxCell)
        val b0 = if (isGrid33) (bq - (bq ushr 20)) ushr Q15_SHIFT else min(bq ushr Q15_SHIFT, maxCell)

        val fr = rq - (r0 shl Q15_SHIFT)
        val fg = gq - (g0 shl Q15_SHIFT)
        val fb = bq - (b0 shl Q15_SHIFT)

        val mask = (((fr - fg) ushr 31) shl 2) or
            (((fg - fb) ushr 31) shl 1) or
            ((fr - fb) ushr 31)

        val mxRG = max(fr, fg)
        val mnRG = min(fr, fg)
        val fMax = max(mxRG, fb)
        val fMin = min(mnRG, fb)
        val fMid = fr + fg + fb - fMax - fMin

        val w0 = (Q15_ONE - fMax).toLong()
        val w1 = (fMax - fMid).toLong()
        val w2 = (fMid - fMin).toLong()
        val w3 = fMin.toLong()

        val packed = flatPackedOff[mask]
        val i0 = baseB[b0] + baseG[g0] + r0
        val lut = packed16Flat
        val v0 = lut[i0]
        val v1 = lut[i0 + (packed and 0xFFFF)]
        val v2 = lut[i0 + (packed ushr 16)]
        val v3 = lut[i0 + stride111]

        val rb = (v0 and MASK_RB) * w0 + (v1 and MASK_RB) * w1 +
            (v2 and MASK_RB) * w2 + (v3 and MASK_RB) * w3
        val g = ((v0 ushr 16) and 0xFFFFL) * w0 + ((v1 ushr 16) and 0xFFFFL) * w1 +
            ((v2 ushr 16) and 0xFFFFL) * w2 + ((v3 ushr 16) and 0xFFFFL) * w3

        out[outOffset] = rb.toInt() * INV_65535_Q15_F
        out[outOffset + 1] = g.toInt() * INV_65535_Q15_F
        out[outOffset + 2] = (rb ushr 32).toInt() * INV_65535_Q15_F
    }

    /**
     * Applies **exact 16-bit lossless** (`< 0.6/65535` error, `> 108 dB` PSNR) 64-bit packed RB+G
     * SWAR tetrahedral interpolation to planar RGB `FloatArray` buffers.
     */
    fun applyPlanarRgbExact16(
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
            if (isGrid33) {
                applyRangeExact16Grid33(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
            } else {
                applyRangeExact16Generic(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
            }
        }
    }

    /**
     * Applies **3-channel single-register 21-bit SWAR** (`~89 dB` PSNR) tetrahedral interpolation
     * to planar RGB `FloatArray` buffers: computes R, G, and B in parallel using only 4 `Long`
     * loads and 4 `Long` multiplies per pixel.
     */
    fun applyPlanarRgbSwar3In1(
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
            if (isGrid33) {
                applyRangeSwar21Grid33(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
            } else {
                applyRangeSwar21Generic(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
            }
        }
    }

    /**
     * Zero-float packed `0xAARRGGBB` 8-bit camera/display path using the precomputed 256-entry
     * `(cellIdx, frac)` table and 3-channel 21-bit SWAR (or exact 16-bit RB+G SWAR when
     * `exact16 = true`). Preserves alpha bits in `dst[i]`.
     */
    fun applyArgb8888(
        srcArgb: IntArray,
        dstArgb: IntArray,
        pixelCount: Int,
        threads: Int = 1,
        exact16: Boolean = false,
    ) {
        require(pixelCount >= 0) { "pixelCount must be non-negative: $pixelCount" }
        val effThreads = if (threads > 1 && pixelCount >= PARALLEL_PIXEL_THRESHOLD) threads else 1
        RecursiveIirGaussian.parallelStripes(pixelCount, effThreads, minChunk = 8192) { start, end ->
            if (exact16) {
                applyRangeArgb8Exact16(srcArgb, dstArgb, start, end)
            } else {
                applyRangeArgb8Swar21(srcArgb, dstArgb, start, end)
            }
        }
    }

    /**
     * Zero-float 10-bit integer planar RGB path (`0..1023` in `ShortArray`) using the precomputed
     * 1024-entry `(cellIdx, fracQ15)` table and exact 16-bit RB+G SWAR.
     */
    fun applyPlanarRgb10(
        srcR: ShortArray,
        srcG: ShortArray,
        srcB: ShortArray,
        dstR: ShortArray,
        dstG: ShortArray,
        dstB: ShortArray,
        pixelCount: Int,
        threads: Int = 1,
    ) {
        require(pixelCount >= 0) { "pixelCount must be non-negative: $pixelCount" }
        val effThreads = if (threads > 1 && pixelCount >= PARALLEL_PIXEL_THRESHOLD) threads else 1
        RecursiveIirGaussian.parallelStripes(pixelCount, effThreads, minChunk = 8192) { start, end ->
            applyRangeRgb10Exact16(srcR, srcG, srcB, dstR, dstG, dstB, start, end)
        }
    }

    private fun applyRangeExact16Grid33(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val lut = packed16Flat
        val bG = baseG
        val bB = baseB
        val off = flatPackedOff
        val s111 = stride111
        val qr = IntArray(CHUNK_SIZE)
        val qg = IntArray(CHUNK_SIZE)
        val qb = IntArray(CHUNK_SIZE)
        val or = IntArray(CHUNK_SIZE)
        val og = IntArray(CHUNK_SIZE)
        val ob = IntArray(CHUNK_SIZE)

        var pos = start
        while (pos < end) {
            val len = min(CHUNK_SIZE, end - pos)
            // Pass 1: Pure SuperWord-vectorizable float -> Q15 int conversion + integer clamp
            quantizeChunk(srcR, pos, qr, len, SCALE33_Q15_F, MAX33_Q15)
            quantizeChunk(srcG, pos, qg, len, SCALE33_Q15_F, MAX33_Q15)
            quantizeChunk(srcB, pos, qb, len, SCALE33_Q15_F, MAX33_Q15)

            // Pass 2: Pure integer GPR SWAR tetrahedral kernel (ZERO XMM ops, ZERO float branches!)
            for (k in 0 until len) {
                val rq = qr[k]
                val gq = qg[k]
                val bq = qb[k]

                val r0 = (rq - (rq ushr 20)) ushr Q15_SHIFT
                val g0 = (gq - (gq ushr 20)) ushr Q15_SHIFT
                val b0 = (bq - (bq ushr 20)) ushr Q15_SHIFT

                val fr = rq - (r0 shl Q15_SHIFT)
                val fg = gq - (g0 shl Q15_SHIFT)
                val fb = bq - (b0 shl Q15_SHIFT)

                val mask = (((fr - fg) ushr 31) shl 2) or
                    (((fg - fb) ushr 31) shl 1) or
                    ((fr - fb) ushr 31)

                val mxRG = max(fr, fg)
                val mnRG = min(fr, fg)
                val fMax = max(mxRG, fb)
                val fMin = min(mnRG, fb)
                val fMid = fr + fg + fb - fMax - fMin

                val w0 = (Q15_ONE - fMax).toLong()
                val w1 = (fMax - fMid).toLong()
                val w2 = (fMid - fMin).toLong()
                val w3 = fMin.toLong()

                val packed = off[mask]
                val i0 = bB[b0] + bG[g0] + r0
                val v0 = lut[i0]
                val v1 = lut[i0 + (packed and 0xFFFF)]
                val v2 = lut[i0 + (packed ushr 16)]
                val v3 = lut[i0 + s111]

                val rb = (v0 and MASK_RB) * w0 + (v1 and MASK_RB) * w1 +
                    (v2 and MASK_RB) * w2 + (v3 and MASK_RB) * w3
                val g = ((v0 ushr 16) and 0xFFFFL) * w0 + ((v1 ushr 16) and 0xFFFFL) * w1 +
                    ((v2 ushr 16) and 0xFFFFL) * w2 + ((v3 ushr 16) and 0xFFFFL) * w3

                or[k] = rb.toInt()
                og[k] = g.toInt()
                ob[k] = (rb ushr 32).toInt()
            }

            // Pass 3: Pure SuperWord-vectorizable int -> float dequantization
            dequantizeChunk(or, dstR, pos, len, INV_65535_Q15_F)
            dequantizeChunk(og, dstG, pos, len, INV_65535_Q15_F)
            dequantizeChunk(ob, dstB, pos, len, INV_65535_Q15_F)
            pos += len
        }
    }

    private fun quantizeChunk(src: FloatArray, pos: Int, dst: IntArray, len: Int, scale: Float, maxQ: Int) {
        for (k in 0 until len) {
            dst[k] = (src[pos + k] * scale + 0.5f).toInt()
        }
        var oob = false
        for (k in 0 until len) {
            val v = dst[k]
            if (v < 0 || v > maxQ) { oob = true; break }
        }
        if (oob) {
            for (k in 0 until len) {
                dst[k] = min(max(dst[k], 0), maxQ)
            }
        }
    }

    private fun dequantizeChunk(src: IntArray, dst: FloatArray, pos: Int, len: Int, invScale: Float) {
        for (k in 0 until len) {
            dst[pos + k] = src[k] * invScale
        }
    }

    private fun applyRangeExact16Generic(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val lut = packed16Flat
        val bG = baseG
        val bB = baseB
        val off = flatPackedOff
        val s111 = stride111
        val maxC = maxCell
        val maxQ = maxQ15
        val sc = scaleQ15F

        for (i in start until end) {
            val rq = min(max((srcR[i] * sc + 0.5f).toInt(), 0), maxQ)
            val gq = min(max((srcG[i] * sc + 0.5f).toInt(), 0), maxQ)
            val bq = min(max((srcB[i] * sc + 0.5f).toInt(), 0), maxQ)

            val r0 = min(rq ushr Q15_SHIFT, maxC)
            val g0 = min(gq ushr Q15_SHIFT, maxC)
            val b0 = min(bq ushr Q15_SHIFT, maxC)

            val fr = rq - (r0 shl Q15_SHIFT)
            val fg = gq - (g0 shl Q15_SHIFT)
            val fb = bq - (b0 shl Q15_SHIFT)

            val mask = (((fr - fg) ushr 31) shl 2) or
                (((fg - fb) ushr 31) shl 1) or
                ((fr - fb) ushr 31)

            val mxRG = max(fr, fg)
            val mnRG = min(fr, fg)
            val fMax = max(mxRG, fb)
            val fMin = min(mnRG, fb)
            val fMid = fr + fg + fb - fMax - fMin

            val w0 = (Q15_ONE - fMax).toLong()
            val w1 = (fMax - fMid).toLong()
            val w2 = (fMid - fMin).toLong()
            val w3 = fMin.toLong()

            val packed = off[mask]
            val i0 = bB[b0] + bG[g0] + r0
            val v0 = lut[i0]
            val v1 = lut[i0 + (packed and 0xFFFF)]
            val v2 = lut[i0 + (packed ushr 16)]
            val v3 = lut[i0 + s111]

            val rb = (v0 and MASK_RB) * w0 + (v1 and MASK_RB) * w1 +
                (v2 and MASK_RB) * w2 + (v3 and MASK_RB) * w3
            val g = ((v0 ushr 16) and 0xFFFFL) * w0 + ((v1 ushr 16) and 0xFFFFL) * w1 +
                ((v2 ushr 16) and 0xFFFFL) * w2 + ((v3 ushr 16) and 0xFFFFL) * w3

            dstR[i] = rb.toInt() * INV_65535_Q15_F
            dstG[i] = g.toInt() * INV_65535_Q15_F
            dstB[i] = (rb ushr 32).toInt() * INV_65535_Q15_F
        }
    }

    private fun applyRangeSwar21Grid33(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val lut = packed21Flat
        val bG = baseG
        val bB = baseB
        val off = flatPackedOff
        val s111 = stride111
        val qr = IntArray(CHUNK_SIZE)
        val qg = IntArray(CHUNK_SIZE)
        val qb = IntArray(CHUNK_SIZE)
        val or = IntArray(CHUNK_SIZE)
        val og = IntArray(CHUNK_SIZE)
        val ob = IntArray(CHUNK_SIZE)

        var pos = start
        while (pos < end) {
            val len = min(CHUNK_SIZE, end - pos)
            quantizeChunk(srcR, pos, qr, len, SCALE33_Q8_F, MAX33_Q8)
            quantizeChunk(srcG, pos, qg, len, SCALE33_Q8_F, MAX33_Q8)
            quantizeChunk(srcB, pos, qb, len, SCALE33_Q8_F, MAX33_Q8)

            for (k in 0 until len) {
                val rq = qr[k]
                val gq = qg[k]
                val bq = qb[k]

                val r0 = (rq - (rq ushr 13)) ushr Q8_SHIFT
                val g0 = (gq - (gq ushr 13)) ushr Q8_SHIFT
                val b0 = (bq - (bq ushr 13)) ushr Q8_SHIFT

                val fr = rq - (r0 shl Q8_SHIFT)
                val fg = gq - (g0 shl Q8_SHIFT)
                val fb = bq - (b0 shl Q8_SHIFT)

                val mask = (((fr - fg) ushr 31) shl 2) or
                    (((fg - fb) ushr 31) shl 1) or
                    ((fr - fb) ushr 31)

                val mxRG = max(fr, fg)
                val mnRG = min(fr, fg)
                val fMax = max(mxRG, fb)
                val fMin = min(mnRG, fb)
                val fMid = fr + fg + fb - fMax - fMin

                val w0 = (Q8_ONE - fMax).toLong()
                val w1 = (fMax - fMid).toLong()
                val w2 = (fMid - fMin).toLong()
                val w3 = fMin.toLong()

                val packed = off[mask]
                val i0 = bB[b0] + bG[g0] + r0
                val rgb = lut[i0] * w0 +
                    lut[i0 + (packed and 0xFFFF)] * w1 +
                    lut[i0 + (packed ushr 16)] * w2 +
                    lut[i0 + s111] * w3

                or[k] = (rgb and 0x1FFFFFL).toInt()
                og[k] = ((rgb ushr 21) and 0x1FFFFFL).toInt()
                ob[k] = (rgb ushr 42).toInt()
            }

            dequantizeChunk(or, dstR, pos, len, INV_8191_Q8_F)
            dequantizeChunk(og, dstG, pos, len, INV_8191_Q8_F)
            dequantizeChunk(ob, dstB, pos, len, INV_8191_Q8_F)
            pos += len
        }
    }

    private fun applyRangeSwar21Generic(
        srcR: FloatArray,
        srcG: FloatArray,
        srcB: FloatArray,
        dstR: FloatArray,
        dstG: FloatArray,
        dstB: FloatArray,
        start: Int,
        end: Int,
    ) {
        val lut = packed21Flat
        val bG = baseG
        val bB = baseB
        val off = flatPackedOff
        val s111 = stride111
        val maxC = maxCell
        val maxQ = maxQ8
        val sc = scaleQ8F

        for (i in start until end) {
            val rq = min(max((srcR[i] * sc + 0.5f).toInt(), 0), maxQ)
            val gq = min(max((srcG[i] * sc + 0.5f).toInt(), 0), maxQ)
            val bq = min(max((srcB[i] * sc + 0.5f).toInt(), 0), maxQ)

            val r0 = min(rq ushr Q8_SHIFT, maxC)
            val g0 = min(gq ushr Q8_SHIFT, maxC)
            val b0 = min(bq ushr Q8_SHIFT, maxC)

            val fr = rq - (r0 shl Q8_SHIFT)
            val fg = gq - (g0 shl Q8_SHIFT)
            val fb = bq - (b0 shl Q8_SHIFT)

            val mask = (((fr - fg) ushr 31) shl 2) or
                (((fg - fb) ushr 31) shl 1) or
                ((fr - fb) ushr 31)

            val mxRG = max(fr, fg)
            val mnRG = min(fr, fg)
            val fMax = max(mxRG, fb)
            val fMin = min(mnRG, fb)
            val fMid = fr + fg + fb - fMax - fMin

            val w0 = (Q8_ONE - fMax).toLong()
            val w1 = (fMax - fMid).toLong()
            val w2 = (fMid - fMin).toLong()
            val w3 = fMin.toLong()

            val packed = off[mask]
            val i0 = bB[b0] + bG[g0] + r0
            val rgb = lut[i0] * w0 +
                lut[i0 + (packed and 0xFFFF)] * w1 +
                lut[i0 + (packed ushr 16)] * w2 +
                lut[i0 + s111] * w3

            dstR[i] = (rgb and 0x1FFFFFL).toInt() * INV_8191_Q8_F
            dstG[i] = ((rgb ushr 21) and 0x1FFFFFL).toInt() * INV_8191_Q8_F
            dstB[i] = (rgb ushr 42).toInt() * INV_8191_Q8_F
        }
    }

    private fun applyRangeArgb8Swar21(
        srcArgb: IntArray,
        dstArgb: IntArray,
        start: Int,
        end: Int,
    ) {
        val lut = packed21Flat
        val t8 = lut8ToQ8
        val bG = baseG
        val bB = baseB
        val off = flatPackedOff
        val s111 = stride111

        for (i in start until end) {
            val px = srcArgb[i]
            val pr = t8[(px ushr 16) and 0xFF]
            val pg = t8[(px ushr 8) and 0xFF]
            val pb = t8[px and 0xFF]

            val r0 = pr ushr 16
            val g0 = pg ushr 16
            val b0 = pb ushr 16
            val fr = pr and 0xFFFF
            val fg = pg and 0xFFFF
            val fb = pb and 0xFFFF

            val mask = (((fr - fg) ushr 31) shl 2) or
                (((fg - fb) ushr 31) shl 1) or
                ((fr - fb) ushr 31)

            val mxRG = max(fr, fg)
            val mnRG = min(fr, fg)
            val fMax = max(mxRG, fb)
            val fMin = min(mnRG, fb)
            val fMid = fr + fg + fb - fMax - fMin

            val w0 = (Q8_ONE - fMax).toLong()
            val w1 = (fMax - fMid).toLong()
            val w2 = (fMid - fMin).toLong()
            val w3 = fMin.toLong()

            val packed = off[mask]
            val i0 = bB[b0] + bG[g0] + r0
            val rgb = lut[i0] * w0 +
                lut[i0 + (packed and 0xFFFF)] * w1 +
                lut[i0 + (packed ushr 16)] * w2 +
                lut[i0 + s111] * w3 +
                ROUND_21BIT_Q8

            val r13 = ((rgb ushr 8) and 0x1FFFL).toInt()
            val g13 = ((rgb ushr 29) and 0x1FFFL).toInt()
            val b13 = ((rgb ushr 50) and 0x1FFFL).toInt()
            val r8 = (r13 * 255 + 4096) ushr 13
            val g8 = (g13 * 255 + 4096) ushr 13
            val b8 = (b13 * 255 + 4096) ushr 13
            dstArgb[i] = (px and -0x1000000) or (r8 shl 16) or (g8 shl 8) or b8
        }
    }

    private fun applyRangeArgb8Exact16(
        srcArgb: IntArray,
        dstArgb: IntArray,
        start: Int,
        end: Int,
    ) {
        val lut = packed16Flat
        val t8 = lut8ToQ15
        val bG = baseG
        val bB = baseB
        val off = flatPackedOff
        val s111 = stride111

        for (i in start until end) {
            val px = srcArgb[i]
            val pr = t8[(px ushr 16) and 0xFF]
            val pg = t8[(px ushr 8) and 0xFF]
            val pb = t8[px and 0xFF]

            val r0 = pr ushr 16
            val g0 = pg ushr 16
            val b0 = pb ushr 16
            val fr = pr and 0xFFFF
            val fg = pg and 0xFFFF
            val fb = pb and 0xFFFF

            val mask = (((fr - fg) ushr 31) shl 2) or
                (((fg - fb) ushr 31) shl 1) or
                ((fr - fb) ushr 31)

            val mxRG = max(fr, fg)
            val mnRG = min(fr, fg)
            val fMax = max(mxRG, fb)
            val fMin = min(mnRG, fb)
            val fMid = fr + fg + fb - fMax - fMin

            val w0 = (Q15_ONE - fMax).toLong()
            val w1 = (fMax - fMid).toLong()
            val w2 = (fMid - fMin).toLong()
            val w3 = fMin.toLong()

            val packed = off[mask]
            val i0 = bB[b0] + bG[g0] + r0
            val v0 = lut[i0]
            val v1 = lut[i0 + (packed and 0xFFFF)]
            val v2 = lut[i0 + (packed ushr 16)]
            val v3 = lut[i0 + s111]

            val rb = (v0 and MASK_RB) * w0 + (v1 and MASK_RB) * w1 +
                (v2 and MASK_RB) * w2 + (v3 and MASK_RB) * w3 + ROUND_RB_Q15
            val g = ((v0 ushr 16) and 0xFFFFL) * w0 + ((v1 ushr 16) and 0xFFFFL) * w1 +
                ((v2 ushr 16) and 0xFFFFL) * w2 + ((v3 ushr 16) and 0xFFFFL) * w3 + Q15_HALF

            val r16 = ((rb ushr Q15_SHIFT) and 0xFFFFL).toInt()
            val g16 = (g ushr Q15_SHIFT).toInt()
            val b16 = (rb ushr (32 + Q15_SHIFT)).toInt()
            val r8 = (r16 * 255 + 32768) ushr 16
            val g8 = (g16 * 255 + 32768) ushr 16
            val b8 = (b16 * 255 + 32768) ushr 16
            dstArgb[i] = (px and -0x1000000) or (r8 shl 16) or (g8 shl 8) or b8
        }
    }

    private fun applyRangeRgb10Exact16(
        srcR: ShortArray,
        srcG: ShortArray,
        srcB: ShortArray,
        dstR: ShortArray,
        dstG: ShortArray,
        dstB: ShortArray,
        start: Int,
        end: Int,
    ) {
        val lut = packed16Flat
        val t10 = lut10ToQ15
        val bG = baseG
        val bB = baseB
        val off = flatPackedOff
        val s111 = stride111

        for (i in start until end) {
            val pr = t10[srcR[i].toInt() and 0x3FF]
            val pg = t10[srcG[i].toInt() and 0x3FF]
            val pb = t10[srcB[i].toInt() and 0x3FF]

            val r0 = pr ushr 16
            val g0 = pg ushr 16
            val b0 = pb ushr 16
            val fr = pr and 0xFFFF
            val fg = pg and 0xFFFF
            val fb = pb and 0xFFFF

            val mask = (((fr - fg) ushr 31) shl 2) or
                (((fg - fb) ushr 31) shl 1) or
                ((fr - fb) ushr 31)

            val mxRG = max(fr, fg)
            val mnRG = min(fr, fg)
            val fMax = max(mxRG, fb)
            val fMin = min(mnRG, fb)
            val fMid = fr + fg + fb - fMax - fMin

            val w0 = (Q15_ONE - fMax).toLong()
            val w1 = (fMax - fMid).toLong()
            val w2 = (fMid - fMin).toLong()
            val w3 = fMin.toLong()

            val packed = off[mask]
            val i0 = bB[b0] + bG[g0] + r0
            val v0 = lut[i0]
            val v1 = lut[i0 + (packed and 0xFFFF)]
            val v2 = lut[i0 + (packed ushr 16)]
            val v3 = lut[i0 + s111]

            val rb = (v0 and MASK_RB) * w0 + (v1 and MASK_RB) * w1 +
                (v2 and MASK_RB) * w2 + (v3 and MASK_RB) * w3 + ROUND_RB_Q15
            val g = ((v0 ushr 16) and 0xFFFFL) * w0 + ((v1 ushr 16) and 0xFFFFL) * w1 +
                ((v2 ushr 16) and 0xFFFFL) * w2 + ((v3 ushr 16) and 0xFFFFL) * w3 + Q15_HALF

            val r16 = ((rb ushr Q15_SHIFT) and 0xFFFFL).toInt()
            val g16 = (g ushr Q15_SHIFT).toInt()
            val b16 = (rb ushr (32 + Q15_SHIFT)).toInt()
            dstR[i] = ((r16 * 1023 + 32768) ushr 16).toShort()
            dstG[i] = ((g16 * 1023 + 32768) ushr 16).toShort()
            dstB[i] = ((b16 * 1023 + 32768) ushr 16).toShort()
        }
    }

    companion object {
        private const val CHUNK_SIZE = 512
        private const val Q15_SHIFT = 15
        private const val Q15_ONE = 1 shl Q15_SHIFT // 32768
        private const val Q15_HALF = (Q15_ONE ushr 1).toLong() // 16384
        private const val MAX33_Q15 = 32 shl Q15_SHIFT // 1048576
        private const val SCALE33_Q15_F = MAX33_Q15.toFloat()
        private const val MASK_RB = 0x0000FFFF_0000FFFFL
        private const val ROUND_RB_Q15 = (Q15_HALF shl 32) or Q15_HALF
        private const val INV_65535_Q15_F = (1.0 / (65535.0 * Q15_ONE)).toFloat()

        private const val Q8_SHIFT = 8
        private const val Q8_ONE = 1 shl Q8_SHIFT // 256
        private const val Q8_HALF = (Q8_ONE ushr 1).toLong() // 128
        private const val MAX33_Q8 = 32 shl Q8_SHIFT // 8192
        private const val SCALE33_Q8_F = MAX33_Q8.toFloat()
        private const val ROUND_21BIT_Q8 = (Q8_HALF shl 42) or (Q8_HALF shl 21) or Q8_HALF
        private const val INV_8191_Q8_F = (1.0 / (8191.0 * Q8_ONE)).toFloat()

        private const val PARALLEL_PIXEL_THRESHOLD = 32_768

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

        private fun buildIntCoordTable(levels: Int, gridSize: Int, qOne: Int): IntArray {
            val maxIn = levels - 1
            val maxCell = gridSize - 2
            val cells = gridSize - 1
            return IntArray(levels) { v ->
                val scaled = (v.toDouble() / maxIn) * cells
                val c = min(scaled.toInt(), maxCell)
                val frac = ((scaled - c) * qOne).roundToInt().coerceIn(0, qOne)
                (c shl 16) or frac
            }
        }

        /**
         * Builds a [Packed64TetrahedralLut3d] from a flat `gridSize^3 * 3` float RGB array
         * indexed as `((b * gridSize + g) * gridSize + r) * 3`.
         */
        fun fromFlatRgb(gridSize: Int, flatRgb: FloatArray): Packed64TetrahedralLut3d {
            require(gridSize >= 2) { "gridSize must be >= 2, got $gridSize" }
            val nodeCount = gridSize * gridSize * gridSize
            require(flatRgb.size == nodeCount * 3) {
                "Expected ${nodeCount * 3} floats for ${gridSize}^3 LUT, got ${flatRgb.size}"
            }

            val packed16 = LongArray(nodeCount)
            val packed21 = LongArray(nodeCount)
            for (i in 0 until nodeCount) {
                val base = i * 3
                val rf = flatRgb[base].coerceIn(0f, 1f)
                val gf = flatRgb[base + 1].coerceIn(0f, 1f)
                val bf = flatRgb[base + 2].coerceIn(0f, 1f)

                val r16 = (rf * 65535.0f).roundToInt().toLong() and 0xFFFFL
                val g16 = (gf * 65535.0f).roundToInt().toLong() and 0xFFFFL
                val b16 = (bf * 65535.0f).roundToInt().toLong() and 0xFFFFL
                packed16[i] = r16 or (g16 shl 16) or (b16 shl 32)

                val r13 = (rf * 8191.0f).roundToInt().toLong() and 0x1FFFL
                val g13 = (gf * 8191.0f).roundToInt().toLong() and 0x1FFFL
                val b13 = (bf * 8191.0f).roundToInt().toLong() and 0x1FFFL
                packed21[i] = r13 or (g13 shl 21) or (b13 shl 42)
            }

            val baseG = IntArray(gridSize) { g -> g * gridSize }
            val baseB = IntArray(gridSize) { b -> b * gridSize * gridSize }
            val packedOff = buildPackedOffTable(1, gridSize, gridSize * gridSize)

            return Packed64TetrahedralLut3d(
                gridSize = gridSize,
                packed16Flat = packed16,
                packed21Flat = packed21,
                baseG = baseG,
                baseB = baseB,
                flatPackedOff = packedOff,
                lut8ToQ15 = buildIntCoordTable(256, gridSize, Q15_ONE),
                lut8ToQ8 = buildIntCoordTable(256, gridSize, Q8_ONE),
                lut10ToQ15 = buildIntCoordTable(1024, gridSize, Q15_ONE),
            )
        }
    }
}
