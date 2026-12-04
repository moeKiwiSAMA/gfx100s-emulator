package com.github.nyabanban.fuji.emulator.components.isp

import kotlin.math.abs
import kotlin.math.roundToLong
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class IspStatsSramEnginePerfTest {
    private fun makeBayer16(w: Int, h: Int, seed: Int): ByteArray {
        val raw = ByteArray(w * h * 2)
        for (y in 0 until h) {
            val row = y * w
            for (x in 0 until w) {
                val v = (((x * 37 + y * 53 + seed * 17) xor ((x ushr 2) * (y ushr 2))) and 0xFFFF)
                val off = (row + x) shl 1
                raw[off] = (v and 0xFF).toByte()
                raw[off + 1] = ((v ushr 8) and 0xFF).toByte()
            }
        }
        return raw
    }

    private fun makeBayer8(w: Int, h: Int, seed: Int): ByteArray {
        val raw = ByteArray(w * h)
        for (y in 0 until h) {
            val row = y * w
            for (x in 0 until w) {
                raw[row + x] = (((x * 29 + y * 41 + seed * 13) xor ((x ushr 1) + (y ushr 2))) and 0xFF).toByte()
            }
        }
        return raw
    }

    /** Reference scalar oracle matching original unoptimized grid + 13x9 CDAF math. */
    private fun referenceCell0AeR(raw: ByteArray, w: Int, h: Int, is16Bit: Boolean, obR: Int): Long {
        val cols = 16
        val rows = 16
        val stepPx = if (w >= 512 && h >= 256) 4 else 2
        val hwCellPixels = (w / cols).coerceAtLeast(2).toLong() * (h / rows).coerceAtLeast(2).toLong()
        val nChPerCell = (hwCellPixels / 4L).coerceAtLeast(1L)
        var sumR = 0L
        var cnt = 0
        var y = 0
        while (y + 1 < h) {
            val gy = ((y.toLong() * rows) / h).toInt().coerceIn(0, rows - 1)
            if (gy == 0) {
                var x = 0
                while (x + 1 < w) {
                    val gx = ((x.toLong() * cols) / w).toInt().coerceIn(0, cols - 1)
                    if (gx == 0) {
                        val idx = y * w + x
                        val r14 = if (is16Bit) {
                            val off = idx shl 1
                            ((raw[off].toInt() and 0xff) or ((raw[off + 1].toInt() and 0xff) shl 8)) ushr 6
                        } else {
                            (raw[idx].toInt() and 0xff) shl 2
                        }
                        sumR += r14.toLong()
                        cnt++
                    }
                    x += stepPx
                }
            }
            y += stepPx
        }
        val meanR = if (cnt > 0) sumR.toDouble() / cnt else 0.0
        return ((meanR + obR) * nChPerCell).roundToLong().coerceIn(0L, 0xFFFF_FFFFL)
    }

    private fun referenceSinglePointEdgeSum(raw: ByteArray, w: Int, h: Int, is16Bit: Boolean): Long {
        val stepPx = 2
        var edge = 0L
        var y = 0
        while (y < h) {
            var x = 1
            while (x < w) {
                fun s(ix: Int, iy: Int): Int {
                    val p = iy * w + ix
                    return if (is16Bit) {
                        val off = p shl 1
                        ((raw[off].toInt() and 0xff) or ((raw[off + 1].toInt() and 0xff) shl 8)) ushr 2
                    } else {
                        (raw[p].toInt() and 0xff) shl 6
                    }
                }
                val sig = s(x, y)
                if (x + 2 < w) {
                    val dH = abs(s(x + 2, y) - sig).toLong()
                    edge += (dH * dH) ushr 10
                }
                if (y + 2 < h) {
                    val dV = abs(s(x, y + 2) - sig).toLong()
                    edge += (dV * dV) ushr 10
                }
                x += stepPx
            }
            y += stepPx
        }
        return edge.coerceIn(0L, 0x7FFF_FFFFL)
    }

    @Test
    fun optimizedAeAndCdafMatchReferenceBitForBitAcross16BitAnd8Bit() {
        val engine = IspStatsSramEngine()

        // 1. 1024x576 16-bit full 16x16 AE + 13x9 CDAF
        val raw16 = makeBayer16(1024, 576, seed = 3)
        engine.updateAeFromBayer(raw = raw16, srcW = 1024, srcH = 576, is16Bit = true, reg5c = 0L, reg60 = 0L)
        assertEquals(
            referenceCell0AeR(raw16, 1024, 576, is16Bit = true, obR = IspStatsSramEngine.DEFAULT_OB_14BIT),
            engine.readResultSurfaceWord(0),
            "16-bit AE cell[0] R sum mismatch",
        )
        assertTrue(engine.readHead(IspStatsSramEngine.SEL4_OFF, 4) > 0L, "Expected non-zero 16-bit CDAF winLo")

        // 2. 1024x576 8-bit full 16x16 AE + 13x9 CDAF
        val raw8 = makeBayer8(1024, 576, seed = 9)
        engine.updateAeFromBayer(raw = raw8, srcW = 1024, srcH = 576, is16Bit = false, reg5c = 0L, reg60 = 0L)
        assertEquals(
            referenceCell0AeR(raw8, 1024, 576, is16Bit = false, obR = IspStatsSramEngine.DEFAULT_OB_14BIT),
            engine.readResultSurfaceWord(0),
            "8-bit AE cell[0] R sum mismatch",
        )

        // 3. 1x1 Single-Point AF ROI exact edgeSum parity on both 16-bit & 8-bit
        val small16 = makeBayer16(64, 48, seed = 11)
        val reg124 = (0L shl 16) or (0L shl 12) or 63L // x0=0, cols=1, cellW=64
        val reg128 = (0L shl 16) or (0L shl 12) or 47L // y0=0, rows=1, cellH=48
        engine.updateAeFromBayer(raw = small16, srcW = 64, srcH = 48, is16Bit = true, reg5c = 0L, reg60 = 0L, reg124 = reg124, reg128 = reg128)
        assertEquals(
            referenceSinglePointEdgeSum(small16, 64, 48, is16Bit = true),
            engine.readResultSurfaceWord(IspStatsSramEngine.SEL15_OFF - IspStatsSramEngine.RESULT_SURFACE_BASE_OFF),
            "16-bit 1x1 CDAF edgeSum mismatch",
        )

        val small8 = makeBayer8(64, 48, seed = 15)
        engine.updateAeFromBayer(raw = small8, srcW = 64, srcH = 48, is16Bit = false, reg5c = 0L, reg60 = 0L, reg124 = reg124, reg128 = reg128)
        assertEquals(
            referenceSinglePointEdgeSum(small8, 64, 48, is16Bit = false),
            engine.readResultSurfaceWord(IspStatsSramEngine.SEL15_OFF - IspStatsSramEngine.RESULT_SURFACE_BASE_OFF),
            "8-bit 1x1 CDAF edgeSum mismatch",
        )
    }

    @Test
    fun benchmark1024x576AeAndCdafSteadyStateLatency() {
        val engine = IspStatsSramEngine()
        val raw16 = makeBayer16(1024, 576, seed = 21)
        repeat(15) {
            engine.updateAeFromBayer(raw = raw16, srcW = 1024, srcH = 576, is16Bit = true, reg5c = 0L, reg60 = 0L)
        }
        val samplesMs = List(30) {
            val t0 = System.nanoTime()
            engine.updateAeFromBayer(raw = raw16, srcW = 1024, srcH = 576, is16Bit = true, reg5c = 0L, reg60 = 0L)
            (System.nanoTime() - t0) / 1e6
        }.sorted()
        val minMs = samplesMs.first()
        val medianMs = samplesMs[samplesMs.size / 2]
        val limitMs = if (System.getenv("CI") != null) 25.0 else 10.0
        println("PERF_W9_ISP_STATS_1024x576 medianMs=${"%.3f".format(medianMs)} minMs=${"%.3f".format(minMs)} limitMs=$limitMs")
        assertTrue(
            minMs < limitMs,
            "Expected fast 1024x576 AE+CDAF sweep (min <${limitMs}ms), got min=${minMs}ms median=${medianMs}ms",
        )
    }

    private fun readFullStatsBank(engine: IspStatsSramEngine): LongArray {
        val out = LongArray(IspStatsSramEngine.BANK_SIZE / 4)
        for (i in 0 until IspStatsSramEngine.RESULT_SURFACE_BASE_OFF / 4) {
            out[i] = engine.readHead(i * 4, 4)
        }
        val surfStart = IspStatsSramEngine.RESULT_SURFACE_BASE_OFF / 4
        val surfEnd = IspStatsSramEngine.SEL33_HIST_Y_OFF / 4
        for (i in surfStart until surfEnd) {
            out[i] = engine.readResultSurfaceWord((i - surfStart) * 4)
        }
        return out
    }

    @Test
    fun nativeBayerAeCdafMatchesKotlinBitForBitAndBenchmarks2kAnd4k() {
        org.junit.jupiter.api.Assumptions.assumeTrue(
            NativeIspSimdBridge.isBayerAeCdafHistAvailable,
            "Native libfuji_isp_simd with Bayer AE+CDAF+Hist symbol not loaded",
        )

        // 1. Bit-exact 0-LSB parity across entire Stats SRAM (sel 0..3, 4..5, 6..9, 10, 14..15, 32)
        val cases = listOf(
            Triple(1024, 576, true),
            Triple(1024, 576, false),
            Triple(256, 192, true),
            Triple(256, 192, false),
            Triple(2048, 1536, true),
        )
        for ((w, h, is16) in cases) {
            val raw = if (is16) makeBayer16(w, h, seed = 41) else makeBayer8(w, h, seed = 43)
            val kotlinEngine = IspStatsSramEngine()
            val nativeEngine = IspStatsSramEngine()
            try {
                NativeIspSimdBridge.forceDisabled = true
                kotlinEngine.updateAeFromBayer(raw = raw, srcW = w, srcH = h, is16Bit = is16, reg5c = 0L, reg60 = 0L)
            } finally {
                NativeIspSimdBridge.forceDisabled = false
            }
            nativeEngine.updateAeFromBayer(raw = raw, srcW = w, srcH = h, is16Bit = is16, reg5c = 0L, reg60 = 0L)
            val kBank = readFullStatsBank(kotlinEngine)
            val nBank = readFullStatsBank(nativeEngine)
            for (i in kBank.indices) {
                assertEquals(kBank[i], nBank[i], "Stats SRAM mismatch at word $i (off=0x${(i * 4).toString(16)}) for ${w}x$h is16=$is16")
            }
            assertEquals(kotlinEngine.lastMeanAeCode, nativeEngine.lastMeanAeCode)
        }

        // 2. Sub-viewport + 1x1 Single-Point AF & 3x3 Zone AF parity + 4-bank RGGB histogram parity
        run {
            val w = 1024
            val h = 576
            val raw = makeBayer16(w, h, seed = 77)
            val reg124 = (200L shl 16) or (2L shl 12) or 127L // 3 cols x 128
            val reg128 = (100L shl 16) or (2L shl 12) or 95L  // 3 rows x 96
            val kEng = IspStatsSramEngine()
            val nEng = IspStatsSramEngine()
            try {
                NativeIspSimdBridge.forceDisabled = true
                kEng.updateAeFromBayer(raw, w, h, true, 0L, 0L, reg124 = reg124, reg128 = reg128, viewX = 128, viewY = 0, viewW = 768, viewH = 576)
            } finally {
                NativeIspSimdBridge.forceDisabled = false
            }
            nEng.updateAeFromBayer(raw, w, h, true, 0L, 0L, reg124 = reg124, reg128 = reg128, viewX = 128, viewY = 0, viewW = 768, viewH = 576)
            val kBank = readFullStatsBank(kEng)
            val nBank = readFullStatsBank(nEng)
            for (i in kBank.indices) {
                assertEquals(kBank[i], nBank[i], "Zone AF + viewport mismatch at word $i")
            }

            // Direct 4-bank Bayer RGGB histogram parity check
            val aeCfg = intArrayOf(w, h, 1, 0, 0, w, h, 0)
            val sumR = LongArray(256); val sumG1 = LongArray(256); val sumG2 = LongArray(256); val sumB = LongArray(256)
            val cnt = IntArray(256); val gotHist = IntArray(1024)
            assertTrue(NativeIspSimdBridge.bayerAeCdafHistMt(raw, aeCfg, sumR, sumG1, sumG2, sumB, cnt, gotHist))
            val refHist = IntArray(1024)
            var y = 0
            while (y + 1 < h) {
                var x = 0
                while (x + 1 < w) {
                    val pe = (y * w + x) shl 1
                    val po = ((y + 1) * w + x) shl 1
                    refHist[raw[pe + 1].toInt() and 0xFF]++
                    refHist[256 + (raw[pe + 3].toInt() and 0xFF)]++
                    refHist[512 + (raw[po + 1].toInt() and 0xFF)]++
                    refHist[768 + (raw[po + 3].toInt() and 0xFF)]++
                    x += 4
                }
                y += 4
            }
            for (i in 0 until 1024) {
                assertEquals(refHist[i], gotHist[i], "4-bank Bayer RGGB histogram mismatch at bin $i")
            }
        }

        // 3. Steady-state A/B Benchmark on 1024x576, 2048x1536, and 4096x3072
        for ((w, h) in listOf(1024 to 576, 2048 to 1536, 4096 to 3072)) {
            val raw = makeBayer16(w, h, seed = 99)
            val kEng = IspStatsSramEngine()
            val nEng = IspStatsSramEngine()

            val jvmMs = try {
                NativeIspSimdBridge.forceDisabled = true
                repeat(5) { kEng.updateAeFromBayer(raw, w, h, true, 0L, 0L) }
                val s = List(9) {
                    val t0 = System.nanoTime()
                    kEng.updateAeFromBayer(raw, w, h, true, 0L, 0L)
                    (System.nanoTime() - t0) / 1e6
                }.sorted()
                s[s.size / 2]
            } finally {
                NativeIspSimdBridge.forceDisabled = false
            }

            repeat(5) { nEng.updateAeFromBayer(raw, w, h, true, 0L, 0L) }
            val simdSamples = List(15) {
                val t0 = System.nanoTime()
                nEng.updateAeFromBayer(raw, w, h, true, 0L, 0L)
                (System.nanoTime() - t0) / 1e6
            }.sorted()
            val simdMs = simdSamples[simdSamples.size / 2]

            // Also verify 4K bit-exact parity
            val kBank = readFullStatsBank(kEng)
            val nBank = readFullStatsBank(nEng)
            for (i in kBank.indices) {
                assertEquals(kBank[i], nBank[i], "Benchmark ${w}x$h parity mismatch at word $i")
            }

            val speedup = jvmMs / simdMs.coerceAtLeast(1e-6)
            println(
                "AB_BENCH_BAYER_AE_CDAF ${w}x$h | jvmMs=${"%.3f".format(jvmMs)} | simdMs=${"%.3f".format(simdMs)} | speedup=${"%.2f".format(speedup)}x | maxErr=0-LSB",
            )
            // On shared CI runners, small frames (1024x576) can experience transient OpenMP
            // wakeup jitter; verify strict native speedup on large 4K frames and reasonable
            // latency bound on smaller frames while keeping 0-LSB bit-exact parity for all sizes.
            if (w >= 4096) {
                assertTrue(simdMs < jvmMs, "Expected native SIMD Bayer AE+CDAF to beat JVM on ${w}x$h (jvm=$jvmMs, simd=$simdMs)")
            } else {
                assertTrue(simdMs < jvmMs * 3.0 + 5.0, "Unexpected native SIMD slowdown on ${w}x$h (jvm=$jvmMs, simd=$simdMs)")
            }
        }
    }
}
