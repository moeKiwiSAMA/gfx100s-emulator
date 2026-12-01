package com.github.nyabanban.fuji.emulator.components.filter.algo

import org.junit.jupiter.api.Assertions.assertTrue
import org.junit.jupiter.api.Test
import kotlin.math.abs
import kotlin.math.log10
import kotlin.math.sin
import kotlin.math.sqrt

class RecursiveIirGaussianTest {

    private fun makeScenePlane(width: Int, height: Int, seed: Int = 0x13579BDF): FloatArray {
        val out = FloatArray(width * height)
        var s = seed
        for (y in 0 until height) {
            val fy = y.toFloat() / height
            val row = y * width
            for (x in 0 until width) {
                val fx = x.toFloat() / width
                s = s xor (s shl 13)
                s = s xor (s ushr 17)
                s = s xor (s shl 5)
                val noise = ((s and 0xFFFF) / 65535.0f) * 0.12f
                val grad = 0.25f + 0.35f * fx + 0.20f * sin(fx * 18.0f) * sin(fy * 14.0f)
                out[row + x] = (grad + noise).coerceIn(0f, 1.0f)
            }
        }
        // Specular highlights (Black Mist / Halation style)
        val spots = listOf(
            Triple(width / 4, height / 3, 1.8f),
            Triple(width * 2 / 3, height / 2, 2.2f),
            Triple(width - 6, height / 4, 1.5f), // Near-edge highlight to stress Triggs-Sdika boundary!
        )
        for ((cx, cy, peak) in spots) {
            for (dy in -3..3) {
                val py = (cy + dy).coerceIn(0, height - 1)
                for (dx in -3..3) {
                    val px = (cx + dx).coerceIn(0, width - 1)
                    out[py * width + px] = peak
                }
            }
        }
        return out
    }

    private fun computeMaeAndPsnr(ref: FloatArray, test: FloatArray, peak: Double = 1.0): Pair<Double, Double> {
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
    fun `constant field is preserved exactly with Triggs-Sdika boundary conditions`() {
        val w = 128
        val h = 96
        val src = FloatArray(w * h) { 0.42f }
        val dst = FloatArray(w * h)
        val scratch = RecursiveIirGaussian.Scratch()

        for (sigma in doubleArrayOf(1.0, 4.0, 8.0, 16.0, 32.0, 64.0)) {
            RecursiveIirGaussian.blurPlane(src, dst, w, h, sigma, scratch, threads = 1)
            var maxErr = 0.0
            for (i in dst.indices) {
                val e = abs(dst[i] - 0.42f).toDouble()
                if (e > maxErr) maxErr = e
            }
            assertTrue(maxErr < 1e-5, "Constant field drift at sigma=$sigma: maxErr=$maxErr")
        }
    }

    @Test
    fun `impulse response matches exact Gaussian variance symmetry and unit energy`() {
        val size = 513
        val center = size / 2
        val src = FloatArray(size * size)
        val dst = FloatArray(size * size)
        val scratch = RecursiveIirGaussian.Scratch()

        for (sigma in doubleArrayOf(4.0, 8.0, 16.0, 32.0)) {
            src.fill(0f)
            src[center * size + center] = 1.0f
            RecursiveIirGaussian.blurPlane(src, dst, size, size, sigma, scratch, threads = 1)

            var totalEnergy = 0.0
            var varX = 0.0
            var varY = 0.0
            var maxAsym = 0.0
            for (y in 0 until size) {
                val dy = (y - center).toDouble()
                val row = y * size
                val mirrorRow = (size - 1 - y) * size
                for (x in 0 until size) {
                    val v = dst[row + x].toDouble()
                    val dx = (x - center).toDouble()
                    totalEnergy += v
                    varX += v * dx * dx
                    varY += v * dy * dy
                    val asym = abs(v - dst[mirrorRow + (size - 1 - x)].toDouble())
                    if (asym > maxAsym) maxAsym = asym
                }
            }
            val measuredSigmaX = sqrt(varX / totalEnergy)
            val measuredSigmaY = sqrt(varY / totalEnergy)
            println(
                "[IIR-PSF sigma=$sigma] energy=%.6f sigmaX=%.4f sigmaY=%.4f maxAsym=%.2e"
                    .format(totalEnergy, measuredSigmaX, measuredSigmaY, maxAsym),
            )
            assertTrue(abs(totalEnergy - 1.0) < 1e-3, "Energy mismatch at sigma=$sigma: $totalEnergy")
            assertTrue(abs(measuredSigmaX - sigma) / sigma < 0.015, "sigmaX mismatch: $measuredSigmaX vs $sigma")
            assertTrue(abs(measuredSigmaY - sigma) / sigma < 0.015, "sigmaY mismatch: $measuredSigmaY vs $sigma")
            assertTrue(maxAsym < 1e-6, "Impulse asymmetry at sigma=$sigma: $maxAsym")
        }
    }

    @Test
    fun `multi-thread IIR matches single-thread bit-for-bit`() {
        val w = 512
        val h = 384
        val src = makeScenePlane(w, h)
        val dst1 = FloatArray(w * h)
        val dst4 = FloatArray(w * h)
        val scratch = RecursiveIirGaussian.Scratch()

        RecursiveIirGaussian.blurPlane(src, dst1, w, h, sigma = 16.0, scratch = scratch, threads = 1)
        RecursiveIirGaussian.blurPlane(src, dst4, w, h, sigma = 16.0, scratch = scratch, threads = 4)

        var maxErr = 0f
        for (i in dst1.indices) {
            val e = abs(dst1[i] - dst4[i])
            if (e > maxErr) maxErr = e
        }
        assertTrue(maxErr == 0f, "Multi-thread parity mismatch: maxErr=$maxErr")
    }

    @Test
    fun `AB fidelity and benchmark IIR vs exact separable FIR across sigma 4 to 64`() {
        val sigmas = doubleArrayOf(4.0, 8.0, 16.0, 32.0, 64.0)
        val resolutions = listOf(1024 to 576, 2048 to 1536)
        val mtThreads = 8

        println("=== Algorithm 1: O(1) Recursive IIR Gaussian (VYV-1998 + Triggs-Sdika-2006) vs Separable FIR ===")
        for ((w, h) in resolutions) {
            val count = w * h
            val srcR = makeScenePlane(w, h, seed = 0x11112222)
            val srcG = makeScenePlane(w, h, seed = 0x33334444)
            val srcB = makeScenePlane(w, h, seed = 0x55556666)
            val firR = FloatArray(count)
            val firG = FloatArray(count)
            val firB = FloatArray(count)
            val iirR = FloatArray(count)
            val iirG = FloatArray(count)
            val iirB = FloatArray(count)
            val firTmp = FloatArray(count)
            val scratch = RecursiveIirGaussian.Scratch(count)

            // JIT warmup (both 1T and 8T planar RGB paths)
            repeat(2) {
                RecursiveIirGaussian.referenceSeparableFirGaussian(srcR, firR, w, h, 8.0, firTmp, threads = 1)
                RecursiveIirGaussian.blurPlanarRgb(srcR, srcG, srcB, iirR, iirG, iirB, w, h, 8.0, scratch, threads = 1)
                RecursiveIirGaussian.referenceSeparableFirGaussian(srcR, firR, w, h, 8.0, firTmp, threads = mtThreads)
                RecursiveIirGaussian.blurPlanarRgb(srcR, srcG, srcB, iirR, iirG, iirB, w, h, 8.0, scratch, threads = mtThreads)
            }

            for (sigma in sigmas) {
                // Accuracy check (on R plane, full frame including boundaries)
                RecursiveIirGaussian.referenceSeparableFirGaussian(srcR, firR, w, h, sigma, firTmp, threads = mtThreads)
                RecursiveIirGaussian.blurPlane(srcR, iirR, w, h, sigma, scratch, threads = mtThreads)
                val (mae, psnr) = computeMaeAndPsnr(firR, iirR, peak = 1.0)

                val iters = if (w <= 1024) 3 else 2

                // Single-thread RGB (3 planes) A/B timing
                val fir1T0 = System.nanoTime()
                repeat(iters) {
                    RecursiveIirGaussian.referenceSeparableFirGaussian(srcR, firR, w, h, sigma, firTmp, threads = 1)
                    RecursiveIirGaussian.referenceSeparableFirGaussian(srcG, firG, w, h, sigma, firTmp, threads = 1)
                    RecursiveIirGaussian.referenceSeparableFirGaussian(srcB, firB, w, h, sigma, firTmp, threads = 1)
                }
                val fir1Ms = (System.nanoTime() - fir1T0) / 1e6 / iters

                val iir1T0 = System.nanoTime()
                repeat(iters) {
                    RecursiveIirGaussian.blurPlanarRgb(srcR, srcG, srcB, iirR, iirG, iirB, w, h, sigma, scratch, threads = 1)
                }
                val iir1Ms = (System.nanoTime() - iir1T0) / 1e6 / iters

                // Multi-thread (8T) RGB (3 planes) A/B timing
                val firMtT0 = System.nanoTime()
                repeat(iters) {
                    RecursiveIirGaussian.referenceSeparableFirGaussian(srcR, firR, w, h, sigma, firTmp, threads = mtThreads)
                    RecursiveIirGaussian.referenceSeparableFirGaussian(srcG, firG, w, h, sigma, firTmp, threads = mtThreads)
                    RecursiveIirGaussian.referenceSeparableFirGaussian(srcB, firB, w, h, sigma, firTmp, threads = mtThreads)
                }
                val firMtMs = (System.nanoTime() - firMtT0) / 1e6 / iters

                val iirMtT0 = System.nanoTime()
                repeat(iters) {
                    RecursiveIirGaussian.blurPlanarRgb(srcR, srcG, srcB, iirR, iirG, iirB, w, h, sigma, scratch, threads = mtThreads)
                }
                val iirMtMs = (System.nanoTime() - iirMtT0) / 1e6 / iters

                println(
                    "[IIR-BENCH ${w}x${h} sigma=%2.0f] 1T: FIR=%7.2f ms -> IIR=%6.2f ms (%5.2fx) | 8T: FIR=%6.2f ms -> IIR=%5.2f ms (%5.2fx) | MAE=%.2e PSNR=%.2f dB"
                        .format(sigma, fir1Ms, iir1Ms, fir1Ms / iir1Ms, firMtMs, iirMtMs, firMtMs / iirMtMs, mae, psnr),
                )

                assertTrue(mae < 2e-3, "IIR MAE too high at ${w}x${h} sigma=$sigma: $mae")
                assertTrue(psnr > 50.0, "IIR PSNR too low at ${w}x${h} sigma=$sigma: $psnr dB")
            }
        }
    }
}
