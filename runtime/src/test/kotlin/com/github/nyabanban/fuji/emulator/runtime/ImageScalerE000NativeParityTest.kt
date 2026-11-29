package com.github.nyabanban.fuji.emulator.runtime

import com.github.nyabanban.fuji.emulator.api.DirectGuestRamPort
import com.github.nyabanban.fuji.emulator.api.DmaMemory
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Test
import java.lang.foreign.Arena
import java.lang.foreign.MemorySegment
import java.lang.foreign.ValueLayout
import java.nio.ByteBuffer
import kotlin.test.assertContentEquals
import kotlin.test.assertTrue

class ImageScalerE000NativeParityTest {

    private class SegmentDirectDmaMemory(
        private val baseAddr: Long,
        private val seg: MemorySegment,
    ) : DmaMemory, DirectGuestRamPort {
        override fun check(address: Long, size: Long, write: Boolean) {
            require(address >= baseAddr && address + size <= baseAddr + seg.byteSize())
        }

        override fun read(address: Long, destination: ByteBuffer) {
            val len = destination.remaining()
            val off = address - baseAddr
            val bytes = ByteArray(len)
            MemorySegment.copy(seg, ValueLayout.JAVA_BYTE, off, bytes, 0, len)
            destination.put(bytes)
        }

        override fun write(address: Long, source: ByteBuffer) {
            val len = source.remaining()
            val off = address - baseAddr
            val bytes = ByteArray(len)
            source.get(bytes)
            MemorySegment.copy(bytes, 0, seg, ValueLayout.JAVA_BYTE, off, len)
        }

        override fun sliceDirect(address: Long, size: Long, write: Boolean): MemorySegment? {
            if (address < baseAddr || address + size > baseAddr + seg.byteSize()) return null
            return seg.asSlice(address - baseAddr, size)
        }

        override fun notifyDirectWrite(address: Long, size: Long) = Unit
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
}
