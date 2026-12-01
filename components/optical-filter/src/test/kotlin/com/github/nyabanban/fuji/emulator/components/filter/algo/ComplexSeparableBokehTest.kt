package com.github.nyabanban.fuji.emulator.components.filter.algo

import org.junit.jupiter.api.Assertions.assertTrue
import org.junit.jupiter.api.Test
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.log10
import kotlin.math.max
import kotlin.math.sin

class ComplexSeparableBokehTest {

    private fun makeBokehScene(width: Int, height: Int): Triple<FloatArray, FloatArray, FloatArray> {
        val n = width * height
        val r = FloatArray(n)
        val g = FloatArray(n)
        val b = FloatArray(n)
        var s = 0x2468ACE1
        for (y in 0 until height) {
            val fy = y.toFloat() / height
            val row = y * width
            for (x in 0 until width) {
                val fx = x.toFloat() / width
                s = s xor (s shl 13)
                s = s xor (s ushr 17)
                s = s xor (s shl 5)
                val jitter = ((s and 0xFFFF) / 65535.0f) * 0.04f
                val bg = 0.08f + 0.14f * (1.0f - fy) + 0.06f * sin(fx * 12.0f) * sin(fy * 9.0f)
                r[row + x] = (bg * 1.05f + jitter).coerceIn(0f, 1f)
                g[row + x] = (bg * 0.95f + jitter).coerceIn(0f, 1f)
                b[row + x] = (bg * 1.15f + jitter).coerceIn(0f, 1f)
            }
        }
        // Night-city pinpoint specular bokeh lights (stress-tests circular disk shape & highlight rings)
        val lights = listOf(
            Triple(width / 4, height / 3, floatArrayOf(12.0f, 9.5f, 4.5f)),
            Triple(width / 2, height / 2, floatArrayOf(8.0f, 11.0f, 14.0f)),
            Triple((width * 3) / 4, (height * 2) / 3, floatArrayOf(15.0f, 6.0f, 5.0f)),
            Triple((width * 2) / 5, (height * 3) / 4, floatArrayOf(10.0f, 10.0f, 10.0f)),
        )
        for ((cx, cy, rgb) in lights) {
            for (dy in -1..1) {
                for (dx in -1..1) {
                    val idx = (cy + dy) * width + (cx + dx)
                    r[idx] = rgb[0]
                    g[idx] = rgb[1]
                    b[idx] = rgb[2]
                }
            }
        }
        return Triple(r, g, b)
    }

    private fun computeMaeAndPsnr(ref: FloatArray, test: FloatArray, peak: Double): Pair<Double, Double> {
        var sumAbs = 0.0
        var sumSq = 0.0
        for (i in ref.indices) {
            val d = (test[i] - ref[i]).toDouble()
            sumAbs += abs(d)
            sumSq += d * d
        }
        val mae = sumAbs / ref.size
        val mse = sumSq / ref.size
        val psnr = if (mse <= 1e-18) 180.0 else 10.0 * log10((peak * peak) / mse)
        return mae to psnr
    }

    @Test
    fun `constant field is preserved with exact unit DC gain across all radii`() {
        val w = 160
        val h = 120
        val src = FloatArray(w * h) { 0.37f }
        val dst = FloatArray(w * h)
        val scratch = ComplexSeparableBokeh.Scratch()

        for (r in doubleArrayOf(4.0, 8.0, 16.0, 24.0, 32.0, 48.0)) {
            ComplexSeparableBokeh.convolvePlane(src, dst, w, h, r, scratch, threads = 1, clampNegative = false)
            var maxErr = 0.0
            for (i in dst.indices) {
                val e = abs(dst[i] - 0.37f).toDouble()
                if (e > maxErr) maxErr = e
            }
            assertTrue(maxErr < 1e-4, "Unit DC gain drift at R=$r: maxErr=$maxErr")
        }
    }

    @Test
    fun `multi-thread separable bokeh matches single-thread bit-for-bit`() {
        val w = 320
        val h = 240
        val (srcR, _, _) = makeBokehScene(w, h)
        val dst1 = FloatArray(w * h)
        val dst8 = FloatArray(w * h)
        val scratch = ComplexSeparableBokeh.Scratch()

        ComplexSeparableBokeh.convolvePlane(srcR, dst1, w, h, radiusPx = 16.0, scratch = scratch, threads = 1)
        ComplexSeparableBokeh.convolvePlane(srcR, dst8, w, h, radiusPx = 16.0, scratch = scratch, threads = 8)

        var maxErr = 0f
        for (i in dst1.indices) {
            val e = abs(dst1[i] - dst8[i])
            if (e > maxErr) maxErr = e
        }
        assertTrue(maxErr == 0f, "Multi-thread parity mismatch: maxErr=$maxErr")
    }

    @Test
    fun `circular disk PSF isotropy PSNR MAE and highlight ring edge fidelity`() {
        val size = 193
        val center = size / 2
        val impulse = FloatArray(size * size)
        impulse[center * size + center] = 1.0f
        val zeros = FloatArray(size * size)
        val refOut = FloatArray(size * size)
        val dummyG = FloatArray(size * size)
        val dummyB = FloatArray(size * size)
        val sepRaw = FloatArray(size * size)
        val sepClamped = FloatArray(size * size)
        val scratch = ComplexSeparableBokeh.Scratch()

        println("=== Algorithm 2: 2-Component Complex Separable Circular Disk PSF Fidelity ===")
        for (radius in doubleArrayOf(8.0, 16.0, 24.0, 32.0, 48.0)) {
            ComplexSeparableBokeh.referenceDiskGather2d(
                impulse, zeros, zeros, refOut, dummyG, dummyB, size, size, radius, threads = 4,
            )
            ComplexSeparableBokeh.convolvePlane(
                impulse, sepRaw, size, size, radius, scratch, threads = 4, clampNegative = false,
            )
            ComplexSeparableBokeh.convolvePlane(
                impulse, sepClamped, size, size, radius, scratch, threads = 4, clampNegative = true,
            )

            // Peak of exact circular disk PSF is 1 / (pi * R^2)
            val peak = refOut[center * size + center].toDouble()
            // Evaluate PSF metrics over the active bokeh disk bounding box [-1.25R, +1.25R]^2
            val box = (radius * 1.25).toInt().coerceAtMost(center - 1)
            var sumAbs = 0.0
            var sumSq = 0.0
            var boxPixels = 0
            var insideEnergy = 0.0
            var totalEnergy = 0.0
            var rimPeak = 0.0
            var centerVal = sepClamped[center * size + center].toDouble()
            var maxIsoDiff = 0.0

            for (dy in -box..box) {
                for (dx in -box..box) {
                    val idx = (center + dy) * size + (center + dx)
                    val rv = refOut[idx].toDouble()
                    val sv = sepClamped[idx].toDouble()
                    val diff = sv - rv
                    sumAbs += abs(diff)
                    sumSq += diff * diff
                    boxPixels++
                    val dist = hypot(dx.toDouble(), dy.toDouble())
                    totalEnergy += sv
                    if (dist <= radius + 1.0) insideEnergy += sv
                    if (dist >= radius * 0.72 && dist <= radius * 0.96) {
                        if (sv > rimPeak) rimPeak = sv
                    }
                }
            }

            // Isotropy check: compare axis-aligned (R*0.7, 0) vs 45-deg diagonal (R*0.7/sqrt2, R*0.7/sqrt2)
            val rTest = (radius * 0.70).toInt().coerceAtLeast(1)
            val rDiag = (radius * 0.70 / kotlin.math.sqrt(2.0)).toInt().coerceAtLeast(1)
            val axisVal = sepRaw[center * size + (center + rTest)].toDouble()
            val diagVal = sepRaw[(center + rDiag) * size + (center + rDiag)].toDouble()
            maxIsoDiff = abs(axisVal - diagVal) / max(peak, 1e-12)

            val psfMaeNorm = (sumAbs / boxPixels) / peak
            val psfPsnr = 10.0 * log10((peak * peak) / (sumSq / boxPixels))
            val energyConcentration = insideEnergy / totalEnergy
            val rimRatio = rimPeak / max(centerVal, 1e-12)

            println(
                "[BOKEH-PSF R=%2.0f] PSF_PSNR=%5.2f dB normMAE=%.4f insideEnergy=%.3f rim/center=%.3f isoDiff=%.3f"
                    .format(radius, psfPsnr, psfMaeNorm, energyConcentration, rimRatio, maxIsoDiff),
            )

            assertTrue(psfPsnr >= 18.0, "PSF PSNR too low at R=$radius: $psfPsnr dB")
            assertTrue(energyConcentration >= 0.93, "Disk energy concentration too low at R=$radius: $energyConcentration")
            assertTrue(rimRatio in 0.95..1.35, "Highlight bokeh ring ratio abnormal at R=$radius: $rimRatio")
            assertTrue(maxIsoDiff < 0.12, "Circular isotropy error too high at R=$radius: $maxIsoDiff")
        }
    }

    @Test
    fun `AB benchmark ComplexSeparableBokeh O(R) vs 2D Disk Gather O(R^2) at 1024x576 and 2048x1536`() {
        val radii = doubleArrayOf(8.0, 16.0, 24.0, 32.0, 48.0)
        val resolutions = listOf(1024 to 576, 2048 to 1536)
        val mtThreads = 8

        println("=== Algorithm 2: Complex Separable Circular Bokeh O(R) vs 2D Disk Gather O(R^2) ===")
        for ((w, h) in resolutions) {
            val count = w * h
            val (srcR, srcG, srcB) = makeBokehScene(w, h)
            val refR = FloatArray(count)
            val refG = FloatArray(count)
            val refB = FloatArray(count)
            val sepR = FloatArray(count)
            val sepG = FloatArray(count)
            val sepB = FloatArray(count)
            val scratch = ComplexSeparableBokeh.Scratch(count)

            // Warmup JIT (both 1T and 8T)
            ComplexSeparableBokeh.referenceDiskGather2d(srcR, srcG, srcB, refR, refG, refB, w, h, 8.0, threads = 1)
            ComplexSeparableBokeh.convolvePlanarRgb(srcR, srcG, srcB, sepR, sepG, sepB, w, h, 8.0, scratch, threads = 1)
            ComplexSeparableBokeh.referenceDiskGather2d(srcR, srcG, srcB, refR, refG, refB, w, h, 8.0, threads = mtThreads)
            ComplexSeparableBokeh.convolvePlanarRgb(srcR, srcG, srcB, sepR, sepG, sepB, w, h, 8.0, scratch, threads = mtThreads)

            for (radius in radii) {
                val sepIters = if (w <= 1024) 3 else 2
                val refIters = if (w <= 1024 && radius <= 24.0) 2 else 1

                // 8T multi-threaded A/B (representative of CpuOpticalPipeline)
                val refT0 = System.nanoTime()
                repeat(refIters) {
                    ComplexSeparableBokeh.referenceDiskGather2d(
                        srcR, srcG, srcB, refR, refG, refB, w, h, radius, threads = mtThreads,
                    )
                }
                val refMtMs = (System.nanoTime() - refT0) / 1e6 / refIters

                val sepT0 = System.nanoTime()
                repeat(sepIters) {
                    ComplexSeparableBokeh.convolvePlanarRgb(
                        srcR, srcG, srcB, sepR, sepG, sepB, w, h, radius, scratch, threads = mtThreads,
                    )
                }
                val sepMtMs = (System.nanoTime() - sepT0) / 1e6 / sepIters

                val (sceneMae, scenePsnr) = computeMaeAndPsnr(refR, sepR, peak = 1.0)
                val speedupMt = refMtMs / sepMtMs

                // Also measure 1T at 1024x576 across all radii (and R<=24 at 2048x1536) for single-core scaling check
                val stSummary = if (w <= 1024 || radius <= 16.0) {
                    val r1T0 = System.nanoTime()
                    ComplexSeparableBokeh.referenceDiskGather2d(srcR, srcG, srcB, refR, refG, refB, w, h, radius, threads = 1)
                    val ref1Ms = (System.nanoTime() - r1T0) / 1e6
                    val s1T0 = System.nanoTime()
                    repeat(sepIters) {
                        ComplexSeparableBokeh.convolvePlanarRgb(srcR, srcG, srcB, sepR, sepG, sepB, w, h, radius, scratch, threads = 1)
                    }
                    val sep1Ms = (System.nanoTime() - s1T0) / 1e6 / sepIters
                    "1T: 2D=%8.2f ms -> Sep=%6.2f ms (%5.2fx)".format(ref1Ms, sep1Ms, ref1Ms / sep1Ms)
                } else {
                    val s1T0 = System.nanoTime()
                    ComplexSeparableBokeh.convolvePlanarRgb(srcR, srcG, srcB, sepR, sepG, sepB, w, h, radius, scratch, threads = 1)
                    val sep1Ms = (System.nanoTime() - s1T0) / 1e6
                    "1T: Sep=%6.2f ms".format(sep1Ms)
                }

                println(
                    "[BOKEH-BENCH ${w}x${h} R=%2.0f] 8T: 2D=%8.2f ms -> Sep=%6.2f ms (%6.2fx) | %s | Scene MAE=%.2e PSNR=%.2f dB"
                        .format(radius, refMtMs, sepMtMs, speedupMt, stSummary, sceneMae, scenePsnr),
                )

                assertTrue(scenePsnr >= 35.0, "Scene bokeh PSNR too low at ${w}x${h} R=$radius: $scenePsnr dB")
                assertTrue(sceneMae < 5e-3, "Scene bokeh MAE too high at ${w}x${h} R=$radius: $sceneMae")
            }
        }
    }
}
