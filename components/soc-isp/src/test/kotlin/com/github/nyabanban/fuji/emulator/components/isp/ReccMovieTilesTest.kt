package com.github.nyabanban.fuji.emulator.components.isp

import com.github.nyabanban.fuji.emulator.api.DmaMemory
import com.github.nyabanban.fuji.emulator.api.Exposure
import com.github.nyabanban.fuji.emulator.api.LiveViewIspFusionRequest
import com.github.nyabanban.fuji.emulator.api.SensorPort
import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.junit.jupiter.api.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertTrue
import kotlin.test.assertFalse

class ReccMovieTilesTest {
    @Test
    fun packsBothFieldsAtHighAddressAndPreservesTileRowPadding() {
        val base = 0x1_a000_0000L
        val stride = 24
        val output = ByteArray(2 * stride) { 0x55 }
        val dma = guestRam(base, output)

        // Four different rows of U,Y0,V,Y1. Give each of the two tiles a different chroma.
        val raster = ByteArray(4 * 4 * 2) { i -> (10 + i * 3).toByte() }
        val packer = ReccMovieTiles()
        assertTrue(packer.write(dma, base, 4, 4, 0, 2, stride, raster, 4, 4))
        assertTrue(packer.write(dma, base, 4, 4, 2, 2, stride, raster, 4, 4))
        val words = ByteBuffer.wrap(output).order(ByteOrder.LITTLE_ENDIAN)
        for (y in 0 until 4) {
            for (x in 0 until 4 step 2) {
                val index = y * 8 + x * 2
                val tile = words.getInt(y / 2 * stride + x * 4 + (y % 2) * 4)
                assertEquals((raster[index + 1].toInt() and 255) * 4, tile and 1023)
                assertEquals((raster[index + 3].toInt() and 255) * 4, (tile ushr 20) and 1023)
                val chroma = y / 2 * 16 + x * 2 + y % 2 * 2
                val average = ((raster[chroma].toInt() and 255) + (raster[chroma + 8].toInt() and 255) + 1) / 2
                assertEquals(average * 4, (tile ushr 10) and 1023)
            }
            if (y % 2 == 0) assertContentEquals(ByteArray(8) { 0x55 },
                output.copyOfRange(y / 2 * stride + 16, (y / 2 + 1) * stride))
        }
        val before = output.copyOf()
        assertFalse(packer.write(dma, base, 4, 4, 1, 2, stride, raster, 4, 4))
        assertFalse(packer.write(dma, base, 4, 4, 0, 2, 15, raster, 4, 4))
        assertContentEquals(before, output)
    }

    @Test
    fun upperAndLowerStripsShareOneExposureAndExtendTheFinalActiveRow() {
        val width = 32
        val stride = 144
        val base = 0x1_a496_8000L
        val output = ByteArray(24 * stride) { 0x55 }
        val dma = guestRam(base, output)
        val engine = LiveViewDmaEngine()
        var exposures = 0
        val sensor = object : SensorPort {
            override fun expose(exposure: Exposure, destination: ByteBuffer): Int = error("unexpected Bayer fallback")
            override fun tryExposeFusedIspYuv(
                request: LiveViewIspFusionRequest, outYOrPacked: ByteArray, outUvPlane: ByteArray?,
            ): Boolean {
                exposures++
                for (y in 0 until request.dstHeight) {
                    for (x in 0 until request.dstWidth step 2) {
                        val pos = y * request.dstStrideBytes + x * 2
                        outYOrPacked[pos] = 80
                        outYOrPacked[pos + 1] = (y / 4).toByte()
                        outYOrPacked[pos + 2] = 170.toByte()
                        outYOrPacked[pos + 3] = (y / 4).toByte()
                    }
                }
                return true
            }
        }
        val exposure = LiveViewDmaEngine.DEFAULT_EXPOSURE_PARAMS
        val color = IspColorPipeline()
        assertTrue(engine.renderMovieTileStrip(10L, base, width, 48, 0, 24, stride, sensor, dma, null, exposure, color))
        assertTrue(engine.renderMovieTileStrip(20L, base, width, 44, 24, 20, stride, sensor, dma, null, exposure, color))
        assertEquals(1, exposures)
        val packed = ByteBuffer.wrap(output).order(ByteOrder.LITTLE_ENDIAN)
        for (y in 0 until 48) {
            val word = packed.getInt(y / 2 * stride + y % 2 * 4)
            assertEquals((minOf(y, 43) * 576 / 44 / 4) * 4, word and 1023, "luma at row $y")
            assertEquals((if (y % 2 == 0) 80 else 170) * 4, (word ushr 10) and 1023)
        }
    }

    private fun guestRam(base: Long, output: ByteArray): DmaMemory = object : DmaMemory {
        override fun check(address: Long, size: Long, write: Boolean) {
            require(write && address >= base && size <= output.size - (address - base))
        }
        override fun read(address: Long, destination: ByteBuffer) = error("unexpected read")
        override fun write(address: Long, source: ByteBuffer) {
            source.get(output, (address - base).toInt(), source.remaining())
        }
    }

    @Test
    fun parallelPackNeverTouchesConfinedDirectRamOffOwnerThread() {
        val width = 512
        val height = 256 // 131,072 pixels >= PARALLEL_PIXEL_THRESHOLD
        val stride = width * 4
        val base = 0x1000L
        val source = ByteArray(width * height * 2) { i -> (i and 255).toByte() }
        java.lang.foreign.Arena.ofConfined().use { arena ->
            val seg = arena.allocate(base + (height / 2L) * stride)
            var notified = 0
            val memory = object : com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort, DmaMemory {
                override fun check(address: Long, size: Long, write: Boolean) {
                    require(write && address >= base && address + size <= seg.byteSize())
                }
                override fun read(address: Long, destination: ByteBuffer) = error("unexpected read")
                override fun write(address: Long, source: ByteBuffer) = error("expected direct")
                override fun sliceDirect(address: Long, size: Long, write: Boolean) = seg.asSlice(address, size)
                override fun notifyDirectWrite(address: Long, size: Long) { notified++ }
            }
            val packer = ReccMovieTiles()
            assertTrue(packer.write(memory, base, width, height, 0, height, stride, source, width, height))
            assertEquals(1, notified)
        }
    }

    @Test
    fun yyuv422StridedPackMatchesUyvyBitExactAndMovieStripReusesLiveViewSlot() {
        val srcW = 64
        val srcH = 36
        val dstW = 120
        val dstH = 68
        val dstStride = dstW * 4
        val base = 0x1_b000_0000L
        val uyvy = ByteArray(srcW * srcH * 2) { i -> ((i * 37 + 19) and 255).toByte() }
        val yyuvStride = srcW * 2 + 32
        val yyuvPadded = ByteArray(srcH * yyuvStride) { 0x5A }
        for (y in 0 until srcH) {
            for (x in 0 until srcW step 2) {
                val uOff = y * srcW * 2 + x * 2
                val yOff = y * yyuvStride + x * 2
                yyuvPadded[yOff] = uyvy[uOff + 1]     // Y0
                yyuvPadded[yOff + 1] = uyvy[uOff + 3] // Y1
                yyuvPadded[yOff + 2] = uyvy[uOff]     // U
                yyuvPadded[yOff + 3] = uyvy[uOff + 2] // V
            }
        }
        val outUyvy = ByteArray((dstH / 2) * dstStride)
        val outYyuv = ByteArray((dstH / 2) * dstStride)
        val packer = ReccMovieTiles()
        assertTrue(packer.write(guestRam(base, outUyvy), base, dstW, dstH, 0, dstH, dstStride, uyvy, srcW, srcH))
        assertTrue(
            packer.write(
                guestRam(base, outYyuv), base, dstW, dstH, 0, dstH, dstStride, yyuvPadded, srcW, srcH,
                sourceStride = yyuvStride, sourceIsYyuv422 = true,
            ),
        )
        assertContentEquals(outUyvy, outYyuv)

        // Verify LiveViewDmaEngine.renderMovieTileStrip reuses a 1024x576 YYUV422 slot produced by LV Ch0
        // without triggering a second GPU/fused exposure on the same frame!
        val engine = LiveViewDmaEngine()
        var fusedCalls = 0
        val sensor = object : SensorPort {
            override fun expose(exposure: Exposure, destination: ByteBuffer): Int = error("unexpected Bayer fallback")
            override fun fusedFrameStateKey(exposure: Exposure): Long = 0x1234_5678L
            override fun tryExposeFusedIspYuv(
                request: LiveViewIspFusionRequest, outYOrPacked: ByteArray, outUvPlane: ByteArray?,
            ): Boolean {
                fusedCalls++
                for (y in 0 until request.dstHeight) {
                    for (x in 0 until request.dstWidth step 2) {
                        val pos = y * request.dstStrideBytes + x * 2
                        val luma = ((y * 255) / request.dstHeight).toByte()
                        if (request.outputFormat == LiveViewIspFusionRequest.FMT_YYUV422) {
                            outYOrPacked[pos] = luma
                            outYOrPacked[pos + 1] = luma
                            outYOrPacked[pos + 2] = 96
                            outYOrPacked[pos + 3] = 160.toByte()
                        } else {
                            outYOrPacked[pos] = 96
                            outYOrPacked[pos + 1] = luma
                            outYOrPacked[pos + 2] = 160.toByte()
                            outYOrPacked[pos + 3] = luma
                        }
                    }
                }
                return true
            }
        }
        val lvBuf = ByteArray(576 * 2560)
        val lvBase = 0x8000_0000L
        val color = IspColorPipeline()
        val exp = LiveViewDmaEngine.DEFAULT_EXPOSURE_PARAMS
        assertTrue(
            engine.pumpLiveViewDma(
                tick = 1000L, addr = lvBase, strideLong = 2560L,
                sizeWord = ((575L shl 16) or 1023L), ctrl = LiveViewDmaEngine.ENABLE_BIT_28,
                sensor = sensor, memory = guestRam(lvBase, lvBuf), lens = null,
                exposure = exp, colorPipeline = color, yyuv422 = true,
            ),
        )
        assertEquals(1, fusedCalls)

        val movieOut = ByteArray(16 * 64 * 4)
        val movieBase = 0x1_a000_0000L
        assertTrue(engine.renderMovieTileStrip(1000L, movieBase, 64, 32, 0, 16, 64 * 4, sensor, guestRam(movieBase, movieOut), null, exp, color))
        assertTrue(engine.renderMovieTileStrip(1010L, movieBase, 64, 32, 16, 16, 64 * 4, sensor, guestRam(movieBase, movieOut), null, exp, color))
        assertEquals(1, fusedCalls, "renderMovieTileStrip must reuse LV Ch0 1024x576 YYUV422 slot without a second GPU dispatch")
        val words = ByteBuffer.wrap(movieOut).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(96 * 4, (words.getInt(0) ushr 10) and 1023)
        assertEquals(160 * 4, (words.getInt(4) ushr 10) and 1023)
    }

    @Test
    fun asyncDirectMovieStripMatchesSyncAndTracksPoolFences() {
        val width = 128
        val frameHeight = 64
        val stride = width * 4 + 32
        val totalBytes = (frameHeight / 2L) * stride
        val base = 0x1_B000_0000L
        val sensor = object : SensorPort {
            override fun expose(exposure: Exposure, destination: ByteBuffer): Int = error("unused")
            override fun tryExposeFusedIspYuv(
                request: LiveViewIspFusionRequest, outYOrPacked: ByteArray, outUvPlane: ByteArray?,
            ): Boolean {
                for (y in 0 until request.dstHeight) {
                    for (x in 0 until request.dstWidth step 2) {
                        val pos = y * request.dstStrideBytes + x * 2
                        outYOrPacked[pos] = 90
                        outYOrPacked[pos + 1] = ((x + y) and 255).toByte()
                        outYOrPacked[pos + 2] = 150.toByte()
                        outYOrPacked[pos + 3] = ((x + y + 1) and 255).toByte()
                    }
                }
                return true
            }
        }
        val exposure = LiveViewDmaEngine.DEFAULT_EXPOSURE_PARAMS
        val color = IspColorPipeline()
        val syncOut = ByteArray(totalBytes.toInt())
        val syncEngine = LiveViewDmaEngine()
        assertTrue(syncEngine.renderMovieTileStrip(100L, base, width, frameHeight, 0, 32, stride, sensor, guestRam(base, syncOut), null, exposure, color))
        assertTrue(syncEngine.renderMovieTileStrip(110L, base, width, frameHeight, 32, 32, stride, sensor, guestRam(base, syncOut), null, exposure, color))

        java.lang.foreign.Arena.ofShared().use { arena ->
            val seg = arena.allocate(totalBytes, 64L)
            val ownerThread = Thread.currentThread()
            var directWrites = 0
            fun requireOwnerThread(op: String) {
                check(Thread.currentThread() === ownerThread) { "hardware access ($op) outside emulation owner: ${Thread.currentThread().name}" }
            }
            val directDma = object : com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort, DmaMemory {
                override fun check(address: Long, size: Long, write: Boolean) {
                    requireOwnerThread("check")
                    require(write && address >= base && address + size <= base + totalBytes)
                }
                override fun read(address: Long, destination: ByteBuffer) = error("unused")
                override fun write(address: Long, source: ByteBuffer) {
                    requireOwnerThread("write")
                    val off = address - base
                    val tmp = ByteArray(source.remaining())
                    source.get(tmp)
                    java.lang.foreign.MemorySegment.copy(tmp, 0, seg, java.lang.foreign.ValueLayout.JAVA_BYTE, off, tmp.size)
                }
                override fun sliceDirect(address: Long, size: Long, write: Boolean): java.lang.foreign.MemorySegment? {
                    requireOwnerThread("sliceDirect")
                    return seg.asSlice(address - base, size)
                }
                override fun notifyDirectWrite(address: Long, size: Long) {
                    requireOwnerThread("notifyDirectWrite")
                    directWrites++
                }
            }
            val asyncEngine = LiveViewDmaEngine().apply { asyncDirectEnabled = true }
            assertTrue(asyncEngine.renderMovieTileStrip(100L, base, width, frameHeight, 0, 32, stride, sensor, directDma, null, exposure, color))
            assertTrue(asyncEngine.renderMovieTileStrip(110L, base, width, frameHeight, 32, 32, stride, sensor, directDma, null, exposure, color))
            assertTrue(asyncEngine.renderMovieTileStrip(200L, base, width, frameHeight, 0, 32, stride, sensor, directDma, null, exposure, color))
            assertTrue(asyncEngine.renderMovieTileStrip(210L, base, width, frameHeight, 32, 32, stride, sensor, directDma, null, exposure, color))
            com.github.nyabanban.fuji.emulator.api.AsyncPipelineFences.awaitIsp()
            val asyncOut = seg.toArray(java.lang.foreign.ValueLayout.JAVA_BYTE)
            assertContentEquals(syncOut, asyncOut)
            assertTrue(directWrites >= 4)

            // Also verify DirectGuestRamPort LV source -> async RECC_S direct strip never calls DmaMemory off-owner.
            val lvStride = 1024 * 2
            val lvSpan = 576L * lvStride.toLong()
            val lvBase = 0x8000_0000L
            val combinedSeg = arena.allocate(maxOf(lvSpan, totalBytes), 64L)
            val lvSeg = arena.allocate(lvSpan, 64L)
            val twoRegionDma = object : com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort, DmaMemory {
                override fun check(address: Long, size: Long, write: Boolean) {
                    requireOwnerThread("check2")
                    val inLv = address >= lvBase && address + size <= lvBase + lvSpan
                    val inMovie = write && address >= base && address + size <= base + totalBytes
                    require(inLv || inMovie)
                }
                override fun read(address: Long, destination: ByteBuffer) = error("unused")
                override fun write(address: Long, source: ByteBuffer) = error("unused")
                override fun sliceDirect(address: Long, size: Long, write: Boolean): java.lang.foreign.MemorySegment? {
                    requireOwnerThread("sliceDirect2")
                    return when {
                        address >= lvBase && address + size <= lvBase + lvSpan -> lvSeg.asSlice(address - lvBase, size)
                        address >= base && address + size <= base + totalBytes -> combinedSeg.asSlice(address - base, size)
                        else -> null
                    }
                }
                override fun notifyDirectWrite(address: Long, size: Long) {
                    requireOwnerThread("notifyDirectWrite2")
                    directWrites++
                }
            }
            val directSourceEngine = LiveViewDmaEngine().apply { asyncDirectEnabled = true }
            assertTrue(
                directSourceEngine.pumpLiveViewDma(
                    tick = 500L, addr = lvBase, strideLong = lvStride.toLong(),
                    sizeWord = ((575L shl 16) or 1023L), ctrl = LiveViewDmaEngine.ENABLE_BIT_28,
                    sensor = sensor, memory = twoRegionDma, lens = null,
                    exposure = exposure, colorPipeline = color, yyuv422 = true,
                ),
            )
            assertTrue(directSourceEngine.renderMovieTileStrip(500L, base, width, frameHeight, 0, 32, stride, sensor, twoRegionDma, null, exposure, color))
            assertTrue(directSourceEngine.renderMovieTileStrip(510L, base, width, frameHeight, 32, 32, stride, sensor, twoRegionDma, null, exposure, color))
            com.github.nyabanban.fuji.emulator.api.AsyncPipelineFences.awaitIsp()
            val directSrcOut = combinedSeg.asSlice(0L, totalBytes).toArray(java.lang.foreign.ValueLayout.JAVA_BYTE)
            assertContentEquals(syncOut, directSrcOut)
        }
    }
}
