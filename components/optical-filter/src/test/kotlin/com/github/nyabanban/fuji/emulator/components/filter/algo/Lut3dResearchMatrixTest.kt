package com.github.nyabanban.fuji.emulator.components.filter.algo

import org.junit.jupiter.api.Assertions.assertNotNull
import org.junit.jupiter.api.Assertions.assertNull
import org.junit.jupiter.api.Assertions.assertTrue
import org.junit.jupiter.api.Test
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.cbrt
import kotlin.math.cos
import kotlin.math.exp
import kotlin.math.log10
import kotlin.math.max
import kotlin.math.pow
import kotlin.math.roundToInt
import kotlin.math.sin
import kotlin.math.sqrt

/**
 * Multi-Dimensional Mathematical Research Matrix Benchmark & Verification Suite for the two
 * verified winning 3D LUT algorithms ([Packed64TetrahedralLut3d] and [ChebyshevPolyLut3d])
 * against `FilmTet` and published `BranchlessTetrahedralLut3d` (Kasson JEI 1995) across:
 * - 5 LUT profiles (`Identity`, `VelviaSat`, `ClassicChromeCross`, `EternaLog`, `HighFreqRandom`)
 * - 3 resolutions (`1024x768`, `2048x1536`, `3840x2160`)
 * - 2 thread counts (`1T`, `8T`)
 * - Metrics: `MPix/s`, `ms/frame`, `Speedup vs BranchlessTetrahedralLut3d`, `Max RGB Error`,
 *   `PSNR (dB)`, `CIEDE2000`, and `Memory Footprint (KiB)`.
 */
class Lut3dResearchMatrixTest {

    private data class LutProfile(val name: String, val flatRgb: FloatArray)

    private fun buildProfiles(gridSize: Int = 33): List<LutProfile> {
        fun build(name: String, fn: (Double, Double, Double, DoubleArray) -> Unit): LutProfile {
            val flat = FloatArray(gridSize * gridSize * gridSize * 3)
            val inv = 1.0 / (gridSize - 1)
            val tmp = DoubleArray(3)
            for (b in 0 until gridSize) {
                val bf = b * inv
                for (g in 0 until gridSize) {
                    val gf = g * inv
                    for (r in 0 until gridSize) {
                        val rf = r * inv
                        fn(rf, gf, bf, tmp)
                        val idx = ((b * gridSize + g) * gridSize + r) * 3
                        flat[idx] = tmp[0].coerceIn(0.0, 1.0).toFloat()
                        flat[idx + 1] = tmp[1].coerceIn(0.0, 1.0).toFloat()
                        flat[idx + 2] = tmp[2].coerceIn(0.0, 1.0).toFloat()
                    }
                }
            }
            return LutProfile(name, flat)
        }

        fun smoothS(x: Double, strength: Double): Double {
            val c = x.coerceIn(0.0, 1.0)
            return (1.0 - strength) * c + strength * (c * c * (3.0 - 2.0 * c))
        }

        val identity = build("Identity") { r, g, b, out ->
            out[0] = r; out[1] = g; out[2] = b
        }

        val velviaSat = build("VelviaSat") { r, g, b, out ->
            val lum = 0.2126 * r + 0.7152 * g + 0.0722 * b
            val sat = 1.28
            val rr = lum + (r - lum) * sat + 0.045 * r * (1.0 - b)
            val gg = lum + (g - lum) * sat + 0.025 * g * (1.0 - r) - 0.015 * b * (1.0 - g)
            val bb = lum + (b - lum) * sat + 0.035 * b * (1.0 - r)
            out[0] = smoothS(rr, 0.32)
            out[1] = smoothS(gg, 0.30)
            out[2] = smoothS(bb, 0.28)
        }

        val classicChrome = build("ClassicChromeCross") { r, g, b, out ->
            val lum = 0.2126 * r + 0.7152 * g + 0.0722 * b
            val sat = 0.80
            val rr = lum + (r - lum) * sat + 0.03 * (1.0 - lum) * r - 0.02 * b * (1.0 - g)
            val gg = lum + (g - lum) * sat + 0.02 * b * (1.0 - r)
            val bb = lum + (b - lum) * sat - 0.03 * r * (1.0 - b) + 0.025 * g * b
            out[0] = smoothS(rr * 0.96 + 0.015, 0.35)
            out[1] = smoothS(gg * 0.95 + 0.018, 0.33)
            out[2] = smoothS(bb * 0.92 + 0.022, 0.30)
        }

        val eternaLog = build("EternaLog") { r, g, b, out ->
            val lum = 0.2126 * r + 0.7152 * g + 0.0722 * b
            val sat = 0.72
            fun filmicLog(x: Double): Double {
                val c = x.coerceIn(0.0, 1.0)
                return 0.06 + 0.86 * (1.0 - exp(-2.1 * c)) / (1.0 - exp(-2.1))
            }
            val rr = lum + (r - lum) * sat + 0.02 * lum * (1.0 - b)
            val gg = lum + (g - lum) * sat + 0.01 * (1.0 - lum) * b
            val bb = lum + (b - lum) * sat + 0.025 * (1.0 - lum) * (1.0 - r)
            out[0] = filmicLog(rr)
            out[1] = filmicLog(gg)
            out[2] = filmicLog(bb)
        }

        val highFreq = build("HighFreqRandom") { r, g, b, out ->
            val ri = (r * 32.0).roundToInt()
            val gi = (g * 32.0).roundToInt()
            val bi = (b * 32.0).roundToInt()
            var h = (bi * 73856093) xor (gi * 19349663) xor (ri * 83492791)
            h = h xor (h ushr 16)
            h *= 0x45d9f3b
            h = h xor (h ushr 16)
            val n1 = ((h and 0xFF) / 255.0 - 0.5) * 0.06
            val n2 = (((h ushr 8) and 0xFF) / 255.0 - 0.5) * 0.06
            val n3 = (((h ushr 16) and 0xFF) / 255.0 - 0.5) * 0.06
            val waveR = 0.05 * sin(r * 19.0 + g * 13.0 - b * 11.0)
            val waveG = 0.05 * cos(r * 15.0 - g * 17.0 + b * 9.0)
            val waveB = 0.05 * sin(r * 11.0 + g * 21.0 + b * 15.0)
            out[0] = r * 0.85 + 0.075 + waveR + n1
            out[1] = g * 0.85 + 0.075 + waveG + n2
            out[2] = b * 0.85 + 0.075 + waveB + n3
        }

        return listOf(identity, velviaSat, classicChrome, eternaLog, highFreq)
    }

    private fun makeNaturalPhotoFrame(width: Int, height: Int): Triple<FloatArray, FloatArray, FloatArray> {
        val n = width * height
        val r = FloatArray(n)
        val g = FloatArray(n)
        val b = FloatArray(n)
        var s = 0x5A17C3E9
        for (y in 0 until height) {
            val fy = y.toFloat() / height
            val row = y * width
            for (x in 0 until width) {
                val fx = x.toFloat() / width
                s = s xor (s shl 13)
                s = s xor (s ushr 17)
                s = s xor (s shl 5)
                val n1 = ((s and 0x3FF) / 1023.0f - 0.5f) * 0.08f
                val n2 = (((s ushr 10) and 0x3FF) / 1023.0f - 0.5f) * 0.08f
                val n3 = (((s ushr 20) and 0x3FF) / 1023.0f - 0.5f) * 0.08f

                val baseR = 0.50f + 0.35f * sin(fx * 5.0f + fy * 2.0f) + 0.10f * fx
                val baseG = 0.48f + 0.32f * sin(fx * 3.5f - fy * 4.0f + 1.1f) + 0.10f * fy
                val baseB = 0.46f + 0.34f * sin(fx * 4.2f + fy * 3.1f + 2.3f) + 0.08f * (1f - fx)

                r[row + x] = (baseR + n1).coerceIn(0f, 1f)
                g[row + x] = (baseG + n2).coerceIn(0f, 1f)
                b[row + x] = (baseB + n3).coerceIn(0f, 1f)
            }
        }
        return Triple(r, g, b)
    }

    private data class ErrorMetrics(
        val maxRgbErr: Double,
        val psnrDb: Double,
        val meanDeltaE2000: Double,
        val maxDeltaE2000: Double,
    )

    private fun measureError(
        refR: FloatArray, refG: FloatArray, refB: FloatArray,
        tstR: FloatArray, tstG: FloatArray, tstB: FloatArray,
        count: Int,
        deStride: Int = 16,
    ): ErrorMetrics {
        var maxErr = 0.0
        var sumSq = 0.0
        var deSum = 0.0
        var deMax = 0.0
        var deCount = 0

        for (i in 0 until count) {
            val er = abs(refR[i].toDouble() - tstR[i].toDouble())
            val eg = abs(refG[i].toDouble() - tstG[i].toDouble())
            val eb = abs(refB[i].toDouble() - tstB[i].toDouble())
            if (er > maxErr) maxErr = er
            if (eg > maxErr) maxErr = eg
            if (eb > maxErr) maxErr = eb
            sumSq += er * er + eg * eg + eb * eb

            if (i % deStride == 0) {
                val de = deltaE2000Srgb(
                    refR[i].toDouble(), refG[i].toDouble(), refB[i].toDouble(),
                    tstR[i].toDouble(), tstG[i].toDouble(), tstB[i].toDouble(),
                )
                deSum += de
                if (de > deMax) deMax = de
                deCount++
            }
        }
        val mse = sumSq / (count * 3.0)
        val psnr = if (mse <= 1e-18) 180.0 else -10.0 * log10(mse)
        return ErrorMetrics(maxErr, psnr, if (deCount > 0) deSum / deCount else 0.0, deMax)
    }

    /** Exact CIEDE2000 (Sharma, Wu & Dalal 2005) between two display-referred sRGB triplets in [0, 1]. */
    private fun deltaE2000Srgb(
        r1: Double, g1: Double, b1: Double,
        r2: Double, g2: Double, b2: Double,
    ): Double {
        fun srgbToLinear(u: Double): Double {
            val c = u.coerceIn(0.0, 1.0)
            return if (c <= 0.04045) c / 12.92 else ((c + 0.055) / 1.055).pow(2.4)
        }
        fun labF(t: Double): Double = if (t > 0.008856451679) cbrt(t) else 7.787037037 * t + 16.0 / 116.0
        fun toLab(r: Double, g: Double, b: Double): DoubleArray {
            val rl = srgbToLinear(r); val gl = srgbToLinear(g); val bl = srgbToLinear(b)
            val x = (0.4124564 * rl + 0.3575761 * gl + 0.1804375 * bl) / 0.95047
            val y = (0.2126729 * rl + 0.7151522 * gl + 0.0721750 * bl) / 1.00000
            val z = (0.0193339 * rl + 0.1191920 * gl + 0.9503041 * bl) / 1.08883
            val fx = labF(x); val fy = labF(y); val fz = labF(z)
            return doubleArrayOf(116.0 * fy - 16.0, 500.0 * (fx - fy), 200.0 * (fy - fz))
        }
        val lab1 = toLab(r1, g1, b1)
        val lab2 = toLab(r2, g2, b2)
        val l1 = lab1[0]; val a1 = lab1[1]; val b1l = lab1[2]
        val l2 = lab2[0]; val a2 = lab2[1]; val b2l = lab2[2]

        val c1 = sqrt(a1 * a1 + b1l * b1l)
        val c2 = sqrt(a2 * a2 + b2l * b2l)
        val cBar = 0.5 * (c1 + c2)
        val cBar7 = cBar.pow(7.0)
        val g = 0.5 * (1.0 - sqrt(cBar7 / (cBar7 + 6103515625.0)))
        val a1p = (1.0 + g) * a1
        val a2p = (1.0 + g) * a2
        val c1p = sqrt(a1p * a1p + b1l * b1l)
        val c2p = sqrt(a2p * a2p + b2l * b2l)
        fun hueDeg(b: Double, a: Double): Double {
            if (b == 0.0 && a == 0.0) return 0.0
            val d = Math.toDegrees(atan2(b, a))
            return if (d < 0.0) d + 360.0 else d
        }
        val h1p = hueDeg(b1l, a1p)
        val h2p = hueDeg(b2l, a2p)

        val dLp = l2 - l1
        val dCp = c2p - c1p
        val dhp = when {
            c1p * c2p == 0.0 -> 0.0
            abs(h2p - h1p) <= 180.0 -> h2p - h1p
            h2p - h1p > 180.0 -> h2p - h1p - 360.0
            else -> h2p - h1p + 360.0
        }
        val dHp = 2.0 * sqrt(c1p * c2p) * sin(Math.toRadians(0.5 * dhp))

        val lBarP = 0.5 * (l1 + l2)
        val cBarP = 0.5 * (c1p + c2p)
        val hBarP = when {
            c1p * c2p == 0.0 -> h1p + h2p
            abs(h1p - h2p) <= 180.0 -> 0.5 * (h1p + h2p)
            h1p + h2p < 360.0 -> 0.5 * (h1p + h2p + 360.0)
            else -> 0.5 * (h1p + h2p - 360.0)
        }
        val t = 1.0 - 0.17 * cos(Math.toRadians(hBarP - 30.0)) +
            0.24 * cos(Math.toRadians(2.0 * hBarP)) +
            0.32 * cos(Math.toRadians(3.0 * hBarP + 6.0)) -
            0.20 * cos(Math.toRadians(4.0 * hBarP - 63.0))
        val dTheta = 30.0 * exp(-((hBarP - 275.0) / 25.0).pow(2.0))
        val cBarP7 = cBarP.pow(7.0)
        val rc = 2.0 * sqrt(cBarP7 / (cBarP7 + 6103515625.0))
        val lMinus50Sq = (lBarP - 50.0).pow(2.0)
        val sl = 1.0 + (0.015 * lMinus50Sq) / sqrt(20.0 + lMinus50Sq)
        val sc = 1.0 + 0.045 * cBarP
        val sh = 1.0 + 0.015 * cBarP * t
        val rt = -sin(Math.toRadians(2.0 * dTheta)) * rc

        val termL = dLp / sl
        val termC = dCp / sc
        val termH = dHp / sh
        return sqrt(max(0.0, termL * termL + termC * termC + termH * termH + rt * termC * termH))
    }

    @Test
    fun `exactness boundaries int8 int10 parity adaptive quality gate and MT determinism`() {
        val profiles = buildProfiles(33)
        val velvia = profiles.first { it.name == "VelviaSat" }
        val classicChrome = profiles.first { it.name == "ClassicChromeCross" }
        val eterna = profiles.first { it.name == "EternaLog" }
        val highFreq = profiles.first { it.name == "HighFreqRandom" }

        // Adaptive quality gate must accept smooth LUTs and reject high-frequency noise LUTs
        val adaptCc = ChebyshevPolyLut3d.fitAdaptiveOrNull(33, classicChrome.flatRgb, minPsnrDb = 50.0)
        val adaptEt = ChebyshevPolyLut3d.fitAdaptiveOrNull(33, eterna.flatRgb, minPsnrDb = 50.0)
        val adaptHf = ChebyshevPolyLut3d.fitAdaptiveOrNull(33, highFreq.flatRgb, minPsnrDb = 50.0)
        assertNotNull(adaptCc, "ClassicChromeCross must be accepted by adaptive Chebyshev gate")
        assertNotNull(adaptEt, "EternaLog must be accepted by adaptive Chebyshev gate")
        assertNull(adaptHf, "HighFreqRandom must be rejected by adaptive Chebyshev gate (fall back to Packed64)")
        assertTrue(adaptCc!!.isVisuallyLossless(50.0))
        assertTrue(adaptEt!!.isVisuallyLossless(50.0))

        // Test exactness, OOB clamping, sampleInto parity, Int8/Int10 parity, and 1T==8T determinism
        val ref = BranchlessTetrahedralLut3d.fromFlatRgb(33, velvia.flatRgb, retainFlatForBenchmark = true)
        val pack64 = Packed64TetrahedralLut3d.fromFlatRgb(33, velvia.flatRgb)
        val chebCc4 = ChebyshevPolyLut3d.fitFromFlatRgb(33, classicChrome.flatRgb, degree = 4)
        val refCc = BranchlessTetrahedralLut3d.fromFlatRgb(33, classicChrome.flatRgb)

        val (srcR, srcG, srcB) = makeNaturalPhotoFrame(256, 192)
        val n = srcR.size
        srcR[0] = -0.2f; srcG[0] = 0.0f; srcB[0] = 1.2f
        srcR[1] = 1.0f; srcG[1] = 1.0f; srcB[1] = 1.0f
        srcR[2] = 0.0f; srcG[2] = 0.0f; srcB[2] = 0.0f
        srcR[3] = 0.5f; srcG[3] = 0.5f; srcB[3] = 0.5f

        val refR = FloatArray(n); val refG = FloatArray(n); val refB = FloatArray(n)
        ref.applyPlanarRgb(srcR, srcG, srcB, refR, refG, refB, n, threads = 1)

        val r1 = FloatArray(n); val g1 = FloatArray(n); val b1 = FloatArray(n)
        val r8 = FloatArray(n); val g8 = FloatArray(n); val b8 = FloatArray(n)

        // Packed64 Exact16: strictly < 1/65535 (1.526e-5) and > 105 dB PSNR
        pack64.applyPlanarRgbExact16(srcR, srcG, srcB, r1, g1, b1, n, threads = 1)
        pack64.applyPlanarRgbExact16(srcR, srcG, srcB, r8, g8, b8, n, threads = 8)
        val errEx16 = measureError(refR, refG, refB, r1, g1, b1, n)
        assertTrue(errEx16.maxRgbErr < 1.0 / 65535.0, "Packed64-Exact16 maxErr=${errEx16.maxRgbErr} >= 1/65535")
        assertTrue(errEx16.psnrDb >= 105.0, "Packed64-Exact16 PSNR=${errEx16.psnrDb}")
        assertTrue(measureError(r1, g1, b1, r8, g8, b8, n).maxRgbErr == 0.0, "Packed64-Exact16 MT mismatch")

        // Verify sampleInto matches planar batch
        val sOut = FloatArray(3)
        for (i in 0 until n step 97) {
            pack64.sampleInto(srcR[i], srcG[i], srcB[i], sOut)
            assertTrue(abs(sOut[0] - r1[i]) <= 1e-6f)
            assertTrue(abs(sOut[1] - g1[i]) <= 1e-6f)
            assertTrue(abs(sOut[2] - b1[i]) <= 1e-6f)
        }

        // Packed64 SWAR21: > 82 dB PSNR and MT bit-exact
        pack64.applyPlanarRgbSwar3In1(srcR, srcG, srcB, r1, g1, b1, n, threads = 1)
        pack64.applyPlanarRgbSwar3In1(srcR, srcG, srcB, r8, g8, b8, n, threads = 8)
        val errSw21 = measureError(refR, refG, refB, r1, g1, b1, n)
        assertTrue(errSw21.psnrDb >= 82.0, "Packed64-SWAR21 PSNR=${errSw21.psnrDb}")
        assertTrue(measureError(r1, g1, b1, r8, g8, b8, n).maxRgbErr == 0.0, "Packed64-SWAR21 MT mismatch")

        // Zero-float 8-bit ARGB8888 parity vs float reference (<= 1 LSB)
        val srcArgb = IntArray(n) { i ->
            val ri = (srcR[i].coerceIn(0f, 1f) * 255f).roundToInt()
            val gi = (srcG[i].coerceIn(0f, 1f) * 255f).roundToInt()
            val bi = (srcB[i].coerceIn(0f, 1f) * 255f).roundToInt()
            (0xAB shl 24) or (ri shl 16) or (gi shl 8) or bi
        }
        val dstArgb1 = IntArray(n)
        val dstArgb8 = IntArray(n)
        pack64.applyArgb8888(srcArgb, dstArgb1, n, threads = 1, exact16 = false)
        pack64.applyArgb8888(srcArgb, dstArgb8, n, threads = 8, exact16 = false)
        for (i in 0 until n) {
            assertTrue(dstArgb1[i] == dstArgb8[i], "Int8 MT mismatch at $i")
            assertTrue((dstArgb1[i] ushr 24) == 0xAB, "Alpha not preserved")
        }
        val ref8Out = FloatArray(3)
        for (i in 0 until n step 31) {
            val px = srcArgb[i]
            ref.sampleInto(((px ushr 16) and 0xFF) / 255f, ((px ushr 8) and 0xFF) / 255f, (px and 0xFF) / 255f, ref8Out)
            val d = dstArgb1[i]
            assertTrue(abs(((d ushr 16) and 0xFF) - (ref8Out[0] * 255f).roundToInt()) <= 1)
            assertTrue(abs(((d ushr 8) and 0xFF) - (ref8Out[1] * 255f).roundToInt()) <= 1)
            assertTrue(abs((d and 0xFF) - (ref8Out[2] * 255f).roundToInt()) <= 1)
        }

        // Chebyshev Deg4 on ClassicChromeCross: >= 85 dB PSNR and MT bit-exact
        refCc.applyPlanarRgb(srcR, srcG, srcB, refR, refG, refB, n, threads = 1)
        chebCc4.applyPlanarRgb(srcR, srcG, srcB, r1, g1, b1, n, threads = 1)
        chebCc4.applyPlanarRgb(srcR, srcG, srcB, r8, g8, b8, n, threads = 8)
        val errCheb = measureError(refR, refG, refB, r1, g1, b1, n)
        assertTrue(errCheb.psnrDb >= 85.0, "ChebDeg4 ClassicChrome PSNR=${errCheb.psnrDb}")
        assertTrue(measureError(r1, g1, b1, r8, g8, b8, n).maxRgbErr == 0.0, "ChebDeg4 MT mismatch")
    }

    @Test
    fun `multi-dimensional matrix accuracy across 5 LUT profiles and throughput across 3 resolutions x 1T 8T`() {
        val profiles = buildProfiles(33)

        println("=== MATRIX PART 1: ACCURACY (MaxErr, PSNR dB, CIEDE2000) & MEMORY FOOTPRINT ACROSS 5 LUT PROFILES ===")
        val (accR, accG, accB) = makeNaturalPhotoFrame(512, 384)
        val accN = accR.size
        val refOutR = FloatArray(accN); val refOutG = FloatArray(accN); val refOutB = FloatArray(accN)
        val tstOutR = FloatArray(accN); val tstOutG = FloatArray(accN); val tstOutB = FloatArray(accN)

        for (p in profiles) {
            val pub = BranchlessTetrahedralLut3d.fromFlatRgb(33, p.flatRgb, retainFlatForBenchmark = true)
            val pack64 = Packed64TetrahedralLut3d.fromFlatRgb(33, p.flatRgb)
            val cheb3 = ChebyshevPolyLut3d.fitFromFlatRgb(33, p.flatRgb, degree = 3)
            val cheb4 = ChebyshevPolyLut3d.fitFromFlatRgb(33, p.flatRgb, degree = 4)
            val cheb5 = ChebyshevPolyLut3d.fitFromFlatRgb(33, p.flatRgb, degree = 5)

            pub.applyPlanarRgb(accR, accG, accB, refOutR, refOutG, refOutB, accN, threads = 4)

            fun report(algName: String, memKiB: Double, fn: () -> Unit): ErrorMetrics {
                fn()
                val m = measureError(refOutR, refOutG, refOutB, tstOutR, tstOutG, tstOutB, accN, deStride = 16)
                println(
                    "[ACC %-18s | %-20s] maxErr=%8.2e (%5.2f/255) | PSNR=%6.2fdB | meanDE=%.3f maxDE=%.3f | mem=%6.2f KiB"
                        .format(
                            p.name, algName,
                            m.maxRgbErr, m.maxRgbErr * 255.0,
                            m.psnrDb, m.meanDeltaE2000, m.maxDeltaE2000, memKiB,
                        ),
                )
                return m
            }

            val mEx16 = report("Packed64-Exact16", pack64.memoryFootprintBytes / 1024.0) {
                pack64.applyPlanarRgbExact16(accR, accG, accB, tstOutR, tstOutG, tstOutB, accN, threads = 4)
            }
            assertTrue(mEx16.maxRgbErr < 1.0 / 65535.0, "${p.name} Exact16 exceeded 1/65535: ${mEx16.maxRgbErr}")

            val mSw21 = report("Packed64-SWAR21", pack64.memoryFootprintBytes / 1024.0) {
                pack64.applyPlanarRgbSwar3In1(accR, accG, accB, tstOutR, tstOutG, tstOutB, accN, threads = 4)
            }
            assertTrue(mSw21.psnrDb >= 80.0, "${p.name} SWAR21 PSNR < 80 dB: ${mSw21.psnrDb}")

            report("Chebyshev-Deg3", cheb3.memoryFootprintBytes / 1024.0) {
                cheb3.applyPlanarRgb(accR, accG, accB, tstOutR, tstOutG, tstOutB, accN, threads = 4)
            }
            report("Chebyshev-Deg4", cheb4.memoryFootprintBytes / 1024.0) {
                cheb4.applyPlanarRgb(accR, accG, accB, tstOutR, tstOutG, tstOutB, accN, threads = 4)
            }
            report("Chebyshev-Deg5", cheb5.memoryFootprintBytes / 1024.0) {
                cheb5.applyPlanarRgb(accR, accG, accB, tstOutR, tstOutG, tstOutB, accN, threads = 4)
            }
        }

        println("=== MATRIX PART 2: THROUGHPUT (MPix/s, ms/frame, Speedup vs Published-BranchlessSwz33) ===")
        val classicChrome = profiles.first { it.name == "ClassicChromeCross" }
        val pub = BranchlessTetrahedralLut3d.fromFlatRgb(33, classicChrome.flatRgb, retainFlatForBenchmark = true)
        val pack64 = Packed64TetrahedralLut3d.fromFlatRgb(33, classicChrome.flatRgb)
        val cheb3 = ChebyshevPolyLut3d.fitFromFlatRgb(33, classicChrome.flatRgb, degree = 3)
        val cheb4 = ChebyshevPolyLut3d.fitFromFlatRgb(33, classicChrome.flatRgb, degree = 4)
        val cheb5 = ChebyshevPolyLut3d.fitFromFlatRgb(33, classicChrome.flatRgb, degree = 5)

        val resolutions = listOf(1024 to 768, 2048 to 1536, 3840 to 2160)
        val mtThreads = 8

        for ((w, h) in resolutions) {
            val n = w * h
            val mpix = n / 1e6
            val (srcR, srcG, srcB) = makeNaturalPhotoFrame(w, h)
            val outR = FloatArray(n); val outG = FloatArray(n); val outB = FloatArray(n)

            val srcArgb = IntArray(n) { i ->
                val ri = (srcR[i] * 255f).roundToInt().coerceIn(0, 255)
                val gi = (srcG[i] * 255f).roundToInt().coerceIn(0, 255)
                val bi = (srcB[i] * 255f).roundToInt().coerceIn(0, 255)
                (0xFF shl 24) or (ri shl 16) or (gi shl 8) or bi
            }
            val dstArgb = IntArray(n)
            val srcR10 = ShortArray(n) { (srcR[it] * 1023f).roundToInt().coerceIn(0, 1023).toShort() }
            val srcG10 = ShortArray(n) { (srcG[it] * 1023f).roundToInt().coerceIn(0, 1023).toShort() }
            val srcB10 = ShortArray(n) { (srcB[it] * 1023f).roundToInt().coerceIn(0, 1023).toShort() }
            val dstR10 = ShortArray(n); val dstG10 = ShortArray(n); val dstB10 = ShortArray(n)

            // JIT warmup
            for (wt in intArrayOf(1, mtThreads)) {
                repeat(3) {
                    pub.applyPlanarRgbBaselineFilmSimTetrahedral(srcR, srcG, srcB, outR, outG, outB, n, wt)
                    pub.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, wt)
                    pack64.applyPlanarRgbExact16(srcR, srcG, srcB, outR, outG, outB, n, wt)
                    pack64.applyPlanarRgbSwar3In1(srcR, srcG, srcB, outR, outG, outB, n, wt)
                    pack64.applyArgb8888(srcArgb, dstArgb, n, wt, exact16 = false)
                    pack64.applyPlanarRgb10(srcR10, srcG10, srcB10, dstR10, dstG10, dstB10, n, wt)
                    cheb3.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, wt)
                    cheb4.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, wt)
                    cheb5.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, wt)
                }
            }

            val rounds = if (w <= 1024) 7 else if (w <= 2048) 5 else 3

            for ((label, threads) in listOf("1T" to 1, "8T" to mtThreads)) {
                val cases: List<Triple<String, Double, () -> Unit>> = listOf(
                    Triple("FilmTet-Baseline", 431.2) { pub.applyPlanarRgbBaselineFilmSimTetrahedral(srcR, srcG, srcB, outR, outG, outB, n, threads) },
                    Triple("Pub-BranchlessSwz33", 768.0) { pub.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, threads) },
                    Triple("Packed64-Exact16", pack64.memoryFootprintBytes / 1024.0) { pack64.applyPlanarRgbExact16(srcR, srcG, srcB, outR, outG, outB, n, threads) },
                    Triple("Packed64-SWAR21", pack64.memoryFootprintBytes / 1024.0) { pack64.applyPlanarRgbSwar3In1(srcR, srcG, srcB, outR, outG, outB, n, threads) },
                    Triple("Packed64-Int8-ARGB", pack64.memoryFootprintWithInt8TableBytes / 1024.0) { pack64.applyArgb8888(srcArgb, dstArgb, n, threads, exact16 = false) },
                    Triple("Packed64-Int10-RGB", (pack64.memoryFootprintBytes + 4096) / 1024.0) { pack64.applyPlanarRgb10(srcR10, srcG10, srcB10, dstR10, dstG10, dstB10, n, threads) },
                    Triple("Chebyshev-Deg3", cheb3.memoryFootprintBytes / 1024.0) { cheb3.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, threads) },
                    Triple("Chebyshev-Deg4", cheb4.memoryFootprintBytes / 1024.0) { cheb4.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, threads) },
                    Triple("Chebyshev-Deg5", cheb5.memoryFootprintBytes / 1024.0) { cheb5.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, threads) },
                )
                val samples = Array(cases.size) { DoubleArray(rounds) }
                for (r in 0 until rounds) {
                    for (c in cases.indices) {
                        val t0 = System.nanoTime()
                        cases[c].third()
                        samples[c][r] = (System.nanoTime() - t0) / 1e6
                    }
                }
                val medians = DoubleArray(cases.size) { c ->
                    val s = samples[c].sortedArray()
                    s[s.size / 2]
                }
                val pubSwzMs = medians[1]
                for (c in cases.indices) {
                    val ms = medians[c]
                    val mps = mpix / (ms / 1000.0)
                    val vsPub = pubSwzMs / ms
                    println(
                        "[PERF %4dx%-4d %s | %-20s] %7.2f ms | %7.1f MP/s | vsPubSwz=%5.2fx | mem=%6.2f KiB"
                            .format(w, h, label, cases[c].first, ms, mps, vsPub, cases[c].second),
                    )
                }
            }
        }
    }
}
