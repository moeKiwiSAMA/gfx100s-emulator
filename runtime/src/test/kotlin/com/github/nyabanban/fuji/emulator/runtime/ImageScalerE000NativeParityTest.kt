package com.github.nyabanban.fuji.emulator.runtime

import com.github.nyabanban.fuji.emulator.api.AsyncPipelineFences
import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Test
import java.lang.foreign.Arena
import java.lang.foreign.MemorySegment
import java.lang.foreign.ValueLayout
import java.nio.ByteBuffer
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class ImageScalerE000NativeParityTest {

    private class SegmentDirectDmaMemory(
        private val baseAddr: Long,
        private val seg: MemorySegment,
        private val ownerThread: Thread = Thread.currentThread(),
    ) : DmaMemory, DirectGuestRamPort {
        override fun check(address: Long, size: Long, write: Boolean) {
            check(Thread.currentThread() === ownerThread) { "DmaMemory.check called off owner thread: ${Thread.currentThread().name}" }
            require(address >= baseAddr && address + size <= baseAddr + seg.byteSize())
        }

        override fun read(address: Long, destination: ByteBuffer) {
            check(Thread.currentThread() === ownerThread) { "DmaMemory.read called off owner thread: ${Thread.currentThread().name}" }
            val len = destination.remaining()
            val off = address - baseAddr
            val bytes = ByteArray(len)
            MemorySegment.copy(seg, ValueLayout.JAVA_BYTE, off, bytes, 0, len)
            destination.put(bytes)
        }

        override fun write(address: Long, source: ByteBuffer) {
            check(Thread.currentThread() === ownerThread) { "DmaMemory.write called off owner thread: ${Thread.currentThread().name}" }
            val len = source.remaining()
            val off = address - baseAddr
            val bytes = ByteArray(len)
            source.get(bytes)
            MemorySegment.copy(bytes, 0, seg, ValueLayout.JAVA_BYTE, off, len)
        }

        override fun sliceDirect(address: Long, size: Long, write: Boolean): MemorySegment? {
            check(Thread.currentThread() === ownerThread) { "DirectGuestRamPort.sliceDirect called off owner thread: ${Thread.currentThread().name}" }
            if (address < baseAddr || address + size > baseAddr + seg.byteSize()) return null
            return seg.asSlice(address - baseAddr, size)
        }

        override fun notifyDirectWrite(address: Long, size: Long) {
            check(Thread.currentThread() === ownerThread) { "DirectGuestRamPort.notifyDirectWrite called off owner thread: ${Thread.currentThread().name}" }
        }
    }

    private fun runReszJob(
        mem: SegmentDirectDmaMemory,
        e008: Long,
        srcAddr: Long,
        srcStride: Int,
        srcW: Int,
        srcH: Int,
        cropX: Int,
        cropY: Int,
        cropW: Int,
        cropH: Int,
        dstAddr: Long,
        dstStride: Int,
        dstW: Int,
        dstH: Int,
        hDecim: Int = 0,
        vDecim: Int = 0,
    ) {
        val scaler = ImageScalerE000(ImageScalerE000.IRQ132_PROFILE)
        fun w(addr: Long, v: Long) {
            scaler.access(addr, write = true, value = v, tick = 10L)
        }
        w(0xfff7e008L, e008)
        w(0xfff7e00cL, ((srcH - 1).toLong() shl 16) or (srcW - 1).toLong())
        w(0xfff7e010L, (cropY.toLong() shl 16) or cropX.toLong())
        w(0xfff7e014L, (((cropH ushr vDecim) - 1).toLong() shl 16) or ((cropW ushr hDecim) - 1).toLong())
        w(0xfff7e018L, ((dstH - 1).toLong() shl 16) or (dstW - 1).toLong())
        w(0xfff7e01cL, hDecim.toLong() shl 16)
        w(0xfff7e020L, vDecim.toLong() shl 16)
        w(0xfff7e0c0L, (srcAddr ushr 32) and 3L)
        w(0xfff7e0c4L, srcAddr and 0xffffffffL)
        w(0xfff7e0d0L, srcStride.toLong())
        w(0xfff7e0d4L, (dstAddr ushr 32) and 3L)
        w(0xfff7e0d8L, dstAddr and 0xffffffffL)
        w(0xfff7e0e4L, dstStride.toLong())
        w(0xfff7e004L, 1L)
        scaler.beforeInstruction(100L, dmaMemory = mem) {}
    }

    @Test
    fun nativeYyuv422BilinearDecimatedAndY0l2UnpackMatchKotlinBitForBit() {
        assumeTrue(
            NativeRuntimeSimdBridge.isScaleYyuv422Available && NativeRuntimeSimdBridge.isUnpackMovieTilesAvailable,
            "Native libfuji_isp_simd with Phase 4 symbols not loaded",
        )
        Arena.ofConfined().use { arena ->
            val base = 0x1000_0000L
            val seg = arena.allocate(4L * 1024L * 1024L, 16L)
            val mem = SegmentDirectDmaMemory(base, seg)

            // Populate 320x180 YYUV422 source with Milbeaut margin words + pseudo-random payload
            val srcW = 320
            val srcH = 180
            val srcStride = 640
            val srcOff = 0L
            val dstKotlinOff = 1024L * 1024L
            val dstNativeOff = 2L * 1024L * 1024L
            var rng = 0x1357_9BDFL
            for (y in 0 until srcH) {
                for (p in 0 until srcW / 2) {
                    val off = srcOff + y.toLong() * srcStride + p * 4L
                    when {
                        p == 0 -> seg.set(ValueLayout.JAVA_INT_UNALIGNED, off, 0)
                        p == 1 -> seg.set(ValueLayout.JAVA_INT_UNALIGNED, off, 0x0000_8080)
                        else -> {
                            rng = (rng * 1664525L + 1013904223L) and 0xffffffffL
                            seg.set(ValueLayout.JAVA_INT_UNALIGNED, off, rng.toInt())
                        }
                    }
                }
            }

            fun compareJob(e008: Long, dstW: Int, dstH: Int, dstStride: Int, hDecim: Int, vDecim: Int) {
                val outBytes = dstH * dstStride
                seg.asSlice(dstKotlinOff, outBytes.toLong()).fill(0)
                seg.asSlice(dstNativeOff, outBytes.toLong()).fill(0)
                try {
                    NativeRuntimeSimdBridge.forceDisabled = true
                    runReszJob(mem, e008, base + srcOff, srcStride, srcW, srcH, 0, 0, srcW, srcH, base + dstKotlinOff, dstStride, dstW, dstH, hDecim, vDecim)
                } finally {
                    NativeRuntimeSimdBridge.forceDisabled = false
                }
                runReszJob(mem, e008, base + srcOff, srcStride, srcW, srcH, 0, 0, srcW, srcH, base + dstNativeOff, dstStride, dstW, dstH, hDecim, vDecim)
                val kotlinArr = seg.asSlice(dstKotlinOff, outBytes.toLong()).toArray(ValueLayout.JAVA_BYTE)
                val nativeArr = seg.asSlice(dstNativeOff, outBytes.toLong()).toArray(ValueLayout.JAVA_BYTE)
                assertContentEquals(kotlinArr, nativeArr, "Mismatch for e008=0x${e008.toString(16)} dst=${dstW}x$dstH decim=$hDecim,$vDecim")
            }

            // 1. Bilinear (step=1) + Box-decimated (hDecim=2, vDecim=2 -> 4x4 box) + Odd dstW
            compareJob(0x0L, 192, 108, 384, 0, 0)
            compareJob(0x0L, 80, 45, 160, 2, 2)
            compareJob(0x0L, 129, 73, 260, 0, 0)

            // 2. Y0L2 movie tiles unpack (E008=0x103): 1:1 AVX2 path + scaled path
            val y0l2W = 192
            val y0l2H = 108
            val y0l2Stride = (y0l2W / 2) * 8
            for (ty in 0 until y0l2H / 2) {
                for (tx in 0 until y0l2W / 2) {
                    rng = (rng * 1664525L + 1013904223L) and 0xffffffffL
                    val w0 = rng.toInt()
                    rng = (rng * 1664525L + 1013904223L) and 0xffffffffL
                    val w1 = rng.toInt()
                    val off = srcOff + ty.toLong() * y0l2Stride + tx * 8L
                    seg.set(ValueLayout.JAVA_INT_UNALIGNED, off, w0)
                    seg.set(ValueLayout.JAVA_INT_UNALIGNED, off + 4L, w1)
                }
            }
            for ((dw, dh, ds) in listOf(Triple(192, 108, 384), Triple(128, 72, 256))) {
                val outBytes = dh * ds
                seg.asSlice(dstKotlinOff, outBytes.toLong()).fill(0)
                seg.asSlice(dstNativeOff, outBytes.toLong()).fill(0)
                try {
                    NativeRuntimeSimdBridge.forceDisabled = true
                    runReszJob(mem, 0x103L, base + srcOff, y0l2Stride, y0l2W, y0l2H, 0, 0, y0l2W, y0l2H, base + dstKotlinOff, ds, dw, dh)
                } finally {
                    NativeRuntimeSimdBridge.forceDisabled = false
                }
                runReszJob(mem, 0x103L, base + srcOff, y0l2Stride, y0l2W, y0l2H, 0, 0, y0l2W, y0l2H, base + dstNativeOff, ds, dw, dh)
                val kotlinArr = seg.asSlice(dstKotlinOff, outBytes.toLong()).toArray(ValueLayout.JAVA_BYTE)
                val nativeArr = seg.asSlice(dstNativeOff, outBytes.toLong()).toArray(ValueLayout.JAVA_BYTE)
                assertContentEquals(kotlinArr, nativeArr, "Y0L2 unpack mismatch for ${dw}x$dh")
            }
            assertTrue(NativeRuntimeSimdBridge.isScaleYyuv422Available)
        }
    }

    @Test
    fun nativeY0l2ToY0l2MovieTileScaleMatchesKotlinBitForBitAndBenchmarks4k() {
        assumeTrue(
            NativeRuntimeSimdBridge.isScaleMovieTilesAvailable,
            "Native libfuji_isp_simd with Y0L2->Y0L2 scale symbol not loaded",
        )
        Arena.ofConfined().use { arena ->
            val base = 0x1_A000_0000L
            // 1. Parity on small + odd-crop + padded-stride cases
            val smallSeg = arena.allocate(4L * 1024L * 1024L, 64L)
            val smallMem = SegmentDirectDmaMemory(base, smallSeg)
            val sw = 384
            val sh = 216
            val sStride = (sw / 2) * 8 + 64
            var rng = 0x9E37_79B9L
            for (ty in 0 until sh / 2) {
                for (tx in 0 until sw / 2) {
                    rng = (rng * 1664525L + 1013904223L) and 0xffffffffL
                    val w0 = rng.toInt()
                    rng = (rng * 1664525L + 1013904223L) and 0xffffffffL
                    val w1 = rng.toInt()
                    val off = ty.toLong() * sStride + tx * 8L
                    smallSeg.set(ValueLayout.JAVA_INT_UNALIGNED, off, w0)
                    smallSeg.set(ValueLayout.JAVA_INT_UNALIGNED, off + 4L, w1)
                }
            }
            val dstKotlinOff = 1024L * 1024L
            val dstNativeOff = 2L * 1024L * 1024L
            data class Case(val cx: Int, val cy: Int, val cw: Int, val ch: Int, val dw: Int, val dh: Int)
            val parityCases = listOf(
                Case(0, 0, sw, sh, sw, sh),        // 1:1 identity
                Case(0, 0, sw, sh, 192, 108),      // 2:1 downscale
                Case(0, 0, sw, sh, sw, 144),       // 1:1 horizontal, vertical scale
                Case(0, 0, sw, sh, 204, 108),      // general non-integer scale
                Case(0, 0, sw, sh, 103, 77),       // odd dst dimensions
                Case(1, 1, 380, 212, 191, 105),    // odd crop + odd dst
                Case(4, 2, 160, 90, 320, 180),     // 2x upscale
            )
            for (c in parityCases) {
                val dStride = ((c.dw + 1) / 2) * 8 + 48
                val outBytes = ((c.dh + 1) / 2) * dStride
                smallSeg.asSlice(dstKotlinOff, outBytes.toLong()).fill(0x55.toByte())
                smallSeg.asSlice(dstNativeOff, outBytes.toLong()).fill(0x55.toByte())
                try {
                    NativeRuntimeSimdBridge.forceDisabled = true
                    runReszJob(smallMem, 0x133L, base, sStride, sw, sh, c.cx, c.cy, c.cw, c.ch, base + dstKotlinOff, dStride, c.dw, c.dh)
                } finally {
                    NativeRuntimeSimdBridge.forceDisabled = false
                }
                runReszJob(smallMem, 0x133L, base, sStride, sw, sh, c.cx, c.cy, c.cw, c.ch, base + dstNativeOff, dStride, c.dw, c.dh)
                val kotlinArr = smallSeg.asSlice(dstKotlinOff, outBytes.toLong()).toArray(ValueLayout.JAVA_BYTE)
                val nativeArr = smallSeg.asSlice(dstNativeOff, outBytes.toLong()).toArray(ValueLayout.JAVA_BYTE)
                assertContentEquals(kotlinArr, nativeArr, "Y0L2->Y0L2 bit-exact mismatch for $c")
            }

            // 2. Full 4K (3840x2160, GFX100S stride 0x9000) A/B benchmark & 0-LSB parity
            val w4 = 3840
            val h4 = 2160
            val st4 = 0x9000 // 36,864 bytes (real GFX100S 4K recording ring stride)
            val src4Bytes = (h4 / 2).toLong() * st4
            val dst4MaxBytes = (h4 / 2).toLong() * ((w4 / 2) * 8L)
            val bigSeg = arena.allocate(src4Bytes + dst4MaxBytes * 2L + 4096L, 64L)
            val bigMem = SegmentDirectDmaMemory(base, bigSeg)
            // Fill active 4K tiles with deterministic pattern
            val rowTileBytes = (w4 / 2) * 8
            val rowBuf = ByteArray(rowTileBytes)
            for (i in rowBuf.indices) {
                rng = (rng * 1664525L + 1013904223L) and 0xffffffffL
                rowBuf[i] = (rng ushr 24).toByte()
            }
            for (ty in 0 until h4 / 2) {
                MemorySegment.copy(rowBuf, 0, bigSeg, ValueLayout.JAVA_BYTE, ty.toLong() * st4, rowTileBytes)
            }
            val kDstOff = (src4Bytes + 63L) and 63L.inv()
            val nDstOff = (kDstOff + dst4MaxBytes + 63L) and 63L.inv()

            val targets = listOf(
                3840 to 2160,
                1920 to 1080,
                2048 to 1080,
                1024 to 768,
            )
            for ((dw, dh) in targets) {
                val dStride = ((dw + 1) / 2) * 8
                val outBytes = ((dh + 1) / 2).toLong() * dStride
                // Warmup + parity check
                try {
                    NativeRuntimeSimdBridge.forceDisabled = true
                    repeat(3) {
                        runReszJob(bigMem, 0x133L, base, st4, w4, h4, 0, 0, w4, h4, base + kDstOff, dStride, dw, dh)
                    }
                } finally {
                    NativeRuntimeSimdBridge.forceDisabled = false
                }
                repeat(5) {
                    runReszJob(bigMem, 0x133L, base, st4, w4, h4, 0, 0, w4, h4, base + nDstOff, dStride, dw, dh)
                }
                val mismatchOff = bigSeg.asSlice(kDstOff, outBytes).mismatch(bigSeg.asSlice(nDstOff, outBytes))
                assertTrue(mismatchOff == -1L, "4K->${dw}x$dh Y0L2->Y0L2 mismatch at byte $mismatchOff")

                // Steady-state A/B timing (median of samples)
                val jvmSamples = try {
                    NativeRuntimeSimdBridge.forceDisabled = true
                    List(7) {
                        val t0 = System.nanoTime()
                        runReszJob(bigMem, 0x133L, base, st4, w4, h4, 0, 0, w4, h4, base + kDstOff, dStride, dw, dh)
                        (System.nanoTime() - t0) / 1e6
                    }.sorted()
                } finally {
                    NativeRuntimeSimdBridge.forceDisabled = false
                }
                val simdSamples = List(15) {
                    val t0 = System.nanoTime()
                    runReszJob(bigMem, 0x133L, base, st4, w4, h4, 0, 0, w4, h4, base + nDstOff, dStride, dw, dh)
                    (System.nanoTime() - t0) / 1e6
                }.sorted()
                val jvmMs = jvmSamples[jvmSamples.size / 2]
                val simdMs = simdSamples[simdSamples.size / 2]
                val speedup = jvmMs / simdMs.coerceAtLeast(1e-6)
                val mpixPerSec = (dw.toDouble() * dh.toDouble()) / (simdMs * 1000.0)
                println(
                    "AB_BENCH_Y0L2_SCALE 3840x2160->${dw}x$dh | jvmMs=${"%.3f".format(jvmMs)} | simdMs=${"%.3f".format(simdMs)} | speedup=${"%.2f".format(speedup)}x | mpixPerSec=${"%.0f".format(mpixPerSec)} | maxErr=0-LSB",
                )
                assertTrue(simdMs < jvmMs, "Expected native SIMD Y0L2->Y0L2 to beat JVM on 4K->${dw}x$dh (jvm=$jvmMs, simd=$simdMs)")
            }
        }
    }

    @Test
    fun asyncMovieTileScaleMatchesSyncAndTracksDestinationRange() {
        assumeTrue(
            NativeRuntimeSimdBridge.isScaleMovieTilesAvailable,
            "Native libfuji_isp_simd with Y0L2->Y0L2 scale symbol not loaded",
        )
        Arena.ofShared().use { arena ->
            val base = 0x1_A000_0000L
            val seg = arena.allocate(4L * 1024L * 1024L, 64L)
            val mem = SegmentDirectDmaMemory(base, seg)
            val sw = 384
            val sh = 216
            val dw = 204
            val dh = 108
            val sStride = (sw / 2) * 8 + 64
            val dStride = ((dw + 1) / 2) * 8 + 48
            var rng = 0x51A7_1234L
            for (ty in 0 until sh / 2) {
                for (tx in 0 until sw / 2) {
                    rng = (rng * 1664525L + 1013904223L) and 0xffffffffL
                    val w0 = rng.toInt()
                    rng = (rng * 1664525L + 1013904223L) and 0xffffffffL
                    val w1 = rng.toInt()
                    val off = ty.toLong() * sStride + tx * 8L
                    seg.set(ValueLayout.JAVA_INT_UNALIGNED, off, w0)
                    seg.set(ValueLayout.JAVA_INT_UNALIGNED, off + 4L, w1)
                }
            }
            val dstSyncOff = 1024L * 1024L
            val dstAsyncOff = 2L * 1024L * 1024L
            val outBytes = ((dh + 1) / 2) * dStride
            seg.asSlice(dstSyncOff, outBytes.toLong()).fill(0x5A)
            seg.asSlice(dstAsyncOff, outBytes.toLong()).fill(0x5A)

            runReszJob(mem, 0x133L, base, sStride, sw, sh, 0, 0, sw, sh, base + dstSyncOff, dStride, dw, dh)

            val scaler = ImageScalerE000(ImageScalerE000.IRQ132_PROFILE)
            fun w(addr: Long, v: Long) = scaler.access(addr, write = true, value = v, tick = 10L)
            w(0xfff7e008L, 0x133L)
            w(0xfff7e00cL, ((sh - 1).toLong() shl 16) or (sw - 1).toLong())
            w(0xfff7e010L, 0L)
            w(0xfff7e014L, ((sh - 1).toLong() shl 16) or (sw - 1).toLong())
            w(0xfff7e018L, ((dh - 1).toLong() shl 16) or (dw - 1).toLong())
            w(0xfff7e01cL, 0L)
            w(0xfff7e020L, 0L)
            w(0xfff7e0c0L, (base ushr 32) and 3L)
            w(0xfff7e0c4L, base and 0xffffffffL)
            w(0xfff7e0d0L, sStride.toLong())
            w(0xfff7e0d4L, ((base + dstAsyncOff) ushr 32) and 3L)
            w(0xfff7e0d8L, (base + dstAsyncOff) and 0xffffffffL)
            w(0xfff7e0e4L, dStride.toLong())
            w(0xfff7e004L, 1L)
            var irqRaised = false
            val gateIsp = java.util.concurrent.CountDownLatch(1)
            AsyncPipelineFences.submitIsp { gateIsp.await() }
            try {
                scaler.beforeInstruction(100L, dmaMemory = mem, asyncAllowed = true) { irqRaised = true }
                assertTrue(irqRaised)
                val dstTicket = AsyncPipelineFences.overlappingScalerE000Ticket(base + dstAsyncOff, outBytes.toLong())
                val disjointTicket = AsyncPipelineFences.overlappingScalerE000Ticket(base + dstSyncOff, outBytes.toLong())
                assertTrue(dstTicket > 0L, "Destination range of queued 0x133 must be tracked for overlap fences")
                assertEquals(0L, disjointTicket, "Disjoint destination range must not falsely block on 0x133")
            } finally {
                gateIsp.countDown()
            }
            AsyncPipelineFences.awaitScalerE000()
            val syncBytes = seg.asSlice(dstSyncOff, outBytes.toLong()).toArray(ValueLayout.JAVA_BYTE)
            val asyncBytes = seg.asSlice(dstAsyncOff, outBytes.toLong()).toArray(ValueLayout.JAVA_BYTE)
            assertContentEquals(syncBytes, asyncBytes, "Async 0x133 scaleMovieTiles must match sync bit-exact")
        }
    }
}
