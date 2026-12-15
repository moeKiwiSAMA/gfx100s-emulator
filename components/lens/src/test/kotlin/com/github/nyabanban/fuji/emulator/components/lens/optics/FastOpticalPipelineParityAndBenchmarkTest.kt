package com.github.nyabanban.fuji.emulator.components.lens.optics

import com.github.nyabanban.fuji.emulator.api.BayerPattern
import com.github.nyabanban.fuji.emulator.api.BokehMaskShape
import com.github.nyabanban.fuji.emulator.api.Exposure
import com.github.nyabanban.fuji.emulator.api.LensParameters
import com.github.nyabanban.fuji.emulator.api.LinearRadianceFrame
import com.github.nyabanban.fuji.emulator.api.OpticalPupilMask
import com.github.nyabanban.fuji.emulator.api.SceneDimension
import com.github.nyabanban.fuji.emulator.api.SensorGeometry
import com.github.nyabanban.fuji.emulator.components.lens.optics.vulkan.OpticalFilterStackConfig
import com.github.nyabanban.fuji.emulator.components.lens.optics.vulkan.OpticsBackendPreference
import com.github.nyabanban.fuji.emulator.components.lens.optics.vulkan.VulkanOpticalBackend
import org.junit.jupiter.api.Test
import java.nio.ByteBuffer
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.hypot
import kotlin.math.sin
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue

class FastOpticalPipelineParityAndBenchmarkTest {
    private fun buildSynthetic3dScene(w: Int, h: Int): Pair<LinearRgbImage, FloatArray> {
        val count = w * h
        val r = FloatArray(count)
        val g = FloatArray(count)
        val b = FloatArray(count)
        val depth = FloatArray(count) { 12.0f }

        for (y in 0 until h) {
            val row = y * w
            for (x in 0 until w) {
                val i = row + x
                // Background specular grid at 12.0 m
                val orb = ((x % 64) - 32).let { dx -> ((y % 64) - 32).let { dy -> dx * dx + dy * dy < 36 } }
                if (orb) {
                    r[i] = 0.96f
                    g[i] = 0.82f
                    b[i] = 0.36f
                } else {
                    r[i] = 0.04f
                    g[i] = 0.06f
                    b[i] = 0.12f
                }
                depth[i] = 12.0f

                // Midground high-contrast checker at 2.5 m
                if (x in (w / 4) until (w * 3 / 4) && y in (h / 4) until (h * 3 / 4)) {
                    val v = if (((x / 8) + (y / 8)) % 2 == 0) 0.85f else 0.08f
                    r[i] = v
                    g[i] = v * 0.95f
                    b[i] = v * 0.90f
                    depth[i] = 2.5f
                }

                // Foreground focus target at 0.8 m
                if (x < w / 4 && y > h / 2) {
                    val v = if ((x / 4) % 2 == 0) 0.92f else 0.05f
                    r[i] = v
                    g[i] = v
                    b[i] = v
                    depth[i] = 0.8f
                }
            }
        }
        return LinearRgbImage(w, h, r, g, b) to depth
    }

    @Test
    fun multiThreadedStripedPipelineMatchesSingleThreadedReferenceBitExactly() {
        val w = 256
        val h = 144
        val (scene, depth) = buildSynthetic3dScene(w, h)
        val geom = SensorGeometry(w, h, 16, BayerPattern.RGGB, 3.76)
        val lensParams = LensParameters("gf80-f17", 80.0, 1.7, 2.5, 0.9, 0.02)
        val exposure = Exposure(0L, 2_000_000L, 200, lensParams)
        val ibis = IbisShiftState(shiftXPixels = 3.5, shiftYPixels = -2.25, rollRadians = 0.03)

        val single = CpuOpticalPipeline(maxBokehRadiusPx = 12, parallelThreads = 1)
        val parallel = CpuOpticalPipeline(maxBokehRadiusPx = 12, parallelThreads = OpticalParallelExecutor.defaultThreadCount)

        // 1. Circular 3D bokeh + distortion + lateral CA + vignetting + noisy Bayer readout
        val circularProfile = OpticalLensProfile.fromLensParameters(
            lens = lensParams,
            referenceFocalLengthMm = 63.0,
            k1 = -0.05,
            k2 = 0.01,
            caRedScale = 1.004,
            caBlueScale = 0.996,
            cos4Power = 2.5,
            mechanicalVignetting = 0.25,
            wideOpenContrastDrop = 0.15,
            flareStrength = 0.2,
        )
        val noisyConfig = CmosNoiseConfig(seed = 1337L, enableNoise = true, blackLevel = 256)
        val buf1 = ByteBuffer.allocate(w * h * 2)
        val bufN = ByteBuffer.allocate(w * h * 2)
        single.render(scene, geom, exposure, circularProfile, ibis, noisyConfig, buf1, depthMeters = depth, frameIndex = 7L)
        parallel.render(scene, geom, exposure, circularProfile, ibis, noisyConfig, bufN, depthMeters = depth, frameIndex = 7L)
        assertContentEquals(buf1.array(), bufN.array(), "Circular 3D bokeh + noisy Bayer must be bit-exact across 1 vs N threads")

        // 2. Shaped bokeh (polygonal blades + cat's-eye + onion-ring + rim highlight + LoCA)
        val shapedProfile = circularProfile.copy(
            fNumber = 2.8,
            minFNumber = 1.7,
            longitudinalCaDefocusMm = 1.5,
            apertureBladeCount = 7,
            apertureBladeRoundness = 0.35,
            bokehCatsEye = 0.4,
            bokehOnionRing = 0.2,
            bokehRimHighlight = 0.3,
        )
        val sImg1 = single.renderLinearRgb(scene, w, h, shapedProfile, ibis, depthMeters = depth)
        val sImgN = parallel.renderLinearRgb(scene, w, h, shapedProfile, ibis, depthMeters = depth)
        assertContentEquals(sImg1.red, sImgN.red, "Shaped 3D bokeh + LoCA Red channel must be bit-exact across 1 vs N threads")
        assertContentEquals(sImg1.green, sImgN.green, "Shaped 3D bokeh + LoCA Green channel must be bit-exact across 1 vs N threads")
        assertContentEquals(sImg1.blue, sImgN.blue, "Shaped 3D bokeh + LoCA Blue channel must be bit-exact across 1 vs N threads")

        // 3. Planar 2D separable box-blur defocus
        val pImg1 = single.renderLinearRgb(scene, w, h, circularProfile, ibis, planarSubjectDistanceM = 0.8)
        val pImgN = parallel.renderLinearRgb(scene, w, h, circularProfile, ibis, planarSubjectDistanceM = 0.8)
        assertContentEquals(pImg1.green, pImgN.green, "Planar separable defocus must be bit-exact across 1 vs N threads")
    }

    @Test
    fun lensOpticalSceneFilterHonorsSceneSource2DVirtualSubjectDistance() {
        val w = 160
        val h = 90
        val count = w * h
        val stripes = FloatArray(count) { i -> if ((i % w) % 4 < 2) 0.9f else 0.1f }
        val geom = SensorGeometry(w, h, 16, BayerPattern.RGGB, 3.76)
        val lensParams = LensParameters("gf80-f17", 80.0, 1.7, 10.0, 0.9, 0.0)
        val exposure = Exposure(0L, 1_000_000L, 100, lensParams)
        val filter = LensOpticalSceneFilter(
            enabled = true,
            profile = OpticalLensProfile.fromLensParameters(lensParams),
            noiseConfig = CmosNoiseConfig.NOISELESS,
            planarSubjectDistanceM = null, // defers to SceneSource2D.virtualSubjectDistanceM!
        )

        val sharpFrame2D = LinearRadianceFrame(w, h, stripes, stripes, stripes, dimension = SceneDimension.DIM_2D, virtualSubjectDistanceM = 10.0)
        val nearFrame2D = LinearRadianceFrame(w, h, stripes, stripes, stripes, dimension = SceneDimension.DIM_2D, virtualSubjectDistanceM = 1.5)

        val outSharp = ByteBuffer.allocate(count * 2)
        val outNear = ByteBuffer.allocate(count * 2)
        filter.filterRadianceFrame(sharpFrame2D, exposure, geom, outSharp, 0L)
        filter.filterRadianceFrame(nearFrame2D, exposure, geom, outNear, 1L)
        assertFalse(outSharp.array().contentEquals(outNear.array()), "Changing SceneSource2D virtualSubjectDistanceM must modulate defocus & invalidate cache")
        assertEquals(2L, filter.cacheMisses)
    }

    @Test
    fun benchmark3dFocusSweepMultiThreadedSpeedup() {
        val w = 1024
        val h = 576
        val (scene, depth) = buildSynthetic3dScene(w, h)
        val geom = SensorGeometry(w, h, 16, BayerPattern.RGGB, 3.76)
        val focusSweep = doubleArrayOf(0.8, 1.4, 2.5, 4.5, 8.0, 12.0)

        val single = CpuOpticalPipeline(maxBokehRadiusPx = 12, parallelThreads = 1)
        val multi = CpuOpticalPipeline(maxBokehRadiusPx = 12, parallelThreads = OpticalParallelExecutor.defaultThreadCount)
        val ws1 = OpticalFrameWorkspace()
        val wsN = OpticalFrameWorkspace()
        val dst = ByteBuffer.allocate(w * h * 2)

        fun runSweep(pipeline: CpuOpticalPipeline, ws: OpticalFrameWorkspace): Long {
            val t0 = System.nanoTime()
            for (d in focusSweep) {
                val lp = LensParameters("gf80-f17", 80.0, 1.7, d, 0.9, 0.0)
                val exp = Exposure(0L, 1_000_000L, 100, lp)
                val prof = OpticalLensProfile.fromLensParameters(lp, k1 = -0.04, cos4Power = 2.0, mechanicalVignetting = 0.2)
                dst.clear()
                pipeline.render(scene, geom, exp, prof, IbisShiftState.ZERO, CmosNoiseConfig.NOISELESS, dst, depthMeters = depth, workspace = ws)
            }
            return System.nanoTime() - t0
        }

        // Warmup JIT
        runSweep(single, ws1)
        runSweep(multi, wsN)

        val singleNs = runSweep(single, ws1)
        val multiNs = runSweep(multi, wsN)
        val singleMsPerFrame = singleNs / 1_000_000.0 / focusSweep.size
        val multiMsPerFrame = multiNs / 1_000_000.0 / focusSweep.size
        val singleFps = 1000.0 / singleMsPerFrame
        val multiFps = 1000.0 / multiMsPerFrame
        val speedup = singleNs.toDouble() / multiNs.toDouble().coerceAtLeast(1.0)

        println(
            "[OPTICS-PERF-BENCH] 1024x576 3D focus-sweep (${focusSweep.size} steps, maxBokeh=12, threads=${multi.parallelThreads}): " +
                "1T=${"%.2f".format(singleMsPerFrame)} ms/f (${"%.1f".format(singleFps)} FPS) -> " +
                "${multi.parallelThreads}T=${"%.2f".format(multiMsPerFrame)} ms/f (${"%.1f".format(multiFps)} FPS), " +
                "speedup=${"%.2f".format(speedup)}x",
        )
        if (multi.parallelThreads >= 4) {
            assertTrue(speedup >= 1.5, "Expected >=1.5x multi-threaded speedup on ${multi.parallelThreads} threads (got ${"%.2f".format(speedup)}x)")
        }
        assertTrue(abs(multiFps) > 0.0)
    }

    @Test
    fun shapedPupilMaskBokehWithLoCaAndCatsEyeMatchesSingleThreadAndEliminatesPerfCliff() {
        val star5Mask = object : OpticalPupilMask {
            override val shape: BokehMaskShape = BokehMaskShape.STAR_5
            override val angleDeg: Double = 0.0
            override val scale: Double = 0.96
            override val active: Boolean = true
            override val cacheKey: Long = 0x57A5_110L
            private val sector = 2.0 * PI / 5.0
            private val halfSector = PI / 5.0
            private val sinHalf = sin(halfSector)
            override fun pupilWeight(ux: Double, uy: Double): Double {
                val r = hypot(ux, uy)
                val rOut = scale
                val rIn = scale * 0.382
                if (r >= rOut + 0.085) return 0.0
                if (r <= rIn - 0.085) return 1.0
                val theta = atan2(uy, ux) + PI * 0.5
                var mod = theta % sector
                if (mod < 0.0) mod += sector
                val phi = if (mod <= halfSector) mod else (sector - mod)
                val denom = rIn * sin(halfSector - phi) + rOut * sin(phi)
                val edgeR = if (denom > 1e-6) (rOut * rIn * sinHalf) / denom else rIn
                return ((edgeR - r) / 0.085 + 0.5).coerceIn(0.0, 1.0)
            }
        }

        // 1. Bit-exact 1T vs NT parity with GF110-like LoCA + CatsEye + OnionRing + RimHighlight + STAR_5 mask
        val wP = 192
        val hP = 128
        val (sceneP, depthP) = buildSynthetic3dScene(wP, hP)
        val gf110Profile = OpticalLensProfile(
            focalLengthMm = 110.0,
            fNumber = 2.0,
            minFNumber = 2.0,
            focusDistanceM = 1.6,
            longitudinalCaDefocusMm = 1.4,
            apertureBladeCount = 9,
            apertureBladeRoundness = 0.75,
            bokehCatsEye = 0.38,
            bokehOnionRing = 0.14,
            bokehRimHighlight = 0.22,
        )
        val single = CpuOpticalPipeline(maxBokehRadiusPx = 18, parallelThreads = 1)
        val multi = CpuOpticalPipeline(maxBokehRadiusPx = 18, parallelThreads = OpticalParallelExecutor.defaultThreadCount)
        val img1 = single.renderLinearRgb(sceneP, wP, hP, gf110Profile, depthMeters = depthP, pupilMask = star5Mask)
        val imgN = multi.renderLinearRgb(sceneP, wP, hP, gf110Profile, depthMeters = depthP, pupilMask = star5Mask)
        assertContentEquals(img1.red, imgN.red, "STAR_5 + LoCA + CatsEye Red must be bit-exact 1T vs NT")
        assertContentEquals(img1.green, imgN.green, "STAR_5 + LoCA + CatsEye Green must be bit-exact 1T vs NT")
        assertContentEquals(img1.blue, imgN.blue, "STAR_5 + LoCA + CatsEye Blue must be bit-exact 1T vs NT")

        // 2. LiveView-resolution (640x480) throughput benchmark with GF110 f/2.0 + STAR_5 pupil mask
        val wB = 640
        val hB = 480
        val (sceneB, depthB) = buildSynthetic3dScene(wB, hB)
        val ws = OpticalFrameWorkspace()
        // Warmup
        repeat(2) {
            multi.renderLinearRgb(sceneB, wB, hB, gf110Profile, depthMeters = depthB, pupilMask = star5Mask, workspace = ws)
        }
        val iters = 5
        var totalNs = 0L
        var bestNs = Long.MAX_VALUE
        repeat(iters) {
            val iterStart = System.nanoTime()
            multi.renderLinearRgb(sceneB, wB, hB, gf110Profile, depthMeters = depthB, pupilMask = star5Mask, workspace = ws)
            val elapsed = System.nanoTime() - iterStart
            totalNs += elapsed
            if (elapsed < bestNs) bestNs = elapsed
        }
        val msPerFrame = totalNs / 1_000_000.0 / iters
        val bestMsPerFrame = bestNs / 1_000_000.0
        val isCi = System.getenv("CI") != null || System.getenv("GITLAB_CI") != null
        val threadScale = 6.0 / multi.parallelThreads.coerceIn(1, 6)
        val cliffLimitMs = (if (isCi) 300.0 else 180.0) * threadScale
        println("[OPTICS-PERF-BENCH] 640x480 GF110 f/2.0 STAR_5+LoCA+CatsEye (${multi.parallelThreads}T): avg=${"%.2f".format(msPerFrame)} ms/f best=${"%.2f".format(bestMsPerFrame)} ms/f (${"%.1f".format(1000.0 / bestMsPerFrame)} FPS, limit=${cliffLimitMs.toInt()} ms/f)")
        assertTrue(bestMsPerFrame < cliffLimitMs, "GF110 f/2.0 STAR_5 bokeh must avoid perf cliff (best <${cliffLimitMs.toInt()} ms/f, got best=${"%.2f".format(bestMsPerFrame)} ms/f avg=${"%.2f".format(msPerFrame)} ms/f)")
    }

    @Test
    fun vulkanCpuFallbackAppliesBlackMistStarCrossAndUvFilters() {
        val w = 96
        val h = 64
        val n = w * h
        val r = FloatArray(n) { 0.05f }
        val g = FloatArray(n) { 0.05f }
        val b = FloatArray(n) { 0.05f }
        // Bright 4x4 specular highlight in center
        for (y in (h / 2 - 2)..(h / 2 + 1)) {
            for (x in (w / 2 - 2)..(w / 2 + 1)) {
                val idx = y * w + x
                r[idx] = 2.0f; g[idx] = 2.0f; b[idx] = 2.0f
            }
        }
        val scene = LinearRgbImage(w, h, r, g, b)
        val geom = SensorGeometry(w, h, 14, BayerPattern.RGGB, 3.76)
        val lp = LensParameters("gf63", 63.0, 2.8, 2.0, 0.95, 0.0)
        val exp = Exposure(0L, 1_000_000L, 100, lp)
        val profile = OpticalLensProfile.fromLensParameters(lp)

        VulkanOpticalBackend(preference = OpticsBackendPreference.CPU).use { backend ->
            val baseBuf = ByteBuffer.allocate(n * 2)
            backend.renderToBayer(scene, geom, exp, profile, IbisShiftState.ZERO, CmosNoiseConfig.NOISELESS, baseBuf, filterStack = OpticalFilterStackConfig.NONE)

            val mistBuf = ByteBuffer.allocate(n * 2)
            backend.renderToBayer(
                scene, geom, exp, profile, IbisShiftState.ZERO, CmosNoiseConfig.NOISELESS, mistBuf,
                filterStack = OpticalFilterStackConfig(blackMistStrength = 0.7, blackMistRadiusPx = 6.0, blackMistThreshold = 0.5),
            )
            assertFalse(baseBuf.array().contentEquals(mistBuf.array()), "CPU fallback must apply FLAG_BLACK_MIST")

            val starBuf = ByteBuffer.allocate(n * 2)
            backend.renderToBayer(
                scene, geom, exp, profile, IbisShiftState.ZERO, CmosNoiseConfig.NOISELESS, starBuf,
                filterStack = OpticalFilterStackConfig(starPoints = 6, starStrength = 0.8, starRadiusPx = 14.0, starThreshold = 0.6),
            )
            assertFalse(baseBuf.array().contentEquals(starBuf.array()), "CPU fallback must apply FLAG_STAR_CROSS")

            val uvBuf = ByteBuffer.allocate(n * 2)
            backend.renderToBayer(
                scene, geom, exp, profile, IbisShiftState.ZERO, CmosNoiseConfig.NOISELESS, uvBuf,
                filterStack = OpticalFilterStackConfig(uvEnabled = true, uvVeilingGlare = 0.15, uvGhostIntensity = 0.2, uvTintR = 1.05, uvTintG = 1.0, uvTintB = 0.92),
            )
            assertFalse(baseBuf.array().contentEquals(uvBuf.array()), "CPU fallback must apply FLAG_UV")
        }
    }

    @Test
    fun wave3NativeOpticsWarpBokehAndMosaicParityAndBenchmark() {
        val w = 1024
        val h = 576
        val (scene, depth) = buildSynthetic3dScene(w, h)
        val geom = SensorGeometry(w, h, 16, BayerPattern.RGGB, 3.76)
        val lensParams = LensParameters("gf80-f17", 80.0, 1.7, 2.5, 0.9, 0.02)
        val exposure = Exposure(0L, 2_000_000L, 200, lensParams)
        val ibis = IbisShiftState(shiftXPixels = 3.5, shiftYPixels = -2.25, rollRadians = 0.03)
        val profile = OpticalLensProfile.fromLensParameters(
            lens = lensParams,
            referenceFocalLengthMm = 63.0,
            k1 = -0.05,
            k2 = 0.01,
            caRedScale = 1.004,
            caBlueScale = 0.996,
            cos4Power = 2.5,
            mechanicalVignetting = 0.25,
        )
        val pipeline = CpuOpticalPipeline(maxBokehRadiusPx = 12, parallelThreads = OpticalParallelExecutor.defaultThreadCount)
        val noiseless = CmosNoiseConfig.NOISELESS
        val noisy = CmosNoiseConfig(seed = 4242L, enableNoise = true, blackLevel = 256)

        val ktNoiseless = ByteBuffer.allocate(w * h * 2)
        val ktNoisy = ByteBuffer.allocate(w * h * 2)
        val ktMs: Double
        NativeOpticsSimdBridge.forceDisabled = true
        try {
            pipeline.render(scene, geom, exposure, profile, ibis, noiseless, ktNoiseless, depthMeters = depth, frameIndex = 3L)
            val t0 = System.nanoTime()
            repeat(3) {
                ktNoisy.clear()
                pipeline.render(scene, geom, exposure, profile, ibis, noisy, ktNoisy, depthMeters = depth, frameIndex = 3L)
            }
            ktMs = (System.nanoTime() - t0) / 1e6 / 3.0
        } finally {
            NativeOpticsSimdBridge.forceDisabled = false
        }

        if (NativeOpticsSimdBridge.isAvailable) {
            val natNoiseless = ByteBuffer.allocate(w * h * 2)
            val natNoisy = ByteBuffer.allocate(w * h * 2)
            pipeline.render(scene, geom, exposure, profile, ibis, noiseless, natNoiseless, depthMeters = depth, frameIndex = 3L)
            val t1 = System.nanoTime()
            repeat(5) {
                natNoisy.clear()
                pipeline.render(scene, geom, exposure, profile, ibis, noisy, natNoisy, depthMeters = depth, frameIndex = 3L)
            }
            val natMs = (System.nanoTime() - t1) / 1e6 / 5.0

            // Compare 16-bit Bayer ADU samples (allow <= 1 ADU for float FMA rounding across AVX2/AVX-512 bokeh)
            var maxDiffNoiseless = 0
            var maxDiffNoisy = 0
            val kn = ktNoiseless.array()
            val nn = natNoiseless.array()
            val ky = ktNoisy.array()
            val ny = natNoisy.array()
            for (i in 0 until w * h) {
                val a0 = (kn[i * 2].toInt() and 0xFF) or ((kn[i * 2 + 1].toInt() and 0xFF) shl 8)
                val b0 = (nn[i * 2].toInt() and 0xFF) or ((nn[i * 2 + 1].toInt() and 0xFF) shl 8)
                val d0 = abs(a0 - b0)
                if (d0 > maxDiffNoiseless) maxDiffNoiseless = d0

                val a1 = (ky[i * 2].toInt() and 0xFF) or ((ky[i * 2 + 1].toInt() and 0xFF) shl 8)
                val b1 = (ny[i * 2].toInt() and 0xFF) or ((ny[i * 2 + 1].toInt() and 0xFF) shl 8)
                val d1 = abs(a1 - b1)
                if (d1 > maxDiffNoisy) maxDiffNoisy = d1
            }
            assertTrue(maxDiffNoiseless <= 2, "Native optics noiseless max ADU diff=$maxDiffNoiseless exceeds 2")
            assertTrue(maxDiffNoisy <= 3, "Native optics noisy max ADU diff=$maxDiffNoisy exceeds 3")
            println(
                "[WAVE3-BENCH][CpuOpticalPipeline 1024x576 Warp+Bokeh+NoisyMosaic] Kotlin=%.3f ms | Native(%s)=%.3f ms | Speedup=%.2fx (maxDiff noiseless=%d noisy=%d)"
                    .format(ktMs, NativeOpticsSimdBridge.backendName, natMs, ktMs / natMs, maxDiffNoiseless, maxDiffNoisy),
            )
        }
    }
}
