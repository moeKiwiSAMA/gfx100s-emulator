package com.github.nyabanban.fuji.emulator.components.filter.algo

import org.junit.jupiter.api.Assertions.assertTrue
import org.junit.jupiter.api.Test
import kotlin.math.abs
import kotlin.math.sin

class BranchlessTetrahedralLut3dTest {

    /**
     * Generates a realistic natural-photo planar RGB frame (smooth gradients, color zones,
     * foliage/skin-tone midtones, plus realistic camera shot/read noise across all 6 simplices).
     */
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

    private fun maxRgbError(
        refR: FloatArray,
        refG: FloatArray,
        refB: FloatArray,
        testR: FloatArray,
        testG: FloatArray,
        testB: FloatArray,
        count: Int,
    ): Float {
        var maxErr = 0f
        for (i in 0 until count) {
            val er = abs(refR[i] - testR[i])
            val eg = abs(refG[i] - testG[i])
            val eb = abs(refB[i] - testB[i])
            if (er > maxErr) maxErr = er
            if (eg > maxErr) maxErr = eg
            if (eb > maxErr) maxErr = eb
        }
        return maxErr
    }

    @Test
    fun `exact parity across all 6 simplices boundaries clamping and grid sizes 16 and 33`() {
        for (gridSize in intArrayOf(16, 33)) {
            val lut = BranchlessTetrahedralLut3d.syntheticFilmSimLut(gridSize, retainFlatForBenchmark = true)

            // Dense deterministic sweep including exact edges, ties (fr==fg, fg==fb, fr==fb), 0, 1, and OOB
            val coords = floatArrayOf(
                -0.1f, 0.0f, 0.001f, 0.125f, 0.25f, 0.3333333f, 0.5f,
                0.6666667f, 0.75f, 0.875f, 0.999f, 1.0f, 1.15f,
            )
            val n = coords.size * coords.size * coords.size
            val srcR = FloatArray(n)
            val srcG = FloatArray(n)
            val srcB = FloatArray(n)
            var idx = 0
            for (r in coords) {
                for (g in coords) {
                    for (b in coords) {
                        srcR[idx] = r
                        srcG[idx] = g
                        srcB[idx] = b
                        idx++
                    }
                }
            }

            val refR = FloatArray(n); val refG = FloatArray(n); val refB = FloatArray(n)
            val swzR = FloatArray(n); val swzG = FloatArray(n); val swzB = FloatArray(n)
            val fltR = FloatArray(n); val fltG = FloatArray(n); val fltB = FloatArray(n)

            lut.applyPlanarRgbBaselineFilmSimTetrahedral(srcR, srcG, srcB, refR, refG, refB, n, threads = 1)
            lut.applyPlanarRgb(srcR, srcG, srcB, swzR, swzG, swzB, n, threads = 1)
            lut.applyPlanarRgbFlatBranchless(srcR, srcG, srcB, fltR, fltG, fltB, n, threads = 1)

            val errSwz = maxRgbError(refR, refG, refB, swzR, swzG, swzB, n)
            val errFlt = maxRgbError(refR, refG, refB, fltR, fltG, fltB, n)
            println("[LUT-PARITY ${gridSize}^3] swizzledMaxErr=%.2e flatBranchlessMaxErr=%.2e".format(errSwz, errFlt))

            assertTrue(errSwz <= 1e-6f, "Swizzled branchless parity error at ${gridSize}^3: $errSwz")
            assertTrue(errFlt <= 1e-6f, "Flat branchless parity error at ${gridSize}^3: $errFlt")

            // Verify sampleInto matches planar batch
            val out = FloatArray(3)
            for (i in 0 until n step 17) {
                lut.sampleInto(srcR[i], srcG[i], srcB[i], out)
                assertTrue(abs(out[0] - swzR[i]) <= 1e-6f)
                assertTrue(abs(out[1] - swzG[i]) <= 1e-6f)
                assertTrue(abs(out[2] - swzB[i]) <= 1e-6f)
            }
        }
    }

    @Test
    fun `multi-thread swizzled branchless LUT matches single-thread bit-for-bit`() {
        val lut = BranchlessTetrahedralLut3d.syntheticFilmSimLut(33)
        val w = 512
        val h = 384
        val n = w * h
        val (srcR, srcG, srcB) = makeNaturalPhotoFrame(w, h)
        val r1 = FloatArray(n); val g1 = FloatArray(n); val b1 = FloatArray(n)
        val r8 = FloatArray(n); val g8 = FloatArray(n); val b8 = FloatArray(n)

        lut.applyPlanarRgb(srcR, srcG, srcB, r1, g1, b1, n, threads = 1)
        lut.applyPlanarRgb(srcR, srcG, srcB, r8, g8, b8, n, threads = 8)

        val err = maxRgbError(r1, g1, b1, r8, g8, b8, n)
        assertTrue(err == 0f, "Multi-thread LUT parity mismatch: $err")
    }

    @Test
    fun `AB benchmark 33^3 Branchless Swizzled Tetrahedral vs FilmSim baselines at 1024x768 2048x1536 3840x2160`() {
        val lut = BranchlessTetrahedralLut3d.syntheticFilmSimLut(33, retainFlatForBenchmark = true)
        val resolutions = listOf(1024 to 768, 2048 to 1536, 3840 to 2160)
        val mtThreads = 8

        println("=== Algorithm 3: Branchless 3-bit-Mask Swizzled 33^3 Tetrahedral LUT A/B Benchmark ===")
        for ((w, h) in resolutions) {
            val n = w * h
            val mpix = n / 1e6
            val (srcR, srcG, srcB) = makeNaturalPhotoFrame(w, h)
            val refR = FloatArray(n); val refG = FloatArray(n); val refB = FloatArray(n)
            val outR = FloatArray(n); val outG = FloatArray(n); val outB = FloatArray(n)

            // Warmup JIT across all 5 variants for both 1T and 8T
            for (warmThreads in intArrayOf(1, mtThreads)) {
                repeat(3) {
                    lut.applyPlanarRgbBaselineTrilinear(srcR, srcG, srcB, outR, outG, outB, n, threads = warmThreads)
                    lut.applyPlanarRgbBaselineFilmSimTetrahedral(srcR, srcG, srcB, refR, refG, refB, n, threads = warmThreads)
                    lut.applyPlanarRgbBaselineHoistedBranchedTetrahedral(srcR, srcG, srcB, outR, outG, outB, n, threads = warmThreads)
                    lut.applyPlanarRgbFlatBranchless(srcR, srcG, srcB, outR, outG, outB, n, threads = warmThreads)
                    lut.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, threads = warmThreads)
                }
            }

            // Verify exact numerical parity at full resolution
            lut.applyPlanarRgbBaselineFilmSimTetrahedral(srcR, srcG, srcB, refR, refG, refB, n, threads = mtThreads)
            lut.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, threads = mtThreads)
            val maxErr = maxRgbError(refR, refG, refB, outR, outG, outB, n)
            assertTrue(maxErr <= 1e-6f, "Full-frame parity error at ${w}x${h}: $maxErr")

            val iters1T = if (w <= 1024) 10 else if (w <= 2048) 5 else 3
            val itersMt = if (w <= 1024) 16 else if (w <= 2048) 10 else 6

            fun bench(iters: Int, fn: () -> Unit): Double {
                val t0 = System.nanoTime()
                repeat(iters) { fn() }
                return (System.nanoTime() - t0) / 1e6 / iters
            }

            for ((label, threads, iters) in listOf(Triple("1T", 1, iters1T), Triple("8T", mtThreads, itersMt))) {
                val triMs = bench(iters) { lut.applyPlanarRgbBaselineTrilinear(srcR, srcG, srcB, outR, outG, outB, n, threads) }
                val filmTetMs = bench(iters) { lut.applyPlanarRgbBaselineFilmSimTetrahedral(srcR, srcG, srcB, outR, outG, outB, n, threads) }
                val hoistTetMs = bench(iters) { lut.applyPlanarRgbBaselineHoistedBranchedTetrahedral(srcR, srcG, srcB, outR, outG, outB, n, threads) }
                val flatBlMs = bench(iters) { lut.applyPlanarRgbFlatBranchless(srcR, srcG, srcB, outR, outG, outB, n, threads) }
                val swzBlMs = bench(iters) { lut.applyPlanarRgb(srcR, srcG, srcB, outR, outG, outB, n, threads) }

                val triMps = mpix / (triMs / 1000.0)
                val filmTetMps = mpix / (filmTetMs / 1000.0)
                val hoistTetMps = mpix / (hoistTetMs / 1000.0)
                val flatBlMps = mpix / (flatBlMs / 1000.0)
                val swzBlMps = mpix / (swzBlMs / 1000.0)

                println(
                    "[LUT-BENCH ${w}x${h} $label] Tri=%6.2fms (%5.1fMP/s) | FilmTet=%6.2fms (%5.1fMP/s) | HoistTet=%6.2fms (%5.1fMP/s) | FlatBL=%6.2fms (%5.1fMP/s) | SwzBL=%6.2fms (%5.1fMP/s) | vsFilmTet=%.2fx vsHoist=%.2fx vsTri=%.2fx | maxErr=%.1e"
                        .format(
                            triMs, triMps,
                            filmTetMs, filmTetMps,
                            hoistTetMs, hoistTetMps,
                            flatBlMs, flatBlMps,
                            swzBlMs, swzBlMps,
                            filmTetMs / swzBlMs,
                            hoistTetMs / swzBlMs,
                            triMs / swzBlMs,
                            maxErr,
                        ),
                )
            }
        }
    }
}
