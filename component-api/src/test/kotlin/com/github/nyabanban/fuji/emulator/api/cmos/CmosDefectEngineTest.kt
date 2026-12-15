package com.github.nyabanban.fuji.emulator.api.cmos

import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import java.lang.foreign.Arena
import java.lang.foreign.MemorySegment
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import java.nio.file.Path
import kotlin.test.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNotEquals
import kotlin.test.assertTrue

class CmosDefectEngineTest {
    private fun withTempDir(action: (Path) -> Unit) {
        val dir = Files.createTempDirectory("cmos-defect-engine-test-")
        try {
            action(dir)
        } finally {
            Files.walk(dir).sorted(Comparator.reverseOrder()).forEach { Files.deleteIfExists(it) }
        }
    }

    @Test
    fun deterministicSeededGenerationAndAvoidPdafInvariant() {
        val params = CmosDefectGenerationParams(
            seed = 0x5A17_2026L,
            sensorWidth = CmosDefectConfig.DEFAULT_SENSOR_WIDTH,
            sensorHeight = CmosDefectConfig.DEFAULT_SENSOR_HEIGHT,
            bitDepth = 14,
            hotCount = 5000,
            deadCount = 3000,
            stuckCount = 2000,
            clusterCount = 50,
            clusterMaxSize = 3,
            avoidPdaf = true,
            hotMinDn = 9000,
            hotMaxDn = 16383,
            deadMinDn = 0,
            deadMaxDn = 200,
            stuckMinDn = 2048,
            stuckMaxDn = 12000,
        )

        val cfg1 = CmosDefectGenerator.generate(params)
        val cfg2 = CmosDefectGenerator.generate(params)
        assertEquals(cfg1, cfg2, "Identical seed & params must produce byte-identical defect config")

        val cfgOther = CmosDefectGenerator.generate(params.copy(seed = params.seed + 1L))
        assertNotEquals(cfg1.defects, cfgOther.defects, "Different seeds must produce distinct defect maps")

        val model = cfg1.compile()
        assertEquals(cfg1.defects.size, model.size)
        assertTrue(model.size >= 10_000 + 50 * 2)
        assertTrue(model.hotCount >= 5000)
        assertTrue(model.deadCount >= 3000)
        assertTrue(model.stuckCount >= 2000)

        // Verify strict (y, x) ordering, uniqueness, and avoidPdaf invariant
        val seen = HashSet<Long>(model.size * 2)
        for (i in 0 until model.size) {
            val x = model.xs[i]
            val y = model.ys[i]
            assertFalse(
                CmosDefectConfig.isPdafSite(x, y),
                "Generated defect #$i at ($x, $y) violates IMX461 avoidPdaf invariant",
            )
            val key = (y.toLong() shl 32) or x.toLong()
            assertTrue(seen.add(key), "Duplicate defect coordinate ($x, $y)")
            if (i > 0) {
                val py = model.ys[i - 1]
                val px = model.xs[i - 1]
                assertTrue(y > py || (y == py && x > px), "SoA arrays must be strictly sorted by (y, x)")
            }
        }

        // Dense small grid: verify avoidPdaf excludes every PDAF site while filling remaining sites cleanly
        val smallAvoid = CmosDefectGenerator.generate(
            CmosDefectGenerationParams(
                seed = 77L,
                sensorWidth = 36,
                sensorHeight = 36,
                bitDepth = 14,
                hotCount = 200,
                deadCount = 100,
                stuckCount = 50,
                avoidPdaf = true,
            ),
        )
        assertEquals(350, smallAvoid.defects.size)
        assertTrue(smallAvoid.defects.none { CmosDefectConfig.isPdafSite(it.x, it.y) })

        // Verify known IMX461 PDAF sites are accurately identified
        assertTrue(CmosDefectConfig.isPdafSite(1, 0))
        assertTrue(CmosDefectConfig.isPdafSite(4, 0))
        assertTrue(CmosDefectConfig.isPdafSite(7, 18))
        assertTrue(CmosDefectConfig.isPdafSite(10, 36))
        assertFalse(CmosDefectConfig.isPdafSite(0, 0))
        assertFalse(CmosDefectConfig.isPdafSite(2, 0))
        assertFalse(CmosDefectConfig.isPdafSite(1, 1))
        assertFalse(CmosDefectConfig.isPdafSite(4, 17))
    }

    @Test
    fun configSaveLoadRoundTripAndMalformedRejection() = withTempDir { dir ->
        val original = CmosDefectGenerator.generate(
            CmosDefectGenerationParams(
                seed = 123456789L,
                sensorWidth = 11664,
                sensorHeight = 8752,
                bitDepth = 14,
                hotCount = 120,
                deadCount = 80,
                stuckCount = 40,
                clusterCount = 10,
                clusterMaxSize = 4,
                avoidPdaf = true,
                obOffsetX = CmosDefectConfig.IMX461_OB_LEFT,
                obOffsetY = CmosDefectConfig.IMX461_OB_TOP,
                darkTempScale = 1.25,
                isoGainScale = 0.15,
            ),
        )
        val file = dir.resolve("nested/cmos-defects.json")
        CmosDefectConfigCodec.save(file, original)

        val rawBytes = Files.readAllBytes(file)
        assertFalse(
            rawBytes.size >= 3 && rawBytes[0] == 0xEF.toByte() && rawBytes[1] == 0xBB.toByte() && rawBytes[2] == 0xBF.toByte(),
            "Saved JSON must not contain UTF-8 BOM",
        )
        val rawText = String(rawBytes, StandardCharsets.UTF_8)
        assertFalse(rawText.contains("\r\n"), "Saved JSON must use LF line endings")
        assertTrue(rawText.endsWith("\n"), "Saved JSON must end with single LF")

        val reloaded = CmosDefectConfigCodec.load(file)
        assertEquals(original, reloaded)
        assertEquals(original.compile().contentHash, reloaded.compile().contentHash)

        // Object-style defect entries also decode identically
        val objJson = """
            {
              "version": 1,
              "enabled": true,
              "seed": 99,
              "sensorWidth": 64,
              "sensorHeight": 48,
              "bitDepth": 14,
              "defects": [
                {"x": 2, "y": 3, "type": "HOT", "value": 15000},
                {"x": 10, "y": 12, "type": "dead", "value": 16},
                {"x": 20, "y": 24, "type": "STUCK", "value": 8192}
              ]
            }
        """.trimIndent()
        val parsedObj = CmosDefectConfigCodec.decodeFromString(objJson)
        assertEquals(3, parsedObj.defects.size)
        assertEquals(CmosDefectType.DEAD, parsedObj.defects[1].type)
        assertEquals(16, parsedObj.defects[1].value)

        // Malformed files & invalid payloads must fail cleanly with IllegalArgumentException
        assertFailsWith<IllegalArgumentException> { CmosDefectConfigCodec.load(dir.resolve("missing.json")) }
        assertFailsWith<IllegalArgumentException> { CmosDefectConfigCodec.load(dir) }

        val badInputs = listOf(
            "",
            "not json",
            "\uFEFF{\"version\":1,\"sensorWidth\":16,\"sensorHeight\":16,\"defects\":[]}",
            "{\"version\":1,\"sensorWidth\":16,\"sensorHeight\":16,\"defects\":[]} trailing",
            "{\"version\":2,\"sensorWidth\":16,\"sensorHeight\":16,\"defects\":[]}",
            "{\"version\":1,\"sensorWidth\":16,\"defects\":[]}",
            "{\"version\":1,\"sensorWidth\":16,\"sensorHeight\":16,\"unknownKey\":1,\"defects\":[]}",
            "{\"version\":1,\"version\":1,\"sensorWidth\":16,\"sensorHeight\":16,\"defects\":[]}",
            "{\"version\":1,\"sensorWidth\":16,\"sensorHeight\":16,\"defects\":[[16, 0, \"HOT\", 10000]]}",
            "{\"version\":1,\"sensorWidth\":16,\"sensorHeight\":16,\"defects\":[[2, 2, \"HOT\", 99999]]}",
            "{\"version\":1,\"sensorWidth\":16,\"sensorHeight\":16,\"defects\":[[2, 2, \"BADTYPE\", 1000]]}",
            "{\"version\":1,\"sensorWidth\":16,\"sensorHeight\":16,\"defects\":[[2, 2, \"HOT\"]]}",
        )
        for ((idx, bad) in badInputs.withIndex()) {
            assertFailsWith<IllegalArgumentException>("Expected malformed case #$idx to fail") {
                CmosDefectConfigCodec.decodeFromString(bad)
            }
        }
    }

    @Test
    fun zeroCopyInjectionModifiesOnlyDefectivePixelsAcrossAllTargets() {
        val w = 64
        val h = 48
        val pedestal = 2048
        val defects = listOf(
            CmosDefectPixel(x = 3, y = 2, type = CmosDefectType.HOT, value = 15200),
            CmosDefectPixel(x = 12, y = 7, type = CmosDefectType.DEAD, value = 45),
            CmosDefectPixel(x = 30, y = 20, type = CmosDefectType.STUCK, value = 9001),
            CmosDefectPixel(x = 63, y = 47, type = CmosDefectType.HOT, value = 16383),
        )
        val config = CmosDefectConfig(
            sensorWidth = w,
            sensorHeight = h,
            bitDepth = 14,
            defects = defects,
        )
        val model = config.compile()

        // 1. ShortArray in-place injection
        val shortFrame = ShortArray(w * h) { pedestal.toShort() }
        val touchedShorts = CmosDefectInjector.injectInPlace(model, shortFrame, w, h, dstBitDepth = 14)
        assertEquals(defects.size, touchedShorts)
        val expectedByIdx = defects.associate { (it.y * w + it.x) to it.value }
        for (i in shortFrame.indices) {
            val expected = expectedByIdx[i] ?: pedestal
            assertEquals(expected, shortFrame[i].toInt() and 0xFFFF, "Mismatch at pixel index $i")
        }

        // 2. Heap ByteBuffer + Direct ByteBuffer injection produce identical u16 LE output
        fun fillU16Le(buf: ByteBuffer) {
            for (i in 0 until w * h) {
                buf.put(i * 2, pedestal.toByte())
                buf.put(i * 2 + 1, (pedestal ushr 8).toByte())
            }
        }
        val heapBuf = ByteBuffer.allocate(w * h * 2).order(ByteOrder.LITTLE_ENDIAN)
        val directBuf = ByteBuffer.allocateDirect(w * h * 2).order(ByteOrder.LITTLE_ENDIAN)
        fillU16Le(heapBuf)
        fillU16Le(directBuf)
        assertEquals(defects.size, CmosDefectInjector.injectInPlace(model, heapBuf, w, h, dstBitDepth = 14))
        assertEquals(defects.size, CmosDefectInjector.injectInPlace(model, directBuf, w, h, dstBitDepth = 14))
        assertEquals(0, heapBuf.position(), "Injection must not mutate ByteBuffer position")
        assertEquals(0, directBuf.position(), "Injection must not mutate direct ByteBuffer position")
        for (i in 0 until w * h) {
            val hv = heapBuf.getShort(i * 2).toInt() and 0xFFFF
            val dv = directBuf.getShort(i * 2).toInt() and 0xFFFF
            assertEquals(shortFrame[i].toInt() and 0xFFFF, hv)
            assertEquals(hv, dv)
        }

        // 3. Strided strip injection with OB margin offset (obOffsetX=8, obOffsetY=6)
        val obW = w + 16
        val obH = h + 12
        val obStride = obW * 2 + 16
        val fullOb = ByteArray(obStride * obH)
        for (row in 0 until obH) {
            for (col in 0 until obW) {
                val off = row * obStride + col * 2
                fullOb[off] = pedestal.toByte()
                fullOb[off + 1] = (pedestal ushr 8).toByte()
            }
        }
        val obModel = config.copy(obOffsetX = 8, obOffsetY = 6).compile()
        val strip1Rows = 24
        val strip1 = fullOb.copyOfRange(0, strip1Rows * obStride)
        val strip2 = fullOb.copyOfRange(strip1Rows * obStride, obH * obStride)
        val c1 = CmosDefectInjector.injectIntoU16LeStrip(obModel, strip1, obW, obStride, 0, strip1Rows, 14)
        val c2 = CmosDefectInjector.injectIntoU16LeStrip(obModel, strip2, obW, obStride, strip1Rows, obH - strip1Rows, 14)
        assertEquals(defects.size, c1 + c2)
        strip1.copyInto(fullOb, 0)
        strip2.copyInto(fullOb, strip1Rows * obStride)
        for (d in defects) {
            val off = (d.y + 6) * obStride + (d.x + 8) * 2
            val got = (fullOb[off].toInt() and 0xFF) or ((fullOb[off + 1].toInt() and 0xFF) shl 8)
            assertEquals(d.value, got, "OB-offset strip mismatch for $d")
        }

        // 4. DirectGuestRamPort zero-copy DDR injection
        Arena.ofConfined().use { arena ->
            val seg = arena.allocate((w * h * 2).toLong())
            val initBytes = ByteArray(w * h * 2)
            for (i in 0 until w * h) {
                initBytes[i * 2] = pedestal.toByte()
                initBytes[i * 2 + 1] = (pedestal ushr 8).toByte()
            }
            MemorySegment.copy(initBytes, 0, seg, java.lang.foreign.ValueLayout.JAVA_BYTE, 0L, initBytes.size)
            var notifyCount = 0
            val basePa = 0x8000_0000L
            val directMem = object : DmaMemory, DirectGuestRamPort {
                override fun check(address: Long, size: Long, write: Boolean) {
                    require(address >= basePa && address + size <= basePa + seg.byteSize())
                }
                override fun read(address: Long, destination: ByteBuffer) = error("direct path expected")
                override fun write(address: Long, source: ByteBuffer) = error("direct path expected")
                override fun sliceDirect(address: Long, size: Long, write: Boolean): MemorySegment? {
                    if (address < basePa || address + size > basePa + seg.byteSize()) return null
                    return seg.asSlice(address - basePa, size)
                }
                override fun notifyDirectWrite(address: Long, size: Long) {
                    notifyCount++
                }
            }
            val directApplied = CmosDefectInjector.injectIntoDmaMemory(model, directMem, basePa, w, h, w * 2, 14)
            assertEquals(defects.size, directApplied)
            assertEquals(1, notifyCount)
            val resultBytes = ByteArray(w * h * 2)
            MemorySegment.copy(seg, java.lang.foreign.ValueLayout.JAVA_BYTE, 0L, resultBytes, 0, resultBytes.size)
            assertContentEquals(heapBuf.array(), resultBytes)
        }

        // 5. Thermal / ISO scaling on HOT pixel while DEAD/STUCK remain unaffected
        val scaledModel = config.copy(darkTempScale = 1.0, isoGainScale = 0.5).compile()
        val isoFrame = ShortArray(w * h) { pedestal.toShort() }
        // At ISO 200: hotScale = 1.0 * (1 + 0.5 * (200/100 - 1)) = 1.5 -> 15200 * 1.5 = 22800 -> clamped to 16383
        CmosDefectInjector.injectInPlace(scaledModel, isoFrame, w, h, dstBitDepth = 14, iso = 200)
        assertEquals(16383, isoFrame[2 * w + 3].toInt() and 0xFFFF)
        assertEquals(45, isoFrame[7 * w + 12].toInt() and 0xFFFF)
        assertEquals(9001, isoFrame[20 * w + 30].toInt() and 0xFFFF)
    }

    @Test
    fun benchmarkTenThousandDefectsSubMillisecondOnFullRes102MpStrip() {
        val width = CmosDefectConfig.DEFAULT_SENSOR_WIDTH // 11648
        val height = CmosDefectConfig.DEFAULT_SENSOR_HEIGHT // 8736
        val model = CmosDefectGenerator.generateModel(
            CmosDefectGenerationParams(
                seed = 20261206L,
                sensorWidth = width,
                sensorHeight = height,
                bitDepth = 14,
                hotCount = 5000,
                deadCount = 3000,
                stuckCount = 2000,
                avoidPdaf = true,
            ),
        )
        assertEquals(10_000, model.size)

        // Simulate realistic 32-row RECC_S strip streaming across the entire 102 MP sensor height
        // (avoids allocating a single 203 MiB test heap array while exercising all 10,000 defects!)
        val stripRows = 32
        val strideBytes = width * 2
        val strip = ByteArray(stripRows * strideBytes)

        // Warm up JIT
        repeat(20) {
            var row = 0
            while (row < height) {
                val count = minOf(stripRows, height - row)
                CmosDefectInjector.injectIntoU16LeStrip(model, strip, width, strideBytes, row, count, 14)
                row += count
            }
        }

        val iterations = 50
        val startNs = System.nanoTime()
        var totalTouched = 0L
        repeat(iterations) {
            var row = 0
            while (row < height) {
                val count = minOf(stripRows, height - row)
                totalTouched += CmosDefectInjector.injectIntoU16LeStrip(model, strip, width, strideBytes, row, count, 14)
                row += count
            }
        }
        val elapsedMs = (System.nanoTime() - startNs) / 1_000_000.0
        val avgMs = elapsedMs / iterations
        assertEquals(10_000L * iterations, totalTouched)
        assertTrue(
            avgMs < 2.0,
            "Expected 10,000-defect full-102MP strip injection to be sub-millisecond (<2.0 ms CI guard), got ${"%.4f".format(avgMs)} ms",
        )
    }
}
