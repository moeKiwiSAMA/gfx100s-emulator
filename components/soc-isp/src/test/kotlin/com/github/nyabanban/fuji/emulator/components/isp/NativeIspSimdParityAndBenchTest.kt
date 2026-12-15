package com.github.nyabanban.fuji.emulator.components.isp

import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.Exposure
import com.github.nyabanban.fuji.emulator.api.LensParameters
import com.github.nyabanban.fuji.emulator.api.SensorPort
import java.lang.foreign.Arena
import java.lang.foreign.MemorySegment
import org.junit.jupiter.api.Assertions.assertEquals
import org.junit.jupiter.api.Assertions.assertTrue
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Test
import java.nio.ByteBuffer
import kotlin.math.abs
import kotlin.math.pow
import kotlin.math.roundToInt

class NativeIspSimdParityAndBenchTest {
    private class FlatDmaMemory(sizeBytes: Int) : DmaMemory {
        val bytes = ByteArray(sizeBytes)
        override fun check(address: Long, size: Long, write: Boolean) {
            require(address >= 0L && address + size <= bytes.size.toLong())
        }
        override fun read(address: Long, destination: ByteBuffer) {
            val n = destination.remaining()
            destination.put(bytes, address.toInt(), n)
        }
        override fun write(address: Long, source: ByteBuffer) {
            val n = source.remaining()
            source.get(bytes, address.toInt(), n)
        }
    }

    private class SyntheticBayerSensor(
        private val rawFrame: ByteArray,
        private val gen: Long = 1L,
    ) : SensorPort {
        override fun expose(exposure: Exposure, destination: ByteBuffer): Int {
            destination.put(rawFrame)
            return rawFrame.size
        }
        override fun currentFrameGeneration(): Long = gen
    }

    private fun buildSyntheticBayer16(w: Int, h: Int): ByteArray {
        val raw = ByteArray(w * h * 2)
        for (y in 0 until h) {
            for (x in 0 until w) {
                // High-contrast checkerboard + smooth gradient to exercise demosaic, CCM, LUT, peaking, and AF
                val checker = if (((x / 16) + (y / 16)) % 2 == 0) 1400 else 2800
                val grad = ((x * 900) / w + (y * 600) / h)
                val v12 = (checker + grad + ((x * 7 + y * 13) and 0xFF)).coerceIn(0, 4095)
                val v16 = v12 shl 4
                val off = (y * w + x) * 2
                raw[off] = (v16 and 0xFF).toByte()
                raw[off + 1] = ((v16 ushr 8) and 0xFF).toByte()
            }
        }
        return raw
    }

    private fun buildColorPipeline(): IspColorPipeline {
        val words = LongArray(IspCoreOffsets.BANK_68000_OFFSETS.size)
        // Program realistic Q10 3x3 CCM at 0x300..0x314 (Provia-like saturation)
        val ccm = intArrayOf(1120, -84, -12, -52, 1140, -64, 18, -142, 1148)
        for (row in 0 until 3) {
            val w0 = (ccm[row * 3 + 0] and 0x1FFF).toLong() or ((ccm[row * 3 + 1] and 0x1FFF).toLong() shl 16)
            val w1 = (ccm[row * 3 + 2] and 0x1FFF).toLong()
            words[IspCoreOffsets.BANK_68000_INDEX.getValue(0x300 + row * 8)] = w0
            words[IspCoreOffsets.BANK_68000_INDEX.getValue(0x304 + row * 8)] = w1
        }
        // Program BT.601 Q10 YUV matrix at 0x500..0x514
        val yuv = intArrayOf(306, 601, 117, -173, -339, 512, 512, -429, -83)
        for (row in 0 until 3) {
            val w0 = (yuv[row * 3 + 0] and 0x1FFF).toLong() or ((yuv[row * 3 + 1] and 0x1FFF).toLong() shl 16)
            val w1 = (yuv[row * 3 + 2] and 0x1FFF).toLong()
            words[IspCoreOffsets.BANK_68000_INDEX.getValue(0x500 + row * 8)] = w0
            words[IspCoreOffsets.BANK_68000_INDEX.getValue(0x504 + row * 8)] = w1
        }
        return IspColorPipeline().apply { updateFromBank68000(words) }
    }

    private fun buildSrgbLut(): IntArray = IntArray(4096) { idx ->
        val c = idx / 4095.0
        val srgb = if (c <= 0.0031308) c * 12.92 else 1.055 * c.pow(1.0 / 2.4) - 0.055
        (srgb * 255.0).roundToInt().coerceIn(0, 255)
    }

    private fun buildTestLut3d16(): FloatArray {
        val lut = FloatArray(16 * 16 * 16 * 3)
        for (b in 0 until 16) {
            val fb = b / 15.0f
            for (g in 0 until 16) {
                val fg = g / 15.0f
                for (r in 0 until 16) {
                    val fr = r / 15.0f
                    val idx = ((b * 16 + g) * 16 + r) * 3
                    val luma = 0.2126f * fr + 0.7152f * fg + 0.0722f * fb
                    lut[idx + 0] = (fr * 0.96f + luma * 0.05f).coerceIn(0f, 1f)
                    lut[idx + 1] = (fg * 0.95f + luma * 0.04f).coerceIn(0f, 1f)
                    lut[idx + 2] = (fb * 0.90f + luma * 0.08f + (1f - luma) * 0.02f).coerceIn(0f, 1f)
                }
            }
        }
        return lut
    }

    private fun applyLut3dReference(lut: FloatArray, r8: Int, g8: Int, b8: Int): Triple<Int, Int, Int> {
        val scale = 15.0f / 255.0f
        val fr = r8 * scale
        val fg = g8 * scale
        val fb = b8 * scale
        val r0 = fr.toInt().coerceAtMost(14)
        val g0 = fg.toInt().coerceAtMost(14)
        val b0 = fb.toInt().coerceAtMost(14)
        val dr = fr - r0
        val dg = fg - g0
        val db = fb - b0
        val base = ((b0 * 16 + g0) * 16 + r0) * 3
        fun interp(c: Int): Int {
            val c000 = lut[base + c]
            val c100 = lut[base + 3 + c]
            val c010 = lut[base + 48 + c]
            val c110 = lut[base + 51 + c]
            val c001 = lut[base + 768 + c]
            val c101 = lut[base + 771 + c]
            val c011 = lut[base + 816 + c]
            val c111 = lut[base + 819 + c]
            val c00 = c000 + (c100 - c000) * dr
            val c10 = c010 + (c110 - c010) * dr
            val c01 = c001 + (c101 - c001) * dr
            val c11 = c011 + (c111 - c011) * dr
            val c0 = c00 + (c10 - c00) * dg
            val c1 = c01 + (c11 - c01) * dg
            val v = (c0 + (c1 - c0) * db).coerceIn(0f, 1f)
            return (v * 255.0f + 0.5f).toInt().coerceIn(0, 255)
        }
        return Triple(interp(0), interp(1), interp(2))
    }

    private fun requireOrAssumeNativeAvailable() {
        val required = System.getenv("FUJI_REQUIRE_ISP_SIMD") == "1" ||
            !System.getenv("FUJI_ISP_SIMD_LIBRARY").isNullOrBlank()
        if (required) {
            assertTrue(NativeIspSimdBridge.isAvailable, "Expected libfuji_isp_simd to load when FUJI_REQUIRE_ISP_SIMD=1 / FUJI_ISP_SIMD_LIBRARY is set")
        } else {
            assumeTrue(NativeIspSimdBridge.isAvailable, "libfuji_isp_simd not present; build with bash tools/native/isp-simd/build_isp_simd.sh linux")
        }
    }

    @Test
    fun `native ISP SIMD matches pure Kotlin LiveViewDmaEngine within 1 LSB across UYVY422 YYUV422 NV16 NV12 and histogram`() {
        requireOrAssumeNativeAvailable()

        val w = 1024
        val h = 576
        val raw = buildSyntheticBayer16(w, h)
        val sensor = SyntheticBayerSensor(raw)
        val lens = LensParameters("GF63mmF2.8", 63.0, 2.8, 5.0, 0.9, 0.0)
        val exposure = LiveViewDmaEngine.ExposureParams(1000L, 400, gainR1024 = 1120, gainG1024 = 1024, gainB1024 = 1180)
        val color = buildColorPipeline()
        val peaking = MfAssistPeakingFilter.fromWords(0L, 0x03C0_0000L, 0x80L, 2L, 0xFF55_0064L)
        val sizeWord = ((h - 1).toLong() shl 16) or (w - 1).toLong()

        data class Mode(val name: String, val semiPlanar: Boolean, val nv12: Boolean, val yyuv422: Boolean)
        val modes = listOf(
            Mode("UYVY422", false, false, false),
            Mode("YYUV422", false, false, true),
            Mode("NV16", true, false, false),
            Mode("NV12", true, true, false),
        )

        for (mode in modes) {
            val memKotlin = FlatDmaMemory(w * h * 4)
            val memNative = FlatDmaMemory(w * h * 4)
            val statsKotlin = IspStatsSramEngine()
            val statsNative = IspStatsSramEngine()
            val statsCfgK = LiveViewDmaEngine.StatsConfig(statsKotlin, 0L, 0L)
            val statsCfgN = LiveViewDmaEngine.StatsConfig(statsNative, 0L, 0L)

            val engKotlin = LiveViewDmaEngine().apply { allowNativeSimd = false }
            val engNative = LiveViewDmaEngine().apply { allowNativeSimd = true }

            val stride = if (mode.semiPlanar) w.toLong() else (w * 2).toLong()
            val ctrl = LiveViewDmaEngine.ENABLE_BIT_28 or (if (mode.nv12) (1L shl 20) else 0L)
            val yAddr = 0x1000L
            val uvAddr = if (mode.semiPlanar) (yAddr + w * h) else 0L

            assertTrue(
                engKotlin.pumpLiveViewDma(1L, yAddr, stride, sizeWord, ctrl, sensor, memKotlin, lens, uvAddr, 0L, 0L, peaking, exposure, statsCfgK, color, mode.yyuv422),
                "Kotlin pump failed for ${mode.name}",
            )
            assertTrue(
                engNative.pumpLiveViewDma(1L, yAddr, stride, sizeWord, ctrl, sensor, memNative, lens, uvAddr, 0L, 0L, peaking, exposure, statsCfgN, color, mode.yyuv422),
                "Native pump failed for ${mode.name}",
            )

            val checkBytes = if (mode.semiPlanar) w * h + (if (mode.nv12) w * h / 2 else w * h) else w * h * 2
            var maxDiff = 0
            for (i in 0 until checkBytes) {
                val a = memKotlin.bytes[yAddr.toInt() + i].toInt() and 0xFF
                val b = memNative.bytes[yAddr.toInt() + i].toInt() and 0xFF
                val d = abs(a - b)
                if (d > maxDiff) maxDiff = d
            }
            assertTrue(maxDiff <= 1, "Mode ${mode.name} exceeded 1 LSB parity: maxDiff=$maxDiff")
            assertEquals(statsKotlin.histFramesUpdated, statsNative.histFramesUpdated)
            for (bin in 0 until 1024) {
                val expected = statsKotlin.readHistogram(bin * 4, 4)
                val actual = statsNative.readHistogram(bin * 4, 4)
                assertEquals(expected, actual, "Mode ${mode.name} histogram bin $bin mismatch")
            }
        }
    }

    @Test
    fun `native ISP SIMD 16x16x16 3D LUT and single-pass AF contrast match reference within 1 LSB`() {
        requireOrAssumeNativeAvailable()
        val w = 256
        val h = 144
        val raw = buildSyntheticBayer16(w, h)
        val xmap = IntArray(w) { it }
        val lut = buildSrgbLut()
        val lut3d = buildTestLut3d16()
        val dstIdentity = ByteArray(w * h * 2)
        val dst3d = ByteArray(w * h * 2)
        val afOut = LongArray(1)

        // First verify identity 3D LUT reproduces 0-LSB identical UYVY + non-zero AF contrast
        val identityLut3d = FloatArray(16 * 16 * 16 * 3)
        for (b in 0 until 16) {
            for (g in 0 until 16) {
                for (r in 0 until 16) {
                    val idx = ((b * 16 + g) * 16 + r) * 3
                    identityLut3d[idx + 0] = r / 15.0f
                    identityLut3d[idx + 1] = g / 15.0f
                    identityLut3d[idx + 2] = b / 15.0f
                }
            }
        }
        val cfgNo3d = intArrayOf(
            w, h, 1, w, h, w * 2, 0, 0, 0, 0, w, h,
            1024, 1024, 1024,
            NativeIspSimdBridge.FLAG_AF_CONTRAST,
            10, 48, 0x008080FA, 0,
        )
        val cfgId3d = cfgNo3d.copyOf().also { it[15] = it[15] or NativeIspSimdBridge.FLAG_HAS_LUT3D }
        val afNo3d = LongArray(1)
        assertTrue(NativeIspSimdBridge.demosaicYuvMt(raw, dstIdentity, null, xmap, null, lut, lut, lut, null, null, null, afNo3d, cfgNo3d) >= 0)
        assertTrue(NativeIspSimdBridge.demosaicYuvMt(raw, dst3d, null, xmap, null, lut, lut, lut, identityLut3d, null, null, afOut, cfgId3d) >= 0)
        assertTrue(afNo3d[0] > 0L, "Expected positive AF contrast energy")
        assertEquals(afNo3d[0], afOut[0], "Identity 3D LUT AF contrast should match")
        var maxIdDiff = 0
        for (i in dstIdentity.indices) {
            val d = abs((dstIdentity[i].toInt() and 0xFF) - (dst3d[i].toInt() and 0xFF))
            if (d > maxIdDiff) maxIdDiff = d
        }
        assertTrue(maxIdDiff <= 1, "Identity 3D LUT maxDiff=$maxIdDiff")

        // Verify non-trivial FilmSim 3D LUT against reference trilinear interpolation on uniform RGGB patch
        val uniformRaw = ByteArray(w * h * 2)
        val rVal = 2800 shl 4
        val gVal = 1900 shl 4
        val bVal = 1100 shl 4
        for (y in 0 until h) {
            for (x in 0 until w) {
                val v = when {
                    (y and 1) == 0 && (x and 1) == 0 -> rVal
                    (y and 1) == 1 && (x and 1) == 1 -> bVal
                    else -> gVal
                }
                val off = (y * w + x) * 2
                uniformRaw[off] = (v and 0xFF).toByte()
                uniformRaw[off + 1] = ((v ushr 8) and 0xFF).toByte()
            }
        }
        assertTrue(NativeIspSimdBridge.demosaicYuvMt(uniformRaw, dst3d, null, xmap, null, lut, lut, lut, lut3d, null, null, null, cfgId3d) >= 0)
        val (er, eg, eb) = applyLut3dReference(lut3d, lut[2800], lut[1900], lut[1100])
        val expY = ((77 * er + 150 * eg + 29 * eb + 128) shr 8).coerceIn(0, 255)
        val expU = (((-43 * er - 85 * eg + 128 * eb + 128) shr 8) + 128).coerceIn(0, 255)
        val expV = (((128 * er - 107 * eg - 21 * eb + 128) shr 8) + 128).coerceIn(0, 255)
        val centerOff = (h / 2) * (w * 2) + (w / 2) * 2
        assertTrue(abs((dst3d[centerOff + 0].toInt() and 0xFF) - expU) <= 1)
        assertTrue(abs((dst3d[centerOff + 1].toInt() and 0xFF) - expY) <= 1)
        assertTrue(abs((dst3d[centerOff + 2].toInt() and 0xFF) - expV) <= 1)
    }

    @Test
    fun `benchmark Kotlin vs Native ISP SIMD at 1024x576 and 2048x1536`() {
        requireOrAssumeNativeAvailable()
        val color = buildColorPipeline()
        val exposure = LiveViewDmaEngine.ExposureParams(1000L, 400, 1120, 1024, 1180)
        val peaking = MfAssistPeakingFilter.fromWords(0L, 0x03C0_0000L, 0x80L, 2L, 0xFF55_0064L)
        val lens = LensParameters("GF63mmF2.8", 63.0, 2.8, 5.0, 0.9, 0.0)

        for ((w, h, iters) in listOf(Triple(1024, 576, 15), Triple(2048, 1536, 6))) {
            val raw = buildSyntheticBayer16(w, h)
            val sizeWord = ((h - 1).toLong() shl 16) or (w - 1).toLong()
            val stride = (w * 2).toLong()
            val dstAddr = 0x1000L
            val mem = FlatDmaMemory(w * h * 2 + 8192)
            val stats = IspStatsSramEngine()
            val statsCfg = LiveViewDmaEngine.StatsConfig(stats, 0L, 0L)

            val engKotlin = LiveViewDmaEngine().apply { allowNativeSimd = false }
            val engNative = LiveViewDmaEngine().apply { allowNativeSimd = true }

            var genCounter = 1L
            val rotatingSensor = object : SensorPort {
                override fun expose(exposure: Exposure, destination: ByteBuffer): Int {
                    destination.put(raw)
                    return raw.size
                }
                override fun currentFrameGeneration(): Long = genCounter++
            }

            // Warmup both paths
            repeat(3) { t ->
                assertTrue(engKotlin.pumpLiveViewDma(t.toLong(), dstAddr, stride, sizeWord, LiveViewDmaEngine.ENABLE_BIT_28, rotatingSensor, mem, lens, 0L, 0L, 0L, peaking, exposure, statsCfg, color))
                assertTrue(engNative.pumpLiveViewDma(t.toLong() + 100L, dstAddr, stride, sizeWord, LiveViewDmaEngine.ENABLE_BIT_28, rotatingSensor, mem, lens, 0L, 0L, 0L, peaking, exposure, statsCfg, color))
            }

            val kStart = System.nanoTime()
            repeat(iters) { i ->
                assertTrue(engKotlin.pumpLiveViewDma(1000L + i, dstAddr, stride, sizeWord, LiveViewDmaEngine.ENABLE_BIT_28, rotatingSensor, mem, lens, 0L, 0L, 0L, peaking, exposure, statsCfg, color))
            }
            val kMs = (System.nanoTime() - kStart) / 1e6 / iters

            val nStart = System.nanoTime()
            repeat(iters) { i ->
                assertTrue(engNative.pumpLiveViewDma(2000L + i, dstAddr, stride, sizeWord, LiveViewDmaEngine.ENABLE_BIT_28, rotatingSensor, mem, lens, 0L, 0L, 0L, peaking, exposure, statsCfg, color))
            }
            val nMs = (System.nanoTime() - nStart) / 1e6 / iters

            val speedup = kMs / nMs
            println("[ISP-BENCH ${w}x${h} | ${NativeIspSimdBridge.backendName} | threads=${NativeIspSimdBridge.defaultThreads}] Kotlin=%.2f ms -> Native=%.2f ms (%.2fx)".format(kMs, nMs, speedup))
            assertTrue(nMs < kMs, "Expected native ISP SIMD (${nMs}ms) to beat pure Kotlin (${kMs}ms) at ${w}x${h}")
        }
    }

    @Test
    fun `S1 102MP still Bayer and YYUV422 strip upscalers match Kotlin bit-for-bit and benchmark speedup`() {
        requireOrAssumeNativeAvailable()
        assumeTrue(NativeIspSimdBridge.isStillUpscaleAvailable, "S1 upscale kernels unavailable")
        val raw = buildSyntheticBayer16(1024, 576)
        val sensor = SyntheticBayerSensor(raw)
        val lens = LensParameters("GF63mmF2.8", 63.0, 2.8, 5.0, 0.9, 0.0)
        val exposure = LiveViewDmaEngine.ExposureParams(1000L, 400, 1024, 1024, 1024)

        Arena.ofConfined().use { arena ->
            // 1) Bit-exact parity test on padded strip (non-zero firstRow, stride > width*2)
            val wP = 11648
            val hP = 8736
            val stripRows = 32
            val strideP = wP * 2 + 64
            val firstRow = 17
            val memBytes = firstRow * strideP + stripRows * strideP + 4096
            val segK = arena.allocate(memBytes.toLong(), 64L)
            val segN = arena.allocate(memBytes.toLong(), 64L)
            segK.fill(0xA5.toByte())
            segN.fill(0xA5.toByte())

            fun directMem(seg: MemorySegment) = object : DmaMemory, DirectGuestRamPort {
                override fun check(address: Long, size: Long, write: Boolean) {
                    require(address >= 0L && address + size <= seg.byteSize())
                }
                override fun read(address: Long, destination: ByteBuffer) {
                    val n = destination.remaining()
                    val tmp = ByteArray(n)
                    MemorySegment.copy(seg, address, MemorySegment.ofArray(tmp), 0L, n.toLong())
                    destination.put(tmp)
                }
                override fun write(address: Long, source: ByteBuffer) {
                    val n = source.remaining()
                    val tmp = ByteArray(n)
                    source.get(tmp)
                    MemorySegment.copy(MemorySegment.ofArray(tmp), 0L, seg, address, n.toLong())
                }
                override fun sliceDirect(address: Long, size: Long, write: Boolean): MemorySegment? {
                    if (address < 0L || address + size > seg.byteSize()) return null
                    return seg.asSlice(address, size)
                }
                override fun notifyDirectWrite(address: Long, size: Long) = Unit
            }

            val memK = directMem(segK)
            val memN = directMem(segN)
            val engK = LiveViewDmaEngine().apply { allowNativeSimd = false }
            val engN = LiveViewDmaEngine().apply { allowNativeSimd = true }
            assertTrue(engK.renderStillBayerStrip(10L, 64L, wP, hP, firstRow, stripRows, strideP, 14, sensor, memK, lens, exposure))
            assertTrue(engN.renderStillBayerStrip(10L, 64L, wP, hP, firstRow, stripRows, strideP, 14, sensor, memN, lens, exposure))
            assertEquals(-1L, segK.mismatch(segN), "S1 Bayer strip mismatch vs Kotlin (including stride padding)")

            segK.fill(0x5A.toByte())
            segN.fill(0x5A.toByte())
            assertTrue(engK.renderOpticalUyvyToDma(20L, 64L, wP, stripRows, strideP, sensor, memK, lens, exposure, firstRow = firstRow, frameHeight = hP))
            assertTrue(engN.renderOpticalUyvyToDma(20L, 64L, wP, stripRows, strideP, sensor, memN, lens, exposure, firstRow = firstRow, frameHeight = hP))
            assertEquals(-1L, segK.mismatch(segN), "S1 YYUV422 strip mismatch vs Kotlin (including stride padding)")

            // 2) Full 102MP (11648x8736 = 203.5 MiB) benchmark: Kotlin vs Native MT+NT
            val fullW = 11648
            val fullH = 8736
            val fullStride = fullW * 2
            val fullSeg = arena.allocate(fullH.toLong() * fullStride.toLong() + 4096L, 64L)
            val fullMem = directMem(fullSeg)
            // Warmup
            assertTrue(engN.renderStillBayerStrip(100L, 64L, fullW, fullH, 0, fullH, fullStride, 14, sensor, fullMem, lens, exposure))
            val bK0 = System.nanoTime()
            assertTrue(engK.renderStillBayerStrip(101L, 64L, fullW, fullH, 0, fullH, fullStride, 14, sensor, fullMem, lens, exposure))
            val bayerKMs = (System.nanoTime() - bK0) / 1e6
            val bN0 = System.nanoTime()
            repeat(3) { i ->
                assertTrue(engN.renderStillBayerStrip(102L + i, 64L, fullW, fullH, 0, fullH, fullStride, 14, sensor, fullMem, lens, exposure))
            }
            val bayerNMs = (System.nanoTime() - bN0) / 1e6 / 3.0

            val uK0 = System.nanoTime()
            assertTrue(engK.renderOpticalUyvyToDma(201L, 64L, fullW, fullH, fullStride, sensor, fullMem, lens, exposure))
            val uyvyKMs = (System.nanoTime() - uK0) / 1e6
            val uN0 = System.nanoTime()
            repeat(3) { i ->
                assertTrue(engN.renderOpticalUyvyToDma(202L + i, 64L, fullW, fullH, fullStride, sensor, fullMem, lens, exposure))
            }
            val uyvyNMs = (System.nanoTime() - uN0) / 1e6 / 3.0

            println(
                "[BENCH-S1-102MP 11648x8736] Bayer: Kotlin=${"%.1f".format(bayerKMs)} ms -> Native=${"%.1f".format(bayerNMs)} ms (${"%.2f".format(bayerKMs / bayerNMs)}x) | " +
                    "YYUV422: Kotlin=${"%.1f".format(uyvyKMs)} ms -> Native=${"%.1f".format(uyvyNMs)} ms (${"%.2f".format(uyvyKMs / uyvyNMs)}x)"
            )
            assertTrue(bayerNMs < bayerKMs, "Expected Native S1 Bayer (${bayerNMs}ms) < Kotlin (${bayerKMs}ms)")
            assertTrue(uyvyNMs < uyvyKMs, "Expected Native S1 YYUV422 (${uyvyNMs}ms) < Kotlin (${uyvyKMs}ms)")
        }
    }

    @Test
    fun `M1 native HEVC 10-bit slice encoder matches Kotlin HevcIntraSlice byte-for-byte and benchmarks 4K`() {
        requireOrAssumeNativeAvailable()
        assumeTrue(NativeIspSimdBridge.isMveHevcAvailable, "M1 native HEVC encoder unavailable")

        fun buildY0l2Frame(w: Int, h: Int, seed: Int): ByteArray {
            val tileRows = (h + 1) / 2
            val stride = ((w + 1) / 2) * 8
            val buf = ByteArray(tileRows * stride)
            for (ty in 0 until tileRows) {
                for (tx in 0 until (w + 1) / 2) {
                    val y00 = ((tx * 7 + ty * 11 + seed) and 1023)
                    val y01 = ((tx * 7 + ty * 11 + 3 + seed) and 1023)
                    val y10 = ((tx * 7 + ty * 11 + 5 + seed) and 1023)
                    val y11 = ((tx * 7 + ty * 11 + 9 + seed) and 1023)
                    val cb = (512 + ((tx - ty + seed) and 63) - 32).coerceIn(0, 1023)
                    val cr = (512 + ((tx + ty - seed) and 63) - 32).coerceIn(0, 1023)
                    val top = y00 or (cb shl 10) or (y01 shl 20)
                    val bot = y10 or (cr shl 10) or (y11 shl 20)
                    val off = ty * stride + tx * 8
                    buf[off + 0] = (top and 0xFF).toByte()
                    buf[off + 1] = ((top ushr 8) and 0xFF).toByte()
                    buf[off + 2] = ((top ushr 16) and 0xFF).toByte()
                    buf[off + 3] = ((top ushr 24) and 0xFF).toByte()
                    buf[off + 4] = (bot and 0xFF).toByte()
                    buf[off + 5] = ((bot ushr 8) and 0xFF).toByte()
                    buf[off + 6] = ((bot ushr 16) and 0xFF).toByte()
                    buf[off + 7] = ((bot ushr 24) and 0xFF).toByte()
                }
            }
            return buf
        }

        // 1) Exhaustive 0-byte parity across non-aligned dims (176x100), IDR + P-unchanged + P-changed + PCM CBR/VBR + 8/10-bit
        Arena.ofConfined().use { arena ->
            val w = 176
            val h = 100
            val stride = ((w + 1) / 2) * 8
            val y0l2A = buildY0l2Frame(w, h, 17)
            val y0l2B = buildY0l2Frame(w, h, 17)
            // Mutate ~30% of y0l2B
            for (i in 0 until y0l2B.size / 3) y0l2B[i] = (y0l2B[i].toInt() xor 0x35).toByte()
            val pageCount = (y0l2A.size + 4095) / 4096
            val segA = arena.allocate(pageCount.toLong() * 4096L, 4096L)
            val segB = arena.allocate(pageCount.toLong() * 4096L, 4096L)
            MemorySegment.copy(MemorySegment.ofArray(y0l2A), 0L, segA, 0L, y0l2A.size.toLong())
            MemorySegment.copy(MemorySegment.ofArray(y0l2B), 0L, segB, 0L, y0l2B.size.toLong())
            val pagesA = LongArray(pageCount) { segA.address() + it * 4096L }
            val pagesB = LongArray(pageCount) { segB.address() + it * 4096L }

            val cols = (w + 15) / 16
            val rows = (h + 15) / 16
            val total = cols * rows
            val yA = ByteArray(total); val cbA = ByteArray(total); val crA = ByteArray(total); val fineA = ByteArray(total * 16)
            val yB = ByteArray(total); val cbB = ByteArray(total); val crB = ByteArray(total); val fineB = ByteArray(total * 16)
            assertTrue(NativeIspSimdBridge.mveSampleMacroblocksY0l2(pagesA, pageCount, 0, w, h, stride, yA, cbA, crA, fineA))
            assertTrue(NativeIspSimdBridge.mveSampleMacroblocksY0l2(pagesB, pageCount, 0, w, h, stride, yB, cbB, crB, fineB))

            fun pcmSource(raw: ByteArray): MvePcmSource {
                val strip = ByteBuffer.allocate(stride * 8)
                return MvePcmTileSource(w, h, stride, true, 0L, 0L, strip) { addr, dst ->
                    val n = dst.remaining()
                    if (addr < 0 || addr + n > raw.size) false
                    else { dst.put(raw, addr.toInt(), n); true }
                }
            }

            for (bitDepth10 in listOf(true, false)) {
                for (pcmEnabled in listOf(false, true)) {
                    for (cbr in listOf(true, false)) {
                        val targetBytes = if (pcmEnabled) 24_000 else 0
                        // Kotlin reference: IDR(A) -> P1(A unchanged) -> P2(B changed)
                        val kRef0 = HevcReferenceFrame(w, h, yA, cbA, crA, fineA, bitDepth10, keepReference = true)
                        val kNal0 = MaliV61BitstreamEncoder.buildH265Picture(
                            kRef0, null, 0, if (pcmEnabled) pcmSource(y0l2A) else null, targetBytes, cbr,
                        )
                        val kRef1 = HevcReferenceFrame(w, h, yA, cbA, crA, fineA, bitDepth10, keepReference = true)
                        val kNal1 = MaliV61BitstreamEncoder.buildH265Picture(
                            kRef1, kRef0, 1, if (pcmEnabled) pcmSource(y0l2A) else null, targetBytes, cbr,
                        )
                        val kRef2 = HevcReferenceFrame(w, h, yB, cbB, crB, fineB, bitDepth10, keepReference = true)
                        val kNal2 = MaliV61BitstreamEncoder.buildH265Picture(
                            kRef2, kRef1, 2, if (pcmEnabled) pcmSource(y0l2B) else null, targetBytes, cbr,
                        )

                        // Native C: IDR(A) -> P1(A unchanged) -> P2(B changed)
                        val outBuf = ByteArray(256 * 1024)
                        val usedOut = IntArray(1)
                        val cfg = IntArray(13)

                        fun runNat(
                            poc: Int, pred: Boolean,
                            mbY: ByteArray, mbCb: ByteArray, mbCr: ByteArray, fine: ByteArray,
                            prev: HevcReferenceFrame?, pages: LongArray,
                        ): Pair<ByteArray, HevcReferenceFrame> {
                            val cur = HevcReferenceFrame(w, h, mbY, mbCb, mbCr, fine, bitDepth10, keepReference = true).apply {
                                ensureNativeBuffers(true, pcmEnabled)
                                if (pcmEnabled) ensurePcmSlabCapacity(total * HevcReferenceFrame.PCM_BLOCK_SHORTS)
                            }
                            cfg[0] = w; cfg[1] = h; cfg[2] = poc; cfg[3] = if (bitDepth10) 1 else 0
                            cfg[4] = if (pred) 1 else 0; cfg[5] = targetBytes; cfg[6] = if (cbr) 1 else 0
                            cfg[7] = if (pcmEnabled) 1 else 0; cfg[8] = if (pcmEnabled) pageCount else 0
                            cfg[9] = 0; cfg[10] = stride
                            cfg[11] = cur.pcmSlab?.size ?: 0; cfg[12] = outBuf.size
                            val len = NativeIspSimdBridge.mveEncodeHevcSliceY0l2(
                                cfg, mbY, mbCb, mbCr, fine,
                                prev?.y, prev?.cb, prev?.cr, prev?.fineLuma, prev?.borders, prev?.pcmOffsets, prev?.pcmSlab,
                                cur.borders, cur.pcmOffsets, cur.pcmSlab, usedOut,
                                if (pcmEnabled) pages else null, outBuf,
                            )
                            assertTrue(len > 0, "HEVC native returned $len (bd10=$bitDepth10 pcm=$pcmEnabled cbr=$cbr poc=$poc)")
                            cur.pcmSlabUsed = usedOut[0]
                            return outBuf.copyOf(len) to cur
                        }

                        val (nNal0, nRef0) = runNat(0, false, yA, cbA, crA, fineA, null, pagesA)
                        val (nNal1, nRef1) = runNat(1, true, yA, cbA, crA, fineA, nRef0, pagesA)
                        val (nNal2, _) = runNat(2, true, yB, cbB, crB, fineB, nRef1, pagesB)

                        assertEquals(kNal0.size, nNal0.size, "HEVC IDR size mismatch (bd10=$bitDepth10 pcm=$pcmEnabled cbr=$cbr)")
                        assertTrue(kNal0.contentEquals(nNal0), "HEVC IDR bytes mismatch (bd10=$bitDepth10 pcm=$pcmEnabled cbr=$cbr)")
                        assertEquals(kNal1.size, nNal1.size, "HEVC P1 size mismatch (bd10=$bitDepth10 pcm=$pcmEnabled cbr=$cbr)")
                        assertTrue(kNal1.contentEquals(nNal1), "HEVC P1 bytes mismatch (bd10=$bitDepth10 pcm=$pcmEnabled cbr=$cbr)")
                        assertEquals(kNal2.size, nNal2.size, "HEVC P2 size mismatch (bd10=$bitDepth10 pcm=$pcmEnabled cbr=$cbr)")
                        assertTrue(kNal2.contentEquals(nNal2), "HEVC P2 bytes mismatch (bd10=$bitDepth10 pcm=$pcmEnabled cbr=$cbr)")
                    }
                }
            }

            // 2) Full 4K (3840x2160) 10-bit 400Mbps HEVC IDR + P benchmark: Kotlin vs Native C
            val w4 = 3840; val h4 = 2160
            val s4 = (w4 / 2) * 8
            val f4A = buildY0l2Frame(w4, h4, 41)
            val f4B = buildY0l2Frame(w4, h4, 41)
            for (i in 0 until f4B.size / 4) f4B[i] = (f4B[i].toInt() xor 0x1F).toByte()
            val p4Count = (f4A.size + 4095) / 4096
            val s4A = arena.allocate(p4Count.toLong() * 4096L, 4096L)
            val s4B = arena.allocate(p4Count.toLong() * 4096L, 4096L)
            MemorySegment.copy(MemorySegment.ofArray(f4A), 0L, s4A, 0L, f4A.size.toLong())
            MemorySegment.copy(MemorySegment.ofArray(f4B), 0L, s4B, 0L, f4B.size.toLong())
            val pp4A = LongArray(p4Count) { s4A.address() + it * 4096L }
            val pp4B = LongArray(p4Count) { s4B.address() + it * 4096L }
            val tot4 = (w4 / 16) * (h4 / 16)
            val y4A = ByteArray(tot4); val cb4A = ByteArray(tot4); val cr4A = ByteArray(tot4); val fn4A = ByteArray(tot4 * 16)
            val y4B = ByteArray(tot4); val cb4B = ByteArray(tot4); val cr4B = ByteArray(tot4); val fn4B = ByteArray(tot4 * 16)
            assertTrue(NativeIspSimdBridge.mveSampleMacroblocksY0l2(pp4A, p4Count, 0, w4, h4, s4, y4A, cb4A, cr4A, fn4A))
            assertTrue(NativeIspSimdBridge.mveSampleMacroblocksY0l2(pp4B, p4Count, 0, w4, h4, s4, y4B, cb4B, cr4B, fn4B))
            val target4k = 1_666_666 // 400 Mbps @ 30fps

            fun pcm4(raw: ByteArray): MvePcmSource {
                val strip = ByteBuffer.allocate(s4 * 8)
                return MvePcmTileSource(w4, h4, s4, true, 0L, 0L, strip) { addr, dst ->
                    val n = dst.remaining(); dst.put(raw, addr.toInt(), n); true
                }
            }
            val kt0 = System.nanoTime()
            val k4Ref0 = HevcReferenceFrame(w4, h4, y4A, cb4A, cr4A, fn4A, true, keepReference = true)
            val k4Idr = MaliV61BitstreamEncoder.buildH265Picture(k4Ref0, null, 0, pcm4(f4A), target4k, true)
            val k4IdrMs = (System.nanoTime() - kt0) / 1e6
            val kt1 = System.nanoTime()
            val k4Ref1 = HevcReferenceFrame(w4, h4, y4B, cb4B, cr4B, fn4B, true, keepReference = true)
            val k4P = MaliV61BitstreamEncoder.buildH265Picture(k4Ref1, k4Ref0, 1, pcm4(f4B), target4k, true)
            val k4PMs = (System.nanoTime() - kt1) / 1e6

            val nal4 = ByteArray(4 * 1024 * 1024)
            val used4 = IntArray(1)
            val cfg4 = IntArray(13)
            val n4Ref0 = HevcReferenceFrame(w4, h4, y4A, cb4A, cr4A, fn4A, true, keepReference = true).apply {
                ensureNativeBuffers(true, true); ensurePcmSlabCapacity(tot4 * HevcReferenceFrame.PCM_BLOCK_SHORTS)
            }
            val n4Ref1 = HevcReferenceFrame(w4, h4, y4B, cb4B, cr4B, fn4B, true, keepReference = true).apply {
                ensureNativeBuffers(true, true); ensurePcmSlabCapacity(tot4 * HevcReferenceFrame.PCM_BLOCK_SHORTS)
            }
            cfg4[0] = w4; cfg4[1] = h4; cfg4[2] = 0; cfg4[3] = 1; cfg4[4] = 0; cfg4[5] = target4k; cfg4[6] = 1
            cfg4[7] = 1; cfg4[8] = p4Count; cfg4[9] = 0; cfg4[10] = s4; cfg4[11] = n4Ref0.pcmSlab!!.size; cfg4[12] = nal4.size
            // Warmup + timed 3x
            var n4IdrLen = NativeIspSimdBridge.mveEncodeHevcSliceY0l2(
                cfg4, y4A, cb4A, cr4A, fn4A, null, null, null, null, null, null, null,
                n4Ref0.borders, n4Ref0.pcmOffsets, n4Ref0.pcmSlab, used4, pp4A, nal4,
            )
            assertEquals(k4Idr.size, n4IdrLen)
            assertTrue(k4Idr.contentEquals(nal4.copyOf(n4IdrLen)), "4K HEVC IDR byte mismatch!")
            val nt0 = System.nanoTime()
            repeat(3) {
                n4IdrLen = NativeIspSimdBridge.mveEncodeHevcSliceY0l2(
                    cfg4, y4A, cb4A, cr4A, fn4A, null, null, null, null, null, null, null,
                    n4Ref0.borders, n4Ref0.pcmOffsets, n4Ref0.pcmSlab, used4, pp4A, nal4,
                )
            }
            val n4IdrMs = (System.nanoTime() - nt0) / 1e6 / 3.0
            n4Ref0.pcmSlabUsed = used4[0]

            cfg4[2] = 1; cfg4[4] = 1; cfg4[11] = n4Ref1.pcmSlab!!.size
            var n4PLen = NativeIspSimdBridge.mveEncodeHevcSliceY0l2(
                cfg4, y4B, cb4B, cr4B, fn4B, y4A, cb4A, cr4A, fn4A, n4Ref0.borders, n4Ref0.pcmOffsets, n4Ref0.pcmSlab,
                n4Ref1.borders, n4Ref1.pcmOffsets, n4Ref1.pcmSlab, used4, pp4B, nal4,
            )
            assertEquals(k4P.size, n4PLen)
            assertTrue(k4P.contentEquals(nal4.copyOf(n4PLen)), "4K HEVC P-frame byte mismatch!")
            val nt1 = System.nanoTime()
            repeat(3) {
                n4PLen = NativeIspSimdBridge.mveEncodeHevcSliceY0l2(
                    cfg4, y4B, cb4B, cr4B, fn4B, y4A, cb4A, cr4A, fn4A, n4Ref0.borders, n4Ref0.pcmOffsets, n4Ref0.pcmSlab,
                    n4Ref1.borders, n4Ref1.pcmOffsets, n4Ref1.pcmSlab, used4, pp4B, nal4,
                )
            }
            val n4PMs = (System.nanoTime() - nt1) / 1e6 / 3.0

            println(
                "[BENCH-M1-HEVC-4K-10BIT 3840x2160 400Mbps] 0-BYTE EXACT | " +
                    "IDR(${n4IdrLen}B): Kotlin=${"%.1f".format(k4IdrMs)} ms -> Native=${"%.1f".format(n4IdrMs)} ms (${"%.1f".format(k4IdrMs / n4IdrMs)}x) | " +
                    "P25%(${n4PLen}B): Kotlin=${"%.1f".format(k4PMs)} ms -> Native=${"%.1f".format(n4PMs)} ms (${"%.1f".format(k4PMs / n4PMs)}x)"
            )
            assertTrue(n4IdrMs < k4IdrMs && n4PMs < k4PMs)
        }
    }
}
